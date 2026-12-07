# Adapted from frobnitzem/pye2sar (https://github.com/frobnitzem/pye2sar)
"""Segmenter (PUSH socket analog) for e2sar."""

import e2sar_py

from .errors import E2SARError


class Segmenter:
    """PUSH-style socket that segments and sends events via EJFAT.

    Connects immediately upon construction. Use ``send(msg)`` to transmit
    messages. Each message is treated as one event.

    Args:
        uri: EJFAT URI with ``data=<ip>:<port>`` specifying the destination.
        data_id: ID of the originating segmentation point (RE header).
        event_src_id: ID of the sending host (Sync header).
        mtu: MTU for segmentation. Defaults to 1500.
        rate_gbps: Send rate cap in Gbps. Negative means unlimited.
        num_send_sockets: Number of source ports (helps LAG distribution).
        snd_socket_buf_size: SO_SNDBUF size in bytes.
        use_cp: Enable control plane sync messages.
        sync_period_ms: Period (ms) between sync messages.
        sync_periods: Number of sync periods for rate averaging.
        dpv6: Use IPv6 dataplane.
        connected_socket: Use connected UDP sockets.
        warm_up_ms: Sync-only warm-up period before data sends (ms).
        event_queue_size: Size of the internal send queue.
        smooth: Shape rate per sendmsg() call rather than per event.
        ticks_as_re_event_num: Override RE event number with LB event number.
        lb_hdr_version: LB header version to use (2 or 3).
        max_send_retries: How many times a datagram the kernel rejected with a
            transient error (e.g. ENOBUFS) is sent again before the rest of its
            event is abandoned. Ignored unless E2SAR was built with
            ``-Dretransmit=true`` (see ``retransmit_enabled()``).
        retry_backoff_us: Fixed sleep between retries in microseconds.
        max_in_flight: Most events handed to the send threads at a time;
            0 means ``num_send_sockets``. Ignored without retransmission.

    Raises:
        E2SARError: If the URI is invalid or sockets cannot be opened.
    """

    def __init__(
        self,
        uri: str,
        data_id: int = 0x0505,
        event_src_id: int = 0x11223344,
        *,
        mtu: int = 1500,
        rate_gbps: float = -1.0,
        num_send_sockets: int = 4,
        snd_socket_buf_size: int = 3145728,
        use_cp: bool = False,
        sync_period_ms: int = 1000,
        sync_periods: int = 2,
        dpv6: bool = False,
        connected_socket: bool = True,
        warm_up_ms: int = 1000,
        event_queue_size: int = 2047,
        smooth: bool = False,
        ticks_as_re_event_num: bool = False,
        lb_hdr_version: int = 2,
        max_send_retries: int = 20,
        retry_backoff_us: int = 200,
        max_in_flight: int = 0,
    ):
        try:
            self._uri = e2sar_py.EjfatURI(
                uri=uri, tt=e2sar_py.EjfatURI.TokenType.instance
            )
        except Exception as e:
            raise E2SARError(f"Invalid URI: {e}") from e

        sflags = e2sar_py.DataPlane.Segmenter.SegmenterFlags()
        sflags.useCP = use_cp
        sflags.mtu = mtu
        sflags.rateGbps = rate_gbps
        sflags.numSendSockets = num_send_sockets
        sflags.sndSocketBufSize = snd_socket_buf_size
        sflags.syncPeriodMs = sync_period_ms
        sflags.syncPeriods = sync_periods
        sflags.dpV6 = dpv6
        sflags.connectedSocket = connected_socket
        sflags.warmUpMs = warm_up_ms
        sflags.eventQueueSize = event_queue_size
        sflags.smooth = smooth
        sflags.ticksAsREEventNum = ticks_as_re_event_num
        sflags.lbHdrVersion = lb_hdr_version
        sflags.maxSendRetries = max_send_retries
        sflags.retryBackoffUs = retry_backoff_us
        sflags.maxInFlight = max_in_flight

        try:
            self._seg = e2sar_py.DataPlane.Segmenter(
                self._uri, data_id, event_src_id, sflags
            )
        except Exception as e:
            raise E2SARError(f"Failed to create Segmenter: {e}") from e

        res = self._seg.OpenAndStart()
        if res.has_error():
            raise E2SARError(f"Failed to start Segmenter: {res.error().message}")

        self._closed = False

    @staticmethod
    def retransmit_enabled() -> bool:
        """Whether limited retransmission was compiled in (``-Dretransmit=true``)."""
        return e2sar_py.DataPlane.Segmenter.retransmitEnabled()

    def send(self, msg: bytes) -> None:
        """Send a message as a single event.

        Raises:
            E2SARError: If the send fails.
            RuntimeError: If the segmenter is closed.
        """
        if self._closed:
            raise RuntimeError("Segmenter is closed")
        res = self._seg.sendEvent(msg, len(msg))
        if res.has_error():
            raise E2SARError(f"Send failed: {res.error().message}")

    @property
    def send_count(self) -> int:
        """Number of data frames accepted by the kernel."""
        return self._seg.getSendStats().msgCnt

    @property
    def send_errors(self) -> int:
        """Number of final send failures encountered."""
        return self._seg.getSendStats().errCnt

    @property
    def send_unsent(self) -> int:
        """Number of data frames never accepted by the kernel."""
        return self._seg.getSendStats().unsentCnt

    @property
    def send_retries(self) -> int:
        """Number of retransmission attempts (0 unless built with -Dretransmit=true)."""
        return self._seg.getSendStats().retryCnt

    def close(self) -> None:
        """Stop threads and release resources. Idempotent."""
        if not getattr(self, "_closed", True):
            self._seg.stopThreads()
            self._closed = True

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        self.close()
