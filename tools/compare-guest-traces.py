"""Report the first semantic divergence between two GCTR1BE guest-call traces."""
from __future__ import annotations

import argparse
from dataclasses import dataclass
from pathlib import Path
import struct

HEADER = b"GCTR1BE\n"
RECORD = struct.Struct(">QIIII")


@dataclass(frozen=True)
class Entry:
    sequence: int
    pc: int
    lr: int
    r1: int
    nonvolatile_hash: int


def load(path: Path) -> list[Entry]:
    data = path.read_bytes()
    if not data.startswith(HEADER):
        raise SystemExit(f"{path}: missing {HEADER!r} header")
    body = data[len(HEADER):]
    if len(body) % RECORD.size:
        raise SystemExit(f"{path}: truncated record ({len(body)} bytes)")
    return [Entry(*values) for values in RECORD.iter_unpack(body)]


def describe(label: str, index: int, entries: list[Entry]) -> None:
    lo = max(0, index - 4)
    hi = min(len(entries), index + 5)
    print(f"{label}: records={len(entries)} context=[{lo},{hi})")
    for pos in range(lo, hi):
        item = entries[pos]
        marker = ">" if pos == index else " "
        print(f"{marker} {pos:8d} pc={item.pc:08X} lr={item.lr:08X} "
              f"r1={item.r1:08X} nv={item.nonvolatile_hash:08X}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("reference", type=Path, help="desktop/PC reference trace")
    parser.add_argument("candidate", type=Path, help="Wii U/Cemu trace")
    args = parser.parse_args()
    reference = load(args.reference)
    candidate = load(args.candidate)
    shared = min(len(reference), len(candidate))
    mismatch = next((i for i in range(shared)
                     if reference[i].pc != candidate[i].pc
                     or reference[i].lr != candidate[i].lr
                     or reference[i].r1 != candidate[i].r1
                     or reference[i].nonvolatile_hash != candidate[i].nonvolatile_hash), None)
    if mismatch is None:
        if len(reference) == len(candidate):
            print(f"MATCH: {shared} records")
            return 0
        print(f"PREFIX MATCH: {shared} records; reference={len(reference)} candidate={len(candidate)}")
        return 2
    print(f"FIRST DIVERGENCE: record {mismatch}")
    describe("REFERENCE", mismatch, reference)
    describe("CANDIDATE", mismatch, candidate)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())

