// Copyright (c) 2026 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "quiche/quic/core/congestion_control/copa_sender.h"

#include <algorithm>
#include <memory>
#include <optional>

#include "quiche/quic/core/congestion_control/rtt_stats.h"
#include "quiche/quic/core/congestion_control/send_algorithm_interface.h"
#include "quiche/quic/core/quic_bandwidth.h"
#include "quiche/quic/core/quic_connection_stats.h"
#include "quiche/quic/core/quic_time.h"
#include "quiche/quic/core/quic_types.h"
#include "quiche/quic/platform/api/quic_logging.h"
#include "quiche/quic/platform/api/quic_test.h"
#include "quiche/quic/test_tools/quic_connection_peer.h"
#include "quiche/quic/test_tools/quic_sent_packet_manager_peer.h"
#include "quiche/quic/test_tools/quic_test_utils.h"
#include "quiche/quic/test_tools/simulator/link.h"
#include "quiche/quic/test_tools/simulator/quic_endpoint.h"
#include "quiche/quic/test_tools/simulator/simulator.h"
#include "quiche/quic/test_tools/simulator/switch.h"

namespace quic {
namespace test {
namespace {

const QuicPacketCount kInitialCongestionWindowPackets = 10;
const QuicPacketCount kMaxCongestionWindowPackets = 2000;
const QuicByteCount kTestMaxPacketSize = 1350;

const QuicBandwidth kLocalLinkBandwidth =
    QuicBandwidth::FromKBitsPerSecond(10000);
const QuicTime::Delta kLocalPropagationDelay =
    QuicTime::Delta::FromMilliseconds(2);
const QuicBandwidth kBottleneckBandwidth =
    QuicBandwidth::FromKBitsPerSecond(4000);
const QuicTime::Delta kBottleneckPropagationDelay =
    QuicTime::Delta::FromMilliseconds(50);
const QuicTime::Delta kRtt =
    2 * (kLocalPropagationDelay + kBottleneckPropagationDelay);
// Ten times the bandwidth-delay product, so that a short queue is the
// sender's doing and not the buffer's.
const QuicByteCount kBottleneckQueue = 10 * (kBottleneckBandwidth * kRtt);

// A QUIC sender and a receiver joined by a switch, with the bottleneck queue
// on the switch port that faces the receiver.
class CopaSenderTest : public QuicTest {
 protected:
  CopaSenderTest()
      : quic_sender_(&simulator_, "QUIC sender", "Receiver",
                     Perspective::IS_CLIENT, TestConnectionId()),
        receiver_(&simulator_, "Receiver", "QUIC sender",
                  Perspective::IS_SERVER, TestConnectionId()),
        switch_(&simulator_, "Switch", 8, kBottleneckQueue),
        quic_sender_link_(&quic_sender_, switch_.port(1), kLocalLinkBandwidth,
                          kLocalPropagationDelay),
        receiver_link_(&receiver_, switch_.port(2), kBottleneckBandwidth,
                       kBottleneckPropagationDelay) {
    QuicConnection* connection = quic_sender_.connection();
    sender_ = SendAlgorithmInterface::Create(
        simulator_.GetClock(), connection->sent_packet_manager().GetRttStats(),
        QuicSentPacketManagerPeer::GetUnackedPacketMap(
            QuicConnectionPeer::GetSentPacketManager(connection)),
        kCopa, &random_, &stats_, kInitialCongestionWindowPackets, nullptr);
    QuicConnectionPeer::SetSendAlgorithm(connection, sender_);
    connection->SetMaxPacketLength(kTestMaxPacketSize);
  }

  struct SingleFlowResult {
    QuicBandwidth throughput;
    double mean_queue_packets;
    double max_queue_packets;
  };

  // Transfers for 20 seconds and measures the last 15.
  SingleFlowResult RunSingleFlow() {
    // The whole run must stay under about 10000 packets (20 seconds at this
    // bandwidth): past quic_max_tracked_packet_count the simulated endpoints
    // close the connection with QUIC_TOO_MANY_OUTSTANDING_SENT_PACKETS.
    quic_sender_.AddBytesToTransfer(100 * 1024 * 1024);

    // Let slow start and the first velocity swings settle.
    simulator_.RunFor(QuicTime::Delta::FromSeconds(5));
    EXPECT_FALSE(sender_->InSlowStart());

    const QuicTime::Delta kSampleInterval =
        QuicTime::Delta::FromMilliseconds(5);
    const int kSamples = 3000;
    const QuicByteCount bytes_received_before = receiver_.bytes_received();
    QuicByteCount max_queue = 0;
    QuicByteCount total_queue = 0;
    for (int i = 0; i < kSamples; ++i) {
      simulator_.RunFor(kSampleInterval);
      const QuicByteCount queue = switch_.port_queue(2)->bytes_queued();
      max_queue = std::max(max_queue, queue);
      total_queue += queue;
    }
    EXPECT_TRUE(quic_sender_.connection()->connected());

    const SingleFlowResult result = {
        QuicBandwidth::FromBytesAndTimeDelta(
            receiver_.bytes_received() - bytes_received_before,
            kSamples * kSampleInterval),
        static_cast<double>(total_queue) / kSamples / kTestMaxPacketSize,
        static_cast<double>(max_queue) / kTestMaxPacketSize};
    QUIC_LOG(INFO) << "Copa single flow: throughput " << result.throughput
                   << ", mean queue " << result.mean_queue_packets
                   << " packets, max queue " << result.max_queue_packets
                   << " packets, packets lost "
                   << quic_sender_.connection()->GetStats().packets_lost << ", "
                   << sender_->GetDebugState();
    return result;
  }

  simulator::Simulator simulator_;
  simulator::QuicEndpoint quic_sender_;
  simulator::QuicEndpoint receiver_;
  simulator::Switch switch_;
  simulator::SymmetricLink quic_sender_link_;
  simulator::SymmetricLink receiver_link_;
  QuicConnectionStats stats_;
  SimpleRandom random_;
  // Owned by the sender's connection.
  SendAlgorithmInterface* sender_;
};

TEST_F(CopaSenderTest, CreatesCopa) {
  EXPECT_EQ(kCopa, sender_->GetCongestionControlType());
  EXPECT_TRUE(sender_->InSlowStart());
  EXPECT_EQ(kInitialCongestionWindowPackets * kDefaultTCPMSS,
            sender_->GetCongestionWindow());
}

// The property Copa exists for: one flow should use nearly all of the link
// while keeping only a few packets queued, even though the buffer is deep.
TEST_F(CopaSenderTest, SingleFlowFillsLinkWithShortQueue) {
  const SingleFlowResult result = RunSingleFlow();
  EXPECT_GE(result.throughput, kBottleneckBandwidth * 0.9f);
  EXPECT_LE(result.throughput, kBottleneckBandwidth);
  EXPECT_EQ(0u, quic_sender_.connection()->GetStats().packets_lost);
  // The paper predicts a queue that swings between 0 and 5 packets around a
  // mean of 2.5; the bounds leave room for ACK timing.
  EXPECT_LE(result.mean_queue_packets, 5);
  EXPECT_LE(result.max_queue_packets, 10);
  // Alone on the link, Copa empties the queue often enough to stay in default
  // mode.
  EXPECT_FALSE(static_cast<CopaSender*>(sender_)->in_competitive_mode());
}

// Drives a CopaSender directly, with one ACK per call and no network.
class CopaSenderModeTest : public QuicTest {
 protected:
  CopaSenderModeTest()
      : sender_(&rtt_stats_, kInitialCongestionWindowPackets,
                kMaxCongestionWindowPackets) {}

  QuicPacketNumber Send() {
    const QuicPacketNumber packet(++packet_number_);
    sender_.OnPacketSent(now_, /*bytes_in_flight=*/0, packet, kDefaultTCPMSS,
                         HAS_RETRANSMITTABLE_DATA);
    return packet;
  }

  // Sends one full-sized packet and acks it |rtt| later, and optionally
  // reports another packet as lost.  Each call is one window of packets.
  void Ack(QuicTime::Delta rtt, bool with_loss = false) {
    AckPacket(Send(), rtt, with_loss);
  }

  void AckPacket(QuicPacketNumber packet, QuicTime::Delta rtt,
                 bool with_loss = false) {
    now_ = now_ + rtt;
    rtt_stats_.UpdateRtt(rtt, QuicTime::Delta::Zero(), now_);
    AckedPacketVector acked;
    acked.push_back(AckedPacket(packet, kDefaultTCPMSS,
                                /*receive_timestamp=*/std::nullopt));
    LostPacketVector lost;
    if (with_loss) {
      lost.push_back(
          LostPacket(QuicPacketNumber(++packet_number_), kDefaultTCPMSS));
    }
    sender_.OnCongestionEvent(/*rtt_updated=*/true, /*prior_in_flight=*/0,
                              now_, acked, lost, 0, 0);
  }

  const QuicTime::Delta kEmptyQueueRtt = QuicTime::Delta::FromMilliseconds(50);
  const QuicTime::Delta kFullQueueRtt = QuicTime::Delta::FromMilliseconds(100);

  RttStats rtt_stats_;
  CopaSender sender_;
  QuicTime now_ = QuicTime::Zero() + QuicTime::Delta::FromSeconds(1);
  uint64_t packet_number_ = 0;
};

TEST_F(CopaSenderModeTest, CompetitiveModeFollowsTheQueue) {
  Ack(kEmptyQueueRtt);
  EXPECT_FALSE(sender_.in_competitive_mode());
  EXPECT_EQ(2, sender_.inverse_delta());

  // A queue that stays full for many RTTs means a buffer-filling competitor.
  for (int i = 0; i < 20; ++i) {
    Ack(kFullQueueRtt);
  }
  EXPECT_TRUE(sender_.in_competitive_mode());
  const double inverse_delta = sender_.inverse_delta();
  EXPECT_GT(inverse_delta, 4);

  // Additive increase of 1/delta without loss, halving with loss.
  Ack(kFullQueueRtt);
  EXPECT_EQ(inverse_delta + 1, sender_.inverse_delta());
  Ack(kFullQueueRtt, /*with_loss=*/true);
  EXPECT_EQ((inverse_delta + 1) / 2, sender_.inverse_delta());

  // Once the queue drains, back to default mode.
  for (int i = 0; i < 10; ++i) {
    Ack(kEmptyQueueRtt);
  }
  EXPECT_FALSE(sender_.in_competitive_mode());
  EXPECT_EQ(2, sender_.inverse_delta());
}

TEST_F(CopaSenderModeTest, VelocityDoublesAfterThreeWindowsInOneDirection) {
  Ack(kEmptyQueueRtt);
  Ack(kFullQueueRtt);
  ASSERT_FALSE(sender_.InSlowStart());

  // The first window sets the direction, the next two only confirm it.
  for (int i = 0; i < 3; ++i) {
    Ack(kEmptyQueueRtt);
    EXPECT_EQ(1, sender_.velocity());
  }
  Ack(kEmptyQueueRtt);
  EXPECT_EQ(2, sender_.velocity());
  Ack(kEmptyQueueRtt);
  EXPECT_EQ(4, sender_.velocity());

  // A window of packets that ends smaller than it began resets it.
  Ack(kFullQueueRtt);
  EXPECT_EQ(1, sender_.velocity());
}

// Without this the velocity stays large for up to two more round trips and the
// window overshoots its target in both directions.
TEST_F(CopaSenderModeTest, VelocityIsResetByTheFirstAckOfAReversal) {
  Ack(kEmptyQueueRtt);
  Ack(kFullQueueRtt);
  for (int i = 0; i < 5; ++i) {
    Ack(kEmptyQueueRtt);
  }
  ASSERT_EQ(4, sender_.velocity());
  // One window of packets: the first ACK still grows the congestion window,
  // the second shrinks it.
  const QuicPacketNumber first = Send();
  const QuicPacketNumber second = Send();
  AckPacket(first, kEmptyQueueRtt);
  EXPECT_LT(1, sender_.velocity());
  AckPacket(second, kFullQueueRtt);
  EXPECT_EQ(1, sender_.velocity());
}

TEST_F(CopaSenderModeTest, CompetitiveModeCanBeDisabled) {
  sender_.set_competitive_mode_enabled(false);
  Ack(kEmptyQueueRtt);
  for (int i = 0; i < 20; ++i) {
    Ack(kFullQueueRtt);
  }
  EXPECT_FALSE(sender_.in_competitive_mode());
  EXPECT_EQ(2, sender_.inverse_delta());
}

TEST_F(CopaSenderModeTest, LossOnlyReducesTheWindowWithTheLossGuard) {
  Ack(kEmptyQueueRtt);
  Ack(kEmptyQueueRtt);
  QuicByteCount window = sender_.GetCongestionWindow();
  Ack(kEmptyQueueRtt, /*with_loss=*/true);
  EXPECT_GT(sender_.GetCongestionWindow(), window);

  sender_.set_loss_guard_enabled(true);
  window = sender_.GetCongestionWindow();
  Ack(kEmptyQueueRtt, /*with_loss=*/true);
  EXPECT_LT(sender_.GetCongestionWindow(), 0.6 * window);
  EXPECT_FALSE(sender_.InSlowStart());

  // Losses in the next RTT are of packets sent before the cut, so they do not
  // cut the window again; losses in the RTT after that do.
  window = sender_.GetCongestionWindow();
  Ack(kEmptyQueueRtt, /*with_loss=*/true);
  EXPECT_GT(sender_.GetCongestionWindow(), window);
  window = sender_.GetCongestionWindow();
  Ack(kEmptyQueueRtt, /*with_loss=*/true);
  EXPECT_LT(sender_.GetCongestionWindow(), window);
}

}  // namespace
}  // namespace test
}  // namespace quic
