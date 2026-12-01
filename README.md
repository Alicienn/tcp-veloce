# TCP-Veloce

**A Formally Verified, 100% Client-Side Cross-Layer TCP Stack for Low-Latency and High-Throughput Internet Access.**

> **AI Notice (Gemini 4 Neon):** This repository—including the Linux kernel modules, ns-3 model, Lean 4 formal proofs, benchmark scripts, and research paper—was designed, implemented, and documented with AI assistance (**Gemini 4 Neon**) under human direction. All formal proofs were mechanically verified by `lean` (0 `sorry`), and all empirical results were measured directly on Linux 6.8 and live Internet connections; however, this remains a research proof-of-concept and should be independently reviewed and tested before production deployment.

TCP-Veloce is a purely client-side Linux L2--L4 optimization stack that improves real-world upload speed, live HTTPS web responsiveness, and download bufferbloat latency **without modifying remote servers, CDNs, or ISP routers** while remaining 100% compatible with standard RFC TCP/IP.

- **Research Paper**: [paper/tcp_veloce_paper.pdf](paper/tcp_veloce_paper.pdf)
- **Formal Proofs**: **24 machine-checked theorems in Lean 4** (`proofs/TcpVeloceProofs.lean`, zero `sorry`, zero custom axioms)
- **Linux Kernel POC**: Loadable kernel modules (`tcp_veloce.ko` + `nf_veloce_rx.ko`) tested on Linux `6.8` with one-command install/uninstall
- **ns-3 Validation**: Full ns-3 model and reproducible 12-scenario benchmark suite (`ns3/`)

---

## End-User Impact (Before vs. After)

All live-Internet evaluations used balanced alternating trial orders with **zero excluded runs** (192 live-Internet trials total).

| End-User Metric | Baseline (Stock Linux: CUBIC + `fq_codel`) | **TCP-Veloce (Client-Side L2--L4)** | Measured Gain |
|---|---:|---:|---:|
| **Live-Internet Upload** (Speedtest, $n=12$) | `205.2 ± 12.3 Mbps` | **`234.5 ± 17.6 Mbps`** | **`+14.3%`** ($p=0.00022$, 11/12) |
| **Live-Internet 4-Flow Upload** (Cloudflare) | `208.1 ± 95.8 Mbps` | **`230.6 ± 67.0 Mbps`** | **`+10.8%`** (SD `−30%`) |
| **Live-Internet 1-Flow Download** (Cloudflare) | `237.0 ± 45.3 Mbps` | **`252.1 ± 14.1 Mbps`** | **`+6.4%`** (`3.2×` lower SD) |
| **Live-Internet Download** (Speedtest) | `229.4 Mbps` | **`229.7 Mbps`** | **100.1% parity** (zero throttling) |
| **Live 4-Site HTTPS Web Loading** ($n=39$) | `638.0 ± 155.1 ms` | **`573.0 ± 98.0 ms`** | **`−10.2%`** ($p=0.006$, SD `−37%`) |
| **Loaded Download Ping** (No ECN, vs. CUBIC) | `372.0 ms` (max `824 ms`, 59 retx) | **`81.8 ms`** (max `183 ms`, 2 retx) | **`−78.0%`** (`4.5×` less lag, 96.5% speed) |
| **Loaded Download Ping** (Virt-ECE, vs. CUBIC) | `372.0 ms` (max `892 ms`, 49 retx) | **`53.8 ms`** (max `127 ms`, **0 retx**) | **`−85.6%`** (`6.9×` less lag, `+9.1%` speed) |
| **4-Flow Multitasking** (40 Mbps, 40 ms) | `99.0 ms` RTT, 138 retx, Jain `0.923` | **`50.8 ms`, `0` retx, Jain `0.996`** | **`−48.7%` RTT, 0 loss** |
| **Coexistence vs. CUBIC** | BBR: Jain `0.759` (21.9% share) | **Jain `0.949`** (38.4% share) | **`+25%` fairer** than BBR |
| **Noisy Wi-Fi (1% Random Loss)** | `6.70 Mbps` (BBR: `4.60 Mbps`) | **`7.04 Mbps`** | **`+5%` vs. CUBIC / `+53%` vs. BBR** |

---

## How It Works (L2 / L3 / L4 Client-Side Architecture)

1. **Layer 2/3 — Native Kernel Pacing & Control-Plane Priority (`sch_fq` + Wi-Fi WMM)**:
   - Uses `sch_fq` (`low_rate_threshold 550kbit`) to pace bulk traffic at nanosecond granularity while keeping GSO/TSO intact.
   - Tags outbound TCP `SYN`/`FIN`/pure `ACK`/small interactive packets ($\le 256$ B), **UDP/53 DNS**, and **ICMP** with `TC_PRIO_INTERACTIVE` (qdisc Band 0) and RFC 8325 `AF41` DSCP (`0x88`, Wi-Fi 802.11e WMM `AC_VI`), preserving ECN bits bit-for-bit.
2. **Layer 3/4 — Fast Handshake & Socket Geometry**:
   - Enables `initcwnd 30`, `initrwnd 30`, TCP Fast Open (`tcp_fastopen=3`), disabled idle slow-start and autocorking, thin-stream linear timeouts, `TIME_WAIT` reuse, PLPMTUD, and 16 MB socket buffers.
3. **Layer 4 Sender (`linux-poc/tcp_veloce.c`, 104 B/socket)**:
   - Fixed-point BDP modeling with continuous proportional delay/ECN backpressure, asymmetric EWMA jitter filtering, bounded ACK-aggregation compensation (`extra_acked`), congestion-confirmed loss bounding, SRTT-anchored Competitive Mode (for fair CUBIC coexistence), and a 500 ms sliding-epoch `/24` shared path-state cache.
4. **Layer 3/4 Receiver (`linux-poc/nf_veloce_rx.c`)**:
   - Netfilter `LOCAL_IN/OUT` controller that leaves uncongested high-speed links untouched, while proactively bounding `rwnd` (strictly preserving RFC 793 monotonic right edges, zero window retraction) + optional Virtual-ECE under download bufferbloat.

---

## Quickstart (Linux 6.x)

### Prerequisites
```bash
sudo apt update && sudo apt install -y build-essential linux-headers-$(uname -r) iproute2
```

### Install & Activate (One Command)
```bash
cd linux-poc
sudo bash install_veloce_client.sh
```

### Restore Stock Linux Defaults (Instant, No Reboot)
```bash
cd linux-poc
sudo bash uninstall_veloce_client.sh
```

---

## Reproducibility

### 1. Verify Formal Proofs (Lean 4)
```bash
lean proofs/TcpVeloceProofs.lean
```
Expected: exit code `0`, zero warnings, zero `sorry` across all 24 theorems.

### 2. Run Linux Benchmarks
```bash
# Client-only download bufferbloat test vs. unmodified stock CUBIC server
sudo bash linux-poc/test_veloce_rx.sh

# Controlled Linux namespace 3-way stress suite (CUBIC vs. BBR vs. TCP-Veloce)
sudo bash linux-poc/run_controlled_suite.sh

# Live-Internet Cloudflare TLS 1.3 + 4-site HTTPS A/B campaign
sudo bash linux-poc/run_cloudflare_bench.sh
```

### 3. Rebuild Paper Figures & PDF
```bash
python3 paper/plot_results.py
cd paper && pdflatex tcp_veloce_paper.tex && pdflatex tcp_veloce_paper.tex
```

---

## Repository Structure

```text
├── linux-poc/   # Linux 6.x kernel modules (tcp_veloce.c, nf_veloce_rx.c), installer, benchmarks
├── ns3/         # ns-3 congestion control model and 12-scenario simulation benchmark
├── proofs/      # Lean 4 formal verification (24 machine-checked theorems)
├── paper/       # IEEE conference paper (LaTeX + compiled PDF + plotting script + figures)
└── results/     # Anonymized raw CSV datasets from ns-3 and live-Internet campaigns
```

## License

Licensed under **GPL-2.0-only** (see [LICENSE](LICENSE)).
