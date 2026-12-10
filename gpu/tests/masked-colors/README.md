# Masked color exports

The owned fixture matches formats 554/115/55: BGR10XR source-over plus
RGBA16Float and R32Float with empty write masks. It also increments an atomic
counter. This native probe accesses no firmware or existing app data.

CPU tests `engine_masked_colors` cover public compile/link APIs, artifact round
trips, wrong numeric/component types, nonempty masks, alpha-to-coverage, private
alpha test, framebuffer-fetch inputs, and native secondary outputs. Owned AIR is
stored beside its Metal source, so those checks need neither llvm-as nor a GPU.

Regenerate inputs from the repository root:

```sh
M=work/src/metal2vulkan/crates/metal2vulkan-validation/fixtures/public/engine/masked_colors
xcrun -sdk macosx metal -std=metal3.2 -mmacosx-version-min=26.0 -x metal -c - -o "$M.air" < "$M.metal"
xcrun -sdk macosx metallib "$M.air" -o masked-colors.metallib
```

The Android executable statically links the runtime: rebuild from the final
candidate using the project's NDK29, nightly-2026-11-03, `--release` and
`--target aarch64-linux-android`. Run under the app UID only in the coordinated
exclusive GPU window, with an owned scratch directory; its sole argument is the metallib
path. Success requires an actual physical device, all 16 RGB pixels within one
XR10 code of the measured Apple Metal reference, exact masked-target sentinels
and row padding, and exactly 16 atomic increments.

Semantics 2429 / artifact format 626 invalidate old function/pipeline artifacts;
first compilation after upgrading can be slow while new caches warm. Runtime
2600 also changes render-buffer alias tracking and enables the ordered alpha path. Omitted
outputs retain their original ABI for link and do not count as Vulkan outputs;
the physical dual-source limit is unchanged.

The official topology uses an independent counter buffer, matching the actual
Metal reference. New source defaults to this topology. `--shared-alias` explicitly
selects the extra diagnostic in which the counter shares the texture backing
buffer (logical byte ranges do not overlap). The original runtime incremented the counter to 16 while retaining target 0's
old sentinel. Runtime 2600 tracks proven byte windows and repairs this disjoint
case. Same-build old-logic and repaired controls, plus a legal negative-offset
control, were actually run on the Adreno; unknown access windows remain conservative.

The actually tested diagnostic executable SHA7036243e… predates the source
default change. Its official protocol always passes `--separate-counter`
explicitly, selecting the same tested independent topology; without that option
it reproduces the original alias diagnostic. This preserves the tested binary
and does not claim a newly rebuilt default executable was run on hardware.
