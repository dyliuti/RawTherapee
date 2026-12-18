"""Each sample is a fresh process; the OS page cache is not dropped."""

import argparse
import csv
import math
import os
from pathlib import Path
import re
from statistics import median
import subprocess
import tempfile


def sample(probe, raw, resources, scale, log, verify=False):
    log.write_text("")
    env = dict(os.environ, RAWENGINE_PERF="1", RAWENGINE_PERF_LOG=str(log))
    cmd = [str(probe), str(raw), str(resources), scale]
    result = subprocess.run(cmd + (["--verify"] if verify else []), env=env,
                            check=True, stdout=subprocess.PIPE, text=True)
    cold, = (line for line in result.stdout.splitlines() if line.startswith("COLD "))
    row = dict(item.split("=", 1) for item in cold.split()[1:])
    stages = {}
    for stage, cost in re.findall(r" stage=(\S+) cost_ms=(\S+)", log.read_text()):
        stages[stage] = stages.get(stage, 0.0) + float(cost)
    if not {"load", "preprocess", "demosaic", "session_open", "session_pack_rgb"} <= stages.keys():
        raise RuntimeError("missing RAW open trace stages; rebuild the standalone probe")
    groups = {
        "file_map": ["raw_file_open"],
        "identify": ["raw_identify"],
        "unpack": ["raw_unpack", "raw_unpack_dcraw"],
        "raw2image": ["raw_to_image"],
        "plane_pack": ["raw_pack_planes"],
        "metadata": ["raw_metadata"],
        "lock_wait": ["libraw_lock_wait", "session_lock_wait"],
        "rules_geometry": ["rules", "session_geometry_setup"],
        "prepare": ["preprocess"],
        "demosaic": ["demosaic"],
        "get_image": ["get_image"],
        "color": ["color_convert"],
        "resize": ["stage_early_resize"],
        "rgb_pack": ["session_pack_rgb"],
    }
    row.update({k: sum(stages.get(s, 0.0) for s in v) for k, v in groups.items()})
    row["other_open"] = float(row["open_ms"]) - sum(row[k] for k in groups)
    row["load"] = stages["load"]  # inclusive; do not add to the breakdown
    if verify:
        line, = (s for s in result.stdout.splitlines() if s.startswith("VERIFY "))
        # Finish/white may emit extra trace lines. Use only the verification output here.
        return line
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("probe", type=Path)
    parser.add_argument("resources", type=Path)
    parser.add_argument("raw", type=Path, nargs="+")
    parser.add_argument("--scales", nargs="+", default=["4k", "3k", "2k"],
                        choices=["4k", "3k", "2k", "full"])
    parser.add_argument("--rounds", type=int, default=5)
    parser.add_argument("--baseline", type=Path, help="compare identical inputs against this probe")
    parser.add_argument("--verify", action="store_true", help="compare full image fingerprints")
    parser.add_argument("--csv", type=Path)
    args = parser.parse_args()
    if args.rounds < 1 or (args.verify and not args.baseline):
        parser.error("rounds must be positive; --verify requires --baseline")
    probes = {"current": args.probe.resolve()}
    if args.baseline:
        probes["baseline"] = args.baseline.resolve()
    cases = [(raw, scale) for raw in args.raw for scale in args.scales]
    rows = []
    with tempfile.TemporaryDirectory(prefix="rte_cold_open_") as folder:
        log = Path(folder) / "trace"
        for run in range(args.rounds):
            # Rotate case order and reverse A/B to reduce order and memory pressure bias.
            offset = run % len(cases)
            for raw, scale in cases[offset:] + cases[:offset]:
                variants = list(probes) if run % 2 == 0 else list(reversed(probes))
                for variant in variants:
                    row = sample(probes[variant], raw, args.resources, scale, log)
                    rows.append(dict(raw=str(raw), requested=scale, variant=variant, run=run + 1, **row))
        if args.verify:
            for raw, scale in cases:
                before = sample(probes["baseline"], raw, args.resources, scale, log, verify=True)
                after = sample(probes["current"], raw, args.resources, scale, log, verify=True)
                if before != after:
                    raise RuntimeError(f"{raw} {scale}: {before} != {after}")
                print(f"PARITY {raw.name} {scale} {after}")
    if args.csv:
        with args.csv.open("w", newline="") as f:
            writer = csv.DictWriter(f, fieldnames=rows[0].keys())
            writer.writeheader()
            writer.writerows(rows)
    for raw, scale in cases:
        for variant in probes:
            selected = [r for r in rows if r["raw"] == str(raw) and r["requested"] == scale
                        and r["variant"] == variant]
            metrics = list(selected[0])[4:]
            print(f"{raw.name} {scale} {variant} {selected[0]['native']} -> {selected[0]['retained']}")
            parts = []
            for k in (k for k in metrics if k not in ("native", "retained", "scale")):
                values = sorted(float(r[k]) for r in selected)
                parts.append(f"{k}={median(values):.1f}/{values[math.ceil(.95 * len(values)) - 1]:.1f}")
            print("P50/P95 ms: " + " ".join(parts))


if __name__ == "__main__":
    main()
