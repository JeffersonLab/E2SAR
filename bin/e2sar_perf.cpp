/**
 * In-memory performance estimator for E2SAR. Combined both sender and receiver code. 
 * A simplified iperf-like code to help evaluate E2SAR code.
 */

#include <signal.h>

#include <iostream>
#include <sstream>
#include <vector>
#include <boost/program_options.hpp>
#include <locale>

#include <boost/pool/pool.hpp>

#include "e2sar.hpp"

namespace po = boost::program_options;
namespace pt = boost::posix_time;
using namespace e2sar;

// app-level stats
std::atomic<u_int64_t> mangledEvents{0};
std::atomic<u_int64_t> receivedWithError{0};
// events that found the send queue full at least once (backpressure)
u_int64_t queueFullEvents{0};

// event payload
auto eventPldStart = "This is a start of event payload"s;
auto eventPldEnd = "...the end"s;

bool threadsRunning = true;
u_int16_t reportThreadSleepMs{1000};
Reassembler *reasPtr{nullptr};
Segmenter *segPtr{nullptr};
LBManager *lbmPtr{nullptr};
std::vector<std::string> senders;

void ctrlCHandler(int sig)
{
    std::cout << "Stopping threads" << std::endl;
    threadsRunning = false;
}

void shutDown()
{
    ctrlCHandler(0);
    boost::chrono::milliseconds duration(1000);
    boost::this_thread::sleep_for(duration);
    if (segPtr != nullptr) {
        // d-tor will stop the threads - it is important to do that before removing sender
        // to make sure outstanding data is sent out
        delete segPtr;
        if (lbmPtr != nullptr) {
            std::cout << "Removing senders: ";
            if (senders.size() > 0)
            {
                for (auto s: senders)
                    std::cout << s << " ";
                std::cout << std::endl;
                auto rmres = lbmPtr->removeSenders(senders);
                if (rmres.has_error()) 
                    std::cerr << "Unable to remove sender from list on exit: " << rmres.error().message() << std::endl;
            } else
            {
                auto rmres = lbmPtr->removeSenderSelf();
                std::cout << "self" << std::endl;
                if (rmres.has_error()) 
                    std::cerr << "Unable to remove auto-detected sender from list on exit: " << rmres.error().message() << std::endl;
            }
        }
    }
    if (reasPtr != nullptr)
    {
        std::cout << "Deregistering worker" << std::endl;
        auto deregres = reasPtr->deregisterWorker();
        if (deregres.has_error()) 
            std::cerr << "Unable to deregister worker on exit: " << deregres.error().message() << std::endl;
        reasPtr->stopThreads();

        // get per-fd stats
        auto fdStats = reasPtr->get_FDStats();
        if (fdStats.has_error())
            std::cout << "Unable to get per FD stats: " << fdStats.error().message() << std::endl;

        std::cout << "Port Stats: " << std::endl;
        size_t totalFragments{0};
        for (auto fds: fdStats.value())
        {
            totalFragments += fds.second;
            std::cout << "\tPort: " << fds.first << " Received: " << fds.second << std::endl;
        }
        std::cout << "Total: " << totalFragments << std::endl;
        delete reasPtr;
    }
    exit(0);
}

/* Function used to check that 'opt1' and 'opt2' are not specified
   at the same time. */
void conflicting_options(const po::variables_map &vm,
                         const std::string &opt1, const std::string &opt2)
{
    if (vm.count(opt1) && !vm[opt1].defaulted() && vm.count(opt2) && !vm[opt2].defaulted())
        throw std::logic_error(std::string("Conflicting options '") + opt1 + "' and '" + opt2 + "'.");
}

/* Function used to check that of 'for_what' is specified, then
   'required_option' is specified too. */
void option_dependency(const po::variables_map &vm,
                       const std::string &for_what, const std::string &required_option)
{
    if (vm.count(for_what) && !vm[for_what].defaulted())
        if (vm.count(required_option) == 0)
            throw std::logic_error(std::string("Option '") + for_what + "' requires option '" + required_option + "'.");
}

// callback
void freeBuffer(boost::any a) 
{
    auto p = boost::any_cast<u_int8_t*>(a);
    if (p != nullptr)
        free(p);
}

result<int> sendEvents(Segmenter &s, EventNum_t startEventNum, size_t numEvents, 
    size_t eventBufSize, u_int8_t* oneEventBuffer=nullptr) {

    // to help print large integers
    std::cout.imbue(std::locale(""));

    std::cout << "Event size is " << eventBufSize << " bytes or " << eventBufSize*8 << " bits" << std::endl;
    std::cout << "Sending " << numEvents << " event buffers" << std::endl;
    std::cout << "Using interface " << (s.getIntf() == "" ? "unknown"s : s.getIntf()) << std::endl;
    std::cout << "Using MTU " << s.getMTU() << std::endl;
    u_int64_t expectedFrames = static_cast<u_int64_t>(numEvents) * ((eventBufSize + s.getMTU() - getTotalHeaderLength(s.isUsingIPv6()) - 1)/ (s.getMTU() - getTotalHeaderLength(s.isUsingIPv6())));

    if (s.getMaxPldLen() < eventPldStart.size() + eventPldEnd.size())
        return E2SARErrorInfo{E2SARErrorc::LogicError, "MTU is too short to send needed payload"};

    // start threads, open sockets
    auto openRes = s.openAndStart();
    if (openRes.has_error())
        return openRes;

    auto sendStartTime = boost::chrono::high_resolution_clock::now();
    size_t evt = 0;

    u_int8_t* eventBuffer{nullptr}, *callbackPtr{nullptr};
    // there's ever one event buffer, given to us externally
    if (oneEventBuffer != nullptr)
    {
        eventBuffer = oneEventBuffer;
        // fill in the first part of the buffer with something meaningful and also the end
        memcpy(eventBuffer, eventPldStart.c_str(), eventPldStart.size());
        memcpy(eventBuffer + eventBufSize - eventPldEnd.size(), eventPldEnd.c_str(), eventPldEnd.size());
    }

    for(; (evt < numEvents) && threadsRunning; evt++)
    {
        // send the event

        // do malloc for each event
        if (oneEventBuffer == nullptr)
        {
            eventBuffer = static_cast<u_int8_t*>(malloc(eventBufSize));
            // fill in the first part of the buffer with something meaningful and also the end
            memcpy(eventBuffer, eventPldStart.c_str(), eventPldStart.size());
            memcpy(eventBuffer + eventBufSize - eventPldEnd.size(), eventPldEnd.c_str(), eventPldEnd.size());
            callbackPtr = eventBuffer;
        }

        // put on queue with a callback to free this buffer
        bool queueWasFull{false};
        while(threadsRunning)
        {
            // callbackPtr will be null by default and set to eventBuffer if oneEventBuffer wasn't passed in externally
            auto sendRes = s.addToSendQueue(eventBuffer, eventBufSize, evt, 0, 0,
                &freeBuffer, callbackPtr);
            if (sendRes.has_error()) 
            {
                if (sendRes.error().code() == E2SARErrorc::MemoryError)
                {
                    // unable to send, queue full, try again
                    queueWasFull = true;
                } else 
                {
                    std::cout << "Unexpected error submitting event into the queue: " << sendRes.error().message() << std::endl;
                }
            } else
                break;
        }
        if (queueWasFull)
            queueFullEvents++;
    }

    // measure this right after we exit the send loop
    while(threadsRunning)
    {
        auto stats = s.getSendStats();

        // check if we can exit - every datagram was either accepted by the
        // kernel or given up on
        if (stats.msgCnt + stats.unsentCnt >= expectedFrames)
            break;
    }
    auto sendEndTime = boost::chrono::high_resolution_clock::now();

    auto stats = s.getSendStats();
    if (expectedFrames > stats.msgCnt)
        std::cout << "WARNING: Fewer packets than expected have been sent (" << stats.msgCnt << " of " << 
            expectedFrames << ")." << std::endl;

    // packets sent are the ones accepted by the kernel (submitted, with liburing_send)
    std::cout << "Completed, " << stats.msgCnt << " packets sent, " << stats.errCnt << " errors, " <<
        stats.unsentCnt << " packets unsent, " << stats.retryCnt << " retries" << std::endl;
    std::cout << queueFullEvents << " of " << numEvents << " events waited for space in the send queue" << std::endl;
    if (stats.errCnt != 0)
    {
        if (stats.lastE2SARError != E2SARErrorc::NoError)
        {
            std::cout << "Last E2SARError code: " << make_error_code(stats.lastE2SARError).message() << std::endl;
        }
        else
            std::cout << "Last error encountered: " << strerror(stats.lastErrno) << std::endl;
    } 

    // estimate the goodput
    auto elapsedUsec = boost::chrono::duration_cast<boost::chrono::microseconds>(sendEndTime - sendStartTime);
    std::cout << "Elapsed usecs: " << elapsedUsec << std::endl;
    // *8 for bits, *1000 to convert to Gbps
    std::cout << "Estimated effective throughput (Gbps): " << 
        (stats.msgCnt * s.getMTU() * 8.0) / (elapsedUsec.count() * 1000) << std::endl;

    std::cout << "Estimated goodput (Gbps): " <<
        (evt * eventBufSize * 8.0) / (elapsedUsec.count() * 1000) << std::endl;

    return 0;
}

result<int> prepareToReceive(Reassembler &r)
{
    // register the worker (will be NOOP if withCP is set to false)
    std::cout << "Getting hostname ... " << std::flush;
    auto hostname_res = NetUtil::getHostName();
    if (hostname_res.has_error()) 
    {
        return E2SARErrorInfo{hostname_res.error().code(), hostname_res.error().message()};
    }
    std::cout << "done" << std::endl;
    
    std::cout << "Registering the worker " << hostname_res.value() << " ... " << std::flush;
    auto regres = r.registerWorker(hostname_res.value());
    if (regres.has_error())
    {
        return E2SARErrorInfo{E2SARErrorc::RPCError, 
            "Unable to register worker node due to " + regres.error().message()};
    }
    std::cout << "done" << std::endl;

    // NOTE: if we switch the order of registerWorker and openAndStart
    // you get into a race condition where the sendState thread starts and tries
    // to send queue updates, however session token is not yet available...
    auto openRes = r.openAndStart();
    if (openRes.has_error())
        return openRes;

    return 0;
}

int recvEvents(Reassembler *r, int *durationSec) {

    u_int8_t *evtBuf{nullptr};
    size_t evtSize;
    EventNum_t evtNum;
    u_int16_t dataId;

    // to help print large integers
    std::cout.imbue(std::locale(""));

    auto nowT = boost::chrono::steady_clock::now();

    // receive loop
    while(threadsRunning)
    {
        auto getEvtRes = r->recvEvent(&evtBuf, &evtSize, &evtNum, &dataId, 1000);

        auto nextTimeT = boost::chrono::steady_clock::now();

        if ((*durationSec != 0) && (nextTimeT - nowT > boost::chrono::seconds(*durationSec)))
            break;

        if (getEvtRes.has_error())
        {
            receivedWithError++;
            continue;
        }

        if (getEvtRes.value() == -1)
            continue;

        if (memcmp(evtBuf, eventPldStart.c_str(), eventPldStart.size() - 1) || 
            memcmp(evtBuf + evtSize - eventPldEnd.size(), eventPldEnd.c_str(), eventPldEnd.size() - 1))
            mangledEvents++;

        delete[] evtBuf;
        evtBuf = nullptr;
    }
    std::cout << "Completed" << std::endl;
    return 0;
}

void recvStatsThread(Reassembler *r)
{
    std::vector<boost::tuple<EventNum_t, u_int16_t, size_t>> lostEvents;

    // wait to start reporting
    boost::chrono::milliseconds duration(1000);
    boost::this_thread::sleep_for(duration);

    while(threadsRunning)
    {
        auto nowT = boost::chrono::high_resolution_clock::now();

        auto stats = r->getStats();

        while(true)
        {
            auto res = r->get_LostEvent();
            if (res.has_error())
                break;
            lostEvents.push_back(res.value());
        }

        BOOST_MLL_START(stat);
        BOOST_MLL_LOG(stat) << "Stats:" << std::endl;
        BOOST_MLL_LOG(stat) << "\tTotal Bytes: " << stats.totalBytes << std::endl;
        BOOST_MLL_LOG(stat) << "\tTotal Packets: " << stats.totalPackets << std::endl;
        BOOST_MLL_LOG(stat) << "\tBad RE Header Discards: " << stats.badHeaderDiscards << std::endl;
        BOOST_MLL_LOG(stat) << "\tEvents Received: " << stats.eventSuccess << std::endl;
        BOOST_MLL_LOG(stat) << "\tEvents Mangled: " << mangledEvents << std::endl;
        BOOST_MLL_LOG(stat) << "\tEvents Lost in reassembly: " << stats.reassemblyLoss << std::endl;
        BOOST_MLL_LOG(stat) << "\tEvents Lost in enqueue: " << stats.enqueueLoss << std::endl;
        BOOST_MLL_LOG(stat) << "\tData Errors: " << stats.dataErrCnt << std::endl;
        if (stats.dataErrCnt > 0)
            BOOST_MLL_LOG(stat) << "\tLast Data Error: " << strerror(stats.lastErrno) << std::endl;
        BOOST_MLL_LOG(stat) << "\tgRPC Errors: " << stats.grpcErrCnt << std::endl;
        if (stats.lastE2SARError != E2SARErrorc::NoError)
            BOOST_MLL_LOG(stat) << "\tLast E2SARError code: " << make_error_code(stats.lastE2SARError).message() << std::endl;

        BOOST_MLL_LOG(stat) << "\tEvents lost so far (<Evt ID:Data ID/num frags rcvd>): ";
        for(auto evt: lostEvents)
        {
            BOOST_MLL_LOG(stat) << "<" << evt.get<0>() << ":" << evt.get<1>() << "/" << evt.get<2>() << "> ";
        }
        //std::cout << std::endl;
        BOOST_MLL_STOP(stat);

        auto until = nowT + boost::chrono::milliseconds(reportThreadSleepMs);
        boost::this_thread::sleep_until(until);
    }
}

int main(int argc, char **argv)
{
    po::options_description od("Command-line options");

    auto opts = od.add_options()("help,h", "show this help message");

    size_t numEvents{0};
    EventNum_t startingEventNum{0};
    size_t eventBufferSize;
    u_int16_t mtu;
    u_int32_t eventSourceId;
    u_int16_t dataId;
    unsigned int lbHdrVer;
    size_t numThreads, numSockets, readThreads;
    float rateGbps;
    int sockBufSize;
    int durationSec;
    bool withCP, smooth, autoIP, validate, quiet, dpv6, realmalloc;
    std::string sndrcvIP;
    std::string iniFile;
    u_int16_t recvStartPort;
    std::vector<int> coreList;
    std::vector<std::string> optimizations;
    int numaNode;
    int eventTimeoutMS;
    unsigned int rcvIovecSize;
    u_int32_t maxSendRetries;
    u_int32_t retryBackoffUs;
    size_t maxInFlight;

    // define a simple clog-based logger
    defineClogLogger();

    // parameters
    opts("send,s", "send traffic");
    opts("recv,r", "receive traffic");

    opts("length,l", po::value<size_t>(&eventBufferSize)->default_value(1024*1024), "event buffer length (defaults to 1024^2) [s]");
    opts("uri,u", po::value<std::string>(), "specify EJFAT_URI on the command-line instead of the environment variable");
    opts("num,n", po::value<size_t>(&numEvents)->default_value(10), "number of event buffers to send (defaults to 10) [s]");
    opts("enum,e", po::value<EventNum_t>(&startingEventNum)->default_value(0), "starting event number (defaults to 0) [s]");
    opts("mtu,m", po::value<u_int16_t>(&mtu)->default_value(1500), "MTU (default 1500) [s]");
    opts("src", po::value<u_int32_t>(&eventSourceId)->default_value(1234), "Event source (default 1234) [s]");
    opts("dataid", po::value<u_int16_t>(&dataId)->default_value(4321), "Data id (default 4321) [s]");
    opts("lbhdrversion", po::value<unsigned int>(&lbHdrVer)->default_value(2), "LB Header version (2 or 3, 2 is default) [s]");
    opts("threads", po::value<size_t>(&numThreads)->default_value(1), "number of receive threads (defaults to 1) [r]");
    opts("sockets", po::value<size_t>(&numSockets)->default_value(4), "number of send sockets (defaults to 4) [r]");
    opts("rate", po::value<float>(&rateGbps)->default_value(1.0), "send rate in Gbps (defaults to 1.0, negative value means no limit)");
    opts("rateGbps", po::value<float>(&rateGbps), "send rate in Gbps (alias for --rate)");
    opts("period,p", po::value<u_int16_t>(&reportThreadSleepMs)->default_value(1000), "receive side reporting thread sleep period in ms (defaults to 1000) [r]");
    opts("bufsize,b", po::value<int>(&sockBufSize)->default_value(1024*1024*3), "send or receive socket buffer size (default to 3MB)");
    opts("duration,d", po::value<int>(&durationSec)->default_value(0), "duration for receiver to run for (defaults to 0 - until Ctrl-C is pressed)[s]");
    opts("withcp,c", po::bool_switch()->default_value(false), "enable control plane interactions");
    opts("ini,i", po::value<std::string>(&iniFile)->default_value(""), "INI file to initialize SegmenterFlags [s] or ReassemblerFlags [r]."
        " Values found in the file override --withcp, --mtu, --sockets, --novalidate, --ip[46] and --bufsize");
    opts("ip", po::value<std::string>(&sndrcvIP)->default_value(""), "IP address (IPv4 or IPv6) from which sender sends from or on which receiver listens (conflicts with --autoip) [s,r]");
    opts("port", po::value<u_int16_t>(&recvStartPort)->default_value(10000), "Starting UDP port number on which receiver listens. Defaults to 10000. [r] ");
    opts("ipv6,6", "force using IPv6 control plane address if URI specifies hostname (disables cert validation) [s,r]");
    opts("ipv4,4", "force using IPv4 control plane address if URI specifies hostname (disables cert validation) [s,r]");
    opts("dpv6", po::bool_switch()->default_value(false), "use IPv6 in the dataplane when initializing segmenter [s]. Assumes EJFAT_URI contains an IPv6 'data' address");
    opts("syncv6", po::bool_switch()->default_value(false), "use IPv6 sync address (default is IPv4 regardless of dataplane family) [s]");
    opts("novalidate,v", po::bool_switch()->default_value(false), "don't validate server certificate [s,r]");
    opts("autoip", po::bool_switch()->default_value(false), "auto-detect dataplane outgoing ip address (conflicts with --ip; doesn't work for reassembler in back-to-back testing) [s,r]");
    opts("deq", po::value<size_t>(&readThreads)->default_value(1), "number of event dequeue threads in receiver (defaults to 1) [r]");
    opts("cores", po::value<std::vector<int>>(&coreList)->multitoken(), "optional list of cores to bind sender or receiver threads to; number of receiver threads is equal to the number of cores [s,r]");
    opts("optimize,o", po::value<std::vector<std::string>>(&optimizations)->multitoken(), "a list of optimizations to turn on [s,r]");
    opts("numa", po::value<int>(&numaNode)->default_value(-1), "bind all memory allocation to this NUMA node (if >= 0) [s,r]");
    opts("smooth", po::bool_switch()->default_value(false), "use smooth shaping in the sender (only works without optimizations and at low sub 3-5Gbps rates!) [s]");
    opts("timeout", po::value<int>(&eventTimeoutMS)->default_value(500), "event timeout on reassembly in MS [r]");
    opts("quiet,q", po::bool_switch()->default_value(false), "quiet, do not print intermediate lost event statistics [r]");
    opts("realmalloc", po::bool_switch()->default_value(false), "use real mallocs to allocate event buffers, rather than reusing a buffer [s]");
    opts("rcviovecsize", po::value<unsigned int>(&rcvIovecSize)->default_value(100), "if using recvmmsg optimization, this many packets will be received at once [r]");
    opts("retries", po::value<u_int32_t>(&maxSendRetries)->default_value(20), "times a datagram rejected by the kernel (e.g. ENOBUFS) is sent again before its event is abandoned "
        "(defaults to 20; only with -Dretransmit=true builds and without sendmmsg/liburing_send) [s]");
    opts("retry-backoff", po::value<u_int32_t>(&retryBackoffUs)->default_value(200), "sleep between send retries in microseconds (defaults to 200; only with -Dretransmit=true builds) [s]");
    opts("max-inflight", po::value<size_t>(&maxInFlight)->default_value(0), "most events handed to the send threads at a time, 0 means one per send socket "
        "(defaults to 0; only with -Dretransmit=true builds) [s]");


    po::variables_map vm;

    try {
        po::store(po::parse_command_line(argc, argv, od), vm);
        po::notify(vm);
    } catch (const boost::program_options::error &e) {
        std::cout << "Unable to parse command line: " << e.what() << std::endl;
        return -1;
    }

    try
    {
        conflicting_options(vm, "send", "recv");
        conflicting_options(vm, "recv", "num");
        conflicting_options(vm, "recv", "enum");
        conflicting_options(vm, "recv", "length");
        conflicting_options(vm, "recv", "mtu");
        conflicting_options(vm, "recv", "src");
        conflicting_options(vm, "recv", "dataid");
        conflicting_options(vm, "recv", "rate");
        conflicting_options(vm, "send", "threads");
        conflicting_options(vm, "send", "period");
        conflicting_options(vm, "ipv4", "ipv6");
        conflicting_options(vm, "recv", "syncv6");
        conflicting_options(vm, "send", "quiet");
        conflicting_options(vm, "send", "rcviovecsize");
        option_dependency(vm, "recv", "ip");
        option_dependency(vm, "recv", "port");
        option_dependency(vm, "send", "ip");
        conflicting_options(vm, "recv", "smooth");
        conflicting_options(vm, "send", "timeout");
        conflicting_options(vm, "rate", "rateGbps");
        // these are optional
        conflicting_options(vm, "send", "duration");
        conflicting_options(vm, "send", "port");
        conflicting_options(vm, "deq", "send");
        conflicting_options(vm, "cores", "threads");
        conflicting_options(vm, "cores", "sockets");
        conflicting_options(vm, "recv", "lbhdrversion");
    }
    catch (const std::logic_error &le)
    {
        std::cerr << "Error processing command-line options: " << le.what() << std::endl;
        return -1;
    }

    // for ctrl-C
    signal(SIGINT, ctrlCHandler);

    std::cout << "E2SAR Version:                 " << get_Version() << std::endl;
    std::cout << "E2SAR Available Optimizations: " << 
        concatWithSeparator(Optimizations::availableAsStrings()) << std::endl;
    
    if (vm.count("help"))
    {
        std::cout << od << std::endl;

        std::cout << std::endl;

        std::cout << "A trivial loopback invocation sending 10 1MB events at 1Gbps looks like this" << std::endl;
        std::cout << "(start the receiver first, stop it with Ctrl-C when done): " << std::endl;
        std::cout << "Receiver: e2sar_perf --ip '127.0.0.1' -r -u 'ejfat://token@127.0.0.1:18020/lb/36?data=127.0.0.1:10000-10003'" << std::endl;
        std::cout << "Sender:   e2sar_perf --ip '127.0.0.1' -s -u 'ejfat://token@127.0.0.1:18020/lb/36?data=127.0.0.1:10000-10003' --rate 1" << std::endl;
        return 0;
    }

    auto ropt = Optimizations::select(optimizations);
    if (ropt.has_error())
    {
        std::cerr << ropt.error().message() << std::endl;
        return -1;
    }
    std::cout << "E2SAR Selected Optimizations:  " << 
        concatWithSeparator(Optimizations::selectedAsStrings()) << std::endl;

    // deal with NUMA memory binding before going further
    if (numaNode >= 0)
    {
        auto numaRes = Affinity::setNUMABind(numaNode);
        if (numaRes.has_error())
        {
            std::cerr << "Unable to bind to specified NUMA node: " << numaRes.error().message() << std::endl;
            return -1;
        }
    }

    withCP = vm["withcp"].as<bool>();
    autoIP = vm["autoip"].as<bool>();
    smooth = vm["smooth"].as<bool>();
    validate = not vm["novalidate"].as<bool>();
    quiet = vm["quiet"].as<bool>();
    dpv6 = vm["dpv6"].as<bool>();
    realmalloc = vm["realmalloc"].as<bool>();

    if (not autoIP and (vm["ip"].as<std::string>().length() == 0))
    {
        std::cerr << "One of --ip or --autoip must be specified. --autoip attempts to auto-detect the address" <<
            " of the outgoing or incoming interface using 'data=' portion of the EJFAT_URI" << std::endl;
        return -1;
    }

    bool preferV6 = false;
    if (vm.count("ipv6"))
    {
        preferV6 = true;
    }

    // if ipv4 or ipv6 requested explicitly
    bool preferHostAddr = false;
    if (vm.count("ipv6") || vm.count("ipv4"))
        preferHostAddr = true;

    if (rateGbps < 0. and smooth)
    {
        std::cerr << "Smoothing turned on, while the rate is unlimited." << std::endl;
        return -1;
    }
    // make sure the token is interpreted as the correct type, depending on the call
    EjfatURI::TokenType tt{EjfatURI::TokenType::instance};

    std::string ejfat_uri;
    if (vm.count("send") || vm.count("recv")) 
    {
        auto uri_r = (vm.count("uri") ? EjfatURI::getFromString(vm["uri"].as<std::string>(), tt, preferV6) : 
            EjfatURI::getFromEnv("EJFAT_URI"s, tt, preferV6));
        if (uri_r.has_error())
        {
            std::cerr << "Error in parsing URI from command-line, error "s + uri_r.error().message() << std::endl;
            return -1;
        }
        auto uri = uri_r.value();
        if (vm.count("send")) {
            Segmenter::SegmenterFlags sflags;
            if (!iniFile.empty())
            {
                std::cout << "Loading SegmenterFlags from " << iniFile << std::endl;
                auto sflagsRes = Segmenter::SegmenterFlags::getFromINI(iniFile);
                if (sflagsRes.has_error())
                {
                    std::cerr << "Unable to parse SegmenterFlags INI file " << iniFile << std::endl;
                    return -1;
                }
                sflags = sflagsRes.value();
                // deal with command-line overrides
                if (not vm["withcp"].defaulted())
                    sflags.useCP = withCP;
                if (not vm["mtu"].defaulted())
                    sflags.mtu = mtu;
                if (not vm["bufsize"].defaulted())
                    sflags.sndSocketBufSize = sockBufSize;
                if (not vm["sockets"].defaulted())
                    sflags.numSendSockets = numSockets;
                if (not vm["rate"].defaulted())
                    sflags.rateGbps = rateGbps;
                if (not vm["smooth"].defaulted())
                    sflags.smooth = smooth;
                if (not vm["lbhdrversion"].defaulted())
                    sflags.lbHdrVersion = lbHdrVer;
                if (not vm["dpv6"].defaulted())
                    sflags.dpV6 = dpv6;
                if (not vm["syncv6"].defaulted())
                    sflags.syncV6 = vm["syncv6"].as<bool>();
                if (not vm["retries"].defaulted())
                    sflags.maxSendRetries = maxSendRetries;
                if (not vm["retry-backoff"].defaulted())
                    sflags.retryBackoffUs = retryBackoffUs;
                if (not vm["max-inflight"].defaulted())
                    sflags.maxInFlight = maxInFlight;
            } else {
                sflags.useCP = withCP;
                sflags.mtu = mtu;
                sflags.sndSocketBufSize = sockBufSize;
                sflags.numSendSockets = numSockets;
                sflags.rateGbps = rateGbps;
                sflags.smooth = smooth;
                sflags.lbHdrVersion = lbHdrVer;
                sflags.dpV6 = dpv6;
                sflags.syncV6 = vm["syncv6"].as<bool>();
                sflags.maxSendRetries = maxSendRetries;
                sflags.retryBackoffUs = retryBackoffUs;
                sflags.maxInFlight = maxInFlight;
            }

            // retransmission settings only matter in -Dretransmit=true builds
            if (not Segmenter::retransmitEnabled() && 
                (not vm["retries"].defaulted() || not vm["retry-backoff"].defaulted() || not vm["max-inflight"].defaulted()))
                std::cout << "WARNING: this E2SAR build has no retransmission (-Dretransmit=true), "
                    "--retries, --retry-backoff and --max-inflight are ignored" << std::endl;
            if (Segmenter::retransmitEnabled() && 
                (Optimizations::isSelected(Optimizations::Code::sendmmsg) || 
                 Optimizations::isSelected(Optimizations::Code::liburing_send)))
                std::cout << "WARNING: retransmission only covers the default sendmsg send path, "
                    "failed sends with sendmmsg or liburing_send are counted but not retried" << std::endl;

            // if using control plane
            if (sflags.useCP)
            {
                std::cout << "Adding senders to LB: " << std::flush;
                // create LBManager
                lbmPtr = new LBManager(uri, validate, preferHostAddr);

                // register senders
                if (not autoIP)
                {
                    if (NetUtil::isNonRoutable(sndrcvIP))
                        std::cerr << "WARNING: '" << sndrcvIP << "' appears to be a non-routable (private/loopback/link-local) address" << std::endl;
                    senders.push_back(sndrcvIP);
                    for (auto s: senders)
                        std::cout << s << " ";
                    std::cout <<  "... " << std::flush;
                    auto addres = lbmPtr->addSenders(senders);
                    if (addres.has_error()) 
                    {
                        std::cerr << "Unable to add a sender due to error " << addres.error().message() 
                            << ", exiting" << std::endl;
                        return -1;
                    }
                } else
                {
                    std::cout << "autodetected ... " << std::flush;
                    auto addres = lbmPtr->addSenderSelf();
                    if (addres.has_error()) 
                    {
                        std::cerr << "Unable to add a auto-detected sender address due to error " << addres.error().message() 
                            << ", exiting" << std::endl;
                        return -1;
                    }
                }
                std::cout << "done" << std::endl;
            }

            std::cout << "Control plane:                 " << (sflags.useCP ? "ON" : "OFF") << std::endl;
            std::cout << "Per frame rate smoothing:      " << (sflags.smooth ? "ON" : "OFF") << std::endl;
            std::cout << "Thread assignment to cores:    " << (vm.count("cores") ? "ON" : "OFF") << std::endl;
            std::cout << "Sending sockets/threads:       " << sflags.numSendSockets << std::endl;
            std::cout << "Explicit NUMA memory binding:  " << (numaNode >= 0 ? "ON" : "OFF") << std::endl;
            std::cout << "Using LB Header Version:       " << sflags.lbHdrVersion << std::endl;
            std::cout << "Send retransmission:           ";
            if (Segmenter::retransmitEnabled())
                std::cout << "ON (up to " << sflags.maxSendRetries << " retries " << sflags.retryBackoffUs << " usec apart, " <<
                    "up to " << (sflags.maxInFlight == 0 ? sflags.numSendSockets : sflags.maxInFlight) << " events in flight)" << std::endl;
            else
                std::cout << "OFF (not built with -Dretransmit=true)" << std::endl;

            std::cout << "Sending average bit rate is:   ";
            if (sflags.rateGbps > 0.) 
            {
                std::cout << sflags.rateGbps << " Gbps ";
                if (sflags.smooth)
                    std::cout << "(smoothed out with per send thread rate " << sflags.rateGbps/sflags.numSendSockets << " Gbps)";
                else
                    std::cout << "(with " << eventBufferSize << " B line-rate bursts)";
            } else
                std::cout << "unlimited";
            std::cout << std::endl;

            if (sflags.rateGbps > 0.)
                // same computation Segmenter does
                std::cout << "Inter-event sleep (usec) is:   " << static_cast<int64_t>(eventBufferSize*8/(sflags.rateGbps * 1000)) << std::endl;

            std::cout << (sflags.useCP ? "*** Make sure the LB has been reserved and the URI reflects the reserved instance information." :
                "*** Make sure the URI reflects proper data address, other parts are ignored.") << std::endl;

            // allocate one event buffer if needed (default), otherwise senEvents will do malloc per-event
            u_int8_t* oneEventBuffer{nullptr};
            if (not realmalloc)
                oneEventBuffer = static_cast<u_int8_t*>(malloc(eventBufferSize));
            try {
                if (vm.count("cores"))
                    segPtr = new Segmenter(uri, dataId, eventSourceId, coreList, sflags);
                else
                    segPtr = new Segmenter(uri, dataId, eventSourceId, sflags);

                auto res = sendEvents(*segPtr, startingEventNum, numEvents, eventBufferSize, oneEventBuffer);

                if (res.has_error()) {
                    std::cerr << "Segmenter encountered an error: " << res.error().message() << std::endl;
                }
            } catch (E2SARException &e) {
                std::cerr << "Unable to create segmenter: " << static_cast<std::string>(e) << std::endl;
            }
            shutDown();
            // safe to free the one event buffer if used
            if (not realmalloc)
                free(oneEventBuffer);
        } else if (vm.count("recv")) {
            Reassembler::ReassemblerFlags rflags;

            if (!iniFile.empty())
            {
                std::cout << "Loading ReassemblerFlags from " << iniFile << std::endl;
                auto rflagsRes = Reassembler::ReassemblerFlags::getFromINI(iniFile);
                if (rflagsRes.has_error())
                {
                    std::cerr << "Unable to parse ReassemblerFlags INI file " << iniFile << std::endl;
                    return -1;
                }
                rflags = rflagsRes.value();
                // deal with command-line overrides
                if (not vm["withcp"].defaulted())
                {
                    rflags.useCP = withCP;
                }
                if (not vm["bufsize"].defaulted()) 
                    rflags.rcvSocketBufSize = sockBufSize;
                if (not vm["ipv6"].defaulted() || not vm["ipv4"].defaulted())
                    rflags.useHostAddress = preferHostAddr;
                if (not vm["novalidate"].defaulted())
                    rflags.validateCert = validate;
                if (not vm["timeout"].defaulted())
                    rflags.eventTimeout_ms = eventTimeoutMS;
                if (not vm["rcviovecsize"].defaulted())
                    rflags.rcvIovecSize = rcvIovecSize;
            } else 
            {
                rflags.useCP = withCP;
                rflags.rcvSocketBufSize = sockBufSize;
                rflags.useHostAddress = preferHostAddr;
                rflags.validateCert = validate;
                rflags.eventTimeout_ms = eventTimeoutMS;
                rflags.rcvIovecSize = rcvIovecSize;
            }
            std::cout << "Control plane:                 " << (rflags.useCP ? "ON" : "OFF") << std::endl;
            std::cout << "Thread assignment to cores:    " << (vm.count("cores") ? "ON" : "OFF") << std::endl;
            std::cout << "Explicit NUMA memory binding:  " << (numaNode >= 0 ? "ON" : "OFF") << std::endl;
            std::cout << "Event reassembly timeout (ms): " << rflags.eventTimeout_ms << std::endl;
            std::cout << "Will run for:                  " << (durationSec ? std::to_string(durationSec) + " sec": "until Ctrl-C") << std::endl;

            try {

                if (not autoIP and rflags.useCP and NetUtil::isNonRoutable(sndrcvIP))
                    std::cerr << "WARNING: '" << sndrcvIP << "' appears to be a non-routable (private/loopback/link-local) address" << std::endl;

                if (vm.count("cores"))
                {
                    if (not autoIP)
                    {
                        ip::address ip = ip::make_address(sndrcvIP);
                        reasPtr = new Reassembler(uri, ip, recvStartPort, coreList, rflags);
                    }
                    else
                        reasPtr = new Reassembler(uri, recvStartPort, coreList, rflags, dpv6);
                } else
                {
                    if (not autoIP)
                    {
                        ip::address ip = ip::make_address(sndrcvIP);
                        reasPtr = new Reassembler(uri, ip, recvStartPort, numThreads, rflags);
                    }
                    else
                        reasPtr = new Reassembler(uri, recvStartPort, numThreads, rflags, dpv6);
                }

                std::cout << "Using IP address:              " << reasPtr->get_dataIP() << std::endl;
                std::cout << "Receiving on ports:            " << reasPtr->get_recvPorts().first << ":" << reasPtr->get_recvPorts().second << std::endl;
                std::cout << (rflags.useCP ? "*** Make sure the LB has been reserved and the URI reflects the reserved instance information." :
                    "*** Make sure the URI reflects proper data address, other parts are ignored.") << std::endl;

                // don't start recv stats thread if told to be quiet - reduces debugging output
                if (not quiet)
                    boost::thread statT(&recvStatsThread, reasPtr);
                auto res = prepareToReceive(*reasPtr);

                if (res.has_error()) {
                    std::cerr << "Reassembler encountered an error: " << res.error().message() << std::endl;
                    shutDown();
                    exit(-1);
                }
                // start dequeue read threads
                boost::thread lastThread;
                for(size_t i=0; i < readThreads; i++)
                {
                    boost::thread syncT(recvEvents, reasPtr, &durationSec);
                    lastThread = std::move(syncT);
                }
                // join the last one
                lastThread.join();
                // unregister/stop threads as needed
                shutDown();
            } catch (E2SARException &e) {
                std::cerr << "Unable to create reassembler: " << static_cast<std::string>(e) << std::endl;
                shutDown();
                exit(-1);
            }
        }
    } else
        // print help
        std::cout << od << std::endl;
}