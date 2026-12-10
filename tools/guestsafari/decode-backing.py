#!/usr/bin/env python3
"""Decode the firmware-specific, read-only WebKit backing probes (v1/v2).

Usage: decode-backing.py ikernel.log > backing.json
Registers are sampled BEFORE the listed instruction. No pointer is dereferenced
by this decoder; only the kernel probe's logged values are interpreted.
"""
import argparse
from collections import Counter
import json
from pathlib import Path
import re

PROBES = {
    0x19CD61E80: ("properties", 20, 0x208),
    0x19CD61E98: ("attachment", 20, 0x2B0),
    0x19CDAFE88: ("set_contents", 21, 0),
    0x19CDB06D0: ("backing_entry", 2, 0x78),
    0x19CDAF7D0: ("backing_apply", 20, 0x80),
    0x19CDAFD4C: ("clear_contents", 20, 0xA8),
}
HEADER = re.compile(r"^probe (0x[\da-f]+) tid (\d+): (.*)$")
REGISTER = re.compile(r"\b(x\d+|lr) (0x[\da-f]+|0)\b")
EXTRA = re.compile(r"^\s+\[x(\d+)\+(0x[\da-f]+|0)\] = (0x[\da-f]+|0) (0x[\da-f]+|\d+)\s*$")


def decode(lines):
    events = []
    pending = None
    counts = Counter({info[0]: 0 for info in PROBES.values()})
    latest = {}
    for number, line in enumerate(lines, 1):
        match = HEADER.match(line)
        if match:
            pending = None
            address = int(match[1], 16)
            if address not in PROBES:
                continue
            kind, register, offset = PROBES[address]
            regs = {key: int(value, 16) for key, value in REGISTER.findall(match[3])}
            row = {"line": number, "probe": hex(address), "kind": kind,
                   "tid": int(match[2]), "registers": {k: hex(v) for k, v in regs.items()},
                   "extra_missing": True}
            layer = regs.get("x0" if kind == "set_contents" else "x19") if kind in (
                "properties", "attachment", "set_contents") else None
            if layer is not None:
                row["layer"] = hex(layer)
            if kind == "properties" and "x8" in regs:
                mask = regs["x8"]
                row.update(changed_properties=hex(mask), backing_changed=bool(mask & 0x400),
                           attachment_changed=bool(mask & 0x80000000),
                           backing_branch=bool(mask & 0x80000400))
                latest[(row["tid"], layer)] = number
            elif kind == "attachment" and "x2" in regs:
                row["backing_properties"] = hex(regs["x2"])
            elif kind == "set_contents":
                # x21 is not in the normal register printout. The extra read
                # exposes its first word, not the contents object's address.
                row["nonnull_contents_path_reached"] = True
                row["contents_pointer_not_logged"] = True
            elif kind == "backing_entry":
                if "x0" in regs:
                    row["node"] = hex(regs["x0"])
                if "x2" in regs:
                    row["backing_properties"] = hex(regs["x2"])
            elif kind in ("backing_apply", "clear_contents") and "x20" in regs:
                row["backing_properties"] = hex(regs["x20"])
                if kind == "backing_apply":
                    row["passed_async_frame_gate"] = True
                else:
                    row["no_resolved_buffer_clear_path"] = True
            previous = latest.get((row["tid"], layer))
            if kind != "properties" and previous:
                row["preceding_properties_line"] = previous
            events.append(row)
            counts[kind] += 1
            pending = (row, register, offset)
            continue
        match = EXTRA.match(line)
        if not match or pending is None:
            continue
        row, register, offset = pending
        if int(match[1]) != register or int(match[2], 16) != offset:
            continue
        value, secondary = int(match[3], 16), int(match[4], 0)
        row.update(extra_line=number, extra_missing=False, extra_raw=hex(value),
                   unused_secondary_raw=hex(secondary))
        # For these probes no second dereference is requested. The second
        # printed number is unused v2, NOT a memory-read errno/status.
        if row["kind"] == "properties":
            row["backing_properties"] = hex(value)
            row["backing_nonnull"] = bool(value)
        elif row["kind"] == "attachment":
            row["attachment_flags_low_byte"] = value & 0xFF
            row["attached"] = bool(value & 1)
        elif row["kind"] == "set_contents":
            row["contents_first_word"] = hex(value)
        elif row["kind"] == "backing_entry":
            row["backend_variant_storage_low_byte"] = value & 0xFF
            row["variant_valid_only_if_handle_present"] = True
        elif row["kind"] == "backing_apply":
            row["backend_handle_present"] = (value & 0xFF) == 1
            row["backend_handle_optional_byte"] = value & 0xFF
        elif row["kind"] == "clear_contents":
            row["front_buffer_info_present"] = (value & 0xFF) == 1
            row["front_buffer_info_optional_byte"] = value & 0xFF
        pending = None
    return {"schema": "idroid-webkit-backing-probes-v1", "counts": dict(counts),
            "missing_extra": sum(e["extra_missing"] for e in events), "events": events,
            "limits": ["Only six fixed firmware addresses from the v1/v2 plans are interpreted.",
                       "Kernel extra reads have no success status; out-of-range reads also print zero.",
                       "Only the low byte of each optional discriminator is meaningful; unused storage is not a pointer.",
                       "Association by thread/layer is temporal evidence, not a transaction ID.",
                       "A setContents path hit does not prove correct pixels or later retention."]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    args = parser.parse_args()
    with args.log.open(errors="replace") as stream:
        result = decode(stream)
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
