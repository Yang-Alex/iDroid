Opt-in GPU presentation measurement
===================================

SurfaceFlinger `--latency` intermittently exposes no timestamps on the tested Honor
device. This is unavailable measurement, not evidence of zero FPS. The optional
native capture observes actual transaction present fences instead.

Before starting the Dev app, create its private `files/present-trace.enable`
marker and remove any old `files/present-trace.csv`. This enables one capture per
app process. With no marker, startup does one marker check; no diagnostic worker,
fence query or per-frame file IO runs. The marker does not affect rendering.

After boot, put a scrollable iOS Settings page in front. Run the existing bounded
gesture benchmark (`dev-scroll.py --run --settings-ready --output <folder>`).
Its SurfaceFlinger presentation result may remain unavailable, but its native
CLOCK_MONOTONIC gesture bounds are reusable. Then press Android Home normally;
Surface destruction requests a dump. Wait until `files/present-trace.csv` ends in
`# complete=1`, read that app-owned CSV, and remove the enable marker. Do not
force-stop before the dump finishes. Capture also stops at 120 seconds or 4096
rows; capacity exhaustion is explicitly marked. Restart the process for another
capture. The callback queue is capped at 512 fence fds and all owned fds close on
read, error, queue rejection or completion after shutdown.

Local analysis (does not issue any device commands):

```
python3 gpu/perf/present-csv.py --csv <present-trace.csv> --gestures <folder>/result.json
python3 gpu/perf/present-csv.py --self-test
```

The native worker uses `ASurfaceTransactionStats_getPresentFenceFd` only in the
existing OnComplete callback. The NDK header documents a fence that signals when
the transaction was presented and returns -1 when unsupported; the fd belongs to
the caller. `SYNC_IOC_FILE_INFO` exposes individual successful fence signal times.
The latest component of a merged fence gives its completion timestamp. Linux's
dma-fence API specifies the CLOCK_MONOTONIC domain, matching the gesture helper.
Neither latch time, callback time, host time nor buffer submission count substitutes
for a present timestamp. Timestamp-before-submission or future timestamp is invalid.

Transactions can merge into the same presentation. Equal present timestamps count
once, so callback/transaction counts are never labelled FPS. The analyzer retains
every interior long gap and uses only the continuous first-to-last measured gesture
window (including adb/check overhead). Missing fences, capture loss, incomplete
dumps or insufficient window coverage yield no numeric cadence. This measures
visible layer update presentations, not idle display refresh or compositor-only
frames where this layer did not update.

Optional release-wait columns follow the original eight v1 columns. `callback_ns`
is sampled at callback entry, before the existing previous-release fence poll.
`release_fence_valid`, `release_poll_start_ns`, `release_poll_end_ns`,
`release_poll_return` and `release_poll_errno` expose that original single poll;
return -2 means no poll, 0 timeout, -1 error, and positive means ready. Its 1000ms
timeout and subsequent buffer release behavior are unchanged. `release_done_ns`
is after the original release decision and mutex unlock, not proof the socket
send succeeded. Diagnostic queueing follows that operation so the row is complete;
the present fence was obtained before the poll and keeps its actual signal time.

Primary references: local NDK29 `android/surface_control.h` (OnComplete and
getPresentFenceFd), `linux/sync_file.h`; [Linux dma-fence timestamp contract](https://www.kernel.org/doc/html/v6.2/driver-api/dma-buf.html).
