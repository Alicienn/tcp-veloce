// SPDX-License-Identifier: GPL-2.0-only
/*
 * nf_veloce_rx: User-Only Receiver-Side TCP Optimizer (Dynamic rwnd + Virtual-ECE)
 *
 * Runs purely on the user's Linux machine via Netfilter LOCAL_IN / LOCAL_OUT hooks.
 * Requires ZERO changes to remote servers or routers and remains 100% RFC 793/7323/3168
 * compliant:
 *   1. Tracks per-flow incoming delivery rate (B_rx) and RTT via TCP Timestamps / SYN-ACK.
 *   2. Dynamically clamps the outgoing advertised Receive Window (rwnd) near BDP
 *      so unmodified remote CUBIC servers cannot fill ISP/router download buffers.
 *   3. Enforces RFC 793 monotonic right window edge (never retracts advertised window)
 *      and never advertises more than the local Linux socket buffer (memory safe).
 *   4. Optionally synthesizes Virtual-ECE on ECN-negotiated flows when queuing delay
 *      exceeds 2 * d_target, turning non-ECN bottlenecks into virtual zero-loss ECN paths.
 *
 * Formally verified safety & bufferbloat bounds: Theorems 16-18 in TcpVeloceProofs.lean.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/ip.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/skbuff.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/atomic.h>
#include <linux/pkt_sched.h>
#include <net/checksum.h>
#include <net/dsfield.h>
#include <net/tcp.h>

#define VRX_SETS        256U
#define VRX_WAYS        4U
#define VRX_BW_SLOTS    6U
#define VRX_SCALE       10U
#define VRX_UNIT        (1U << VRX_SCALE) /* 1024 == 1.0 */
#define VRX_IDLE_NS     (30ULL * NSEC_PER_SEC)
#define VRX_MINRTT_NS   (30ULL * NSEC_PER_SEC)

static uint enabled = 1U;
module_param(enabled, uint, 0644);
MODULE_PARM_DESC(enabled, "Enable dynamic rwnd shaping (1=on, 0=bypass)");

static uint enable_vece = 0U;
module_param(enable_vece, uint, 0644);
MODULE_PARM_DESC(enable_vece, "Enable Virtual-ECE marking on ECN-capable flows (1=on, 0=off)");

static uint enable_l2_prio = 1U;
module_param(enable_l2_prio, uint, 0644);
MODULE_PARM_DESC(enable_l2_prio, "Tag SYN/FIN/ACK/small interactive TCP packets with TC_PRIO_INTERACTIVE");

static uint enable_dscp_wmm = 1U;
module_param(enable_dscp_wmm, uint, 0644);
MODULE_PARM_DESC(enable_dscp_wmm, "Mark interactive/control packets with RFC 8325 AF41 DSCP for Wi-Fi WMM AC_VI (preserves ECN)");

static uint enable_ack_thinning = 0U;
module_param(enable_ack_thinning, uint, 0644);
MODULE_PARM_DESC(enable_ack_thinning, "Stateless pure-ACK thinning (0=off, prefer L2 sch_cake ack-filter)");

static uint min_rwnd_kb = 32U;
module_param(min_rwnd_kb, uint, 0644);
MODULE_PARM_DESC(min_rwnd_kb, "Minimum shaped receive window in KiB (default 32)");

static uint target_dq_ms = 6U;
module_param(target_dq_ms, uint, 0644);
MODULE_PARM_DESC(target_dq_ms, "Maximum target queuing delay in ms (default 6)");

static atomic64_t stat_flows_created = ATOMIC64_INIT(0);
static atomic64_t stat_acks_clamped  = ATOMIC64_INIT(0);
static atomic64_t stat_acks_thinned  = ATOMIC64_INIT(0);
static atomic64_t stat_prio_tagged   = ATOMIC64_INIT(0);
static atomic64_t stat_dscp_marked   = ATOMIC64_INIT(0);
static atomic64_t stat_vece_marked   = ATOMIC64_INIT(0);
static atomic_t   stat_last_min_rtt  = ATOMIC_INIT(0);
static atomic_t   stat_last_dq       = ATOMIC_INIT(0);
static atomic_t   stat_last_bw_kbps  = ATOMIC_INIT(0);

struct vrx_flow {
	__be32 local_ip;
	__be32 remote_ip;
	__be16 local_port;
	__be16 remote_port;
	u64    last_seen_ns;
	u64    syn_ns;
	u64    min_rtt_stamp_ns;
	u64    bw_win_start_ns;
	u64    total_rx_bytes;
	u64    win_rx_bytes;
	u64    bw_slots[VRX_BW_SLOTS]; /* bytes/sec */
	u32    syn_rtt_us;             /* Initial SYN-ACK RTT (NAT proxy guard) */
	u32    min_rtt_us;
	u32    dq_smooth_us;
	u32    last_out_tsval;
	u64    last_out_ts_ns;
	u64    congested_until_ns;     /* Hysteresis latch for non-ECN rwnd drain */
	u32    max_right_edge;
	u32    last_ack_seq;
	u32    win_count;
	u16    last_out_win;
	u8     bw_idx;
	u8     wscale;
	u8     thin_toggle;
	u8     in_use:1,
	       edge_valid:1,
	       ecn_syn:1,
	       ecn_capable:1,
	       has_ts:1;
};

struct vrx_bucket {
	spinlock_t      lock;
	struct vrx_flow ways[VRX_WAYS];
};

static struct vrx_bucket vrx_table[VRX_SETS];

static inline u32 vrx_hash(__be32 lip, __be32 rip, __be16 lp, __be16 rp)
{
	u32 h = (__force u32)lip ^ ((__force u32)rip * 2654435761U);

	h ^= (((u32)(__force u16)lp << 16) | (__force u16)rp);
	h ^= h >> 16;
	return h & (VRX_SETS - 1U);
}

/* Parse TCP options for Window Scale (kind=3) and Timestamps (kind=8) */
static void vrx_parse_tcp_opts(const struct tcphdr *th, u32 hdr_len,
			       bool *has_ws, u8 *ws,
			       bool *has_ts, u32 *tsval, u32 *tsecr)
{
	const u8 *ptr = (const u8 *)(th + 1);
	u32 len = hdr_len > sizeof(*th) ? (hdr_len - sizeof(*th)) : 0U;

	*has_ws = false;
	*has_ts = false;
	while (len > 0) {
		u8 kind = *ptr++;

		len--;
		if (kind == TCPOPT_EOL)
			break;
		if (kind == TCPOPT_NOP)
			continue;
		if (len == 0)
			break;
		{
			u8 optlen = *ptr++;

			len--;
			if (optlen < 2 || (u32)(optlen - 2) > len)
				break;
			if (kind == TCPOPT_WINDOW && optlen == TCPOLEN_WINDOW) {
				*has_ws = true;
				*ws = min_t(u8, *ptr, 14U);
			} else if (kind == TCPOPT_TIMESTAMP && optlen == TCPOLEN_TIMESTAMP) {
				*has_ts = true;
				*tsval = get_unaligned_be32(ptr);
				*tsecr = get_unaligned_be32(ptr + 4);
			}
			ptr += (optlen - 2);
			len -= (optlen - 2);
		}
	}
}

/* Must be called with bucket->lock held */
static struct vrx_flow *vrx_lookup_or_create(struct vrx_bucket *b,
					     __be32 lip, __be32 rip,
					     __be16 lp, __be16 rp,
					     u64 now_ns, bool create)
{
	struct vrx_flow *oldest = NULL;
	u32 i;

	for (i = 0; i < VRX_WAYS; i++) {
		struct vrx_flow *f = &b->ways[i];

		if (f->in_use &&
		    f->local_ip == lip && f->remote_ip == rip &&
		    f->local_port == lp && f->remote_port == rp) {
			f->last_seen_ns = now_ns;
			return f;
		}
		if (!f->in_use) {
			oldest = f;
		} else if (!oldest || (oldest->in_use && f->last_seen_ns < oldest->last_seen_ns)) {
			oldest = f;
		}
	}

	if (!create || !oldest)
		return NULL;
	if (oldest->in_use && (now_ns - oldest->last_seen_ns) < VRX_IDLE_NS)
		return NULL;

	memset(oldest, 0, sizeof(*oldest));
	oldest->local_ip = lip;
	oldest->remote_ip = rip;
	oldest->local_port = lp;
	oldest->remote_port = rp;
	oldest->last_seen_ns = now_ns;
	oldest->bw_win_start_ns = now_ns;
	oldest->min_rtt_stamp_ns = now_ns;
	oldest->in_use = 1;
	atomic64_inc(&stat_flows_created);
	return oldest;
}

static inline u64 vrx_max_bw_bps(const struct vrx_flow *f)
{
	u64 best = 0;
	u32 i;

	for (i = 0; i < VRX_BW_SLOTS; i++) {
		if (f->bw_slots[i] > best)
			best = f->bw_slots[i];
	}
	return best;
}

static inline void vrx_update_rtt(struct vrx_flow *f, u32 rtt_us, u64 now_ns)
{
	u32 dq_raw = 0;

	if (rtt_us < 100U || rtt_us > 5000000U)
		return;

	if (f->min_rtt_us == 0 || rtt_us <= f->min_rtt_us ||
	    (now_ns - f->min_rtt_stamp_ns) > VRX_MINRTT_NS) {
		f->min_rtt_us = rtt_us;
		f->min_rtt_stamp_ns = now_ns;
	}

	if (rtt_us > f->min_rtt_us)
		dq_raw = rtt_us - f->min_rtt_us;

	/* Asymmetric EWMA (Lean Theorem 14): reject >=75% of upward jitter spikes */
	if (f->win_count <= 1U)
		f->dq_smooth_us = dq_raw;
	else if (dq_raw >= f->dq_smooth_us)
		f->dq_smooth_us = (f->dq_smooth_us * 3U + dq_raw) >> 2;
	else
		f->dq_smooth_us = (f->dq_smooth_us + dq_raw) >> 1;

	atomic_set(&stat_last_min_rtt, (int)f->min_rtt_us);
	atomic_set(&stat_last_dq, (int)f->dq_smooth_us);
}

/* Skip loopback and SSH (port 22) for safety */
static inline bool vrx_should_skip(__be32 ip1, __be32 ip2, __be16 p1, __be16 p2)
{
	if (ipv4_is_loopback(ip1) || ipv4_is_loopback(ip2))
		return true;
	if (ntohs(p1) == 22 || ntohs(p2) == 22)
		return true;
	return false;
}

/* LOCAL_IN: observe incoming data packets from remote servers */
static unsigned int vrx_hook_in(void *priv, struct sk_buff *skb,
				const struct nf_hook_state *state)
{
	struct iphdr *iph;
	struct tcphdr _tcph, *th;
	u32 ip_hlen, tcp_hlen, payload_len;
	u64 now_ns;
	struct vrx_bucket *b;
	struct vrx_flow *f;
	unsigned long flags;
	bool has_ws = false, has_ts = false;
	u8 ws = 0;
	u32 tsval = 0, tsecr = 0;

	if (!enabled || !skb)
		return NF_ACCEPT;

	iph = ip_hdr(skb);
	if (!iph || iph->protocol != IPPROTO_TCP)
		return NF_ACCEPT;

	ip_hlen = iph->ihl * 4U;
	if (ip_hlen < sizeof(*iph) || skb->len < ip_hlen + sizeof(*th))
		return NF_ACCEPT;

	th = skb_header_pointer(skb, ip_hlen, sizeof(_tcph), &_tcph);
	if (!th)
		return NF_ACCEPT;

	if (vrx_should_skip(iph->daddr, iph->saddr, th->dest, th->source))
		return NF_ACCEPT;

	tcp_hlen = th->doff * 4U;
	if (tcp_hlen < sizeof(*th) || skb->len < ip_hlen + tcp_hlen)
		return NF_ACCEPT;

	payload_len = ntohs(iph->tot_len);
	if (payload_len > ip_hlen + tcp_hlen)
		payload_len -= (ip_hlen + tcp_hlen);
	else
		payload_len = 0;

	/* Parse TCP options directly if linear */
	if (tcp_hlen > sizeof(*th) && skb_headlen(skb) >= ip_hlen + tcp_hlen) {
		const struct tcphdr *lin_th = (const struct tcphdr *)(skb->data + ip_hlen);

		vrx_parse_tcp_opts(lin_th, tcp_hlen, &has_ws, &ws, &has_ts, &tsval, &tsecr);
	}

	now_ns = ktime_get_ns();
	b = &vrx_table[vrx_hash(iph->daddr, iph->saddr, th->dest, th->source)];

	spin_lock_irqsave(&b->lock, flags);
	f = vrx_lookup_or_create(b, iph->daddr, iph->saddr, th->dest, th->source,
				 now_ns, false);
	if (f) {
		if (th->rst || th->fin) {
			f->in_use = 0;
		} else {
			if (th->syn && th->ack) {
				if (f->syn_ns && now_ns > f->syn_ns) {
					u32 rtt_us = (u32)div_u64(now_ns - f->syn_ns, 1000U);

					if (rtt_us >= 1000U && rtt_us <= 2000000U)
						f->syn_rtt_us = rtt_us;
					vrx_update_rtt(f, rtt_us, now_ns);
				}
				if (f->ecn_syn && th->ece)
					f->ecn_capable = 1;
			}

			/* Exact RTT measurement when server echoes our outgoing TSval */
			if (has_ts && f->has_ts && tsecr != 0 && tsecr == f->last_out_tsval &&
			    now_ns > f->last_out_ts_ns) {
				u32 rtt_us = (u32)div_u64(now_ns - f->last_out_ts_ns, 1000U);

				vrx_update_rtt(f, rtt_us, now_ns);
			}

			if (payload_len > 0) {
				u64 win_ns = max_t(u64, (u64)f->min_rtt_us * 1000ULL,
						   20ULL * NSEC_PER_MSEC);

				f->total_rx_bytes += payload_len;
				f->win_rx_bytes += payload_len;

				if (now_ns > f->bw_win_start_ns + win_ns) {
					u64 dt_us = div_u64(now_ns - f->bw_win_start_ns, 1000U);

					if (dt_us > 0) {
						u64 bps = div64_u64(f->win_rx_bytes * USEC_PER_SEC,
								    dt_us);
						f->bw_slots[f->bw_idx] = bps;
						f->bw_idx = (f->bw_idx + 1U) % VRX_BW_SLOTS;
						f->win_count++;
						atomic_set(&stat_last_bw_kbps,
							   (int)div_u64(vrx_max_bw_bps(f) * 8ULL,
									1000U));
					}
					f->win_rx_bytes = 0;
					f->bw_win_start_ns = now_ns;
				}
			}
		}
	}
	spin_unlock_irqrestore(&b->lock, flags);

	return NF_ACCEPT;
}

/* LOCAL_OUT: track SYN wscale/TS and clamp outgoing rwnd on ACKs */
static unsigned int vrx_hook_out(void *priv, struct sk_buff *skb,
				 const struct nf_hook_state *state)
{
	struct iphdr *iph;
	struct tcphdr *th;
	u32 ip_hlen, tcp_hlen;
	u64 now_ns;
	struct vrx_bucket *b;
	struct vrx_flow *f;
	unsigned long flags;
	bool has_ws = false, has_ts = false;
	u8 ws = 0;
	u32 tsval = 0, tsecr = 0;
	u32 out_payload = 0;
	bool do_clamp = false, do_vece = false, do_thin = false, do_dscp = false;
	__be16 old_win = 0, new_win = 0;

	if (!enabled || !skb)
		return NF_ACCEPT;

	iph = ip_hdr(skb);
	if (!iph)
		return NF_ACCEPT;

	/* v1.0 L2/L3 Cross-Protocol Control Plane Priority:
	 * Prioritize ICMP (ping) and UDP/53 (DNS) ahead of bulk TCP upload in
	 * sch_fq Band 0 AND Wi-Fi 802.11e WMM AC_VI (AF41, preserving ECN bits). */
	if (iph->protocol == IPPROTO_ICMP || iph->protocol == IPPROTO_UDP) {
		bool prio_ctrl = (iph->protocol == IPPROTO_ICMP);

		if (iph->protocol == IPPROTO_UDP) {
			u32 iph_len = iph->ihl * 4U;

			if (iph_len >= sizeof(*iph) && skb_headlen(skb) >= iph_len + sizeof(struct udphdr)) {
				const struct udphdr *uh = (const struct udphdr *)(skb->data + iph_len);

				if (ntohs(uh->dest) == 53U || ntohs(uh->source) == 53U)
					prio_ctrl = true;
			}
		}
		if (prio_ctrl && enable_l2_prio) {
			skb->priority = TC_PRIO_INTERACTIVE;
			atomic64_inc(&stat_prio_tagged);
			if (enable_dscp_wmm && (iph->tos & 0xFC) == 0 &&
			    skb_ensure_writable(skb, iph->ihl * 4U) == 0) {
				iph = ip_hdr(skb);
				ipv4_change_dsfield(iph, 0x03, 0x88);
				atomic64_inc(&stat_dscp_marked);
			}
		}
		return NF_ACCEPT;
	}

	if (iph->protocol != IPPROTO_TCP)
		return NF_ACCEPT;

	ip_hlen = iph->ihl * 4U;
	if (ip_hlen < sizeof(*iph) || skb->len < ip_hlen + sizeof(*th))
		return NF_ACCEPT;

	if (skb_headlen(skb) < ip_hlen + sizeof(*th))
		return NF_ACCEPT;

	th = (struct tcphdr *)(skb->data + ip_hlen);
	if (vrx_should_skip(iph->saddr, iph->daddr, th->source, th->dest))
		return NF_ACCEPT;

	tcp_hlen = th->doff * 4U;
	if (tcp_hlen < sizeof(*th) || skb_headlen(skb) < ip_hlen + tcp_hlen)
		return NF_ACCEPT;

	out_payload = ntohs(iph->tot_len);
	if (out_payload > ip_hlen + tcp_hlen)
		out_payload -= (ip_hlen + tcp_hlen);
	else
		out_payload = 0;

	/* L2/L3 Smart Packet Priority (v1.0):
	 * Prioritize SYN/FIN/RST, pure ACKs, and small interactive segments (<=256B)
	 * in local L2 qdisc (sch_fq Band 0) AND mark RFC 8325 AF41 DSCP (0x88) for
	 * Wi-Fi 802.11e WMM AC_VI radio priority (strictly preserving ECN bits 0x03). */
	if (enable_l2_prio && (th->syn || th->fin || th->rst || out_payload <= 256U)) {
		skb->priority = TC_PRIO_INTERACTIVE;
		atomic64_inc(&stat_prio_tagged);
		if (enable_dscp_wmm && (iph->tos & 0xFC) == 0)
			do_dscp = true;
	}

	if (tcp_hlen > sizeof(*th))
		vrx_parse_tcp_opts(th, tcp_hlen, &has_ws, &ws, &has_ts, &tsval, &tsecr);

	now_ns = ktime_get_ns();
	b = &vrx_table[vrx_hash(iph->saddr, iph->daddr, th->source, th->dest)];

	spin_lock_irqsave(&b->lock, flags);
	f = vrx_lookup_or_create(b, iph->saddr, iph->daddr, th->source, th->dest,
				 now_ns, th->syn && !th->ack);
	if (f) {
		if (th->rst || th->fin) {
			f->in_use = 0;
		} else if (th->syn && !th->ack) {
			f->syn_ns = now_ns;
			f->wscale = has_ws ? ws : 0U;
			f->ecn_syn = (th->ece && th->cwr) ? 1 : 0;
			f->edge_valid = 0;
		} else if (th->ack) {
			u32 ack_seq = ntohl(th->ack_seq);
			u32 orig_rwnd = ((u32)ntohs(th->window)) << f->wscale;
			u64 bw_bps = vrx_max_bw_bps(f);

			/* Record latest outgoing TSval for RTT sampling (rate-limited to 1/5ms) */
			if (has_ts && (!f->has_ts || (now_ns - f->last_out_ts_ns) >= 5000000ULL)) {
				f->has_ts = 1;
				f->last_out_tsval = tsval;
				f->last_out_ts_ns = now_ns;
			}

			/* Safe Cumulative Pure-ACK Thinning (Lean Theorem 20):
			 * Coalesce every 2nd redundant pure ACK on high-rate (>16 Mbps) clean downloads
			 * to free Wi-Fi uplink airtime. Never touches SACK, DupACK, ECE, SYN/FIN/RST. */
			if (enable_ack_thinning && out_payload == 0 &&
			    !th->syn && !th->fin && !th->rst && !th->ece && !th->urg &&
			    tcp_hlen <= 32U && bw_bps > 2000000ULL &&
			    f->dq_smooth_us <= (clamp_t(u32, target_dq_ms, 2U, 20U) * 1000U) &&
			    f->last_ack_seq != 0 && after(ack_seq, f->last_ack_seq) &&
			    ntohs(th->window) == f->last_out_win) {
				f->thin_toggle ^= 1U;
				if (f->thin_toggle) {
					do_thin = true;
				}
			}
			f->last_ack_seq = ack_seq;
			f->last_out_win = ntohs(th->window);

			/* Proactive Two-Regime Hysteresis rwnd Shaping (v1.0):
			 * - On non-NAT-proxy paths, proactively envelope rwnd at <= 2*BDP + 64KB
			 *   even before congestion so Linux's 16MB rmem never leaks into
			 *   RFC 793 max_right_edge on slow/bloated links (fixes non-ECN CUBIC!).
			 * - When dq > d_target, tighten to ~1.0*BDP + 6KB with a 500ms hysteresis
			 *   latch so the bottleneck queue drains completely without oscillation.
			 * - On NAT-proxy paths (syn_rtt > 4*min_rtt), stay queue-triggered only. */
			if (!do_thin && f->total_rx_bytes >= 32768ULL && f->win_count >= 1U &&
			    f->min_rtt_us >= 2000U && bw_bps > 0) {
				bool nat_proxy = (f->syn_rtt_us >= 8000U &&
						  (u64)f->min_rtt_us * 4U < f->syn_rtt_us);
				u32 r_min = nat_proxy ? max(f->min_rtt_us, f->syn_rtt_us) : f->min_rtt_us;
				u32 d_target = min_t(u32, (r_min * 15U) / 100U,
						     clamp_t(u32, target_dq_ms, 2U, 20U) * 1000U);
				u32 dq = f->dq_smooth_us;
				u32 desired = orig_rwnd;
				u64 bdp_bytes = div_u64(bw_bps * r_min, USEC_PER_SEC);
				u32 min_bytes = (nat_proxy ? 256U : clamp_t(u32, min_rwnd_kb, 16U, 512U)) * 1024U;

				d_target = max_t(u32, d_target, 3000U);

				if (dq > d_target)
					f->congested_until_ns = now_ns + 500ULL * NSEC_PER_MSEC;

				if (dq > d_target || (!nat_proxy && now_ns < f->congested_until_ns)) {
					u32 excess = (dq > d_target) ? (dq - d_target) : 0U;
					u32 pen = (u32)div_u64((u64)512U * excess, r_min);
					/* Floor at 1075/1024 (~1.05x BDP, Theorem 24) for 100% link utilization */
					u32 gain = (pen >= 1280U - 1075U) ? 1075U : (1280U - pen);
					u64 w_opt = ((bdp_bytes * gain) >> VRX_SCALE) + 12000ULL;

					if (w_opt < min_bytes)
						w_opt = min_bytes;
					if (w_opt > orig_rwnd)
						w_opt = orig_rwnd;
					desired = (u32)w_opt;
				} else if (!nat_proxy && bw_bps < 6250000ULL) {
					/* Clean non-NAT low/mid-rate path (<50 Mbps): proactive 2*BDP + 64KB
					 * envelope prevents 16MB rmem from leaking into RFC 793 max_right_edge
					 * on bloated ISP links, while leaving >50 Mbps links 100% untouched. */
					u64 w_env = (bdp_bytes * 2ULL) + 65536ULL;

					if (w_env < min_bytes)
						w_env = min_bytes;
					if (w_env < orig_rwnd)
						desired = (u32)w_env;
				}

				/* RFC 793 monotonic right edge (Lean Theorem 18): never retract */
				if (f->edge_valid && after(f->max_right_edge, ack_seq + desired)) {
					u32 needed = f->max_right_edge - ack_seq;

					desired = min(orig_rwnd, needed);
				}

				/* Quantize to window-scale granularity */
				{
					u32 scaled = desired >> f->wscale;

					if (scaled > 0xFFFFU)
						scaled = 0xFFFFU;
					if (scaled < ntohs(th->window)) {
						old_win = th->window;
						new_win = htons((u16)scaled);
						do_clamp = true;
						desired = scaled << f->wscale;
					}
				}

				if (!f->edge_valid || after(ack_seq + desired, f->max_right_edge)) {
					f->max_right_edge = ack_seq + desired;
					f->edge_valid = 1;
				}

				/* Optional Virtual-ECE: signal remote ECN server before drop */
				if (enable_vece && f->ecn_capable && dq > (d_target * 2U) && !th->ece)
					do_vece = true;
			} else if (orig_rwnd > 0) {
				if (!f->edge_valid || after(ack_seq + orig_rwnd, f->max_right_edge)) {
					f->max_right_edge = ack_seq + orig_rwnd;
					f->edge_valid = 1;
				}
			}
		}
	}
	spin_unlock_irqrestore(&b->lock, flags);

	if (do_thin) {
		atomic64_inc(&stat_acks_thinned);
		return NF_DROP;
	}

	if (do_clamp || do_vece || do_dscp) {
		if (skb_ensure_writable(skb, ip_hlen + tcp_hlen))
			return NF_ACCEPT;
		iph = ip_hdr(skb);
		th = (struct tcphdr *)(skb->data + ip_hlen);

		if (do_dscp && (iph->tos & 0xFC) == 0) {
			/* RFC 8325 AF41 (DSCP 34 = 0x88) for WMM AC_VI; mask 0x03 keeps ECN intact */
			ipv4_change_dsfield(iph, 0x03, 0x88);
			atomic64_inc(&stat_dscp_marked);
		}
		if (do_clamp) {
			th->window = new_win;
			inet_proto_csum_replace2(&th->check, skb, old_win, new_win, false);
			atomic64_inc(&stat_acks_clamped);
		}
		if (do_vece && !th->ece) {
			__be16 old_flags = ((__be16 *)th)[6];
			__be16 new_flags;

			th->ece = 1;
			new_flags = ((__be16 *)th)[6];
			inet_proto_csum_replace2(&th->check, skb, old_flags, new_flags, false);
			atomic64_inc(&stat_vece_marked);
		}
	}

	return NF_ACCEPT;
}

static const struct nf_hook_ops vrx_nf_ops[] = {
	{
		.hook     = vrx_hook_in,
		.pf       = NFPROTO_IPV4,
		.hooknum  = NF_INET_LOCAL_IN,
		.priority = NF_IP_PRI_FIRST,
	},
	{
		.hook     = vrx_hook_out,
		.pf       = NFPROTO_IPV4,
		.hooknum  = NF_INET_LOCAL_OUT,
		.priority = NF_IP_PRI_LAST,
	},
};

static int vrx_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "enabled=%u\nenable_vece=%u\nenable_l2_prio=%u\nenable_dscp_wmm=%u\nenable_ack_thinning=%u\n"
		      "flows_created=%lld\nacks_clamped=%lld\nacks_thinned=%lld\n"
		      "prio_tagged=%lld\ndscp_marked=%lld\nvece_marked=%lld\n"
		      "last_min_rtt_us=%d\nlast_dq_us=%d\nlast_bw_kbps=%d\n",
		   enabled, enable_vece, enable_l2_prio, enable_dscp_wmm, enable_ack_thinning,
		   (long long)atomic64_read(&stat_flows_created),
		   (long long)atomic64_read(&stat_acks_clamped),
		   (long long)atomic64_read(&stat_acks_thinned),
		   (long long)atomic64_read(&stat_prio_tagged),
		   (long long)atomic64_read(&stat_dscp_marked),
		   (long long)atomic64_read(&stat_vece_marked),
		   atomic_read(&stat_last_min_rtt),
		   atomic_read(&stat_last_dq),
		   atomic_read(&stat_last_bw_kbps));
	return 0;
}

static int __net_init vrx_net_init(struct net *net)
{
	return nf_register_net_hooks(net, vrx_nf_ops, ARRAY_SIZE(vrx_nf_ops));
}

static void __net_exit vrx_net_exit(struct net *net)
{
	nf_unregister_net_hooks(net, vrx_nf_ops, ARRAY_SIZE(vrx_nf_ops));
}

static struct pernet_operations vrx_net_ops = {
	.init = vrx_net_init,
	.exit = vrx_net_exit,
};

static int __init vrx_init(void)
{
	u32 i;
	int ret;

	for (i = 0; i < VRX_SETS; i++)
		spin_lock_init(&vrx_table[i].lock);

	ret = register_pernet_subsys(&vrx_net_ops);
	if (ret)
		return ret;

	proc_create_single("veloce_rx_stats", 0444, NULL, vrx_proc_show);
	pr_info("nf_veloce_rx: loaded (user-only dynamic rwnd + Virtual-ECE, per-netns)\n");
	return 0;
}

static void __exit vrx_exit(void)
{
	remove_proc_entry("veloce_rx_stats", NULL);
	unregister_pernet_subsys(&vrx_net_ops);
	pr_info("nf_veloce_rx: unloaded\n");
}

module_init(vrx_init);
module_exit(vrx_exit);

MODULE_AUTHOR("TCP-Veloce Research Project");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TCP-Veloce-Rx: user-only dynamic rwnd shaping and Virtual-ECE Netfilter module");
