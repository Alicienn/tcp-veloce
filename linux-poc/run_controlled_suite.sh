#!/usr/bin/env bash
# Comprehensive Real Linux Kernel Controlled Testbed for TCP-Veloce v1.0
# Compares: CUBIC, BBR, and TCP-Veloce v1.0 across 7 scenarios on real Linux TCP stack.
# Outputs raw CSV with per-repetition metrics for statistical confidence intervals.

set -euo pipefail

REPS="${REPS:-3}"
DUR="${DUR:-12}"
CCS="${CCS:-cubic bbr veloce}"
OUT="${OUT:-$HOME/tcp-veloce/results/vm-v3-controlled.csv}"

mkdir -p "$(dirname "$OUT")"

cleanup() {
    pkill -f "iperf3 -s -p 520" 2>/dev/null || true
    ip netns del veloce_s 2>/dev/null || true
    ip netns del veloce_r 2>/dev/null || true
}
trap cleanup EXIT

modprobe sch_netem 2>/dev/null || true
modprobe sch_tbf   2>/dev/null || true
modprobe sch_red   2>/dev/null || true
modprobe sch_fq    2>/dev/null || true
modprobe tcp_bbr   2>/dev/null || true

setup_netns() {
    cleanup
    ip netns add veloce_s
    ip netns add veloce_r
    ip link add veth-vs type veth peer name veth-vr
    ip link set veth-vs netns veloce_s
    ip link set veth-vr netns veloce_r
    ip netns exec veloce_s ip addr add 10.99.0.1/24 dev veth-vs
    ip netns exec veloce_s ip link set veth-vs up
    ip netns exec veloce_s ip link set lo up
    ip netns exec veloce_r ip addr add 10.99.0.2/24 dev veth-vr
    ip netns exec veloce_r ip link set veth-vr up
    ip netns exec veloce_r ip link set lo up
    ip netns exec veloce_s sysctl -qw net.ipv4.tcp_ecn=1
    ip netns exec veloce_r sysctl -qw net.ipv4.tcp_ecn=1
}

run_single_flow() {
    local rep="$1" name="$2" rate="$3" delay="$4" jitter="$5" loss="$6" limit="$7" ecn="$8" cc="$9"
    setup_netns

    if [ "$jitter" = "0ms" ]; then
        ip netns exec veloce_s tc qdisc replace dev veth-vs root handle 1: netem delay "${delay}" loss "${loss}" limit 100000
    else
        ip netns exec veloce_s tc qdisc replace dev veth-vs root handle 1: netem delay "${delay}" "${jitter}" distribution normal loss "${loss}" limit 100000
    fi
    ip netns exec veloce_s tc qdisc add dev veth-vs parent 1: handle 2: tbf rate "${rate}" burst 128kbit limit "${limit}"
    if [ "$ecn" = "1" ]; then
        ip netns exec veloce_s tc qdisc add dev veth-vs parent 2:1 handle 3: red limit "${limit}" min 6000 max 6000 avpkt 1500 burst 20 probability 1.0 ecn
    fi
    ip netns exec veloce_r tc qdisc replace dev veth-vr root netem delay "${delay}"

    ip netns exec veloce_r iperf3 -s -D -p 5201 >/dev/null
    sleep 0.3

    ip netns exec veloce_s ping -i 0.2 -c $((DUR * 5)) 10.99.0.2 > /tmp/veloce_ping.txt 2>&1 &
    local ping_pid=$!

    local j
    j=$(ip netns exec veloce_s iperf3 -c 10.99.0.2 -p 5201 -t "${DUR}" -C "${cc}" -J)
    wait "${ping_pid}" || true

    local mbps retrans rtt_avg
    mbps=$(echo "$j" | python3 -c "import sys,json; d=json.load(sys.stdin); print(f\"{d['end']['sum_received']['bits_per_second']/1e6:.2f}\")")
    retrans=$(echo "$j" | python3 -c "import sys,json; d=json.load(sys.stdin); print(d['end']['sum_sent'].get('retransmits', 0))")
    rtt_avg=$(grep -oP 'rtt min/avg/max/mdev = [0-9.]+/\K[0-9.]+' /tmp/veloce_ping.txt || echo "NA")
    echo "${rep},${name},${cc},${mbps},${rtt_avg},${retrans},1.000," | tee -a "$OUT"
}

run_multiflow_4x() {
    local rep="$1" cc="$2"
    setup_netns
    ip netns exec veloce_s tc qdisc replace dev veth-vs root handle 1: netem delay 20ms limit 100000
    ip netns exec veloce_s tc qdisc add dev veth-vs parent 1: handle 2: tbf rate 40mbit burst 256kbit limit 400kb
    ip netns exec veloce_r tc qdisc replace dev veth-vr root netem delay 20ms

    for p in 5201 5202 5203 5204; do
        ip netns exec veloce_r iperf3 -s -D -p "$p" >/dev/null
    done
    sleep 0.3

    ip netns exec veloce_s ping -i 0.2 -c $((DUR * 5)) 10.99.0.2 > /tmp/veloce_ping.txt 2>&1 &
    local ping_pid=$!

    local pids=()
    for idx in 1 2 3 4; do
        ip netns exec veloce_s iperf3 -c 10.99.0.2 -p $((5200 + idx)) -t "${DUR}" -C "${cc}" -J > "/tmp/veloce_mf_${idx}.json" &
        pids+=($!)
    done
    for pid in "${pids[@]}"; do wait "$pid" || true; done
    wait "${ping_pid}" || true

    local stats rtt_avg
    rtt_avg=$(grep -oP 'rtt min/avg/max/mdev = [0-9.]+/\K[0-9.]+' /tmp/veloce_ping.txt || echo "NA")
    stats=$(python3 - <<'PY'
import json
rates, ret = [], 0
for i in range(1, 5):
    with open(f"/tmp/veloce_mf_{i}.json") as f:
        d = json.load(f)
    rates.append(d["end"]["sum_received"]["bits_per_second"] / 1e6)
    ret += d["end"]["sum_sent"].get("retransmits", 0)
s = sum(rates)
s2 = sum(x*x for x in rates)
jain = (s*s) / (len(rates) * s2) if s2 > 0 else 1.0
print(f"{s:.2f},{ret},{jain:.3f}")
PY
)
    local mbps retrans jain
    IFS=',' read -r mbps retrans jain <<< "$stats"
    echo "${rep},MultiFlow_4x_40M,${cc},${mbps},${rtt_avg},${retrans},${jain}," | tee -a "$OUT"
}

run_coex_cubic() {
    local rep="$1" cc="$2"
    setup_netns
    ip netns exec veloce_s tc qdisc replace dev veth-vs root handle 1: netem delay 20ms limit 100000
    ip netns exec veloce_s tc qdisc add dev veth-vs parent 1: handle 2: tbf rate 20mbit burst 128kbit limit 200kb
    ip netns exec veloce_r tc qdisc replace dev veth-vr root netem delay 20ms

    ip netns exec veloce_r iperf3 -s -D -p 5201 >/dev/null
    ip netns exec veloce_r iperf3 -s -D -p 5202 >/dev/null
    sleep 0.3

    ip netns exec veloce_s ping -i 0.2 -c $((DUR * 5)) 10.99.0.2 > /tmp/veloce_ping.txt 2>&1 &
    local ping_pid=$!

    ip netns exec veloce_s iperf3 -c 10.99.0.2 -p 5201 -t "${DUR}" -C cubic -J > /tmp/veloce_coex_0.json &
    local p0=$!
    ip netns exec veloce_s iperf3 -c 10.99.0.2 -p 5202 -t "${DUR}" -C "${cc}" -J > /tmp/veloce_coex_1.json &
    local p1=$!
    wait "$p0" || true
    wait "$p1" || true
    wait "${ping_pid}" || true

    local stats rtt_avg
    rtt_avg=$(grep -oP 'rtt min/avg/max/mdev = [0-9.]+/\K[0-9.]+' /tmp/veloce_ping.txt || echo "NA")
    stats=$(python3 - <<'PY'
import json
with open("/tmp/veloce_coex_0.json") as f: d0 = json.load(f)
with open("/tmp/veloce_coex_1.json") as f: d1 = json.load(f)
r0 = d0["end"]["sum_received"]["bits_per_second"] / 1e6
r1 = d1["end"]["sum_received"]["bits_per_second"] / 1e6
ret = d0["end"]["sum_sent"].get("retransmits", 0) + d1["end"]["sum_sent"].get("retransmits", 0)
tot = r0 + r1
jain = (tot*tot) / (2.0 * (r0*r0 + r1*r1)) if tot > 0 else 1.0
s0 = 100.0 * r0 / tot if tot > 0 else 0.0
s1 = 100.0 * r1 / tot if tot > 0 else 0.0
print(f"{tot:.2f},{ret},{jain:.3f},CUBIC={r0:.2f}({s0:.1f}%)|CC={r1:.2f}({s1:.1f}%)")
PY
)
    local mbps retrans jain notes
    IFS=',' read -r mbps retrans jain notes <<< "$stats"
    echo "${rep},Coex_vs_CUBIC_20M,${cc},${mbps},${rtt_avg},${retrans},${jain},${notes}" | tee -a "$OUT"
}

echo "Rep,Scenario,Protocol,Goodput_Mbps,LoadedRTT_ms,Retransmits,JainFairness,Notes" | tee "$OUT"

for rep in $(seq 1 "$REPS"); do
    for cc in ${CCS}; do
        run_single_flow "$rep" "Bufferbloat_20M_40ms" "20mbit" "20ms" "0ms" "0%"   "1000kb" "0" "$cc"
        run_single_flow "$rep" "ShallowBuf_20M_40ms"  "20mbit" "20ms" "0ms" "0%"   "50kb"   "0" "$cc"
        run_single_flow "$rep" "WiFiLoss_20M_40ms"    "20mbit" "20ms" "0ms" "0.5%" "200kb"  "0" "$cc"
        run_single_flow "$rep" "WiFiJitter_20M_40ms"  "20mbit" "20ms" "4ms" "0.3%" "200kb"  "0" "$cc"
        run_single_flow "$rep" "ECN_L4S_20M_40ms"     "20mbit" "20ms" "0ms" "0%"   "200kb"  "1" "$cc"
        run_multiflow_4x "$rep" "$cc"
        if [ "$cc" != "cubic" ]; then
            run_coex_cubic "$rep" "$cc"
        fi
    done
done
