# Copa in quiche: implementation and evaluation against BBR

This project adds the Copa congestion controller (Arun and Balakrishnan, NSDI 2018) to
Google's quiche as a new `SendAlgorithmInterface` implementation, then runs it against
quiche's own BBR (v1, v2, v3) and Cubic in quiche's network simulator.

The sender follows section 2 of the paper with one deliberate change: the velocity is
reset on the first ACK that reverses the window's direction. The paper's own rule was
implemented and measured first; it was unstable in this simulator and failed one of
quiche's generic scenarios, so it was replaced. Section 7 has the evidence.

## Summary

- **Alone on a link, Copa has the lowest delay of anything tested.** It uses 97.4% of a
  10 Mbit/s link with a 3.0 ms queue, on a normal or a deep buffer. BBR is close (3.4 ms,
  95%); BBRv2, BBRv3 and Cubic hold 21–374 ms.
- **Copa flows split a link evenly** (48.7/51.3, Jain index 0.999). But two Copa flows
  hold 51 ms of queue between them, because each mistakes the other for a buffer-filling
  flow.
- **Against BBR, Copa is not starved but gets less than half**: 25–44% against the BBR
  versions with competitive mode, 7–10% without it.
- **Copa ignores random loss.** At 5% random loss it still delivers 9.6 Mbit/s; BBR
  delivers 9.2, BBRv2 and BBRv3 about 6.5, Cubic 2.1.
- **Copa follows a changing link**, using 97.1% of the capacity, but queues badly after
  each drop (41 ms mean against BBR's 28 ms).
- **Two weaknesses remain, both traced to a cause.**
  1. On a buffer of about 5 packets Copa retransmits 47% of its bytes. An optional loss
     guard cuts that to 2% at 90% utilisation.
  2. The paper's competitive-mode detector misfires between Copa flows and after capacity
     drops, and Copa then fills the queue itself.

Everything here is simulation on one topology. See [Limits](#limits) before relying on a
number.

## What was built

| Piece | File (under `quiche/quiche/quic/core/congestion_control/`) |
|---|---|
| The algorithm | `copa_sender.h`, `copa_sender.cc` |
| Unit and single-flow tests | `copa_sender_test.cc` |
| Experiment runner | `copa_experiment_test.cc` |
| Registration | `kCopa` in `quic_types.h`/`.cc`, the factory in `send_algorithm_interface.cc`, `build/source_list.*` |
| Generic scenario suite | Copa added to `send_algorithm_test.cc` |

Test status:

| Suite | Result |
|---|---|
| `copa_sender_test` | 7 of 7 pass |
| quiche's eight generic scenarios for Copa, 30 runs with random seeds | 8 of 8 in every run |
| Existing BBR simulator tests (132), sent packet manager (98), Prague (3) | pass |

Three Copa variants are compared:

- **Copa**: what `kCopa` creates, with default and competitive mode.
- **Copa, default mode only**: competitive mode switched off, to show what it changes.
- **Copa + loss guard**: Copa plus a loss response of my own, off by default
  (`set_loss_guard_enabled`).

## Setup

One bottleneck link of 10 Mbit/s with a 50 ms round trip (bandwidth-delay product, BDP,
of 62.5 kB). Each run lasts 60 simulated seconds and is repeated with 3 seeds; figures in
tables are the mean over seeds, measured from 20 s onward. "Queueing delay" is how long
the bottleneck queue would take to drain, sampled every millisecond. Throughput counts
application bytes delivered, so about 97.4% is a fully used link.

## 1. One flow alone

![Single flow](experiments/figures/fig1_single_flow.png)

| Buffer = 1 BDP | Utilisation | Mean queue | 95th pct queue | Retransmitted |
|---|---|---|---|---|
| Copa | 97.4% | 3.0 ms | 5.7 ms | 0.0% |
| BBR | 95.1% | 3.4 ms | 12.3 ms | 0.0% |
| BBRv2 | 96.4% | 31.8 ms | 40.5 ms | 0.2% |
| BBRv3 | 96.4% | 31.4 ms | 39.8 ms | 0.2% |
| Cubic | 97.4% | 43.1 ms | 49.0 ms | 0.7% |

![Single flow over time](experiments/figures/fig2_single_timeseries.png)

**Why.** Copa's target rate is 1/(δ·queueing delay), so with δ = 0.5 it settles where
about two packets wait in the queue. The measured mean of 3.0 ms is roughly 2.5 full
packets, which is the paper's predicted 1.25/δ. Because the signal is delay, the buffer
size does not matter: Copa's result is identical with an 8 BDP buffer, where Cubic's
queue grows to 374 ms.

BBR also keeps the queue short, but drops to about half rate for a moment every 10
seconds to re-measure the minimum RTT, which costs it 2% of throughput. BBRv2 and BBRv3
sit at 31 ms. My reading of the trace is that they raise the amount in flight until
packets are lost and then cruise a fixed margin below that level, so their queue tracks
the buffer size. I did not confirm this inside the BBR code. Cubic simply fills the
buffer until it overflows.

## 2. Fairness between flows of the same algorithm

![Fairness](experiments/figures/fig3_fairness.png)

| Two flows | Split | Jain index | Mean queue |
|---|---|---|---|
| Copa, default mode only | 49.9 / 50.1 | 1.000 | 7.3 ms |
| Copa | 48.7 / 51.3 | 0.999 | 51.2 ms |
| BBR | 51.4 / 48.6 | 0.999 | 59.0 ms |
| BBRv2 | 51.2 / 48.8 | 0.989 | 77.1 ms |
| BBRv3 | 56.5 / 43.5 | 0.983 | 75.3 ms |
| Cubic | 53.3 / 46.7 | 0.996 | 92.8 ms |

**Why.** Every Copa flow reads the same queueing delay and computes the same target rate
from it, so they are pulled to equal rates. In default mode that takes about 2 seconds.
Cubic flows converge only through repeated loss events, which takes about 30 seconds,
and the BBR flows depend on each one's bandwidth estimate catching up.

**The catch.** Full Copa's average split is even, but the two flows trade the lead for
about 35 seconds and hold seven times the queue of the default-mode-only pair. The cause
is a misfire of competitive mode, covered in section 6.3.

## 3. Copa against BBR and Cubic

![Share against incumbents](experiments/figures/fig4_versus_share.png)

Copa's share of the link, with Copa starting first and a 2 BDP buffer:

| Competitor | Default mode only | Copa (with competitive mode) |
|---|---|---|
| BBR | 9% | 40% |
| BBRv2 | 7% | 35% |
| BBRv3 | 7% | 32% |
| Cubic | 14% | 30% |

Across both start orders and both buffer sizes, full Copa gets 25–44% against the BBR
versions and 14–52% against Cubic. The lowest figure is Cubic with an 8 BDP buffer; the
one above half is Cubic starting first on a 2 BDP buffer.

![Copa vs BBR over time](experiments/figures/fig5_versus_bbr.png)

**Why default mode loses.** The competitor keeps 45–55 ms of queue standing. Copa reads
that delay as congestion of its own making and lowers its target to about two packets
per 50 ms, which is under 1 Mbit/s. That matches the 0.7–0.9 Mbit/s it actually gets
against the BBR versions.

**Why competitive mode helps.** When the queue has not been nearly empty for five round
trips, Copa raises 1/δ by one per round trip and halves it on loss. Copa then tolerates a
much longer queue before backing off.

**The cost.** Competitive mode works by making Copa fill the buffer too. With BBR and an
8 BDP buffer the mean queue rises from 44 ms (default-mode Copa present) to 225 ms. BBR
on its own does not fill a deep buffer; Copa in competitive mode does.

**Does one starve the other?** Default-mode Copa is starved by every incumbent. Full Copa
is not starved and never starves BBR, but it does not reach an equal share.

## 4. Random loss

![Random loss](experiments/figures/fig6_random_loss.png)

| Throughput (Mbit/s) at loss rate | 0.1% | 1% | 5% |
|---|---|---|---|
| Copa | 9.73 | 9.72 | 9.64 |
| BBR | 9.54 | 9.51 | 9.19 |
| BBRv2 | 9.56 | 9.37 | 6.64 |
| BBRv3 | 9.56 | 9.31 | 6.43 |
| Cubic | 9.72 | 4.99 | 2.12 |

**Why.** Copa never reduces its window on loss, and random loss does not change the
queueing delay, so Copa does not notice it. Cubic halves its window on every loss event.
BBR's model is built from delivery rate, which loss reduces only in proportion. BBRv2 and
BBRv3 fall sharply at 5%, which fits their design of treating loss above a small
threshold as congestion; I did not verify the threshold in the code.

## 5. A link whose capacity changes

Capacity steps through 10, 4, 10, 2, 8 and 10 Mbit/s, one step every 10 seconds.

![Varying link](experiments/figures/fig7_varying_link.png)

| | Utilisation | Mean queue | 95th pct queue | Retransmitted |
|---|---|---|---|---|
| Copa, default mode only | 95.7% | 14.5 ms | 38.1 ms | 0.0% |
| Copa | 97.1% | 41.0 ms | 221.5 ms | 0.0% |
| BBR | 92.9% | 28.1 ms | 117.8 ms | 0.8% |
| BBRv2 | 94.2% | 77.2 ms | 226.0 ms | 0.8% |
| BBRv3 | 94.2% | 73.6 ms | 245.3 ms | 0.8% |
| Cubic | 97.2% | 92.8 ms | 247.0 ms | 1.2% |

**Why.** When capacity drops, the queue jumps and Copa's delay signal reacts within a
round trip; its velocity term then doubles the rate of decrease until the queue is gone.
When capacity returns, the same term speeds the climb. BBR holds its old bandwidth
estimate for several round trips, and Cubic waits for loss.

Full Copa does worse on delay than its own default mode, because of competitive mode
(section 6.3): during the two low-capacity periods the queue stays non-empty for more
than five round trips, Copa concludes a competitor is present, and it ramps 1/δ up.

## 6. Weaknesses found

### 6.1 Shallow buffers: 47% retransmissions

![Shallow buffer](experiments/figures/fig10_shallow_buffer.png)

On a buffer of 0.1 BDP (about 5 packets) Copa behaves normally for roughly 20 seconds,
then its window runs away from 48 to about 380 packets and it retransmits 47% of its
bytes over the run. This happened in all 3 seeds.

**Cause.** Copa's steady-state cycle swings the queue between 0 and about 5 packets, and
this buffer is just smaller than that. Once the queue stops emptying, Copa's
minimum-RTT estimate, which only remembers 10 seconds, forgets the true path delay. The
bottom-left panel shows the estimate climbing from 51.1 to 56.0 ms, the 5 ms a full
buffer adds. From then on Copa measures a queueing delay near zero while the buffer is
full, so it always increases, and it has no loss response to stop it. On a normal buffer
the estimate stays at 51.1 ms.

The same weakness shows in quiche's generic suite: on its policed 200 kbit/s link with a
one-packet buffer Copa retransmitted 91% of its bytes. The suite checks only transfer
time, so that scenario passes.

The Copa authors' project page (web.mit.edu/copa) reports the same symptom for the
implementation Facebook tested (high retransmission rates on very short buffers) and says
reacting to loss fixes it.

### 6.2 The loss guard (my extension, not in the paper, off by default)

After a round trip in which more than 10% of bytes were lost, halve the window, then
ignore losses for one round trip because those packets were sent before the cut.

![Loss guard](experiments/figures/fig8_loss_guard.png)

| | Copa | Copa + loss guard |
|---|---|---|
| Shallow buffer: retransmitted | 47.4% | 2.0% |
| Shallow buffer: utilisation | 97.4% | 89.8% |
| 5% random loss: throughput | 9.64 Mbit/s | 8.26 Mbit/s |
| 1% random loss: throughput | 9.72 Mbit/s | 9.72 Mbit/s |

The guard also heals the cause: halving the window drains the queue, so the minimum-RTT
estimate recovers. Its cost is 8 points of utilisation on the shallow buffer and some of
Copa's immunity to heavy random loss, because at 5% loss a single round trip sometimes
exceeds the 10% threshold by chance. That trade is why it is left off by default.

### 6.3 Competitive mode misfires

![Mode misfire](experiments/figures/fig9_mode_misfire.png)

With two Copa flows and no other traffic, each flow spent about 53% of the 20–60 s period
in competitive mode, and the mean queue was 51 ms against 7 ms with competitive mode off.

**Cause.** The paper's test for "no competitor" is a nearly empty queue (queueing delay
below 10% of its recent range) at least once in five round trips. Copa's own cycle is
also about five round trips long, so the test has little margin. With two flows a dip
is sometimes missed, one flow raises 1/δ, the queue grows, and the other flow no longer
sees an empty queue and follows.

The paper says such errors correct themselves. Here the correction is incomplete: once
the queue has stood for more than 10 seconds, both flows' minimum-RTT estimates absorb
it. In all 3 seeds both flows ended the run in default mode with an estimate of 78.9 ms
on a 51.1 ms path, holding about 33 ms of standing queue that neither can see.

The same misfire explains Copa's delay on the varying link.

## 7. The one change from the paper: velocity reset on reversal

The paper's rule: once per window of packets, compare the congestion window with its
value at the start of that window; if it moved the same way as last time, double the
velocity, otherwise reset it to 1; start doubling only after three round trips in one
direction.

I implemented that first. The sender now adds one rule from Facebook's mvfst: reset the
velocity to 1 on the first ACK that moves the window against the current direction.

![Velocity](experiments/figures/fig11_velocity_reset.png)

| | Paper's velocity rule | With the reset (current) |
|---|---|---|
| One flow, 1 BDP buffer: mean queue | 8.7 ms | 3.0 ms |
| One flow, 8 BDP buffer: mean queue | 159.5 ms | 3.0 ms |
| Lone flow's time in competitive mode, 1 BDP / 8 BDP | 42% / 70% | 0% / 0% |
| Varying link: utilisation | 78.2% | 97.1% |
| Unit-test link (4 Mbit/s, 104 ms): utilisation | 69% | 97.5% |
| quiche generic scenarios | 7 of 8; `SimpleWiredNetworkTransfer` failed 30 of 30 runs | 8 of 8 in 30 of 30 runs |
| Two flows: mean queue | 52.2 ms | 51.2 ms |
| One flow, 0.1 BDP buffer: retransmitted | 4.3% | 47.4% |
| Share against Cubic, 8 BDP buffer | 43.3% | 14.4% |

**What went wrong with the paper's rule.** The direction is looked at once per round
trip, so a velocity that doubled on the way up is still in force for up to two round
trips after the window has passed its target. On the unit-test link, where 40 packets
fill the path, the window climbed from 15 packets, the velocity reached 16 as it neared
40, the window overshot to about 65, fell at the same velocity back to 15, and repeated
about every 10 round trips.

**How that triggered competitive mode.** A brief false alarm from the marginal test of
section 6.3 raises 1/δ to 3–5, which lengthens one climb to four round trips, which
starts the velocity doubling. The overshoot keeps the queue from emptying, so 1/δ keeps
rising by one per round trip. With the velocity pinned to 1 as a probe, a lone flow never
entered competitive mode, which is what points at the velocity rather than the mode test.

**What the reset costs.** The last two rows. The paper's rule floods a shallow buffer far
less and takes a larger share from Cubic on a deep buffer. I did not trace either; my
reading is that its large window swings empty the queue often enough to keep the
minimum-RTT estimate honest, and keep it in competitive mode more of the time.

**The authors' public code** (genericCC) does not use the paper's rule either: it takes
the direction from a majority of the per-ACK moves over the last round trip and has no
three-round-trip wait. I did not run their rule.

The paper's rule is no longer in the source. Its results are in
`experiments/summary_paper_velocity_rule.csv` (rows named `copa`; the rows named
`copareset` there are identical to today's `copa`), and `experiments/paper_rule/` holds
the one run drawn in the figure above.

## Verdict by scenario

| Scenario | Best | Copa's position |
|---|---|---|
| One flow, normal or deep buffer | Copa | Lowest delay at full utilisation |
| One flow, 5-packet buffer | Cubic, BBRv2, BBRv3 | Worst (47% retransmitted) unless the loss guard is on |
| Two flows, same algorithm | Copa, default mode only | Even split; full Copa adds 44 ms of queue |
| Against BBR or Cubic | The incumbent | 25–44% vs BBR with competitive mode; starved without it |
| Random loss | Copa | Unaffected up to 5% |
| Varying capacity | Copa and Cubic on utilisation, Copa (default mode only) on delay | Full Copa is hurt by mode misfires |

## How the implementation relates to the paper

**As the paper's section 2 states:** the target rate 1/(δ·d_q); RTTstanding as the exact
minimum over srtt/2; RTTmin as the exact minimum over 10 s; the window step of v/(δ·cwnd)
per acked packet, applied before the velocity update; the once-per-window velocity rule
with its three-round-trip wait; slow start that doubles per round trip until the rate
passes the target; pacing at twice the window rate; δ = 0.5 in default mode; the mode
test (queueing delay strictly below 10% of RTTmax − RTTmin, RTTmax over four round trips,
checked on every ACK, competitive after five round trips without it) and the reset of δ
on return to default mode.

**Changed from the paper:** the velocity reset on reversal (section 7).

**From the authors' code where the paper is silent:** 1/δ rises by 1 per round trip and
halves once per round trip with loss; a minimum window of 2 packets; the velocity is
halved whenever it exceeds δ·cwnd, which stops the window more than doubling in a round
trip.

**My own choices:**

- The window falls to the minimum on a retransmission timeout. The paper does not say.
- A window of packets is delimited the way quiche's BBR counts round trips: it ends when
  a packet sent after it began is acked. The window value at that boundary stands in for
  "the window when the latest acked packet was sent".
- Steps are scaled by bytes acked, and "one packet" in the formulas is 1460 bytes while
  the simulator's packets are 1350.
- No handling of application-limited periods, and cached network parameters are ignored.

**In the authors' code but not used here** because the paper does not describe them: the
majority-vote velocity rule, a four-round-trip window for the mode test, and an optional
×0.7 window cut on loss.

An earlier version of this sender had more departures (mode evaluated once per round
trip, quiche's approximate windowed filter, a per-ACK cap, a 4-packet minimum window).
Its results are in `experiments/summary_before_paper_rewrite.csv`. It matched the current
sender on single-flow delay and held 20.6 ms of queue between two flows where the current
one holds 51 ms; I did not isolate which of those departures made that difference.

## Limits

- **Simulation only**, one topology: 10 Mbit/s, 50 ms, no jitter, no ACK aggregation,
  every flow with the same round-trip time. The mode misfires and the velocity overshoot
  depend on timing; real paths with jitter may behave better or worse.
- **Short runs**: 60 seconds and 3 seeds. Copa and Cubic are deterministic here, so their
  seeds are identical runs.
- **BBR at quiche's defaults**, with no connection options. Google runs BBR with options
  I did not enable, so "BBR" here is not necessarily what serves production traffic.
- **The loss guard's 10% threshold is not tuned.** I picked it once and did not sweep it.
- **Section 7's left-hand column cannot be re-run from the tree**, because the paper's
  velocity rule was replaced. The saved CSVs are the record.
- **Not run**: the full quiche test suite, only the five test targets nearest the change.

## Reproduce

From `quiche/` (Bazel via Bazelisk; the one macOS toolchain line in `.bazelrc` is needed
with Xcode 27):

```bash
bazel build -c opt //quiche:copa_sender_test //quiche:copa_experiment_test //quiche:send_algorithm_test
```

```bash
COPA_EXPERIMENT_DIR=$PWD/../experiments/data ./bazel-bin/quiche/copa_experiment_test
```

Then from `experiments/` (`summary.csv` has every number in sections 1 to 6):

```bash
python3 summarize.py > /dev/null && .venv/bin/python plot.py
```
