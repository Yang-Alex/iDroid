# PF550 destination-over / same-draw ordering

Owned Metal input only. No firmware, guest shader bytes, existing app data or
phone commands are used by this fixture. The Metal reference was actually run
on Apple M3 / macOS 27.3; its raw RGB10 and R8 alpha bytes are retained.

The pipeline is the observed logical layout: PF550/115/55, write masks f/0/0,
RGB and alpha source factor `OneMinusDestinationAlpha` (9), destination `One`
(1), operation Add, sample count 1, no alpha-to-coverage. The runtime must place
PF550's real alpha plane at physical attachment 3. Counter and parameter buffers
are independent of texture backing; the known shared-buffer alias diagnostic is
not silently folded into this test.

The first bounded fixture contains 48 cases: clear alpha 0/.25/.5/1 plus 64/255
and 128/255, single-triangle source alpha 0/.25/.5/1, and four overlapping
triangles in one draw (mixed, repeated quarter, repeated half and repeated one).
Colors are positive and premultiplied, avoiding corrected-source window clipping
in the main cases. Every pixel, padding and atomic count is checked. Initial
acceptance remains RGB within one raw 10-bit code, alpha bytes exact, padding
exact, counter exactly 32 or 128. Mismatches are printed for every case and cause
a nonzero exit; no tolerances have been widened.

A measured precision boundary must remain visible: Metal's clear-zero four
quarter-alpha primitives produce alpha 174; four half-alpha primitives produce
239. A CPU model that rounds to R8 after each fragment produces 175 and 240.
This model is not Vulkan evidence. Real-device results must determine the
candidate's precision note and supported boundary before claiming exact parity.

From the project root:

```sh
O=build/native-investigation/two-plane-dest-over-fixture
xcrun -sdk macosx metal -std=metal3.2 -mmacosx-version-min=26.0 -fno-fast-math -x metal -c - -o "$O/check.air" < gpu/tests/two-plane-dest-over/check.metal
xcrun -sdk macosx metallib "$O/check.air" -o "$O/check.metallib"
xcrun clang++ -std=c++17 -fobjc-arc -framework Foundation -framework Metal -framework IOSurface gpu/tests/two-plane-dest-over/reference.mm -o "$O/reference"
"$O/reference" "$O/check.metallib" "$O/reference.bin"
```

The Android executable's arguments are `CHECK.METALLIB METAL_REFERENCE.BIN [NEW_SCRATCH_OUTPUT_DIR]`. The optional output directory must not exist; the caller supplies a new scratch path (never firmware). Each case then saves the actual 8 KiB plane backing, 256-byte counter and 16-byte params with device/clear/sequence/triangle identifiers; default execution writes no raw dump files (normal runtime caches remain under the caller's scratch HOME). It also prints the runtime profile's actually enabled ROAA feature/extensions and static pipeline precision notes.
It statically links the runtime and must be rebuilt against the frozen private
candidate; it is not a shared-library version selector. Build only in the agreed
host build window and run only under the coordinated app UID / exclusive GPU
window, in its own scratch HOME. The accepted 85d baseline intentionally refuses
this blend and cannot prove a prospective ordered-alpha implementation.

This first timeboxed fixture does not yet cover depth rejection, discard,
RGB-only/alpha-only masks, cross-draw/load preservation or negative/HDR inputs.
It does not establish frame rate, whole-app stability or exact parity outside
its measured cases.
