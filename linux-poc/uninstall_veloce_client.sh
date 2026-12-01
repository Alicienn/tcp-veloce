#!/usr/bin/env bash
# Restore Stock Linux L2/L3/L4 TCP defaults cleanly.
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
    echo "Please run as root: sudo bash $0" >&2
    exit 1
fi

DEV=$(ip route show default | awk '/default/{print $5; exit}')
GW=$(ip route show default | awk '/default/{print $3; exit}')

sysctl -qw net.ipv4.tcp_congestion_control=cubic
sysctl -qw net.ipv4.tcp_notsent_lowat=4294967295
sysctl -qw net.ipv4.tcp_slow_start_after_idle=1
sysctl -qw net.ipv4.tcp_fastopen=1
sysctl -qw net.ipv4.tcp_mtu_probing=0
sysctl -qw net.ipv4.tcp_ecn=2
sysctl -qw net.ipv4.tcp_autocorking=1
sysctl -qw net.ipv4.tcp_thin_linear_timeouts=0
sysctl -qw net.ipv4.tcp_tw_reuse=2
sysctl -qw net.ipv4.tcp_fin_timeout=60
sysctl -qw net.core.netdev_max_backlog=1000
sysctl -qw "net.ipv4.tcp_rmem=4096 131072 6291456"
sysctl -qw "net.ipv4.tcp_wmem=4096 16384 4194304"
if [ -n "$DEV" ] && [ -n "$GW" ]; then
    ip route change default via "$GW" dev "$DEV" initcwnd 10 initrwnd 10 2>/dev/null || true
    tc qdisc replace dev "$DEV" root fq_codel 2>/dev/null || true
fi
rmmod nf_veloce_rx 2>/dev/null || true
rmmod tcp_veloce 2>/dev/null || true
echo "Restored Stock Linux TCP ($(sysctl -n net.ipv4.tcp_congestion_control), $(tc qdisc show dev "$DEV" | head -n1))."
