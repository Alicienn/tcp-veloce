/*
 * TCP-Veloce v2: Hybrid Delay-Aware, Rate-Paced, ECN/L4S & Coexistence-Aware Congestion Control
 * Research prototype for ns-3.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "tcp-veloce.h"

#include "ns3/boolean.h"
#include "ns3/log.h"
#include "ns3/simulator.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("TcpVeloce");
NS_OBJECT_ENSURE_REGISTERED(TcpVeloce);

TypeId
TcpVeloce::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::TcpVeloce")
            .SetParent<TcpCongestionOps>()
            .AddConstructor<TcpVeloce>()
            .SetGroupName("Internet")
            .AddAttribute("BwWindowLen",
                          "Length of max bandwidth filter in RTT rounds",
                          UintegerValue(8),
                          MakeUintegerAccessor(&TcpVeloce::m_bwWindowLen),
                          MakeUintegerChecker<uint32_t>(2, 32))
            .AddAttribute("TargetDelayRatio",
                          "Target queuing delay as fraction of min RTT",
                          DoubleValue(0.15),
                          MakeDoubleAccessor(&TcpVeloce::m_targetDelayRatio),
                          MakeDoubleChecker<double>(0.01, 1.0))
            .AddAttribute("Gamma",
                          "Proportional delay backpressure slope",
                          DoubleValue(0.50),
                          MakeDoubleAccessor(&TcpVeloce::m_gamma),
                          MakeDoubleChecker<double>(0.05, 2.0))
            .AddAttribute("EnableEcn",
                          "Enable L4S/DCTCP-style ECN (ECT(1)) proportional feedback",
                          BooleanValue(true),
                          MakeBooleanAccessor(&TcpVeloce::m_enableEcn),
                          MakeBooleanChecker())
            .AddAttribute("EnableCompetitiveMode",
                          "Enable coexistence protection against loss-based competitors",
                          BooleanValue(true),
                          MakeBooleanAccessor(&TcpVeloce::m_enableCompetitiveMode),
                          MakeBooleanChecker());
    return tid;
}

TcpVeloce::TcpVeloce()
    : TcpCongestionOps(),
      m_maxBwFilter(m_bwWindowLen, DataRate(0), 0)
{
}

TcpVeloce::TcpVeloce(const TcpVeloce& other)
    : TcpCongestionOps(other),
      m_bwWindowLen(other.m_bwWindowLen),
      m_minRttWindowLen(other.m_minRttWindowLen),
      m_probeRttDuration(other.m_probeRttDuration),
      m_targetDelayRatio(other.m_targetDelayRatio),
      m_maxTargetDelay(other.m_maxTargetDelay),
      m_gamma(other.m_gamma),
      m_minGain(other.m_minGain),
      m_baseProbeGain(other.m_baseProbeGain),
      m_maxProbeGain(other.m_maxProbeGain),
      m_lossThresh(other.m_lossThresh),
      m_lossBeta(other.m_lossBeta),
      m_probeIntervalRounds(other.m_probeIntervalRounds),
      m_enableEcn(other.m_enableEcn),
      m_enableCompetitiveMode(other.m_enableCompetitiveMode),
      m_ecnEwmaWeight(other.m_ecnEwmaWeight),
      m_initialized(false),
      m_mode(VELOCE_STARTUP),
      m_rateOps(nullptr),
      m_maxBwFilter(other.m_bwWindowLen, DataRate(0), 0),
      m_minRtt(Time::Max()),
      m_minRttStamp(Seconds(0)),
      m_probeRttDoneStamp(Seconds(0)),
      m_probeRttRoundDone(false),
      m_earlyProbeRttDone(false),
      m_roundCount(0),
      m_roundStart(false),
      m_nextRoundDelivered(0),
      m_delivered(0),
      m_fullBw(0),
      m_fullBwCount(0),
      m_startupDelayCount(0),
      m_lastProbeRound(0),
      m_inProbeUp(false),
      m_probeStreak(0),
      m_probeStartBw(0),
      m_pacingGain(2.0),
      m_cwndGain(2.0),
      m_priorCwnd(0),
      m_inRecovery(false),
      m_roundDelivered(0),
      m_roundLost(0),
      m_roundAckedBytes(0),
      m_roundEcnBytes(0),
      m_ecnAlpha(0.0),
      m_inflightHi(std::numeric_limits<uint32_t>::max()),
      m_standingQueueRounds(0),
      m_competitiveMode(false)
{
}

std::string
TcpVeloce::GetName() const
{
    return "TcpVeloce";
}

void
TcpVeloce::Init(Ptr<TcpSocketState> tcb)
{
    tcb->m_pacing = true;
    if (m_enableEcn)
    {
        tcb->m_useEcn = TcpSocketState::On;
        tcb->m_ecnMode = TcpSocketState::DctcpEcn;
        tcb->m_ectCodePoint = TcpSocketState::Ect1; // L4S codepoint (RFC 9330)
    }
}

bool
TcpVeloce::HasCongControl() const
{
    return true;
}

void
TcpVeloce::SetRateOps(Ptr<TcpRateOps> rateOps)
{
    m_rateOps = rateOps;
}

Ptr<TcpCongestionOps>
TcpVeloce::Fork()
{
    return CopyObject<TcpVeloce>(this);
}

void
TcpVeloce::Initialize(Ptr<TcpSocketState> tcb)
{
    tcb->m_pacing = true;
    tcb->m_ssThresh = tcb->m_initialSsThresh;
    m_priorCwnd = tcb->m_cWnd;

    Time initRtt = (tcb->m_minRtt != Time::Max() && tcb->m_minRtt > MilliSeconds(0))
                       ? tcb->m_minRtt
                       : MilliSeconds(10);
    if (tcb->m_minRtt != Time::Max())
    {
        m_minRtt = tcb->m_minRtt;
        m_minRttStamp = Simulator::Now();
    }

    DataRate initRate(
        static_cast<uint64_t>(tcb->m_cWnd * 8.0 / std::max(initRtt.GetSeconds(), 1e-4)));
    m_maxBwFilter = MaxBwFilter_t(m_bwWindowLen, initRate, 0);
    tcb->m_pacingRate = DataRate(static_cast<uint64_t>(m_pacingGain * initRate.GetBitRate()));

    m_mode = VELOCE_STARTUP;
    m_pacingGain = 2.0;
    m_cwndGain = 2.0;
    m_roundCount = 0;
    m_roundStart = false;
    m_nextRoundDelivered = 0;
    m_fullBw = DataRate(0);
    m_fullBwCount = 0;
    m_startupDelayCount = 0;
    m_lastProbeRound = 0;
    m_inProbeUp = false;
    m_probePhaseRounds = 0;
    m_probeStreak = 0;
    m_probeStartBw = DataRate(0);
    m_roundDelivered = 0;
    m_roundLost = 0;
    m_roundAckedBytes = 0;
    m_roundEcnBytes = 0;
    m_ecnAlpha = 0.0;
    m_inflightHi = std::numeric_limits<uint32_t>::max();
    m_standingQueueRounds = 0;
    m_competitiveMode = false;
    m_earlyProbeRttDone = false;
    m_initialized = true;
}

Time
TcpVeloce::TargetQueueDelay() const
{
    if (m_minRtt == Time::Max() || m_minRtt.IsZero())
    {
        return MilliSeconds(5);
    }
    Time proportional = Seconds(m_minRtt.GetSeconds() * m_targetDelayRatio);
    return std::min(proportional, m_maxTargetDelay);
}

uint32_t
TcpVeloce::ComputeBdp(Ptr<const TcpSocketState> tcb) const
{
    if (m_minRtt == Time::Max() || m_minRtt.IsZero())
    {
        return tcb->m_initialCWnd * tcb->m_segmentSize;
    }
    double bdpBytes = (m_maxBwFilter.GetBest().GetBitRate() / 8.0) * m_minRtt.GetSeconds();
    return std::max<uint32_t>(4 * tcb->m_segmentSize, static_cast<uint32_t>(bdpBytes));
}

void
TcpVeloce::UpdateBandwidthAndRound(const TcpRateOps::TcpRateConnection& rc,
                                   const TcpRateOps::TcpRateSample& rs)
{
    m_delivered = rc.m_delivered;
    if (rs.m_priorDelivered >= m_nextRoundDelivered)
    {
        m_nextRoundDelivered = m_delivered;
        m_roundCount++;
        m_roundStart = true;
    }
    else
    {
        m_roundStart = false;
    }

    if (rs.m_delivered < 0 || rs.m_interval.IsZero())
    {
        return;
    }

    // Do not pollute max-bandwidth filter with throttled ProbeRTT samples
    if (m_mode == VELOCE_PROBE_RTT)
    {
        return;
    }

    if (!rs.m_isAppLimited || rs.m_deliveryRate >= m_maxBwFilter.GetBest())
    {
        m_maxBwFilter.Update(rs.m_deliveryRate, m_roundCount);
    }
}

void
TcpVeloce::UpdateMinRtt(Ptr<TcpSocketState> tcb, const TcpRateOps::TcpRateSample& rs)
{
    Time sampleRtt = tcb->m_lastRtt.Get();
    if (sampleRtt.IsZero() || sampleRtt == Time::Max())
    {
        return;
    }

    bool filterExpired = (Simulator::Now() > m_minRttStamp + m_minRttWindowLen);
    if (sampleRtt <= m_minRtt || filterExpired)
    {
        m_minRtt = sampleRtt;
        m_minRttStamp = Simulator::Now();
    }

    // Enter ProbeRTT on 10s minRtt expiry (never during Competitive Mode to avoid starvation)
    if (filterExpired && m_mode != VELOCE_PROBE_RTT && m_mode != VELOCE_STARTUP &&
        !m_competitiveMode)
    {
        m_mode = VELOCE_PROBE_RTT;
        m_inProbeUp = false;
        m_probeStreak = 0;
        m_pacingGain = 1.0;
        m_cwndGain = 1.0;
        m_priorCwnd = std::max(m_priorCwnd, tcb->m_cWnd.Get());
        m_probeRttDoneStamp = Seconds(0);
        m_probeRttRoundDone = false;
    }

    if (m_mode == VELOCE_PROBE_RTT)
    {
        uint32_t minCwnd = 4 * tcb->m_segmentSize;
        if (m_probeRttDoneStamp.IsZero())
        {
            if (tcb->m_bytesInFlight.Get() <= minCwnd)
            {
                m_probeRttDoneStamp = Simulator::Now() + m_probeRttDuration;
                m_probeRttRoundDone = false;
                m_nextRoundDelivered = m_delivered;
            }
        }
        else
        {
            if (m_roundStart)
            {
                m_probeRttRoundDone = true;
            }
            if (m_probeRttRoundDone && Simulator::Now() >= m_probeRttDoneStamp)
            {
                m_minRttStamp = Simulator::Now();
                tcb->m_cWnd = std::max(tcb->m_cWnd.Get(), m_priorCwnd);
                m_mode = VELOCE_STEADY;
                m_lastProbeRound = m_roundCount;
            }
        }
    }
    (void)rs;
}

void
TcpVeloce::CheckStartupExit(Ptr<TcpSocketState> tcb, const Time& dq)
{
    if (m_mode != VELOCE_STARTUP)
    {
        return;
    }

    // Condition 1: Early exit on ECN marks (L4S/AQM router)
    if (m_enableEcn && m_ecnAlpha > 0.10 && tcb->m_bytesInFlight.Get() > 6 * tcb->m_segmentSize)
    {
        m_mode = VELOCE_DRAIN;
        m_pacingGain = m_minGain;
        m_cwndGain = 1.15;
        return;
    }

    // Condition 2: Delay-based early exit to avoid shallow-buffer overshoot
    if (m_minRtt != Time::Max() && !m_minRtt.IsZero())
    {
        Time startupDelayThresh = Seconds(std::max(0.35 * m_minRtt.GetSeconds(), 0.008));
        if (dq > startupDelayThresh && tcb->m_bytesInFlight.Get() > 6 * tcb->m_segmentSize)
        {
            m_startupDelayCount++;
        }
        else
        {
            m_startupDelayCount = 0;
        }

        if (m_startupDelayCount >= 3)
        {
            m_mode = VELOCE_DRAIN;
            m_pacingGain = m_minGain;
            m_cwndGain = 1.25;
            return;
        }
    }

    // Condition 3: Bandwidth plateau over 3 consecutive RTT rounds
    if (m_roundStart)
    {
        DataRate bw = m_maxBwFilter.GetBest();
        if (bw.GetBitRate() >= static_cast<uint64_t>(m_fullBw.GetBitRate() * 1.25))
        {
            m_fullBw = bw;
            m_fullBwCount = 0;
        }
        else
        {
            m_fullBwCount++;
            if (m_fullBwCount >= 3)
            {
                m_mode = VELOCE_DRAIN;
                m_pacingGain = m_minGain;
                m_cwndGain = 1.25;
            }
        }
    }
}

void
TcpVeloce::CheckDrainExit(Ptr<TcpSocketState> tcb, const Time& dq)
{
    if (m_mode != VELOCE_DRAIN)
    {
        return;
    }
    uint32_t bdp = ComputeBdp(tcb);
    if (tcb->m_bytesInFlight.Get() <= bdp || (dq <= TargetQueueDelay() && m_ecnAlpha < 0.05))
    {
        m_mode = VELOCE_STEADY;
        m_lastProbeRound = m_roundCount;
        m_pacingGain = 1.0;
        m_cwndGain = 1.30;
    }
}

void
TcpVeloce::UpdateLossAndEcn(Ptr<TcpSocketState> tcb,
                            const TcpRateOps::TcpRateSample& rs,
                            const Time& dq)
{
    if (rs.m_delivered > 0)
    {
        m_roundDelivered += static_cast<uint32_t>(rs.m_delivered);
    }
    m_roundLost += rs.m_bytesLoss;

    uint32_t ackedBytes = rs.m_ackedSacked;
    m_roundAckedBytes += ackedBytes;
    if (m_enableEcn && tcb->m_ecnState == TcpSocketState::ECN_ECE_RCVD)
    {
        m_roundEcnBytes += ackedBytes;
    }

    if (!m_roundStart)
    {
        return;
    }

    // 1. Update ECN marking EWMA alpha (RFC 8257 / L4S style)
    if (m_enableEcn && m_roundAckedBytes > 0)
    {
        double ecnFrac =
            static_cast<double>(m_roundEcnBytes) / static_cast<double>(m_roundAckedBytes);
        m_ecnAlpha = (1.0 - m_ecnEwmaWeight) * m_ecnAlpha + m_ecnEwmaWeight * ecnFrac;
    }

    // 2. Update congestion-confirmed loss bound
    uint32_t total = m_roundDelivered + m_roundLost;
    Time dTarget = TargetQueueDelay();
    if (total > 0)
    {
        double lossRatio = static_cast<double>(m_roundLost) / static_cast<double>(total);
        bool queueConfirmsCongestion = (dq > Seconds(dTarget.GetSeconds() * 0.5));

        if (lossRatio > m_lossThresh && queueConfirmsCongestion)
        {
            uint32_t baseInflight = std::max(tcb->m_bytesInFlight.Get(), ComputeBdp(tcb));
            uint32_t reduced = static_cast<uint32_t>(baseInflight * (1.0 - m_lossBeta));
            m_inflightHi = std::max<uint32_t>(4 * tcb->m_segmentSize, reduced);
        }
        else if (m_roundLost == 0 && (dq <= dTarget || m_competitiveMode) && m_ecnAlpha < 0.05 &&
                 m_inflightHi < std::numeric_limits<uint32_t>::max())
        {
            uint32_t bdp = ComputeBdp(tcb);
            m_inflightHi += (m_competitiveMode ? 3 : 2) * tcb->m_segmentSize;
            uint32_t uncapThresh = m_competitiveMode ? (4 * bdp) : static_cast<uint32_t>(1.5 * bdp);
            if (m_inflightHi > uncapThresh)
            {
                m_inflightHi = std::numeric_limits<uint32_t>::max();
            }
        }
    }

    // 3. Update Competitive Coexistence detector (detect persistent bloated queue held by CUBIC/BBR)
    if (m_enableCompetitiveMode && m_mode == VELOCE_STEADY)
    {
        // Only trigger on genuinely bloated non-ECN queues (> max(0.85*minRtt, 35ms)),
        // so homogeneous multi-flow Veloce (dq ~ 15-25ms) stays in ultra-low-latency mode!
        Time bloatThresh = Seconds(std::max(0.85 * m_minRtt.GetSeconds(), 0.035));
        if (dq > bloatThresh && m_ecnAlpha < 0.02)
        {
            m_standingQueueRounds++;
            if (m_standingQueueRounds >= 6)
            {
                m_competitiveMode = true;
            }
        }
        else if (dq <= dTarget)
        {
            m_standingQueueRounds = 0;
            m_competitiveMode = false;
        }
    }

    // 4. Update Fast Exponential Upward Probing state (S5: 2-round probe window so ACKs reflect new rate)
    if (m_mode == VELOCE_STEADY)
    {
        DataRate curBw = m_maxBwFilter.GetBest();
        if (m_inProbeUp)
        {
            m_probePhaseRounds++;
            if (m_probePhaseRounds >= 2)
            {
                if (dq <= dTarget && m_ecnAlpha < 0.03 &&
                    curBw.GetBitRate() > static_cast<uint64_t>(m_probeStartBw.GetBitRate() * 1.03))
                {
                    m_probeStreak++;
                    m_probeStartBw = curBw;
                    m_probePhaseRounds = 0;
                }
                else
                {
                    m_inProbeUp = false;
                    m_probeStreak = 0;
                    m_probePhaseRounds = 0;
                    m_lastProbeRound = m_roundCount;
                }
            }
        }
        else
        {
            uint32_t interval = m_competitiveMode ? 4 : m_probeIntervalRounds;
            if (m_roundCount >= m_lastProbeRound + interval &&
                (dq <= dTarget || m_competitiveMode) && m_ecnAlpha < 0.05)
            {
                m_inProbeUp = true;
                m_probeStreak = 0;
                m_probePhaseRounds = 0;
                m_probeStartBw = curBw;
            }
        }
    }

    m_roundDelivered = 0;
    m_roundLost = 0;
    m_roundAckedBytes = 0;
    m_roundEcnBytes = 0;
}

void
TcpVeloce::ApplyControl(Ptr<TcpSocketState> tcb,
                        const TcpRateOps::TcpRateSample& rs,
                        const Time& dq)
{
    uint32_t bdp = ComputeBdp(tcb);
    uint32_t minCwnd = 4 * tcb->m_segmentSize;

    if (m_mode == VELOCE_PROBE_RTT)
    {
        tcb->m_cWnd = std::min(tcb->m_cWnd.Get(), minCwnd);
        DataRate rate = m_maxBwFilter.GetBest();
        rate *= 0.99;
        tcb->m_pacingRate = std::min(std::max(rate, DataRate("100kbps")), tcb->m_maxPacingRate);
        return;
    }

    Time dTarget = TargetQueueDelay();
    double rMinSec =
        (m_minRtt != Time::Max() && !m_minRtt.IsZero()) ? m_minRtt.GetSeconds() : 0.04;
    uint32_t additiveBonus = 0;

    if (m_mode == VELOCE_STARTUP)
    {
        m_pacingGain = 2.0;
        m_cwndGain = 2.0;
    }
    else if (m_mode == VELOCE_DRAIN)
    {
        m_pacingGain = m_minGain;
        m_cwndGain = 1.25;
    }
    else if (m_competitiveMode)
    {
        // Competitive Coexistence Mode (vs CUBIC / BBR on bloated FIFO):
        // Anchor inflight to SRTT (not minRtt) so Throughput = cwnd / RTT does not collapse!
        Time effRtt = (tcb->m_srtt.Get() > m_minRtt && tcb->m_srtt.Get() != Time::Max())
                          ? tcb->m_srtt.Get()
                          : m_minRtt;
        double effRttSec = std::max(effRtt.GetSeconds(), rMinSec);
        DataRate estBw = m_maxBwFilter.GetBest();

        // AIMD-like pacing & cwnd growth against loss-based / BBR competitors
        m_pacingGain = m_inProbeUp ? 1.25 : 1.05;
        uint32_t srttInflight =
            static_cast<uint32_t>((estBw.GetBitRate() / 8.0) * effRttSec * 1.10);
        uint32_t compTarget =
            std::max<uint32_t>(minCwnd, std::max(srttInflight, tcb->m_cWnd.Get()));
        if (m_roundStart && !m_inRecovery)
        {
            // Equal additive increase (+2 MSS / RTT) -> Chiu-Jain fairness toward 50/50!
            compTarget += 2 * tcb->m_segmentSize;
        }
        compTarget = std::min(compTarget, m_inflightHi);

        if (estBw.GetBitRate() > 0)
        {
            double pacedBps = std::max(estBw.GetBitRate() * m_pacingGain,
                                       (compTarget * 8.0 / effRttSec) * 1.10);
            DataRate targetRate(static_cast<uint64_t>(std::max(100000.0, pacedBps)));
            tcb->m_pacingRate = std::min(targetRate, tcb->m_maxPacingRate);
        }

        uint32_t acked = std::max(rs.m_ackedSacked, tcb->m_segmentSize);
        if (m_inRecovery)
        {
            uint32_t recCwnd = tcb->m_bytesInFlight.Get() + acked;
            tcb->m_cWnd = std::max(minCwnd, std::min(recCwnd, compTarget));
        }
        else if (tcb->m_cWnd.Get() < compTarget)
        {
            tcb->m_cWnd = std::min(tcb->m_cWnd.Get() + acked, compTarget);
        }
        else
        {
            tcb->m_cWnd = compTarget;
        }
        return;
    }
    else // VELOCE_STEADY (normal ultra-low-latency mode)
    {
        double delayGain = 1.0;
        if (m_inProbeUp && dq <= dTarget)
        {
            // Fast exponential upward probe escalation (S5)
            delayGain = std::min(m_maxProbeGain, m_baseProbeGain + 0.15 * m_probeStreak);
            m_cwndGain = std::min(1.85, 1.35 + 0.15 * m_probeStreak);
            additiveBonus = tcb->m_segmentSize;
        }
        else if (dq <= dTarget)
        {
            delayGain = 1.00;
            m_cwndGain = 1.32;
        }
        else
        {
            double excessRatio = (dq - dTarget).GetSeconds() / rMinSec;
            delayGain = std::max(m_minGain, 1.0 - m_gamma * excessRatio);
            m_cwndGain = std::max(1.05, 1.30 - 0.5 * excessRatio);
        }

        // ECN/L4S proportional gain (Lean Theorems 10, 11, 12): only clamp when ECN marks exist
        if (m_enableEcn && m_ecnAlpha > 0.001)
        {
            double ecnGain = std::max(m_minGain, 1.0 - 0.5 * m_ecnAlpha);
            double ecnCwndGain = std::max(1.02, 1.25 - 0.35 * m_ecnAlpha);
            m_cwndGain = std::min(m_cwndGain, ecnCwndGain);
            m_pacingGain = std::min(delayGain, ecnGain);
        }
        else
        {
            m_pacingGain = delayGain;
        }
    }

    // Update pacing rate
    DataRate estBw = m_maxBwFilter.GetBest();
    if (estBw.GetBitRate() > 0)
    {
        double margin = (dq > dTarget) ? 0.99 : 1.00;
        double pacedBps = estBw.GetBitRate() * m_pacingGain * margin;
        DataRate targetRate(static_cast<uint64_t>(std::max(100000.0, pacedBps)));
        targetRate = std::min(targetRate, tcb->m_maxPacingRate);
        if (m_mode != VELOCE_STARTUP || targetRate > tcb->m_pacingRate.Get())
        {
            tcb->m_pacingRate = targetRate;
        }
    }

    // Update congestion window smoothly toward bounded target
    uint32_t targetCwnd = static_cast<uint32_t>(bdp * m_cwndGain) + additiveBonus;
    targetCwnd = std::min(targetCwnd, m_inflightHi);
    targetCwnd = std::max(targetCwnd, minCwnd);

    uint32_t acked = std::max(rs.m_ackedSacked, tcb->m_segmentSize);
    if (m_inRecovery)
    {
        uint32_t recCwnd = tcb->m_bytesInFlight.Get() + acked;
        tcb->m_cWnd = std::max(minCwnd, std::min(recCwnd, targetCwnd));
    }
    else if (m_mode == VELOCE_STARTUP)
    {
        tcb->m_cWnd = std::min(tcb->m_cWnd.Get() + acked, targetCwnd);
    }
    else
    {
        if (tcb->m_cWnd.Get() < targetCwnd)
        {
            tcb->m_cWnd = std::min(tcb->m_cWnd.Get() + acked, targetCwnd);
        }
        else
        {
            tcb->m_cWnd = targetCwnd;
        }
    }
}

void
TcpVeloce::CongControl(Ptr<TcpSocketState> tcb,
                       const TcpRateOps::TcpRateConnection& rc,
                       const TcpRateOps::TcpRateSample& rs)
{
    if (!m_initialized)
    {
        Initialize(tcb);
    }

    UpdateBandwidthAndRound(rc, rs);
    UpdateMinRtt(tcb, rs);

    Time currRtt = tcb->m_lastRtt.Get();
    Time dq = Seconds(0);
    if (currRtt != Time::Max() && m_minRtt != Time::Max() && currRtt > m_minRtt)
    {
        dq = currRtt - m_minRtt;
    }

    CheckStartupExit(tcb, dq);
    CheckDrainExit(tcb, dq);
    UpdateLossAndEcn(tcb, rs, dq);
    ApplyControl(tcb, rs, dq);
}

void
TcpVeloce::CongestionStateSet(Ptr<TcpSocketState> tcb,
                              const TcpSocketState::TcpCongState_t newState)
{
    if (newState == TcpSocketState::CA_OPEN && !m_initialized)
    {
        Initialize(tcb);
    }
    else if (newState == TcpSocketState::CA_RECOVERY)
    {
        m_priorCwnd = std::max(m_priorCwnd, tcb->m_cWnd.Get());
        if (m_competitiveMode)
        {
            uint32_t reduced = static_cast<uint32_t>(tcb->m_cWnd.Get() * 0.75);
            m_inflightHi = std::max<uint32_t>(4 * tcb->m_segmentSize, reduced);
        }
        m_inRecovery = true;
    }
    else if (newState == TcpSocketState::CA_LOSS)
    {
        m_priorCwnd = std::max(m_priorCwnd, tcb->m_cWnd.Get());
        m_roundStart = true;
        m_inRecovery = false;
    }
    else if (newState == TcpSocketState::CA_OPEN)
    {
        m_inRecovery = false;
    }
}

void
TcpVeloce::CwndEvent(Ptr<TcpSocketState> tcb, const TcpSocketState::TcpCAEvent_t event)
{
    if (event == TcpSocketState::CA_EVENT_COMPLETE_CWR)
    {
        m_inRecovery = false;
    }
    else if (event == TcpSocketState::CA_EVENT_TX_START && m_rateOps &&
             m_rateOps->GetConnectionRate().m_appLimited)
    {
        if (m_mode == VELOCE_STEADY)
        {
            m_pacingGain = 1.0;
        }
    }
    (void)tcb;
}

uint32_t
TcpVeloce::GetSsThresh(Ptr<const TcpSocketState> tcb, uint32_t bytesInFlight)
{
    (void)bytesInFlight;
    return tcb->m_ssThresh;
}

} // namespace ns3
