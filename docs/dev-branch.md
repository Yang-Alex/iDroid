# Development branch

Local features and the device evidence recorded before the main synchronization. Revalidate
the integrated build on a device; the merge workflow is in [upstream-sync.md](upstream-sync.md).

## Independently signed development app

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
remains the reversible CPU fallback. See [GPU details](../gpu/README.md).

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
artifacts use format 627 and semantics 2430 (runtime 2601); first use rebuilds older
shader caches.

The scroll-crash candidate also prunes writes to absent format channels (for example,
alpha-only writes to R32Float), checks the highest live dual-source output location,
and uses real rasterization-order input attachments for the observed PF550
destination-over blend. A proven buffer byte window now avoids invalidating disjoint
render textures sharing its backing. Actual GPU pixel/ordering checks are recorded
in [GPU details](../gpu/README.md); desktop and Photos gesture acceptance of this build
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
