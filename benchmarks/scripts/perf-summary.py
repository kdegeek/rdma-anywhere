#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
"""perf-summary.py - medians over rounds of rdmany_perf outputs.

    python3 -I perf-summary.py <rdmany_perf output>...

Reads the "R lat size=..." and "R bw size=..." lines that rdmany_perf prints (the
measuring end prints the latency lines; the sending end prints the rate the receiver
saw) and prints, per test and size,
the number of rounds, the median of the rounds' p50 (latency, in microseconds; p99 too)
or of their MBps (throughput), and the lowest and highest. A line with errors is
reported and left out.
"""
import re
import statistics
import sys

LINE = re.compile(r"^R (lat|bw) size=(\d+)\b(.*)$")


def field(rest, name):
    m = re.search(r"\b" + re.escape(name) + r"=([0-9.]+)", rest)
    return float(m.group(1)) if m else None


def main(paths):
    if not paths:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    lat = {}
    bw = {}
    bad = 0
    for path in paths:
        try:
            with open(path, encoding="utf-8", errors="replace") as f:
                lines = f.readlines()
        except OSError as e:
            print(f"{path}: {e}", file=sys.stderr)
            return 1
        for line in lines:
            m = LINE.match(line.strip())
            if not m:
                continue
            test, size, rest = m.group(1), int(m.group(2)), m.group(3)
            errors = (field(rest, "errors") or 0) + (field(rest, "peer_errors") or 0)
            if errors:
                print(f"{path}: {test} size {size}: {int(errors)} errors: left out", file=sys.stderr)
                bad += 1
                continue
            if test == "lat":
                p50, p99 = field(rest, "p50"), field(rest, "p99")
                if p50 is not None:
                    lat.setdefault(size, []).append((p50, p99))
            else:
                rate = field(rest, "MBps")
                if rate is not None:
                    bw.setdefault(size, []).append(rate)
    for size in sorted(lat):
        p50s = [a for a, _ in lat[size]]
        p99s = [b for _, b in lat[size] if b is not None]
        line = (f"lat size {size:>8}: rounds {len(p50s)}, one way p50 median {statistics.median(p50s) / 1000:.2f} us"
                f" [{min(p50s) / 1000:.2f} .. {max(p50s) / 1000:.2f}]")
        if p99s:
            line += f", p99 median {statistics.median(p99s) / 1000:.2f} us"
        print(line)
    for size in sorted(bw):
        r = bw[size]
        print(f"bw  size {size:>8}: rounds {len(r)}, MB/s at the receiver median {statistics.median(r):.0f}"
              f" [{min(r):.0f} .. {max(r):.0f}]")
    if not lat and not bw:
        print("no R lat or R bw line found (the latency lines are in the measuring end's output, the rate in "
              "the sending end's)", file=sys.stderr)
        return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
