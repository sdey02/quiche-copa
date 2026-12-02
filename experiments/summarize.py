"""Reduces the per-run CSV files in data/ to one row per scenario and flow.

Usage: python3 summarize.py [data_dir]  ->  writes summary.csv next to this file.
Every figure is the mean over the seeds, measured from WARMUP_S to the end.
"""
import csv
import glob
import os
import re
import statistics
import sys
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
WARMUP_S = 20  # the second flow joins at 10 s; give it 10 s to settle


def rows(path):
    with open(path) as f:
        return list(csv.DictReader(f))


def percentile(values, p):
    values = sorted(values)
    return values[min(len(values) - 1, int(p / 100 * len(values)))]


def load_run(prefix):
    """Returns ({flow: {...}}, {queue stats}) for one scenario run."""
    flows = {}
    for r in rows(prefix + ".summary.csv"):
        sent = int(r["bytes_sent"])
        flows[int(r["flow"])] = {
            "cc": r["cc"],
            "start_s": int(r["start_s"]),
            "retransmit_pct": 100 * int(r["bytes_retransmitted"]) / sent if sent else 0,
            "throughput": [],
            "srtt": [],
        }
    for r in rows(prefix + ".flows.csv"):
        if float(r["time_s"]) > WARMUP_S:
            flows[int(r["flow"])]["throughput"].append(float(r["throughput_mbps"]))
            flows[int(r["flow"])]["srtt"].append(float(r["srtt_ms"]))
    queue = [r for r in rows(prefix + ".queue.csv") if float(r["time_s"]) > WARMUP_S]
    delays = [float(r["queue_delay_mean_ms"]) for r in queue]
    capacity = statistics.mean(float(r["capacity_mbps"]) for r in queue)
    for flow in flows.values():
        flow["throughput_mbps"] = statistics.mean(flow.pop("throughput"))
        flow["srtt_ms"] = statistics.mean(flow.pop("srtt"))
    total = sum(f["throughput_mbps"] for f in flows.values())
    squares = sum(f["throughput_mbps"] ** 2 for f in flows.values())
    return flows, {
        "queue_delay_mean_ms": statistics.mean(delays),
        "queue_delay_p95_ms": percentile(delays, 95),
        "utilization_pct": 100 * total / capacity,
        "jain": total ** 2 / (len(flows) * squares) if squares else 0,
    }


def summarize(data_dir):
    runs = defaultdict(list)  # scenario -> [(flows, queue stats) per seed]
    for path in sorted(glob.glob(os.path.join(data_dir, "*.summary.csv"))):
        prefix = path[: -len(".summary.csv")]
        scenario = re.sub(r"_seed\d+$", "", os.path.basename(prefix))
        runs[scenario].append(load_run(prefix))

    out = []
    for scenario, seeds in sorted(runs.items()):
        mean = lambda values: statistics.mean(values)
        for flow in sorted(seeds[0][0]):
            shares = [100 * s[0][flow]["throughput_mbps"] /
                      sum(f["throughput_mbps"] for f in s[0].values()) for s in seeds]
            out.append({
                "scenario": scenario,
                "flow": flow,
                "cc": seeds[0][0][flow]["cc"],
                "seeds": len(seeds),
                "throughput_mbps": round(mean([s[0][flow]["throughput_mbps"] for s in seeds]), 3),
                "share_pct": round(mean(shares), 1),
                "share_min_pct": round(min(shares), 1),
                "share_max_pct": round(max(shares), 1),
                "srtt_ms": round(mean([s[0][flow]["srtt_ms"] for s in seeds]), 1),
                "retransmit_pct": round(mean([s[0][flow]["retransmit_pct"] for s in seeds]), 2),
                "utilization_pct": round(mean([s[1]["utilization_pct"] for s in seeds]), 1),
                "queue_delay_mean_ms": round(mean([s[1]["queue_delay_mean_ms"] for s in seeds]), 2),
                "queue_delay_p95_ms": round(mean([s[1]["queue_delay_p95_ms"] for s in seeds]), 2),
                "jain": round(mean([s[1]["jain"] for s in seeds]), 3),
            })
    return out


if __name__ == "__main__":
    data_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "data")
    summary = summarize(data_dir)
    assert summary, "no runs found in " + data_dir
    with open(os.path.join(HERE, "summary.csv"), "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(summary[0]))
        writer.writeheader()
        writer.writerows(summary)
    for row in summary:
        print(",".join(str(v) for v in row.values()))
