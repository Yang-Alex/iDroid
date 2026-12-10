# iDroid

iDroid runs the user space of an unmodified iOS firmware on Android: launchd, about two
hundred daemons, backboardd and SpringBoard, up to the Home Screen. The firmware's code
runs natively on the Android device's arm64 CPU, inside an ordinary app, without root.
There is no CPU emulation and no hypervisor: a small program, `ikernel`, stands in for
the XNU kernel.

**Work in progress.** iDroid contains no Apple software: the app downloads the firmware
from Apple's servers onto the device. Website: [idroid.run](https://idroid.run/).

## How it works

- **`ikernel` plays XNU.** It maps the firmware's dyld shared cache, dyld and the
  program, and enters them. Every `svc #0x80` the guest makes is trapped by a seccomp
  filter keyed on the instruction's address and answered by `ikernel`: BSD system calls,
  Mach traps, Mach IPC (ports, rights, messages, MIG requests to kernel objects),
  kqueue/kevent, the pthread workqueue, IOKit.
- **Each iOS process is a Linux process**, made by `fork`. The kernel state they share
  (ports, messages, the process table) lives in one shared memory arena.
- **The shared cache is prepared once, ahead of the boots** (`fwprep cache`): rebased at slide
  0, with the thread-pointer reads rewritten. arm64e code runs with the
  pointer-authentication keys switched off, so signed pointers are plain pointers.
- **The hardware is described, not emulated.** The IOKit registry is built from the
  phone's own device tree (`fwprep registry`). The display is a framebuffer service
  that Core Animation's software renderer draws into; touch and the buttons are HID event
  services. The speaker is iDroid's own code inside iOS: an audio driver
  (`guest/audio`), loaded by the phone's audio server as a third party's would be, that
  hands the mixed sound to `ikernel`.
- **The Android app is the phone.** It carries `ikernel` as a native library, keeps the
  firmware in its data directory, boots launchd when opened, shows the screen and plays
  the sound. Every
  iOS process is a child of the app's process, with its uid, inside its sandbox.

## Requirements

- An arm64 Android device with Armv8.3 (LSE, RCpc, JSCVT, PAuth), Linux 5.13 or later,
  8 GB of memory and 50 GB of free storage. The emulator works too, drawing on the CPU.
- To build: a Mac with Xcode (the iOS SDK builds the parts that run inside iOS), the
  Android SDK (platform 36, build-tools) and NDK 29, CMake and Ninja, a JDK, Go and Python 3
  ([`uv`](https://github.com/astral-sh/uv) for `fw/isa_census.py`); for the scripts that
  work with a device, `adb`. The scripts find the SDK in `ANDROID_HOME` and the NDK in
  `ANDROID_NDK`, and talk to the device named by `ANDROID_SERIAL` (default
  `emulator-5554`). Hardware rendering needs more ([gpu/README.md](gpu/README.md)).
- The firmware: the IPSW of iOS 27.2.1 (24B156) for iPhone14,7. The app downloads the
  parts of it that it uses from Apple's servers. It is Apple's software, under Apple's
  license; complying with that license is up to you.

## Getting started

Download the latest `iDroid-*.apk` from [Releases](https://github.com/tiann/iDroid/releases)
(built with hardware rendering), install it and open it. Until the device is set up, the
app opens a first-run guide (`SetupActivity`) that:

1. checks the processor, kernel, memory and free storage, and probes the GPU;
2. has the user lift Android's limit on an app's child processes ("phantom processes": 32
   by default, a boot has hundreds; Developer options from Android 13, ADB on 12) and
   allow background running;
3. downloads the firmware's three members it needs (the device tree, the System volume and
   the OS cryptex, about 11 GB) from Apple's CDN with HTTP ranges, resumable and checked
   against the archive's CRCs, into `files/firmware/`;
4. makes the root with `tools/fwprep` (Go, packed as `libfwprep.so`): it reads the APFS
   images straight out of the AEA archives (the key from the URL Apple puts in them),
   unpacks the System volume and the OS cryptex, prepares the shared cache, writes the
   IOKit registry and makes the Data volume, about two minutes on a phone.

Then it boots iOS. The first boot of a new Data volume is the phone's first boot after a
restore, and takes minutes at the Apple logo with a progress bar. Later boots take under
a minute and end at the Home Screen: there is no lock screen (the Android device has its
own), the screen stays on, and the side button does not lock. iOS keeps running while the
app is in the background; force-stopping the app ends it.

### Building

To build the app yourself:

```sh
scripts/build.sh            # ikernel                -> build/android/ikernel
scripts/build-audio.sh      # the speaker's driver   -> build/guest-audio
scripts/build-installer.sh  # the IPA installer      -> build/guest-installer
scripts/build-apk.sh        # the Android app        -> build/apk/idroid.apk
```

`build-apk.sh` also builds `tools/fwprep` for Android (with Go) and packs what is built of
the rest; without a part it says what the app will lack. With `scripts/gpu-sources.sh` and
`scripts/build-gpu.sh` run before, the app draws with the GPU
([Hardware rendering](#hardware-rendering)).

### From a computer

`scripts/demo.sh` installs the app over adb and opens it; `scripts/demo.sh stop` stops
iOS and the app. Where the app has no root yet, it puts a firmware staged by hand into
the app: the System volume is copied from `/data/local/tmp/idroid/root` (the app is
debuggable, so `run-as` can write its data directory) and a new Data volume is made from
`work/rootfs/private/var`. Every run writes the IOKit registry from
`work/fw/dt/d27ap.dtree` and brings the Data volume's preparation (`fwprep data`) up to
date. It also lifts the child-process limit with `device_config`; that setting is the
device's and stays.
`demo.sh` leaves `files/setup-by-script` beside the root, and the app then boots without
the guide; `files/setup-ignore-space` lets the guide go on without the free storage it
asks for.

Some scripts also read the firmware on the computer, under `work/` (git-ignored):

| Path | What | Used by |
| --- | --- | --- |
| `work/fw/24B156-iPhone14,7/…/dyld_shared_cache_arm64e*` | the shared cache as it is in the IPSW | `scripts/sym.sh`, `scripts/build-gpu.sh` |
| `work/cache/24B156/` | the prepared cache: `build/host/fwprep cache -from CACHE_DIR work/cache/24B156` (`scripts/build-fwprep.sh host` builds it) | `fwprep cache -patch-only` |
| `work/fw/dt/d27ap.dtree` | the phone's device tree | `scripts/boot.sh`, `scripts/demo.sh` |
| `work/rootfs/` | the root file system, unpacked | `scripts/demo.sh` with a staged root |

`fwprep ls`, `fwprep extract` and `fwprep decrypt` read the IPSW's AEA archives and
APFS images on the computer as well; [`ipsw`](https://github.com/blacktop/ipsw) does too.

## Hardware rendering

On a phone whose GPU can do it iOS draws with that GPU: its Metal goes through
[reims-vgpu](https://github.com/steelbrain/reims-vgpu) to Vulkan, and the frames reach
the screen without a copy, at the screen's refresh rate. An app built after
`scripts/gpu-sources.sh` (fetches and patches the sources) and `scripts/build-gpu.sh`
carries the GPU's host and starts it itself; without them, or on a device without such
a GPU, iOS draws on the CPU. What the parts are, how to build, boot, test and measure
is in [gpu/README.md](gpu/README.md).

## The app

`app/` (package `dev.idroid.panel`, plain Java, built without Gradle) shows the panel on
the whole screen, under Android's hidden system bars and around a camera cutout; where
the screen's shape is not the panel's, the panel is as large as fits. There are no
buttons on it: the Android volume keys are the phone's, and with no lock screen the side
button has nothing to do (should iOS turn the panel off, a touch presses it). Swipes from
the screen's edges reach iOS as its own edge swipes (Home, Control Center); Android shows
its bars over the picture for a moment when one starts there.

What iOS plays on its speaker, the app plays (`AudioLink.java`, an `AudioTrack`), while
it is on screen. iOS sets its own volume with the volume keys; Android's media volume
applies on top of it.

While iOS has no picture to show, the panel shows the project's own: an Android robot
with an apple on its belly, iOS inside Android. `BootAnimation.java` animates it (the
robot tips its head open like a lid, the apple hops in), but the animation is switched
off for now (`PanelView.ANIMATE`), because redrawing the screen sixty times a second
takes the processors iOS is booting on. The launcher icon is the same picture;
`tools/gen_logo.py` writes its vectors and `assets/idroid-logo.svg`.

An `.ipa` shared to the app or opened with it from Android ("Install in iOS") is
installed in iOS and shows on the last Home Screen page. `Installer.java` unpacks the
`.app` into an inbox in the root; a daemon inside iOS (`guest/installer`, the launchd job
`dev.idroid.installd`) makes its containers, moves it in and has the app database rebuilt.
Only apps whose code is not encrypted run: an App Store download is encrypted, a build of
one's own is not.

iOS's log: `adb shell run-as dev.idroid.panel cat files/ikernel.log`.

## Development

### Independently signed development app

`scripts/build-dev-apk.sh` builds the complete app as **iDroid Dev**, package
`dev.idroid.panel.local`, alongside the original app. It creates a personal signing
key once under `~/.config/idroid/signing/` and reuses it for every update. Keep both
the keystore and its password file backed up privately; neither belongs in Git.

```sh
source "$HOME/.config/idroid/env.sh"
scripts/build-dev-apk.sh
adb install -r build/apk/idroid-dev.apk
```

The output includes the GPU library, guest Metal bundle, audio driver, firmware
preparer and IPA installer. `--package-only` packages already built native parts.
`IDROID_VERSION_CODE` and `IDROID_VERSION_NAME` can set a build's version.
The Java/JNI namespace stays `dev.idroid.panel`; only the installed package identity
changes. The development app's main component is
`dev.idroid.panel.local/dev.idroid.panel.MainActivity`.

To copy an existing installation's firmware, Data volume and setup preferences
without downloading them again, install the development APK, connect the device,
then run:

```sh
python3 scripts/migrate-app-data.py --serial DEVICE_SERIAL
```

Both applications must be debuggable. The migration stops their runtimes, leaves
the source intact, and refuses to overwrite a destination's established firmware
root. It streams a sparse archive between the two app identities on the phone over
an authenticated loopback connection; `--transport usb` relays it through the Mac
instead. No complete firmware archive is stored on the Mac. Transient kernel state,
development scratch files and top-level logs are excluded. Guest symbolic links
are copied separately without following their absolute or relative targets, since
Android tar rejects some valid iOS links. A separate metadata stream verifies
copied node types/sizes and restores `user.*` xattrs (including
iDroid's guest ownership/mode/flags), while preserving the destination's Android
UID and SELinux labels. Reports are in `build/migration/`.

Use only one iDroid runtime at a time: the panel and audio TCP ports are shared.
The floating Back/Home controls leave the guest its full viewport. Drag either
icon to move the pair; its position is remembered and kept outside Android's mandatory
gesture area. The visible pill is 32dp high with 48dp touch targets. Back simulates iOS's left-edge navigation gesture; apps without a back
stack may have nothing to go back to. Contact edge identity persists through lift.
CPU boots disable QuartzCore asynchronous layers (`CA_DISABLE_ASYNCHRONOUS=1`): their
offscreen-surface pool otherwise asserts during Home transitions on this firmware.

The HONOR/Android 17 GPU path reaches the desktop and Settings, with compute
dispatches running on the Adreno 840. XR10 two-plane storage and texture-view
aliasing, including storage read-modify-write, have independent on-device pixel
tests. Converted 8-bit YCbCr 4:2:0 IOSurface reads and samples also pass independent
Metal reference comparisons on this device. Photos' half-width copy was corrected
by using the physical four-byte RGB plane stride without changing Metal's format
query ABI; full-resolution render/copy tests and Photos now cover the full width.
All three raster-order-group capability selectors
now follow the enabled Vulkan pixel-interlock feature. The inherited color-attachment
selector previously reported support despite the two explicit selectors reporting
none, allowing unsupported composition shaders to be requested.
Neither desktop rendering nor an isolated throughput
test establishes that every app renders correctly or measures scrolling latency. `files/no-gpu`
remains the reversible CPU fallback. See [GPU details](gpu/README.md).

The guest now has native IPv4/IPv6 TCP and UDP sockets, Unix sockets, ancillary
descriptor transfer, interface metadata, basic NECP policy/flow registration and
socket connection events. The app starts a private DNS-SD endpoint backed by
Android's resolver. `IDROID_DNS_PROXY_PATH` redirects iOS's fixed DNS-SD socket
path and selects its legacy resolver instead of an unavailable Mach DNS broker.
On-device tests cover DNS, real external HTTP, and URLSession HTTP/HTTPS under
the normal mobile user in a complete iOS boot, with certificate verification
enabled. Standalone `--scratch` probes lack the running system's trustd/bootstrap
services, so their TLS failure is not a full-system result. Android may also
deny network access to an app UID while that package is force-stopped; start
the app before testing network access through `run-as`.

The virtual BSD stack also publishes an `IONetworkStack` service. Its empty
IOKit-managed interface list lets configd finish InterfaceNamer initialization;
Settings otherwise waits indefinitely in `SCNetworkInterfaceCopyAll`. Android
continues to manage the physical Wi-Fi and radios.

Safari displays HTTP and HTTPS pages through the hardware rendering path after
correcting sandbox-container lookup and Mach port reference queries. The guest address window
is 128 GiB so JavaScriptCore can reserve its 32 GiB aligned Gigacage region;
the old commpage/nesting hole remains protected. Device tests cover that
reservation, mapping bounds, shared-memory copies and fork/exec. Executable
anonymous remaps preserve shared backing, so WebKit's separated writable and
executable JIT aliases see later code writes. Device tests execute late-written
and rewritten code while retaining RX/RW protections and independent copy mappings.
Shared anonymous mappings also retain an exportable backing object from creation;
file-backed exports keep the original inode and offset. Memory-entry regressions
cover creator exit, unlink, re-export, partial final pages and immutable copies.
This restores iconservices' cross-process allocations without rebuilding the
existing icon database or removing user data.
An absent offline dictation inventory caused Safari to repeatedly publish a
dictation-availability notification and exhaust the host's VMA limit. The app
initializes only the missing preference domain with an empty inventory, preserving
all existing domain files. Transferred Mach semaphore rights now share their wait queues and
credits across processes; device lifecycle, atomic wait-and-signal, and churn
tests pass. Safari's rendering stream consequently advances to Metal surface
creation. IOSurface block-element layouts now derive rows from element width
and planar sizes from element height, with checked allocation bounds. Public
Darwin controls and device layout/port-sharing regressions pass. Before a cold
boot, `fwprep graphics-caps` corrects the existing MobileGestalt
`IOSurfaceFormatDictionary` entries for Apple lossless/lossy buffer compression,
which this backend does not implement. It preserves every other cached answer,
file mode, ownership and guest user xattr, and keeps the first original cache.
Actual Safari surfaces then use the supported uncompressed `w30r` format instead
of `&w3r`. A missing cache/question is left alone; after the guest first generates
it, the correction takes effect at the next cold boot.

The fragment compiler omits outputs whose attachment write mask is entirely
disabled, while retaining alpha-to-coverage, framebuffer inputs, private alpha
testing and memory side effects. It keeps the omitted outputs' original types
for link-time Metal ABI validation. Vulkan's physical dual-source limit stays
unchanged. This permits Safari's XR10 composition pipeline without exporting its
unused auxiliary targets. On-device checks cover visible multilingual HTTP and
fresh HTTPS pages, scrolling, and the floating Back/Home controls. Compiled
artifacts use format 626 and semantics 2429 (runtime 2600); first use rebuilds older
shader caches.

The scroll-crash candidate also prunes writes to absent format channels (for example,
alpha-only writes to R32Float), checks the highest live dual-source output location,
and uses real rasterization-order input attachments for the observed PF550
destination-over blend. A proven buffer byte window now avoids invalidating disjoint
render textures sharing its backing. Actual GPU pixel/ordering checks are recorded
in [GPU details](gpu/README.md); desktop and Photos gesture acceptance of this build
is being performed by the user.

The app sets `ASL_DISABLE=1` for the initial launchd process to avoid
libplatform's duplicate-ASL-initialization assertion once real Unix sockets are
available. Kernel stdout/stderr diagnostics remain in `files/ikernel.log`.

Camera.app's foreground entry opens a clearly labelled Android Camera2 bridge
with real front/rear preview and an explicit shutter. Each new JPEG is saved
under `files/camera/`, copied to iOS's `Media/iDroidCamera`, and queued for
Camera.app to import through PhotoKit. Existing photos are not scanned or
overwritten; persistent request outcomes prevent duplicate imports. This is
a host camera interface, not an emulated Apple ISP/AVFoundation device. The
bridge is built by `scripts/build-camera.sh`, included by the development APK
build, and requests Android camera permission only when opened.

```sh
scripts/build-guest.sh      # tests/guest -> build/guest (needs the iOS SDK)
scripts/run.sh --log missing /usr/local/bin/foundation   # one guest program under ikernel
scripts/test-guest.sh       # every self-checking test, guest and host side
scripts/test-audio.sh       # boots iOS, plays a tone in it, and listens for it on the audio link
scripts/boot.sh [options]   # boots iOS as adb's shell user, outside the app
scripts/sym.sh 0x18053efd8  # guest address -> symbol in the firmware's cache
```

Two places on a device can hold the firmware, and the scripts take either
(`IDROID_TARGET`, `scripts/device.sh`): `shell`, the default, is `/data/local/tmp/idroid`,
run as adb's shell user; `app` is the app's own data, reached as the app's user with
`run-as`. One is enough, and the firmware is 28 GB: on a device that has the app's, the
tests run on it, beside the app's system and without ending it:

```sh
IDROID_TARGET=app scripts/run.sh /usr/local/bin/foundation
IDROID_TARGET=app scripts/test-guest.sh
```

There this build's `ikernel` is put into the app's `files/dev` and run from it, with a
scratch directory of its own (`run-as` may execute the app's files, which the app itself
may not): a change needs no new package to be tried. The app's system takes ikernel
options from `files/ikernel.args`, one argument a line, at its next boot.

`scripts/boot.sh` runs the same system from `/data/local/tmp/idroid` as the shell user,
where logs are within reach and any `ikernel` option can be given:

| Option | |
| --- | --- |
| `--log trap,missing,load,vm,path,enter,caller,frames` | what to trace: every trap, unimplemented calls, images, memory, paths, trap entries, callers' stacks; `frames`: once a second, the swaps the display showed and how long each waited |
| `--log-only PROG,…` | restrict detailed logs to these programs, preserving guest environment injection |
| `--only PROG,…` | legacy combined filter: restrict detailed logs and `--guest-env` injection to these programs |
| `--guest-env K=V` | adds to spawned/executed guest environments, limited by `--only` when present (`OS_ACTIVITY_DT_MODE=1` sends os_log to stderr); `-e K=V` sets the initial program's environment |
| `--probe ADDR[:HITS[:REG:OFF]]`, `--poke ADDR=INSN` | log registers at a guest address; patch an instruction |
| `--panel-port N` | the panel link's port (0: none) |
| `--scratch DIR` | where this run keeps its own state (the shared arena), for a guest run beside a booted system on the same root |
| `--gpu SOCKET`, `--gpu-not PROG`, `--gpu-record FILE` | hardware rendering: the GPU's host to carry Metal out ([gpu/README.md](gpu/README.md)); programs that get no GPU; answers from a device's record with no host |
| `--refresh HZ` | the panel's refresh rate (60): how often Core Animation draws at most, and what the app asks this phone's screen for |

Inside the app the same options go, one per line, into `files/ikernel.args`; a guest
program named in `files/ikernel.run` runs instead of launchd.

**The panel link** (`kernel/hostlink.h`) is how the screen leaves `ikernel`: a TCP socket
on 127.0.0.1:27042 served by the process that owns the framebuffer (backboardd). Frames
(when the picture changes, at most 30 a second) and the panel's power state go out;
touches and button changes come in. The app is one client; `tools/panel.py` is another,
for the development machine:

```sh
adb forward tcp:27042 tcp:27042
tools/panel.py swipe 0.5 0.995 0.5 0.3 shot home.png
```

It serves several clients at once, the app among them. A client started before
backboardd is up (some twenty seconds into a boot) reaches nothing and hangs.

**The audio link** is the speaker's way out, a second socket on the next port (27043).
The driver in the phone's audio server (`guest/audio/idroid_audio.c`: an
AudioServerPlugIn with one output device, `Speaker`, the name the firmware's audio
routing knows the built-in speaker by) writes each cycle of mixed sound to
`/dev/idroid-audio`, a device only `ikernel` has; `ikernel` sends it to the link's client:
16-bit stereo at 48 kHz, only while something plays. `tools/panel.py listen out.wav 10`
records it on the development machine. Everything above the driver is the firmware's
own: audio sessions, routes, volume, mixing.

Things that cost time:

- The device's `grep` is toybox's: `a\|b` matches nothing, without a word. `grep -E 'a|b'`
  there (and `-a` on the logs), or pull the file and search it on the Mac.
- `adb shell kill -30 PID` (the host pid of a guest process) writes every guest thread's
  pc and frames to the log; `scripts/sym.sh` names the addresses. It stops the process for
  seconds.
- A guest's stderr and os_log reach the log only with `--log trap`, for the programs
  `--log-only` (or legacy `--only`) names. Prefer `--log-only` when tracing a full
  GPU boot: `--only` also removes injected rendering settings from other programs.
- `scripts/run.sh` under the shell target ends the system booted there (they share the
  directory's arena); a guest run beside a booted system needs `--scratch`, as
  `scripts/test-gpu.sh` and `run.sh` under the app target do it.
- As the app's user, a walk over all of `/proc` takes eight seconds on a phone (every
  other user's process is refused, one by one): `ps -o pid= -u $(id -u)` first.
- A boot that is slow is usually waiting for a daemon that hangs or keeps dying, not
  working: look for what restarts, and for watchdogs at 10, 60, 240 and 300 seconds.
- The first boot of a new Data volume takes minutes (the migration, 49 system apps); with
  the app's window in front it takes three times as long on the emulator, where every
  frame of the progress bar crosses the panel link.
- This firmware's launchd takes its jobs from one cache, `/System/Library/xpc/launchd.plist`
  alone: a plist dropped into a LaunchDaemons directory is ignored. A test that must be a
  job is added to the cache for one boot (`scripts/test-audio.sh`).
- dyld refuses unsigned code in the root; an ad hoc signature (`codesign -s -`) is enough.

`scripts/prepare-data.sh` (run by `run.sh`, `boot.sh` and `demo.sh`) runs `fwprep data` on
the device, which makes what a restore leaves on a device: directories of the Data volume,
the persona manifest, a finished Setup Assistant, the daemons of missing hardware switched
off, and the disk, a sparse image that the firmware's own `newfs_apfs` formats as the APFS
container. The image is what `/dev/disk0s1` reads as (the boot-time `fsck` checks it); the
files themselves live in the root directory. It also switches the lock screen off
(SpringBoard's `SBDontLockEver`, as a managed preference of the user); with
`IDROID_LOCKSCREEN=1` in the environment the phone keeps it.

`tools/fwprep` is the one place each step of the firmware's preparation is written: the
app's install and the scripts run the same code. A new patch of the shared cache's code
goes into `codePatches` in `tools/fwprep/cache.go`; `fwprep cache -patch-only DIR` adds it
to a cache prepared before (`work/cache/24B156`, or a device's
`private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld`).

## Layout

| Path | What |
| --- | --- |
| `kernel/` | `ikernel` (C++20, static, Android arm64) |
| `kernel/entry.S`, `signals.cpp` | entering guest code; the signal path (x18 and TPIDR_EL0 switching) |
| `kernel/loader.cpp`, `commpage.cpp` | shared cache, dyld, executable, initial stack, commpages |
| `kernel/trap.cpp`, `bsd*.cpp`, `mach.cpp` | trap dispatch; BSD calls, sysctl, proc_info; Mach traps |
| `kernel/ipc.cpp`, `mig.cpp` | ports, rights, messages, port sets, timers; MIG routines of kernel objects |
| `kernel/threads.cpp`, `kevent.cpp` | pthreads, the workqueue, semaphores; kqueue, kevent, workloops |
| `kernel/proc.cpp`, `shm.cpp`, `vm.cpp`, `memobj.cpp` | processes; the shared arena and its locks; the guest address space; memory entries |
| `kernel/iokit.cpp`, `iosurface.cpp`, `hostlink.cpp` | IOKit registry and user clients (framebuffer, HID, keybag); IOSurface; the panel link and the audio link |
| `kernel/gen/` | trap and MIG routine names, generated from XNU's tables (`tools/gen_*_names.py`) |
| `fw/` | `isa_census.py` (which instructions the firmware's cache uses) |
| `tools/fwprep/` | the firmware's preparation (Go), on the device and on a computer alike: the images out of the AEA archives, the shared cache (`cache.go`), the IOKit registry from the device tree (`registry.go`), the Data volume (`data.go`); `scripts/build-fwprep.sh` builds it for Android and for this machine |
| `tools/` | also `panel.py` (panel and audio link client), `gen_logo.py` |
| `guest/audio/` | the speaker's driver, loaded by iOS's audio server (built with the iOS SDK, arm64e) |
| `guest/installer/` | the IPA installer's daemon inside iOS (`scripts/build-installer.sh`) |
| `gpu/` | hardware rendering: the GPU's host process, patches to reims-vgpu and metal2vulkan, the Metal bundle's build, tests ([gpu/README.md](gpu/README.md)) |
| `app/` | the Android app |
| `scripts/` | build, run, boot, demo, tests; `device.sh` says where iOS lives on the device (`IDROID_TARGET=shell` or `app`) |
| `tests/guest/` | test programs that run as iOS processes (built with the iOS SDK, arm64e) |
| `tests/host/` | tests of `ikernel`'s own parts, run on the device |
| `site/` | the website, [idroid.run](https://idroid.run/), published to GitHub Pages by `.github/workflows/site.yml` on a push to `main` |
| `spikes/p0probe.c` | checks what a host allows (seccomp traps, PAuth keys, …) |
| `work/` (ignored) | firmware, root file system, prepared cache; under `work/src`, Apple's open sources (for reference; `kernel/gen/` was made from the tables of [xnu](https://github.com/apple-oss-distributions/xnu) at `xnu-12377.1.9`) and the reims-vgpu and metal2vulkan working copies |
| `build/` (ignored) | everything built |

## Legal

iDroid is an independent project, not affiliated with or endorsed by Apple or Google.
iOS and iPhone are trademarks of Apple Inc.; Android is a trademark of Google LLC.

This repository contains no firmware and no code of Apple's. `kernel/gen/` holds names
of system calls and MIG routines taken from the tables in Apple's open-source XNU;
`gpu/bundle/compat/` declares a few calls and records as those sources give them, and
names one class of the firmware's IOGPU framework, for the link.

The Android robot in the app's icon and boot picture is reproduced or modified from work
created and shared by Google and used according to terms described in the
[Creative Commons 3.0 Attribution License](https://creativecommons.org/licenses/by/3.0/).
The apple is the project's own drawing.

## License

Copyright (C) 2026 the iDroid authors (each commit's author, in the git history).

iDroid is free software: you can redistribute it and/or modify it under the terms of the
GNU General Public License as published by the Free Software Foundation, either version 3
of the License, or (at your option) any later version ([LICENSE](LICENSE)). It is
distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even
the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. Each source
file names its license on its first line (`SPDX-License-Identifier`).

As section 7(e) of the GPL allows, the license grants no rights under trademark law to
the name "iDroid" or to the project's picture: a changed version takes a name and an icon
of its own ([TRADEMARKS.md](TRADEMARKS.md)).

Other people's work in the repository and in the app stays under its own license:

- `gpu/patches/` holds changes to reims-vgpu and metal2vulkan, which are their authors'
  under the GNU GPL (version 2 or later) or LGPL (version 3 or later); the patches, and
  `gpu/bundle/compat/` that the bundle's build uses, carry those licenses
  (`GPL-2.0-or-later OR LGPL-3.0-or-later`). The app carries the two built from their
  sources at the commits `scripts/gpu-sources.sh` pins, with these patches.
- `tools/fwprep/aea/` is blacktop's, under the MIT license
  ([its LICENSE](tools/fwprep/aea/LICENSE)).

Contributions are under the license of the files they change, signed off under the
Developer Certificate of Origin: [CONTRIBUTING.md](CONTRIBUTING.md).
