// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM7475 (SM8450-family) GCC registers used by UFS, transcribed as facts from
// the public Linux gcc-sm8450.c clock driver (marble-pmos kernel-rebase/linux,
// drivers/clk/qcom/gcc-sm8450.c; SM7475 resolves to the gcc-sm8450 tables,
// gcc-sm8450.c:3407-3410). No write is performed by NativeUfs yet.
#ifndef NATIVE_UFS_GCC_UFS_H
#define NATIVE_UFS_GCC_UFS_H

// Physical windows from the marble board DT (clock-controller@100000, ufshc@1d84000;
// sm7475.dtsi: GCC reg 0x100000/0x10000 at /soc, ufshc 0x1d84000/0x3000, sm7475.dtsi:38,47-49).
#define GCC_BASE                      0x00100000ULL
#define UFS_HC_BASE                   0x01d84000ULL
#define UFS_HC_SIZE                   0x3000ULL

// The UFS clock/gdsc block of GCC. Every offset below is GCC-relative.
#define GCC_UFS_BLOCK                 0x87000
#define GCC_UFS_BLOCK_SIZE            0x1000

// ufs_phy_gdsc: .gdscr = 0x87004 (gcc-sm8450.c:3131-3139), pwrsts PWRSTS_OFF_ON.
// The pmaports tree adds .flags = ALWAYS_ON at :3139 (pmOS patch
// 0013-0003-clk-qcom-sm8450-keep-ufs-phy-gdsc-always-on.patch, commit c003e634111)
// after the bootloader-left-on GDSC was found powered off at a deferred probe and
// re-enable failed (marble-pmos UFS_GDSC_INVESTIGATION.md:178-199); upstream has no
// flags. Absolute address 0x187004 (GCC base + 0x87004), the live Android
// sysfs regulator "dev=187004.qcom,gdsc".
// SM8450-family has no separate UFS_MEM PHY GDSC (the gdscs table holds only
// UFS_PHY_GDSC, gcc-sm8450.c:3385): the SM8550 GCC_UFS_MEM_PHY_GDSCR 0x9e000
// constant is dropped.
#define GCC_UFS_PHY_GDSCR             0x87004

#define GCC_UFS_PHY_AXI_ENABLE        0x87018   // gcc_ufs_phy_axi_clk, halt/enable/hwcg :2754-2759
#define GCC_UFS_PHY_AHB_ENABLE        0x87020   // gcc_ufs_phy_ahb_clk, halt/enable/hwcg :2739-2744
#define GCC_UFS_PHY_TX_SYMBOL0_ENABLE 0x87024   // gcc_ufs_phy_tx_symbol_0_clk, halt/enable :2910-2913
#define GCC_UFS_PHY_RX_SYMBOL0_ENABLE 0x87028   // gcc_ufs_phy_rx_symbol_0_clk, halt/enable :2874-2877
#define GCC_UFS_PHY_UNIPRO_CORE_ENABLE 0x87064  // gcc_ufs_phy_unipro_core_clk, halt/enable/hwcg :2928-2933
#define GCC_UFS_PHY_ICE_CORE_ENABLE   0x8706c   // gcc_ufs_phy_ice_core_clk, halt/enable/hwcg :2794-2799
#define GCC_UFS_PHY_PHY_AUX_ENABLE    0x870a4   // gcc_ufs_phy_phy_aux_clk, halt/enable/hwcg :2834-2839
#define GCC_UFS_PHY_RX_SYMBOL1_ENABLE 0x870c0   // gcc_ufs_phy_rx_symbol_1_clk, halt/enable :2892-2895
// bus_aggr_clk in the board DT: gcc_aggre_ufs_phy_axi_clk, halt/enable 0x870d4, hwcg bit 1 (:1296-1303)
#define GCC_AGGRE_UFS_PHY_AXI_ENABLE  0x870d4
// gcc_ufs_0_clkref_en (branch2, halt/enable 0x9c000, gcc-sm8450.c:2725-2736): its own page, not inside the UFS block.
#define GCC_UFS_CLKREF_ENABLE         0x9c000

// GCC_UFS_PHY_BCR: reset index 25, map { 0x87000 } (gcc-sm8450.c:3343). Read-only
// reference for the minimal checklist; NativeUfs never pulses a reset.
#define GCC_UFS_PHY_BCR               0x87000

#define GCC_UFS_BRANCH_ENABLE_BIT     0x1U

// On SM8450-family the axi/ahb/unipro/ice/phy_aux/aggre branches all declare hwcg_reg in
// gcc-sm8450.c (hardware clock gating, see the line ranges above), so CLK_OFF (bit 31) on
// an idle branch is normal with the enable bits set; the read-only probe gates on the
// enable bits, not on CLK_OFF. Live Android (marble-pmos debugfs clk_clk_summary) shows
// the whole chain left running out of the bootloader.
// The reset and RPMh/TCSR/QMP-PHY programming are not represented here: their
// semantics are not qualified and NativeUfs must not write them speculatively.
#endif
