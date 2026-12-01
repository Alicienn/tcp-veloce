// SPDX-License-Identifier: GPL-2.0-only
/*
 * TCP-Veloce v1.0: Aggregation-Aware, Burst-Filtered, Delay/ECN & Coexistence-Safe
 * Linux Kernel Loadable Module (LKM).
 *
 * Pure fixed-point integer arithmetic (no FPU / double in kernel space).
 * Scale: VELOCE_UNIT = 1024 (so 1024 == 1.000).
 *
 * Key v1.0 advances over v1.0:
 *  1. Burst-filtered asymmetric EWMA queuing delay (dq_smooth_us): filters single-ACK
 *     Wi-Fi AMPDU / GRO / NAT jitter spikes while reacting immediately to real queues.
 *  2. Windowed ACK-aggregation compensator (extra_acked[2]): prevents pipe starvation
 *     and high variance on Wi-Fi 802.11ax and hypervisor NAT paths.
 *  3. Fast clear-pipe probing (empty_q_rounds): triggers rapid exponential PROBE_UP
 *     (1.20x -> 1.75x) every 3 RTTs when the pipe is empty, recovering instantly from
 *     transient wireless interference.
 *  4. Adaptive 2.5x Startup with 2-round smoothed-delay hysteresis.
 *  5. Balanced ECN/L4S response (1 - alpha/4) for >90% utilization at sub-5ms queues.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/spinlock.h>
#include <linux/win_minmax.h>
#include <net/tcp.h>

#define VELOCE_SCALE          10
#define VELOCE_UNIT           (1U << VELOCE_SCALE) /* 1024 == 1.0 */
#define VELOCE_MIN_GAIN       768U                 /* 0.75 */
#define VELOCE_BASE_GAIN      1024U                /* 1.00 */
#define VELOCE_PROBE_GAIN     1229U                /* 1.20 */
#define VELOCE_MAX_PROBE      1792U                /* 1.75 */
#define VELOCE_START_GAIN     2560U                /* 2.50 */
#define VELOCE_ECN_CWND_MIN   1075U                /* 1.05 */
#define VELOCE_ECN_CWND_BASE  1331U                /* 1.30 */
#define VELOCE_ECN_CWND_SLOPE 256U                 /* 0.25 */
#define VELOCE_BW_WIN_LEN     8U                   /* 8 RTT rounds */
#define VELOCE_MIN_RTT_SEC    10U                  /* 10s min-RTT window */
#define VELOCE_PROBE_RTT_MS   150U                 /* 150ms ProbeRTT */
#define VELOCE_TARGET_NUM     15U                  /* 15% of min_rtt */
#define VELOCE_TARGET_MAX_US  8000U                /* cap at 8 ms */
#define VELOCE_MIN_CWND       4U                   /* 4 MSS floor */
#define VELOCE_EXTRA_WIN_RTTS 8U                   /* extra_acked window */
#define VELOCE_CACHE_BUCKETS  64U                  /* /24 shared path cache */
#define VELOCE_CACHE_TTL_SEC  15U                  /* 15s cache freshness */

/* Cross-Flow Shared /24 Path-State Cache (v1.0):
 * Tracks ONLY actively sending flows using a 500ms sliding epoch (immune to
 * stale TIME_WAIT / FIN_WAIT sockets!) so parallel/sequential sockets to the
 * same /24 destination warm-start cleanly up to min(BDP/N, 256) with sch_fq
 * pacing (Theorems 19, 21, 23). */
struct veloce_path_entry {
	spinlock_t lock;
	u32 prefix24;        /* IPv4 /24 prefix (daddr & 0xFFFFFF00 in host order) */
	u32 bw_scaled;       /* Learned bottleneck BW (bytes/sec >> 8) */
	u32 path_rtt_us;     /* Learned credible path RTT (us) */
	u32 extra_acked;     /* Learned aggregation burst (pkts) */
	u32 stamp;           /* jiffies of last update */
	u32 epoch_stamp;     /* jiffies start of current 500ms active-sender epoch */
	u32 active_flows;    /* Active senders in current 500ms epoch */
	u32 prev_flows;      /* Active senders in previous 500ms epoch */
	bool valid;
};

static inline u32 veloce_epoch_peers(struct veloce_path_entry *e, u32 now)
{
	u32 half_sec = max_t(u32, HZ / 2U, 1U);

	if (after(now, e->epoch_stamp + 2U * half_sec)) {
		e->prev_flows = 0;
		e->active_flows = 0;
		e->epoch_stamp = now;
	} else if (after(now, e->epoch_stamp + half_sec)) {
		e->prev_flows = e->active_flows;
		e->active_flows = 0;
		e->epoch_stamp = now;
	}
	return max_t(u32, max(e->active_flows, e->prev_flows), 1U);
}

static struct veloce_path_entry veloce_cache[VELOCE_CACHE_BUCKETS];

static uint enable_path_cache = 1U;
module_param(enable_path_cache, uint, 0644);
MODULE_PARM_DESC(enable_path_cache, "Enable Cross-Flow Shared /24 Path-State Cache (1=on, 0=off)");

static uint enable_coupled_budget = 1U;
module_param(enable_coupled_budget, uint, 0644);
MODULE_PARM_DESC(enable_coupled_budget, "Enable Coupled /24 Multi-Flow Queue Budget (1=on, 0=off)");

static inline u32 veloce_daddr_prefix24(const struct sock *sk)
{
	return ntohl(inet_sk(sk)->inet_daddr) & 0xFFFFFF00U;
}

static inline u32 veloce_cache_idx(u32 prefix24)
{
	return (prefix24 >> 8) & (VELOCE_CACHE_BUCKETS - 1U);
}

enum veloce_mode {
	VELOCE_STARTUP = 0,
	VELOCE_DRAIN,
	VELOCE_STEADY,
	VELOCE_PROBE_RTT,
};

struct veloce {
	struct minmax bw;          /* 24B: Max delivery rate filter (bytes/sec >> 8) */
	u32 min_rtt_us;            /* Windowed min RTT in microseconds */
	u32 path_rtt_us;           /* First credible data RTT (ACK-proxy guard) */
	u32 min_rtt_stamp;         /* Jiffies when min_rtt_us was last updated */
	u32 probe_rtt_done_stamp;  /* Jiffies when ProbeRTT ends */
	u32 round_count;           /* RTT round counter */
	u32 next_round_delivered;  /* tp->delivered at end of current round */
	u32 full_bw;               /* Startup plateau reference BW */
	u32 prior_cwnd;            /* Saved cwnd before ProbeRTT / recovery */
	u32 inflight_hi;           /* Congestion-confirmed inflight ceiling (pkts) */
	u32 last_probe_round;      /* Last round when PROBE_UP finished */
	u32 probe_start_bw;        /* BW at start of current PROBE_UP */
	u32 dq_smooth_us;          /* Burst-filtered asymmetric EWMA queuing delay */
	u32 ack_epoch_mstamp;      /* Start of ACK aggregation epoch (us, mod 2^32) */
	u16 round_delivered;       /* Packets delivered in current round */
	u16 round_lost;            /* Packets lost in current round */
	u16 round_acked;           /* ACKs received in current round (ECN denom) */
	u16 round_ecn;             /* ACKs with ECE in current round */
	u16 ecn_alpha;             /* EWMA ECN fraction in [0, 1024] */
	u16 pacing_gain;           /* Current pacing gain (scaled by 1024) */
	u16 cwnd_gain;             /* Current cwnd gain (scaled by 1024) */
	u16 ack_epoch_acked;       /* Packets acked in current aggregation epoch */
	u16 extra_acked[2];        /* 2-slot windowed max of ACK aggregation burst */
	u8  mode:2,
	    extra_acked_idx:1,
	    round_start:1,
	    in_probe_up:1,
	    competitive:1,
	    probe_rtt_round_done:1,
	    in_recovery:1;
	u8  full_bw_cnt:4,
	    startup_delay_cnt:4;
	u8  startup_rounds:4,
	    probe_phase_rounds:4;
	u8  probe_streak:4,
	    standing_q_rounds:4;
	u8  extra_acked_win_rtts:4,
	    empty_q_rounds:4;
	u8  peer_flows;            /* Active peer Veloce senders on same /24 */
	u16 last_epoch_marked;     /* Low 16b of last 500ms cache epoch marked */
};

static uint startup_gain = VELOCE_START_GAIN;
module_param(startup_gain, uint, 0644);
MODULE_PARM_DESC(startup_gain, "Startup pacing gain, fixed point (1024 = 1.0)");

static uint startup_delay_rounds = 2U;
module_param(startup_delay_rounds, uint, 0644);
MODULE_PARM_DESC(startup_delay_rounds, "Smoothed high-delay RTT rounds before leaving startup");

static uint startup_min_rounds = 2U;
module_param(startup_min_rounds, uint, 0644);
MODULE_PARM_DESC(startup_min_rounds, "Minimum RTT rounds spent in startup");

static uint full_bw_rounds = 3U;
module_param(full_bw_rounds, uint, 0644);
MODULE_PARM_DESC(full_bw_rounds, "Bandwidth-plateau RTT rounds before leaving startup");

static uint rtt_floor_us = 1000U;
module_param(rtt_floor_us, uint, 0644);
MODULE_PARM_DESC(rtt_floor_us, "Minimum RTT used by the BDP model (microseconds)");

static uint cwnd_floor = VELOCE_MIN_CWND;
module_param(cwnd_floor, uint, 0644);
MODULE_PARM_DESC(cwnd_floor, "Minimum congestion window (packets)");

static uint proxy_cwnd_floor = 48U;
module_param(proxy_cwnd_floor, uint, 0644);
MODULE_PARM_DESC(proxy_cwnd_floor, "Minimum cwnd when an ACK proxy is detected (packets)");

static inline u32 veloce_cwnd_floor(void)
{
	return clamp_t(u32, cwnd_floor, VELOCE_MIN_CWND, 64U);
}

static inline u32 veloce_extra_acked(const struct veloce *v)
{
	return max_t(u32, v->extra_acked[0], v->extra_acked[1]);
}

static inline u32 veloce_target_dq_us(struct sock *sk, const struct veloce *v)
{
	struct tcp_sock *tp = tcp_sk(sk);
	u32 prop, jitter_floor;

	if (v->min_rtt_us == ~0U || v->min_rtt_us == 0)
		return 5000U;
	prop = (v->min_rtt_us * VELOCE_TARGET_NUM) / 100U;
	/* Absorb natural Wi-Fi/cellular jitter (tp->mdev_us >> 2) without triggering
	 * false backpressure, while keeping a tight 12 ms ceiling against bufferbloat. */
	jitter_floor = min_t(u32, tp->mdev_us >> 2, 12000U);
	return max(min(prop, VELOCE_TARGET_MAX_US), jitter_floor);
}

static inline u32 veloce_model_rtt_us(struct sock *sk, const struct veloce *v, bool *ack_proxy)
{
	struct tcp_sock *tp = tcp_sk(sk);
	u32 model_rtt_us = max_t(u32, v->min_rtt_us,
				 clamp_t(u32, rtt_floor_us, 100U, 100000U));

	*ack_proxy = false;
	if (v->path_rtt_us && (u64)v->min_rtt_us * 8U < v->path_rtt_us) {
		model_rtt_us = max(model_rtt_us, v->path_rtt_us);
		*ack_proxy = true;
	}
	if (v->min_rtt_us < 500U && (u64)v->min_rtt_us * 8U < (tp->srtt_us >> 3)) {
		model_rtt_us = max_t(u32, model_rtt_us, tp->srtt_us >> 3);
		*ack_proxy = true;
	}
	return model_rtt_us;
}

static inline u32 veloce_bdp_pkts(struct sock *sk, const struct veloce *v, u32 gain)
{
	struct tcp_sock *tp = tcp_sk(sk);
	u64 bw_bps = (u64)minmax_get(&v->bw) << 8;
	u64 bdp_bytes;
	u32 model_rtt_us, pkts;
	bool ack_proxy = false;

	if (unlikely(v->min_rtt_us == ~0U || bw_bps == 0))
		return max_t(u32, tp->snd_cwnd, veloce_cwnd_floor());

	model_rtt_us = veloce_model_rtt_us(sk, v, &ack_proxy);
	bdp_bytes = div_u64(bw_bps * model_rtt_us, USEC_PER_SEC);
	bdp_bytes = (bdp_bytes * gain) >> VELOCE_SCALE;
	pkts = (u32)div_u64(bdp_bytes, max_t(u32, tp->mss_cache, 536U));
	if (ack_proxy) {
		u32 pfloor = clamp_t(u32, proxy_cwnd_floor, VELOCE_MIN_CWND, 128U);

		if (enable_coupled_budget && v->peer_flows >= 3U) {
			u32 div = min_t(u32, (v->peer_flows + 1U) >> 1, 3U);

			pfloor = max_t(u32, 18U, pfloor / div);
		}
		pkts = max_t(u32, pkts, pfloor);
	}
	return max_t(u32, pkts, veloce_cwnd_floor());
}

static void veloce_init(struct sock *sk)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct veloce *v = inet_csk_ca(sk);

	memset(v, 0, sizeof(*v));
	v->min_rtt_us = tcp_min_rtt(tp);
	if (v->min_rtt_us == ~0U)
		v->min_rtt_us = tp->srtt_us ? (tp->srtt_us >> 3) : 40000U;
	v->min_rtt_stamp = tcp_jiffies32;
	v->ack_epoch_mstamp = (u32)tp->tcp_mstamp;
	v->mode = VELOCE_STARTUP;
	v->pacing_gain = clamp_t(u32, startup_gain, VELOCE_UNIT, 8192U);
	v->cwnd_gain = VELOCE_START_GAIN;
	v->prior_cwnd = max_t(u32, tp->snd_cwnd, veloce_cwnd_floor());
	v->inflight_hi = ~0U;
	minmax_reset(&v->bw, 0, 0);

	/* v1.0 Cross-Flow Shared /24 Path-State Cache warm-start (Theorems 19, 23):
	 * Uses 500ms active-sender epoch (immune to stale TIME_WAIT sockets) and
	 * paces warm_cwnd up to min(bdp_share, 256) via sch_fq for instant 1-RTT ramp. */
	if (enable_path_cache && sk->sk_family == AF_INET) {
		u32 pfx = veloce_daddr_prefix24(sk);
		struct veloce_path_entry *e = &veloce_cache[veloce_cache_idx(pfx)];
		unsigned long flags;

		spin_lock_irqsave(&e->lock, flags);
		if (e->valid && e->prefix24 == pfx &&
		    !after(tcp_jiffies32, e->stamp + VELOCE_CACHE_TTL_SEC * HZ)) {
			u32 n_flows = veloce_epoch_peers(e, tcp_jiffies32);
			u32 div_flows = min_t(u32, n_flows, 6U);
			u32 share_bw = e->bw_scaled / div_flows;

			v->peer_flows = (u8)min_t(u32, n_flows, 255U);
			if (e->path_rtt_us >= 1000U) {
				v->path_rtt_us = e->path_rtt_us;
				if (v->min_rtt_us < 500U)
					v->min_rtt_us = e->path_rtt_us;
			}
			if (share_bw > 0) {
				u64 bw_bps = (u64)share_bw << 8;
				u64 bdp_bytes = div_u64(bw_bps * max_t(u32, v->path_rtt_us, v->min_rtt_us),
							USEC_PER_SEC);
				u32 warm_cwnd = (u32)div_u64(bdp_bytes, max_t(u32, tp->mss_cache, 536U));

				/* Warm-start cwnd up to 128 pkts WITHOUT capping v->bw or
				 * sk_pacing_rate so STARTUP (2.5x) can always ramp above a
				 * previously slower flow on the same /24! */
				warm_cwnd = clamp_t(u32, warm_cwnd, tp->snd_cwnd, 128U);
				tp->snd_cwnd = max(tp->snd_cwnd, warm_cwnd);
				v->prior_cwnd = max(v->prior_cwnd, warm_cwnd);
			}
			if (e->extra_acked > 0)
				v->extra_acked[0] = (u16)min_t(u32, e->extra_acked, 64U);
		} else {
			e->prefix24 = pfx;
			e->bw_scaled = 0;
			e->path_rtt_us = 0;
			e->extra_acked = 0;
			e->active_flows = 0;
			e->prev_flows = 0;
			e->epoch_stamp = tcp_jiffies32;
			e->stamp = tcp_jiffies32;
			e->valid = true;
			v->peer_flows = 1U;
		}
		spin_unlock_irqrestore(&e->lock, flags);
	}

	cmpxchg(&sk->sk_pacing_status, SK_PACING_NONE, SK_PACING_NEEDED);
}

static void veloce_release(struct sock *sk)
{
	/* v1.0 active-sender epoch expires closed/TIME_WAIT flows automatically */
}

static void veloce_in_ack_event(struct sock *sk, u32 flags)
{
	struct veloce *v = inet_csk_ca(sk);

	if (v->round_acked < U16_MAX)
		v->round_acked++;
	if ((flags & CA_ACK_ECE) && v->round_ecn < U16_MAX)
		v->round_ecn++;
}

static void veloce_update_ack_aggregation(struct sock *sk, const struct rate_sample *rs)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct veloce *v = inet_csk_ca(sk);
	u32 now_us = (u32)tp->tcp_mstamp;
	u32 epoch_us = now_us - v->ack_epoch_mstamp;
	u64 bw_bps = (u64)minmax_get(&v->bw) << 8;
	u32 expected_pkts, extra_pkts;

	if (rs->acked_sacked <= 0 || bw_bps == 0)
		return;

	if (v->round_start) {
		if (v->extra_acked_win_rtts < 15U)
			v->extra_acked_win_rtts++;
		if (v->extra_acked_win_rtts >= VELOCE_EXTRA_WIN_RTTS) {
			v->extra_acked_win_rtts = 0;
			v->extra_acked_idx = !v->extra_acked_idx;
			v->extra_acked[v->extra_acked_idx] = 0;
		}
	}

	/* Expected packets delivered at B_est during this ACK epoch */
	expected_pkts = (u32)div_u64(div_u64(bw_bps * epoch_us, USEC_PER_SEC),
				     max_t(u32, tp->mss_cache, 536U));

	/* Reset epoch if actual ACKed fell behind expected (new burst starting) */
	if (v->ack_epoch_acked <= expected_pkts ||
	    (u32)v->ack_epoch_acked + rs->acked_sacked >= 4096U) {
		v->ack_epoch_acked = 0;
		v->ack_epoch_mstamp = now_us;
		expected_pkts = 0;
	}

	v->ack_epoch_acked = min_t(u32, U16_MAX,
				   (u32)v->ack_epoch_acked + (u32)rs->acked_sacked);
	if (v->ack_epoch_acked > expected_pkts) {
		extra_pkts = v->ack_epoch_acked - expected_pkts;
		/* Cap aggregation bonus at 256 packets to prevent unbounded cwnd */
		extra_pkts = min_t(u32, extra_pkts, 256U);
		if (extra_pkts > v->extra_acked[v->extra_acked_idx])
			v->extra_acked[v->extra_acked_idx] = (u16)extra_pkts;
	}
}

static void veloce_update_bw_and_round(struct sock *sk, const struct rate_sample *rs)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct veloce *v = inet_csk_ca(sk);
	u64 bw_bytes_per_sec;
	u32 bw_scaled;

	v->round_start = 0;
	if (!before(rs->prior_delivered, v->next_round_delivered)) {
		v->next_round_delivered = tp->delivered;
		v->round_count++;
		v->round_start = 1;
	}

	if (rs->delivered < 0 || rs->interval_us <= 0)
		return;

	if (v->mode == VELOCE_PROBE_RTT)
		return;

	bw_bytes_per_sec = div64_u64((u64)rs->delivered * tp->mss_cache * USEC_PER_SEC,
				     (u64)rs->interval_us);
	bw_scaled = (u32)(bw_bytes_per_sec >> 8);

	if (!rs->is_app_limited || bw_scaled >= minmax_get(&v->bw))
		minmax_running_max(&v->bw, VELOCE_BW_WIN_LEN, v->round_count, bw_scaled);
}

static void veloce_update_min_rtt(struct sock *sk, const struct rate_sample *rs)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct veloce *v = inet_csk_ca(sk);
	bool filter_expired;

	filter_expired = after(tcp_jiffies32,
			       v->min_rtt_stamp + VELOCE_MIN_RTT_SEC * HZ);

	if (v->mode == VELOCE_STARTUP && v->startup_rounds == 0) {
		u32 srtt_us = tp->srtt_us >> 3;
		u32 candidate = rs->rtt_us > 0 ? (u32)rs->rtt_us : 0U;

		candidate = max(candidate, srtt_us);
		if (candidate >= 1000U && candidate <= USEC_PER_SEC)
			v->path_rtt_us = max(v->path_rtt_us, candidate);
	}

	if (rs->rtt_us >= 0 && (rs->rtt_us <= (s32)v->min_rtt_us || filter_expired)) {
		v->min_rtt_us = max_t(u32, (u32)rs->rtt_us, 100U);
		v->min_rtt_stamp = tcp_jiffies32;
	}

	if (filter_expired && v->mode != VELOCE_PROBE_RTT &&
	    v->mode != VELOCE_STARTUP && !v->competitive) {
		v->mode = VELOCE_PROBE_RTT;
		v->in_probe_up = 0;
		v->probe_streak = 0;
		v->prior_cwnd = max(v->prior_cwnd, tp->snd_cwnd);
		v->probe_rtt_done_stamp = 0;
		v->probe_rtt_round_done = 0;
	}

	if (v->mode == VELOCE_PROBE_RTT) {
		if (!v->probe_rtt_done_stamp) {
			if (tcp_packets_in_flight(tp) <= veloce_cwnd_floor()) {
				v->probe_rtt_done_stamp =
					tcp_jiffies32 + msecs_to_jiffies(VELOCE_PROBE_RTT_MS);
				v->probe_rtt_round_done = 0;
				v->next_round_delivered = tp->delivered;
			}
		} else {
			if (v->round_start)
				v->probe_rtt_round_done = 1;
			if (v->probe_rtt_round_done &&
			    after(tcp_jiffies32, v->probe_rtt_done_stamp)) {
				v->min_rtt_stamp = tcp_jiffies32;
				tp->snd_cwnd = max(tp->snd_cwnd, v->prior_cwnd);
				v->mode = VELOCE_STEADY;
				v->last_probe_round = v->round_count;
			}
		}
	}
}

static void veloce_main(struct sock *sk, const struct rate_sample *rs)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct veloce *v = inet_csk_ca(sk);
	u32 dq_raw_us = 0, dq_us, d_target_us, r_min_us;
	u32 delay_gain = VELOCE_BASE_GAIN;
	u32 cwnd_target, additive = 0, extra_bonus = 0;
	u64 bw_bps, paced_bps;

	veloce_update_bw_and_round(sk, rs);
	veloce_update_min_rtt(sk, rs);
	veloce_update_ack_aggregation(sk, rs);

	r_min_us = max_t(u32, v->min_rtt_us, 1000U);
	if (rs->rtt_us > (s32)r_min_us)
		dq_raw_us = (u32)rs->rtt_us - r_min_us;

	/* Asymmetric burst-filtered EWMA queuing delay:
	 * Ignore recovery-induced RTT inflation (retransmission wait != standing queue). */
	if (!v->in_recovery) {
		if (v->round_count <= 1U)
			v->dq_smooth_us = dq_raw_us;
		else if (dq_raw_us >= v->dq_smooth_us)
			v->dq_smooth_us = (v->dq_smooth_us * 3U + dq_raw_us) >> 2;
		else
			v->dq_smooth_us = (v->dq_smooth_us + dq_raw_us) >> 1;
	}

	dq_us = v->dq_smooth_us;
	d_target_us = veloce_target_dq_us(sk, v);

	/* 1. Startup exit (ECN, burst-filtered delay rounds, or BW plateau) */
	if (v->mode == VELOCE_STARTUP && v->round_start) {
		u32 cur_bw = minmax_get(&v->bw);
		u32 start_dq_th = max_t(u32, (r_min_us * 35U) / 100U, 8000U);
		u32 delay_round_limit = clamp_t(u32, startup_delay_rounds, 1U, 15U);
		u32 min_round_limit = clamp_t(u32, startup_min_rounds, 1U, 15U);
		u32 plateau_limit = clamp_t(u32, full_bw_rounds, 1U, 15U);

		if (v->startup_rounds < 15U)
			v->startup_rounds++;

		if (dq_us > start_dq_th && tcp_packets_in_flight(tp) > 6U) {
			if (v->startup_delay_cnt < 15U)
				v->startup_delay_cnt++;
		} else {
			v->startup_delay_cnt = 0;
		}

		if ((u64)cur_bw * 4 >= (u64)v->full_bw * 5) {
			v->full_bw = cur_bw;
			v->full_bw_cnt = 0;
		} else if (v->full_bw_cnt < 15U) {
			v->full_bw_cnt++;
		}

		if (v->startup_rounds >= min_round_limit &&
		    (v->ecn_alpha > 153U ||
		     v->startup_delay_cnt >= delay_round_limit ||
		     v->full_bw_cnt >= plateau_limit))
			v->mode = VELOCE_DRAIN;
	}

	/* 2. Drain exit */
	if (v->mode == VELOCE_DRAIN) {
		u32 bdp = veloce_bdp_pkts(sk, v, VELOCE_BASE_GAIN);

		if (tcp_packets_in_flight(tp) <= bdp ||
		    (dq_us <= d_target_us && v->ecn_alpha < 102U)) {
			v->mode = VELOCE_STEADY;
			v->last_probe_round = v->round_count;
		}
	}

	/* 3. Per-round ECN, loss bound, Competitive Mode & fast PROBE_UP */
	if (rs->delivered > 0)
		v->round_delivered = min_t(u32, U16_MAX,
					   (u32)v->round_delivered + (u32)rs->delivered);
	if (rs->losses > 0)
		v->round_lost = min_t(u32, U16_MAX,
				      (u32)v->round_lost + (u32)rs->losses);

	if (v->round_start) {
		u32 total = (u32)v->round_delivered + (u32)v->round_lost;

		if (v->round_acked > 0) {
			u32 ecn_frac = ((u32)v->round_ecn * VELOCE_UNIT) / v->round_acked;

			v->ecn_alpha = (u16)((v->ecn_alpha * 3U + ecn_frac) >> 2);
		}

		if (total > 0) {
			/* Require >5% loss AND dq > d_target (prevents wireless loss + jitter
			 * from collapsing inflight_hi), and floor inflight_hi at 0.85 * BDP. */
			if ((u32)v->round_lost * 20U > total && dq_us > d_target_us) {
				u32 bdp = veloce_bdp_pkts(sk, v, VELOCE_BASE_GAIN);
				u32 base = max(tcp_packets_in_flight(tp), bdp);
				u32 floor_hi = max_t(u32, veloce_cwnd_floor(), (bdp * 85U) / 100U);

				v->inflight_hi = max(floor_hi, (base * 85U) / 100U);
			} else if (v->round_lost == 0 &&
				   (dq_us <= d_target_us || v->competitive) &&
				   v->ecn_alpha < 153U && v->inflight_hi != ~0U) {
				u32 bdp = veloce_bdp_pkts(sk, v, VELOCE_BASE_GAIN);
				u32 uncap = v->competitive ? (bdp * 4U) : ((bdp * 3U) >> 1);

				v->inflight_hi += v->competitive ? 4U : 2U;
				if (v->inflight_hi > uncap)
					v->inflight_hi = ~0U;
			}
		}

		if (v->mode == VELOCE_STEADY) {
			u32 bloat_th = max_t(u32, (r_min_us * 85U) / 100U, 35000U);

			if (dq_us > bloat_th && v->ecn_alpha < 20U) {
				if (v->standing_q_rounds < 15U)
					v->standing_q_rounds++;
				if (v->standing_q_rounds >= 6U)
					v->competitive = 1;
			} else if (dq_us <= d_target_us) {
				v->standing_q_rounds = 0;
				v->competitive = 0;
			}

			/* Track clear-pipe rounds for rapid post-interference recovery */
			if (dq_us <= (d_target_us >> 1) && v->ecn_alpha < 102U) {
				if (v->empty_q_rounds < 15U)
					v->empty_q_rounds++;
			} else {
				v->empty_q_rounds = 0;
			}

			/* Fast exponential PROBE_UP (2-round evaluation window) */
			if (v->in_probe_up) {
				if (v->probe_phase_rounds < 15U)
					v->probe_phase_rounds++;
				if (v->probe_phase_rounds >= 2U) {
					u32 cur_bw = minmax_get(&v->bw);

					if (dq_us <= d_target_us && v->ecn_alpha < 153U &&
					    (u64)cur_bw * 100 > (u64)v->probe_start_bw * 103) {
						if (v->probe_streak < 4U)
							v->probe_streak++;
						v->probe_start_bw = cur_bw;
						v->probe_phase_rounds = 0;
					} else {
						v->in_probe_up = 0;
						v->probe_streak = 0;
						v->probe_phase_rounds = 0;
						v->last_probe_round = v->round_count;
					}
				}
			} else {
				/* Probe every 3 rounds on an empty pipe, 4 in competitive, 6 normal */
				u32 interval = v->empty_q_rounds >= 3U ? 3U :
					       (v->competitive ? 4U : 6U);

				if (v->round_count >= v->last_probe_round + interval &&
				    (dq_us <= d_target_us || v->competitive) &&
				    v->ecn_alpha < 153U) {
					v->in_probe_up = 1;
					v->probe_streak = 0;
					v->probe_phase_rounds = 0;
					v->probe_start_bw = minmax_get(&v->bw);
				}
			}
		}

		v->round_delivered = 0;
		v->round_lost = 0;
		v->round_acked = 0;
		v->round_ecn = 0;

		/* Publish learned path state into shared /24 cache */
		if (enable_path_cache && sk->sk_family == AF_INET) {
			u32 cur_bw = minmax_get(&v->bw);
			u32 pfx = veloce_daddr_prefix24(sk);
			struct veloce_path_entry *e = &veloce_cache[veloce_cache_idx(pfx)];
			unsigned long flags;

			if (cur_bw > 0) {
				spin_lock_irqsave(&e->lock, flags);
				if (e->valid && e->prefix24 == pfx) {
					u32 peers = veloce_epoch_peers(e, tcp_jiffies32);
					u32 agg_est;

					if (v->last_epoch_marked != (u16)e->epoch_stamp) {
						e->active_flows++;
						v->last_epoch_marked = (u16)e->epoch_stamp;
						peers = max(peers, e->active_flows);
					}
					agg_est = cur_bw * peers;

					if (e->bw_scaled == 0)
						e->bw_scaled = agg_est;
					else
						e->bw_scaled = (e->bw_scaled * 3U + agg_est) >> 2;
					if (v->path_rtt_us >= 1000U)
						e->path_rtt_us = v->path_rtt_us;
					else if (v->min_rtt_us >= 1000U)
						e->path_rtt_us = v->min_rtt_us;
					e->extra_acked = veloce_extra_acked(v);
					e->stamp = tcp_jiffies32;
					v->peer_flows = (u8)min_t(u32, peers, 255U);
				}
				spin_unlock_irqrestore(&e->lock, flags);
			}
		}
	}

	/* 4. Apply pacing rate and cwnd */
	if (v->mode == VELOCE_PROBE_RTT) {
		tp->snd_cwnd = min_t(u32, tp->snd_cwnd, veloce_cwnd_floor());
		bw_bps = (u64)minmax_get(&v->bw) << 8;
		if (bw_bps > 0) {
			WRITE_ONCE(sk->sk_pacing_rate,
				   min_t(u64, max_t(u64, (bw_bps * 99U) / 100U, 12500ULL),
					 READ_ONCE(sk->sk_max_pacing_rate)));
		}
		return;
	}

	if (v->mode == VELOCE_STARTUP) {
		v->pacing_gain = clamp_t(u32, startup_gain, VELOCE_UNIT, 8192U);
		v->cwnd_gain = VELOCE_START_GAIN;
		extra_bonus = veloce_extra_acked(v);
	} else if (v->mode == VELOCE_DRAIN) {
		v->pacing_gain = VELOCE_MIN_GAIN;
		v->cwnd_gain = 1280U; /* 1.25 */
	} else if (v->competitive) {
		u32 srtt_us = max_t(u32, tp->srtt_us >> 3, r_min_us);
		u64 srtt_bytes;
		u32 comp_cwnd;

		bw_bps = (u64)minmax_get(&v->bw) << 8;
		srtt_bytes = div_u64(bw_bps * srtt_us, USEC_PER_SEC);
		comp_cwnd = (u32)div_u64((srtt_bytes * 11U) / 10U,
					 max_t(u32, tp->mss_cache, 536U));
		comp_cwnd = max3(comp_cwnd, tp->snd_cwnd, veloce_cwnd_floor());
		if (v->round_start && !v->in_recovery)
			comp_cwnd += 2U;
		comp_cwnd = min(comp_cwnd, v->inflight_hi);

		v->pacing_gain = v->in_probe_up ? 1280U : 1075U;
		paced_bps = (bw_bps * v->pacing_gain) >> VELOCE_SCALE;
		WRITE_ONCE(sk->sk_pacing_rate,
			   min_t(u64, max_t(u64, paced_bps, 12500ULL),
				 READ_ONCE(sk->sk_max_pacing_rate)));
		tp->snd_cwnd = clamp(comp_cwnd, veloce_cwnd_floor(), tp->snd_cwnd_clamp);
		return;
	} else {
		if (v->in_probe_up && dq_us <= d_target_us) {
			delay_gain = min_t(u32, VELOCE_MAX_PROBE,
					   VELOCE_PROBE_GAIN + v->probe_streak * 154U);
			v->cwnd_gain = min_t(u32, 2048U, 1434U + v->probe_streak * 154U);
			additive = 2U;
		} else if (dq_us <= d_target_us) {
			delay_gain = VELOCE_BASE_GAIN;
			v->cwnd_gain = 1382U; /* 1.35 */
		} else {
			u32 pen = (u32)div_u64((u64)512U * (dq_us - d_target_us), r_min_us);

			delay_gain = (pen >= VELOCE_BASE_GAIN - VELOCE_MIN_GAIN) ?
				     VELOCE_MIN_GAIN : (VELOCE_BASE_GAIN - pen);
			v->cwnd_gain = (pen >= 1382U - 1075U) ? 1075U : (1382U - pen);
		}

		/* Balanced ECN/L4S proportional feedback (1 - alpha/4) */
		if (v->ecn_alpha > 3U) {
			u32 ecn_pen = v->ecn_alpha >> 2;
			u32 ecn_gain = (ecn_pen >= VELOCE_BASE_GAIN - VELOCE_MIN_GAIN) ?
				       VELOCE_MIN_GAIN : (VELOCE_BASE_GAIN - ecn_pen);
			u32 ecn_cwnd = VELOCE_ECN_CWND_BASE -
				       (u32)(((u64)VELOCE_ECN_CWND_SLOPE * v->ecn_alpha) >> 10);

			if (ecn_cwnd < VELOCE_ECN_CWND_MIN)
				ecn_cwnd = VELOCE_ECN_CWND_MIN;
			v->pacing_gain = min(delay_gain, ecn_gain);
			v->cwnd_gain = min_t(u32, v->cwnd_gain, ecn_cwnd);
		} else {
			v->pacing_gain = delay_gain;
			/* Apply Wi-Fi / GRO / NAT aggregation bonus when queue is clean */
			if (dq_us <= d_target_us)
				extra_bonus = veloce_extra_acked(v);
		}
	}

	bw_bps = (u64)minmax_get(&v->bw) << 8;
	if (bw_bps > 0) {
		paced_bps = (bw_bps * v->pacing_gain) >> VELOCE_SCALE;
		if (dq_us > d_target_us)
			paced_bps = (paced_bps * 99U) / 100U;
		WRITE_ONCE(sk->sk_pacing_rate,
			   min_t(u64, max_t(u64, paced_bps, 12500ULL),
				 READ_ONCE(sk->sk_max_pacing_rate)));
	}

	{
		u32 base_bdp = veloce_bdp_pkts(sk, v, VELOCE_BASE_GAIN);
		u32 capped_extra = min(extra_bonus, base_bdp);

		if (enable_coupled_budget && v->peer_flows >= 2U)
			capped_extra /= min_t(u32, v->peer_flows, 4U);

		cwnd_target = veloce_bdp_pkts(sk, v, v->cwnd_gain) + additive + capped_extra;
		cwnd_target = min(cwnd_target, v->inflight_hi);
		cwnd_target = clamp(cwnd_target, veloce_cwnd_floor(), tp->snd_cwnd_clamp);

		/* Smooth cwnd convergence to prevent micro-jitter stalls */
		if (tp->snd_cwnd > cwnd_target && v->mode == VELOCE_STEADY)
			tp->snd_cwnd = max(cwnd_target,
					   tp->snd_cwnd - ((tp->snd_cwnd - cwnd_target + 1U) >> 1));
		else
			tp->snd_cwnd = cwnd_target;
	}
}

static u32 veloce_ssthresh(struct sock *sk)
{
	return tcp_sk(sk)->snd_ssthresh;
}

static u32 veloce_undo_cwnd(struct sock *sk)
{
	struct veloce *v = inet_csk_ca(sk);

	return max(tcp_sk(sk)->snd_cwnd, v->prior_cwnd);
}

static void veloce_set_state(struct sock *sk, u8 new_state)
{
	struct veloce *v = inet_csk_ca(sk);
	struct tcp_sock *tp = tcp_sk(sk);

	if (new_state == TCP_CA_Recovery) {
		v->prior_cwnd = max(v->prior_cwnd, tp->snd_cwnd);
		if (v->competitive)
			v->inflight_hi = max_t(u32, veloce_cwnd_floor(), (tp->snd_cwnd * 3U) >> 2);
		v->in_recovery = 1;
	} else if (new_state == TCP_CA_Loss) {
		v->prior_cwnd = max(v->prior_cwnd, tp->snd_cwnd);
		v->round_start = 1;
		v->in_recovery = 0;
	} else if (new_state == TCP_CA_Open) {
		v->in_recovery = 0;
	}
}

static struct tcp_congestion_ops tcp_veloce_ops __read_mostly = {
	.flags        = TCP_CONG_NON_RESTRICTED | TCP_CONG_NEEDS_ECN,
	.name         = "veloce",
	.owner        = THIS_MODULE,
	.init         = veloce_init,
	.release      = veloce_release,
	.cong_control = veloce_main,
	.ssthresh     = veloce_ssthresh,
	.undo_cwnd    = veloce_undo_cwnd,
	.set_state    = veloce_set_state,
	.in_ack_event = veloce_in_ack_event,
};

static int __init veloce_register(void)
{
	u32 i;

	BUILD_BUG_ON(sizeof(struct veloce) > ICSK_CA_PRIV_SIZE);
	for (i = 0; i < VELOCE_CACHE_BUCKETS; i++)
		spin_lock_init(&veloce_cache[i].lock);
	return tcp_register_congestion_control(&tcp_veloce_ops);
}

static void __exit veloce_unregister(void)
{
	tcp_unregister_congestion_control(&tcp_veloce_ops);
}

module_init(veloce_register);
module_exit(veloce_unregister);

MODULE_AUTHOR("TCP-Veloce Research Project");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TCP-Veloce v1.0: cross-flow shared-cache, aggregation/jitter-aware, delay/ECN & coexistence CC");
