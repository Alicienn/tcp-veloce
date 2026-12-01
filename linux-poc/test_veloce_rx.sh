#!/usr/bin/env bash
# User-Only TCP-Veloce-Rx Test Suite:
#  A) Real Internet HTTPS compatibility check (Cloudflare, Google, GitHub)
#  B) Client-only download bufferbloat killer vs UNMODIFIED remote stock Linux CUBIC server
#     (compares Stock Client vs Veloce-Rx rwnd-only vs Veloce-Rx rwnd + Virtual-ECE)

set -euo pipefail

echo "=== TEST A: Real Internet HTTPS Compatibility with nf_veloce_rx ON ==="
echo admin | sudo -S -p '' bash -c "echo 1 > /sys/module/nf_veloce_rx/parameters/enabled; echo 1 > /sys/module/nf_veloce_rx/parameters/enable_vece"
for url in https://1.1.1.1 https://www.google.com https://github.com; do
    code=$(curl -sS -o /dev/null -w "HTTP %{http_code} (%{time_total}s)" --max-time 8 "$url")
    echo "  $url -> $code"
done

echo ""
echo "=== TEST B: Client-Only Download Bufferbloat vs UNMODIFIED Stock CUBIC Server ==="
echo "Bottleneck: 20 Mbps download, 40 ms base RTT, 1000 KB bloated FIFO buffer (400 ms max queue)"
echo "Remote server runs 100% UNMODIFIED stock Linux CUBIC (tcp_ecn=2)."

run_dl_test() {
    local mode="$1" en="$2" vece="$3"
    echo admin | sudo -S -p '' bash -s -- "$mode" "$en" "$vece" <<'INNER'
set -euo pipefail
mode="$1" en="$2" vece="$3"
pkill -x iperf3 2>/dev/null || true
ip netns del vrx_srv 2>/dev/null || true
ip netns del vrx_cli 2>/dev/null || true
echo "$en" > /sys/module/nf_veloce_rx/parameters/enabled
echo "$vece" > /sys/module/nf_veloce_rx/parameters/enable_vece

ip netns add vrx_srv
ip netns add vrx_cli
ip link add veth-srv type veth peer name veth-cli
ip link set veth-srv netns vrx_srv
ip link set veth-cli netns vrx_cli
ip netns exec vrx_srv ip addr add 10.88.0.1/24 dev veth-srv
ip netns exec vrx_srv ip link set veth-srv up
ip netns exec vrx_srv ip link set lo up
ip netns exec vrx_cli ip addr add 10.88.0.2/24 dev veth-cli
ip netns exec vrx_cli ip link set veth-cli up
ip netns exec vrx_cli ip link set lo up

# Server runs UNMODIFIED stock Linux CUBIC, ECN accept-only (default Internet server)
ip netns exec vrx_srv sysctl -qw net.ipv4.tcp_congestion_control=cubic
ip netns exec vrx_srv sysctl -qw net.ipv4.tcp_ecn=2
ip netns exec vrx_cli sysctl -qw net.ipv4.tcp_ecn=1

# Download bottleneck (srv -> cli): 20 Mbps, 40 ms RTT, 1000 KB bloated FIFO buffer
ip netns exec vrx_srv tc qdisc replace dev veth-srv root handle 1: netem delay 20ms limit 100000
ip netns exec vrx_srv tc qdisc add dev veth-srv parent 1: handle 2: tbf rate 20mbit burst 128kbit limit 1000kb
ip netns exec vrx_cli tc qdisc replace dev veth-cli root netem delay 20ms

ip netns exec vrx_srv iperf3 -s -D -p 5209 >/dev/null
sleep 0.3

ip netns exec vrx_cli ping -i 0.2 -c 70 10.88.0.1 > /tmp/vrx_ping.txt 2>&1 &
PING_PID=$!

J=$(ip netns exec vrx_cli iperf3 -c 10.88.0.1 -p 5209 -R -t 15 -J)
wait $PING_PID || true

MBPS=$(echo "$J" | python3 -c "import sys,json; d=json.load(sys.stdin); print(f\"{d['end']['sum_received']['bits_per_second']/1e6:.2f}\")")
RETX=$(echo "$J" | python3 -c "import sys,json; d=json.load(sys.stdin); print(d['end']['sum_sent'].get('retransmits', 0))")
RTT=$(grep -oP 'rtt min/avg/max/mdev = [0-9.]+/\K[0-9.]+' /tmp/vrx_ping.txt || echo NA)
RTT_MAX=$(grep -oP 'rtt min/avg/max/mdev = [0-9.]+/[0-9.]+/\K[0-9.]+' /tmp/vrx_ping.txt || echo NA)
printf "  %-38s | DL=%6s Mbps | AvgPing=%7s ms | MaxPing=%7s ms | SrvRetx=%s\n" \
    "$mode" "$MBPS" "$RTT" "$RTT_MAX" "$RETX"

pkill -x iperf3 2>/dev/null || true
ip netns del vrx_srv 2>/dev/null || true
ip netns del vrx_cli 2>/dev/null || true
INNER
}

run_dl_test "Stock_Linux_Client (nf_veloce_rx OFF)" 0 0
run_dl_test "Veloce_Rx_Client   (rwnd only)"       1 0
run_dl_test "Veloce_Rx_Client   (rwnd + Virt-ECE)" 1 1

echo ""
echo "=== /proc/veloce_rx_stats ==="
cat /proc/veloce_rx_stats
