# Implementation Plan: Issue #203 — Segmenter Send Accounting and Limited Retransmission

## Context

On Linux, a UDP socket hides `ENOBUFS` unless the socket sets `IP_RECVERR`. When the sending host's device queue overflows, `sendmsg()` reports success and the datagram is silently dropped. This happens, for example, when a fabric with link-level flow control (Slingshot, PFC) pauses the sender's NIC. The Segmenter also increments `msgCnt` *before* each send on the `sendmsg` and `liburing` paths, so `e2sar_perf` reports datagrams that never left the host.

The work is split into four tasks:

| Task | Scope | Compiled | Release |
|---|---|---|---|
| 1 | `IP_RECVERR` + correct accounting on `sendmsg`, `sendmmsg` and sync; on `liburing`, only the `lastErrno` sign fix and the `io_uring_submit()` return check (the rest is in 4.0) | always | 0.4.0rc2 |
| 2 | Limited retransmit on the `sendmsg` path, plus shared retry infrastructure (build option, flags, backpressure) | `#ifdef RETRANSMIT_ENABLED` | 0.4.0rc2 |
| 3 | Limited retransmit on the `sendmmsg` path | `#ifdef RETRANSMIT_ENABLED` | after rc2 is tested |
| 4 | Limited retransmit on the `liburing` path | `#ifdef RETRANSMIT_ENABLED` | after rc2 is tested |

Already done: the Reassembler bounds check on the fragment copy (`71de1c2`). Handling duplicate fragments in the Reassembler is a separate ticket. Until that lands, retransmission must never produce duplicates.

### Design rules

1. **Count after acceptance.** `msgCnt` counts datagrams the kernel accepted. That means after `sendmsg()`/`sendmmsg()` returns, or after a CQE with `res >= 0`.
2. **Retransmit only what the kernel rejected.** Each path tells us exactly which datagram was rejected:
   - `sendmsg`: `-1` means this datagram.
   - `sendmmsg`: a return value of `k` means message `k` (messages `0..k-1` were sent).
   - `liburing`: each CQE reports on its own SQE.

   Never retransmit on a timeout, and never resend a whole batch or event. This guarantees no duplicates.
3. **Retries are the backpressure.** A worker that is retrying holds its slot. The feeder stops popping from the bounded `eventQueue`, the queue fills, and `addToSendQueue()` returns `MemoryError` ("Send queue is temporarily full"). That reaches the producer through the existing API contract.
4. **Without `RETRANSMIT_ENABLED`, behavior is Task 1 only.** Failures are counted correctly and nothing is retried. As today, the rest of an event is abandoned after a failed `sendmsg`/`sendmmsg`.

### Known limitations (document, don't fix)

- **Some drops stay invisible.** `IP_RECVERR` surfaces only drops that the queueing layer reports at enqueue time: tail-drop queues such as `pfifo_fast` and `fq`'s per-flow limit. `fq_codel` and `sfq` drop an already-queued packet and report success; CoDel drops at dequeue are never reported. These losses stay invisible to the sender, but they also can't cause duplicates. `tc -s qdisc show dev <if>` shows them.
- **macOS.** `IP_RECVERR` is Linux-only, so it goes under `#ifdef IP_RECVERR` / `#ifdef IPV6_RECVERR`. BSD-derived stacks are expected to return `ENOBUFS` from `sendto` directly when the interface queue is full; verify this on macOS.

---

## Shared definitions

### Counters (`AtomicStats` / `ReportedStats`, `include/e2sarDPSegmenter.hpp:146`, `:330`)

| Counter | Meaning after this work |
|---|---|
| `msgCnt` | Datagrams accepted by the kernel |
| `errCnt` | Final send failures, the ones after which the Segmenter gives up: one per failed `sendmsg`, failed or short `sendmmsg`, failed CQE, or failed submit that is not retried. A rejected attempt that is retried counts in `retryCnt`, not here. Existing socket-setup errors still count here. |
| `unsentCnt` *(new)* | Datagrams never accepted: the failing one plus the rest of an event abandoned after it, or ones whose retries ran out |
| `retryCnt` *(new)* | Retransmission attempts. Always present; stays 0 when built without `RETRANSMIT_ENABLED`. |

**Invariant:** once events have left the Segmenter, `msgCnt + unsentCnt == total datagrams in those events`. `e2sar_perf` uses this to decide when a run is over.

Other relations. These cover send-path errors only; socket-setup errors are excluded.
- Rejected send attempts = `retryCnt + errCnt`. If every failure is `ENOBUFS`, this ≈ Δ`SndbufErrors`.
- `unsentCnt ≥ errCnt` on `sendmsg`/`sendmmsg`, because one final failure abandons the rest of its event. On `liburing`, each failed CQE adds 1 to both once Task 4 lands; in rc2 it adds only to `errCnt` (see 1D).
- `retryCnt` and `unsentCnt` have no fixed order. A retry that succeeds adds only to `retryCnt`. A non-retryable error, or a datagram abandoned without being tried, adds only to `unsentCnt`.

`AtomicStats` is shared by `sendStats` and `syncStats`, so the new fields appear in both. Also update `ReportedStats`, its doc comment (`:322-329`), the Python bindings (`src/pybind/py_e2sarDP.cpp:236-240`), `e2sar_perf` and `e2sar_ft`.

### Retryable errors (Tasks 2–4)

Add one helper, e.g. `static inline bool isRetryableSendErr(int err)`, returning true for `ENOBUFS`, `EAGAIN`/`EWOULDBLOCK` and `EINTR`. Any other error (`ECONNREFUSED`, `EHOSTUNREACH`, `ENETUNREACH`, `EMSGSIZE`, ...) is final and takes the Task 1 failure path.

### Retry parameters

New `SegmenterFlags` fields (`include/e2sarDPSegmenter.hpp:368`):

- **`maxSendRetries`, default 20:** attempts per rejected datagram before giving up. When retries run out, the rest of the event is abandoned and counted in `unsentCnt`, so a dead link can't stall each event for `numBuffers × budget`.
- **`retryBackoffUs`, default 200:** fixed sleep between attempts. 200 µs was enough in the #203 reporter's generator. There is no exponential or adaptive backoff.

The defaults give about 4 ms per stuck datagram before the rest of the event is abandoned. Both `segmenter_config.ini` files carry the defaults.

Plumb them through:
- `getFromINI()` (`src/e2sarDPSegmenter.cpp:995`), as keys `data-plane.maxSendRetries` and `data-plane.retryBackoffUs`
- both `segmenter_config.ini` files
- the Python bindings (`py_e2sarDP.cpp:96`)
- `e2sar_perf` / `e2sar_ft` command-line options `--retries` and `--retry-backoff`

### Backpressure: cap on events in flight (introduced in Task 2)

Today the feeder pops an item and `post()`s it to `boost::asio::thread_pool` (`src/e2sarDPSegmenter.cpp:396-417`). The pool's queue has no size limit, so stalled workers never slow the feeder, and work piles up invisibly. The fix:

- Add an atomic `inFlightEvents` and a new `SegmenterFlags` field `maxInFlight`.
  - Default: `numSendSockets`, one event per worker. The field default is the sentinel `0`, meaning "use `numSendSockets`", because `numSendSockets` is set in the same struct and isn't known when the struct is built. The Segmenter resolves it in its constructor.
  - Values above `numSendSockets` are allowed. The extra events wait in the thread pool's queue, which weakens the backpressure.
  - Plumb it like the retry flags: the INI key `data-plane.maxInFlight`, the Python bindings, and an `e2sar_perf` / `e2sar_ft` option `--max-inflight`.
  - Like the retry flags, it exists in every build. A build without retransmit ignores it and warns if it is set.
- The feeder waits, by spinning and yielding as the existing loop does, until `inFlightEvents < maxInFlight` and only *then* pops. It stops waiting if `threadsStop` is set.
- The worker lambda decrements the counter after the callback runs (`:439-444`). On the `liburing` path the decrement moves to event completion (Task 4).
- The rate limiter keeps working: wait for a slot, pop, post, then the existing inter-event busy-wait (`:449-452`).
- The blocking `sendEvent()` path needs nothing: the caller's own thread already waits through its retries.

### Build option

- Create `meson_options.txt` (the repo has none). Use that file name rather than `meson.options` so older Meson versions on the supported distros still work:
  ```meson
  option('retransmit', type: 'boolean', value: false,
         description: 'Enable limited retransmission of datagrams rejected by the kernel (ENOBUFS)')
  ```
- In `meson.build`, next to the other feature defines (`:17-96`): `if get_option('retransmit')` → `add_project_arguments('-DRETRANSMIT_ENABLED', language: ['cpp'])`. Add it to the `summary()` (`:166`).
- Usage: `meson setup -Dretransmit=true build`, or `meson configure build -Dretransmit=true`.
- Add a way to tell at runtime whether retransmit was compiled in, e.g. a `static constexpr bool Segmenter::retransmitEnabled()`. Print it in the `e2sar_perf` / `e2sar_ft` startup output, and print a warning if the retry flags are set on a build that ignores them.
- **Until Tasks 3 and 4 land (so in rc2), only the plain `sendmsg` path retries.** If retransmit is compiled in and `sendmmsg` or `liburing_send` is selected, `e2sar_perf` / `e2sar_ft` print a warning that retries don't apply on that path. Say the same in the doc comments for `maxSendRetries` / `retryBackoffUs` and in the Meson option description. Remove each path's warning when its task lands.
- CI: no changes (decided 2026-12-07). CI only builds and packages; tests, including the `-Dretransmit=true -Dsend_fault_injection=true` builds, are run manually.

### Test bed for provoking `ENOBUFS` (Linux, root; used by every task)

Put the setup in a script, e.g. `scripts/enobufs_testbed.sh` with `up` and `down`. It uses a veth pair into a network namespace, with a rate-limited `tbf` queue so the sender's queue overflows deterministically. `tbf` tail-drops, so the drops come back as `ENOBUFS`.

```bash
ip netns add e2sar-rx
ip link add e2s0 type veth peer name e2s1
ip link set e2s1 netns e2sar-rx
ip addr add 10.203.0.1/24 dev e2s0 && ip link set e2s0 mtu 9000 up
ip netns exec e2sar-rx ip addr add 10.203.0.2/24 dev e2s1
ip netns exec e2sar-rx ip link set e2s1 mtu 9000 up
ip netns exec e2sar-rx ip link set lo up
tc qdisc replace dev e2s0 root tbf rate 2gbit burst 64kb limit 64kb
```

**Sizing (verified 2026-12-07 in a privileged `ibaldin/e2sar-dev` container on colima):**
- The `tbf` `limit` must be smaller than the socket's effective `SO_SNDBUF`. Otherwise the sender blocks on its socket buffer and the queue never overflows. With the default `net.core.wmem_max` (212992, so `SO_SNDBUF` ≤ 425984), a 256 KB limit gave no `ENOBUFS` at all.
- A 64 KB limit reproduced #203. Without `IP_RECVERR`, 20000 `send()` calls all succeeded, but only 883 went out, and `SndbufErrors` rose by 19117. With `IP_RECVERR`, `send()` returned `ENOBUFS` 18632 times, matching `SndbufErrors` exactly.
- The Segmenter refuses to open a send socket if the kernel grants less than `sndSocketBufSize` (default 3 MB). Either pass `e2sar_perf --bufsize` ≤ 425984, or raise `net.core.wmem_max` on the host. In a container, `net.core.wmem_max` isn't visible in the container's netns, so raise it on the VM, e.g. `colima ssh -- sudo sysctl -w net.core.wmem_max=...`.
- The container needs `--privileged` (for netns, veth and `tc`) and `apt-get install iproute2`. To compile the `liburing` path, it also needs `liburing-dev`.
- io_uring can't run in the x86-64 image on Apple silicon: `io_uring_setup` returns `ENOSYS` under x86 emulation. Runtime tests of the `liburing` path need a native Linux host.

Run the `e2sar_perf` receiver inside `e2sar-rx` and the sender outside it, with `--rate -1` (unlimited). Compare the `e2sar_perf` counters with the `Udp:` counters in `/proc/net/snmp` (`OutDatagrams`, `SndbufErrors`) and with `tc -s qdisc show dev e2s0`:

| State | Expected |
|---|---|
| Before Task 1 | "packets sent" > packets received; `errCnt` 0; `ΔSndbufErrors` > 0 |
| After Task 1 | `msgCnt ≈ ΔOutDatagrams`; `errCnt ≈ ΔSndbufErrors`; `unsentCnt ≥ errCnt` because a failure abandons the rest of its event; the receiver gets ≈ `msgCnt`. On `liburing` until Task 4, only `errCnt ≈ ΔSndbufErrors` applies (see 1D). |
| After Tasks 2–4, `-Dretransmit=true` | All events delivered; `unsentCnt` and `errCnt` 0; `retryCnt ≈ ΔSndbufErrors` (every rejected attempt is one kernel `SndbufErrors`, and none was final); the producer sees queue-full backpressure; throughput settles at the `tbf` rate |

### Fault-injection hook for deterministic unit tests (Decision 6)

The rootless unit suite can't produce `ENOBUFS`. A test-only hook makes every Nth send attempt fail with `ENOBUFS` *without sending*, so an injected failure can never cause a duplicate.

- **Build:** a Meson option `send_fault_injection` (boolean, default `false`) that defines `E2SAR_SEND_FAULT_INJECTION`. It is never on in release builds. All hook code is under that `#ifdef`, so the normal send path has no extra branch.
- **Control:** a test-only static API under the same `#ifdef`, e.g. `Segmenter::setSendFaultEveryN(unsigned n)` (`0` = off) and `Segmenter::getInjectedFaults()`. The attempt counter is a single atomic shared by all send threads, so the total number of injected failures is exact even though which events they hit depends on scheduling.
- **Paths:**
  - rc2 covers the plain `sendmsg` path: return `-1` with `errno = ENOBUFS` instead of calling `sendmsg()`.
  - Task 3 adds `sendmmsg`: a short count followed by `-1`/`ENOBUFS`.
  - Task 4 adds `liburing`: an `io_uring_prep_nop` SQE marked as injected, which `_reap()` treats as `-ENOBUFS`.
- **Tests:** a new `test/e2sar_segfault_test.cpp` in the `unit` suite, built only when `send_fault_injection` is on. It sends multi-fragment events to a Reassembler on localhost. Use a small `maxSendRetries` and `retryBackoffUs` to keep it fast, and `numSendSockets = 1` so the order of attempts is fixed.
  - **N ≥ 2, retransmit on:** with one send thread, the retry after an injected failure is the very next attempt, which isn't injected, so every event arrives intact. Assert `eventSuccess` equals the number of events sent, `reassemblyLoss == 0`, `retryCnt == getInjectedFaults()`, `unsentCnt == 0` and `errCnt == 0`.
  - **N = 1, retransmit on:** every attempt fails, so each event gives up on its first datagram. Assert `msgCnt == 0`, `errCnt` equals the number of events, `unsentCnt` equals the total number of datagrams, and `retryCnt == events × maxSendRetries`.
  - **N = 1, retransmit off** (needs a build with the hook but not retransmit): the same, except `retryCnt == 0`.

The Reassembler acts as the duplicate detector: per the duplicate-handling analysis, a duplicate shows up as `reassemblyLoss`, a corrupted event, or an extra `eventSuccess`.

---

## Task 1: `IP_RECVERR` and transmit accounting (always compiled)

**Files:** `src/e2sarDPSegmenter.cpp`, `include/e2sarDPSegmenter.hpp`, `src/pybind/py_e2sarDP.cpp`, `bin/e2sar_perf.cpp`, `bin/e2sar_ft.cpp`, tests

### 1A. Socket option

In `SendThreadState::_open()`, right after the `SO_SNDBUF` set-and-verify block (IPv6 at `:539-559`, IPv4 at `:627-647`), add the following, with the same error handling as the `SO_SNDBUF` block:

```cpp
#ifdef IP_RECVERR
int on = 1;
if (setsockopt(fd, IPPROTO_IP, IP_RECVERR, &on, sizeof(on)) < 0) { /* close, errCnt++, lastErrno, return SocketError */ }
#endif
```

IPv6 sockets use `IPPROTO_IPV6` / `IPV6_RECVERR`. Do the same in `SyncThreadState::_open()` (`:284-339`).

**Side effect:** errors that arrive as ICMP messages (e.g. `ECONNREFUSED`, `EHOSTUNREACH`, `EMSGSIZE`) now show up on the next send, including on unconnected sockets. They are also queued on the socket's error queue, which is bounded by `SO_RCVBUF`; we don't read it. The default `connectedSocket=true` already reports the hard ones today.

### 1B. `sendmsg` path (`:849-865`)

- Move `msgCnt++` (`:851`) to after a successful `sendmsg()`.
- Track how many datagrams of this event have been sent. On failure: `errCnt++`, set `lastErrno`, `unsentCnt += numBuffers - sentSoFar` (the failing datagram plus the rest of the event), then return `SocketError` as today.

### 1C. `sendmmsg` path (`:868-902`)

- `msgCnt += sentOut` is already counted after the sends (`:893`). Keep it.
- `errCnt` becomes **+1 per failure**, not `numBuffers - sentOut` (`:897`). Add `unsentCnt += numBuffers - sentOut`.
- Set `lastErrno` only when `sendmmsg` returned `-1`. On a short count, `errno` is stale because the kernel drops the error. In that case report "sent k of n" in the returned message and set `lastE2SARError = SocketError`; don't call `strerror(errno)` (`:898-900`).

### 1D. `liburing` path: sign fix and submit check only (`_reap()` at `:196-241`)

**Decided 2026-12-07:** rc2 changes the `liburing` path as little as possible.

- `_reap()` stores `lastErrno = -res` instead of `res` (`:218`). Today a negative errno is stored, and it prints as "Unknown error -105". The existing `errCnt++` per failed CQE stays. It already fits the new definition, because nothing on this path is retried.
- The same sign bug in `_open()`: a failed `io_uring_register_files()` also stores `lastErrno = -ret`.
- Check the return value of `io_uring_submit()` (`:845`). If it is negative: `errCnt++`, `lastErrno = -ret`. The rings use `IORING_SETUP_SQPOLL` (`:136`), so the SQEs are already in the ring when submit fails. The failure means the kernel's polling thread couldn't be woken, not that datagrams were dropped; they go out on a later submit. `errCnt++` is kept anyway so the failure is visible.
- The rest of the `liburing` accounting moves to Task 4 (see 4.0). Until then, on `liburing`:
  - `msgCnt` counts *submitted* datagrams, not accepted ones.
  - `unsentCnt` stays 0. A failed CQE shows up only in `errCnt`.
  - CQEs are still reaped only after a `_send()` on the same ring and at shutdown, so the last errors of a run can show up late or after `e2sar_perf` has printed its report.
  - The invariant `msgCnt + unsentCnt == total` holds only because `msgCnt` counts submissions.

### 1E. Sync path (`SyncThreadState::_send()`, `:347-375`)

- Move the three `msgCnt++` calls (`:351`, `:356`, `:361`) to after a successful send.
- On failure, add `unsentCnt++` next to the existing `errCnt++` and `lastErrno` (`:369-370`). Each sync message is one datagram, so `syncStats.msgCnt + syncStats.unsentCnt` equals the number of sync messages attempted.
- No retries on the sync socket (Decision 7). A failed sync message is dropped, and the next one goes out one period later, as today. `syncStats.retryCnt` stays 0 in every build.

### 1F. Stats plumbing

Add `unsentCnt` and `retryCnt` to `AtomicStats`, to `ReportedStats` (including its constructor and doc comment), and to the Python bindings.

### 1G. `e2sar_perf` / `e2sar_ft`

- `expectedFrames` (`bin/e2sar_perf.cpp:134`): `u_int32_t` → `u_int64_t`. It overflows on long runs.
- Exit condition (`:193-202`): stop waiting when `msgCnt + unsentCnt >= expectedFrames`, not at the first `errCnt > 0`. Ctrl-C still works through `threadsRunning`.
- Report (`:205-219`): accepted (`msgCnt`), `unsentCnt`, `errCnt`, `retryCnt`, and the last error.
- The "effective throughput" figure (`:225`) is based on `msgCnt`, so it becomes real.
- `bin/e2sar_ft.cpp:308-318`: print `unsentCnt` and `retryCnt`.

### 1H. Docs

- Doc comments for `SegmenterFlags` and `ReportedStats`.
- Wiki page for `e2sar_perf` output and stats.
- A tuning note: if `SO_SNDBUF` is smaller than what the transmit queue holds (`txqueuelen`), a blocking send waits instead of the datagram being dropped. Raising `txqueuelen` or lowering `--bufsize` reduces `ENOBUFS`.
- The `fq_codel` limitation above.

### 1I. Tests

- **Existing b2b tests** (`test/e2sar_seg_test.cpp`, `test/e2sar_reas_test.cpp`): add `unsentCnt == 0` next to the existing `msgCnt` checks.
- **New `test/e2sar_segsenderr_test.cpp`** (unit suite, rootless; Tasks 2–4 extend it). Send multi-fragment events over a connected socket to a closed localhost port. The first datagram triggers an ICMP port-unreachable, so a later send fails with `ECONNREFUSED`. Assert:
  - `errCnt > 0` and `msgCnt > 0`,
  - `msgCnt + unsentCnt == expected datagrams`,
  - on Linux, `lastErrno == ECONNREFUSED`.

  The timing depends on when the ICMP arrives, so assert the invariant, not exact counts. With `-o liburing_send` in rc2, the invariant holds trivially. Assert only `errCnt > 0` and `lastErrno == ECONNREFUSED`, and send enough events that the earlier CQEs get reaped.
  The environment variable `E2SAR_TEST_OPT` selects the send path. `test/meson.build` registers `DPSegSendErrTests` (plain) and, where available, `DPSegSendErrSendmmsgTests` in the `unit` suite, and `DPSegSendErrLiburingTests` in a separate `liburing` suite (`meson test --suite liburing`), because io_uring doesn't run under x86 emulation or Docker's default seccomp profile. On `sendmmsg`, a short count drops the kernel's error, so the test accepts `lastE2SARError == SocketError` in place of `lastErrno == ECONNREFUSED`.
- **Test bed:** the "After Task 1" row, on all three paths: plain, `-o sendmmsg`, `-o liburing_send`. On `liburing` in rc2, only `errCnt ≈ ΔSndbufErrors` applies.

**Acceptance:** the invariant holds on every path, `e2sar_perf` no longer stops at the first error, and the default build has no retries.

**Verified 2026-12-07** in the container test bed, with 300 events of 1 MB (35400 datagrams at MTU 9000): plain path `msgCnt` 51 = Δ`OutDatagrams` 51, `errCnt` 300 = Δ`SndbufErrors` 300, `msgCnt + unsentCnt` = 35400, receiver got 51 datagrams; `sendmmsg` 81 = 81, 300 = 300, 35400, receiver got 81.

---

## Task 2: Limited retransmit on the `sendmsg` path + shared infrastructure (`#ifdef RETRANSMIT_ENABLED`)

### 2A. Build option, flags and helper

Add everything from *Shared definitions*: the `retransmit` Meson option, `maxSendRetries` / `retryBackoffUs` / `maxInFlight` with INI, Python and CLI plumbing, `isRetryableSendErr()`, and `retransmitEnabled()`.

### 2B. Retry loop

In the plain `sendmsg` branch (`:849-865`):

```cpp
unsigned attempts{0};
while (true) {
    err = (int) sendmsg(sendSocket, &sendhdr, flags);
    if (err != -1) break;
#ifdef RETRANSMIT_ENABLED
    if (isRetryableSendErr(errno) && attempts < maxSendRetries) {
        attempts++;
        seg.sendStats.retryCnt++;
        boost::this_thread::sleep_for(boost::chrono::microseconds(retryBackoffUs));
        continue;
    }
#endif
    break;   // final failure -> Task 1 failure path
}
free(hdr);   // moved after the loop: the retry resends the same header and iovec
free(iov);
```

- A retried attempt increments only `retryCnt`. `errCnt` increments only on the final failure.
- Sleep rather than busy-wait, so the CPU is free while the link is paused.
- With smoothing on, the retry time counts toward that datagram's inter-frame gap, measured from `nowTF`.

### 2C. Backpressure

Add the in-flight cap from *Shared definitions* in `SendThreadState::_threadBody()` (`:389-453`). It is compiled only under `RETRANSMIT_ENABLED` (Decision 4), so the default build's feeder is unchanged.

### 2D. Tests

- The `-Dretransmit=true` build passes the unit suite.
- `e2sar_segsenderr_test`: `ECONNREFUSED` is not retryable, so assert `retryCnt == 0`.
- Add the fault-injection hook and `test/e2sar_segfault_test.cpp` for the `sendmsg` path, as described under *Fault-injection hook*.
- Test bed, `-Dretransmit=true`, plain path: the "After Tasks 2–4" row.

**As implemented (2026-12-07):**

- `meson_options.txt` holds `retransmit` and `send_fault_injection`; both show up in the Meson configuration summary. Branch `origin/fec` adds its own `meson_options.txt` (`build_fec_tests`), so merging it conflicts on that file: keep both sets of options.
- The Python wrapper `e2sar.segmenter.Segmenter` takes `max_send_retries`, `retry_backoff_us` and `max_in_flight`, and has a static `retransmit_enabled()`.
- `e2sar_perf` and `e2sar_ft` print `Send retransmission: ON (...)` or `OFF (...)` at startup, and warn when the retry options are set in a build without retransmission, or when retransmission is on with `sendmmsg`/`liburing_send` selected.
- `test/e2sar_segfault_test.cpp`, registered as `DPSegFaultTests`, has three cases:
  - Test 1, N = 3: with retransmit on, `retryCnt == injected` and every event arrives intact (memcmp against a per-event pattern). With it off, every event fails at its third datagram, so `errCnt == injected` and `unsentCnt >= errCnt`.
  - Test 2, N = 1: covers both the on and off variants of the plan.
  - Test 3, retransmit only: the backpressure check. One event is stuck retrying with `maxInFlight = 1`. Later events are enqueued 1 ms apart, so an uncapped dispatcher would keep the queue empty. The queue must fill within `eventQueueSize + 1` events, and once the outage ends, every event arrives once. Verified as a mutation check: with the cap removed, the test fails (33 events enqueued, the queue never filled).

**Acceptance:** in the test bed, the receiver gets every event with `unsentCnt == 0`. The producer sees `MemoryError` from `addToSendQueue()`, and throughput settles at the `tbf` rate.

**Verified 2026-12-07** in the container test bed (`-Dretransmit=true`, plain path, MTU 9000, 1 MB events). The receiver runs under x86 emulation, so it overflows its own socket buffer at higher rates. The receiver namespace's `InDatagrams + RcvbufErrors` shows that every datagram the sender's kernel accepted arrived.

| tbf rate | events | options | msgCnt / Δ`OutDatagrams` | retryCnt / Δ`SndbufErrors` | errCnt / unsentCnt | receiver `InDatagrams` + `RcvbufErrors` | events waited for queue space | throughput |
|---|---|---|---|---|---|---|---|---|
| 2 gbit | 300 | defaults | 35400 / 35400 | 15138 / 15138 | 0 / 0 | 32837 + 2563 | 0 (queue 2047) | 1.93 Gbps |
| 500 mbit | 300 | defaults | 35103 / 35103 | 62242 / 62247 (incl. 5 final) | 5 / 297 | 34782 + 321 | 0 (queue 2047) | 0.50 Gbps |
| 200 mbit | 200 | `eventQueueSize=32`, `--retries 100` | 23600 / 23600 | 98522 / 98522 | 0 / 0 | 23600 + 0, all events reassembled | 168 of 200 | 0.20 Gbps |

The 500 mbit row shows the default retry budget (20 × 200 µs) running out when 4 threads compete for a slowly draining queue. The 200 mbit row meets the acceptance criteria. `e2sar_perf` now prints how many events found the send queue full.

---

## Task 3: Limited retransmit on the `sendmmsg` path (`#ifdef RETRANSMIT_ENABLED`, Linux)

### 3A. Restructure the batch loop (`:875-885`)

The loop already tracks `sentOut`. The changes:

- **On progress** (`err > 0`): `sentOut += err`. A full batch moves on to the next batch. A short count (`err < batch`) means `mmsgvec[sentOut]` was rejected and the error was dropped; treat it as one failed attempt at position `sentOut`.
- **On `err < 0`**: if `!isRetryableSendErr(errno)`, it is final. Break and take the Task 1 failure path.
- **Short count or retryable error with `attempts < maxSendRetries`**: `attempts++`, `retryCnt++`, sleep `retryBackoffUs`, then call `sendmmsg(&mmsgvec[sentOut], ...)` again. Reset `attempts` whenever the position advances, so the budget applies to each stuck position, the same as `sendmsg`'s budget per datagram.
- **Retries exhausted**: break. `unsentCnt += numBuffers - sentOut`.
- **Without `RETRANSMIT_ENABLED`**: break on any short count or error (Task 1 behavior).

**Notes:**
- No duplicates: messages `[0, sentOut)` were accepted and message `sentOut` was not.
- If a short count was caused by a one-shot ICMP error such as `ECONNREFUSED` (the kernel clears it once it has been reported), the retry call succeeds and the datagram goes out. That datagram was never sent before, so this is fine.
- Smoothing doesn't apply to `sendmmsg`; no change there.

### 3B. Tests

Linux only, because `SENDMMSG_AVAILABLE` isn't defined on macOS.
- `e2sar_segsenderr_test` with `-o sendmmsg`.
- Fault injection: extend the hook to `sendmmsg` (a short count followed by `-1`/`ENOBUFS`) and run `e2sar_segfault_test` with `-o sendmmsg`.
- Test bed with `-o sendmmsg`.

**Acceptance:** same as Task 2, on the `sendmmsg` path.

---

## Task 4: Limited retransmit on the `liburing` path (`#ifdef RETRANSMIT_ENABLED`, Linux)

### 4.0. `liburing` accounting deferred from Task 1D (always compiled)

This part is outside `#ifdef RETRANSMIT_ENABLED`; it is the Task 1 accounting for `liburing`.

- Remove `msgCnt++` at submit time (`:817`).
- In `_reap()`:
  - `res >= 0`: `msgCnt++`.
  - `res < 0`: `errCnt++`, `unsentCnt++`. The `lastErrno` sign fix and the `io_uring_submit()` check are already in rc2.
- **Reap when idle.** CQEs are reaped only after a `_send()` on the same ring and at shutdown. Once counting moves to `_reap()`, the last CQEs of a run would never be reaped, `msgCnt` would stall, and `e2sar_perf` would wait forever. Fix: in `_threadBody()`, when `eventQueue.pop()` returns nothing, reap every ring. Use `try_lock` on `ringMtxs[i]` so the feeder never blocks a worker. This also makes the buffer-freeing callbacks run promptly.
  - The feeder loop spins without sleeping while the queue is empty, so reap only while `outstandingSends > 0`.
  - Callbacks can then run on the feeder thread instead of a worker.

### 4A. Per-event completion context

Today the callback, which frees the buffer in `e2sar_perf`, is attached to the last segment's SQE (`:828-838`). Retries break that assumption: a resubmitted earlier segment can finish after the last one. Even without retries, completion order isn't guaranteed without `IOSQE_IO_LINK`. The change:

```cpp
struct EventCtx {
    std::atomic<size_t> remaining;   // segments not yet final
    void (*callback)(boost::any);
    boost::any cbArg;
};
struct SQEUserData {
    struct msghdr *msghdr;
    EventCtx *evt;
    unsigned attempts;
    boost::chrono::steady_clock::time_point retryAt;
};
```

- `_send()` allocates one `EventCtx` per event, with `remaining = numBuffers`. Every `SQEUserData` points to it.
- A CQE is *final* on success, on a non-retryable error, or when retries are exhausted. On a final CQE: free the header, iovec, msghdr and user data, then decrement `remaining`. When it reaches 0: run the callback, free the context, and release the in-flight slot. This gives the `liburing` path the same backpressure as the others.
- `outstandingSends` is decremented once per final CQE. Today it drops by the batch count (`:239`).
- 4A also fixes the latent ordering problem. It stays in Task 4 (Decision 5); until then, rc2 keeps today's callback-on-last-SQE behavior on `liburing`.

### 4B. Retry from `_reap()`

- A CQE with a retryable `res` (e.g. `-ENOBUFS`) and `attempts < maxSendRetries` is not final. Keep its memory, then `attempts++`, `retryCnt++`, set `retryAt = now + retryBackoffUs`, and push it onto a per-ring retry list.
- The list is a `std::deque<SQEUserData*>` per ring. It is protected by the ring's mutex: every call to `_reap()` already holds `ringMtxs[rri]`.
- At the start of each `_reap()`, resubmit entries whose `retryAt` has passed: get an SQE, `io_uring_prep_sendmsg` with the same msghdr and fixed-file index, `IOSQE_FIXED_FILE`, then submit.
- **Never sleep in `_reap()`.** It runs under the ring mutex on a worker thread. The idle reaping from 4.0 drives pending retries when no new events arrive.
- If the SQ is full during resubmission, busy-wait as `_send()` does (`:821`). With `SQPOLL`, the kernel drains the SQ independently of CQ reaping.

### 4C. Shutdown (`:460-466`)

The drain loop runs until `outstandingSends == 0`, which now includes the retry lists. After `threadsStop`, give pending retries one more backoff interval, then mark them final. Each one adds 1 to both `errCnt` and `unsentCnt`, like any other failed final CQE.

### 4D. Tests

Linux only, `-o liburing_send`.
- `e2sar_segsenderr_test`.
- Fault injection: extend the hook to `liburing` (a `NOP` SQE marked as injected `-ENOBUFS`) and run `e2sar_segfault_test` with `-o liburing_send`.
- Test bed.
- Also check that each event's callback runs exactly once, only after all of its segments are final, and that the event buffers arrive intact.

**Acceptance:** same as Task 2, on the `liburing` path, and the buffer callback never runs before all of an event's segments are final.

---

## Order and rollout

- **Release staging (decided 2026-12-07):**
  - **0.4.0rc2 = Task 1 + Task 2:** `IP_RECVERR`, accounting on all send paths, and retransmit on the plain `sendmsg` path. It goes out to others for testing.
  - **Tasks 3 and 4 wait until rc2 has been tested.** They rework more code and carry more risk.
- Task 1 → Task 2 → Tasks 3 and 4. Tasks 3 and 4 depend on Task 2's infrastructure, not on each other; Task 4 starts with the `liburing` accounting deferred from Task 1D (4.0).
- Each task is its own commit referencing #203 and builds and tests on its own.
- The default build changes only by Task 1. Retransmission is opt-in via `-Dretransmit=true`.
- Release notes: the new counters, the changed `errCnt` meaning, `e2sar_perf` no longer stopping at the first error, and the build option. For rc2, also say that retransmit covers only the plain `sendmsg` path, and that on `liburing` `msgCnt` still counts submitted datagrams and errors appear only in `errCnt`.

## Decisions (all resolved 2026-12-07)

1. **Counters: resolved 2026-12-07.** The names `msgCnt`, `errCnt`, `unsentCnt` and `retryCnt` are accepted. `errCnt` counts final failures only; retried attempts count in `retryCnt`.
2. **Retry flags: resolved 2026-12-07.** The flags exist in every build. A build without retransmit ignores them and prints a warning. This keeps the API, INI and Python surface the same in every build.
3. **Defaults: resolved 2026-12-07.** `maxSendRetries = 20` and `retryBackoffUs = 200`, with a fixed backoff. Both are `SegmenterFlags` fields.
4. **In-flight cap: resolved 2026-12-07.** `maxInFlight` is a `SegmenterFlags` field. It defaults to `numSendSockets`, through the sentinel `0`. The cap stays under `RETRANSMIT_ENABLED` for rc2.
5. **Per-event completion context (4A): resolved 2026-12-07, Task 4.** This follows from limiting rc2's `liburing` change to the sign fix.
6. **Fault-injection hook: resolved 2026-12-07.** Add it. rc2 covers the `sendmsg` path; Tasks 3 and 4 extend it to their paths.
7. **Sync socket: resolved 2026-12-07.** `IP_RECVERR` plus correct counting (1A, 1E), with no retries.

## Out of scope

- Duplicate-fragment handling in the Reassembler (separate ticket).
- Losses in queues that drop already-queued packets silently (`fq_codel`, `sfq`); documented only.
- Retries on the sync socket.
- Automatically sizing `SO_SNDBUF` against `txqueuelen`; covered by the tuning note only.
