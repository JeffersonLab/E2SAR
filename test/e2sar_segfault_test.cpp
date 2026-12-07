#define BOOST_TEST_MODULE DPSegFaultTests
#include <stdlib.h>
#include <cstring>
#include <iostream>
#include <vector>
#include <boost/chrono.hpp>
#include <boost/thread/thread.hpp>
#include <boost/test/included/unit_test.hpp>

#include "e2sar.hpp"

using namespace e2sar;

/**
 * Deterministic tests of send-failure accounting and limited retransmission (#203).
 * Built only with -Dsend_fault_injection=true. The hook makes every Nth sendmsg()
 * attempt fail with ENOBUFS without sending anything, so a retransmission can never
 * produce a duplicate. A Reassembler on localhost acts as the loss and duplicate
 * detector: a duplicate would show up as a corrupted event, an extra eventSuccess
 * or a reassemblyLoss.
 *
 * The expected results depend on whether the build has -Dretransmit=true. Only
 * the default sendmsg path has the hook so far.
 */

namespace {
    const u_int16_t dataId{0x0505};
    const u_int32_t eventSrcId{0x11223344};
    const size_t numEvents{20};
    const size_t fragmentsPerEvent{8};
    const u_int32_t maxSendRetries{3};

    std::string segUri(u_int16_t port)
    {
        return "ejfat://useless@192.168.100.1:9876/lb/1?sync=192.168.0.1:12345&data=127.0.0.1:"s + std::to_string(port);
    }

    Segmenter::SegmenterFlags makeSegFlags()
    {
        Segmenter::SegmenterFlags sflags;
        sflags.useCP = false;
        sflags.mtu = 1500;
        // one send thread so the order of send attempts is fixed
        sflags.numSendSockets = 1;
        sflags.sndSocketBufSize = 65536; // keep within Linux default wmem_max
        sflags.maxSendRetries = maxSendRetries;
        sflags.retryBackoffUs = 10;
        return sflags;
    }

    std::unique_ptr<Reassembler> makeReassembler(u_int16_t port)
    {
        EjfatURI reasUri("ejfat://useless@192.168.100.1:9876/lb/1?sync=192.168.0.1:12345&data=127.0.0.1"s,
            EjfatURI::TokenType::instance);
        Reassembler::ReassemblerFlags rflags;
        rflags.useCP = false;
        // Linux default rmem_max; holds the burst sent when an 'outage' ends (DPSegFaultTest3)
        rflags.rcvSocketBufSize = 212992;
        auto reas = std::make_unique<Reassembler>(reasUri, ip::make_address("127.0.0.1"), port, 1, rflags);
        auto res = reas->openAndStart();
        BOOST_REQUIRE_MESSAGE(!res.has_error(), "Reassembler openAndStart: " + (res.has_error() ? res.error().message() : ""s));
        return reas;
    }

    // event i is filled with a pattern derived from i, so a corrupted event is detectable
    std::vector<u_int8_t> makeEvent(size_t i, size_t len)
    {
        std::vector<u_int8_t> ev(len);
        for (size_t b = 0; b < len; b++)
            ev[b] = static_cast<u_int8_t>((i * 31 + b) & 0xFF);
        return ev;
    }

    // turn the hook off whenever a test case exits, even on a failed REQUIRE
    struct FaultGuard {
        explicit FaultGuard(u_int32_t n) { Segmenter::setSendFaultEveryN(n); }
        ~FaultGuard() { Segmenter::setSendFaultEveryN(0); }
    };
}

BOOST_AUTO_TEST_SUITE(DPSegFaultTests)

// every 3rd attempt fails: with retransmit, every event arrives intact
BOOST_AUTO_TEST_CASE(DPSegFaultTest1)
{
    const u_int16_t port{19720};
    std::cout << "DPSegFaultTest1: every 3rd sendmsg() attempt fails with ENOBUFS, retransmit " <<
        (Segmenter::retransmitEnabled() ? "ON" : "OFF") << std::endl;

    auto reas = makeReassembler(port);
    EjfatURI uri(segUri(port), EjfatURI::TokenType::instance);
    Segmenter seg(uri, dataId, eventSrcId, makeSegFlags());
    auto res = seg.openAndStart();
    BOOST_REQUIRE_MESSAGE(!res.has_error(), "Segmenter openAndStart: " + (res.has_error() ? res.error().message() : ""s));

    const size_t eventLen{fragmentsPerEvent * seg.getMaxPldLen()};
    std::vector<std::vector<u_int8_t>> events;
    for (size_t i = 0; i < numEvents; i++)
        events.push_back(makeEvent(i, eventLen));

    u_int64_t injected{0};
    {
        FaultGuard guard(3);
        for (size_t i = 0; i < numEvents; i++)
        {
            // event numbers start at 1, 0 means 'use the internal counter'
            while (seg.addToSendQueue(events[i].data(), eventLen, i + 1).has_error())
                boost::this_thread::sleep_for(boost::chrono::milliseconds(1));
            // don't overrun the receive socket buffer
            boost::this_thread::sleep_for(boost::chrono::milliseconds(10));
        }
        seg.stopThreads();
        injected = Segmenter::getInjectedFaults();
    }

    auto stats = seg.getSendStats();
    std::cout << "injected=" << injected << " msgCnt=" << stats.msgCnt << " errCnt=" << stats.errCnt <<
        " unsentCnt=" << stats.unsentCnt << " retryCnt=" << stats.retryCnt << std::endl;

    const u_int64_t total{numEvents * fragmentsPerEvent};
    BOOST_CHECK(injected > 0);
    BOOST_CHECK_EQUAL(stats.msgCnt + stats.unsentCnt, total);

    if (Segmenter::retransmitEnabled())
    {
        // each injected failure was retried once and the retry went out
        BOOST_CHECK_EQUAL(stats.retryCnt, injected);
        BOOST_CHECK_EQUAL(stats.errCnt, 0u);
        BOOST_CHECK_EQUAL(stats.unsentCnt, 0u);
        BOOST_CHECK_EQUAL(stats.msgCnt, total);

        // every event arrives once and intact
        size_t received{0};
        for (size_t i = 0; i < numEvents; i++)
        {
            u_int8_t *eventBuf{nullptr};
            size_t len{0};
            EventNum_t eventNum{0};
            u_int16_t recDataId{0};
            auto recvRes = reas->recvEvent(&eventBuf, &len, &eventNum, &recDataId, 2000);
            if (recvRes.has_error() || recvRes.value() == -1 || eventBuf == nullptr)
                break;
            received++;
            BOOST_CHECK_EQUAL(len, eventLen);
            BOOST_CHECK(eventNum >= 1 && eventNum <= numEvents);
            if (len == eventLen && eventNum >= 1 && eventNum <= numEvents)
                BOOST_CHECK_MESSAGE(memcmp(eventBuf, events[eventNum - 1].data(), len) == 0,
                    "event " << eventNum << " is corrupted");
            delete[] eventBuf;
        }
        BOOST_CHECK_EQUAL(received, numEvents);

        // a duplicate fragment would start a new partial event that times out as a
        // reassembly loss, so wait past the event timeout before checking
        boost::this_thread::sleep_for(boost::chrono::milliseconds(1500));
        auto recvStats = reas->getStats();
        std::cout << "Reassembler: eventSuccess=" << recvStats.eventSuccess << " reassemblyLoss=" <<
            recvStats.reassemblyLoss << " enqueueLoss=" << recvStats.enqueueLoss << std::endl;
        BOOST_CHECK_EQUAL(recvStats.eventSuccess, numEvents);
        BOOST_CHECK_EQUAL(recvStats.reassemblyLoss, 0u);
        BOOST_CHECK_EQUAL(recvStats.enqueueLoss, 0u);
    }
    else
    {
        // no retries: each injected failure is final and abandons the rest of its event
        BOOST_CHECK_EQUAL(stats.retryCnt, 0u);
        BOOST_CHECK_EQUAL(stats.errCnt, injected);
        BOOST_CHECK(stats.unsentCnt >= stats.errCnt);
    }
}

// every attempt fails: each event gives up on its first datagram
BOOST_AUTO_TEST_CASE(DPSegFaultTest2)
{
    const u_int16_t port{19721};
    std::cout << "DPSegFaultTest2: every sendmsg() attempt fails with ENOBUFS, retransmit " <<
        (Segmenter::retransmitEnabled() ? "ON" : "OFF") << std::endl;

    EjfatURI uri(segUri(port), EjfatURI::TokenType::instance);
    Segmenter seg(uri, dataId, eventSrcId, makeSegFlags());
    auto res = seg.openAndStart();
    BOOST_REQUIRE_MESSAGE(!res.has_error(), "Segmenter openAndStart: " + (res.has_error() ? res.error().message() : ""s));

    const size_t eventLen{fragmentsPerEvent * seg.getMaxPldLen()};
    std::vector<u_int8_t> event(eventLen, 0x3C);

    u_int64_t injected{0};
    {
        FaultGuard guard(1);
        for (size_t i = 0; i < numEvents; i++)
        {
            while (seg.addToSendQueue(event.data(), eventLen).has_error())
                boost::this_thread::sleep_for(boost::chrono::milliseconds(1));
        }
        seg.stopThreads();
        injected = Segmenter::getInjectedFaults();
    }

    auto stats = seg.getSendStats();
    std::cout << "injected=" << injected << " msgCnt=" << stats.msgCnt << " errCnt=" << stats.errCnt <<
        " unsentCnt=" << stats.unsentCnt << " retryCnt=" << stats.retryCnt << std::endl;

    BOOST_CHECK_EQUAL(stats.msgCnt, 0u);
    BOOST_CHECK_EQUAL(stats.errCnt, numEvents);
    BOOST_CHECK_EQUAL(stats.unsentCnt, numEvents * fragmentsPerEvent);
    BOOST_CHECK_EQUAL(stats.lastErrno, ENOBUFS);
    if (Segmenter::retransmitEnabled())
    {
        BOOST_CHECK_EQUAL(stats.retryCnt, numEvents * maxSendRetries);
        BOOST_CHECK_EQUAL(injected, numEvents * (maxSendRetries + 1));
    }
    else
    {
        BOOST_CHECK_EQUAL(stats.retryCnt, 0u);
        BOOST_CHECK_EQUAL(injected, numEvents);
    }
}

// backpressure: a send thread that keeps retrying holds the only in-flight slot,
// so later events stay on the send queue until it fills up and addToSendQueue()
// reports it to the producer. Without the cap the dispatcher would keep handing
// events to the thread pool and the queue would never fill.
BOOST_AUTO_TEST_CASE(DPSegFaultTest3)
{
    if (not Segmenter::retransmitEnabled())
    {
        std::cout << "DPSegFaultTest3: skipped, needs -Dretransmit=true" << std::endl;
        return;
    }
    const u_int16_t port{19722};
    std::cout << "DPSegFaultTest3: retries hold the in-flight slot and the send queue fills" << std::endl;

    auto reas = makeReassembler(port);
    EjfatURI uri(segUri(port), EjfatURI::TokenType::instance);
    auto sflags = makeSegFlags();
    sflags.eventQueueSize = 8;
    sflags.maxInFlight = 1;
    // a stuck datagram is retried for about 2 seconds before its event is abandoned,
    // much longer than this test keeps the 'link' down
    sflags.maxSendRetries = 1000;
    sflags.retryBackoffUs = 2000;
    Segmenter seg(uri, dataId, eventSrcId, sflags);
    auto res = seg.openAndStart();
    BOOST_REQUIRE_MESSAGE(!res.has_error(), "Segmenter openAndStart: " + (res.has_error() ? res.error().message() : ""s));

    const size_t eventLen{fragmentsPerEvent * seg.getMaxPldLen()};
    std::vector<u_int8_t> event(eventLen, 0x7E);
    const size_t maxAttempts{4 * sflags.eventQueueSize};

    size_t enqueued{0};
    bool sawQueueFull{false};
    {
        FaultGuard guard(1);
        // the first event gets stuck retrying its first datagram
        BOOST_REQUIRE(!seg.addToSendQueue(event.data(), eventLen).has_error());
        enqueued++;
        for (int i = 0; (i < 2000) && (seg.getSendStats().retryCnt == 0); i++)
            boost::this_thread::sleep_for(boost::chrono::milliseconds(1));
        BOOST_REQUIRE_MESSAGE(seg.getSendStats().retryCnt > 0, "send thread never started retrying");

        // paced so that an uncapped dispatcher would keep the queue empty
        for (size_t i = 0; i < maxAttempts; i++)
        {
            auto addRes = seg.addToSendQueue(event.data(), eventLen);
            if (addRes.has_error())
            {
                BOOST_CHECK(addRes.error().code() == E2SARErrorc::MemoryError);
                sawQueueFull = true;
                break;
            }
            enqueued++;
            boost::this_thread::sleep_for(boost::chrono::milliseconds(1));
        }
        std::cout << "enqueued " << enqueued << " events before the send queue filled up" << std::endl;
        // the guard ends the 'outage': the stuck datagram goes out on its next retry
    }
    seg.stopThreads();

    auto stats = seg.getSendStats();
    std::cout << "msgCnt=" << stats.msgCnt << " errCnt=" << stats.errCnt << 
        " unsentCnt=" << stats.unsentCnt << " retryCnt=" << stats.retryCnt << std::endl;

    BOOST_CHECK(sawQueueFull);
    // the stuck event plus at most a full queue
    BOOST_CHECK(enqueued <= sflags.eventQueueSize + 1);
    BOOST_CHECK(stats.retryCnt > 0);
    // nothing was given up on, every event went out once
    BOOST_CHECK_EQUAL(stats.errCnt, 0u);
    BOOST_CHECK_EQUAL(stats.unsentCnt, 0u);
    BOOST_CHECK_EQUAL(stats.msgCnt, enqueued * fragmentsPerEvent);

    // wait past the event timeout so a duplicate would show up as a reassembly loss
    boost::this_thread::sleep_for(boost::chrono::milliseconds(1500));
    auto recvStats = reas->getStats();
    std::cout << "Reassembler: eventSuccess=" << recvStats.eventSuccess << " reassemblyLoss=" << 
        recvStats.reassemblyLoss << " enqueueLoss=" << recvStats.enqueueLoss << std::endl;
    BOOST_CHECK_EQUAL(recvStats.eventSuccess, enqueued);
    BOOST_CHECK_EQUAL(recvStats.reassemblyLoss, 0u);
}

BOOST_AUTO_TEST_SUITE_END()
