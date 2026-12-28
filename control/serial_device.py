# SPDX-License-Identifier: Apache-2.0
from contextlib import contextmanager
import ctypes as C
import os
from pathlib import Path
import struct

import numpy as np


ROOT = Path(os.environ["AERIAL_XSAI_CONTROL_ROOT"])
ASSETS = ROOT / "assets"


class Arg(C.Structure):
    _fields_ = [("p", C.c_uint64 * 8), ("v", C.c_uint32 * 16), ("f", C.c_float * 4)]


class Buffer:
    def __init__(self, device, shape, dtype, data):
        self.device = device
        self.identifier = device.next_id
        device.next_id += 1
        self.host = np.zeros(shape, dtype)
        if data is not None:
            self.host[...] = data
        device.record(1, self.identifier, self.host.nbytes)
        if data is not None and device.trace:
            device.record(2, self.identifier)
            device.trace.write(self.host.tobytes())

    def read(self):
        if self.device.trace:
            dtype = self.host.dtype
            kind = 2 if dtype.names == ("mean", "peak", "loc") else 1 if dtype.kind in "fc" else 0
            self.device.record(4, self.identifier, kind)
            self.device.trace.write(self.host.tobytes())
        return self.host

    def close(self):
        self.device.record(5, self.identifier)


class Device:
    def __init__(self):
        self.lib = C.CDLL(str(ROOT / "libcontrol_xsai.so"))
        self.run = self.lib.xsai_control_launch
        self.run.argtypes = [C.c_uint, C.POINTER(Arg), C.c_uint, C.c_uint]
        self.run.restype = C.c_int
        self.cores = self.warps = self.threads = self.nt = 1
        self.next_id = 1
        self.trace = None
        if os.environ.get("AERIAL_XSAI_CONTROL_TRACE"):
            self.trace = Path(os.environ["AERIAL_XSAI_CONTROL_TRACE"]).open("wb")
            self.trace.write(b"XSAICTL1")

    def record(self, *words):
        if self.trace:
            self.trace.write(struct.pack(f"<{len(words)}I", *words))

    def close(self):
        if self.trace:
            self.record(0)
            self.trace.close()
            self.trace = None

    @contextmanager
    def buffers(self):
        owned = []

        def create(shape, dtype, data=None):
            buffer = Buffer(self, shape, dtype, data)
            owned.append(buffer)
            return buffer

        try:
            yield create
        finally:
            for buffer in reversed(owned):
                buffer.close()

    def launch(self, stage, buffers, v=(), f=(), work=None, blocks=None, lmem=0):
        args = Arg()
        args.p[:len(buffers)] = [b.host.ctypes.data for b in buffers]
        args.v[:len(v)] = v
        args.f[:len(f)] = f
        work_items = blocks if blocks is not None else work
        if self.trace:
            self.record(3, stage, work_items, lmem, len(buffers), *(b.identifier for b in buffers), *args.v)
            self.trace.write(struct.pack("<4f", *args.f))
        if self.run(stage, C.byref(args), work_items, lmem):
            raise RuntimeError(f"Cannot dispatch control stage {stage}")
        return 0
