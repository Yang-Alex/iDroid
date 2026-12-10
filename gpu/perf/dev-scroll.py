#!/usr/bin/env python3
"""Non-root Dev APK scroll measurement. Default is read-only discovery.

Put a scrollable iOS Settings page in front yourself, then:
  python3 gpu/perf/dev-scroll.py --run --settings-ready

One warm-up pair, then four up/down pairs, each requested swipe 500 ms. Never
opens an app, presses Home, changes rendering options, or requires su. Measures
the current Activity's SurfaceView, not idle/display refresh or another task.
"""
import argparse
import datetime
import json
import math
import os
import pathlib
import re
import shlex
import shutil
import statistics
import subprocess
import threading
import time
import uuid
from zoneinfo import ZoneInfo

DEFAULT_PACKAGE = "dev.idroid.panel.local"
GPU_BUSY = "/sys/class/kgsl/kgsl-3d0/gpubusy"
CLOCK_SOURCE = r'''#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <time.h>
int main(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return 1;
    printf("IDROID_CLOCK %llu\n", (unsigned long long)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec);
    return 0;
}
'''


def active_activity(text, package):
    lines = [line for line in text.splitlines() if "topResumedActivity=" in line]
    if len(lines) != 1:
        raise RuntimeError("Expected exactly one topResumedActivity; refusing input")
    line = lines[0]
    match = re.search(r"ActivityRecord\{([^ ]+)\s+u\d+\s+(\S+)\s+t(\d+)", line)
    expected = {package + "/.MainActivity", package + "/dev.idroid.panel.MainActivity",
                package + "/" + package + ".MainActivity"}
    if not match or match[2] not in expected:
        raise RuntimeError("Dev MainActivity is not the top resumed Activity; refusing input")
    return {"record": match[1], "component": match[2], "task": int(match[3])}


def active_layer(text, activity, prefer_gpu=False):
    nodes = {}
    roots = []
    for line in text.splitlines():
        body = line.strip()
        if body.startswith("RequestedLayerState{") and body.endswith("}"):
            body = body[len("RequestedLayerState{"):-1]
        match = re.match(r"(.+)#(\d+)(?:\s|$)", body)
        if not match:
            continue
        parent = re.search(r"\bparentId=(\d+)", body)
        number = int(match[2])
        nodes[number] = {"name": match[1] + "#" + match[2],
                         "parent": int(parent[1]) if parent else None}
        if ("ActivityRecord{" + activity["record"] + " ") in body and re.search(
                r"\bt" + str(activity["task"]) + r"\}", body):
            roots.append(number)
    if len(roots) != 1:
        raise RuntimeError("Cannot identify the active Activity's layer root; refusing stale-layer guesses")

    def belongs(number, ancestor=roots[0]):
        seen = set()
        while number in nodes and number not in seen:
            if number == ancestor:
                return True
            seen.add(number)
            number = nodes[number]["parent"]
        return False

    candidates = [number for number, node in nodes.items()
                  if "SurfaceView[" + activity["component"] + "]" in node["name"]
                  and "(BLAST)#" in node["name"] and belongs(number)]
    if len(candidates) != 1:
        raise RuntimeError("Expected one SurfaceView under the active task; refusing ambiguous layers")
    surface = candidates[0]
    if prefer_gpu:
        # DisplayLink submits actual GPU buffers to this native child; the
        # SurfaceView itself can retain only an old CPU/bootstrap buffer.
        children = [node["name"] for number, node in nodes.items()
                    if node["name"].startswith("iDroid panel#") and belongs(number, surface)]
        if len(children) != 1:
            raise RuntimeError("GPU is live but its active SurfaceView has no unique iDroid panel child")
        return children[0]
    return nodes[surface]["name"]


def parse_latency(text):
    periods, rows = [], []
    for line in text.splitlines():
        fields = line.split()
        if len(fields) == 1 and fields[0].isdigit() and not rows:
            periods.append(int(fields[0]))
        if len(fields) != 3 or not all(value.isdigit() for value in fields):
            continue
        values = tuple(map(int, fields))
        # Column two is actualPresentTime, not desiredPresentTime or frameReadyTime.
        if 0 < values[1] < (1 << 62):
            rows.append(values)
    return periods[0] if periods else None, rows


def percentile(values, fraction):
    values = sorted(values)
    at = (len(values) - 1) * fraction
    lo, hi = math.floor(at), math.ceil(at)
    return values[lo] + (values[hi] - values[lo]) * (at - lo)


def presentation_stats(timestamps):
    timestamps = sorted(set(timestamps))
    if len(timestamps) < 2:
        return {"status": "insufficient presented frames", "frames": len(timestamps)}
    gaps = [(b - a) / 1e6 for a, b in zip(timestamps, timestamps[1:])]
    return {"status": "measured", "frames": len(timestamps),
            "frame_span_s": (timestamps[-1] - timestamps[0]) / 1e9,
            "presentation_cadence_per_s": 1000 * len(gaps) / sum(gaps),
            "gap_ms": {"median": statistics.median(gaps), "p90": percentile(gaps, .9),
                       "p95": percentile(gaps, .95), "max": max(gaps)},
            "gap_counts": {"over_33_33ms": sum(x > 33.3334 for x in gaps),
                           "over_50ms": sum(x > 50 for x in gaps),
                           "over_100ms": sum(x > 100 for x in gaps)},
            "long_gaps_discarded": 0}


def parse_proc_stat(line):
    match = re.match(r"(\d+) \((.*)\) (\S) (.*)", line.strip())
    if not match:
        return None
    rest = match[4].split()  # starts at field4(ppid); utime14, stime15, starttime22
    if len(rest) < 19:
        return None
    return {"pid": int(match[1]), "name": match[2], "ticks": int(rest[10]) + int(rest[11]),
            "start": int(rest[18])}


class Device:
    def __init__(self, adb, serial, package):
        self.base = [adb] + (["-s", serial] if serial else [])
        self.package = package
        self.prefer_gpu = None

    def shell(self, command, check=True):
        command = shlex.join(command) if isinstance(command, list) else command
        result = subprocess.run(self.base + ["shell", command], text=True, capture_output=True, timeout=12)
        if check and result.returncode:
            raise RuntimeError(result.stderr.strip() or result.stdout.strip() or "adb command failed")
        return result.stdout

    def discover(self):
        if self.prefer_gpu is None:
            context = self.context()
            self.prefer_gpu = context["gpu_option_in_live_kernel_argv"] and bool(context["gpu_host_pids"])
        activity = active_activity(self.shell(["dumpsys", "activity", "activities"]), self.package)
        layer = active_layer(self.shell(["dumpsys", "SurfaceFlinger", "--list"]), activity, self.prefer_gpu)
        return activity, layer

    def assert_target(self, activity, layer):
        current_activity, current_layer = self.discover()
        if current_activity != activity or current_layer != layer:
            raise RuntimeError("Foreground task or SurfaceView changed; stopping before another swipe")

    def context(self):
        battery = self.shell(["dumpsys", "battery"], check=False)
        temperature = re.search(r"^\s*temperature:\s*(\d+)", battery, re.M)
        busy = self.shell(["cat", GPU_BUSY], check=False).strip()
        user = self.shell(["run-as", self.package, "id", "-un"], check=False).strip()
        rows = self.shell(["ps", "-A", "-o", "USER,PID,PPID,NAME,ARGS"]).splitlines()
        owned = [row.split(None, 4) for row in rows if row.split() and row.split()[0] == user]
        pids = [int(row[1]) for row in owned if len(row) >= 4 and row[1].isdigit()]
        script = "for p in " + " ".join(map(str, pids)) + "; do cat /proc/$p/stat 2>/dev/null; done"
        stats = self.shell(["run-as", self.package, "sh", "-c", script], check=False) if pids else ""
        parsed = [parse_proc_stat(row) for row in stats.splitlines()]
        ticks = self.shell(["getconf", "CLK_TCK"], check=False).strip()
        gpu = [int(row[1]) for row in owned if len(row) == 5 and "libgpuhost.so" in row[4]]
        requested = any(len(row) == 5 and re.search(r"(?:^|\s)--gpu\s", row[4]) for row in owned)
        return {"host_monotonic_s": time.monotonic(),
                "battery_temperature_c": int(temperature[1]) / 10 if temperature else None,
                "gpu_busy_raw": busy, "gpu_host_pids": gpu,
                "gpu_option_in_live_kernel_argv": bool(requested),
                "cpu_clock_ticks_per_s": int(ticks) if ticks.isdigit() else None,
                "processes": [item for item in parsed if item]}


class ClockHelper:
    """Benchmark-only shell executable; installed only by --run, removed in finally."""
    def __init__(self, device, output):
        self.device, self.output = device, output
        self.remote = "/data/local/tmp/idroid-perf-clock-" + uuid.uuid4().hex
        self.attempted = False

    def install(self):
        sdk = pathlib.Path(os.environ.get("ANDROID_HOME", str(pathlib.Path.home() / "Library/Android/sdk")))
        ndk = os.environ.get("ANDROID_NDK")
        directories = [pathlib.Path(ndk)] if ndk else sorted((sdk / "ndk").glob("*"), reverse=True)
        compilers = [compiler for directory in directories for compiler in
                     directory.glob("toolchains/llvm/prebuilt/*/bin/aarch64-linux-android29-clang")]
        if not compilers:
            raise RuntimeError("Android NDK compiler needed for exact CLOCK_MONOTONIC boundaries; no BOOTTIME fallback")
        source, binary = self.output / "monotonic-clock.c", self.output / "monotonic-clock"
        source.write_text(CLOCK_SOURCE)
        subprocess.run([str(compilers[0]), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-fPIE", "-pie",
                        str(source), "-o", str(binary)], check=True, capture_output=True, text=True)
        self.attempted = True
        subprocess.run(self.device.base + ["push", str(binary), self.remote],
                       check=True, capture_output=True, text=True, timeout=20)
        self.device.shell(["chmod", "700", self.remote])

    def cleanup(self):
        if self.attempted:
            self.device.shell(["rm", "-f", self.remote])


def strict_window_stats(timestamps, start, end):
    kept = [value for value in timestamps if start <= value <= end]
    result = presentation_stats(kept)
    result.update({"device_clock": "CLOCK_MONOTONIC",
                   "device_window_start_ns": start, "device_window_end_ns": end,
                   "device_window_s": (end - start) / 1e9,
                   "sampled_unique_timestamps": len(timestamps),
                   "excluded_before_window": sum(value < start for value in timestamps),
                   "excluded_after_window": sum(value > end for value in timestamps),
                   "frames_per_device_window_s": len(kept) / ((end - start) / 1e9) if end > start and len(kept) >= 2 else None})
    return result


class Samples:
    def __init__(self, device, layer, baseline, output):
        self.device, self.layer, self.baseline, self.output = device, layer, baseline, output
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.run, name="surface-latency-sampler")
        self.frames, self.snapshots, self.errors, self.gpu_busy = {}, [], [], []
        self.lock = threading.Lock()
        self.possible_ring_overflow = False

    def sample(self):
        begin = time.monotonic()
        command = shlex.join(["dumpsys", "SurfaceFlinger", "--latency", self.layer])
        command += "; echo __IDROID_GPU_BUSY__; cat " + shlex.quote(GPU_BUSY) + " 2>/dev/null"
        raw = self.device.shell(command, check=False)
        end = time.monotonic()
        latency, _, busy = raw.partition("__IDROID_GPU_BUSY__")
        period, rows = parse_latency(latency)
        with self.lock:
            previous = max(self.frames, default=self.baseline)
            if len(rows) >= 120 and previous > self.baseline and min(row[1] for row in rows) > previous:
                self.possible_ring_overflow = True
            for row in rows:
                if row[1] > self.baseline:
                    self.frames[row[1]] = row
            number = len(self.snapshots)
            self.snapshots.append({"host_start_s": begin, "host_end_s": end,
                                   "reported_refresh_period_ns": period, "rows": len(rows)})
            self.gpu_busy.append({"host_s": end, "raw": busy.strip()})
            (self.output / ("latency-%03d.txt" % number)).write_text(latency)

    def run(self):
        try:
            while not self.stop.is_set():
                self.sample()
                self.stop.wait(.20)
        except Exception as error:
            self.errors.append(str(error))


def cpu_delta(before, after):
    hz = after["cpu_clock_ticks_per_s"]
    seconds = after["host_monotonic_s"] - before["host_monotonic_s"]
    old = {(item["pid"], item["start"]): item for item in before["processes"]}
    rows = []
    for item in after["processes"]:
        previous = old.get((item["pid"], item["start"]))
        if previous and hz and seconds > 0:
            used = max(0, item["ticks"] - previous["ticks"]) / hz
            rows.append({"pid": item["pid"], "name": item["name"], "cpu_seconds": used,
                         "one_core_percent": used / seconds * 100})
    return {"context_window_s": seconds, "stable_processes": rows,
            "sum_one_core_percent": sum(row["one_core_percent"] for row in rows) if rows else None,
            "scope": "Own app and guest processes present at both snapshots; excludes new/exited processes; context window includes probe overhead"}


def self_test():
    package = DEFAULT_PACKAGE
    component = package + "/dev.idroid.panel.MainActivity"
    activity = active_activity("topResumedActivity=ActivityRecord{aaa u0 " + component + " t12}", package)
    listing = "\n".join([
        "RequestedLayerState{ActivityRecord{old u0 " + component + " t11}#10}",
        "RequestedLayerState{hash SurfaceView[" + component + "](BLAST)#11 parentId=10}",
        "RequestedLayerState{ActivityRecord{aaa u0 " + component + " t12}#20}",
        "RequestedLayerState{VRI[MainActivity]#21 parentId=20}",
        "RequestedLayerState{hash SurfaceView[" + component + "](BLAST)#22 parentId=21}"])
    assert active_layer(listing, activity) == "hash SurfaceView[" + component + "](BLAST)#22"
    gpu_listing = listing + "\nRequestedLayerState{iDroid panel#23 parentId=22 z=1}" \
        + "\nRequestedLayerState{iDroid panel#24 parentId=11 z=1}"
    assert active_layer(gpu_listing, activity, True) == "iDroid panel#23"
    assert active_layer(gpu_listing, activity, False).endswith("#22")
    try:
        active_layer(listing, activity, True)
        raise AssertionError("fell back to a stale CPU buffer with GPU active")
    except RuntimeError:
        pass
    period, rows = parse_latency("16666666\n1 2 3\n0 0 0\n1 9223372036854775807 3\n")
    assert period == 16666666 and rows == [(1, 2, 3)]
    stats = presentation_stats([1, 1, 16666667, 216666667])
    assert stats["frames"] == 3 and stats["gap_counts"]["over_100ms"] == 1
    assert presentation_stats([])["status"].startswith("insufficient")
    strict = strict_window_stats([1, 100000001, 200000001, 800000001, 900000001], 100000000, 850000000)
    assert strict["frames"] == 3 and strict["excluded_before_window"] == 1 and strict["excluded_after_window"] == 1
    assert strict["gap_counts"]["over_100ms"] == 1 and strict["gap_ms"]["max"] == 600
    try:
        active_activity("topResumedActivity=ActivityRecord{bbb u0 other/.Main t12}", package)
        raise AssertionError("accepted another app")
    except RuntimeError:
        pass
    try:
        active_layer(listing.replace("parentId=21", "parentId=10"), activity)
        raise AssertionError("accepted stale task")
    except RuntimeError:
        pass
    print("dev-scroll parser/target/fencepost tests passed; no device commands issued")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--adb", default=shutil.which("adb") or str(pathlib.Path.home() / "Library/Android/sdk/platform-tools/adb"))
    parser.add_argument("--serial", default=os.environ.get("ANDROID_SERIAL"),
                        help="Device serial; defaults to ANDROID_SERIAL")
    parser.add_argument("--package", default=DEFAULT_PACKAGE)
    parser.add_argument("--output", type=pathlib.Path)
    parser.add_argument("--run", action="store_true", help="Send one warm-up + four measured swipe pairs")
    parser.add_argument("--settings-ready", action="store_true", help="Confirm a scrollable iOS Settings page is already frontmost")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return 0
    if not args.serial:
        parser.error("--serial or ANDROID_SERIAL is required")
    if args.run and not args.settings_ready:
        parser.error("--run requires --settings-ready; this tool does not open or identify the iOS Settings page")
    device = Device(args.adb, args.serial, args.package)
    activity, layer = device.discover()
    period, frames = parse_latency(device.shell(["dumpsys", "SurfaceFlinger", "--latency", layer]))
    size_text = device.shell(["wm", "size"])
    sizes = re.findall(r"(?:Physical|Override) size: (\d+)x(\d+)", size_text)
    if not sizes:
        raise RuntimeError("No display size available")
    width, height = map(int, sizes[-1])
    discovery = {"activity": activity, "layer": layer, "display_pixels": [width, height],
                 "layer_kind": "native GPU child" if device.prefer_gpu else "CPU SurfaceView",
                 "latency_api_rows": len(frames), "reported_refresh_period_ns": period,
                 "note": "Existing idle frames/API refresh period are not a scroll frame-rate result"}
    if not args.run:
        print(json.dumps(discovery, indent=2))
        return 0
    stamp = datetime.datetime.now(ZoneInfo("Asia/Shanghai")).strftime("%Y%m%d-%H%M%S-%f")
    output = args.output or pathlib.Path("build/device-diagnostics/dev-scroll-" + stamp)
    if output.exists() and any(output.iterdir()):
        raise RuntimeError("Output directory is not empty; refusing to replace an earlier measurement")
    output.mkdir(parents=True, exist_ok=True)
    result = {"target": discovery, "gesture": {"warmup_pairs": 1, "measured_pairs": 4,
               "requested_swipe_ms": 500, "x_fraction": .55, "y_fractions": [.77, .35]},
              "warnings": ["MainActivity/layer are verified; iOS Settings readiness is operator supplied",
                           "Cadence covers the continuous gesture sequence including adb/check overhead",
                           "GPU busy is device-wide context, not app-specific GPU utilization",
                           "No ideal refresh/fps is inferred; long gaps are retained"]}
    gestures, samples, started, clock = [], None, None, None
    try:
        clock = ClockHelper(device, output)
        clock.install()
        result["clock_helper"] = {"path": clock.remote, "scope": "benchmark only; removed in finally"}
        def swipe(up, measured):
            device.assert_target(activity, layer)
            if samples and samples.errors:
                raise RuntimeError(samples.errors[0])
            x = round(width * .55)
            ys = [round(height * value) for value in ([.77, .35] if up else [.35, .77])]
            begin = time.monotonic()
            command = shlex.quote(clock.remote) + " && " + shlex.join([
                "input", "swipe", str(x), str(ys[0]), str(x), str(ys[1]), "500"])
            command += '; idroid_swipe_status=$?; ' + shlex.quote(clock.remote) + '; exit "$idroid_swipe_status"'
            response = device.shell(command)
            bounds = [int(value) for value in re.findall(r"^IDROID_CLOCK (\d+)$", response, re.M)]
            if len(bounds) != 2 or not 0 < bounds[0] < bounds[1]:
                raise RuntimeError("No exact device CLOCK_MONOTONIC swipe boundaries; refusing an FPS estimate")
            gestures.append({"measured": measured, "direction": "up" if up else "down",
                             "device_start_ns": bounds[0], "device_end_ns": bounds[1],
                             "host_start_s": begin, "host_end_s": time.monotonic()})
        print("Warming one Settings scroll pair…", flush=True)
        swipe(True, False)
        swipe(False, False)
        time.sleep(.15)
        device.assert_target(activity, layer)
        before = device.context()
        baseline_raw = device.shell(["dumpsys", "SurfaceFlinger", "--latency", layer])
        _, baseline_rows = parse_latency(baseline_raw)
        baseline = max((row[1] for row in baseline_rows), default=0)
        (output / "latency-before.txt").write_text(baseline_raw)
        # Clear this layer only. Never clear/enable global SurfaceFlinger timestats.
        device.shell(["dumpsys", "SurfaceFlinger", "--latency-clear", layer])
        samples = Samples(device, layer, baseline, output)
        started = time.monotonic()
        samples.thread.start()
        print("Measuring four up/down pairs (500 ms per swipe)…", flush=True)
        for _ in range(4):
            swipe(True, True)
            swipe(False, True)
        gesture_end = time.monotonic()
        samples.stop.set()
        samples.thread.join(timeout=15)
        if samples.thread.is_alive() or samples.errors:
            raise RuntimeError("Latency sampler failed: " + repr(samples.errors))
        samples.sample()
        ended = time.monotonic()
        device.assert_target(activity, layer)
        after = device.context()
        measured_gestures = [gesture for gesture in gestures if gesture["measured"]]
        measured = strict_window_stats(samples.frames, measured_gestures[0]["device_start_ns"],
                                       measured_gestures[-1]["device_end_ns"])
        if samples.possible_ring_overflow:
            measured["status"] = "incomplete: possible latency-ring overflow"
            measured["frames_per_device_window_s"] = None
        measured["host_measurement_window_s"] = ended - started
        measured["collection_tail_after_last_swipe_s"] = ended - gesture_end
        measured["frames_per_host_window_s"] = None  # No mixed host/device clock rate claims.
        result.update({"presentation": measured, "context_before": before, "context_after": after,
                       "cpu": cpu_delta(before, after), "latency_snapshots": samples.snapshots,
                       "gpu_busy_samples": samples.gpu_busy, "gestures": gestures,
                       "present_times_ns": sorted(samples.frames),
                       "sampling": {"target_interval_s": .20, "possible_ring_overflow": samples.possible_ring_overflow,
                                    "limits": "Delayed fence timestamps outside device bounds excluded; finite ring/polling may still miss presents; no GPU-submission-to-present ratio inferred"},
                       "reported_refresh_periods_ns": sorted({s["reported_refresh_period_ns"] for s in samples.snapshots
                                                               if s["reported_refresh_period_ns"]})})
        # Read any existing timestats, but keep only this layer's block. Most Honor
        # builds return no data unless global collection was independently enabled.
        timestats = device.shell(["dumpsys", "SurfaceFlinger", "--timestats", "-dump"], check=False)
        blocks = timestats.split("layerName = ")
        matching = ["layerName = " + block for block in blocks[1:] if block.splitlines()[0].strip() == layer]
        result["existing_timestats_layer_blocks"] = matching
        print(json.dumps({"output": str(output), "presentation": measured,
                          "temperature_c": after["battery_temperature_c"],
                          "gpu_option_in_live_kernel_argv": after["gpu_option_in_live_kernel_argv"],
                          "app_and_guest_cpu_one_core_percent": result["cpu"]["sum_one_core_percent"]}, indent=2))
        return 0 if measured["status"] == "measured" else 2
    except BaseException as error:
        result["error"] = type(error).__name__ + ": " + str(error)
        result["gestures"] = gestures
        if samples:
            samples.stop.set()
            if samples.thread.ident is not None:
                samples.thread.join(timeout=15)
            result["partial_present_times_ns"] = sorted(samples.frames)
        raise
    finally:
        if samples:
            samples.stop.set()
            if samples.thread.ident is not None:
                samples.thread.join(timeout=15)
        if clock:
            try:
                clock.cleanup()
                result.setdefault("clock_helper", {})["removed"] = True
            except Exception as error:
                result.setdefault("clock_helper", {}).update({"removed": False, "cleanup_error": str(error), "path": clock.remote})
        (output / "result.json").write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    raise SystemExit(main())
