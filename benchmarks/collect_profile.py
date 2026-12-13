# SPDX-License-Identifier: Apache-2.0
"""Reduce gem5-XSAI stage snapshots without averaging per-stage percentages."""
import argparse
from collections import Counter
import csv
import json
import math
from pathlib import Path
import re


STAGE = re.compile(r"^STAGE name=(\w+) cycles=(\d+) instructions=(\d+)$", re.MULTILINE)
TOPDOWN = {
    "retiring_pct": "baseRetiring", "frontend_pct": "frontendBound",
    "bad_spec_pct": "badSpecBound", "backend_pct": "backendBound",
    "core_pct": "coreBound", "memory_pct": "memoryBound",
}
STALLS = {
    "issue_queue_full_events": "IQFull", "iew_lsq_full_events": "LSQFull",
    "iew_dispatch_width_events": "DispBWFull", "iew_rob_walk_events": "ROBWalk",
    "iew_cache_miss_events": "CacheMiss", "iew_translation_events": "Translation",
}
L2 = re.compile(r"system\.l2_wrappers\.slices\d+\.inner_cache\.demand(Hits|Misses|Accesses)::total")


def read_counts(stage, cycles, instructions):
    cpu = {}
    l2 = Counter()
    for line in (stage / "stats.txt").read_text().splitlines():
        if line.startswith("system.cpu."):
            key, value, *_ = line.split()
            cpu[key.removeprefix("system.cpu.")] = float(value)
        elif line.startswith("system.l2_wrappers.slices"):
            key, value, *_ = line.split()
            if match := L2.fullmatch(key):
                l2[match[1]] += int(value)
    if "Accesses" not in l2 or l2["Hits"] + l2["Misses"] != l2["Accesses"]:
        raise ValueError(f"{stage}: missing or inconsistent L2 counters")
    roi = int(cpu["numCycles"])
    if cycles <= 0 or instructions <= 0 or roi <= 0 or abs(roi - cycles) > 128:
        raise ValueError(f"{stage}: invalid measurement boundaries ({cycles} vs {roi} cycles)")
    tea = int(cpu["tea.samples"])
    dip = int(cpu["dip.sampledSlots"])
    if not tea or sum(v for k, v in cpu.items() if k.startswith("tea.samplesByState::")) != tea:
        raise ValueError(f"{stage}: missing or inconsistent TEA samples")
    assigned = sum(v for k, v in cpu.items() if k.startswith("dip.slotsByState::"))
    if not dip or assigned + cpu["dip.pendingSlots"] != dip:
        raise ValueError(f"{stage}: missing or inconsistent DIP slots")
    events = {key: int(cpu["iew.stallEvents::" + event]) for key, event in STALLS.items()}
    if sum(events.values()) != cpu["iew.stallEvents::total"]:
        raise ValueError(f"{stage}: inconsistent IEW event counts")
    loads = int(cpu["lsq0.loadToUse::samples"])
    counts = Counter(
        cycles=cycles, instructions=instructions, roi_cycles=roi,
        roi_committed=int(cpu["committedInsts"]), loads=loads,
        load_cycles=cpu["lsq0.loadToUse::mean"] * loads if loads else 0,
        branches=int(cpu["branchPred.branchClassCounts::cond_branch"]),
        misses=int(cpu["branchPred.branchClassMisses::cond_branch"]),
        tea=tea, stalled=int(cpu["tea.samplesByState::Stalled"]),
        flushed=int(cpu["tea.samplesByState::Flushed"]),
        dip=dip, misspec=int(cpu["dip.slotsByState::Misspeculation"]),
        l2_hits=l2["Hits"], l2_accesses=l2["Accesses"], **events,
    )
    for cache in ("icache", "dcache"):
        counts[cache + "_hits"] = int(cpu[cache + ".demandHits::total"])
        counts[cache + "_accesses"] = int(cpu[cache + ".demandAccesses::total"])
    for label, name in TOPDOWN.items():
        counts[label] = cpu[name] * roi
    return counts


def metrics(c):
    def pct(key, denominator):
        return 100 * c[key] / c[denominator] if c[denominator] else None

    row = {
        "cycles": c["cycles"], "instructions": c["instructions"],
        "ipc": c["instructions"] / c["cycles"],
        "roi_cycles": c["roi_cycles"], "roi_ipc": c["roi_committed"] / c["roi_cycles"],
        **{key: pct(key, "roi_cycles") for key in TOPDOWN},
        "mispredicted_conditional_branches": c["misses"],
        "conditional_branch_miss_pct": pct("misses", "branches"),
        "icache_demand_hit_pct": pct("icache_hits", "icache_accesses"),
        "dcache_demand_hit_pct": pct("dcache_hits", "dcache_accesses"),
        "l2_demand_hit_pct": pct("l2_hits", "l2_accesses"),
        "l2_demand_accesses": c["l2_accesses"],
        "mean_load_cycles": c["load_cycles"] / c["loads"] if c["loads"] else None,
        "iew_stall_events": sum(c[key] for key in STALLS),
        **{key: c[key] for key in STALLS},
        "tea_stalled_pct": pct("stalled", "tea"),
        "tea_flushed_pct": pct("flushed", "tea"),
        "dip_misspeculation_pct": pct("misspec", "dip"),
    }
    if any(isinstance(value, float) and not math.isfinite(value) for value in row.values()):
        raise ValueError("Non-finite performance metric")
    return row


def profile(folder):
    case = folder.parent.name
    trial = int(folder.name.removeprefix("trial-"))
    guest = (folder / "program.out").read_text()
    if ("PASSED" not in guest.splitlines() or (folder / "exit_code.txt").read_text().strip() != "0"
            or "exiting with last active thread context" not in (folder / "sim.log").read_text()):
        raise ValueError(f"{folder}: guest or simulator did not finish successfully")
    stages = STAGE.findall(guest)
    expected = [folder / f"stage-{i+1:02}" for i in range(len(stages))]
    if not stages or sorted(folder.glob("stage-*")) != expected:
        raise ValueError(f"{folder}: missing or mismatched stage snapshots")
    total = Counter()
    details = []
    hotspots = Counter()
    identity = {"module": case, "trial": trial}
    for (name, cycles, instructions), stage in zip(stages, expected):
        counts = read_counts(stage, int(cycles), int(instructions))
        total.update(counts)  # Preserve negative Top-down residuals on short stages.
        details.append({**identity, "stage": name, **metrics(counts)})
        with (stage / "system.cpu.tea.csv").open(newline="") as file:
            for entry in csv.DictReader(file):
                mask = int(entry["psv"])
                if mask >= 0 and mask & 8 and entry["pc"]:
                    hotspots[entry["pc"]] += float(entry["sample_weight"])
    bench = f"BENCH name={case} cycles={total['cycles']} instructions={total['instructions']}"
    if bench not in guest.splitlines():
        raise ValueError(f"{folder}: stage counts differ from the benchmark totals")
    pcs = [{**identity, "pc": pc, "branch_recovery_weight": weight}
           for pc, weight in hotspots.most_common(6)]
    return {**identity, **metrics(total), "status": "PASS"}, details, pcs


def collect(out):
    folders = sorted(out.glob("*/trial-*"), key=lambda p: (p.parent.name, int(p.name[6:])))
    if not folders:
        raise ValueError(f"No benchmark trials under {out}")
    modules, stages, hotspots = [], [], []
    for folder in folders:
        summary, details, pcs = profile(folder)
        modules.append(summary)
        stages.extend(details)
        hotspots.extend(pcs)
    for name, rows in (("modules", modules), ("stages", stages), ("branch-hotspots", hotspots)):
        fields = list(rows[0]) if rows else ["module", "trial", "pc", "branch_recovery_weight"]
        with (out / f"{name}.csv").open("w", newline="", encoding="utf-8") as handle:
            writer = csv.DictWriter(handle, fieldnames=fields)
            writer.writeheader()
            writer.writerows(rows)
    (out / "profile.json").write_text(json.dumps(modules, indent=2, allow_nan=False) + "\n")
    print(f"Detailed metrics: {out / 'modules.csv'} ({len(modules)} trials, {len(stages)} stages)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="completed bench.py --profile output directory")
    collect(parser.parse_args().output)
