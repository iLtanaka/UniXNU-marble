// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * marble: polled, interrupt-free, TX-only USB CDC-ACM gadget that streams the
 * kernel message buffer (msgbufp) to the host; `cat /dev/ttyACM0` on the PC.
 *
 * Design: UniXNU device archive, no IOKit, no XNU patch (the boot-arg gate lives
 * in UsbLogProbe.cpp, the call site is a weak symbol from bsd_autoconf).
 * The register sequences are ports of the hardware-proven HakiOS single-file
 * gadget (ios-sweet xnu/patches/0072/0073/0074, with the marble deltas of
 * 0087/0088/0089) onto xnu-12377, plus the msgbuf reader of UniXNU-sheng
 * package/BootLog.c:397-399,2493-2538. Every MMIO constant cites its source.
 *
 * Adoption path (HakiOS 0072:94-124, proven on sweet): ABL/`fastboot boot`
 * leaves the usb30_prim GDSC, all USB clock branches and the eUSB2 PHY up, the
 * DWC3 already in device mode and halted. This driver never powers or clocks
 * anything: it aborts (usblog mode 1 always runs the read-only probe) unless
 * the GDSC and the load-bearing clocks are already on.
 *
 * Boot argument: usblog=0 off (default), 1 probe only, 2 full gadget.
 * Default off: marble_usb_log_probe() returns before anything is mapped unless
 * the argument is present, so an unmodified boot cannot be affected.
 */

#if defined(KERNEL) && (DEVELOPMENT || DEBUG)

#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/misc_protos.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <arm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_map.h>
#include <pexpert/pexpert.h>
#include <string.h>

/* The kernel message buffer (bsd/sys/msgbuf.h); only the leading fields are
 * read, exactly as UniXNU-sheng package/BootLog.c:397-399 declares them. */
struct marble_msgbuf {int msg_magic, msg_size, msg_bufx, msg_bufr; char *msg_bufc;};
extern struct marble_msgbuf *msgbufp;

/* Physical windows, all cited:
 *  GCC          0x00100000, size 0x1f5000 (spans clkref 0x9c010) - sm8450.dtsi gcc@100000
 *               (linux-recon/usb.md:125-127); size mirrors HakiOS 0087 (MARBLE_GCC_SIZE).
 *  USB30 GDSC   GCC+0x49004 - gcc-sm8450.c:3141 (.gdscr); GDSCR bit31 = power on,
 *               per gdsc.c PWR_ON_MASK; a marble patch had to add CFG polling after
 *               "usb30_prim_gdsc status stuck at 'off'" (linux-recon/usb.md:143-151).
 *  Clock CBCRs: master 0x49018 (gcc-sm8450.c:2967-2976), sleep 0x49020 (:3003-3010),
 *               mock_utmi 0x49024 (:2985-2999), cfg_noc 0x49084 (:1416-1421),
 *               aggre 0x49088 (:1336-1341), usb3_0 clkref 0x9c010 (:3016-3026).
 *               CBCR bit31 = CLK_OFF (same as HakiOS 0072:56).
 *  QUSB2PHY BCR GCC+0x22000 - gcc-sm8450.c:3339, asserted/deasserted around PHY
 *               init (phy-snps-eusb2.c:476-488, linux-recon/usb.md:151-157).
 *  eUSB2 PHY    0x088e3000, size 0x154 - sm8475.dtsi:26-29 (linux-recon/usb.md:68-69).
 *               19.2 MHz ref (RPMH_CXO_CLK, sm8475.dtsi:32-33).
 *  QSCRATCH     0x0a6f8800, size 0x400 - dwc3-qcom.c:41-42 (SDM845_QSCRATCH_*)
 *               mapped at core+0xf8800 (dwc3-qcom.c:662-664).
 *  DWC3 window  0x0a600000, size 0xfc100 - sm8450.dtsi:5957 (single flattened node,
 *               linux-recon/usb.md:26-28); core globals start at +0xc100
 *               (DWC3_GLOBALS_REGS_START, dwc3 core.h:87).
 */
#define GCC_PA                  0x00100000ull
#define GCC_SIZE                0x001f5000ull
#define GCC_USB30_GDSCR         0x49004u
#define GCC_QUSB2PHY_BCR        0x22000u
#define CBCR_CLK_OFF            (1u << 31)
static const struct { const char *name; uint32_t off; } usb_cbcr[] = {
    {"master", 0x49018}, {"sleep", 0x49020}, {"mock_utmi", 0x49024},
    {"cfg_noc", 0x49084}, {"aggre", 0x49088}, {"clkref", 0x9c010},
};

#define EUSB2_PHY_PA            0x088e3000ull
#define EUSB2_PHY_SIZE          0x1000u      /* 0x154 mapped page-rounded (sm8475.dtsi:29) */
#define QSCRATCH_PA             0x0a6f8800ull
#define QSCRATCH_SIZE           0x400u       /* dwc3-qcom.c:42 */
#define DWC3_PA                 0x0a600000ull
#define DWC3_SIZE               0x000fc100ull

/* QSCRATCH registers: HS_PHY_CTRL 0x10 = UTMI_OTG_VBUS_VALID b20 | SW_SESSVLD_SEL b28,
 * SS_PHY_CTRL 0x30 = LANE0_PWR_PRESENT b24 (dwc3-qcom.c:26-31), set once for a
 * peripheral-only role (dwc3-qcom.c:690-692, re-asserted before every run/stop
 * at dwc3-qcom.c:588-608); setting VBUS_VALID generates the connect-done event
 * (dwc3-qcom.c:592-599). HakiOS port: 0074:23-37. GENERAL_CFG 0x08 b0/b3/b8:
 * PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW | PIPE_UTMI_CLK_DIS (dwc3-qcom.c:33-36). */
#define QSCRATCH_GENERAL_CFG    0x08u
#define PIPE_UTMI_CLK_SEL       (1u << 0)
#define PIPE3_PHYSTATUS_SW      (1u << 3)
#define PIPE_UTMI_CLK_DIS       (1u << 8)
#define QSCRATCH_HS_PHY_CTRL    0x10u
#define UTMI_OTG_VBUS_VALID     (1u << 20)
#define SW_SESSVLD_SEL          (1u << 28)
#define QSCRATCH_SS_PHY_CTRL    0x30u
#define LANE0_PWR_PRESENT       (1u << 24)

/* DWC3 core registers (offsets from 0x0a600000; dwc3 core.h:87,101-171;
 * HakiOS 0073:58-71 uses the same values). */
#define GCTL                    0xc110u
#define GSNPSID                 0xc120u
#define GHWPARAMS0              0xc140u
#define GEVNTADRLO              0xc400u
#define GEVNTADRHI              0xc404u
#define GEVNTSIZ                0xc408u
#define GEVNTCOUNT              0xc40cu
#define DCFG                     0xc700u
#define DCTL                     0xc704u
#define DEVTEN                   0xc708u
#define DSTS                     0xc70cu
#define DALEPENA                 0xc720u
#define DEPCMDPAR2(n)            (0xc800u + 0x10u * (n))
#define DEPCMDPAR1(n)            (0xc804u + 0x10u * (n))
#define DEPCMDPAR0(n)            (0xc808u + 0x10u * (n))
#define DEPCMD(n)                (0xc80cu + 0x10u * (n))

#define DCTL_RUN_STOP           (1u << 31)   /* dwc3 core.h:450 */
#define DCTL_CSFTRST            (1u << 30)   /* dwc3 core.h:451 */
#define DSTS_DEVCTRLHLT         (1u << 22)   /* dwc3 core.h:521 */
#define DEVTEN_DISCONN_RESET_CONNECTDONE 0x7u  /* dwc3 core.h:504-506 */
#define DCFG_DEVADDR_MASK       (0x7fu << 3) /* dwc3 core.h:434-435 */
#define DCFG_SPEED_HS           0u           /* DWC3_DCFG_HIGHSPEED, dwc3 core.h:440 */

#define DEPCMD_SETEPCONFIG      1u           /* dwc3 core.h:589 */
#define DEPCMD_SETTRANSFRESOURCE 2u          /* dwc3 core.h:588 */
#define DEPCMD_SETSTALL         4u           /* dwc3 core.h:583 */
#define DEPCMD_STARTTRANSFER    6u           /* dwc3 core.h:581 */
#define DEPCMD_DEPSTARTCFG      9u           /* dwc3 core.h:578 */
#define DEPCMD_CMDACT           (1u << 10)   /* dwc3 core.h:575 */

/* TRB control word (dwc3 core.h:855-875): HWO b0, LST b1, ISP_IMI b10, IOC b11,
 * TRBCTL field bits 4-9: NORMAL 1, SETUP 2, STATUS2 3, STATUS3 4, DATA 5. */
#define TRB_HWO                 (1u << 0)
#define TRB_LST                 (1u << 1)
#define TRB_ISP_IMI             (1u << 10)
#define TRB_IOC                 (1u << 11)
#define TRBCTL_NORMAL            (1u << 4)
#define TRBCTL_SETUP             (2u << 4)
#define TRBCTL_STATUS2           (3u << 4)
#define TRBCTL_STATUS3           (4u << 4)
#define TRBCTL_DATA              (5u << 4)

/* Physical endpoints (2n = OUT, 2n+1 = IN; HakiOS 0075:199-202): ep0 0/1,
 * bulk OUT 0x01 = phys 2, bulk IN 0x81 = phys 3, interrupt IN 0x82 = phys 5. */
#define EP_BULK_OUT              2u
#define EP_BULK_IN               3u
#define EP_NOTIFY                5u

/* DMA layout of the single contiguous block (kmem_alloc_contig). Event buffer
 * 16 KiB (the plan's size; HakiOS 0073 used 4 KiB), ep0 TRBs, setup packet,
 * ep0 data stage, one bulk IN TRB and the log TX chunk. */
#define UD_EVT                  0x0000u
#define UD_EVT_SIZE             0x4000u
#define UD_TRB_OUT              0x4000u
#define UD_TRB_IN               0x4010u
#define UD_TRB_TX               0x4020u
#define UD_SETUP                 0x4040u
#define UD_DATA                  0x4100u
#define UD_DATA_SIZE            0x200u
#define UD_TX                    0x4400u
#define UD_TX_MAX               511u       /* short packet: the host sees every chunk end */
#define UD_SIZE                  0x8000u

#define USBLUG_POLL_MS          2u          /* worker period, 1-5 ms per the plan */

static struct {
    vm_offset_t                gcc;      /* mapped GCC window */
    vm_offset_t                qscratch;
    vm_offset_t                dwc;
    vm_offset_t                dma;
    uint64_t                   dma_pa;
    uint32_t                   evt_pos;
    int                        sleep_chan;
    enum {EP0_SETUP, EP0_DATA, EP0_WAIT_STATUS2, EP0_WAIT_STATUS3, EP0_STATUS} state;
    bool                       data_in;
    bool                       configured;
    /* msgbuf reader state (BootLog.c:2509-2538 pattern) */
    const char                 *log_bufc;
    int                        log_size, log_bufx;
    bool                       log_synced;
    /* bulk TX */
    bool                       tx_busy;
    uint32_t                   tx_completed;
    volatile uint32_t          tx_stuck_polls;   /* SMMU stream-0 risk diagnostic */
    bool                       tx_stuck_reported;
    volatile uint32_t          mode;      /* usblog boot argument, for the probe report */
} ud;

/* ---------------------------------------------------------------- MMIO ---- */

static inline uint32_t
reg_rd(vm_offset_t base, uint32_t off)
{
    uint32_t v = *(volatile uint32_t *)(base + off);
    __asm__ volatile ("dmb oshld" ::: "memory");
    return v;
}

static inline void
reg_wr(vm_offset_t base, uint32_t off, uint32_t v)
{
    *(volatile uint32_t *)(base + off) = v;
    __asm__ volatile ("dsb sy" ::: "memory");
}

/* Read-modify-write as phy-snps-eusb2.c snps_eusb2_hsphy_write_mask does
 * (phy-snps-eusb2.c:192-198), with the same trailing read. */
static void
reg_wm(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t val)
{
    volatile uint32_t *r = (volatile uint32_t *)(base + off);
    uint32_t v = *r;
    v = (v & ~mask) | (val & mask);
    *r = v;
    (void)*r;
}

/* Clean the DMA block to the point of coherency by physical address, as HakiOS
 * 0073:127-130 did; USB DMA is not cache coherent on this SoC. */
static void
ud_sync(uint32_t off, uint32_t len)
{
    flush_dcache64((addr64_t)(ud.dma_pa + off), len, 1);
}

static void
ud_sleep_ms(unsigned ms)
{
    uint64_t deadline;
    clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
    (void)assert_wait_deadline((event_t)&ud.sleep_chan, THREAD_UNINT, deadline);
    thread_block(THREAD_CONTINUE_NULL);
}

/* ------------------------------------------------- eUSB2 PHY (0089) ----- */

/*
 * eUSB2 femto PHY at 0x088e3000 behind an NXP PTN3222 repeater. The repeater
 * needs no register writes in mainline (phy-nxp-ptn3222.c:23-44, regulators and
 * the PM8350c GPIO7 reset only) and ABL/U-Boot left it up
 * (linux-recon/usb.md:91-99,229-232). Sequence = qcom_snps_eusb2_hsphy_init
 * (phy-snps-eusb2.c:366-443) at 19.2 MHz (FSEL 0, fb div 0x90/0x1,
 * phy-snps-eusb2.c:62-79,278), preceded by the GCC_QUSB2PHY_PRIM_BCR
 * assert/deassert (phy-snps-eusb2.c:476-488: 100-150 us). HakiOS port: 0089.
 * Register offsets: phy-snps-eusb2.c:48,53,56,65,68,73,81,87,91,95,100,106,
 * 114,118,121,124.
 */
static void
marble_hsphy_init(void)
{
    vm_offset_t bcr = ml_io_map(GCC_PA + GCC_QUSB2PHY_BCR, 0x1000);
    vm_offset_t b = ml_io_map(EUSB2_PHY_PA, EUSB2_PHY_SIZE);
    if (bcr == 0 || b == 0) {
        printf("usblog: eUSB2 PHY map failed\n");
        return;
    }
    reg_wr(bcr, 0, 1);                    /* GCC_QUSB2PHY_PRIM_BCR assert */
    delay(150);                           /* 100-150 us (phy-snps-eusb2.c:482) */
    reg_wr(bcr, 0, 0);                    /* deassert */
    delay(100);
    reg_wm(b, 0x94, 0x2, 0x2);            /* CFG0 CMN_CTRL_OVERRIDE_EN */
    reg_wm(b, 0x50, 0x2, 0x2);            /* UTMI_CTRL5 POR */
    reg_wm(b, 0x54, 0x9, 0x9);            /* COMMON0 PHY_ENABLE|RETENABLEN */
    reg_wm(b, 0x130, 0x4, 0x4);           /* APB_ACCESS_CMD APB_LOGIC_RESET */
    reg_wm(b, 0x98, 0x40, 0);             /* UTMI_PHY_CMN_CTRL0 TESTBURNIN clear */
    reg_wm(b, 0xb8, 0x1, 0x1);            /* FSEL_SEL */
    reg_wm(b, 0x54, 0x70, 0);             /* FSEL = 0: 19.2 MHz */
    reg_wm(b, 0x5c, 0xff, 0x90);          /* CFG_CTRL_2 PLL FB DIV 7:0 = 0x90 */
    reg_wm(b, 0x60, 0xf, 0x1);            /* CFG_CTRL_3 PLL FB DIV 11:8 = 0x1 */
    reg_wm(b, 0x60, 0xf0, 0);             /* CFG_CTRL_3 PLL REF DIV = 0 */
    reg_wm(b, 0x58, 0xfe, 0);             /* CFG_CTRL_1 PLL CPBIAS = 0 */
    reg_wm(b, 0x68, 0xfc, 0x8 << 2);      /* CFG_CTRL_4 PLL INT = 0x8 */
    reg_wm(b, 0x68, 0x3, 0x1);            /* CFG_CTRL_4 PLL GMP = 0x1 */
    reg_wm(b, 0x6c, 0x1f, 0x10);          /* CFG_CTRL_5 PLL PROP = 0x10 */
    reg_wm(b, 0x70, 0x7, 0);              /* CFG_CTRL_6 PLL VCO = 0 */
    reg_wm(b, 0x6c, 0xc0, 0x1 << 6);      /* CFG_CTRL_5 PLL VREF = 0x1 */
    reg_wm(b, 0x64, 0x10, 0x10);          /* HS_PHY_CTRL2 VBUS_DET_EXT_SEL */
    reg_wm(b, 0x7c, 0x7, 0);              /* CFG_CTRL_9 TX PREEMP = 0 */
    reg_wm(b, 0x7c, 0x60, 0x2 << 5);      /* CFG_CTRL_9 TX RISE = 0x2 */
    reg_wm(b, 0x7c, 0x18, 0x1 << 3);      /* CFG_CTRL_9 TX RES = 0x1 */
    reg_wm(b, 0x78, 0x38, 0x3 << 3);      /* CFG_CTRL_8 TX HS VREF = 0x3 */
    reg_wm(b, 0x78, 0xc0, 0);             /* CFG_CTRL_8 TX HS XV = 0 */
    reg_wm(b, 0x64, 0xc, 0xc);           /* HS_PHY_CTRL2 SUSPEND_N_SEL|SUSPEND_N */
    reg_wm(b, 0x3c, 0x1, 0x1);           /* UTMI_CTRL0 SLEEPM */
    reg_wm(b, 0x54, 0x2, 0x2);           /* COMMON0 SIDDQ_SEL */
    reg_wm(b, 0x54, 0x4, 0);             /* COMMON0 SIDDQ clear */
    reg_wm(b, 0x50, 0x2, 0);             /* UTMI_CTRL5 POR clear */
    reg_wm(b, 0x64, 0x8, 0);             /* HS_PHY_CTRL2 SUSPEND_N_SEL clear */
    reg_wm(b, 0x94, 0x2, 0);             /* CFG0 CMN_CTRL_OVERRIDE_EN clear */
    printf("usblog: eUSB2 PHY init done (CTRL0 0x%x CTRL2 0x%x COMMON0 0x%x)\n",
        reg_rd(b, 0x3c), reg_rd(b, 0x64), reg_rd(b, 0x54));
}

/* ------------------------------------------------------- EP0 helpers ---- */

static int
ud_epcmd(unsigned ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
    reg_wr(ud.dwc, DEPCMDPAR0(ep), p0);
    reg_wr(ud.dwc, DEPCMDPAR1(ep), p1);
    reg_wr(ud.dwc, DEPCMDPAR2(ep), p2);
    reg_wr(ud.dwc, DEPCMD(ep), cmd | DEPCMD_CMDACT);
    for (int i = 0; i < 1000; i++) {
        uint32_t v = reg_rd(ud.dwc, DEPCMD(ep));
        if (!(v & DEPCMD_CMDACT)) {
            uint32_t status = (v >> 12) & 0xf;
            if (status) {
                printf("usblog: ep%u cmd 0x%x status %u\n", ep, cmd & 0xf, status);
                return -1;
            }
            return 0;
        }
        delay(1);
    }
    printf("usblog: ep%u cmd 0x%x timeout\n", ep, cmd & 0xf);
    return -1;
}

/* One TRB at DMA offset trb on physical endpoint ep (HakiOS 0073:166-182). */
static void
ud_start_trb(unsigned ep, uint32_t trb, uint32_t buf, uint32_t len, uint32_t ctl)
{
    volatile uint32_t *t = (volatile uint32_t *)(ud.dma + trb);
    uint64_t bpa = ud.dma_pa + buf;

    t[0] = (uint32_t)bpa;
    t[1] = (uint32_t)(bpa >> 32);
    t[2] = len;
    t[3] = ctl | TRB_HWO | TRB_LST | TRB_ISP_IMI | TRB_IOC;
    ud_sync(trb, 16);
    if (len) {
        ud_sync(buf, len);
    }
    uint64_t tpa = ud.dma_pa + trb;
    ud_epcmd(ep, DEPCMD_STARTTRANSFER, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0);
}

static void
ud_start(unsigned ep, uint32_t buf, uint32_t len, uint32_t ctl)
{
    ud_start_trb(ep, ep ? UD_TRB_IN : UD_TRB_OUT, buf, len, ctl);
}

static void
ud_start_setup(void)
{
    ud.state = EP0_SETUP;
    ud_start(0, UD_SETUP, 8, TRBCTL_SETUP);
}

static void
ud_stall(void)
{
    ud_epcmd(0, DEPCMD_SETSTALL, 0, 0, 0);
    ud_start_setup();
}

/* ------------------------------------------------- CDC-ACM descriptors --- */

/*
 * CDC-ACM, not ECM: the host side is `cat /dev/ttyACM0` (Linux cdc_acm binds on
 * the class 0x0a data interface). The bulk OUT and the interrupt IN endpoints
 * are declared as CDC-ACM requires, but stay idle: only bulk IN is ever armed.
 * VID 0x1209 / PID 0x0001 = pid.codes test ID (as HakiOS 0073:198).
 */
static const uint8_t ud_dev_desc[18] = {
    18, 1, 0x00, 0x02, 0x02, 0x00, 0x00, 64,        /* bcd 2.00, CDC, ep0 max 64 */
    0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1, /* mfr 1, product 2, serial 3, 1 cfg */
};
#define USBLUG_CFG_LEN 75u
static const uint8_t ud_cfg_desc[USBLUG_CFG_LEN] = {
    9, 2, USBLUG_CFG_LEN, 0, 2, 1, 0, 0x80, 250,    /* config: 2 interfaces, 500 mA */
    8, 0x0b, 0, 2, 0x02, 0x02, 0x01, 0,            /* IAD: comm 0 + data 1, ACM */
    9, 4, 0, 0, 1, 0x02, 0x02, 0x01, 0,            /* comm iface 0, 1 endpoint */
    5, 0x24, 0x00, 0x10, 0x01,                     /* header, CDC 1.10 */
    5, 0x24, 0x01, 0x00, 0x01,                     /* call mgmt: data iface 1 */
    4, 0x24, 0x02, 0x02,                           /* ACM: SET/GET_LINE_CODING */
    5, 0x24, 0x06, 0, 1,                           /* union: control 0, data 1 */
    7, 5, 0x82, 0x03, 16, 0, 9,                    /* ep 0x82 interrupt IN */
    9, 4, 1, 0, 2, 0x0a, 0x00, 0x00, 0,            /* data iface 1, 2 endpoints */
    7, 5, 0x81, 0x02, 0x00, 0x02, 0,               /* ep 0x81 bulk IN, 512 */
    7, 5, 0x01, 0x02, 0x00, 0x02, 0,               /* ep 0x01 bulk OUT, 512 */
};
static const char *const ud_strings[] = {
    NULL, "marble", "marble UniXNU (log)", "0001",
};

static uint32_t
ud_string(unsigned idx, uint8_t *out)
{
    if (idx == 0) {
        out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04;   /* en-US */
        return 4;
    }
    if (idx >= sizeof(ud_strings) / sizeof(ud_strings[0])) {
        return 0;
    }
    const char *str = ud_strings[idx];
    uint32_t n = 2;
    for (; *str && n < 126; str++) {
        out[n++] = (uint8_t)*str;
        out[n++] = 0;
    }
    out[0] = (uint8_t)n;
    out[1] = 3;
    return n;
}

/* SET_CONFIGURATION(1): bulk endpoints (HakiOS 0075:150-171 encodings:
 * DEPCFG p0 = (fifo<<1)|(maxpkt<<3)|(1<<17 for IN), p1 = (1<<8)|(burst size
 * for interrupt)<<16 |(phys ep<<25)). The bulk OUT and interrupt IN endpoints
 * are configured so the host can talk to them, but never armed. */
static void
ud_configure(void)
{
    if (ud.configured) {
        return;
    }
    if (ud_epcmd(0, DEPCMD_DEPSTARTCFG | (2u << 16), 0, 0, 0) ||
        ud_epcmd(EP_BULK_OUT, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3), (1u << 8) | (EP_BULK_OUT << 25), 0) ||
        ud_epcmd(EP_BULK_OUT, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
        ud_epcmd(EP_BULK_IN, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3) | (1u << 17), (1u << 8) | (EP_BULK_IN << 25), 0) ||
        ud_epcmd(EP_BULK_IN, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
        ud_epcmd(EP_NOTIFY, DEPCMD_SETEPCONFIG, (3u << 1) | (16u << 3) | (2u << 17),
        (1u << 8) | (8u << 16) | (EP_NOTIFY << 25), 0) ||
        ud_epcmd(EP_NOTIFY, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
        printf("usblog: data endpoints setup failed\n");
        return;
    }
    reg_wr(ud.dwc, DALEPENA, reg_rd(ud.dwc, DALEPENA) |
        (1u << EP_BULK_OUT) | (1u << EP_BULK_IN) | (1u << EP_NOTIFY));
    ud.configured = true;
    printf("usblog: CDC-ACM endpoints configured (log streaming starts)\n");
}

/* ------------------------------------------------------- msgbuf pump ----- */

/*
 * New kernel message bytes, oldest first. First round: replay from the oldest
 * byte (msg_bufx is the next byte the kernel writes, so the oldest is exactly
 * there; the BootLog.c:2509-2538 reader pattern). Never prints: the log path
 * feeding itself would grow the stream with its own diagnostics.
 */
static uint32_t
ud_log_collect(uint8_t *out, uint32_t max)
{
    struct marble_msgbuf *m = msgbufp;
    if (m == NULL || m->msg_bufc == NULL || m->msg_size <= 0) {
        return 0;
    }
    int size = m->msg_size;
    int x = m->msg_bufx;
    if (x < 0 || x >= size) {
        x = 0;
    }
    bool resync = !ud.log_synced || ud.log_bufc != m->msg_bufc || ud.log_size != size;
    int from = resync ? x : ud.log_bufx;
    uint32_t n = 0;
    int i = 0;
    for (; i < size && n < max; i++) {
        int at = from + i;
        if (at >= size) {
            at -= size;
        }
        if (!resync && at == x) {
            break;          /* reached the write pointer: no more new bytes */
        }
        char c = m->msg_bufc[at];
        if (c) {
            out[n++] = (uint8_t)c;      /* NUL padding is consumed, not shipped */
        }
    }
    /* The resume cursor is the byte after the last one scanned, which is the
     * write pointer itself when the scan reached it (or completed the ring). */
    int next = from + i;
    if (next >= size) {
        next -= size;
    }
    ud.log_bufc = m->msg_bufc;
    ud.log_size = size;
    ud.log_bufx = next;
    ud.log_synced = true;
    return n;
}

/*
 * SMMU stream 0 risk (plan section 3, risk 1; linux-recon/usb.md:57-64,296-297):
 * pmOS runs USB DMA translated through apps_smmu stream 0; ABL's fastboot works
 * in whatever state ABL left, so the adoption path assumes bypass. If that is
 * wrong, enumeration still succeeds but the host reads nothing and the bulk IN
 * TRBs never complete. Symptom made visible: tx_stuck_polls counts worker
 * rounds with a TRB armed that has not completed; one line goes to the console
 * (not the stream) when it passes 2500 rounds (~5 s). Fix if seen: program a
 * stage-1 identity/bypass context for stream 0 as the QcomDwc3 driver does
 * (docs/porting/usb.md:59-60), a ~40-line addition next to marble_hsphy_init.
 */
static void
ud_tx_pump(void)
{
    if (!ud.configured || ud.tx_busy) {
        return;
    }
    uint8_t *tx = (uint8_t *)(ud.dma + UD_TX);
    uint32_t n = ud_log_collect(tx, UD_TX_MAX);
    if (n == 0) {
        return;
    }
    ud_start_trb(EP_BULK_IN, UD_TRB_TX, UD_TX, n, TRBCTL_NORMAL);
    ud.tx_busy = true;
}

/* ------------------------------------------------------ EP0 state mech -- */

static void
ud_setup(void)
{
    const uint8_t *st = (const uint8_t *)(ud.dma + UD_SETUP);
    uint8_t *data = (uint8_t *)(ud.dma + UD_DATA);
    uint8_t type = st[0], req = st[1];
    uint16_t value = (uint16_t)(st[2] | st[3] << 8);
    uint16_t length = (uint16_t)(st[6] | st[7] << 8);
    uint32_t n = 0;
    bool ok = true;

    ud.data_in = (type & 0x80) != 0;
    if ((type & 0x60) == 0x00) {          /* standard requests (HakiOS 0073:243) */
        if (req == 6) {                   /* GET_DESCRIPTOR */
            switch (value >> 8) {
            case 1: memcpy(data, ud_dev_desc, sizeof(ud_dev_desc)); n = sizeof(ud_dev_desc); break;
            case 2: memcpy(data, ud_cfg_desc, sizeof(ud_cfg_desc)); n = sizeof(ud_cfg_desc); break;
            case 3: n = ud_string(value & 0xff, data); ok = n != 0; break;
            default: ok = false; break;
            }
        } else if (req == 5) {            /* SET_ADDRESS (DWC3 applies it) */
            reg_wr(ud.dwc, DCFG, (reg_rd(ud.dwc, DCFG) & ~DCFG_DEVADDR_MASK) |
                ((uint32_t)(value & 0x7f) << 3));
            printf("usblog: address %u\n", value & 0x7f);
        } else if (req == 9) {            /* SET_CONFIGURATION */
            if (value == 1) {
                ud_configure();
            } else {
                printf("usblog: unconfigured (%u)\n", value);
                ud.configured = false;
            }
        } else if (req == 8) {            /* GET_CONFIGURATION */
            data[0] = 1; n = 1;
        } else if (req == 0) {            /* GET_STATUS */
            data[0] = 0; data[1] = 0; n = 2;
        } else if (req == 11) {           /* SET_INTERFACE */
        } else {
            ok = false;
        }
    } else if ((type & 0x60) == 0x20) {   /* CDC class requests: three, all small */
        if (req == 0x20) {                /* SET_LINE_CODING: host sends 7 bytes */
            if (length) {
                ud.state = EP0_DATA;
                ud_start(0, UD_DATA, UD_DATA_SIZE, TRBCTL_DATA);   /* read and discard */
                return;
            }
        } else if (req == 0x21) {         /* GET_LINE_CODING: answer 115200 8N1 */
            data[0] = 0x00; data[1] = 0xc2; data[2] = 0x01; data[3] = 0x00;  /* 115200 LE */
            data[4] = 0;                  /* bCharFormat: 1 stop bit */
            data[5] = 0;                  /* bParityType: none */
            data[6] = 8;                  /* bDataBits */
            n = 7;
        } else if (req == 0x22) {         /* SET_CONTROL_LINE_STATE: no data stage */
        } else {
            ok = false;
        }
    } else {
        ok = false;
    }
    if (!ok) {
        ud_stall();
        return;
    }
    if (length == 0) {
        ud.state = EP0_WAIT_STATUS2;
        return;
    }
    ud.state = EP0_DATA;
    if (ud.data_in) {
        if (n > length) {
            n = length;
        }
        ud_start(1, UD_DATA, n, TRBCTL_DATA);
    } else {
        ud_start(0, UD_DATA, UD_DATA_SIZE, TRBCTL_DATA);
    }
}

/* Event word layout: one_bit:1, endpoint_number:5, endpoint_event:4, status:4
 * (dwc3 core.h:1468-1473). Device event types DISCONNECT/RESET/CONNECT_DONE 0/1/2
 * (dwc3 core.h:57-63), endpoint events XFERCOMPLETE 1, XFERNOTREADY 3 with the
 * control status phase in the status field (dwc3 core.h:1442-1444,1493-). */
static void
ud_event(uint32_t ev)
{
    if (ev & 1) {                         /* device event (HakiOS 0073:288-305) */
        uint32_t type = (ev >> 8) & 0xf;
        if (type == 1) {                  /* bus reset */
            reg_wr(ud.dwc, DCFG, reg_rd(ud.dwc, DCFG) & ~DCFG_DEVADDR_MASK);
            ud.configured = false;
            ud.tx_busy = false;           /* the armed TRB died with the bus */
            printf("usblog: bus reset\n");
        } else if (type == 2) {           /* connect done */
            /* ep0 max packet becomes known: 64 at high speed (modify action b30) */
            ud_epcmd(0, DEPCMD_SETEPCONFIG, (0u << 1) | (64u << 3) | (2u << 30),
                (1u << 8) | (1u << 10) | (0u << 25), 0);
            ud_epcmd(1, DEPCMD_SETEPCONFIG, (0u << 1) | (64u << 3) | (2u << 30),
                (1u << 8) | (1u << 10) | (1u << 25), 0);
            printf("usblog: connected, speed %u\n", reg_rd(ud.dwc, DSTS) & 7);
        } else if (type == 0) {
            printf("usblog: disconnect\n");
            ud.configured = false;
            ud.tx_busy = false;
            ud.log_synced = false;
        }
        return;
    }
    unsigned ep = (ev >> 1) & 0x1f;
    unsigned type = (ev >> 6) & 0xf;
    unsigned status = (ev >> 12) & 0xf;

    if (ep == EP_BULK_IN) {
        if (type == 1 && ud.tx_busy) {    /* bulk IN XferComplete */
            ud.tx_busy = false;
            ud.tx_completed++;
            ud.tx_stuck_polls = 0;
            ud_tx_pump();                 /* stream the next chunk right away */
        }
        return;
    }
    if (ep > 1) {
        return;                           /* notify/bulk OUT stay idle */
    }
    /* Control transfer state machine, as Linux dwc3 ep0.c (HakiOS 0073:312-342). */
    if (type == 1) {                      /* XferComplete */
        switch (ud.state) {
        case EP0_SETUP:
            ud_sync(UD_SETUP, 8);
            ud_setup();
            break;
        case EP0_DATA:
            ud.state = EP0_WAIT_STATUS3;
            break;
        case EP0_STATUS:
            ud_start_setup();
            break;
        default:
            break;
        }
        return;
    }
    if (type == 3 && status == 2) {       /* XferNotReady, status phase */
        if (ud.state == EP0_WAIT_STATUS2 || ud.state == EP0_WAIT_STATUS3) {
            uint32_t ctl = ud.state == EP0_WAIT_STATUS3 ? TRBCTL_STATUS3 : TRBCTL_STATUS2;
            ud.state = EP0_STATUS;
            ud_start(ep, UD_DATA, 0, ctl);
        }
    }
}

/* ------------------------------------------------------- worker loop ---- */

static void
ud_thread(void *arg __unused, wait_result_t wr __unused)
{
    thread_set_thread_name(current_thread(), "marble_usblog");
    for (;;) {
        /* GEVNTCOUNT register (dwc3 core.h:78-79; low 16 bits of a 16 KiB buffer,
         * poll and ack write as HakiOS 0073:345-362 proved on hardware). */
        uint32_t count = reg_rd(ud.dwc, GEVNTCOUNT) & 0xffff;
        if (count) {
            ud_sync(UD_EVT, UD_EVT_SIZE);
            for (uint32_t done = 0; done < count; done += 4) {
                uint32_t ev = *(volatile uint32_t *)(ud.dma + UD_EVT + ud.evt_pos);
                ud.evt_pos = (ud.evt_pos + 4) % UD_EVT_SIZE;
                ud_event(ev);
            }
            reg_wr(ud.dwc, GEVNTCOUNT, count);    /* ack; IRQ stays masked */
        }
        if (ud.tx_busy) {
            ud.tx_stuck_polls++;
            if (!ud.tx_stuck_reported && ud.tx_stuck_polls > 2500) {
                ud.tx_stuck_reported = true;     /* likely SMMU stream 0: see ud_tx_pump */
                printf("usblog: bulk IN transfer stuck (%u polls, %u done) - SMMU stream 0?\n",
                    ud.tx_stuck_polls, ud.tx_completed);
            }
        }
        if (!ud.tx_busy) {
            ud_tx_pump();
        }
        ud_sleep_ms(USBLUG_POLL_MS);
    }
}

/* ------------------------------------------------------------- start ---- */

/*
 * The whole bring-up, from the plan's section 3.2. Called once from
 * UsbLogProbe.cpp's worker (boot-arg gated there); usblog=1 stops after the
 * read-only probe below, usblog=2 runs the gadget.
 */
void
marble_usb_log_start(void)
{
    int mode = 0;
    PE_parse_boot_argn("usblog", &mode, sizeof(mode));
    if (mode <= 0) {
        return;
    }
    ud.mode = (uint32_t)mode;

    /* Step 1: read-only state probe (HakiOS 0072:94-124, marble offsets 0087).
     * Never writes. */
    ud.gcc = ml_io_map(GCC_PA, GCC_SIZE);
    if (ud.gcc == 0) {
        printf("usblog: GCC map failed\n");
        return;
    }
    uint32_t gdscr = reg_rd(ud.gcc, GCC_USB30_GDSCR);
    printf("usblog: GDSC usb30_prim 0x%08x (%s)\n", gdscr,
        (gdscr & (1u << 31)) ? "on" : "off");
    bool clocks_on = (gdscr & (1u << 31)) != 0;
    for (unsigned i = 0; i < sizeof(usb_cbcr) / sizeof(usb_cbcr[0]); i++) {
        uint32_t cbcr = reg_rd(ud.gcc, usb_cbcr[i].off);
        printf("usblog: clk %-12s CBCR 0x%08x (%s)\n", usb_cbcr[i].name, cbcr,
            (cbcr & CBCR_CLK_OFF) ? "off" : "on");
        if (i == 0 || i == 3) {           /* master + cfg_noc gate register access */
            clocks_on = clocks_on && !(cbcr & CBCR_CLK_OFF);
        }
    }
    if (!clocks_on) {
        /* Adoption path precondition failed: the bootloader did not leave the
         * controller powered and clocked. No GDSC/clock programming exists here
         * by design; the cold-init checklist (linux-recon/usb.md section 6) is
         * the documented fallback, not a silent guess. */
        printf("usblog: usb30_prim GDSC/clocks off - aborting (cold init not implemented)\n");
        return;
    }

    ud.dwc = ml_io_map(DWC3_PA, DWC3_SIZE);
    if (ud.dwc == 0) {
        printf("usblog: DWC3 map failed\n");
        return;
    }
    printf("usblog: DWC3 GSNPSID 0x%08x GCTL 0x%08x DCFG 0x%08x DCTL 0x%08x DSTS 0x%08x\n",
        reg_rd(ud.dwc, GSNPSID), reg_rd(ud.dwc, GCTL), reg_rd(ud.dwc, DCFG),
        reg_rd(ud.dwc, DCTL), reg_rd(ud.dwc, DSTS));
    printf("usblog: GEVNTADR 0x%08x%08x GEVNTSIZ 0x%08x GEVNTCOUNT 0x%08x\n",
        reg_rd(ud.dwc, GEVNTADRHI), reg_rd(ud.dwc, GEVNTADRLO),
        reg_rd(ud.dwc, GEVNTSIZ), reg_rd(ud.dwc, GEVNTCOUNT));

    if (mode < 2) {
        printf("usblog: probe only (usblog=2 starts the gadget)\n");
        return;
    }

    /* Contiguous DMA block (kmem_alloc_contig as UniXNU-sheng
     * ArmSmmu4KProbe.c:49-52 and HakiOS 0073:371-380 use it). */
    if (kmem_alloc_contig(kernel_map, &ud.dma, UD_SIZE, PAGE_MASK, 0, 0,
        KMA_NOPAGEWAIT | KMA_KOBJECT | KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS) {
        printf("usblog: no DMA memory\n");
        return;
    }
    ud.dma_pa = kvtophys(ud.dma);
    if (ud.dma_pa == 0) {
        printf("usblog: no DMA physical address\n");
        return;
    }

    /* Step 2: eUSB2 PHY init (QUSB2PHY BCR first). */
    marble_hsphy_init();

    /* Step 3: UTMI clock select, before the soft reset (HakiOS 0088:24-43;
     * dwc3_qcom_select_utmi_clk dwc3-qcom.c:421-437). Without it the soft
     * reset below never completes when only the HS PHY is present. */
    ud.qscratch = ml_io_map(QSCRATCH_PA, QSCRATCH_SIZE);
    if (ud.qscratch == 0) {
        printf("usblog: QSCRATCH map failed\n");
        return;
    }
    reg_wm(ud.qscratch, QSCRATCH_GENERAL_CFG, PIPE_UTMI_CLK_DIS, PIPE_UTMI_CLK_DIS);
    delay(200);                          /* 100-1000 us (dwc3-qcom.c:430) */
    reg_wm(ud.qscratch, QSCRATCH_GENERAL_CFG, PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW,
        PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW);
    delay(200);
    reg_wm(ud.qscratch, QSCRATCH_GENERAL_CFG, PIPE_UTMI_CLK_DIS, 0);
    printf("usblog: GENERAL_CFG 0x%08x (UTMI clock)\n", reg_rd(ud.qscratch, QSCRATCH_GENERAL_CFG));

    /* Step 4: VBUS/session override, the enumeration blocker (HakiOS
     * 0074:23-37; dwc3_qcom_vbus_override_enable dwc3-qcom.c:115-129). */
    reg_wm(ud.qscratch, QSCRATCH_HS_PHY_CTRL, UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL,
        UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL);
    reg_wm(ud.qscratch, QSCRATCH_SS_PHY_CTRL, LANE0_PWR_PRESENT, LANE0_PWR_PRESENT);
    printf("usblog: VBUS override on: HS_PHY_CTRL 0x%08x SS_PHY_CTRL 0x%08x\n",
        reg_rd(ud.qscratch, QSCRATCH_HS_PHY_CTRL), reg_rd(ud.qscratch, QSCRATCH_SS_PHY_CTRL));

    /* Step 5: DWC3 device init (HakiOS 0073:382-425). Soft reset first: a
     * previous owner's (U-Boot's) event buffer must not stay armed
     * (linux-recon/usb.md:240-243). */
    reg_wr(ud.dwc, DCTL, DCTL_CSFTRST);
    int i;
    for (i = 0; i < 500 && (reg_rd(ud.dwc, DCTL) & DCTL_CSFTRST); i++) {
        delay(1000);
    }
    printf("usblog: soft reset %s after %d ms\n",
        (reg_rd(ud.dwc, DCTL) & DCTL_CSFTRST) ? "STUCK" : "done", i);
    if (reg_rd(ud.dwc, DCTL) & DCTL_CSFTRST) {
        return;
    }

    /* Own event buffer, interrupt masked (GEVNTSIZ bit31, dwc3 core.h:351):
     * the worker polls GEVNTCOUNT every few milliseconds, no IRQ is hooked. */
    reg_wr(ud.dwc, GEVNTADRLO, (uint32_t)(ud.dma_pa + UD_EVT));
    reg_wr(ud.dwc, GEVNTADRHI, (uint32_t)((ud.dma_pa + UD_EVT) >> 32));
    reg_wr(ud.dwc, GEVNTSIZ, (1u << 31) | UD_EVT_SIZE);
    reg_wr(ud.dwc, GEVNTCOUNT, reg_rd(ud.dwc, GEVNTCOUNT) & 0xffff);
    ud.evt_pos = 0;

    /* High speed, address 0; disconnect/reset/connect-done events only
     * (DEVTEN bits 0-2, dwc3 core.h:504-506). */
    reg_wr(ud.dwc, DCFG, (reg_rd(ud.dwc, DCFG) & ~(7u | DCFG_DEVADDR_MASK)) | DCFG_SPEED_HS);
    reg_wr(ud.dwc, DEVTEN, DEVTEN_DISCONN_RESET_CONNECTDONE);

    /* Endpoint 0: start config, control type, max packet 512 until connect
     * done reprograms it (HakiOS 0073:406-415). */
    if (ud_epcmd(0, DEPCMD_DEPSTARTCFG, 0, 0, 0) ||
        ud_epcmd(0, DEPCMD_SETEPCONFIG, (0u << 1) | (512u << 3), (1u << 8) | (1u << 10) | (0u << 25), 0) ||
        ud_epcmd(0, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
        ud_epcmd(1, DEPCMD_SETEPCONFIG, (0u << 1) | (512u << 3), (1u << 8) | (1u << 10) | (1u << 25), 0) ||
        ud_epcmd(1, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
        printf("usblog: endpoint 0 setup failed\n");
        return;
    }
    reg_wr(ud.dwc, DALEPENA, 0x3);
    ud_start_setup();

    reg_wr(ud.dwc, DCTL, reg_rd(ud.dwc, DCTL) | DCTL_RUN_STOP);
    for (i = 0; i < 500 && (reg_rd(ud.dwc, DSTS) & DSTS_DEVCTRLHLT); i++) {
        delay(1000);
    }
    printf("usblog: running (DSTS 0x%08x after %d ms), DMA at 0x%llx, usblog=%u\n",
        reg_rd(ud.dwc, DSTS), i, ud.dma_pa, ud.mode);
    if (reg_rd(ud.dwc, DSTS) & DSTS_DEVCTRLHLT) {
        return;                           /* never left halt: leave the probe output */
    }

    thread_t thread;
    if (kernel_thread_start(ud_thread, NULL, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        printf("usblog: worker thread could not start\n");
    }
}

#endif /* KERNEL && (DEVELOPMENT || DEBUG) */
