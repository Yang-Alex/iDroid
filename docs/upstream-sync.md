# Synchronizing main into dev

`main` follows the imported upstream history. `dev` merges that history and keeps local
features on top. Use a real merge so Git records which upstream commits have already
been integrated; do not cherry-pick a whole upstream batch or use an `ours` merge.

## Regular updates

Start with a clean `dev` checkout, then:

```sh
git switch dev
git fetch origin
git config rerere.enabled true
git config merge.conflictStyle zdiff3
git merge --no-ff --no-commit origin/main
```

Resolve overlapping implementations, build and test the result, stage the resolved files,
and finish with `git commit -s`. `rerere` remembers resolutions in this clone; review any
resolution it reuses. Do not force-push or rebase published `dev` history.

Afterward, `git merge-base --is-ancestor origin/main dev` must succeed. This ancestry check
means the batch is recorded as merged; it does not replace behavior checks.

## GPU patches

The GPU source pins remain in `scripts/gpu-sources.sh`. Each source has two layers:

| File | Owns |
| --- | --- |
| `gpu/patches/metal2vulkan.patch`, `reims-vgpu.patch` | The patches imported from `main`; preserve their upstream form |
| `gpu/patches/metal2vulkan.dev.patch`, `reims-vgpu.dev.patch` | The additional changes needed by `dev`, relative to the corresponding main patch |

`scripts/gpu-sources.sh` applies both layers to a new checkout and checks both layers on
an existing checkout. Edit actual sources in `work/src/` as before, then run:

```sh
scripts/gpu-sources.sh save
```

For sources with a dev overlay, save rewrites only that overlay. It uses a temporary Git
index to compare the working source with the pinned source plus the main patch. The
source checkout's index and the main patch are preserved. Binary additions are exported
with `--binary` too. The source must still be at its documented pin.

When a main update overlaps the overlay, Git can import the main patch without merging
thousands of patch-text lines. The overlay may still need adaptation. Preserve the old
working sources and their diff, prepare a separate source directory with `IDROID_GPU_SRC`,
resolve the actual source changes there, and export with the same `save` command. Review
the overlay and run its affected tests. Do not resolve this by dropping either layer or
resetting an edited source checkout. A moved source pin needs the same source-level check.

## Implementation boundaries

Prefer upstream's implementation when it supplies the same behavior. Keep one implementation
for IONetworkStack publication, CPU asynchronous-layer disabling, touch cancellation,
surface ownership, display refresh requests, and GPU shutdown/cache quiescing.

The remaining dev extensions include:

- The independent APK identity, floating navigation, and private
  DNS-SD endpoint. Build-time identity rewriting also covers upstream's settings shortcut,
  log provider authority and settings task affinity; Java/JNI class names stay unchanged.
- Full socket/ancillary and NECP metadata handling. The default interface uses upstream's
  index 4; listener acceptance follows upstream's device-local policy and WebKit retains
  upstream's TCP fallback while QUIC path migration is unavailable. The standalone
  `net.idroid.resolve4` bridge remains available beside the app's DNS-SD endpoint.
- Shared semaphore lifetimes and atomic wait-and-signal; exportable shared memory/JIT
  aliases; the 128 GiB guest reservation with its protected commpage and nesting regions.
- The GPU features and performance work described in [gpu/README.md](../gpu/README.md).
  The main and dev shader changes share a new cache identity (artifact 627, semantics
  2431, runtime 2602), so artifacts from either pre-merge branch are rebuilt.

The native Camera2 ISP provider from main replaces dev's external camera activity and
Camera.app injection. FP16 panel scanout replaces the old host-only framebuffer fallback.
Semaphore errors follow main's new XNU ABI records, while shared object ownership and
waiter lifetime remain in dev's shared semaphore implementation. Motion, volume, rotation,
timezone, boot diagnostics, installer and experimental watch support follow main.

The GPU two-subpass load/input ordering is selected by render-pass shape on every device,
using upstream's compatibility constraints (single-sample, multiple own-input colors and
no resolves). No driver identity switch is needed; the existing one-path guard stays active.

The user-facing README follows main's structure. Keep local setup and feature notes in
[dev-branch.md](dev-branch.md), and technical contracts in the relevant subsystem docs.

## Verification

A host-side integration check needs the configured toolchains:

```sh
scripts/build.sh
scripts/build-guest.sh
scripts/test-abi.sh xnu
(cd tools/fwprep && go test ./...)
python3 tests/host/gpu_patch_layer.py
python3 tests/host/apk_identity.py
scripts/gpu-sources.sh
scripts/build-gpu.sh lib bundle host
scripts/build-dns.sh
scripts/build-camera.sh
scripts/build-dev-apk.sh --package-only
```

`build-guest.sh` compiles guest tests; running them needs a device or arm64 Linux firmware
root. On a device, use the correct `ANDROID_SERIAL` and `IDROID_PACKAGE` for the installed
app, run `IDROID_TARGET=app scripts/test-guest.sh`, and check a cold boot plus Safari,
Photos, camera and Back/Home gestures. Host builds and unit tests do not establish those
on-device results. Turnip's `scripts/build-gpu.sh driver` has additional prerequisites in
[gpu/README.md](../gpu/README.md).

The 7e59fc3 integration was checked on macOS 27.3 (26C5056a). Seven XNU ABI
programs match their upstream records. `setattrlist` differs only for the two attempts
to change another owner's `/private/var`: this Mac returns EPERM (1), while the kept
records say EACCES (13). The records and ikernel's answers were left unchanged;
this is a host observation, not an ikernel runtime test. Check it again on the CI Mac
and on the target guest rather than replacing the baseline from this host alone.
