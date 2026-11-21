"""Run nordwind N times on a URL and report the minimum of each stage line.

Usage: bench.py <binary> <url> [reps]
Prints min/median for the `time:` line and the `cascade:` stats line.
"""
import re
import statistics
import subprocess
import sys

binary, url = sys.argv[1], sys.argv[2]
reps = int(sys.argv[3]) if len(sys.argv) > 3 else 3
env_prefix = ["env", "NW_DEBUG_TIME=1", "NW_DEBUG_CASCADE_STATS=1"]

stage_lines, stat_lines = [], []
for _ in range(reps):
    out = subprocess.run(env_prefix + [binary, url, "-w", "1280", "--vh", "900", "-o", "/tmp/bench.png"],
                         capture_output=True, text=True, timeout=600).stderr
    for line in out.splitlines():
        if line.startswith("time:"):
            stage_lines.append(line)
        elif line.startswith("cascade:"):
            stat_lines.append(line)

def parse(line):
    return {k: float(v) for k, v in re.findall(r"(parse\+css|cascade|layout|paint) (\d+)ms", line)}

if not stage_lines:
    print("no timings captured")
    sys.exit(1)
keys = ["parse+css", "cascade", "layout", "paint"]
vals = [parse(l) for l in stage_lines]
print("runs:", len(vals))
for k in keys:
    xs = [v.get(k, 0) for v in vals if k in v]
    if xs:
        print("  %-10s min %6.0f ms   median %6.0f ms" % (k, min(xs), statistics.median(xs)))
for line in stat_lines[:1]:
    print(" ", line)
