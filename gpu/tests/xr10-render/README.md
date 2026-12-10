# Padded, full-size XR10 render probe

This creates temporary Vulkan resources without opening firmware or app data. It
renders PF550 (separate RGB and alpha planes) and PF554 at 1170×2532 using real
buffer offsets, padded RGB/alpha rows, RGBA16Float and R32Float MRTs, and two ordered
framebuffer-fetch draws. It verifies every RGB/alpha pixel and the row padding;
private MRT readback checks complete first, middle and last rows through real blits.

From the repository root:

```sh
xcrun -sdk macosx metal -c -fno-fast-math gpu/tests/xr10-render/check.metal \
  -o build/gpu/xr10-render-check.air
xcrun -sdk macosx metallib build/gpu/xr10-render-check.air \
  -o build/gpu/xr10-render-check.metallib
bash -c '. "$HOME/.config/idroid/env.sh"; . gpu/env.sh; \
  CARGO_TARGET_DIR="$M2V/target" cargo +nightly-2026-11-03 build \
  --manifest-path gpu/tests/xr10-render/Cargo.toml --target aarch64-linux-android'
```

Run the Android executable with the metallib as its sole argument. Any pixel,
padding or GPU failure exits nonzero. The actual Adreno 840 run on 2026-12-10 passed
both formats at full height. This tests translator/render backing behavior; it does
not exercise the reims IOSurface shape cache or establish iOS frame rate.
