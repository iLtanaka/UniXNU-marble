# MarbleDisplay: boot arguments and boot-image settings

Stage: GopFramebuffer's owned `IOMobileFramebufferLegacy` backend, **CPU copy only**. CoreAnimation's CPU renderer
draws into the ABL continuous-splash framebuffer; every accepted swap is copied by `NativeLegacyDisplay.cpp` into the
GOP framebuffer. There is no GPU presenter and no DPU register programming, so `dpu-scanout` and `fb-gpu` are off.

The defconfig (`configs/marble_ios27_display_defconfig`) only selects the kernel side
(`CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y`). The arguments below belong to the boot image (`unixnu bootimg` / the payload
command line); they are not in `board.toml [payload].kernel_args` yet.

## Required (CPU copy path)

Add these to the existing marble root/data arguments (`-v serial=3 debug=0x14e cpus=1 use_contiguous_hint=0
kt_fixed_zones=120 -no_slto_panic`, plus the UFS/data arguments of the stage being booted):

| Argument | Why |
| --- | --- |
| `offline-mobile-graphics-load=1` | `bsd_init` loads `com.apple.iokit.IOMobileGraphicsFamily` with `OSKextLoadKextWithIdentifier`; the original class and its IOSurface peers must exist before the probe. Also gates `offline-legacy-register` (the probe only runs when the load returned 0). `patches/xnu-12377/offline-component-load-probes.patch` |
| `offline-legacy-register=1` | Runs `native_legacy_display_probe()`: allocates the owned subclass, initializes it, and parks it for the late probe. |
| `offline-legacy-phase=4` | Late probe creates the `NativeGOPFramebuffer` nub from `PE_current_console`, publishes the `gop-display` node under `/arm-io` with `device_type = "display-subsystem"`, probes/attaches/starts the display. `NativeLegacyDisplay.cpp:512-516,534,685-695` |
| `offline-legacy-gop=1` | `startHardware()` maps the GOP framebuffer (`mapDeviceMemoryWithIndex(0)`) and installs the default IOSurface. Without it `startHardware` returns false. `NativeLegacyDisplay.cpp:991-1027` |
| `offline-legacy-pm=1` | Installs the logical PM driver (`PMinit`/`registerPowerDriver`); `logicalPM` is required by `validateSwap` and `kickOnce`. `NativeLegacyDisplay.cpp:531-556,605,913` |
| `offline-legacy-validate=1` | `validateSwap` accepts a full-screen (0,0,w,h), single-layer, non-planar BGRA or half-float surface. `NativeLegacyDisplay.cpp:904-946` |
| `offline-legacy-transfer=1` | `kickOnce` performs the copy into the boot framebuffer. `NativeLegacyDisplay.cpp:602-606,732-765` |
| `offline-legacy-cpu-present=1` | Lets a copied frame retire (`retireSwap` requires `offline-legacy-retire=1` or this); without it swaps are copied but never completed and the compositor stalls. `NativeLegacyDisplay.cpp:793-802,806-814` |
| `vsync=60` | Free-running work-loop vsync tick at 60 Hz; without a tick the render server never receives the display's vsync message. Panel is 120 Hz but the first stage uses 60 to halve the CPU copy load. `NativeLegacyDisplay.cpp:106-115,443-468` |

`fb-bgra=1` is **not** a GopFramebuffer argument: it is read only by the AdrenoMetal plugin (`NativeAdrenoMetalPlugin.mm`)
to force the render server's framebuffer format. AdrenoMetal is not linked in this stage, so the flag has no effect.
The CPU copy path already converts half-float `'RGhA'` surfaces to BGRA rows (`NativeLegacyDisplay.cpp:718-731`).

## Optional / diagnostic

| Argument | Effect |
| --- | --- |
| `offline-legacy-unit-scale=2` | Publishes `/chosen` `display-scale=2` and `display-rotation=0` (logical points = scanout pixels / 2; 540x1200). Values 1..3; only with `offline-legacy-phase=4` and the expected GOP. Unverified for 1080x2400. |
| `vsync-fixed=1` | Reports the refresh properties' maximum interval equal to the minimum (one fixed rate) to the render server. |
| `offline-mobile-graphics-client=1` | Opens the display through a kernel user client as a lifecycle probe (the patch's `native_mobile_graphics_client_probe`); diagnostic only. |
| `fb-diff=1` | Differential 64-byte-block copy; off by default (on sheng it read the whole source every frame and was not faster). |
| `usblog=2` | Existing marble polled CDC-ACM kernel log (package/MarbleUsbLog.c); the only way to read `marble-fb:` / `NativeLegacyDisplay:` lines on this device. |
| `usblog=1` | Read-only USB probe (existing board argument). |

Keep off: `dpu-scanout` (absent or 0), `fb-gpu` (absent or 0), `native-ufs-smmu-takeover` is unrelated to this stage
and must not be enabled for display (CPU mode needs no SMMU window).

Suggested composite line for the data stage boot image:

```
-v serial=3 debug=0x14e cpus=1 use_contiguous_hint=0 kt_fixed_zones=120 -no_slto_panic
native-source-storage=1 native-ufs-part=rootfs2 native-ufs-root=1 usblog=2
offline-mobile-graphics-load=1 offline-legacy-register=1 offline-legacy-phase=4
offline-legacy-gop=1 offline-legacy-pm=1 offline-legacy-validate=1
offline-legacy-transfer=1 offline-legacy-cpu-present=1 vsync=60
```

## Boot image / payload settings

- **No ADT display node is required for this path.** The probe creates the framebuffer nub at runtime from
  `PE_current_console()` and attaches a `/arm-io` `gop-display` node with `device_type = "display-subsystem"`.
  The existing `[payload.adt]` (iPhone17,1 chip-id/board-id, `vmm-present=1`, `kernel-ctrr-to-be-enabled=0`) stays.
- **No geometry setting is required.** Width/height/depth/rowBytes come from the UEFI GOP: marble's
  `marblePkg/marble.dsc:64-65` sets 1080x2400x32, so `v_rowBytes = 1080*4 = 4320`. `startHardware` rejects a
  `v_rowBytes < width*4` or rotated mode. `board.toml`'s payload placement is unchanged: the payload lives at
  `0xA8000000-0xB2000000`, below the Display Reserved region.
- **Splash framebuffer:** `0xB8000000`, length `0x02B00000`, `WRITE_THROUGH_XN` in
  `uefi-marble/Binaries/marble/RawFiles/uefiplat.cfg:33` (same entry in `MemoryMapLib.c:31`). The panel scans it out
  by itself; the ABL leaves the display interface bound, which is what this CPU-copy stage relies on.

## Caveats

- The kernel text console still renders into the same framebuffer. The reference board pauses it from
  `native_legacy_prepare_scanout`/`boot_progress_*`; this stage's generated support stub returns 1 without pausing, so
  console output can paint over the GUI (and panics still show). Whether QuartzCore/backboardd stops the console on
  iOS 27 through another path is unverified.
- `offline-legacy-unit-scale` is a display-policy hint only; it does not scale the copy. The compositor must render at
  the logical size the OS selects.
- The default surface from `native_legacy_default_surface_create` is a RAM IOSurface with stride aligned to 128 bytes
  (1080x2400 -> 4352), not the panel memory; the CPU copy row-copies into the 4320-byte GOP stride.
