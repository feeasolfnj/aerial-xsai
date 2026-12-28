"""Select complete independent cases covering every stage in a control trace."""
from pathlib import Path
import struct
import sys


def select(source, destination):
    raw = source.read_bytes()
    if raw[:8] != b"XSAICTL1":
        raise ValueError("unknown control trace format")
    offset = start = 8
    buffers = {}
    stages = set()
    covered = set()
    selected = []

    def word():
        nonlocal offset
        value, = struct.unpack_from("<I", raw, offset)
        offset += 4
        return value

    while action := word():
        if action == 1:
            index = word()
            buffers[index] = word()
        elif action == 2:
            index = word()
            offset += buffers[index]
        elif action == 3:
            stages.add(word())
            word()  # Work items
            word()  # Local memory size
            count = word()
            offset += 4 * (count + 16 + 4)
        elif action == 4:
            index = word()
            word()  # Comparison type
            offset += buffers[index]
        elif action == 5:
            del buffers[word()]
            if not buffers:
                if stages - covered:
                    selected.append(raw[start:offset])
                    covered.update(stages)
                stages.clear()
                start = offset
        else:
            raise ValueError("unknown control operation")
    if buffers or offset != len(raw) or not selected:
        raise ValueError("incomplete control trace")
    destination.write_bytes(raw[:8] + b"".join(selected) + b"\0" * 4)
    print(f"{source.name} cases={len(selected)} stages={sorted(covered)}")


if __name__ == "__main__":
    select(*(Path(path) for path in sys.argv[1:]))
