#define BOOST_TEST_MODULE DPReasBadHdrTests
#include <cstring>
#include <iostream>
#include <string>
#include <vector>
#include <boost/asio.hpp>
#include <boost/chrono.hpp>
#include <boost/thread/thread.hpp>
#include <boost/test/included/unit_test.hpp>

#include "e2sar.hpp"

using namespace e2sar;

// These tests feed hand-built LB+RE frames over a plain UDP socket to a
// Reassembler running without the control plane. Malformed frames must be
// discarded and counted in badHeaderDiscards without allocating, replacing
// or corrupting in-progress events. Note that without the checks in
// Reassembler::RecvThreadState::_processPacket() several of these frames
// overflow the event buffer, so a failure may show up as a crash.

namespace {
    // with CP off none of the URI except the data address is used
    const std::string reasUriString{"ejfat://useless@192.168.100.1:9876/lb/1?sync=192.168.0.1:12345&data=127.0.0.1"};
    // not used by other unit tests, which meson may run in parallel
    const u_int16_t listenPort{19700};
    const u_int16_t testDataId{0x0505};
    // short event timeout so the GC thread expires leftovers quickly
    const int eventTimeoutMs{200};

    Reassembler::ReassemblerFlags makeFlags()
    {
        Reassembler::ReassemblerFlags rflags;
        // with CP off the Reassembler expects the LB header in front of the RE header
        rflags.useCP = false;
        rflags.rcvSocketBufSize = 65536; // keep within Linux default rmem_max
        rflags.eventTimeout_ms = eventTimeoutMs;
        return rflags;
    }

    // LB+RE frame with the given RE header fields followed by payload
    std::vector<u_int8_t> makeFrame(EventNum_t eventNum, u_int32_t offset, u_int32_t length,
        const std::string &payload)
    {
        LBREHdr hdr(lbhdrVersion2);
        hdr.lbu.lb2.set(0, eventNum);
        hdr.re.set(testDataId, offset, length, eventNum);
        std::vector<u_int8_t> frame(sizeof(LBREHdr) + payload.size());
        memcpy(frame.data(), &hdr, sizeof(LBREHdr));
        memcpy(frame.data() + sizeof(LBREHdr), payload.data(), payload.size());
        return frame;
    }

    // sends each frame as one datagram to the Reassembler port on localhost
    class FrameSender
    {
        boost::asio::io_context ioc;
        boost::asio::ip::udp::socket sock;
        boost::asio::ip::udp::endpoint dst;
    public:
        FrameSender(): sock{ioc},
            dst{boost::asio::ip::make_address("127.0.0.1"), listenPort}
        {
            sock.open(boost::asio::ip::udp::v4());
        }

        void send(const std::vector<u_int8_t> &frame)
        {
            sock.send_to(boost::asio::buffer(frame), dst);
        }
    };

    // receive one event and check its number, data id and contents
    void expectEvent(Reassembler &reas, EventNum_t expectedNum, const std::string &expected)
    {
        u_int8_t *eventBuf{nullptr};
        size_t eventLen{0};
        EventNum_t eventNum{0};
        u_int16_t recDataId{0};

        auto res = reas.recvEvent(&eventBuf, &eventLen, &eventNum, &recDataId, 2000);
        BOOST_REQUIRE(!res.has_error());
        BOOST_REQUIRE_MESSAGE(res.value() == 0, "no event received, expected event " << expectedNum);
        BOOST_CHECK_EQUAL(eventNum, expectedNum);
        BOOST_CHECK_EQUAL(recDataId, testDataId);
        BOOST_CHECK_EQUAL(std::string(reinterpret_cast<char*>(eventBuf), eventLen), expected);
        delete[] eventBuf;
    }

    // give the GC thread time to expire anything left in progress, then
    // check that nothing was: rejected frames must not open events
    void expectNoLeftovers(Reassembler &reas, EventNum_t expectedSuccess)
    {
        boost::this_thread::sleep_for(boost::chrono::milliseconds(5 * eventTimeoutMs));

        auto stats = reas.getStats();
        BOOST_CHECK_EQUAL(stats.eventSuccess, expectedSuccess);
        BOOST_CHECK_EQUAL(stats.reassemblyLoss, 0u);
        BOOST_CHECK_EQUAL(stats.enqueueLoss, 0u);

        auto lostEvent = reas.get_LostEvent();
        BOOST_CHECK(lostEvent.has_error() && lostEvent.error().code() == E2SARErrorc::NotFound);
    }
}

BOOST_AUTO_TEST_SUITE(DPReasBadHdrTests)

// malformed frames are discarded, counted and don't open events
BOOST_AUTO_TEST_CASE(DPReasBadHdrTest1)
{
    std::cout << "DPReasBadHdrTest1: malformed frames are discarded and counted" << std::endl;

    try {
        EjfatURI reasUri(reasUriString, EjfatURI::TokenType::instance);
        Reassembler reas(reasUri, boost::asio::ip::make_address("127.0.0.1"), listenPort, 1, makeFlags());

        auto openRes = reas.openAndStart();
        BOOST_REQUIRE_MESSAGE(!openRes.has_error(), "Unable to start reassembler: " <<
            (openRes.has_error() ? openRes.error().message() : ""s));

        FrameSender sender;
        const std::string payload{"0123456789"};

        // shorter than the LB+RE headers
        auto shortFrame = makeFrame(1, 0, 100, payload);
        shortFrame.resize(20);
        sender.send(shortFrame);

        // headers only, no payload
        sender.send(makeFrame(2, 0, 100, ""));

        // wrong RE header version (existing check)
        auto badVersion = makeFrame(3, 0, 10, payload);
        badVersion[sizeof(LBHdrU)] = 0x20;
        sender.send(badVersion);

        // payload runs past the end of the event
        sender.send(makeFrame(4, 95, 100, payload));

        // zero-length event with a payload
        sender.send(makeFrame(5, 0, 0, payload));

        // offset + payload wraps around in 32-bit arithmetic
        sender.send(makeFrame(6, 0xFFFFFFFF, 100, payload));

        // a valid single-fragment event sent last; it arriving means all
        // the frames above have been processed by the (single) receive thread
        sender.send(makeFrame(8, 0, 10, "GOODEVENT!"));
        expectEvent(reas, 8, "GOODEVENT!");

        BOOST_CHECK_EQUAL(reas.getStats().badHeaderDiscards, 6u);

        expectNoLeftovers(reas, 1);
    }
    catch (E2SARException &ee) {
        BOOST_FAIL("Exception encountered: " << static_cast<std::string>(ee));
    }
}

// a rejected frame for an in-progress event leaves that event intact
BOOST_AUTO_TEST_CASE(DPReasBadHdrTest2)
{
    std::cout << "DPReasBadHdrTest2: rejected frames don't corrupt or replace in-progress events" << std::endl;

    try {
        EjfatURI reasUri(reasUriString, EjfatURI::TokenType::instance);
        Reassembler reas(reasUri, boost::asio::ip::make_address("127.0.0.1"), listenPort, 1, makeFlags());

        auto openRes = reas.openAndStart();
        BOOST_REQUIRE_MESSAGE(!openRes.has_error(), "Unable to start reassembler: " <<
            (openRes.has_error() ? openRes.error().message() : ""s));

        FrameSender sender;

        // event 7: a middle fragment disagrees on the event length. Its
        // offset and payload fit the 20-byte buffer, so only the length
        // consistency check keeps it from overwriting the second half
        sender.send(makeFrame(7, 0, 20, "aaaaaaaaaa"));
        sender.send(makeFrame(7, 10, 1000, "zzzzzzzzzz"));
        sender.send(makeFrame(7, 10, 20, "bbbbbbbbbb"));
        expectEvent(reas, 7, "aaaaaaaaaabbbbbbbbbb");

        // event 9: a malformed offset-0 fragment must be rejected before
        // it can replace the in-progress entry with a 5-byte event
        sender.send(makeFrame(9, 0, 20, "cccccccccc"));
        sender.send(makeFrame(9, 0, 5, "xxxxxxxxxx"));
        sender.send(makeFrame(9, 10, 20, "dddddddddd"));
        expectEvent(reas, 9, "ccccccccccdddddddddd");

        BOOST_CHECK_EQUAL(reas.getStats().badHeaderDiscards, 2u);

        expectNoLeftovers(reas, 2);
    }
    catch (E2SARException &ee) {
        BOOST_FAIL("Exception encountered: " << static_cast<std::string>(ee));
    }
}

BOOST_AUTO_TEST_SUITE_END()
