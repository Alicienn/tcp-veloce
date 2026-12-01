#!/usr/bin/env bash
# Real-Internet Cross-Layer A/B Benchmark:
#   Stock_Linux (CUBIC + fq_codel + default L3/L4 sysctls + nf_veloce_rx OFF)
#   vs
#   Veloce_Stack (TCP-Veloce v1.0 + nf_veloce_rx v1.0 + L2 priority/qdisc + L3/L4 tuning)
#
# Measures: Download Mbps, Upload Mbps, Idle Ping, LOADED Ping (1.1.1.1 during transfer),
# and real HTTPS multi-site total load time (ms) in balanced alternating pairs!

set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPS="${REPS:-8}"
SERVER_ID="${SERVER_ID:-14679}"
PAUSE="${PAUSE:-4}"
OUT="${OUT:-$HOME/tcp-veloce/speedtest-results/stack_v4_ab.csv}"

mkdir -p "$(dirname "$OUT")"

DEV=$(ip route show default | awk '/default/{print $5; exit}')
GW=$(ip route show default | awk '/default/{print $3; exit}')

apply_stock() {
    sysctl -qw net.ipv4.tcp_congestion_control=cubic
    sysctl -qw net.ipv4.tcp_notsent_lowat=4294967295
    sysctl -qw net.ipv4.tcp_slow_start_after_idle=1
    sysctl -qw net.ipv4.tcp_fastopen=1
    sysctl -qw net.ipv4.tcp_mtu_probing=0
    sysctl -qw net.ipv4.tcp_ecn=2
    sysctl -qw net.ipv4.tcp_autocorking=1
    sysctl -qw net.ipv4.tcp_thin_linear_timeouts=0
    sysctl -qw "net.ipv4.tcp_rmem=4096 131072 6291456"
    sysctl -qw "net.ipv4.tcp_wmem=4096 16384 4194304"
    ip route change default via "$GW" dev "$DEV" initcwnd 10 initrwnd 10 2>/dev/null || true
    tc qdisc replace dev "$DEV" root fq_codel 2>/dev/null || true
    echo 0 > /sys/module/nf_veloce_rx/parameters/enabled
    echo 0 > /sys/module/nf_veloce_rx/parameters/enable_l2_prio
    echo 0 > /sys/module/nf_veloce_rx/parameters/enable_dscp_wmm
    echo 0 > /sys/module/nf_veloce_rx/parameters/enable_ack_thinning
}

apply_veloce() {
    sysctl -qw net.ipv4.tcp_congestion_control=veloce
    sysctl -qw net.ipv4.tcp_notsent_lowat=4294967295
    sysctl -qw net.ipv4.tcp_slow_start_after_idle=0
    sysctl -qw net.ipv4.tcp_fastopen=3
    sysctl -qw net.ipv4.tcp_mtu_probing=1
    sysctl -qw net.ipv4.tcp_ecn=1
    sysctl -qw net.ipv4.tcp_autocorking=0
    sysctl -qw net.ipv4.tcp_thin_linear_timeouts=1
    sysctl -qw "net.ipv4.tcp_rmem=4096 262144 16777216"
    sysctl -qw "net.ipv4.tcp_wmem=4096 262144 16777216"
    ip route change default via "$GW" dev "$DEV" initcwnd 20 initrwnd 30 2>/dev/null || true
    if modprobe sch_fq 2>/dev/null; then
        tc qdisc replace dev "$DEV" root fq pacing low_rate_threshold 550kbit initial_quantum 20000 2>/dev/null || \
        tc qdisc replace dev "$DEV" root fq 2>/dev/null || true
    fi
    echo 1 > /sys/module/tcp_veloce/parameters/enable_path_cache
    echo 1 > /sys/module/tcp_veloce/parameters/enable_coupled_budget
    echo 1 > /sys/module/nf_veloce_rx/parameters/enabled
    echo 0 > /sys/module/nf_veloce_rx/parameters/enable_vece
    echo 1 > /sys/module/nf_veloce_rx/parameters/enable_l2_prio
    echo 1 > /sys/module/nf_veloce_rx/parameters/enable_dscp_wmm
    echo 0 > /sys/module/nf_veloce_rx/parameters/enable_ack_thinning
}

run_one() {
    local rep="$1" profile="$2"
    if [ "$profile" = "Stock_Linux" ]; then
        apply_stock
    else
        apply_veloce
    fi
    sleep 1

    # 1. Real HTTPS multi-site load time (sum of 4 fresh HTTPS fetches in ms)
    local web_ms
    web_ms=$(python3 - <<'PY'
import subprocess
urls = ["https://1.1.1.1", "https://www.google.com", "https://github.com", "https://www.cloudflare.com"]
tot = 0.0
for u in urls:
    out = subprocess.check_output(["curl", "-sS", "-o", "/dev/null", "-w", "%{time_total}", "--max-time", "8", u]).decode().strip()
    tot += float(out) * 1000.0
print(f"{tot:.1f}")
PY
)

    # 2. Simultaneous loaded ping to 1.1.1.1 during real Internet Speedtest
    ping -i 0.25 -c 70 1.1.1.1 > /tmp/stack_v4_ping.txt 2>&1 &
    local ping_pid=$!

    local line
    line=$(python3 "$HERE/speedtest.py" --secure --server "$SERVER_ID" --csv)
    kill "$ping_pid" 2>/dev/null || true
    wait "$ping_pid" 2>/dev/null || true

    local dl_mbps ul_mbps idle_ping loaded_ping
    idle_ping=$(echo "$line" | awk -F',' '{printf "%.2f", $6}')
    dl_mbps=$(echo "$line" | awk -F',' '{printf "%.2f", $7/1e6}')
    ul_mbps=$(echo "$line" | awk -F',' '{printf "%.2f", $8/1e6}')
    loaded_ping=$(grep -oP 'time=\K[0-9.]+' /tmp/stack_v4_ping.txt | python3 -c "import sys; v=[float(x) for x in sys.stdin]; print(f'{sum(v)/len(v):.2f}' if v else 'NA')")

    echo "${rep},${profile},${dl_mbps},${ul_mbps},${idle_ping},${loaded_ping},${web_ms}" | tee -a "$OUT"
}

echo "Rep,Profile,Download_Mbps,Upload_Mbps,IdlePing_ms,LoadedPing_ms,Web4Sites_ms" | tee "$OUT"

for rep in $(seq 1 "$REPS"); do
    if [ $((rep % 2)) -eq 1 ]; then
        run_one "$rep" "Stock_Linux"
        sleep "$PAUSE"
        run_one "$rep" "Veloce_Stack"
    else
        run_one "$rep" "Veloce_Stack"
        sleep "$PAUSE"
        run_one "$rep" "Stock_Linux"
    fi
    sleep "$PAUSE"
done

# Leave Veloce Stack v4 active at the end
apply_veloce
echo "=== /proc/veloce_rx_stats ==="
cat /proc/veloce_rx_stats
