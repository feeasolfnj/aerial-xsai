# SPDX-License-Identifier: Apache-2.0
"""Run the upstream SE configuration, handling paired m5_exit stage markers."""
from pathlib import Path
import runpy
import shutil
import sys

import m5


out = Path(m5.options.outdir)
real_simulate = m5.simulate
markers = 0
start = 0


def snapshot(number):
    m5.stats.dump()
    # gem5 appends a new block per dump, even after a stats reset.
    stats = (out / "stats.txt").read_text()
    begin = stats.rfind("---------- Begin Simulation Statistics")
    if begin < 0 or "---------- End Simulation Statistics" not in stats[begin:]:
        raise RuntimeError("Missing stage statistics block")
    stage = out / f"stage-{number:02}"
    stage.mkdir()
    (stage / "stats.txt").write_text(stats[begin:])
    for name in ("system.cpu.tea.csv", "system.cpu.dip.csv"):
        shutil.copyfile(out / name, stage / name)


def simulate(*args, **kwargs):
    global markers, start
    while True:
        event = real_simulate(*args, **kwargs)
        if event.getCause() != "m5_exit instruction encountered":
            return event
        markers += 1
        tick = m5.curTick()
        if markers % 2:
            start = tick
            m5.stats.reset()
        else:
            snapshot(markers // 2)
            print(f"PHY_ROI stage={markers // 2} start={start} end={tick}", flush=True)


m5.simulate = simulate
config = Path("configs/example/se.py").resolve()
sys.path.insert(0, str(config.parent.parent))
sys.path.insert(0, str(config.parent))
runpy.run_path(str(config), run_name="__m5_main__")
if not markers or markers % 2:
    raise RuntimeError(f"Unpaired stage markers: {markers}")
