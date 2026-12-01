# MarbleDisplay: HakiOS DPU scanout on UniXNU (iOS 27, xnu-12377)

Status: **plan only**. No `package/MarbleDisplay` code was added. GopFramebuffer
already implements the HakiOS 0107 direct-scanout algorithm itself, and the one
board-level hook it calls (`native_ufs_dpu_map`) already exists in MarbleUfs.
GopFramebuffer exposes no hook through which a board package can supply the
DPU register backend, so deliverable 2's condition is not met; see §6.

Evidence marks:
- **[O]** observed by reading a file; citations are path:line relative to the
  roots below unless absolute.
- **[G]** inferred or remembered, not verified in this session.

Roots used in citations:
`/home/tatsuki/projects/UniXNU-dev` (UniXNU), `/home/tatsuki/projects/UniXNU-sheng`
(sheng reference board), `/home/tatsuki/projects/UniXNU-marble-dpu` (this
worktree), `/home/tatsuki/projects/ios-sweet` (HakiOS source patches and
NOTES.md), `/home/tatsuki/projects/marble-pmos/kernel-rebase/linux` (mainline
Linux tree), `/home/tatsuki/projects/marble-kernel-build/marble` (downstream
5.10).

Every claim about marble hardware that is not read from a file is [G]. The user
attests (2026-12-01) that the HakiOS DPU patches 0106-0109 work 100% on marble;
that attestation is the only evidence that the running phone behaves this way.

## 0. Verdict

1. GopFramebuffer's `NativeLegacyDisplay` contains a complete direct DPU scanout
   path (`dpu-scanout=2`): it owns the MDP mapping, the four surface slots, the
   IOVA mapping call, the VIG0/VIG1 address+stride writes and the CTL0 flush.
   This is a port of HakiOS 0107, not a missing feature. [O]
   `UniXNU-dev/drivers/GopFramebuffer/NativeLegacyDisplay.cpp:281-341,365,680-693`
2. The only board-owned piece of that path is the display-bank stage-1 window:
   `native_ufs_dpu_map()` / `native_ufs_dpu_state`, weakly imported by
   GopFramebuffer and already implemented in this worktree's MarbleUfs. [O]
   `NativeLegacyDisplay.cpp:81-82,305-306,365`;
   `UniXNU-marble-dpu/package/MarbleUfs/NativeUfs.cpp:1745-1761`
3. That implementation cannot work on marble as it stands: it surveys the
   **sheng** display stream IDs (0x1c00/0x1c02), while marble's display
   controller uses **0x2800 with mask 0x402** (SIDs 0x2800 and 0x2802). The
   survey therefore never finds the bank, `native_ufs_dpu_state` becomes
   `0xdead0001`, and GopFramebuffer's `startDirect()` refuses to enable. [O]
   `NativeUfs.cpp:1437-1457,1477-1483,1730-1731`;
   `linux/arch/arm64/boot/dts/qcom/sm8450.dtsi:3823`;
   `ios-sweet/xnu/patches/0106-sweet-dpu-smmu-probe.patch:27,73-96`;
   `0107-sweet-dpu-scanout.patch:13`
4. No board package can fix or replace the register backend: GopFramebuffer
   hardcodes the MDP base, pipe list, boot IOVA and boot stride, and offers no
   weak hook for geometry, VIG selection, contiguous-physical fallback or
   vblank. [O] `NativeLegacyDisplay.cpp:303-307,334-339,459-468`

## 1. What GopFramebuffer provides on iOS 27

### 1.1 OS-facing surface

`NativeLegacyDisplay` is an owned subclass of the original
`IOMobileFramebufferLegacy` class of the iPadOS 27 (24A446) fileset. The class
layout, vtable slots and pointer-authentication diversities come from the
reviewed fixture `legacy-display-24A446.json`; sheng's builder generates the
header and links the late archive `libNativeLegacyDisplay.late.a`. [O]
`UniXNU-sheng/scripts/build-gop-legacy-display-27.py:1-35,881-889`;
`docs/porting/display.md:33-68`

The display is published through the original family's registration path, and
the default framebuffer surface is created through the original IOSurfaceRoot
factory (`native_legacy_default_surface_create`); the board supplies that
adapter. [O] `docs/porting/display.md:65-68`;
`UniXNU-sheng/package/LegacyDisplayProbe.cpp` (the reference adapter)

### 1.2 CPU scanout of the GOP buffer

Frames are copied into the firmware framebuffer obtained from
`PE_current_console` (`bootMapping`), with full or differential 64-byte-block
stores; half-float frames are converted to BGRA rows first. [O]
`NativeLegacyDisplay.cpp:192-193,700-760`;
`NativeLegacyRequest.h:8-40,147-185`

### 1.3 Direct DPU scanout (the HakiOS 0107 equivalent)

- Gated by boot arg `dpu-scanout` >= 2, a weak `native_ufs_dpu_map` symbol, a
  successful `native_ufs_dpu_state` (bit 31 set) and `primary`. [O]
  `NativeLegacyDisplay.cpp:304-307`
- Maps `0xae01000` for `0x8f000` bytes (the MDP block inside MDSS). [O]
  `NativeLegacyDisplay.cpp:307`; `linux/.../sm8450.dtsi:3833-3834`
- Four slots, at most 32 MiB each; the surface's 4 KiB pages are passed to
  `native_ufs_dpu_map(slot, pages, count)`, which returns the IOVA base. [O]
  `NativeLegacyDisplay.cpp:285-287,342-369`;
  `NativeUfs.cpp:344-345,1745-1761`
- Flip = write SRC0_ADDR (+0x14) and YSTRIDE0 (+0x24) for **both** VIG0
  (0x4000) and VIG1 (0x6000), then CTL0 FLUSH (+0x18) = 0x3. [O]
  `NativeLegacyDisplay.cpp:303,334-339`
- Only 8-bit BGRA (`'BGRA'`, `'&BGA'`) is eligible; half-float always takes the
  GPU/CPU copy path. [O] `NativeLegacyDisplay.cpp:124-130,680-681`
- A pending latch is waited for asynchronously by `latchTimer` (500 us polls);
  a new direct flip is refused while a latch is in flight and the swap falls
  back to the copy path. [O] `NativeLegacyDisplay.cpp:680-695,417-430`

### 1.4 GPU handoff

The `NativeGOPWire.h` ABI (mode/present/wait/complete, scanout RW memory) and
the `fb-gpu=1` presenter let a privileged GPU client copy a frame and complete
the swap. The display waits for Adreno fences through weak
`native_adreno_fences` / `native_adreno_fences_detail`; with neither linked it
treats the frame as complete immediately. [O]
`NativeGOPWire.h:1-25`; `NativeLegacyDisplay.cpp:62-63,379-383`;
`NativeGOPPresenter.cpp:1-90`; `README.md:5-9`

### 1.5 Vsync and refresh

Vsync is a **free-running work-loop timer** at boot arg `vsync=<Hz>` (0/absent
turns it off); it sends the original family's vsync notification and publishes
`IOMFBDisplayRefresh`. The weak `native_legacy_refresh_hz()` lets a board
answer a different constant. There is no frame-start alignment and no panel IRQ.
[O] `NativeLegacyDisplay.cpp:112-115,443-468,575-586`

### 1.6 What it does not do

- No DPU SSPP/mixer/INTF initialisation; it assumes ABL/UEFI left VIG0 (and
  possibly VIG1) bound to the interface and configured for the panel mode. [O]
  comment at `NativeLegacyDisplay.cpp:282-284`; HakiOS relies on the same
  handover, `0107...:11-19`
- No boot-state validation (HakiOS checks VIG0 address/size/stride against the
  firmware framebuffer before enabling). [O] `0107...:41-49` vs
  `NativeLegacyDisplay.cpp:304-320`
- No crop/`SRC_XY` write; full-screen surfaces at (0,0) only. [O]
  `NativeLegacyDisplay.cpp:334-339`; HakiOS writes `SRC_XY` at +0x08,
  `0107...:70-72`
- No contiguous/low-4-GiB allocation policy (HakiOS 0108) and no physical-
  address direct flip (HakiOS 0107 uses PA; GopFramebuffer uses an IOVA). [O]
- No real vblank (HakiOS 0109). [O]

## 2. Marble display-controller facts and register addresses

Marble's DT is a placeholder that includes `sm8475.dtsi` (SM8450 family) and
declares `qcom,sm7475`/`qcom,sm8475`; the display controller is
`qcom,sm8450-dpu`, i.e. DPU 8.1. [O]
`linux/arch/arm64/boot/dts/qcom/sm8475-xiaomi-marble.dts:1-30,517-542`;
`sm8450.dtsi:3832-3834`;
`linux/drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_8_1_sm8450.h:66-101`

| What | Address / offset | Source |
| --- | --- | --- |
| MDSS block | `0x0ae00000`, 0x1000 | [O] `sm8450.dtsi:3792-3794` |
| MDP block | `0x0ae01000`, `0x8f000` | [O] `sm8450.dtsi:3833-3834`; `0106...:32-33` |
| VIG0 / VIG1 / VIG2 / VIG3 | `0x4000 / 0x6000 / 0x8000 / 0xa000` | [O] `dpu_8_1_sm8450.h:68-98`; `0106...:40` |
| DMA0..DMA3 | `0x24000 / 0x26000 / 0x28000 / 0x2a000` | [O] `dpu_8_1_sm8450.h:100-110`; `0106...:40` |
| SSPP SRC_SIZE / SRC_XY / SRC0_ADDR / YSTRIDE0 | `+0x00 / +0x08 / +0x14 / +0x24` | [O] `dpu_hw_sspp.c:21-29`; `0106...:40-41` |
| CTL0 (and CTL1..5 at +0x1000) | `0x15000`, len 0x204 | [O] `dpu_8_1_sm8450.h:38-62` |
| CTL_LAYER0 / CTL_TOP / CTL_FLUSH / CTL_START | `+0x00 / +0x14 / +0x18 / +0x1c` | [O] `dpu_hw_ctl.c:25-27`; `0106...:58` |
| INTF1 (DSI) | `0x35000`, len 0x300 | [O] `dpu_8_1_sm8450.h:321-322` |
| INTF_TIMING_ENGINE_EN / HSYNC_CTL / VSYNC_PERIOD_F0 / FRAME_LINE_COUNT_EN / FRAME_COUNT / LINE_COUNT | `+0x000 / +0x008 / +0x00c / +0x0a8 / +0x0ac / +0x0b0` | [O] `dpu_hw_intf.c:17-50`; `0109...:10-16` |
| apps SMMU | `0x15000000`, len 0x100000 | [O] `sm8450.dtsi:5476-5478`; `0106...:34` |
| MDSS display SID | `0x2800`, mask `0x402` (SIDs 0x2800 and 0x2802) | [O] `sm8450.dtsi:3823`; `0106...:27,73-96`; `0107...:13` |
| Splash framebuffer | `0xb8000000`, reserved `0x02b00000`, 1080x2400 stride 4320 | [O] `uefi-marble/Binaries/marble/RawFiles/uefiplat.cfg:33`; `ios-sweet/NOTES.md:222,491`; [G] current UEFI still reports 4320 |

Variance from the sheng reference: sheng declares MDSS SID `0x1c00` mask
`0x2`; marble declares `0x2800` mask `0x402`. This is the concrete reason the
existing MarbleUfs survey misses the bank. [O] `sm8550.dtsi:4081`;
`NativeUfs.cpp:1437-1457`

## 3. Which HakiOS pieces are needed on top of GopFramebuffer

### 0106 — DPU/SMMU probe

Read-only diagnostic; not required for scanout. It is still valuable as the
preflight that names the bank and the SID on a new boot, and it is the source of
the marble facts above (0x2800, context bank 3, SCTLR=0xe0). [O]
`0106...:21-100`

Port need: none for function. A board package would only re-add a probe; the
existing `dpu=2`/`dpu=3` sheng probe (`UniXNU-sheng/package/DisplayTimingProbe.cpp:1-161`)
is the same idea and is not in this worktree.

### 0107 — scanout (VIG0 flip)

Already in GopFramebuffer (see §1.3). Remaining differences for marble:

| HakiOS 0107 | GopFramebuffer | Consequence for marble |
| --- | --- | --- |
| Writes VIG0 only, validates address/size/stride against the splash first | Writes VIG0 and VIG1, no validation | If ABL left only VIG0 active, harmless; if VIG1 is bound with a right-half crop, it may also need the same base; unverified [G] |
| Uses the surface physical address, below 4 GiB | Uses an IOVA from `native_ufs_dpu_map`, needs SMMU writes (`native-ufs-smmu-takeover=1`) | The extra dependency is the only path in GopFramebuffer; HakiOS's path avoids SMMU entirely [O] |
| Writes `SRC_XY` crop | Does not | Full-screen (0,0) only; fine for the compositor, not for windows [O] |
| Waits up to 40 ms for the flush to clear | Asynchronous 500 us latch poll, refuses new flips while pending | Behavioural difference; sheng-proven, marble-unverified [O] |
| Restores the splash address/stride on failure | `directToBoot()` uses hardcoded `0xb8000000` + **`0x2fa0`** | `0x2fa0` is 12192; marble's stride is 4320, so the fallback/blank path would scan garbage [O] `NativeLegacyDisplay.cpp:303`; [G] effect |

### 0108 — scanout pool

Not needed if the SMMU window works: GopFramebuffer maps arbitrary 4 KiB pages
into its 32 MiB slots, so surfaces need not be contiguous. [O]
`NativeLegacyDisplay.cpp:342-365`; `0108...:9-19`

**Do not copy HakiOS's pool addresses to marble.** 0108 places the pool at
`0xa7400000-0xb7ffffff`, but UniXNU marble reserves `0xa8000000-0xb8000000` as
the "Kernel" region and loads the payload at `0xA8000000-0xB2000000`. Reusing
those addresses would corrupt the boot payload. [O] `0108...:16-19`;
`UniXNU-marble-dpu/board.toml:60,97-98,108`;
`uefi-marble/Binaries/marble/RawFiles/uefiplat.cfg:32-33`

If SMMU translation is unavailable (Gunyah traps the writes), the alternative is
the HakiOS physical-address design: contiguous surfaces below 4 GiB + direct PA
flip. That requires a GopFramebuffer change or a new board hook; see §6.

### 0109 — real vblank

Not present in GopFramebuffer. HakiOS reads INTF1's timing engine, frame counter
and line counter, measures the panel rate, and schedules the vsync timer just
after a real frame start (every N-th frame so CoreAnimation sees ~60 Hz on a
120 Hz panel). [O] `0109...:9-90`

GopFramebuffer's only timing hook is the constant-returning
`native_legacy_refresh_hz()`; the timer phase cannot be steered from a board
package. Porting 0109 needs a GopFramebuffer hook (e.g. a weak
`native_legacy_vblank_next_us(uint32_t fallback)` called from `vsyncTick()`), or
direct code in GopFramebuffer. [O] `NativeLegacyDisplay.cpp:112-115,443-468`

## 4. Hook / ABI inventory

### Weak imports GopFramebuffer expects from the board

| Symbol | Purpose | Present in this worktree? |
| --- | --- | --- |
| `native_ufs_dpu_map(slot, pages, count)` | map a surface into the display bank's stage-1 window, return IOVA | Yes, MarbleUfs [O] `NativeUfs.cpp:1747` |
| `native_ufs_dpu_state` | bit 31 = window ready | Yes, MarbleUfs [O] `NativeUfs.cpp:1736` |
| `native_adreno_fences`, `native_adreno_fences_detail` | wait for the GPU before flipping | No (no Adreno component on marble) [O] `board.toml:1-120`, `configs/marble_ios27_root_defconfig` |
| `native_legacy_refresh_hz()` | board refresh policy | No strong override [O] `NativeLegacyDisplay.cpp:114` |

### Strong board glue GopFramebuffer requires (not weak)

`native_legacy_display_allocate`, `native_legacy_prepare_scanout`,
`native_legacy_gop_mapping_observed`, `native_legacy_registration_observed`,
`native_legacy_swap_stage`, `native_legacy_client_enter/observed`,
`native_legacy_frame_*`, `native_legacy_surface_*`,
`native_legacy_transfer_observed`, `native_legacy_retirement_observed`,
`native_legacy_pm_observed`, `native_legacy_vsync_notify/observed`,
`native_legacy_direct_snapshot`, and the original-family bindings. The reference
implements them in `UniXNU-sheng/package/LegacyDisplayProbe.cpp` plus
`LegacyDisplaySupport27.cpp` and `scripts/build-gop-legacy-display-27.py`.
[O] `NativeLegacyDisplay.cpp:25-121`; `LegacyDisplayProbe.cpp:18-115,485-660`;
`build-gop-legacy-display-27.py:881-889`

Without that glue, GopFramebuffer does not even link as a kernel archive; the
marble repo has neither the sources, the ABI fixture, nor the build script. [O]
`UniXNU-marble-dpu/board.toml:1-120`, `configs/marble_ios27_root_defconfig:1-20`,
`scripts/build-marble-ufs.py`

### Hooks that do not exist (and would be needed for a true board backend)

1. DPU base / MDP size / pipe list (hardcoded `0xae01000`, `0x8f000`,
   `{0x4000,0x6000}`). [O] `NativeLegacyDisplay.cpp:303,307`
2. Boot framebuffer IOVA/stride and boot-state validation (hardcoded
   `0xb8000000`/`0x2fa0`). [O] `NativeLegacyDisplay.cpp:303`
3. Physical-address scanout / contiguous pool fallback. [O] absence
4. Crop/`SRC_XY` reporting (full-screen only today). [O]
   `NativeLegacyDisplay.cpp:334-339`
5. Vblank phase / real frame counter. [O] §3/0109

## 5. Minimum change that would make the existing path try on marble

This is the only change justified by the code read here, and it is **not** a new
board package. In `package/MarbleUfs/NativeUfs.cpp` the display survey compares
against sheng's SIDs:

- `NativeUfs.cpp:1457` — `0x1c00U + 2 * k` must become marble's `0x2800U + 2 * k`.
- `NativeUfs.cpp:1437-1438,1730-1731` — the comments and the state-array layout
  description must say `0x2800`/`0x2802` and mask `0x402`.

Everything else stays as-is: the survey is read-only; `dpuEnable()` still runs
only with `native-ufs-smmu-takeover=1` and `dpu-scanout` set, both default off;
GopFramebuffer still requires `dpu-scanout=2` and `native_ufs_dpu_state >> 31`.
[O] `NativeUfs.cpp:1474-1483,2908-2913`; `NativeLegacyDisplay.cpp:304-307`

I did **not** apply this change: the storage archive is part of the verified UFS
root path, and no hardware or CI was available to test the DPU result. [G]

## 6. Decision on deliverable 2, and what a board backend would need

The condition "GopFramebuffer has a clear hook for a board scanout backend" is
**not met** beyond the SMMU map, which is already implemented:

- The register backend is inside GopFramebuffer, not pluggable. [O] §4
- The SMMU map hook already exists and is buggy only in its SID. [O] §5

Therefore no `package/MarbleDisplay/*.cpp`, no
`scripts/build-marble-display.py`, and no defconfig/board.toml wiring were
added. Current boots are unchanged.

If a genuine board backend package is still wanted, this is the minimum set of
changes, all gated by a new default-off boot arg (`marble-dpu=1`):

1. **GopFramebuffer** (outside this worktree, must be coordinated):
   add weak board hooks for geometry/validation, e.g.
   `native_legacy_scanout_geometry(struct {uint64_t phys; uint32_t stride, width, height;})`
   called before `startDirect()`, and optionally
   `native_legacy_vblank_next_us(uint32_t fallback)` called from `vsyncTick()`.
   Do not hardcode `0x2fa0`; use `PE_Video.v_rowBytes`.
2. **package/MarbleDisplay/MarbleDpu.cpp**: the PIO backend — map MDSS
   `0x0ae00000`; verify VIG0's SRC_SIZE/SRC0_ADDR/YSTRIDE against the GOP;
   program VIG0 only (marble's ABL evidence is VIG0, not the sheng pair);
   write `SRC_XY`; flush CTL0 bit 0; restore the splash on failure; expose
   `native_ufs_dpu_map`/`native_ufs_dpu_state` or keep them in MarbleUfs.
   Reading 0109 INTF1 is part of the same file if a vblank hook is added.
3. **scripts/build-marble-display.py**: compile that file into
   `build/marble-display/libMarbleDisplay.a`, modeled on
   `scripts/build-marble-ufs.py:1-140`, and add the archive to
   `CONFIG_XNU_EXTRA_LD_ARCHIVES` and `board.toml [kernel].archives`.
4. **Board glue**: still required for GopFramebuffer to start at all
   (`LegacyDisplayProbe.cpp`/`LegacyDisplaySupport27.cpp` equivalents and the
   24A446 ABI fixture). This is the largest missing item and is independent of
   the DPU.
5. **defconfig**: `CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y`, the display archive,
   and boot args `marble-dpu=1 dpu-scanout=2 native-ufs-smmu-takeover=1
   vsync=120`; keep `fb-gpu` off (no Adreno 725 driver in this board).

## 7. Open questions (all unverified on hardware)

- **Gunyah SMMU writes.** MarbleUfs already warns that apps-SMMU writes may be
  trapped by the hypervisor; the DPU stage-1 path needs them. [O]
  `NativeUfs.cpp:325-335,522-527,1474-1476`; [G] outcome on marble.
- **One pipe or two.** HakiOS 0107 drives VIG0 only; GopFramebuffer drives
  VIG0+VIG1 and assumes VIG1's boot source-x is the right half. Marble's ABL
  configuration is unverified. [O] `0107...:13`; `NativeLegacyDisplay.cpp:282-284`
- **Boot stride.** GopFramebuffer's 0x2fa0 does not match marble's observed 4320.
  The direct flips pass the surface stride, so they may still work, but
  `directToBoot()`/blank frames would not. [O] `NativeLegacyDisplay.cpp:303`;
  `ios-sweet/NOTES.md:222,491`
- **Half-float compositor.** iPadOS 27's render server presents `'RGhA'` once
  Metal is active; direct scanout accepts only 8-bit BGRA. Without an Adreno
  client on marble, half-float frames take the CPU conversion and never reach
  the DPU path. Whether marble's QuartzCore presents BGRA on this image is
  unknown. [O] `NativeLegacyDisplay.cpp:124-130,680-681`; `README.md:5-9`
- **Ordering.** GopFramebuffer checks `native_ufs_dpu_state` once at start; if
  the display starts before MarbleUfs's survey, direct scanout stays off for the
  boot. The reference starts display work from a late probe after storage
  (`LegacyDisplayProbe.cpp:543,630-660`), but marble's ordering is unverified.
  [O] `NativeLegacyDisplay.cpp:304-306`; [G] ordering
- **32-bit pipe addresses.** Marble's DPU registers are 32-bit; the SMMU window
  at 0x10000000 avoids the >4 GiB allocation problem, but the boot IOVA
  0xb8000000 must remain identity-mapped (MarbleUfs keeps two 1 GiB identity
  blocks). [O] `NativeUfs.cpp:344-345,1469-1472`
- **Provenance.** The HakiOS patch comments say "SM8450 DPU 8.1" and were
  developed in the "sweet" tree; the user states they run on marble. The SID
  (0x2800) and the sm8475 DT support that, but no boot log from this session
  confirms it. [O] `0106...:26-34`; `0107...:11-19`; [G] user attestation
