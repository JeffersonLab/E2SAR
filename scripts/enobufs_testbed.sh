#!/usr/bin/env bash
# ENOBUFS test bed for #203 (Segmenter send accounting and limited retransmission).
#
# Builds a veth pair into a network namespace and puts a rate-limited tbf qdisc
# on the sender side, so the sender's device queue overflows deterministically.
# tbf tail-drops, so with IP_RECVERR set on the socket the drops come back to the
# sender as ENOBUFS; without it, sendmsg() reports success and the datagrams vanish.
#
# Needs root (or a --privileged container) and iproute2.
#
#   scripts/enobufs_testbed.sh up       # create the namespace, veth pair and qdisc
#   scripts/enobufs_testbed.sh status   # qdisc drops and the kernel UDP counters
#   scripts/enobufs_testbed.sh down     # remove everything
#
# Sizing: the tbf limit must be smaller than the socket's effective SO_SNDBUF,
# otherwise the sender blocks on its socket buffer and the queue never overflows.
# With the default net.core.wmem_max (212992) SO_SNDBUF is at most 425984; run
# e2sar_perf with '--bufsize 212992' unless wmem_max has been raised.
#
# Typical run (receiver inside the namespace, sender outside it, unlimited rate):
#   ip netns exec e2sar-rx build/bin/e2sar_perf -r --ip 10.203.0.2 --port 10000 \
#       -u 'ejfat://token@127.0.0.1:18020/lb/1?data=10.203.0.2:10000' --bufsize 212992 -d 30 &
#   build/bin/e2sar_perf -s --ip 10.203.0.1 --mtu 9000 --rate -1 --bufsize 212992 -n 1000 \
#       -u 'ejfat://token@127.0.0.1:18020/lb/1?data=10.203.0.2:10000'
# then compare the sender's counters with 'status' (OutDatagrams, SndbufErrors).
# RATE=200mbit keeps a slow receiver (e.g. under emulation) from dropping datagrams
# in its own socket buffer (RcvbufErrors).
set -euo pipefail

NS=${NS:-e2sar-rx}
TX_IF=${TX_IF:-e2s0}
RX_IF=${RX_IF:-e2s1}
TX_IP=${TX_IP:-10.203.0.1}
RX_IP=${RX_IP:-10.203.0.2}
PREFIX=${PREFIX:-24}
MTU=${MTU:-9000}
RATE=${RATE:-2gbit}
BURST=${BURST:-64kb}
LIMIT=${LIMIT:-64kb}

up() {
    ip netns add "$NS"
    ip link add "$TX_IF" type veth peer name "$RX_IF"
    ip link set "$RX_IF" netns "$NS"
    ip addr add "$TX_IP/$PREFIX" dev "$TX_IF"
    ip link set "$TX_IF" mtu "$MTU" up
    ip netns exec "$NS" ip addr add "$RX_IP/$PREFIX" dev "$RX_IF"
    ip netns exec "$NS" ip link set "$RX_IF" mtu "$MTU" up
    ip netns exec "$NS" ip link set lo up
    tc qdisc replace dev "$TX_IF" root tbf rate "$RATE" burst "$BURST" limit "$LIMIT"
    echo "Test bed up: $TX_IP ($TX_IF) -> $RX_IP ($RX_IF in netns $NS), tbf rate $RATE burst $BURST limit $LIMIT"
}

down() {
    ip link del "$TX_IF" 2>/dev/null || true
    ip netns del "$NS" 2>/dev/null || true
    echo "Test bed down"
}

status() {
    tc -s qdisc show dev "$TX_IF"
    # header and values of the sender's UDP counters
    echo "sender:"
    grep '^Udp:' /proc/net/snmp
    # the receiver's, inside the namespace: InDatagrams + RcvbufErrors accounts for
    # every datagram that left the qdisc
    echo "receiver (netns $NS):"
    ip netns exec "$NS" grep '^Udp:' /proc/net/snmp
}

case "${1:-}" in
    up) up ;;
    down) down ;;
    status) status ;;
    *) echo "Usage: $0 up|down|status" >&2; exit 1 ;;
esac
