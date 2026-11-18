# MarbleUfs — ShengUfs fork for marble (SM7475)

Upstream: `https://github.com/UniXNU/ShengUfs.git` at
`57f031c99d7f69ffa611626bebaeab0731e93254` (the UniXNU-sheng submodule pin),
fetched and copied into this device repository as a board-owned component
(cupid's `package/Sm8450Ufs` precedent). It is not a UniXNU catalog component:
`scripts/build-marble-ufs.py` (device scripts, assembled into the build tree by
`scripts/unixnu/tree.py`) compiles it into `build/marble-ufs/libMarbleUfs.a`,
which `configs/marble_ios27_defconfig` force-loads.

## Changes against upstream

1. **GCC UFS block transcribed for SM8450-family** (`GccUfs.h`): GDSCR 0x87004
   (no separate UFS_MEM PHY GDSC exists), branches axi 0x87018 / ahb 0x87020 /
   tx_symbol_0 0x87024 / rx_symbol_0 0x87028 / unipro 0x87064 / ice 0x8706c /
   phy_aux 0x870a4 / rx_symbol_1 0x870c0 / aggre 0x870d4, BCR 0x87000 and
   clkref 0x9c000, every offset cited to `gcc-sm8450.c` of the pmOS kernel
   tree (SM7475 resolves to the gcc-sm8450 driver, gcc-sm8450.c:3407-3410).
   `inspect()` (probe=2) maps the 0x87xxx block and the clkref page, drops the
   SM8550 UFS_MEM PHY GDSCR map and also dumps the BCR/ICE/clkref/aggre/
   rx_symbol_1 registers.
2. **Apps-SMMU stream 0xE0.** `ufsStreamId()` defaults to 0xE0 (marble vendor
   FDT `iommus = <&apps_smmu 0xe0 0x0>`, live.dts:11403; mainline
   sm8450.dtsi:5818), accepts `native-ufs-stream=<hex>`, and feeds both
   `smmuBypassStream` call sites and the probe=7 SMR match diagnostic.
   Device-tested at 0xE0 on this phone by the MiLacy fork (2026-10-31).
3. **Every SMMU write behind `native-ufs-smmu-takeover=1`, default OFF.**
   XNU runs at EL1 under Gunyah, which may trap apps_smmu writes, and HakiOS
   booted this phone with zero SMMU programming (the firmware leaves stream
   0xE0 mapped by an exclusive translating SMR, bank 2). With the flag off the
   transport maps the SMMU read-only (address-width checks, diagnostics) and
   issues DMA through the firmware mapping; the WiFi stream block
   (`wifi=2`+) and `dpu-scanout` rides behind the same flag. With the flag on
   the SmmuTakeover planner accepts the firmware's exclusive translating bank,
   scans the full context-bank range (the firmware bank can be far below the
   top eight) and disables the context before reusing it as bypass — the
   MiLacy device-tested takeover, ported from their fork.
4. **Compatible match `qcom,sm7475-ufshc`** (sm7475.dtsi:46).
5. **Probe-only build fixes.** `timerTicks()` and `native_ufs_read_ticks` moved
   out of the `NATIVE_VERIFIED_BLOCK` guard (the read path uses them in every
   build; found by the MiLacy fork). The completion interrupt additionally
   requires `native-ufs-irq=1` (default OFF): the IRQ path was qualified on
   sheng's SPI 265, marble's routing is unconfirmed, so the default build polls.
6. **Root partition GPT name from `native-ufs-part`** (default "userdata", the
   name measured on this phone 2026-10-31), used by `findRootLayout`.

Everything else is upstream at the pinned revision. The UFS host (0x1d84000 /
0x3000), GCC (0x100000), apps SMMU (0x15000000/0xd0000) and IRQ (GIC SPI 265
level-high, Linux reports 297) windows match SM8550 unchanged; the PHY
(0x1d80000/0x2000, sm8475.dtsi:40-58) is never programmed — the driver adopts
the firmware's controller/link state.

## Host tests

The upstream suite in `tests/` runs on the host (see
`tests/check_root_path_host.py`; on this Linux box clang 21 rejects the
untouched upstream `RootWindowRead.cpp` at its `UINT64_MAX` initializer —
pre-existing, unrelated to this fork). Two tests carry the marble semantics:
`SmmuTakeover.cpp` asserts the full context-bank scan (eight blocked banks
continue to the ninth, every bank blocked still refuses) and the
takeover-on-reuse writes (SCTLR=0 and CBAR even on a reused bank); the
`RootLayout.cpp` harness gains a `PE_parse_boot_argn` stub and still checks the
default "userdata" match. Both pass, as do the unchanged `RootCommands`,
`TransferPoll`, `CompletionWait`, `RootDiagnostics` and `RootPublication`
suites.

## What this build is and is not

This build is a **read-only probe ladder and transport**: probe levels
2/3/6/7/8/9/10/11 issue no partition writes, and `native-ufs-root=1` cannot
publish a root in this configuration because `NATIVE_VERIFIED_BLOCK` is not
defined: `startRoot`'s `validate()` refuses without the signed policy bundle
(upstream NativeUfs.cpp:2993-3005 behavior, risk R3 of the migration plan).
Root publication needs the verified-root policy build for the 24A446 profile —
a later milestone.

## Start path

No IOKit personality is installed. `patches/xnu-12377/marble-source-storage-
runtime.patch` (a copy of sheng's source-storage-runtime hook in
`bsd_init.c`) calls `native_source_storage_start()` from
`package/MarbleSourceStorage.cpp` when `native-source-storage=1`: it loads the
original `com.apple.iokit.IOStorageFamily` kext, checks the original
`IOBlockStorageDevice` class layout, registers the source classes below the
original metaclass (the transformed `IOBlockStorageDevice.cpp` of
`build-marble-ufs.py`) and attaches the NativeUfs service to the platform root
device, mirroring sheng's `package/SourceStorage.cpp` core.

## Boot arguments (complete ladder)

| Arguments | Level |
| --- | --- |
| *(none)* | nothing starts: no MMIO touched at all |
| `native-source-storage=1 native-ufs-probe=2` | GCC GDSC/branches + HC register dump on the panic screen (read-only) |
| `native-source-storage=1 native-ufs-probe=7` | apps SMMU state report, read-only, no SMMU write |
| `native-source-storage=1 native-ufs-probe=3` | adopt the firmware's controller + READ(10) LBA 0/GPT (read-only; no SMMU write by default) |
| `native-source-storage=1 native-ufs-probe=10` | bring-up + GPT layout of the root partition (read-only) |
| `native-source-storage=1 native-ufs-probe=6` | dump the firmware request list (read-only) |
| `native-source-storage=1 native-ufs-probe=8` | SMMU context-bank survey (read-only) |
| `native-ufs-smmu-takeover=1` (additive) | enable the qcom SMMU bypass takeover writes (Gunyah trap untested; MiLacy ran it on device) |
| `native-ufs-irq=1` (additive) | completion interrupt on GIC SPI 265 (unconfirmed on marble) |
| `native-ufs-stream=0xe0` (additive) | stream-id override (default 0xe0) |
| `native-ufs-part=<name>` (additive) | root partition GPT-name override (default userdata) |
| `native-ufs-root=1` | root publication — refused in this build (see above) |

`native-ufs-wait`, `native-ufs-spin-us`, `native-ufs-diagnostics` keep their
upstream meanings.
