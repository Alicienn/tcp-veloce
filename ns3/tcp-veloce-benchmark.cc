/*
 * Comprehensive TCP Congestion Control Research Benchmark in ns-3 (v2 Suite)
 *
 * Part A (S1-S5): TcpVeloce v2 across Bufferbloat, ShallowBuf, LossyLink, MultiFlow, DynamicBW
 * Part B (S6):    Inter-protocol Coexistence vs CUBIC (BBR vs CUBIC, Veloce-noComp vs CUBIC, Veloce-v2 vs CUBIC)
 * Part C (S7):    Inter-protocol Coexistence vs BBR   (CUBIC vs BBR, Veloce-v2 vs BBR)
 * Part D (S8):    Multi-Flow ECN / L4S AQM (DCTCP, CUBIC+ECN, BBR, Veloce-v2+ECN on RedQueueDisc ECN K=4p)
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "tcp-veloce.h"

#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/flow-monitor-module.h"
#include "ns3/internet-module.h"
#include "ns3/network-module.h"
#include "ns3/point-to-point-module.h"
#include "ns3/traffic-control-module.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <sstream>
#include <string>
#include <vector>

using namespace ns3;

struct ScenarioConfig
{
    std::string id;
    double bottleneckMbps;
    double baseRttMs;
    double bufferBdpMult;
    double randomLossRate;
    uint32_t numFlows;
    double durationSec;
    bool dynamicBw;
    bool useEcnAqm;
    bool staggeredStarts;
};

struct BenchmarkResult
{
    std::string scenarioId;
    std::string label;
    double throughputMbps;
    double utilizationPct;
    double meanRttMs;
    double queuingDelayMs;
    double lossRatePct;
    double kleinrockPower;
    double jainFairness;
    std::vector<double> perFlowMbps;
};

static BenchmarkResult
RunExperiment(const ScenarioConfig& cfg,
              const std::string& label,
              const std::vector<std::string>& flowTypeIds,
              bool enableGlobalEcn = false,
              bool veloceCompetitive = true,
              bool veloceEcn = true,
              uint32_t run = 1)
{
    RngSeedManager::SetSeed(42);
    RngSeedManager::SetRun(run);

    Config::SetDefault("ns3::TcpL4Protocol::SocketType",
                       TypeIdValue(TypeId::LookupByName(flowTypeIds[0])));
    Config::SetDefault("ns3::TcpSocket::SegmentSize", UintegerValue(1448));
    Config::SetDefault("ns3::TcpSocket::SndBufSize", UintegerValue(4 * 1024 * 1024));
    Config::SetDefault("ns3::TcpSocket::RcvBufSize", UintegerValue(4 * 1024 * 1024));
    Config::SetDefault("ns3::TcpSocket::InitialCwnd", UintegerValue(10));
    Config::SetDefault("ns3::TcpSocketBase::Sack", BooleanValue(true));
    Config::SetDefault("ns3::TcpSocketBase::Timestamp", BooleanValue(true));
    Config::SetDefault("ns3::TcpSocketBase::UseEcn",
                       StringValue(enableGlobalEcn ? "On" : "Off"));
    Config::SetDefault("ns3::TcpSocketState::EnablePacing", BooleanValue(false));
    Config::SetDefault("ns3::TcpVeloce::EnableCompetitiveMode", BooleanValue(veloceCompetitive));
    Config::SetDefault("ns3::TcpVeloce::EnableEcn", BooleanValue(veloceEcn));

    NodeContainer senders;
    senders.Create(cfg.numFlows);
    NodeContainer receivers;
    receivers.Create(cfg.numFlows);
    NodeContainer routers;
    routers.Create(2);

    PointToPointHelper accessLink;
    accessLink.SetDeviceAttribute("DataRate", StringValue("100Mbps"));
    accessLink.SetChannelAttribute("Delay", StringValue("1ms"));

    double bottleneckOneWayMs = std::max(1.0, (cfg.baseRttMs - 4.0) / 2.0);
    double bdpBytes = (cfg.bottleneckMbps * 1e6 / 8.0) * (cfg.baseRttMs / 1000.0);
    uint32_t bdpPkts = std::max<uint32_t>(4, static_cast<uint32_t>(std::round(bdpBytes / 1500.0)));
    uint32_t queuePkts =
        std::max<uint32_t>(6, static_cast<uint32_t>(std::round(bdpPkts * cfg.bufferBdpMult)));

    PointToPointHelper bottleneckLink;
    bottleneckLink.SetDeviceAttribute(
        "DataRate",
        DataRateValue(DataRate(static_cast<uint64_t>(cfg.bottleneckMbps * 1e6))));
    bottleneckLink.SetChannelAttribute("Delay", TimeValue(MilliSeconds(bottleneckOneWayMs)));
    bottleneckLink.SetQueue("ns3::DropTailQueue<Packet>",
                            "MaxSize",
                            QueueSizeValue(QueueSize(QueueSizeUnit::PACKETS, 2)));

    NetDeviceContainer bottleneckDevices = bottleneckLink.Install(routers.Get(0), routers.Get(1));

    if (cfg.randomLossRate > 0.0)
    {
        Ptr<RateErrorModel> em = CreateObject<RateErrorModel>();
        em->SetAttribute("ErrorRate", DoubleValue(cfg.randomLossRate));
        em->SetAttribute("ErrorUnit", EnumValue(RateErrorModel::ERROR_UNIT_PACKET));
        em->AssignStreams(100);
        bottleneckDevices.Get(1)->SetAttribute("ReceiveErrorModel", PointerValue(em));
    }

    InternetStackHelper internet;
    internet.Install(senders);
    internet.Install(receivers);
    internet.Install(routers);

    // Per-sender TCP congestion control override (supports heterogeneous coexistence!)
    for (uint32_t i = 0; i < cfg.numFlows; ++i)
    {
        std::string tid = flowTypeIds[std::min<size_t>(i, flowTypeIds.size() - 1)];
        std::ostringstream path;
        path << "/NodeList/" << senders.Get(i)->GetId() << "/$ns3::TcpL4Protocol/SocketType";
        Config::Set(path.str(), TypeIdValue(TypeId::LookupByName(tid)));
    }

    // Bottleneck QueueDisc: either exact FIFO or L4S/DCTCP-style shallow ECN RED (K=4 pkts)
    TrafficControlHelper tchBottleneck;
    if (cfg.useEcnAqm)
    {
        tchBottleneck.SetRootQueueDisc(
            "ns3::RedQueueDisc",
            "UseEcn",
            BooleanValue(true),
            "UseHardDrop",
            BooleanValue(false),
            "MeanPktSize",
            UintegerValue(1500),
            "QW",
            DoubleValue(1.0), // Instantaneous queue length (DCTCP / L4S step marking)
            "MinTh",
            DoubleValue(4.0),
            "MaxTh",
            DoubleValue(4.0),
            "MaxSize",
            QueueSizeValue(QueueSize(QueueSizeUnit::PACKETS, queuePkts)),
            "LinkBandwidth",
            DataRateValue(DataRate(static_cast<uint64_t>(cfg.bottleneckMbps * 1e6))),
            "LinkDelay",
            TimeValue(MilliSeconds(bottleneckOneWayMs)));
    }
    else
    {
        tchBottleneck.SetRootQueueDisc("ns3::FifoQueueDisc",
                                       "MaxSize",
                                       QueueSizeValue(QueueSize(QueueSizeUnit::PACKETS, queuePkts)));
    }
    tchBottleneck.Install(bottleneckDevices);

    Ipv4AddressHelper ipv4;
    ipv4.SetBase("10.0.0.0", "255.255.255.0");
    ipv4.Assign(bottleneckDevices);

    TrafficControlHelper tchAccess;
    tchAccess.SetRootQueueDisc("ns3::FifoQueueDisc",
                               "MaxSize",
                               QueueSizeValue(QueueSize(QueueSizeUnit::PACKETS, 1000)));

    std::vector<Ipv4Address> receiverAddrs;
    for (uint32_t i = 0; i < cfg.numFlows; ++i)
    {
        NetDeviceContainer sDev = accessLink.Install(senders.Get(i), routers.Get(0));
        NetDeviceContainer rDev = accessLink.Install(routers.Get(1), receivers.Get(i));
        tchAccess.Install(sDev);
        tchAccess.Install(rDev);

        std::ostringstream sNet;
        sNet << "10.1." << (i + 1) << ".0";
        ipv4.SetBase(sNet.str().c_str(), "255.255.255.0");
        ipv4.Assign(sDev);

        std::ostringstream rNet;
        rNet << "10.2." << (i + 1) << ".0";
        ipv4.SetBase(rNet.str().c_str(), "255.255.255.0");
        Ipv4InterfaceContainer rIf = ipv4.Assign(rDev);
        receiverAddrs.push_back(rIf.GetAddress(1));
    }

    Ipv4GlobalRoutingHelper::PopulateRoutingTables();

    std::vector<Ptr<PacketSink>> sinks;
    for (uint32_t i = 0; i < cfg.numFlows; ++i)
    {
        uint16_t port = 5000 + i;
        PacketSinkHelper sinkHelper("ns3::TcpSocketFactory",
                                    InetSocketAddress(Ipv4Address::GetAny(), port));
        ApplicationContainer sinkApp = sinkHelper.Install(receivers.Get(i));
        sinkApp.Start(Seconds(0.0));
        sinkApp.Stop(Seconds(cfg.durationSec));
        sinks.push_back(DynamicCast<PacketSink>(sinkApp.Get(0)));

        BulkSendHelper sourceHelper("ns3::TcpSocketFactory",
                                    InetSocketAddress(receiverAddrs[i], port));
        sourceHelper.SetAttribute("MaxBytes", UintegerValue(0));
        ApplicationContainer sourceApp = sourceHelper.Install(senders.Get(i));
        double startTime = cfg.staggeredStarts ? (0.5 + 2.0 * i) : 0.5;
        sourceApp.Start(Seconds(startTime));
        sourceApp.Stop(Seconds(cfg.durationSec - 0.5));
    }

    if (cfg.dynamicBw)
    {
        Ptr<PointToPointNetDevice> dev0 =
            DynamicCast<PointToPointNetDevice>(bottleneckDevices.Get(0));
        Ptr<PointToPointNetDevice> dev1 =
            DynamicCast<PointToPointNetDevice>(bottleneckDevices.Get(1));
        Simulator::Schedule(Seconds(10.0), [dev0, dev1]() {
            dev0->SetDataRate(DataRate("8Mbps"));
            dev1->SetDataRate(DataRate("8Mbps"));
        });
        Simulator::Schedule(Seconds(20.0), [dev0, dev1]() {
            dev0->SetDataRate(DataRate("20Mbps"));
            dev1->SetDataRate(DataRate("20Mbps"));
        });
    }

    FlowMonitorHelper flowmonHelper;
    Ptr<FlowMonitor> monitor = flowmonHelper.InstallAll();

    Simulator::Stop(Seconds(cfg.durationSec));
    Simulator::Run();

    monitor->CheckForLostPackets();
    Ptr<Ipv4FlowClassifier> classifier =
        DynamicCast<Ipv4FlowClassifier>(flowmonHelper.GetClassifier());
    auto stats = monitor->GetFlowStats();

    double totalDataBytes = 0.0;
    uint64_t totalTxPkts = 0;
    uint64_t totalLostPkts = 0;
    double fwdDelaySumSec = 0.0;
    uint64_t fwdRxPkts = 0;
    double revDelaySumSec = 0.0;
    uint64_t revRxPkts = 0;

    std::vector<double> perFlowMbps(cfg.numFlows, 0.0);
    for (uint32_t i = 0; i < cfg.numFlows; ++i)
    {
        double startTime = cfg.staggeredStarts ? (0.5 + 2.0 * i) : 0.5;
        double activeDur = (cfg.durationSec - 0.5) - startTime;
        double bytes = static_cast<double>(sinks[i]->GetTotalRx());
        totalDataBytes += bytes;
        perFlowMbps[i] = (bytes * 8.0) / (activeDur * 1e6);
    }

    for (const auto& kv : stats)
    {
        Ipv4FlowClassifier::FiveTuple t = classifier->FindFlow(kv.first);
        if (t.destinationPort >= 5000 && t.destinationPort < 5000 + cfg.numFlows)
        {
            totalTxPkts += kv.second.txPackets;
            totalLostPkts += kv.second.lostPackets;
            fwdDelaySumSec += kv.second.delaySum.GetSeconds();
            fwdRxPkts += kv.second.rxPackets;
        }
        else if (t.sourcePort >= 5000 && t.sourcePort < 5000 + cfg.numFlows)
        {
            revDelaySumSec += kv.second.delaySum.GetSeconds();
            revRxPkts += kv.second.rxPackets;
        }
    }

    double activeWindow = cfg.durationSec - 1.0;
    double aggThroughputMbps = (totalDataBytes * 8.0) / (activeWindow * 1e6);

    double avgCapMbps = cfg.bottleneckMbps;
    if (cfg.dynamicBw)
    {
        avgCapMbps = (9.5 * 20.0 + 10.0 * 8.0 + 9.5 * 20.0) / 29.0;
    }
    double utilPct = 100.0 * aggThroughputMbps / avgCapMbps;

    double meanFwdMs = (fwdRxPkts > 0) ? (fwdDelaySumSec / fwdRxPkts) * 1000.0 : cfg.baseRttMs / 2.0;
    double meanRevMs = (revRxPkts > 0) ? (revDelaySumSec / revRxPkts) * 1000.0 : cfg.baseRttMs / 2.0;
    double meanRttMs = meanFwdMs + meanRevMs;
    double queuingDelayMs = std::max(0.0, meanRttMs - cfg.baseRttMs);
    double lossPct =
        (totalTxPkts > 0) ? (100.0 * static_cast<double>(totalLostPkts) / totalTxPkts) : 0.0;
    double power = (meanRttMs > 0.0) ? (aggThroughputMbps / (meanRttMs / 1000.0)) : 0.0;

    double sumX = 0.0;
    double sumX2 = 0.0;
    for (double x : perFlowMbps)
    {
        sumX += x;
        sumX2 += x * x;
    }
    double jain = (sumX2 > 0.0) ? ((sumX * sumX) / (cfg.numFlows * sumX2)) : 1.0;

    Simulator::Destroy();

    return {cfg.id,
            label,
            aggThroughputMbps,
            utilPct,
            meanRttMs,
            queuingDelayMs,
            lossPct,
            power,
            jain,
            perFlowMbps};
}

static void
PrintResult(const BenchmarkResult& r)
{
    std::cout << r.scenarioId << "," << r.label << "," << r.throughputMbps << ","
              << r.utilizationPct << "," << r.meanRttMs << "," << r.queuingDelayMs << ","
              << r.lossRatePct << "," << r.kleinrockPower << "," << r.jainFairness;
    if (r.perFlowMbps.size() == 2)
    {
        double tot = r.perFlowMbps[0] + r.perFlowMbps[1];
        double share0 = (tot > 0) ? (100.0 * r.perFlowMbps[0] / tot) : 0.0;
        double share1 = (tot > 0) ? (100.0 * r.perFlowMbps[1] / tot) : 0.0;
        std::cout << ",F0=" << r.perFlowMbps[0] << "Mbps(" << share0 << "%)|F1=" << r.perFlowMbps[1]
                  << "Mbps(" << share1 << "%)";
    }
    std::cout << "\n";
    std::cout.flush();
}

// ---------------------------------------------------------------------------
// Reproducibility helpers: raw per-run CSV rows + mean over repetitions.
// ---------------------------------------------------------------------------

static std::vector<std::string> gRealisticCsvRows;

static std::string
ControlledCsvRow(const BenchmarkResult& r, uint32_t run)
{
    std::ostringstream os;
    os << r.scenarioId << "," << r.label << "," << run << "," << r.throughputMbps << ","
       << r.utilizationPct << "," << r.meanRttMs << "," << r.queuingDelayMs << ","
       << r.lossRatePct << "," << r.kleinrockPower << "," << r.jainFairness;
    double f0 = (r.perFlowMbps.size() > 0) ? r.perFlowMbps[0] : 0.0;
    double f1 = (r.perFlowMbps.size() > 1) ? r.perFlowMbps[1] : 0.0;
    double tot = f0 + f1;
    double s0 = (tot > 0.0) ? (100.0 * f0 / tot) : 0.0;
    double s1 = (tot > 0.0) ? (100.0 * f1 / tot) : 0.0;
    if (r.perFlowMbps.size() == 2)
    {
        os << "," << f0 << "," << f1 << "," << s0 << "," << s1;
    }
    else
    {
        os << ",,,,";
    }
    return os.str();
}

static BenchmarkResult
MeanResult(const std::vector<BenchmarkResult>& runs)
{
    BenchmarkResult m = runs.front();
    const size_t n = runs.size();
    if (n == 1)
    {
        return m;
    }
    for (auto& v : {&m.throughputMbps, &m.utilizationPct, &m.meanRttMs, &m.queuingDelayMs,
                    &m.lossRatePct, &m.kleinrockPower, &m.jainFairness})
    {
        *v = 0.0;
    }
    std::fill(m.perFlowMbps.begin(), m.perFlowMbps.end(), 0.0);
    for (const auto& r : runs)
    {
        m.throughputMbps += r.throughputMbps;
        m.utilizationPct += r.utilizationPct;
        m.meanRttMs += r.meanRttMs;
        m.queuingDelayMs += r.queuingDelayMs;
        m.lossRatePct += r.lossRatePct;
        m.kleinrockPower += r.kleinrockPower;
        m.jainFairness += r.jainFairness;
        for (size_t i = 0; i < m.perFlowMbps.size() && i < r.perFlowMbps.size(); ++i)
        {
            m.perFlowMbps[i] += r.perFlowMbps[i];
        }
    }
    m.throughputMbps /= n;
    m.utilizationPct /= n;
    m.meanRttMs /= n;
    m.queuingDelayMs /= n;
    m.lossRatePct /= n;
    m.kleinrockPower /= n;
    m.jainFairness /= n;
    for (auto& x : m.perFlowMbps)
    {
        x /= n;
    }
    return m;
}

struct RealisticProfile
{
    std::string id;
    double bwMbps;
    double baseRttMs;
    double bufferMs;
    double randomLoss;
    uint32_t numBulkFlows;
    bool coexistCubic;
    bool cellularDynamic;
    double durationSec;
};

static void
RunRealisticProfile(const RealisticProfile& p,
                    const std::string& protoName,
                    const std::string& typeIdStr,
                    uint32_t run = 1)
{
    RngSeedManager::SetSeed(2026);
    RngSeedManager::SetRun(run);

    Config::SetDefault("ns3::TcpL4Protocol::SocketType", TypeIdValue(TypeId::LookupByName(typeIdStr)));
    Config::SetDefault("ns3::TcpSocket::SegmentSize", UintegerValue(1448));
    Config::SetDefault("ns3::TcpSocket::SndBufSize", UintegerValue(8 * 1024 * 1024));
    Config::SetDefault("ns3::TcpSocket::RcvBufSize", UintegerValue(8 * 1024 * 1024));
    Config::SetDefault("ns3::TcpSocket::InitialCwnd", UintegerValue(10));
    Config::SetDefault("ns3::TcpSocketBase::Sack", BooleanValue(true));
    Config::SetDefault("ns3::TcpSocketBase::Timestamp", BooleanValue(true));
    Config::SetDefault("ns3::TcpSocketBase::UseEcn", StringValue("Off"));
    Config::SetDefault("ns3::TcpSocketState::EnablePacing", BooleanValue(false));
    Config::SetDefault("ns3::TcpVeloce::EnableCompetitiveMode", BooleanValue(true));
    Config::SetDefault("ns3::TcpVeloce::EnableEcn", BooleanValue(true));

    // Nodes: numBulkFlows bulk senders + 1 web sender + 1 UDP realtime sender
    uint32_t totalPairs = p.numBulkFlows + 2;
    NodeContainer senders;
    senders.Create(totalPairs);
    NodeContainer receivers;
    receivers.Create(totalPairs);
    NodeContainer routers;
    routers.Create(2);

    PointToPointHelper accessLink;
    accessLink.SetDeviceAttribute("DataRate", StringValue("1Gbps"));
    accessLink.SetChannelAttribute("Delay", StringValue("1ms"));

    double bottleneckOneWayMs = std::max(1.0, (p.baseRttMs - 4.0) / 2.0);
    // Realistic router buffer sized in ms of line rate (e.g., 250ms home box, 150ms 4G)
    uint32_t queuePkts = std::max<uint32_t>(
        20, static_cast<uint32_t>(std::round((p.bwMbps * 1e6 / 8.0) * (p.bufferMs / 1000.0) / 1500.0)));

    PointToPointHelper bottleneckLink;
    bottleneckLink.SetDeviceAttribute("DataRate",
                                      DataRateValue(DataRate(static_cast<uint64_t>(p.bwMbps * 1e6))));
    bottleneckLink.SetChannelAttribute("Delay", TimeValue(MilliSeconds(bottleneckOneWayMs)));
    bottleneckLink.SetQueue("ns3::DropTailQueue<Packet>",
                            "MaxSize",
                            QueueSizeValue(QueueSize(QueueSizeUnit::PACKETS, 2)));

    NetDeviceContainer bottleneckDevices = bottleneckLink.Install(routers.Get(0), routers.Get(1));

    if (p.randomLoss > 0.0)
    {
        Ptr<RateErrorModel> em = CreateObject<RateErrorModel>();
        em->SetAttribute("ErrorRate", DoubleValue(p.randomLoss));
        em->SetAttribute("ErrorUnit", EnumValue(RateErrorModel::ERROR_UNIT_PACKET));
        em->AssignStreams(300);
        bottleneckDevices.Get(1)->SetAttribute("ReceiveErrorModel", PointerValue(em));
    }

    InternetStackHelper internet;
    internet.Install(senders);
    internet.Install(receivers);
    internet.Install(routers);

    // Optional CUBIC background flow on bulk sender #1 for R4 transatlantic coexistence
    if (p.coexistCubic && p.numBulkFlows >= 2)
    {
        std::ostringstream path;
        path << "/NodeList/" << senders.Get(1)->GetId() << "/$ns3::TcpL4Protocol/SocketType";
        Config::Set(path.str(), TypeIdValue(TypeId::LookupByName("ns3::TcpCubic")));
    }

    TrafficControlHelper tchBottleneck;
    tchBottleneck.SetRootQueueDisc("ns3::FifoQueueDisc",
                                   "MaxSize",
                                   QueueSizeValue(QueueSize(QueueSizeUnit::PACKETS, queuePkts)));
    tchBottleneck.Install(bottleneckDevices);

    Ipv4AddressHelper ipv4;
    ipv4.SetBase("10.0.0.0", "255.255.255.0");
    ipv4.Assign(bottleneckDevices);

    TrafficControlHelper tchAccess;
    tchAccess.SetRootQueueDisc("ns3::FifoQueueDisc",
                               "MaxSize",
                               QueueSizeValue(QueueSize(QueueSizeUnit::PACKETS, 2000)));

    std::vector<Ipv4Address> rxAddrs;
    for (uint32_t i = 0; i < totalPairs; ++i)
    {
        NetDeviceContainer sDev = accessLink.Install(senders.Get(i), routers.Get(0));
        NetDeviceContainer rDev = accessLink.Install(routers.Get(1), receivers.Get(i));
        tchAccess.Install(sDev);
        tchAccess.Install(rDev);

        std::ostringstream sNet, rNet;
        sNet << "10.1." << (i + 1) << ".0";
        ipv4.SetBase(sNet.str().c_str(), "255.255.255.0");
        ipv4.Assign(sDev);

        rNet << "10.2." << (i + 1) << ".0";
        ipv4.SetBase(rNet.str().c_str(), "255.255.255.0");
        Ipv4InterfaceContainer rIf = ipv4.Assign(rDev);
        rxAddrs.push_back(rIf.GetAddress(1));
    }

    Ipv4GlobalRoutingHelper::PopulateRoutingTables();

    // 1) Bulk TCP downloads
    std::vector<Ptr<PacketSink>> bulkSinks;
    for (uint32_t i = 0; i < p.numBulkFlows; ++i)
    {
        uint16_t port = 5000 + i;
        PacketSinkHelper sinkH("ns3::TcpSocketFactory", InetSocketAddress(Ipv4Address::GetAny(), port));
        ApplicationContainer sa = sinkH.Install(receivers.Get(i));
        sa.Start(Seconds(0.0));
        sa.Stop(Seconds(p.durationSec));
        bulkSinks.push_back(DynamicCast<PacketSink>(sa.Get(0)));

        BulkSendHelper srcH("ns3::TcpSocketFactory", InetSocketAddress(rxAddrs[i], port));
        srcH.SetAttribute("MaxBytes", UintegerValue(0));
        ApplicationContainer ca = srcH.Install(senders.Get(i));
        ca.Start(Seconds(0.5 + 0.5 * i));
        ca.Stop(Seconds(p.durationSec - 0.5));
    }

    // 2) Short Web/API transfers (8 transfers of 100 KB spaced every 2s starting at t=2s) -> FCT
    uint32_t webIdx = p.numBulkFlows;
    const uint32_t numWeb = 8;
    const uint32_t webBytes = 100 * 1024;
    std::vector<double> webStart(numWeb, 0.0);
    std::vector<double> webEnd(numWeb, -1.0);
    std::vector<uint64_t> webRx(numWeb, 0);

    for (uint32_t w = 0; w < numWeb; ++w)
    {
        uint16_t port = 6000 + w;
        webStart[w] = 2.0 + 2.0 * w;
        PacketSinkHelper sinkH("ns3::TcpSocketFactory", InetSocketAddress(Ipv4Address::GetAny(), port));
        ApplicationContainer sa = sinkH.Install(receivers.Get(webIdx));
        sa.Start(Seconds(0.0));
        sa.Stop(Seconds(p.durationSec));
        Ptr<PacketSink> wsink = DynamicCast<PacketSink>(sa.Get(0));
        wsink->TraceConnectWithoutContext(
            "Rx",
            MakeCallback(static_cast<void (*)(uint32_t, std::vector<uint64_t>*, std::vector<double>*, uint32_t, Ptr<const Packet>, const Address&)>(
                             [](uint32_t idx,
                                std::vector<uint64_t>* rxVec,
                                std::vector<double>* endVec,
                                uint32_t target,
                                Ptr<const Packet> pkt,
                                const Address&) {
                                 (*rxVec)[idx] += pkt->GetSize();
                                 if ((*endVec)[idx] < 0.0 && (*rxVec)[idx] >= target)
                                 {
                                     (*endVec)[idx] = Simulator::Now().GetSeconds();
                                 }
                             }))
                .Bind(w, &webRx, &webEnd, webBytes));

        BulkSendHelper srcH("ns3::TcpSocketFactory", InetSocketAddress(rxAddrs[webIdx], port));
        srcH.SetAttribute("MaxBytes", UintegerValue(webBytes));
        ApplicationContainer ca = srcH.Install(senders.Get(webIdx));
        ca.Start(Seconds(webStart[w]));
        ca.Stop(Seconds(p.durationSec - 0.2));
    }

    // 3) Real-time Gaming / VoIP UDP probe (120B every 20ms = 50 pps) -> Live Latency & Jitter
    uint32_t udpIdx = p.numBulkFlows + 1;
    uint16_t udpPort = 7000;
    UdpServerHelper udpSrv(udpPort);
    ApplicationContainer uSrvApp = udpSrv.Install(receivers.Get(udpIdx));
    uSrvApp.Start(Seconds(0.0));
    uSrvApp.Stop(Seconds(p.durationSec));

    UdpClientHelper udpCli(rxAddrs[udpIdx], udpPort);
    udpCli.SetAttribute("MaxPackets", UintegerValue(100000));
    udpCli.SetAttribute("Interval", TimeValue(MilliSeconds(20)));
    udpCli.SetAttribute("PacketSize", UintegerValue(120));
    ApplicationContainer uCliApp = udpCli.Install(senders.Get(udpIdx));
    uCliApp.Start(Seconds(1.0));
    uCliApp.Stop(Seconds(p.durationSec - 0.5));

    // Cellular mobility capacity shifts for R2 (35 -> 12 -> 45 Mbps)
    if (p.cellularDynamic)
    {
        Ptr<PointToPointNetDevice> d0 = DynamicCast<PointToPointNetDevice>(bottleneckDevices.Get(0));
        Ptr<PointToPointNetDevice> d1 = DynamicCast<PointToPointNetDevice>(bottleneckDevices.Get(1));
        Simulator::Schedule(Seconds(7.0), [d0, d1]() {
            d0->SetDataRate(DataRate("12Mbps"));
            d1->SetDataRate(DataRate("12Mbps"));
        });
        Simulator::Schedule(Seconds(14.0), [d0, d1]() {
            d0->SetDataRate(DataRate("45Mbps"));
            d1->SetDataRate(DataRate("45Mbps"));
        });
    }

    FlowMonitorHelper fmHelper;
    Ptr<FlowMonitor> monitor = fmHelper.InstallAll();

    Simulator::Stop(Seconds(p.durationSec));
    Simulator::Run();

    monitor->CheckForLostPackets();
    Ptr<Ipv4FlowClassifier> classifier = DynamicCast<Ipv4FlowClassifier>(fmHelper.GetClassifier());
    auto stats = monitor->GetFlowStats();

    double totalBulkBytes = 0.0;
    double primaryFlowMbps = 0.0;
    for (uint32_t i = 0; i < p.numBulkFlows; ++i)
    {
        double bytes = static_cast<double>(bulkSinks[i]->GetTotalRx());
        totalBulkBytes += bytes;
        if (i == 0)
        {
            primaryFlowMbps = (bytes * 8.0) / ((p.durationSec - 1.0) * 1e6);
        }
    }
    double aggBulkMbps = (totalBulkBytes * 8.0) / ((p.durationSec - 1.0) * 1e6);

    uint64_t tcpTx = 0, tcpLost = 0;
    double udpOneWayMs = p.baseRttMs / 2.0;
    double udpJitterMs = 0.0;
    double udpLossPct = 0.0;

    for (const auto& kv : stats)
    {
        Ipv4FlowClassifier::FiveTuple t = classifier->FindFlow(kv.first);
        if (t.destinationPort >= 5000 && t.destinationPort < 5000 + p.numBulkFlows)
        {
            tcpTx += kv.second.txPackets;
            tcpLost += kv.second.lostPackets;
        }
        else if (t.destinationPort == udpPort)
        {
            if (kv.second.rxPackets > 0)
            {
                udpOneWayMs = (kv.second.delaySum.GetSeconds() / kv.second.rxPackets) * 1000.0;
            }
            if (kv.second.rxPackets > 1)
            {
                udpJitterMs = (kv.second.jitterSum.GetSeconds() / (kv.second.rxPackets - 1)) * 1000.0;
            }
            if (kv.second.txPackets > 0)
            {
                udpLossPct = 100.0 * static_cast<double>(kv.second.lostPackets) / kv.second.txPackets;
            }
        }
    }

    // Approximate two-way interactive Ping = forward UDP one-way delay + base reverse half-RTT
    double interactivePingMs = udpOneWayMs + (p.baseRttMs / 2.0);
    double tcpLossPct = (tcpTx > 0) ? (100.0 * static_cast<double>(tcpLost) / tcpTx) : 0.0;

    // Mean Web 100KB FCT (ms)
    double fctSumMs = 0.0;
    uint32_t fctDone = 0;
    for (uint32_t w = 0; w < numWeb; ++w)
    {
        if (webEnd[w] > webStart[w])
        {
            fctSumMs += (webEnd[w] - webStart[w]) * 1000.0;
            fctDone++;
        }
    }
    double meanFctMs = (fctDone > 0) ? (fctSumMs / fctDone) : -1.0;

    std::ostringstream row;
    row << p.id << "," << protoName << "," << aggBulkMbps << "," << primaryFlowMbps << ","
        << interactivePingMs << "," << udpJitterMs << "," << meanFctMs << "," << tcpLossPct << ","
        << udpLossPct;
    std::cout << row.str() << "\n";
    std::cout.flush();
    gRealisticCsvRows.push_back(row.str() + "," + std::to_string(run));

    Simulator::Destroy();
}

int
main(int argc, char* argv[])
{
    bool realistic = false;
    uint32_t reps = 1;
    std::string csvDir;
    std::string filter;
    CommandLine cmd(__FILE__);
    cmd.AddValue("realistic", "Run the 4 realistic real-world network profiles", realistic);
    cmd.AddValue("reps", "Repetitions per configuration, use --reps=N (RngRun = 1..N, default 1)", reps);
    cmd.AddValue("csv", "Output directory, use --csv=DIR (receives controlled.csv / realistic.csv)", csvDir);
    cmd.AddValue("filter", "Only run configurations whose scenario/profile id contains this substring", filter);
    cmd.Parse(argc, argv);

    std::cout << std::fixed << std::setprecision(2);

    if (realistic)
    {
        std::cout << "Profile,Protocol,AggBulk_Mbps,Flow0_Mbps,GamePing_ms,Jitter_ms,Web100KB_FCT_ms,TcpLoss_Pct,UdpLoss_Pct\n";
        std::vector<RealisticProfile> profiles = {
            {"R1_HomeFiber_100M", 100.0, 20.0, 250.0, 0.0, 1, false, false, 20.0},
            {"R2_Mobile4G5G_Dyn", 35.0, 45.0, 150.0, 0.003, 1, false, true, 20.0},
            {"R3_HomeWiFi_3Users", 50.0, 28.0, 150.0, 0.002, 3, false, false, 20.0},
            {"R4_Transatlantic_Coex", 100.0, 95.0, 140.0, 0.0005, 2, true, false, 20.0},
        };
        std::vector<std::pair<std::string, std::string>> protos = {
            {"CUBIC", "ns3::TcpCubic"},
            {"BBR", "ns3::TcpBbr"},
            {"Veloce_v2.1", "ns3::TcpVeloce"},
        };
        for (const auto& pr : profiles)
        {
            if (!filter.empty() && pr.id.find(filter) == std::string::npos)
            {
                continue;
            }
            for (const auto& cc : protos)
            {
                for (uint32_t run = 1; run <= reps; ++run)
                {
                    RunRealisticProfile(pr, cc.first, cc.second, run);
                }
            }
        }
        if (!csvDir.empty())
        {
            std::ofstream out(csvDir + "/realistic.csv");
            if (!out)
            {
                std::cerr << "ERROR: cannot write " << csvDir << "/realistic.csv (does the directory exist?)\n";
                return 1;
            }
            out << "profile,protocol,agg_bulk_mbps,flow0_mbps,game_ping_ms,jitter_ms,"
                   "web100kb_fct_ms,tcp_loss_pct,udp_loss_pct,seed\n";
            for (const auto& r : gRealisticCsvRows)
            {
                out << r << "\n";
            }
            std::cout << "# CSV written to " << csvDir << "/realistic.csv\n";
        }
        return 0;
    }

    std::cout << std::fixed << std::setprecision(3);
    std::cout << "Scenario,Label,Goodput_Mbps,Util_Pct,MeanRTT_ms,QueueDelay_ms,Loss_Pct,Power_Mbps_per_s,JainFairness,Notes\n";

    struct RunSpec
    {
        ScenarioConfig cfg;
        std::string label;
        std::vector<std::string> types;
        bool globalEcn;
        bool competitive;
        bool ecn;
    };

    std::vector<ScenarioConfig> baseScenarios = {
        {"S1_Bufferbloat", 10.0, 40.0, 10.0, 0.0, 1, 20.0, false, false, false},
        {"S2_ShallowBuf", 10.0, 40.0, 0.5, 0.0, 1, 20.0, false, false, false},
        {"S3_LossyLink", 10.0, 40.0, 2.0, 0.01, 1, 20.0, false, false, false},
        {"S4_MultiFlow", 20.0, 40.0, 2.0, 0.0, 4, 25.0, false, false, true},
        {"S5_DynamicBW", 20.0, 40.0, 2.0, 0.0, 1, 30.0, true, false, false},
    };
    // Part A baselines: the same four stacks the paper tabulates for S1-S5.
    std::vector<std::pair<std::string, std::string>> baseProtos = {
        {"NewReno", "ns3::TcpNewReno"},
        {"CUBIC", "ns3::TcpCubic"},
        {"BBRv1", "ns3::TcpBbr"},
        {"Veloce_v2.1", "ns3::TcpVeloce"},
    };

    std::vector<RunSpec> specs;
    for (const auto& sc : baseScenarios)
    {
        for (const auto& pr : baseProtos)
        {
            specs.push_back({sc, pr.first, {pr.second}, false, true, true});
        }
    }

    // Part B: S6 inter-protocol coexistence vs CUBIC (20 Mbps, 40 ms RTT, 2x BDP FIFO)
    ScenarioConfig s6{"S6_Coex_CUBIC", 20.0, 40.0, 2.0, 0.0, 2, 25.0, false, false, false};
    specs.push_back({s6, "CUBIC_vs_BBR", {"ns3::TcpCubic", "ns3::TcpBbr"}, false, true, false});
    specs.push_back(
        {s6, "CUBIC_vs_VeloceNoComp", {"ns3::TcpCubic", "ns3::TcpVeloce"}, false, false, false});
    specs.push_back(
        {s6, "CUBIC_vs_Veloce_v2.1", {"ns3::TcpCubic", "ns3::TcpVeloce"}, false, true, false});

    // Part C: S7 inter-protocol coexistence vs BBR (20 Mbps, 40 ms RTT, 2x BDP FIFO)
    ScenarioConfig s7{"S7_Coex_BBR", 20.0, 40.0, 2.0, 0.0, 2, 25.0, false, false, false};
    specs.push_back({s7, "BBR_vs_Veloce_v2.1", {"ns3::TcpBbr", "ns3::TcpVeloce"}, false, true, false});

    // Part D: S8 multi-flow ECN/L4S AQM (4 staggered flows, RedQueueDisc ECN K=4p)
    ScenarioConfig s8{"S8_ECN_L4S_4F", 20.0, 40.0, 2.0, 0.0, 4, 25.0, false, true, true};
    specs.push_back({s8, "DCTCP_ECN", {"ns3::TcpDctcp"}, true, false, false});
    specs.push_back({s8, "CUBIC_ECN", {"ns3::TcpCubic"}, true, false, false});
    specs.push_back({s8, "BBR_noECN", {"ns3::TcpBbr"}, false, false, false});
    specs.push_back({s8, "Veloce_v2.1_ECN", {"ns3::TcpVeloce"}, true, true, true});

    std::vector<std::string> csvRows;
    for (const auto& spec : specs)
    {
        if (!filter.empty() && spec.cfg.id.find(filter) == std::string::npos)
        {
            continue;
        }
        std::vector<BenchmarkResult> runs;
        for (uint32_t run = 1; run <= reps; ++run)
        {
            runs.push_back(RunExperiment(spec.cfg,
                                         spec.label,
                                         spec.types,
                                         spec.globalEcn,
                                         spec.competitive,
                                         spec.ecn,
                                         run));
        }
        for (size_t i = 0; i < runs.size(); ++i)
        {
            csvRows.push_back(ControlledCsvRow(runs[i], static_cast<uint32_t>(i + 1)));
        }
        PrintResult(MeanResult(runs));
    }

    if (!csvDir.empty())
    {
        std::ofstream out(csvDir + "/controlled.csv");
        if (!out)
        {
            std::cerr << "ERROR: cannot write " << csvDir << "/controlled.csv (does the directory exist?)\n";
            return 1;
        }
        out << "scenario,label,seed,goodput_mbps,util_pct,mean_rtt_ms,queue_delay_ms,loss_pct,"
               "power,jain,flow0_mbps,flow1_mbps,share0_pct,share1_pct\n";
        for (const auto& r : csvRows)
        {
            out << r << "\n";
        }
        std::cout << "# CSV written to " << csvDir << "/controlled.csv\n";
    }

    return 0;
}
