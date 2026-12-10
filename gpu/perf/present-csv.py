#!/usr/bin/env python3
"""Analyze opt-in DisplayLink fence CSV against dev-scroll's device-time gesture window.

No device operations. Missing/error fences, capture loss or incomplete window coverage
produce no numeric cadence. Duplicate transaction fence times count once.
"""
import argparse
import collections
import csv
import importlib.util
import io
import json
from pathlib import Path

spec = importlib.util.spec_from_file_location("dev_scroll", Path(__file__).with_name("dev-scroll.py"))
scroll = importlib.util.module_from_spec(spec)
spec.loader.exec_module(scroll)


def analyze(text, benchmark):
    lines = text.splitlines()
    if not lines or not lines[0].startswith("# idroid-present-v1 ") or "# complete=1" not in lines:
        raise ValueError("Missing complete present-v1 capture")
    metadata = dict(part.split("=", 1) for part in lines[0].split()[2:] if "=" in part)
    if metadata.get("clock") != "CLOCK_MONOTONIC":
        raise ValueError("Capture clock is not CLOCK_MONOTONIC")
    rows = [{k: int(v) for k, v in row.items()} for row in csv.DictReader(
        io.StringIO("\n".join(line for line in lines if not line.startswith("#"))))]
    gestures = [g for g in benchmark["gestures"] if g["measured"]]
    if len(gestures) != 8:
        raise ValueError("Expected dev-scroll's eight measured gestures")
    start, end = gestures[0]["device_start_ns"], gestures[-1]["device_end_ns"]
    errors = []
    if not 0 < start < end:
        errors.append("invalid gesture bounds")
    if not int(metadata["started_ns"]) <= start <= end <= int(metadata["stopped_ns"]):
        errors.append("capture does not cover the full strict gesture window")
    for key in ("queue_dropped", "truncated", "pending", "capacity_limited"):
        if int(metadata[key]):
            errors.append(key + "=" + metadata[key])
    if len(rows) != int(metadata["rows"]) or len(rows) != int(metadata["submitted"]):
        errors.append("submitted/recorded row count mismatch")
    if len(rows) != int(metadata["callbacks"]):
        errors.append("callback/recorded row count mismatch")
    status = collections.Counter(row["status"] for row in rows)
    if any(row["status"] != 1 or row["present_ns"] <= 0 for row in rows):
        errors.append("unsupported/error/pending fence or invalid timestamp")
    if any(row["status"] == 1 and not row["submitted_ns"] <= row["present_ns"]
           for row in rows):
        errors.append("signal timestamp precedes submission")
    result = {"source": "ASurfaceTransaction present fence via SYNC_IOC_FILE_INFO",
              "scope": "Unique present times of visible layer updates; merged transactions count once",
              "capture": metadata, "fence_status_counts": dict(status), "errors": errors,
              "callback_count_is_not_fps": True}
    if errors:
        result["presentation"] = {"status": "unavailable", "presentation_cadence_per_s": None,
                                  "frames_per_device_window_s": None}
    else:
        result["presentation"] = scroll.strict_window_stats([row["present_ns"] for row in rows], start, end)
    return result


def self_test():
    benchmark = {"gestures": [{"measured": True, "device_start_ns": 1100000000,
                               "device_end_ns": 1900000000} for _ in range(8)]}
    header = "# idroid-present-v1 clock=CLOCK_MONOTONIC started_ns=1000000000 stopped_ns=2000000000 capacity_limited=0 submitted=4 callbacks=4 rows=4 queue_dropped=0 truncated=0 pending=0\n"
    text = header + "generation,seq,submitted_ns,callback_ns,latch_ns,present_ns,status,error\n"
    for i, timestamp in enumerate([1200000000, 1200000000, 1300000000, 1800000000]):
        text += f"1,{i},1100000000,1990000000,0,{timestamp},1,0\n"
    text += "# complete=1\n"
    result = analyze(text, benchmark)
    assert result["presentation"]["frames"] == 3
    assert result["presentation"]["gap_ms"]["max"] == 500
    for broken in [text.replace("queue_dropped=0", "queue_dropped=1"),
                   text.replace("capacity_limited=0", "capacity_limited=1"),
                   text.replace("stopped_ns=2000000000", "stopped_ns=1500000000"),
                   text.replace("1200000000,1,0", "0,0,0", 1)]:
        invalid = analyze(broken, benchmark)
        assert invalid["presentation"]["presentation_cadence_per_s"] is None
    try:
        analyze(text.replace("# complete=1", ""), benchmark)
        raise AssertionError("accepted incomplete dump")
    except ValueError:
        pass
    print("PASS duplicate present times, strict bounds, interior stall, loss/unsupported/incomplete rejection")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--csv", type=Path)
    parser.add_argument("--gestures", type=Path, help="dev-scroll result.json from the same capture")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return 0
    if not args.csv or not args.gestures:
        parser.error("--csv and --gestures are required")
    result = analyze(args.csv.read_text(), json.loads(args.gestures.read_text()))
    print(json.dumps(result, indent=2))
    return 0 if result["presentation"]["status"] == "measured" else 2


if __name__ == "__main__":
    raise SystemExit(main())
