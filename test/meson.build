e2sartest = executable('e2sar_test', 'e2sar_test.cpp',
                       include_directories : inc,
                       link_with : libe2sar,
		       link_args: linker_flags,
                       dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])

boosttest = executable('boost_test', 'boost_test.cpp',
                       include_directories: inc,
                       dependencies: [boost_dep, thread_dep, protobuf_dep])

boostlogtest = executable('boost_log_test', 'test_boost_log.cpp',
                       include_directories: inc,
                       dependencies: [boost_dep, thread_dep, protobuf_dep])

memtest = executable('memtest', 'mem_tests.cpp',
                        include_directories: inc,
                        dependencies: [boost_dep])

e2sar_uri_test = executable('e2sar_uri_test', 'e2sar_uri_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		       	    link_args: linker_flags,
                            dependencies: [boost_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])

e2sar_lbcp_test = executable('e2sar_lbcp_test', 'e2sar_lbcp_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		            link_args: linker_flags,
                            dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, stdcppfs_dep, grpc_hdr_dep])

e2sar_lbcp_live_test = executable('e2sar_lbcp_live_test', 'e2sar_lbcp_live_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		            link_args: linker_flags,
                            dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])

e2sar_sync_test = executable('e2sar_sync_test', 'e2sar_sync_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		            link_args: linker_flags,
                            dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])

e2sar_sync_live_test = executable('e2sar_sync_live_test', 'e2sar_sync_live_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		            link_args: linker_flags,
                            dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])

e2sar_seg_test = executable('e2sar_seg_test', 'e2sar_seg_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		            link_args: linker_flags,
                            dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])

e2sar_seg_live_test = executable('e2sar_seg_live_test', 'e2sar_seg_live_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		            link_args: linker_flags,
                            dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])

e2sar_reas_live_test = executable('e2sar_reas_live_test', 'e2sar_reas_live_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		            link_args: linker_flags,
                            dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])

e2sar_reas_test = executable('e2sar_reas_test', 'e2sar_reas_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		            link_args: linker_flags,
                            dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])

e2sar_rcvbadhdr_test = executable('e2sar_rcvbadhdr_test', 'e2sar_rcvbadhdr_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		            link_args: linker_flags,
                            dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])

e2sar_segsenderr_test = executable('e2sar_segsenderr_test', 'e2sar_segsenderr_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		            link_args: linker_flags,
                            dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])

# needs the test-only send fault injection hook (-Dsend_fault_injection=true)
if get_option('send_fault_injection')
        e2sar_segfault_test = executable('e2sar_segfault_test', 'e2sar_segfault_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		            link_args: linker_flags,
                            dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])
endif

e2sar_opt_test =  executable('e2sar_opt_test', 'e2sar_opt_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		            link_args: linker_flags,
                            dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])

# these tests have conditional compilation and may be NOOPs on non-linux platforms
e2sar_netutil_test = executable('e2sar_netutil_test', 'e2sar_netutil_test.cpp',
                            include_directories: inc,
                            link_with: libe2sar,
		            link_args: linker_flags,
                            dependencies: [boost_dep, thread_dep, grpc_dep, protobuf_dep, grpc_hdr_dep])

# these are standalone unit tests with no dependencies
test('URITests', e2sar_uri_test, suite: 'unit')
test('LBCPTests', e2sar_lbcp_test, suite: 'unit')
test('DPSyncTests', e2sar_sync_test, suite: 'unit')
test('DPSegTests', e2sar_seg_test, suite: 'unit')
test('DPReasTests', e2sar_reas_test, suite: 'unit')
test('DPReasBadHdrTests', e2sar_rcvbadhdr_test, suite: 'unit')
test('NetUtilTests', e2sar_netutil_test, suite: 'unit')
test('OptTests', e2sar_opt_test, suite: 'unit')
test('DPSegSendErrTests', e2sar_segsenderr_test, suite: 'unit')
if sendmmsg_available
        test('DPSegSendErrSendmmsgTests', e2sar_segsenderr_test, env: ['E2SAR_TEST_OPT=sendmmsg'], suite: 'unit')
endif
# expected results depend on -Dretransmit
if get_option('send_fault_injection')
        test('DPSegFaultTests', e2sar_segfault_test, suite: 'unit')
endif
# needs a kernel that permits io_uring (not x86 emulation, not Docker's default seccomp profile):
# run with 'meson test --suite liburing'
if liburing_available
        test('DPSegSendErrLiburingTests', e2sar_segsenderr_test, env: ['E2SAR_TEST_OPT=liburing_send'], suite: 'liburing')
endif
# these tests require a live instance of control plane
test('LBCPLiveTests', e2sar_lbcp_live_test, suite: 'live')
test('DPSyncLiveTests', e2sar_sync_live_test, suite: 'live')
test('DPSegLiveTests', e2sar_seg_live_test, suite: 'live')
test('DPReasLiveTests', e2sar_reas_live_test, suite: 'live')
