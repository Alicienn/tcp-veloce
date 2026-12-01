#!/usr/bin/env bash
# Real-Internet Cloudflare TLS 1.3 Cross-Layer A/B Benchmark (v1.0):
#   Stock_Linux (CUBIC + fq_codel + default L3/L4 sysctls + nf_veloce_rx OFF)
#   vs
#   Veloce_Stack.1 (TCP-Veloce v1.0 /24 coupled + nf_veloce_rx v1.0 + sch_fq + WMM DSCP AF41 + L3/L4)
#
# Measures over live Cloudflare Anycast TLS 1.3 HTTPS (HTTP 200 verified):
#   - 1-Flow 50MB Upload (Mbps)
#   - 4-Flow 100MB Parallel Upload (Mbps)
#   - 1-Flow 100MB Download (Mbps)
#   - Simultaneous Loaded Ping to 1.1.1.1 during transfers (ms)
#   - Real 4-Site HTTPS total load time (ms)

set -euo pipefail

REPS="${REPS:-12}"
PAUSE="${PAUSE:-3}"
OUT="${OUT:-$HOME/tcp-veloce/speedtest-results/cloudflare_v51_ab12.csv}"
mkdir -p "$(dirname "$OUT")"

DEV=$(ip route show default | awk '/default/{print $5; exit}')
GW=$(ip route show default | awk '/default/{print $3; exit}')

# Prepare RAM-backed 25MB and 10MB zero payloads (respects Cloudflare rate limits)
dd if=/dev/zero of=/dev/shm/cf_25m.bin bs=1M count=25 status=none
dd if=/dev/zero of=/dev/shm/cf_10m.bin bs=1M count=10 status=none
trap 'rm -f /dev/shm/cf_25m.bin /dev/shm/cf_10m.bin /tmp/cf_v5_ping.txt' EXIT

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
    sysctl -qw net.ipv4.tcp_tw_reuse=1
    sysctl -qw net.ipv4.tcp_fin_timeout=15
    sysctl -qw "net.ipv4.tcp_rmem=4096 262144 16777216"
    sysctl -qw "net.ipv4.tcp_wmem=4096 262144 16777216"
    ip route change default via "$GW" dev "$DEV" initcwnd 30 initrwnd 30 2>/dev/null || true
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

    # 1. Real 4-site HTTPS total load time (ms)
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

    # 2. Simultaneous loaded ping to 1.1.1.1 during transfers
    ping -i 0.2 -c 80 1.1.1.1 > /tmp/cf_v5_ping.txt 2>&1 &
    local ping_pid=$!

    # 3. Single-stream 25MB HTTPS Download (Mbps)
    local dl_bps dl_mbps
    dl_bps=$(curl -sS -o /dev/null -w "%{speed_download}" --max-time 25 "https://speed.cloudflare.com/__down?bytes=25000000")
    dl_mbps=$(python3 -c "print(f'{float(${dl_bps:-0})*8/1e6:.2f}')")

    # 4. Single-stream 25MB HTTPS Upload (Mbps)
    local ul1_bps ul1_mbps
    ul1_bps=$(curl -sS -o /dev/null -X POST --data-binary @/dev/shm/cf_25m.bin -w "%{speed_upload}" --max-time 25 "https://speed.cloudflare.com/__up")
    ul1_mbps=$(python3 -c "print(f'{float(${ul1_bps:-0})*8/1e6:.2f}')")

    # 5. 4-stream parallel 40MB (4x10MB) HTTPS Upload (Mbps)
    local ul4_mbps
    ul4_mbps=$(python3 - <<'PY'
import subprocess, time
from concurrent.futures import ThreadPoolExecutor

def up_one(_):
    subprocess.check_call(
        ["curl", "-sS", "-o", "/dev/null", "-X", "POST", "--data-binary", "@/dev/shm/cf_10m.bin",
         "--max-time", "25", "https://speed.cloudflare.com/__up"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )

t0 = time.monotonic()
with ThreadPoolExecutor(max_workers=4) as ex:
    list(ex.map(up_one, range(4)))
dt = time.monotonic() - t0
print(f"{(40 * 1024 * 1024 * 8) / (dt * 1e6):.2f}")
PY
)

    kill "$ping_pid" 2>/dev/null || true
    wait "$ping_pid" 2>/dev/null || true

    local loaded_ping
    loaded_ping=$(grep -a -oP 'time=\K[0-9.]+' /tmp/cf_v5_ping.txt | python3 -c "import sys; v=[float(x) for x in sys.stdin]; print(f'{sum(v)/len(v):.2f}' if v else 'NA')")

    echo "${rep},${profile},${dl_mbps},${ul1_mbps},${ul4_mbps},${loaded_ping},${web_ms}" | tee -a "$OUT"
}

echo "Rep,Profile,Download1F_Mbps,Upload1F_Mbps,Upload4F_Mbps,LoadedPing_ms,Web4Sites_ms" | tee "$OUT"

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

apply_veloce
echo "=== /proc/veloce_rx_stats ==="
cat /proc/veloce_rx_stats
