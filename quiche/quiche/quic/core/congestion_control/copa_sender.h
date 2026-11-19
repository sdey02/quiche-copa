// Copyright (c) 2026 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Copa congestion control, as described in "Copa: Practical Delay-Based
// Congestion Control for the Internet" (Arun & Balakrishnan, NSDI 2018).
//
// This follows section 2 of the paper, with one change to the velocity rule
// (see OnBytesAcked).  Copa estimates the
// queueing delay as d_q = RTTstanding - RTTmin, sets a target rate of
// 1 / (delta * d_q) packets per second, and moves the congestion window towards
// that target by v / (delta * cwnd) packets per acked packet, where the
// velocity v doubles while the window keeps moving in one direction.
//
// In its default mode delta is 0.5.  When the queue has not been nearly empty
// for five RTTs, which a Copa flow on its own would have caused, Copa assumes
// that it shares the link with a flow that fills the buffer and switches to
// competitive mode, where 1/delta grows by one per RTT and halves on loss.
//
// Where the paper is silent, the authors' implementation
// (github.com/venkatarun95/genericCC, markoviancc.cc) decides: the constants of
// competitive mode, the two packet minimum window and the bound on the
// velocity.  Not from either: the window drops to the minimum on a
// retransmission timeout, the velocity reset on reversal and the optional
// loss guard below.

#ifndef QUICHE_QUIC_CORE_CONGESTION_CONTROL_COPA_SENDER_H_
#define QUICHE_QUIC_CORE_CONGESTION_CONTROL_COPA_SENDER_H_

#include <string>

#include "quiche/quic/core/congestion_control/rtt_stats.h"
#include "quiche/quic/core/congestion_control/send_algorithm_interface.h"
#include "quiche/quic/core/quic_bandwidth.h"
#include "quiche/quic/core/quic_packet_number.h"
#include "quiche/quic/core/quic_time.h"
#include "quiche/quic/core/quic_types.h"
#include "quiche/common/platform/api/quiche_export.h"
#include "quiche/common/quiche_circular_deque.h"

namespace quic {

class QUICHE_EXPORT CopaSender : public SendAlgorithmInterface {
 public:
  CopaSender(const RttStats* rtt_stats,
             QuicPacketCount initial_congestion_window,
             QuicPacketCount max_congestion_window);
  CopaSender(const CopaSender&) = delete;
  CopaSender& operator=(const CopaSender&) = delete;
  ~CopaSender() override = default;

  // Start implementation of SendAlgorithmInterface.
  void SetFromConfig(const QuicConfig& /*config*/,
                     Perspective /*perspective*/) override {}
  void ApplyConnectionOptions(
      const QuicTagVector& /*connection_options*/) override {}
  void SetInitialCongestionWindowInPackets(QuicPacketCount packets) override;
  void SetApplicationDrivenPacingRate(
      QuicBandwidth /*application_bandwidth_target*/) override {}
  void OnCongestionEvent(bool rtt_updated, QuicByteCount prior_in_flight,
                         QuicTime event_time,
                         const AckedPacketVector& acked_packets,
                         const LostPacketVector& lost_packets,
                         QuicPacketCount num_ect,
                         QuicPacketCount num_ce) override;
  void OnPacketSent(QuicTime /*sent_time*/, QuicByteCount /*bytes_in_flight*/,
                    QuicPacketNumber packet_number, QuicByteCount /*bytes*/,
                    HasRetransmittableData /*is_retransmittable*/) override {
    last_sent_packet_ = packet_number;
  }
  void OnPacketNeutered(QuicPacketNumber /*packet_number*/) override {}
  void OnRetransmissionTimeout(bool packets_retransmitted) override;
  void OnConnectionMigration() override;
  bool CanSend(QuicByteCount bytes_in_flight) override;
  QuicBandwidth PacingRate(QuicByteCount bytes_in_flight) const override;
  QuicBandwidth BandwidthEstimate() const override;
  bool HasGoodBandwidthEstimateForResumption() const override { return false; }
  QuicByteCount GetCongestionWindow() const override;
  bool InSlowStart() const override { return slow_start_; }
  bool InRecovery() const override { return false; }
  QuicByteCount GetSlowStartThreshold() const override { return 0; }
  CongestionControlType GetCongestionControlType() const override;
  // shortcut: ignores cached network parameters, so no 0-RTT cwnd resumption;
  // add it if Copa is ever used outside the simulator.
  void AdjustNetworkParameters(const NetworkParams& /*params*/) override {}
  std::string GetDebugState() const override;
  void OnApplicationLimited(QuicByteCount /*bytes_in_flight*/) override {}
  void PopulateConnectionStats(QuicConnectionStats* /*stats*/) const override {}
  bool EnableECT0() override { return false; }
  bool EnableECT1() override { return false; }
  void ReduceMemoryUsage() override {}
  // End implementation of SendAlgorithmInterface.

  // Turning competitive mode off leaves only the paper's default mode.
  void set_competitive_mode_enabled(bool enabled) {
    competitive_mode_enabled_ = enabled;
  }
  // An extension that is not in the paper, off by default: halves the window
  // after a round trip in which more than a tenth of the bytes were lost.
  // Without it Copa never reduces the window on loss, so on a buffer too small
  // to build a measurable queueing delay it keeps flooding the link.
  void set_loss_guard_enabled(bool enabled) { loss_guard_enabled_ = enabled; }

  bool in_competitive_mode() const { return competitive_mode_; }
  // 1/delta: 2 in default mode, larger in competitive mode.
  double inverse_delta() const { return inverse_delta_; }
  QuicTime::Delta min_rtt() const { return min_rtt_.Get(); }
  QuicTime::Delta standing_rtt() const { return standing_rtt_.Get(); }
  double velocity() const { return velocity_; }

 private:
  enum class Direction { kNone, kUp, kDown };

  // The exact smallest (or, with |keep_largest|, largest) RTT sample of a
  // sliding time window.  WindowedFilter only tracks the best three samples,
  // which is an approximation the paper does not make.
  class RttWindow {
   public:
    explicit RttWindow(bool keep_largest) : keep_largest_(keep_largest) {}

    void Update(QuicTime::Delta rtt, QuicTime now, QuicTime::Delta window) {
      // A sample that is no better than a newer one can never be the answer.
      while (!samples_.empty() && (keep_largest_ ? samples_.back().rtt <= rtt
                                                 : samples_.back().rtt >= rtt)) {
        samples_.pop_back();
      }
      samples_.push_back({rtt, now});
      while (now - samples_.front().time > window) {
        samples_.pop_front();
      }
    }
    QuicTime::Delta Get() const {
      return samples_.empty() ? QuicTime::Delta::Zero() : samples_.front().rtt;
    }
    void Clear() { samples_.clear(); }

   private:
    struct Sample {
      QuicTime::Delta rtt;
      QuicTime time;
    };
    const bool keep_largest_;
    quiche::QuicheCircularDeque<Sample> samples_;
  };

  QuicTime::Delta QueueingDelay() const;
  // On every ACK, picks the mode; once per RTT, adjusts delta in competitive
  // mode and applies the loss guard.
  void UpdateMode(QuicByteCount acked_bytes, QuicByteCount lost_bytes,
                  QuicTime event_time);
  // Moves the congestion window towards the target rate for |acked_bytes|.
  void OnBytesAcked(QuicByteCount acked_bytes);
  // Once per window of packets, doubles the velocity if the congestion window
  // kept moving the same way for three RTTs, and resets it to 1 if the
  // direction flipped.
  void UpdateVelocity(QuicPacketNumber largest_acked);
  void ResetVelocity();

  const RttStats* rtt_stats_;

  // Kept as a double because the per-ack change is a fraction of a byte once
  // the window is larger than 2 * MSS^2 (about 4 MB).
  double congestion_window_;
  QuicByteCount initial_congestion_window_;
  const QuicByteCount max_congestion_window_;

  bool slow_start_ = true;

  // Minimum RTT over the last 10 seconds: the propagation delay estimate.
  RttWindow min_rtt_{/*keep_largest=*/false};
  // Minimum RTT over the last srtt/2: the RTT with the current standing queue,
  // with per-packet jitter such as ACK compression filtered out.
  RttWindow standing_rtt_{/*keep_largest=*/false};
  // Maximum RTT over the last four RTTs: with |min_rtt_|, the range the
  // queueing delay has recently swung over.
  RttWindow max_rtt_{/*keep_largest=*/true};

  bool competitive_mode_enabled_ = true;
  bool competitive_mode_ = false;
  double inverse_delta_;
  QuicTime last_nearly_empty_time_ = QuicTime::Zero();
  // Start of, and bytes acked and lost in, the current delta-update RTT.
  QuicTime round_start_time_ = QuicTime::Zero();
  QuicByteCount round_acked_bytes_ = 0;
  QuicByteCount round_lost_bytes_ = 0;
  bool loss_guard_enabled_ = false;
  // True for the RTT after the loss guard cut the window.
  bool loss_guard_cut_last_round_ = false;

  double velocity_ = 1;
  Direction direction_ = Direction::kNone;
  int rtts_in_same_direction_ = 0;
  QuicPacketNumber last_sent_packet_;
  // The current window of packets started after |window_last_packet_| was
  // sent, when the congestion window was |window_start_congestion_window_|; it
  // ends when a later packet is acked.
  QuicPacketNumber window_last_packet_;
  double window_start_congestion_window_ = 0;
};

}  // namespace quic

#endif  // QUICHE_QUIC_CORE_CONGESTION_CONTROL_COPA_SENDER_H_
