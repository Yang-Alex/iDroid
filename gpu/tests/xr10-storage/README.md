# Isolated XR10 storage probe

The probe uses temporary Vulkan resources and does not open iOS firmware or app data.
It checks RGB words, sampled alpha, signed/HDR/NaN/tie inputs, out-of-bounds dispatches,
32 distinct write/read alternations, parent/view/nested-view aliasing of both planes,
storage read-modify-write with 32 distinct alpha predecessors, zero out-of-bounds
storage loads, unchanged generic RGBA32Float storage values, and 1920×1080 store
throughput. A failure exits nonzero.

From the repository root with the development environment loaded:

```sh
xcrun -sdk macosx metal -c -fno-fast-math gpu/tests/xr10-storage/check.metal \
    -o build/gpu/xr10-storage-check.air
xcrun -sdk macosx metallib build/gpu/xr10-storage-check.air \
    -o build/gpu/xr10-storage-check.metallib
# Run under bash: gpu/env.sh uses BASH_SOURCE.
bash -c '. gpu/env.sh; cd "$M2V"; CARGO_TARGET_DIR="$M2V/target" cargo build \
    --manifest-path "$REPO/gpu/tests/xr10-storage/Cargo.toml" \
    --target aarch64-linux-android'
```

The Android executable is
`work/src/metal2vulkan/target/aarch64-linux-android/debug/idroid-xr10-storage-check`.
Copy it and the metallib into a suitable Android development sandbox and invoke
`idroid-xr10-storage-check /absolute/path/xr10-storage-check.metallib`.

The Honor Magic 8 Pro Adreno 840 V4 run on 2026-12-10 passed all checks and reported
0.202 ms per 1920×1080 dispatch (ten dispatches; 2.588 ms total commit/wait). This
measures the storage kernel, not iOS composition or input latency.
