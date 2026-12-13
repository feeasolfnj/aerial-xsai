#!/usr/bin/env python3
"""Run the eight Aerial-Vortex-aligned CPU benchmarks on x86, QEMU or gem5."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import csv
from datetime import datetime
import os
from pathlib import Path
import re
import shlex
import shutil
from statistics import median
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "benchmarks"
CASES = {
    "encoding": "50 RB / MCS9 / BG1 Z224 / 2 CB / 9480 payload bits / 14400 output bits",
    "decoder50": "50 RB / MCS14 / BG1 Z384 / 2 CB / 30000 LLR / BPSK AWGN 20 dB / RV0 / max 5 iterations",
    "estimation": "50 RB / 13 symbols / 3 DMRS / 1Rx 1L / LS and WFreq4",
    "symbol": "50 RB of 106 / 13 symbols / 3 DMRS / 1Rx 1L / 16-QAM / 6900 RE / 27600 LLR",
    "measurement": "OAI-compatible / 50 RB of 106 / FFT2048 / 13 symbols / 1Rx 1L / first DMRS",
    "llr": "OAI-compatible / 600 RE / 16-QAM / INT16 / 608 padded input / 2400 LLR",
    "dft": "OAI-compatible / 2048 point / Q15 / scale=1",
    "idft": "OAI-compatible / 2048 point / Q15 / scale=1",
}
STAGES = (
    ("decoder", "decoder", "decode_args_t", "DEC_STAGE", (0, 1, 2, 3), ("-DDEC_PARALLEL_CRC=1",)),
    ("estimation", "front", "frontend_args_t", "FRONT_STAGE", (0, 4, 5, 6), ()),
    ("symbol", "symbol", "symbol_args_t", "SYMBOL_STAGE", (0, 1, 2, 3, 4), ()),
    ("measurement", "measurement", "MeasureArg", "STAGE", (0, 1, 2, 3), ()),
    ("q15", "q15", "FftArg", "STAGE", (0, 1, 2), ()),
)
BENCH_LINE = re.compile(r"^BENCH name=(\w+) cycles=(\d+) instructions=(\d+)$", re.MULTILINE)


def build(work, native, profile_repo=None):
    build_dir = work / ("x86" if native else "rv64")
    build_dir.mkdir()
    cc, cxx = ("gcc", "g++") if native else ("riscv64-linux-gnu-gcc", "riscv64-linux-gnu-g++")
    arch = [] if native else ["-march=rv64gc", "-mabi=lp64d"]
    flags = [*arch, "-O3", "-fno-strict-aliasing", "-ffp-contract=off"]
    shouts = []

    def command(args):
        args = list(map(str, args))
        shouts.append(shlex.join(args))
        subprocess.run(args, check=True)

    objects = [build_dir / "encoder.o"]
    command([cc, *flags, "-std=c11", "-c", ROOT / "encoder.c", "-o", objects[0]])
    for directory, prefix, arg, macro, numbers, extra in STAGES:
        for number in numbers:
            obj = build_dir / f"{prefix}-{number}.o"
            defines = [f"-DAERIAL_STAGE_ARG={arg}", f"-DAERIAL_STAGE_PREFIX={prefix}_stage_",
                       f"-DSTAGE={number}", *extra]
            if macro != "STAGE":
                defines.append(f"-D{macro}={number}")
            command([cxx, *flags, "-std=c++20", *defines, "-I", ROOT / "notebook",
                     "-I", SOURCE / "kernels" / directory, "-c", ROOT / "notebook/stage.cpp", "-o", obj])
            objects.append(obj)
    if profile_repo is not None:
        marker = build_dir / "m5_exit.o"
        command([cc, *arch, "-I", profile_repo / "include", "-c", SOURCE / "m5_exit.S", "-o", marker])
        objects.append(marker)
        flags.append("-DAERIAL_GEM5_PROFILE")
    executable = build_dir / "aerial-xsai-bench"
    command([cxx, *flags, "-std=c++20", *([] if native else ["-static"]),
             SOURCE / "aligned.cpp", SOURCE / "kernels/llr.cpp", ROOT / "phy_serial.cpp",
             *objects, "-o", executable])
    (build_dir / "build.log").write_text("\n".join(shouts) + "\n")
    return executable


def run_case(module, trial, args, out, program, fixture_dir):
    task_dir = out / module / f"trial-{trial + 1}"
    task_dir.mkdir(parents=True)
    backend = args.backend
    if backend == "gem5":
        config = SOURCE / "se-stages.py" if args.profile else "configs/example/se.py"
        command = [args.gem5, "--listener-mode=off", f"--outdir={task_dir}", config,
                   "-c", program, f"--options={module} {fixture_dir}", "--output=program.out",
                   "--num-cpus=1", "--mem-type=SimpleMemory", "--mem-size=512MB",
                   "--no-pf", "--no-l3cache", "--warmup-insts-no-switch=0"]
        if args.profile:
            for setting in ("enableTea=True", "enableDip=True", "teaSamplePeriod=1", "dipSamplePeriod=1"):
                command.extend(["--param", f"system.cpu[0].{setting}"])
        cwd = args.sim_repo
        console = task_dir / "sim.log"
    else:
        command = [*(["qemu-riscv64"] if backend == "qemu" else []), program, module, fixture_dir]
        cwd = ROOT
        console = task_dir / "program.out"
    command = list(map(str, command))
    (task_dir / "command.txt").write_text(f"cd {shlex.quote(str(cwd))}\n{shlex.join(command)}\n")
    try:
        with console.open("w") as log:
            run = subprocess.run(command, cwd=cwd, stdout=log, stderr=subprocess.STDOUT, timeout=args.timeout)
    except subprocess.TimeoutExpired as error:
        (task_dir / "exit_code.txt").write_text("timeout\n")
        raise RuntimeError(f"{module} exceeded {args.timeout}s. See {console}") from error
    (task_dir / "exit_code.txt").write_text(str(run.returncode) + "\n")
    guest_output = task_dir / "program.out"
    if run.returncode or not guest_output.is_file():
        raise RuntimeError(f"{module} failed. See {console}")
    stdout = guest_output.read_text()
    match = BENCH_LINE.search(stdout)
    if not match or match[1] != module or "PASSED" not in stdout.splitlines():
        raise RuntimeError(f"{module} did not pass correctness checks. See {guest_output}")
    if backend == "gem5" and (
        "exiting with last active thread context" not in console.read_text()
        or not int(match[2]) or not int(match[3])
    ):
        raise RuntimeError(f"{module} has an incomplete gem5 run or unavailable counters. See {console}")
    detail = f", {match[2]} cycles, {match[3]} instructions" if backend == "gem5" else ""
    print(f"{module} trial={trial+1}: PASS{detail}", flush=True)
    return int(match[2]), int(match[3])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cases", nargs="*", metavar="MODULE",
                        help=f"all (default) or one or more of: {', '.join(CASES)}")
    parser.add_argument("--backend", choices=("gem5", "qemu", "native"), default="gem5")
    parser.add_argument("--profile", action="store_true",
                        help="collect per-stage gem5-XSAI Top-down, TEA, DIP, cache and stall metrics")
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--repeat", type=int, default=1)
    parser.add_argument("--timeout", type=int, default=1800,
                        help="host timeout per simulation in seconds (default: 1800)")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if args.profile and args.backend != "gem5":
        parser.error("--profile requires --backend gem5")
    if args.backend == "gem5":
        args.sim_repo = Path(os.environ.get("AERIAL_GEM5_REPO", Path.home() / "gem5-xsai/source")).resolve()
        default_gem5 = args.sim_repo / "build/RISCV_MATRIX/gem5.opt"
        args.gem5 = Path(os.environ.get("AERIAL_GEM5_BINARY", default_gem5)).resolve()
        if not args.gem5.is_file() or not (args.sim_repo / "configs/example/se.py").is_file():
            parser.error("Check AERIAL_GEM5_REPO and AERIAL_GEM5_BINARY (built gem5-XSAI required)")
    if min(args.jobs, args.repeat, args.timeout) < 1:
        parser.error("--jobs, --repeat and --timeout must be positive")
    unknown = set(args.cases) - set(CASES) - {"all"}
    if unknown:
        parser.error(f"Unknown module: {', '.join(sorted(unknown))}")
    if args.cases and "all" in args.cases and args.cases != ["all"]:
        parser.error("Provide all or a list of module names")
    selected = list(CASES) if not args.cases or args.cases == ["all"] else list(dict.fromkeys(args.cases))

    base = Path(os.environ.get("AERIAL_XSAI_WORK", Path.home() / ".cache/aerial-xsai")).resolve()
    base.mkdir(parents=True, exist_ok=True)
    out = (args.output or base / f"aligned-{args.backend}-{datetime.now():%Y%m%d-%H%M%S}").resolve()
    if args.backend == "gem5" and any(c.isspace() for c in str(base)):
        parser.error("Use an AERIAL_XSAI_WORK path without spaces for gem5 SE")
    out.mkdir(parents=True, exist_ok=False)
    print(f"Results: {out}", flush=True)
    with tempfile.TemporaryDirectory(prefix="aligned-build-", dir=base) as temp:
        work = Path(temp)
        subprocess.run(["bash", ROOT / "scripts/setup.sh"], env={**os.environ, "AERIAL_XSAI_WORK": str(work)},
                       check=True)
        program = build(work, args.backend == "native", args.sim_repo if args.profile else None)
        if args.profile:
            shutil.copy2(program, out / "profile.elf")
        (out / "build.log").write_text((program.parent / "build.log").read_text())
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            jobs = {case: [pool.submit(run_case, case, trial, args, out, program, work / "fixtures")
                           for trial in range(args.repeat)] for case in selected}
            results = {case: [job.result() for job in group] for case, group in jobs.items()}
    if args.profile:
        from collect_profile import collect
        collect(out)
    with (out / "results.csv").open("w", newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(("module", "test_conditions", "backend", "trials", "cycles", "retired_instructions",
                         "ipc", "status"))
        for case, samples in results.items():
            cycles = median(sample[0] for sample in samples)
            instret = median(sample[1] for sample in samples)
            # QEMU's architectural counters serve preflight only, and x86 has no RISC-V CSRs.
            writer.writerow((case, CASES[case], args.backend, len(samples),
                             cycles if args.backend == "gem5" else "",
                             instret if args.backend == "gem5" else "",
                             f"{instret/cycles:.6f}" if args.backend == "gem5" else "", "PASS"))
    print(f"Validated results: {out / 'results.csv'}")


if __name__ == "__main__":
    main()
