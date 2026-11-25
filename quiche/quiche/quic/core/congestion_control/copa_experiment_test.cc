// Copyright (c) 2026 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Runs Copa and the existing congestion controllers through the same simulated
// networks and records what each one did.  As a test it only checks that every
// connection survives; the measurements are written as CSV files to the
// directory named by the COPA_EXPERIMENT_DIR environment variable, if set:
//
//   <scenario>.flows.csv    per flow, every 100 ms: throughput, RTT, cwnd,
//                           and for Copa its 1/delta and minimum RTT estimate
//   <scenario>.queue.csv    every 10 ms: bottleneck queueing delay, capacity
//   <scenario>.summary.csv  per flow: totals over the whole run

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "absl/strings/str_cat.h"
#include "quiche/quic/core/congestion_control/copa_sender.h"
#include "quiche/quic/core/congestion_control/send_algorithm_interface.h"
#include "quiche/quic/core/quic_bandwidth.h"
#include "quiche/quic/core/quic_connection.h"
#include "quiche/quic/core/quic_time.h"
#include "quiche/quic/core/quic_types.h"
#include "quiche/quic/platform/api/quic_test.h"
#include "quiche/quic/test_tools/quic_connection_peer.h"
#include "quiche/quic/test_tools/quic_sent_packet_manager_peer.h"
#include "quiche/quic/test_tools/quic_test_utils.h"
#include "quiche/quic/test_tools/simulator/link.h"
#include "quiche/quic/test_tools/simulator/packet_filter.h"
#include "quiche/quic/test_tools/simulator/quic_endpoint.h"
#include "quiche/quic/test_tools/simulator/simulator.h"
#include "quiche/quic/test_tools/simulator/switch.h"

namespace quic {
namespace test {
namespace {

// The topology is the one bbrx_simulator_test.cc uses for several senders:
//
//   Sender 1 --+
//   Sender 2 --+-- Switch *---- bottleneck link ---- Receivers
//     ...    --+
//
// Each sender has a fast link of its own to the switch.  The queue under
// study is on the switch port that faces the receivers.
const QuicBandwidth kLocalBandwidth = QuicBandwidth::FromKBitsPerSecond(100000);
const QuicTime::Delta kLocalDelay = QuicTime::Delta::FromMilliseconds(2);
const QuicTime::Delta kBottleneckDelay = QuicTime::Delta::FromMilliseconds(23);
const QuicTime::Delta kRtt = 2 * (kLocalDelay + kBottleneckDelay);
const int kDefaultBandwidthKbps = 10000;

const QuicPacketCount kInitialCongestionWindowPackets = 10;
const int kDurationSeconds = 60;
const int kFlowBucketMs = 100;
const int kQueueBucketMs = 10;
// How long the bottleneck keeps each entry of Scenario::bandwidth_kbps.
const int kBandwidthStepSeconds = 10;

enum class CopaVariant {
  // Copa as CopaSender ships it, with default and competitive mode.
  kFull,
  // Default mode only, to show what competitive mode changes.
  kDefaultModeOnly,
  // Copa plus CopaSender's loss guard.
  kLossGuard,
};

struct Algorithm {
  CongestionControlType type;
  // Only meaningful for kCopa.
  CopaVariant copa_variant = CopaVariant::kFull;
};

struct Flow {
  Algorithm algorithm;
  int start_seconds;
};

struct Scenario {
  std::string name;
  std::vector<Flow> flows;
  // Bottleneck buffer, in bandwidth-delay products of the default bandwidth.
  float buffer_in_bdp = 1;
  // Fraction of the first flow's data packets dropped at random, on top of
  // any buffer overflow.
  double random_loss_rate = 0;
  // Bottleneck bandwidth for each consecutive kBandwidthStepSeconds; the last
  // entry lasts until the end.
  std::vector<int> bandwidth_kbps = {kDefaultBandwidthKbps};
  uint64_t seed = 1;
};

std::string Name(const Algorithm& algorithm) {
  switch (algorithm.type) {
    case kCopa:
      switch (algorithm.copa_variant) {
        case CopaVariant::kFull:
          return "copa";
        case CopaVariant::kDefaultModeOnly:
          return "copadefault";
        case CopaVariant::kLossGuard:
          return "copaguard";
      }
      return "copa";
    case kBBR:
      return "bbr";
    case kBBRv2:
      return "bbr2";
    case kBBRv3:
      return "bbr3";
    case kCubicBytes:
      return "cubic";
    default:
      return CongestionControlTypeToString(algorithm.type);
  }
}

std::vector<Scenario> GetScenarios() {
  const std::vector<Algorithm> kCopas = {{kCopa, CopaVariant::kFull},
                                         {kCopa, CopaVariant::kDefaultModeOnly},
                                         {kCopa, CopaVariant::kLossGuard}};
  const std::vector<Algorithm> kIncumbents = {
      {kBBR}, {kBBRv2}, {kBBRv3}, {kCubicBytes}};
  std::vector<Algorithm> all = kCopas;
  all.insert(all.end(), kIncumbents.begin(), kIncumbents.end());

  std::vector<Scenario> scenarios;
  for (const Algorithm& type : all) {
    // One flow alone, with a normal, a bloated and a nearly absent buffer.
    scenarios.push_back({absl::StrCat("single_", Name(type), "_buf1"),
                         {{type, 0}},
                         1});
    scenarios.push_back({absl::StrCat("single_", Name(type), "_deep"),
                         {{type, 0}},
                         8});
    scenarios.push_back({absl::StrCat("single_", Name(type), "_shallow"),
                         {{type, 0}},
                         0.1});
    // Two flows of the same kind; the second joins after 10 seconds.
    scenarios.push_back(
        {absl::StrCat("pair_", Name(type)), {{type, 0}, {type, 10}}, 2});
    // Random loss that says nothing about congestion.
    for (int loss_tenths_of_percent : {1, 10, 50}) {
      scenarios.push_back(
          {absl::StrCat("lossy_", Name(type), "_", loss_tenths_of_percent),
           {{type, 0}},
           1,
           loss_tenths_of_percent / 1000.0});
    }
    // A link whose capacity jumps every 10 seconds, as on a mobile network.
    scenarios.push_back({absl::StrCat("varying_", Name(type)),
                         {{type, 0}},
                         1,
                         0,
                         {10000, 4000, 10000, 2000, 8000, 10000}});
  }
  // Each Copa against each incumbent, in both orders and two buffer sizes.
  for (const Algorithm& copa : kCopas) {
    for (const Algorithm& incumbent : kIncumbents) {
      scenarios.push_back(
          {absl::StrCat(Name(copa), "_then_", Name(incumbent), "_buf2"),
           {{copa, 0}, {incumbent, 10}},
           2});
      scenarios.push_back(
          {absl::StrCat(Name(copa), "_then_", Name(incumbent), "_deep"),
           {{copa, 0}, {incumbent, 10}},
           8});
      scenarios.push_back(
          {absl::StrCat(Name(incumbent), "_then_", Name(copa), "_buf2"),
           {{incumbent, 0}, {copa, 10}},
           2});
    }
  }
  // Repeat everything with other seeds: BBR randomizes its probing phase and
  // the loss filter is random, so one run could be a lucky one.
  std::vector<Scenario> with_seeds;
  for (uint64_t seed : {1, 2, 3}) {
    for (Scenario scenario : scenarios) {
      scenario.name = absl::StrCat(scenario.name, "_seed", seed);
      scenario.seed = seed;
      with_seeds.push_back(scenario);
    }
  }
  return with_seeds;
}

// Drops a fixed fraction of the packets that leave the wrapped endpoint.
class RandomLossFilter : public simulator::PacketFilter {
 public:
  RandomLossFilter(simulator::Simulator* simulator, simulator::Endpoint* input,
                   QuicRandom* random, double loss_rate)
      : PacketFilter(simulator, "Random loss", input),
        random_(random),
        loss_rate_(loss_rate) {}

 protected:
  bool FilterPacket(const simulator::Packet& /*packet*/) override {
    return random_->RandUint64() >=
           loss_rate_ * static_cast<double>(UINT64_MAX);
  }

 private:
  QuicRandom* random_;
  const double loss_rate_;
};

class CopaExperimentTest : public QuicTestWithParam<Scenario> {};

INSTANTIATE_TEST_SUITE_P(
    CopaExperiments, CopaExperimentTest, ::testing::ValuesIn(GetScenarios()),
    [](const testing::TestParamInfo<Scenario>& info) {
      return info.param.name;
    });

TEST_P(CopaExperimentTest, Run) {
  const Scenario& scenario = GetParam();
  const size_t num_flows = scenario.flows.size();

  simulator::Simulator simulator;
  SimpleRandom random;
  random.set_seed(scenario.seed);
  simulator.set_random_generator(&random);

  std::vector<std::unique_ptr<simulator::QuicEndpoint>> senders;
  std::vector<std::unique_ptr<simulator::QuicEndpoint>> receivers;
  std::vector<simulator::QuicEndpointBase*> receiver_pointers;
  // Null for the flows that are not Copa.
  std::vector<CopaSender*> copa_senders;
  for (size_t i = 0; i < num_flows; ++i) {
    const std::string sender_name = absl::StrCat("Sender", i);
    const std::string receiver_name = absl::StrCat("Receiver", i);
    senders.push_back(std::make_unique<simulator::QuicEndpoint>(
        &simulator, sender_name, receiver_name, Perspective::IS_CLIENT,
        TestConnectionId(42 + i)));
    receivers.push_back(std::make_unique<simulator::QuicEndpoint>(
        &simulator, receiver_name, sender_name, Perspective::IS_SERVER,
        TestConnectionId(42 + i)));
    receiver_pointers.push_back(receivers.back().get());

    const Algorithm& algorithm = scenario.flows[i].algorithm;
    QuicConnection* connection = senders.back()->connection();
    // Owned by the connection once installed.
    SendAlgorithmInterface* send_algorithm = SendAlgorithmInterface::Create(
        simulator.GetClock(), connection->sent_packet_manager().GetRttStats(),
        QuicSentPacketManagerPeer::GetUnackedPacketMap(
            QuicConnectionPeer::GetSentPacketManager(connection)),
        algorithm.type, &random, QuicConnectionPeer::GetStats(connection),
        kInitialCongestionWindowPackets, nullptr);
    QuicConnectionPeer::SetSendAlgorithm(connection, send_algorithm);
    copa_senders.push_back(nullptr);
    if (algorithm.type == kCopa) {
      copa_senders.back() = static_cast<CopaSender*>(send_algorithm);
      copa_senders.back()->set_competitive_mode_enabled(
          algorithm.copa_variant != CopaVariant::kDefaultModeOnly);
      copa_senders.back()->set_loss_guard_enabled(algorithm.copa_variant ==
                                                  CopaVariant::kLossGuard);
    }
    // The simulated endpoints never clean up their oldest sent packet, so by
    // default every connection is closed after about 10000 packets.
    const QuicPacketCount kNoLimit = 1 << 30;
    QuicConnectionPeer::SetMaxTrackedPackets(connection, kNoLimit);
    QuicConnectionPeer::SetMaxTrackedPackets(receivers.back()->connection(),
                                             kNoLimit);
  }
  simulator::QuicEndpointMultiplexer receiver_multiplexer("Receivers",
                                                          receiver_pointers);

  const QuicByteCount bdp =
      QuicBandwidth::FromKBitsPerSecond(kDefaultBandwidthKbps) * kRtt;
  simulator::Switch network_switch(&simulator, "Switch", num_flows + 1,
                                   scenario.buffer_in_bdp * bdp);
  simulator::SymmetricLink bottleneck_link(
      &receiver_multiplexer, network_switch.port(1),
      QuicBandwidth::FromKBitsPerSecond(scenario.bandwidth_kbps[0]),
      kBottleneckDelay);
  std::optional<RandomLossFilter> loss_filter;
  if (scenario.random_loss_rate > 0) {
    loss_filter.emplace(&simulator, senders[0].get(), &random,
                        scenario.random_loss_rate);
  }
  std::vector<std::unique_ptr<simulator::SymmetricLink>> local_links;
  for (size_t i = 0; i < num_flows; ++i) {
    simulator::Endpoint* sender = senders[i].get();
    if (i == 0 && loss_filter.has_value()) {
      sender = &*loss_filter;
    }
    local_links.push_back(std::make_unique<simulator::SymmetricLink>(
        sender, network_switch.port(i + 2), kLocalBandwidth, kLocalDelay));
  }
  const simulator::Queue* bottleneck_queue = network_switch.port_queue(1);

  std::ofstream flows_csv, queue_csv, summary_csv;
  if (const char* directory = std::getenv("COPA_EXPERIMENT_DIR")) {
    const std::string prefix = absl::StrCat(directory, "/", scenario.name);
    flows_csv.open(prefix + ".flows.csv");
    queue_csv.open(prefix + ".queue.csv");
    summary_csv.open(prefix + ".summary.csv");
  }
  flows_csv << "time_s,flow,cc,throughput_mbps,srtt_ms,cwnd_bytes,"
               "copa_inverse_delta,copa_min_rtt_ms\n";
  queue_csv << "time_s,queue_delay_mean_ms,queue_delay_max_ms,capacity_mbps\n";
  summary_csv << "flow,cc,start_s,bytes_received,packets_sent,packets_lost,"
                 "bytes_sent,bytes_retransmitted\n";

  QuicBandwidth bandwidth =
      QuicBandwidth::FromKBitsPerSecond(scenario.bandwidth_kbps[0]);
  std::vector<QuicByteCount> bytes_received(num_flows, 0);
  double queue_delay_sum_ms = 0;
  double queue_delay_max_ms = 0;
  for (int ms = 0; ms < kDurationSeconds * 1000; ++ms) {
    for (size_t i = 0; i < num_flows; ++i) {
      if (ms == scenario.flows[i].start_seconds * 1000) {
        // More than any flow can send in the time it has.
        senders[i]->AddBytesToTransfer(QuicByteCount{1} << 31);
      }
    }
    if (ms % (kBandwidthStepSeconds * 1000) == 0) {
      const size_t step =
          std::min<size_t>(ms / (kBandwidthStepSeconds * 1000),
                           scenario.bandwidth_kbps.size() - 1);
      bandwidth =
          QuicBandwidth::FromKBitsPerSecond(scenario.bandwidth_kbps[step]);
      bottleneck_link.set_bandwidth(bandwidth);
    }

    simulator.RunFor(QuicTime::Delta::FromMilliseconds(1));
    const double time_s = (ms + 1) / 1000.0;

    const double queue_delay_ms =
        bandwidth.TransferTime(bottleneck_queue->bytes_queued())
            .ToMicroseconds() /
        1000.0;
    queue_delay_sum_ms += queue_delay_ms;
    queue_delay_max_ms = std::max(queue_delay_max_ms, queue_delay_ms);
    if ((ms + 1) % kQueueBucketMs == 0) {
      queue_csv << time_s << "," << queue_delay_sum_ms / kQueueBucketMs << ","
                << queue_delay_max_ms << ","
                << bandwidth.ToKBitsPerSecond() / 1000.0 << "\n";
      queue_delay_sum_ms = 0;
      queue_delay_max_ms = 0;
    }

    if ((ms + 1) % kFlowBucketMs == 0) {
      for (size_t i = 0; i < num_flows; ++i) {
        const QuicSentPacketManager& manager =
            senders[i]->connection()->sent_packet_manager();
        const QuicByteCount received = receivers[i]->bytes_received();
        flows_csv << time_s << "," << i << ","
                  << Name(scenario.flows[i].algorithm) << ","
                  << (received - bytes_received[i]) * 8 /
                         (kFlowBucketMs * 1000.0)
                  << ","
                  << manager.GetRttStats()->smoothed_rtt().ToMicroseconds() /
                         1000.0
                  << "," << manager.GetCongestionWindowInBytes() << ",";
        if (copa_senders[i] != nullptr) {
          flows_csv << copa_senders[i]->inverse_delta() << ","
                    << copa_senders[i]->min_rtt().ToMicroseconds() / 1000.0;
        } else {
          flows_csv << ",";
        }
        flows_csv << "\n";
        bytes_received[i] = received;
      }
    }
  }

  for (size_t i = 0; i < num_flows; ++i) {
    const QuicConnectionStats& stats = senders[i]->connection()->GetStats();
    summary_csv << i << "," << Name(scenario.flows[i].algorithm) << ","
                << scenario.flows[i].start_seconds << ","
                << receivers[i]->bytes_received() << "," << stats.packets_sent
                << "," << stats.packets_lost << "," << stats.bytes_sent << ","
                << stats.bytes_retransmitted << "\n";
    EXPECT_TRUE(senders[i]->connection()->connected()) << "flow " << i;
    EXPECT_TRUE(receivers[i]->connection()->connected()) << "flow " << i;
    EXPECT_FALSE(receivers[i]->wrong_data_received()) << "flow " << i;
    EXPECT_GT(receivers[i]->bytes_received(), 0u) << "flow " << i;
  }
}

}  // namespace
}  // namespace test
}  // namespace quic
