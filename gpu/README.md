# Hardware rendering

iOS draws with Metal. Here Metal's commands are carried out by the Android device's GPU
through Vulkan, with [reims-vgpu](https://github.com/steelbrain/reims-vgpu) (a
paravirtual Metal device made for macOS guests) doing both ends of it:

```
iOS process                          ikernel                    gpu-host (Android process)
  Metal                                the accelerator's          the device: libreims_vgpu.so
  reims-graphics.bundle  -- IOKit -->  user clients       --->    Metal's commands on Vulkan
  (the Metal driver)                   kernel/gpu.cpp     socket  (metal2vulkan), the display
```

- **The bundle** (`reims-graphics.bundle`) is reims-vgpu's guest Metal driver, built for
  iOS out of its tree and put into the root at `/System/Library/Extensions`. iOS's Metal
  loads it for the accelerator service ikernel's registry shows (`RgfxAccelerator`).
- **ikernel** carries the bundle's calls as they are (`kernel/gpu.cpp`, `gpu_link.h`) to
  the host over a socket (`--gpu SOCKET`), and maps the memory the host grants.
- **gpu-host** (`gpu/host`) holds the library's graphics device and does what the guest's
  kernel extension does on a Mac: the control ring, the region's blocks, contexts, shared
  events. It also shows the frames: each swap's surface is drawn into an AHardwareBuffer
  that goes to the app's layer (`kernel/display_link.h`), no copy on the way.

The app carries all of it and uses it by itself (below); `scripts/boot-gpu.sh` is the
same thing as adb's shell user, for development.

## What is where

| Path | What |
| --- | --- |
| `gpu/patches/` | this tree's changes to the two upstream sources, each against one commit: `reims-vgpu.patch` (the library's Android port, its Android window, the bundle's iOS changes) and `metal2vulkan.patch` (Adreno workarounds). `android-as-linux.py` is the mechanical first step of the port, kept for a move to a newer commit (the patch holds its result) |
| `gpu/host/` | `gpu-host`, and `vulkan_shim.c`, the Vulkan loader of a host given `--driver` (Turnip through libadrenotools, [docs/gpu/adreno-740-turnip.md](../docs/gpu/adreno-740-turnip.md)) |
| `gpu/bundle/compat/` | what the iOS SDK lacks for the bundle's build: a few headers, and the link stub of the private IOGPU framework; `watch/`: two constants of Metal that watchOS's does not export, for the watch's bundle (the same objects linked once more and marked as watchOS's, `build/gpu/bundle-watch`, which `build-apk.sh` packs as `assets/gpu-watch`) |
| `gpu/record/` | `record-device.c` writes what a driver reads of a device before it opens a context; `adreno840.igdv` is that record of an Adreno 840 (ikernel `--gpu-record FILE` answers the bundle from it with no host: a device object and nothing drawn) |
| `gpu/tests/` | tests run on the device |
| `gpu/perf/` | frame rate measurement |
| `gpu/env.sh` | paths and the NDK's compilers, sourced by all of these |
| `docs/gpu/` | GPU engineering notes, root-cause investigations, and driver workaround references |
| `scripts/gpu-sources.sh`, `build-gpu.sh`, `boot-gpu.sh`, `test-gpu.sh`, `panel.sh` | below |

The sources themselves are not in this repository: `scripts/gpu-sources.sh` clones them
into `work/src` (ignored) at the commits the patches are against and applies the patches.
Work on them there; `scripts/gpu-sources.sh save` writes the changes back to
`gpu/patches`, which is what gets committed.

## Requirements

Besides the device and build requirements ([README.md](../README.md),
[docs/building.md](../docs/building.md)):

- a device whose Vulkan driver metal2vulkan's runtime accepts (it checks a floor of
  features as it starts). Tested on Adreno 840 (Qualcomm's driver, Vulkan 1.4.295,
  Android 16), ARM Mali-G715 (Google Pixel 9a / Tensor G4, driver `v1.r54p3`, Vulkan
  1.4.343), and ARM Mali-G2 Ultra NX MC12 (MediaTek MT6995 / Dimensity 9600 Pro, driver
  `v1.r56p0`, Android 17);
- [rustup](https://rustup.rs). The reims-vgpu working copy names its toolchain (a dated
  nightly, installed on first use); that toolchain needs the Android target:
  `rustup target add aarch64-linux-android` run inside `work/src/reims-vgpu`.

The build needs no firmware: the private IOGPU framework the bundle links against is
`gpu/bundle/compat/IOGPU.framework/IOGPU.tbd`, a stub naming the one class it takes.

### Framebuffer fetch on devices without the feedback-loop extension

The built-in framebuffer advertises `IOMFBRGBMultiPlaneSupportKey=false`, so GPU
composition can use a single-plane FP16 scanout. The kernel supplies this property
when reading older registries too; updating the APK requires no firmware rebuild
or data migration. FP16 scanouts go through the GPU host rather than the four-byte
CPU panel link. Offscreen targets may still use two-plane XR10 and retain the
alpha-shadow and ordered-input paths below.

Immutable image-format queries are cached per Vulkan device, including rejected
formats. The cache has at most 4,096 entries and bypasses unrecognized extension
inputs. Texture size/alignment replies also use bounded caches in the kernel and
GPU host. These caches do not remove render-pass synchronization barriers.

`VK_KHR_dynamic_rendering_local_read` does not rename or imply
`VK_EXT_attachment_feedback_loop_layout`. Where the latter is absent, the runtime reads
`[[color(n)]]` from ordered snapshots rather than sampling an active attachment. For an
`RGB10A8_2P_XR10` target this includes a separate `R8Unorm` snapshot of the alpha plane,
not just its RGB image. Both snapshots are refreshed after earlier draws; the existing
within-one-draw framebuffer-fetch precision limitation remains.

Alpha snapshots use up to 1,024 private descriptors past the 65,536 resource-ID entries
of the second-plane array, without consuming guest texture IDs. Their descriptors and
views retire with their texture and are reused only after pending work has completed.
The optional second-plane capability accounts for these descriptors in the device's
Vulkan limits; an unavailable snapshot slot is a reported draw limitation. Devices with
the feedback-loop extension keep their existing live-plane path. Arrayed alpha fetches
remain unsupported.


### XR10 compute storage writes

On devices without the feedback-loop extension, `float` texture slots can write
one-level, single-layer 2D `RGB10A8_2P_XR10` textures and same-format views when both
Vulkan formats support formatless storage writes. Read-write slots additionally
require both formats' formatless storage-read support. The shader converts RGB values to Metal's XR10
codes and writes alpha to its separate R8 image under the same bounds/null guard.
Storage loads decode the RGB codes and read all eight alpha bits; out-of-bounds
loads return zero. This adds no image conversion pass or frame copy. Argument-buffer
storage accesses and other shapes remain limitations; two-plane hardware blend gaps
remain separate. The existing live-alpha layout on feedback-loop devices is unchanged.

The storage array reserves indices 65,536–131,071 for alpha; private mip-level runs
start at 131,072. Its descriptor binding therefore needs 196,608 storage images, and
the aggregate storage-image limit is 262,144. Actual layout support is checked during
device creation. On the Honor Magic 8 Pro's Adreno 840, the isolated pixel probe passed
RGB bytes, alpha, signed/HDR/NaN/tie inputs, bounds, 32 distinct ordered alpha writes,
parent/view/nested-view aliasing, storage read-modify-write with 32 distinct alpha
predecessors and unchanged RGBA32Float storage values; ten 1920×1080 stores measured
0.202 ms GPU time per dispatch (2.588 ms total commit/wait in the read-write probe).

`gpu/tests/xr10-storage/` builds the isolated Android probe, which creates only its own
temporary Vulkan resources. It takes the compiled `check.metal` metallib as its sole
argument. This is a pixel/throughput result, not a claim about full iOS frame latency.

### PF500 IOSurface sampling

`YCBCR8_420_2P` (500) over plane 0 of an actual `420f` / `420v` IOSurface reads its
R8 luma and RG8 chroma at their real offsets and pitches, using the real range and
supported matrix. It converts each reconstructed texel before bilinear interpolation.
Integer coefficients retain explicit signed 16-bit decoding; bounds are planned before
alpha analysis, preserving Metal's out-of-bounds `(0,0,0,1)`. Unsupported matrices and
other plane/format combinations retain their existing refusals.

The independent `gpu/tests/ycbcr420/` comparison against real Metal IOSurfaces passed
eight range/matrix cases on Adreno 840: reads/nearest were exact; bilinear differences
were at most 0.001635 under the explicit 1/512 bound. This removes the measured PF500
constructor gap.

Photos' separate half-width rendering came from reusing PF550's advertised two-byte
SPI size for physical RGB-plane copies. The shape cache now uses its actual four-byte
RGB word while keeping the SPI answer unchanged: a 1170-pixel row copies all 4680
bytes instead of only 2340 bytes (585 PF554 pixels). Host layout regressions and the
independent full-size XR10 render probe passed; the actual Adreno Photos screen now
spans the full width.

The guest's public and private raster-order-group queries, including
`supportsRasterOrderGroupsColorAttachment`, use the host's enabled pixel-interlock
answer. The IOGPU base's inherited color-attachment answer was incorrectly YES on
the measured Adreno device even while both other queries were NO.
The corrected guest answered NO to all three queries and passed the measured GPU
cold boot and Photos launch without a CA environment workaround.

The startup capability report comes from the enabled Vulkan feature of that same
host launch. `CA_DISABLE_INPLACE_SHADERS=1` alone did not prevent every cold-boot
inplace pipeline selection and is not used as a compatibility workaround.

The runtime now makes the requested render-pass form ready without waiting for
an unused alternative form. An explicit prewarm still prepares both, and later
requests retain distinct compatible pipeline handles. Two authored on-device
concurrency tests cover first use, opposite forms and reuse on Adreno 840. They
ran with the test's explicit unvalidated mode because this device lacks the
Khronos validation layer; no validation-layer coverage is claimed.

Successful driver pipeline creation also marks a cache generation dirty. A
background checkpoint becomes due after ten seconds, waits for a quiet creation
interval, and atomically writes the bounded cache without doing filesystem work
on the drawing thread. Unwritten generations survive a failed checkpoint for
retry. Pixel regressions for XR10 storage, converted YCbCr, full-resolution
render/copy, and guest Metal integration passed against this runtime. These
checks do not establish a general application frame rate.

Fragment outputs whose masks select no stored format channel are omitted from
Vulkan's output interface, except where alpha-to-coverage needs color 0. Their
original types remain in the compiled artifact for Metal ABI checks, including
precompiled linking; framebuffer reads and shader memory effects remain. This
lets Safari's XR10 source-over pipeline use its one writable target while its
auxiliary targets stay untouched. The physical dual-source limit is unchanged
([Vulkan's static output-location rule](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdDraw.html#VUID-vkCmdDraw-maxFragmentDualSrcAttachments-09239)).
The artifact/semantics versions are 627/2431 (runtime 2602), so earlier compiled shader artifacts
are rebuilt on first use.

The exact 554/115/55 reference retains masked targets and all 16 atomic
increments, with XR10 colors within one code. The R32Float auxiliary target also
supports an alpha-only mask: that format has no stored alpha. Dual-source
validation checks the highest live output location, including sparse locations.

The disjoint shared-buffer/counter write-back failure is repaired by retaining
translator-proven buffer byte windows in render commands. Unknown windows and
explicit resource declarations remain conservative; negative proven offsets are
preserved. The same-build whole-buffer control still reproduces the old sentinel,
while the bounded-window candidate passes shared/separate counter and legal
negative-offset checks on the Adreno. This does not establish every alias pattern.

The observed PF550 RGB/alpha destination-over equation (source factor
OneMinusDestinationAlpha, destination One, Add) now reads the real ordered R8
alpha attachment. It requires an enabled Vulkan rasterization-order color feature,
single sampling, an input-capable actual attachment and a physical alpha slot below
4; unsupported paths remain explicit refusals. It does not advertise Metal pixel
interlock/ROG. Forty-eight real Metal/Adreno cases preserve padding and atomic
counts, and twenty overlapping scenes distinguish live reads from stale-alpha
snapshots. All RGB channels differ by at most one code. Twelve cases differ by
one alpha byte because R8 quantizes each fragment while Metal can retain tile
precision. The strict original test therefore retains exit 101; its threshold was
not widened, and the static precision note does not define a universal error bound.

The integrated runtime's host suite passed 284 tests, with 2 ignored. Strict
translator/runtime clippy passed. The compiler's masked-output tests now assert
main's first-output-alpha blend: writable auxiliary targets and the unpruned
interface can be valid without dual-source blending; both forms are SPIR-V validated.

The translator's full host run passed 2613 tests and found two stale masked-output
expectations, two unmodified tests requiring the missing `llvm-as`, and a golden
table still at semantics 2423. The masked-output expectations are corrected and
checked separately. A full golden-table refresh requires every assembler, so it
is not performed with missing LLVM fixtures. No complete translator or GPU-device
coverage is claimed. This integration built the kernel, guest tests, GPU library,
Metal bundle, GPU host and independently signed APK, but has no connected Android
device for cold-boot, Safari, Photos, camera or navigation acceptance.

## In the app

`scripts/build-apk.sh` puts what `scripts/build-gpu.sh` built into the package: the host,
its library and the library's compile helper as native libraries (`libgpuhost.so`,
`libreims_vgpu.so`, `libreims_vgpu_compile.so`: programs named as libraries, the one way
an app may run a file, and without their debug information: 11 MB more in the package),
and the Metal bundle among the assets. Opening the app starts the host as a process of
the app, puts the bundle into the root, and boots iOS with the options
`scripts/boot-gpu.sh` gives it (`app/src/.../Gpu.java`). No adb, no other user, nothing
outside the app's sandbox; the frames reach the app's window through the same relay,
which here only connects.

Where the device's own driver is below the floor and the package carries Turnip
(`scripts/build-gpu.sh driver`: Mesa's driver for the Adreno 6xx and 7xx, libadrenotools'
hooks and `libidroid_vulkan.so`, which `build-apk.sh` packs as native libraries), the host
is started again with `--driver` on the package's library directory, and Turnip draws:
the Adreno 740's case ([docs/gpu/adreno-740-turnip.md](../docs/gpu/adreno-740-turnip.md)).
`files/gpu-driver` keeps which driver the last host took a device with, tried first at
the next boot while the package and the system are the same (an update of either tries the
device's own driver first again). The `driver` part needs Meson, Python's mako, packaging and pyyaml, flex,
bison, glslangValidator and CMake; `TURNIP=FILE` takes a `libvulkan_freedreno.so` built elsewhere,
with `TURNIP_NOTICES=FILE`, its notices (its Mesa, and the copyright notices and terms of what is
built into it).

Where the host does not start (no GPU the library takes, a package built without
`build/gpu`), the app boots iOS on the CPU as before. An empty file `no-gpu` in the
app's `files` directory does the same on purpose. The host's log is `files/gpu-host.log`.

```sh
scripts/gpu-sources.sh && scripts/build-gpu.sh && scripts/build.sh && scripts/build-apk.sh
scripts/demo.sh                 # installs the app and the firmware, and opens it
```

On a Mac with the command line tools and no Xcode, `scripts/build-gpu.sh lib host` has no Metal
compiler to run (`xcrun: unable to find utility "metal"`); `RVG_COMMITTED_METALLIBS=1` in its
environment takes the metallibs committed in the working copy instead, the path a Linux host always
takes, whose record is checked against these sources the same way. It is the opt-in and nothing else:
a Mac whose Xcode has a compiler that runs takes the committed metallibs too when the variable is
set, and the build says so, because those are the ones it then links. The APK workflow sets it:
with it the build script watches nothing of Xcode's, so the target directory the workflow keeps
between runs is not built again on each runner.

## The development boot

```sh
scripts/gpu-sources.sh          # work/src/reims-vgpu, work/src/metal2vulkan
scripts/build-gpu.sh            # build/gpu: dist (the library), bundle, host
scripts/build.sh                # ikernel
scripts/build-apk.sh            # the app (its package carries the display's relay)

export ANDROID_SERIAL=...       # the phone
adb install -r build/apk/idroid.apk
scripts/boot-gpu.sh             # scripts/boot-gpu.sh stop
adb shell am start -n dev.idroid.panel/.MainActivity
```

`boot-gpu.sh` expects the device as `scripts/boot.sh` leaves it (the root file system in
`/data/local/tmp/idroid/root`, the registry, a Data volume): a second copy of the
firmware beside the app's, 28 GB. The app must not be booting iOS itself: it shows this
system's frames when it is opened after the boot and has no firmware of its own
(`scripts/demo.sh` not run on this device). A device with the app's firmware alone needs
none of this: the tests and the measurements below take the app's (`IDROID_TARGET=app`).

What the boot switches off, and why, is in `scripts/boot-gpu.sh`: Core Animation's
precompiled pipelines, compressed images and compute blurs (it blurs with render passes),
the GPU for `cameracaptured`, SwiftUI's RenderBox on the GPU.

## Tests

```sh
scripts/build-guest.sh                           # tests/guest: metaldev, metaltri, metalsurf, metalblur, metalfetch
scripts/test-gpu.sh /usr/local/bin/metaltri      # a triangle and a compute pass, read back
scripts/test-gpu.sh --record /usr/local/bin/metaldev   # a device object from the record
scripts/test-gpu.sh --script gpu/tests/regress.sh      # ikernel's tests with a host beside them
scripts/test-gpu.sh --script gpu/tests/stress.sh       # several at once, one killed in flight
scripts/test-gpu.sh --script gpu/tests/kill.sh         # killed at points of its run
```

`test-gpu.sh` runs a program with a host of its own (its own socket and directory), this
build's, beside whatever system runs on the device. With `IDROID_TARGET=app` in the
environment it does so on the app's firmware and as the app's user: ikernel, the host and
the library go to the app's `files/dev` and run from there, so the package is not
involved and a change needs no new one. The Metal bundle is the root's, shared with the
system of that root: the script puts the build's there where it differs and refuses while
that system runs. `gpu/tests/lib-tests.sh` runs the library's own tests on the device.

`tests/guest/metalfetch.m` is the attachment-read test: a fragment function that reads
the colour it draws into (`[[color(n)]]`), checked pixel by pixel against what Metal
leaves. Its arguments shape the pass after the one Core Animation composites in:

```sh
# metalfetch [WIDTH HEIGHT [FORMAT [CELLS [ROUNDS [HEAP [THREE [SURFACE [SHORT [OVERLAP [PLAIN [MIXED [NOSEED [BLEND [READ0 [TILES [DRAWS]]]]]]]]]]]]]]]]
scripts/test-gpu.sh /usr/local/bin/metalfetch 512 512 115 4 2                                  # the plain shape
scripts/test-gpu.sh /usr/local/bin/metalfetch 1170 2532 80 10 2 0 1 1                          # three attachments, over a surface
scripts/test-gpu.sh /usr/local/bin/metalfetch 256 256 80 4 4 0 1 1 0 0 1 0 1                   # NOSEED: unloaded scratch reads
scripts/test-gpu.sh /usr/local/bin/metalfetch 256 256 80 4 3 0 1 1 0 0 1 0 1 0 1 4             # READ0 + TILES: overlapping primitives
scripts/test-gpu.sh /usr/local/bin/metalfetch 1168 2528 80 1 2 0 1 1 0 0 1 0 1 0 1 0 30        # DRAWS: long pass over colour 0
```

`THREE` gives the pass three colour attachments as Core Animation's have (the stored one,
then `RGBA16Float` and `R32Float` neither loaded nor stored), `SURFACE` renders into an
IOSurface's texture, `HEAP` puts the target in a heap, `SHORT` attaches only the first two
colours while the shader reads all three, `OVERLAP` makes each reading draw two triangles
over each other (Metal orders them in primitive order), `PLAIN` makes the two scratch
attachments Private rather than Memoryless, `MIXED` puts draws that write colour 0 alone
between the reading ones, `NOSEED` omits the seeding draw so the first fetch reads an
unloaded attachment, `BLEND` enables colour blending alongside in-place reads, `READ0`
reads and carries colour 0 across rounds with `MTLLoadActionLoad`, `TILES` draws each
reading step as `K` overlapping passes of 8×8-pixel tiles in a single draw, and `DRAWS`
sets the number of reading draws per cell. Every combination passes with 0 wrong pixels on
the Adreno 840 with the in-place attachment-read fixes below.

## Measuring frame rates

```sh
gpu/perf/boot-wait.sh           # boots with --log frames, opens the app, unlocks
gpu/perf/cpu.sh                 # until it shows the system quiet (a few minutes)
gpu/perf/drag.sh                # Home Screen pages; `drag.sh settings` scrolls Settings,
                                # `flick` flings the pages, `ends` flings past the last and first
```

All three take `IDROID_TARGET`: with `app`, `boot-wait.sh` has the app boot its own
system anew (the frame log through `files/ikernel.args`, for that boot), and the other
two read the app's log and processes.

`drag.sh` prints ikernel's swaps a second and the frames on the glass. It needs root on
the phone, and its coordinates are one phone's. On that phone (120 Hz) a page drag shows
100 to 108 frames a second and a scroll in Settings 111.

Things that make the numbers lie: a system just booted (busy for minutes); a warm phone
(it holds its processors' clocks down); a vendor that caps the refresh rate (MIUI: 60 Hz
at night, and 60 Hz whenever the screen is not being touched through Android's input).

`gpu-host -v` (the default) logs once a second per client its calls and the GPU's time;
`HOST_FLAGS=--trace` a line per command buffer; `kill -USR1` of the host dumps its rings
and queues to its log.

`--trace-draws` is `--trace` with each render pass opened up: the fragment function of
every pipeline the pass sets, with `*N` for the draws made with it, the scissors, the
fragment textures and every colour attachment. A pass reads

```
#68/f80i+1#69/f115p/--+2#6a/f55p/-- R1170x2532/LS {fixed_frag_lph_cph} s0,0+1170x2532*4 …
```

— colour 0 is object `#68`, pixel format 80, made from an IOSurface (`i`), loaded and
stored; colours 1 and 2 are Private textures (`p`) of formats 115 and 55 that the pass
neither loads nor stores. The letter after a texture's format says how it was made: `p`
on its own, `h` in a heap, `b` over a buffer, `l` linear over one, `i` an IOSurface's,
`m` managed, `s` shared, `x` a shared one opened, `v` a view; upper case for Memoryless.

`--env NAME=VALUE` sets an environment variable before the library is loaded, for the
library's own diagnostics in a working copy. In the app both go in `files/gpu-host.args`,
one per line, which replaces the host's `-v` for that boot.

## Finding out what happens

- `adb shell kill -USR1 $(adb shell cat /data/local/tmp/idroid-gpu/host.pid)`: the host's
  rings, queues, each buffer's operations, the display's events and the surfaces, into
  `host.log`. `-USR2`: every thread's frames; one at a time (sampled every 130 ms, it
  ended the host once). The app's host: `adb shell run-as dev.idroid.panel sh -c 'kill
  -USR1 $(pidof libgpuhost.so)'`, into `files/gpu-host.log`.
- `adb shell kill -30 PID`: a guest process's threads, into `boot.log`
  ([docs/development.md](../docs/development.md)); the app's, as the app's user, into
  `files/ikernel.log`.
- `HOST_ENV='REIMS_VGPU_LOG=warn,reims_vgpu::trip=debug'`: the library's own times for
  each stage of a command buffer (it costs frame rate).
- `ikernel --log frames`: besides the swaps, the calls made to the host a second, with
  their time.
- `tests/guest/metaltri.m` also builds and runs on a Mac against the Mac's Metal: what a
  test expects is worth checking there before the transport is blamed.

## Things to know

- The frames go to the app's layer only while the app is in front; otherwise they fall
  back to the panel link (copied). `adb install` ends the app and moves the
  package, and with it the relay; the host starts the relay anew from where the package
  is then, so opening the app again is enough.
- With frames on the display link, a panel link client's `shot` gets a picture only once
  the screen stands still.
- Some phones refuse `adb shell input` (no INJECT_EVENTS for the shell): drive iOS with
  `scripts/panel.sh`, look at the screen with `adb exec-out screencap -p`.
- Where a boot ends at a lock screen: `scripts/panel.sh wake sleep 1.5 swipe 0.5 0.995
  0.5 0.35 0.2` unlocks.

## In-place attachment reads (`metal2vulkan.patch`)

On GPUs without `VK_EXT_attachment_feedback_loop_layout` (such as the Adreno 840 and
Mali-G715), `metal2vulkan` lowers Metal's framebuffer fetch (`[[color(n)]]`) to Vulkan's
own-inputs `VkRenderPass` (`subpassLoad` in `GENERAL` layout). Clean output on Core
Animation's compositor (0 differing pixels on App Library against the copy-form reference,
down from ~73,662) relies on four fixes in `gpu/patches/metal2vulkan.patch`: clearing
`DontCare` colour loads to zero, enabling `VK_EXT_rasterization_order_attachment_access`
(and skipping per-draw in-pass barriers beyond the load-to-first-read barrier when it is
active), emitting an explicit load-to-first-read `BY_REGION` barrier, and using a
two-subpass own-inputs `VkRenderPass` on Qualcomm proprietary drivers for single-sample
passes with ≥ 2 colour attachments to avoid an Adreno 840 FlexRender direct-mode vs. GMEM
split bug (which also affects `VK_KHR_dynamic_rendering_local_read`).

For ARM Mali drivers that report `VK_EXT_robustness2::nullDescriptor` (tested on
Mali-G715 `v1.r54p3` / Pixel 9a and Mali-G2 Ultra NX `v1.r56p0` / MT6995),
`metal2vulkan.patch` makes five optional features per-device instead of part of the
required floor (`robustImageAccess2`, `shaderClipDistance`,
`shaderTessellationAndGeometryPointSize`, `multiViewport`,
`vertexPipelineStoresAndAtomics`) and keeps `VK_EXT_external_memory_host` pointer imports
restricted to `HOST_COHERENT` memory types so cross-process IOSurface transfers continue
through `reims-vgpu`'s Vulkan-mapped copy fallback.

See [docs/gpu/in-place-attachment-reads.md](../docs/gpu/in-place-attachment-reads.md) for
the full root-cause breakdown, standalone Vulkan reproducer table, compatibility
invariants, and performance analysis.

On devices without rasterization ordering, eligible single-sample triangle-list
draws that use `[[color(n)]]` restart the render pass once before the first
triangle. An in-pass barrier lets in-place reads see earlier triangles' writes.
The workaround skips draws with visibility results and
non-indexed draws whose vertex shader reads draw bases.

## What does not work yet

- In the app: tried on one phone, with a Data volume that had booted before. The first
  boot of a new Data volume with the GPU, and a device whose GPU the library refuses,
  have not been run.
- `cameracaptured` gets no GPU, Core Animation's precompiled pipelines and compressed
  images are off, SwiftUI's RenderBox draws on the CPU (`scripts/boot-gpu.sh` says why:
  an Adreno shader compiler crash, and shaders that read the attachment they draw into;
  RenderBox has not yet been re-tested with the in-place read fixes above).
- Core Animation's compute kernels are slow on Adreno (an imageblock is emulated with
  threadgroup memory and barriers). Its blurs are switched to render passes for that; the
  backdrop's capture and the variable blur still run as kernels.
  `tests/guest/metalblur.m` times one of the kernels by itself.
- Video: a YCbCr `444f` plane texture samples a wrong green on Adreno, and render targets
  of the `RGB84442P` plane format are refused.
- In `gpu-host`: surface seeds and refills, dormant blocks and the copying form of the
  surface block call are not offered.
- The library's own tests on the Adreno 840: 2850 of 2871 passed when the port was made
  (`gpu/tests/lib-tests.sh`).

## The library on a Mac

Not needed for the phone. The library and the bundle also build for the Mac itself
(`cargo xtask dist`, and `make peer-test-build` in `guest/bundle`, whose `peer_tests`
runs the bundle against the library in one process: the model `kernel/gpu.cpp` and
`gpu-host` were written from is its `class Kext`). The library refuses MoltenVK there and
wants Mesa's KosmicKrisp driver beside the executable (`libvulkan_kosmickrisp.dylib`,
`libvulkan.1.dylib`), and its build wants `ld.lld` and `lld-link` on the path (the NDK
has them).

## Licenses

reims-vgpu and metal2vulkan are their authors', each under the GNU GPL version 2 or later
or the GNU LGPL version 3 or later, at the user's choice. The patches here are changes to
them and carry their licenses. `gpu-host` includes reims-vgpu's wire and kext headers and
links its library.

Turnip is Mesa's, under the MIT license; libadrenotools and its linkernsbypass are Billy Laws',
under the BSD 2-clause license. Neither is in this repository: `scripts/gpu-sources.sh` fetches
them, and `scripts/build-apk.sh` adds their licenses to the package's notices
(`build/gpu/driver/LICENSES.txt`).
