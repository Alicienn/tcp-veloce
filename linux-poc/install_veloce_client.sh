#!/usr/bin/env bash
# One-Click User-Only Linux Installer for TCP-Veloce-Stack v1.0 (Full Cross-Layer L2/L3/L4):
#   L2/Qdisc: sch_fq (native kernel pacing + 3-band priority + GSO intact) on default egress NIC
#   L3/Route: initcwnd 20, initrwnd 30, PLPMTUD (tcp_mtu_probing=1), ECN (tcp_ecn=1)
#   L4/Sock : tcp_slow_start_after_idle=0, tcp_fastopen=3, tcp_rmem/wmem 16MB
#   L4 Tx   : tcp_veloce.ko v1.0 (Cross-Flow Shared /24 Path Cache + extra_acked + EWMA)
#   L3/L4 Rx: nf_veloce_rx.ko v1.0 (L2 SYN/ACK Priority + Queue-Triggered Dynamic rwnd)
#
# 100% user-side, 100% RFC compliant, zero server or router changes required.

set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ "$(id -u)" -ne 0 ]; then
    echo "Please run as root: sudo bash $0" >&2
    exit 1
fi

DEV=$(ip route show default | awk '/default/{print $5; exit}')
GW=$(ip route show default | awk '/default/{print $3; exit}')

echo "==> [1/5] Building tcp_veloce.ko (v1.0) and nf_veloce_rx.ko (v1.0)..."
make -C "$HERE" clean >/dev/null 2>&1 || true
make -C "$HERE" all

echo "==> [2/5] Configuring L2 pacing & priority qdisc (sch_fq) on $DEV..."
if modprobe sch_fq 2>/dev/null && tc qdisc replace dev "$DEV" root fq pacing low_rate_threshold 550kbit initial_quantum 20000 2>/dev/null; then
    echo "  Installed: sch_fq (kernel pacing + interactive priority bands, GSO intact)"
elif modprobe sch_fq 2>/dev/null && tc qdisc replace dev "$DEV" root fq 2>/dev/null; then
    echo "  Installed: sch_fq (per-flow pacing)"
else
    echo "  Keeping default qdisc ($(tc qdisc show dev "$DEV" | head -n1))"
fi

echo "==> [3/5] Applying L3/L4 socket & route optimizations..."
sysctl -qw net.ipv4.tcp_notsent_lowat=4294967295
sysctl -qw net.ipv4.tcp_slow_start_after_idle=0
sysctl -qw net.ipv4.tcp_fastopen=3
sysctl -qw net.ipv4.tcp_mtu_probing=1
sysctl -qw net.ipv4.tcp_ecn=1
sysctl -qw net.ipv4.tcp_autocorking=0
sysctl -qw net.ipv4.tcp_thin_linear_timeouts=1
sysctl -qw net.ipv4.tcp_tw_reuse=1
sysctl -qw net.ipv4.tcp_fin_timeout=15
sysctl -qw net.core.netdev_max_backlog=16384
sysctl -qw "net.ipv4.tcp_rmem=4096 262144 16777216"
sysctl -qw "net.ipv4.tcp_wmem=4096 262144 16777216"
if [ -n "$DEV" ] && [ -n "$GW" ]; then
    ip route change default via "$GW" dev "$DEV" initcwnd 30 initrwnd 30 2>/dev/null || true
fi

echo "==> [4/5] Loading TCP-Veloce v1.0 (Epoch /24) + nf_veloce_rx v1.0 (Rx + WMM DSCP + DNS/ICMP)..."
sysctl -qw net.ipv4.tcp_congestion_control=cubic
rmmod nf_veloce_rx 2>/dev/null || true
rmmod tcp_veloce 2>/dev/null || true
insmod "$HERE/tcp_veloce.ko" enable_path_cache=1 enable_coupled_budget=1
modprobe tcp_bbr 2>/dev/null || true
sysctl -qw net.ipv4.tcp_congestion_control=veloce
sysctl -qw net.ipv4.tcp_allowed_congestion_control="reno cubic bbr veloce"
insmod "$HERE/nf_veloce_rx.ko" enabled=1 enable_vece=0 enable_l2_prio=1 enable_dscp_wmm=1 enable_ack_thinning=0

echo "==> [5/5] Active TCP-Veloce-Stack v1.0 status:"
echo "  Egress NIC  : $DEV (via $GW)"
echo "  Qdisc       : $(tc qdisc show dev "$DEV" | head -n1)"
echo "  Upload CC   : $(sysctl -n net.ipv4.tcp_congestion_control)"
echo "  Modules     : $(lsmod | awk '/veloce/{printf "%s ", $1}')"
cat /proc/veloce_rx_stats | sed 's/^/    /'
