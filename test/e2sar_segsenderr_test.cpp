#define BOOST_TEST_MODULE DPSegSendErrTests
#include <stdlib.h>
#include <errno.h>
#include <iostream>
#include <vector>
#include <boost/chrono.hpp>
#include <boost/thread/thread.hpp>
#include <boost/test/included/unit_test.hpp>

#include "e2sar.hpp"

using namespace e2sar;

/**
 * Send-error accounting tests for the Segmenter (#203). They need no root and
 * no receiver: events go over connected sockets to a closed localhost port. The
 * first datagram on a socket triggers an ICMP port-unreachable, so a later send
 * on that socket fails with ECONNREFUSED and the rest of that event is abandoned.
 * When the ICMP arrives is up to the kernel, so the tests check the accounting
 * invariants rather than exact counts.
 *
 * Set E2SAR_TEST_OPT to an optimization name (sendmmsg, liburing_send) to run
 * the same tests on that send path.
 */

namespace {
    // nothing listens here
    const std::string segUriString{"ejfat://useless@192.168.100.1:9876/lb/1?sync=192.168.0.1:12345&data=127.0.0.1:19710"};
    const u_int16_t dataId{0x0505};
    const u_int32_t eventSrcId{0x11223344};
    const size_t numEvents{20};
    const size_t fragmentsPerEvent{10};

    Segmenter::SegmenterFlags makeFlags()
    {
        Segmenter::SegmenterFlags sflags;
        sflags.useCP = false; // no sync thread
        sflags.connectedSocket = true;
        sflags.mtu = 1500;
        sflags.numSendSockets = 2;
        sflags.sndSocketBufSize = 65536; // keep within Linux default wmem_max
        sflags.warmUpMs = 0;
        return sflags;
    }

    bool usingLiburing()
    {
        return Optimizations::isSelected(Optimizations::Code::liburing_send);
    }

    // on Linux the refused send reports ECONNREFUSED, except that a short sendmmsg()
    // count drops the error: then only the E2SAR error is recorded
    void checkLastError(const Segmenter::ReportedStats &stats)
    {
#ifdef __linux__
        if (Optimizations::isSelected(Optimizations::Code::sendmmsg))
            BOOST_CHECK(stats.lastErrno == ECONNREFUSED || stats.lastE2SARError == E2SARErrorc::SocketError);
        else
            BOOST_CHECK_EQUAL(stats.lastErrno, ECONNREFUSED);
#endif
    }
}

// select the send path requested through the environment, if any
struct SelectSendPath {
    SelectSendPath()
    {
        const char *opt = std::getenv("E2SAR_TEST_OPT");
        if (opt == nullptr)
            return;
        std::vector<std::string> opts{opt};
        auto res = Optimizations::select(opts);
        if (res.has_error())
        {
            std::cerr << "Unable to select optimization " << opt << ": " << res.error().message() << std::endl;
            std::exit(1);
        }
        std::cout << "Selected optimization " << opt << std::endl;
    }
};
BOOST_TEST_GLOBAL_FIXTURE(SelectSendPath);

BOOST_AUTO_TEST_SUITE(DPSegSendErrTests)

// blocking sendEvent(): every failed call is exactly one final failure
BOOST_AUTO_TEST_CASE(DPSegSendErrTest1)
{
    std::cout << "DPSegSendErrTest1: blocking sendEvent() to a closed port" << std::endl;

    if (usingLiburing())
    {
        // sendEvent() never reaps CQEs on the liburing path, errors would not be seen
        std::cout << "Skipped with liburing_send: sendEvent() doesn't reap completions" << std::endl;
        return;
    }

    EjfatURI uri(segUriString, EjfatURI::TokenType::instance);
    Segmenter seg(uri, dataId, eventSrcId, makeFlags());

    auto res = seg.openAndStart();
    BOOST_REQUIRE_MESSAGE(!res.has_error(), "openAndStart: " + (res.has_error() ? res.error().message() : ""s));

    const size_t eventLen{fragmentsPerEvent * seg.getMaxPldLen()};
    std::vector<u_int8_t> event(eventLen, 0xA5);

    size_t failedEvents{0};
    for (size_t i = 0; i < numEvents; i++)
    {
        auto sendRes = seg.sendEvent(event.data(), eventLen);
        if (sendRes.has_error())
            failedEvents++;
        // give the ICMP port-unreachable time to come back
        boost::this_thread::sleep_for(boost::chrono::milliseconds(5));
    }

    auto stats = seg.getSendStats();
    std::cout << "msgCnt=" << stats.msgCnt << " errCnt=" << stats.errCnt << " unsentCnt=" << stats.unsentCnt <<
        " retryCnt=" << stats.retryCnt << " lastErrno=" << stats.lastErrno << " (" << strerror(stats.lastErrno) << ")" <<
        " failed events=" << failedEvents << std::endl;

    BOOST_CHECK(stats.msgCnt > 0);
    BOOST_CHECK(stats.errCnt > 0);
    // each failed call is one final failure that abandons the rest of its event
    BOOST_CHECK_EQUAL(stats.errCnt, failedEvents);
    BOOST_CHECK(stats.unsentCnt >= stats.errCnt);
    // every datagram is either accepted or counted as unsent
    BOOST_CHECK_EQUAL(stats.msgCnt + stats.unsentCnt, numEvents * fragmentsPerEvent);
    // ECONNREFUSED is never retried
    BOOST_CHECK_EQUAL(stats.retryCnt, 0u);
    checkLastError(stats);
}

// events through the send queue, stats read after the queue is drained
BOOST_AUTO_TEST_CASE(DPSegSendErrTest2)
{
    std::cout << "DPSegSendErrTest2: queued events to a closed port" << std::endl;

    EjfatURI uri(segUriString, EjfatURI::TokenType::instance);
    Segmenter seg(uri, dataId, eventSrcId, makeFlags());

    auto res = seg.openAndStart();
    BOOST_REQUIRE_MESSAGE(!res.has_error(), "openAndStart: " + (res.has_error() ? res.error().message() : ""s));

    const size_t eventLen{fragmentsPerEvent * seg.getMaxPldLen()};
    std::vector<u_int8_t> event(eventLen, 0x5A);

    for (size_t i = 0; i < numEvents; i++)
    {
        while (seg.addToSendQueue(event.data(), eventLen).has_error())
            boost::this_thread::sleep_for(boost::chrono::milliseconds(1));
        boost::this_thread::sleep_for(boost::chrono::milliseconds(5));
    }
    // wait for the queue to drain and the send threads (and CQE reaping) to finish
    seg.stopThreads();

    auto stats = seg.getSendStats();
    std::cout << "msgCnt=" << stats.msgCnt << " errCnt=" << stats.errCnt << " unsentCnt=" << stats.unsentCnt <<
        " retryCnt=" << stats.retryCnt << " lastErrno=" << stats.lastErrno << " (" << strerror(stats.lastErrno) << ")" << std::endl;

    BOOST_CHECK(stats.msgCnt > 0);
    BOOST_CHECK(stats.errCnt > 0);
    BOOST_CHECK_EQUAL(stats.msgCnt + stats.unsentCnt, numEvents * fragmentsPerEvent);
    BOOST_CHECK_EQUAL(stats.retryCnt, 0u);
    if (usingLiburing())
        // until the liburing accounting moves to completion time, msgCnt counts
        // submitted datagrams and a failed CQE shows up only in errCnt
        BOOST_CHECK_EQUAL(stats.unsentCnt, 0u);
    else
        BOOST_CHECK(stats.unsentCnt >= stats.errCnt);
    checkLastError(stats);
}

BOOST_AUTO_TEST_SUITE_END()
