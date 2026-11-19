// Copyright (c) 2026 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "quiche/quic/core/congestion_control/copa_sender.h"

#include <algorithm>
#include <string>

#include "absl/strings/str_cat.h"
#include "quiche/quic/core/quic_constants.h"

namespace quic {

namespace {

// Copa aims to keep 1/delta packets queued at the bottleneck.  This is 1/delta
// in default mode and its lower bound in competitive mode.
constexpr double kDefaultInverseDelta = 2;
// The queue counts as nearly empty when the queueing delay is below this
// fraction of its recent range.
constexpr double kNearlyEmptyFraction = 0.1;
constexpr int kRttsWithoutEmptyQueueBeforeCompetitiveMode = 5;
constexpr int kMaxRttWindowInRtts = 4;
constexpr double kLossGuardThreshold = 0.1;
constexpr QuicTime::Delta kMinRttWindow = QuicTime::Delta::FromSeconds(10);
constexpr QuicByteCount kMinCongestionWindow = 2 * kDefaultTCPMSS;
constexpr int kRttsBeforeVelocityDoubles = 3;

}  // namespace

CopaSender::CopaSender(const RttStats* rtt_stats,
                       QuicPacketCount initial_congestion_window,
                       QuicPacketCount max_congestion_window)
    : rtt_stats_(rtt_stats),
      congestion_window_(initial_congestion_window * kDefaultTCPMSS),
      initial_congestion_window_(initial_congestion_window * kDefaultTCPMSS),
      max_congestion_window_(max_congestion_window * kDefaultTCPMSS),
      inverse_delta_(kDefaultInverseDelta) {}

void CopaSender::SetInitialCongestionWindowInPackets(QuicPacketCount packets) {
  if (slow_start_) {
    initial_congestion_window_ = packets * kDefaultTCPMSS;
    congestion_window_ = initial_congestion_window_;
  }
}

void CopaSender::OnCongestionEvent(bool rtt_updated,
                                   QuicByteCount /*prior_in_flight*/,
                                   QuicTime event_time,
                                   const AckedPacketVector& acked_packets,
                                   const LostPacketVector& lost_packets,
                                   QuicPacketCount /*num_ect*/,
                                   QuicPacketCount /*num_ce*/) {
  if (rtt_updated) {
    const QuicTime::Delta rtt = rtt_stats_->latest_rtt();
    const QuicTime::Delta srtt = rtt_stats_->smoothed_rtt();
    min_rtt_.Update(rtt, event_time, kMinRttWindow);
    standing_rtt_.Update(rtt, event_time, srtt * 0.5);
    max_rtt_.Update(rtt, event_time, kMaxRttWindowInRtts * srtt);
  }
  if (min_rtt().IsZero()) {
    return;
  }

  QuicByteCount acked_bytes = 0;
  QuicPacketNumber largest_acked;
  for (const AckedPacket& acked_packet : acked_packets) {
    acked_bytes += acked_packet.bytes_acked;
    if (!largest_acked.IsInitialized() ||
        acked_packet.packet_number > largest_acked) {
      largest_acked = acked_packet.packet_number;
    }
  }
  QuicByteCount lost_bytes = 0;
  for (const LostPacket& lost_packet : lost_packets) {
    lost_bytes += lost_packet.bytes_lost;
  }
  // Lost packets never change the window directly: the queueing delay is
  // Copa's congestion signal.  They only count towards the mode update.
  UpdateMode(acked_bytes, lost_bytes, event_time);
  if (acked_bytes > 0) {
    OnBytesAcked(acked_bytes);
    if (!slow_start_) {
      UpdateVelocity(largest_acked);
    }
  }
}

QuicTime::Delta CopaSender::QueueingDelay() const {
  return std::max(QuicTime::Delta::Zero(), standing_rtt() - min_rtt());
}

void CopaSender::UpdateMode(QuicByteCount acked_bytes, QuicByteCount lost_bytes,
                            QuicTime event_time) {
  const QuicTime::Delta srtt = rtt_stats_->smoothed_rtt();
  // Strictly less, as in the paper: a path whose RTT never varies at all does
  // not count as having an empty queue.
  if (!last_nearly_empty_time_.IsInitialized() ||
      QueueingDelay() < kNearlyEmptyFraction * (max_rtt_.Get() - min_rtt())) {
    last_nearly_empty_time_ = event_time;
  }
  competitive_mode_ =
      competitive_mode_enabled_ &&
      event_time - last_nearly_empty_time_ >
          kRttsWithoutEmptyQueueBeforeCompetitiveMode * srtt;
  if (!competitive_mode_) {
    inverse_delta_ = kDefaultInverseDelta;
  }

  round_acked_bytes_ += acked_bytes;
  round_lost_bytes_ += lost_bytes;
  if (!round_start_time_.IsInitialized()) {
    round_start_time_ = event_time;
  }
  if (event_time - round_start_time_ < srtt) {
    return;
  }

  if (competitive_mode_) {
    inverse_delta_ = round_lost_bytes_ > 0
                         ? std::max(kDefaultInverseDelta, inverse_delta_ / 2)
                         : inverse_delta_ + 1;
  }

  // The losses reported in the RTT after a cut are of packets sent before it,
  // so they say nothing about the new window.
  const bool cut_window =
      loss_guard_enabled_ && !loss_guard_cut_last_round_ &&
      round_lost_bytes_ >
          kLossGuardThreshold * (round_acked_bytes_ + round_lost_bytes_);
  if (cut_window) {
    congestion_window_ =
        std::max<double>(congestion_window_ / 2, kMinCongestionWindow);
    slow_start_ = false;
    ResetVelocity();
  }
  loss_guard_cut_last_round_ = cut_window;

  round_start_time_ = event_time;
  round_acked_bytes_ = 0;
  round_lost_bytes_ = 0;
}

void CopaSender::OnBytesAcked(QuicByteCount acked_bytes) {
  const QuicTime::Delta rtt_standing = standing_rtt();
  const QuicTime::Delta queueing_delay = QueueingDelay();
  const double delta = 1 / inverse_delta_;

  // Increase if the target rate MSS / (delta * queueing_delay) is at least the
  // current rate cwnd / rtt_standing.  Cross-multiplied so that a zero
  // queueing delay means "increase" instead of a division by zero.
  const bool increase =
      static_cast<double>(kDefaultTCPMSS) * rtt_standing.ToMicroseconds() >=
      delta * congestion_window_ * queueing_delay.ToMicroseconds();

  if (increase && slow_start_) {
    // Doubles the window once per RTT.
    congestion_window_ += acked_bytes;
  } else {
    slow_start_ = false;
    const Direction ack_direction =
        increase ? Direction::kUp : Direction::kDown;
    // Not in the paper, taken from mvfst: reset the velocity on the first ACK
    // that moves the window the other way.  The paper only looks at the
    // direction once per window of packets, so a velocity that doubled on the
    // way up to the target is still in force on the way down; the window then
    // swings far above and below the target and quiche's
    // SimpleWiredNetworkTransfer scenario fails.
    if (velocity_ > 1 && direction_ != ack_direction) {
      ResetVelocity();
      direction_ = ack_direction;
    }
    // From the authors' implementation, not the paper: back the velocity off
    // once it would more than double or empty the window within one RTT.
    if (velocity_ > delta * congestion_window_ / kDefaultTCPMSS) {
      velocity_ = std::max(1.0, velocity_ / 2);
    }
    // v / (delta * cwnd) packets per acked packet, in bytes.
    const double change = velocity_ * acked_bytes * kDefaultTCPMSS /
                          (delta * congestion_window_);
    congestion_window_ += increase ? change : -change;
  }
  congestion_window_ = std::clamp<double>(
      congestion_window_, kMinCongestionWindow, max_congestion_window_);
}

void CopaSender::UpdateVelocity(QuicPacketNumber largest_acked) {
  if (window_last_packet_.IsInitialized()) {
    if (largest_acked <= window_last_packet_) {
      return;
    }
    // |largest_acked| was sent right after the window started, so this compares
    // the congestion window with what it was when that packet was sent.
    Direction direction = direction_;
    if (congestion_window_ > window_start_congestion_window_) {
      direction = Direction::kUp;
    } else if (congestion_window_ < window_start_congestion_window_) {
      direction = Direction::kDown;
    }
    if (direction == direction_) {
      if (++rtts_in_same_direction_ >= kRttsBeforeVelocityDoubles) {
        velocity_ *= 2;
      }
    } else {
      velocity_ = 1;
      rtts_in_same_direction_ = 0;
    }
    direction_ = direction;
  }
  window_last_packet_ = last_sent_packet_;
  window_start_congestion_window_ = congestion_window_;
}

void CopaSender::ResetVelocity() {
  velocity_ = 1;
  direction_ = Direction::kNone;
  rtts_in_same_direction_ = 0;
  // Makes the next UpdateVelocity() start a new window.
  window_last_packet_.Clear();
}

void CopaSender::OnRetransmissionTimeout(bool packets_retransmitted) {
  if (!packets_retransmitted) {
    return;
  }
  congestion_window_ = kMinCongestionWindow;
  ResetVelocity();
}

void CopaSender::OnConnectionMigration() {
  congestion_window_ = initial_congestion_window_;
  slow_start_ = true;
  min_rtt_.Clear();
  standing_rtt_.Clear();
  max_rtt_.Clear();
  competitive_mode_ = false;
  inverse_delta_ = kDefaultInverseDelta;
  last_nearly_empty_time_ = QuicTime::Zero();
  round_start_time_ = QuicTime::Zero();
  ResetVelocity();
}

bool CopaSender::CanSend(QuicByteCount bytes_in_flight) {
  return bytes_in_flight < GetCongestionWindow();
}

QuicBandwidth CopaSender::PacingRate(QuicByteCount /*bytes_in_flight*/) const {
  const QuicTime::Delta rtt = standing_rtt().IsZero()
                                  ? rtt_stats_->SmoothedOrInitialRtt()
                                  : standing_rtt();
  // Twice the window rate, so that pacing smooths bursts without becoming the
  // limit on the sending rate.
  return 2 * QuicBandwidth::FromBytesAndTimeDelta(GetCongestionWindow(), rtt);
}

QuicBandwidth CopaSender::BandwidthEstimate() const {
  if (standing_rtt().IsZero()) {
    return QuicBandwidth::Zero();
  }
  return QuicBandwidth::FromBytesAndTimeDelta(GetCongestionWindow(),
                                              standing_rtt());
}

QuicByteCount CopaSender::GetCongestionWindow() const {
  return static_cast<QuicByteCount>(congestion_window_);
}

CongestionControlType CopaSender::GetCongestionControlType() const {
  return kCopa;
}

std::string CopaSender::GetDebugState() const {
  return absl::StrCat("cwnd: ", GetCongestionWindow(),
                      " velocity: ", velocity_, " slow_start: ", slow_start_,
                      " inverse_delta: ", inverse_delta_,
                      " standing_rtt_us: ", standing_rtt().ToMicroseconds(),
                      " min_rtt_us: ", min_rtt().ToMicroseconds());
}

}  // namespace quic
