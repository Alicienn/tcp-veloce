/*
 * TCP-Veloce v2: Hybrid Delay-Aware, Rate-Paced, ECN/L4S & Coexistence-Aware Congestion Control
 * Research prototype for ns-3.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef TCP_VELOCE_H
#define TCP_VELOCE_H

#include "ns3/data-rate.h"
#include "ns3/tcp-congestion-ops.h"
#include "ns3/windowed-filter.h"

namespace ns3
{

/**
 * @brief TCP-Veloce v2 congestion control algorithm.
 *
 * Combines:
 *  - Bottleneck bandwidth and min-RTT modeling with smooth packet pacing.
 *  - Continuous delay-gradient backpressure anchored near Kleinrock's BDP point.
 *  - Fast exponential upward probing (PROBE_UP escalation) on capacity jumps.
 *  - Lightweight periodic ProbeRTT (150 ms every 10 s min-RTT window) to
 *    eliminate late-entrant minRtt bias.
 *  - Proportional ECN/L4S (ECT(1)) marking response for sub-5ms multi-flow queues.
 *  - Competitive Coexistence Mode to prevent starvation against loss-based CUBIC.
 */
class TcpVeloce : public TcpCongestionOps
{
  public:
    /**
     * @brief Get the type ID.
     * @return the object TypeId
     */
    static TypeId GetTypeId();

    TcpVeloce();

    /**
     * @brief Copy constructor.
     * @param other object to copy.
     */
    TcpVeloce(const TcpVeloce& other);

    ~TcpVeloce() override = default;

    /**
     * @brief Operating modes of TCP-Veloce.
     */
    enum VeloceMode_t
    {
        VELOCE_STARTUP,   ///< Fast exponential ramp-up with delay-aware exit
        VELOCE_DRAIN,     ///< Drain startup excess queue down to BDP
        VELOCE_STEADY,    ///< Delay/ECN-modulated cruise & adaptive upward probing
        VELOCE_PROBE_RTT, ///< Lightweight min-RTT re-anchoring phase
    };

    typedef WindowedFilter<DataRate, MaxFilter<DataRate>, uint32_t, uint32_t> MaxBwFilter_t;

    std::string GetName() const override;
    void Init(Ptr<TcpSocketState> tcb) override;
    bool HasCongControl() const override;
    void CongControl(Ptr<TcpSocketState> tcb,
                     const TcpRateOps::TcpRateConnection& rc,
                     const TcpRateOps::TcpRateSample& rs) override;
    void CongestionStateSet(Ptr<TcpSocketState> tcb,
                            const TcpSocketState::TcpCongState_t newState) override;
    void CwndEvent(Ptr<TcpSocketState> tcb, const TcpSocketState::TcpCAEvent_t event) override;
    uint32_t GetSsThresh(Ptr<const TcpSocketState> tcb, uint32_t bytesInFlight) override;
    void SetRateOps(Ptr<TcpRateOps> rateOps) override;
    Ptr<TcpCongestionOps> Fork() override;

  private:
    void Initialize(Ptr<TcpSocketState> tcb);
    void UpdateBandwidthAndRound(const TcpRateOps::TcpRateConnection& rc,
                                 const TcpRateOps::TcpRateSample& rs);
    void UpdateMinRtt(Ptr<TcpSocketState> tcb, const TcpRateOps::TcpRateSample& rs);
    void CheckStartupExit(Ptr<TcpSocketState> tcb, const Time& dq);
    void CheckDrainExit(Ptr<TcpSocketState> tcb, const Time& dq);
    void UpdateLossAndEcn(Ptr<TcpSocketState> tcb,
                          const TcpRateOps::TcpRateSample& rs,
                          const Time& dq);
    void ApplyControl(Ptr<TcpSocketState> tcb,
                      const TcpRateOps::TcpRateSample& rs,
                      const Time& dq);
    uint32_t ComputeBdp(Ptr<const TcpSocketState> tcb) const;
    Time TargetQueueDelay() const;

    // Configurable parameters
    uint32_t m_bwWindowLen{8};             ///< Max-bandwidth filter window (RTT rounds)
    Time m_minRttWindowLen{Seconds(10)};   ///< Min-RTT refresh window
    Time m_probeRttDuration{MilliSeconds(150)}; ///< ProbeRTT duration
    double m_targetDelayRatio{0.15};       ///< Target queuing delay as fraction of minRtt
    Time m_maxTargetDelay{MilliSeconds(8)};///< Upper cap on target queuing delay
    double m_gamma{0.50};                  ///< Proportional delay backpressure slope
    double m_minGain{0.75};                ///< Minimum pacing gain (liveness floor)
    double m_baseProbeGain{1.15};          ///< Initial upward bandwidth probe gain
    double m_maxProbeGain{1.75};           ///< Max escalated upward probe gain
    double m_lossThresh{0.02};             ///< Loss ratio threshold to trigger inflight bound
    double m_lossBeta{0.15};               ///< Multiplicative reduction on confirmed congestion loss
    uint32_t m_probeIntervalRounds{6};     ///< Rounds between upward probes in steady state
    bool m_enableEcn{true};                ///< Enable L4S/DCTCP-style ECN (ECT(1)) feedback
    bool m_enableCompetitiveMode{true};    ///< Enable CUBIC coexistence protection
    double m_ecnEwmaWeight{0.25};          ///< EWMA gain for ECN marking fraction alpha

    // Runtime state
    bool m_initialized{false};
    VeloceMode_t m_mode{VELOCE_STARTUP};
    Ptr<TcpRateOps> m_rateOps{nullptr};

    MaxBwFilter_t m_maxBwFilter;
    Time m_minRtt{Time::Max()};
    Time m_minRttStamp{Seconds(0)};
    Time m_probeRttDoneStamp{Seconds(0)};
    bool m_probeRttRoundDone{false};
    bool m_earlyProbeRttDone{false};

    uint32_t m_roundCount{0};
    bool m_roundStart{false};
    uint32_t m_nextRoundDelivered{0};
    uint32_t m_delivered{0};

    // Startup tracking
    DataRate m_fullBw{0};
    uint32_t m_fullBwCount{0};
    uint32_t m_startupDelayCount{0};

    // Steady-state & fast exponential upward probing
    uint32_t m_lastProbeRound{0};
    bool m_inProbeUp{false};
    uint32_t m_probePhaseRounds{0};
    uint32_t m_probeStreak{0};
    DataRate m_probeStartBw{0};
    double m_pacingGain{2.0};
    double m_cwndGain{2.0};
    uint32_t m_priorCwnd{0};
    bool m_inRecovery{false};

    // Per-round loss, ECN, and competitive coexistence tracking
    uint32_t m_roundDelivered{0};
    uint32_t m_roundLost{0};
    uint32_t m_roundAckedBytes{0};
    uint32_t m_roundEcnBytes{0};
    double m_ecnAlpha{0.0};
    uint32_t m_inflightHi{std::numeric_limits<uint32_t>::max()};

    uint32_t m_standingQueueRounds{0};
    bool m_competitiveMode{false};
};

} // namespace ns3

#endif // TCP_VELOCE_H
