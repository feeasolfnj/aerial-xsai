#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Rebuild only the RFsim UE warm-up in a new output directory."""
import argparse
import shlex
import subprocess
from pathlib import Path


def build_ue(build, source, out):
    out.mkdir()
    short_source = out / source.name
    original = source.read_text()
    warmup = "    for (int i = 0; i < 50; i++)\n      readFrame(UE, &tmp, duration_rx_to_tx, true);"
    if original.count(warmup) != 1:
        raise ValueError("Cannot find the expected OAI RF warm-up block")
    short_source.write_text(original.replace(
        warmup, "    const int warmup_reads = IS_SOFTMODEM_RFSIM ? 1 : 50;\n"
                "    for (int i = 0; i < warmup_reads; i++)\n"
                "      readFrame(UE, &tmp, duration_rx_to_tx, true);"))

    commands = subprocess.check_output(["ninja", "-t", "commands", "nr-uesoftmodem"],
                                       cwd=build, text=True).splitlines()
    compile_cmd = shlex.split(next(command for command in commands if command.endswith(" -c " + str(source))))
    old_object = compile_cmd[compile_cmd.index("-o") + 1]
    new_object = out / "nr-ue.o"
    for option, replacement in (("-MF", out / "nr-ue.d"), ("-MT", new_object),
                                ("-o", new_object), ("-c", short_source)):
        compile_cmd[compile_cmd.index(option) + 1] = str(replacement)
    compile_cmd.extend(("-iquote", str(source.parent)))
    subprocess.run(compile_cmd, cwd=build, check=True)

    link = shlex.split(next(command for command in commands if " -o nr-uesoftmodem " in command))
    if link[:2] != [":", "&&"] or link[-2:] != ["&&", ":"]:
        raise ValueError("Unexpected OAI Ninja link command")
    link = link[2:-2]
    link[link.index(old_object)] = str(new_object)
    binary = out / "nr-uesoftmodem"
    link[link.index("-o") + 1] = str(binary)
    subprocess.run(link, cwd=build, check=True)
    print(binary)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("nr_ue_source", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    build_ue(args.build.resolve(), args.nr_ue_source.resolve(), args.out.resolve())
