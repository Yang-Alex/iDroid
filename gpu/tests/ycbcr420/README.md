# PF500 two-plane IOSurface probe

This creates temporary Vulkan resources and compares them with a capture from real
Metal PF500 (`YCBCR8_420_2P`) textures over real IOSurfaces. No firmware or app data
is opened. The capture uses padded planes with distinct offsets and row pitches,
both `420f` and `420v`, and no matrix / BT.601 / BT.709 / BT.2020.

```sh
clang -fobjc-arc -framework Metal -framework Foundation -framework IOSurface \
  gpu/tests/ycbcr420/reference.m -o build/gpu/ycbcr420-reference
build/gpu/ycbcr420-reference gpu/tests/ycbcr420/check.metal \
  build/gpu/ycbcr420-metal-reference.bin
xcrun -sdk macosx metal -c -fno-fast-math gpu/tests/ycbcr420/check.metal \
  -o build/gpu/ycbcr420-check.air
xcrun -sdk macosx metallib build/gpu/ycbcr420-check.air \
  -o build/gpu/ycbcr420-check.metallib
bash -c '. "$HOME/.config/idroid/env.sh"; . gpu/env.sh; \
  CARGO_TARGET_DIR="$M2V/target" cargo +nightly-2026-11-03 build \
  --manifest-path gpu/tests/ycbcr420/Cargo.toml --target aarch64-linux-android'
```

Run the Android executable with the metallib and reference file as its two arguments.
The program grants real constexpr sampler indices and exits nonzero on any mismatch.
Reads, including out-of-bounds `(0,0,0,1)`, and nearest samples must match bit-for-bit.
Bilinear samples use an explicit maximum absolute difference of `1/512`; Metal's
eight-bit filter phases and converted output grid differ from the shader's float
interpolation. This is a bounded comparison, not a claim of identical filtered bits.
Address modes tested: edge, repeat, zero border and mirrored repeat. The actual Metal
reference clamps repeat/mirrored-repeat to the edge and preserves alpha one at borders.

On 2026-12-10, an Apple M3 / macOS 27.3 reference and an Adreno 840 Android run
passed all eight cases (2,016 texel reads, 30,720 samples). The largest bilinear
difference was `0.0016345382`; no-matrix and explicit BT.601 captures were identical.
The probe measures pixels; it does not measure iOS frame rate.
