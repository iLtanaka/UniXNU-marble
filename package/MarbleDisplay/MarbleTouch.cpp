// SPDX-License-Identifier: BSD-2-Clause-Patent
// marble (POCO F5, SM7475) touch: Goodix GT9916 (Berlin protocol) on SPI4 = QUP wrap0 SE4 @ 0x990000 in GENI SE-DMA mode (its
// FIFO interface is disabled), reset GPIO20, irq GPIO21 (polled here), rails pm8350c_l2 "ldoc2" (vddio 1.8 V) and pm8350c_l9
// "ldoc9" (avdd 3.224 V) voted over RPMh. Port of ios-sweet xnu/patches/0082 marble_touch.c (HakiOS, proven on this panel) to
// IOKit allocation and sleeps; the hardware sequence is unchanged.
//
// marble-touch=1 starts it (marble-touch-delay=<s>, default 20). Output: the producer globals of UniXNU ShengHidInput
// (native_touch_seq/count/ids/xs/ys + native_touch_set_sink), so its IOHIDDevice can report them; until that is linked the
// contacts are only logged (marble-touch-log=1, default on) as "marble-touch:" lines.
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern "C" void flush_dcache64(addr64_t, unsigned, boolean_t);
extern "C" void native_marble_touch_start(void);

// ShengHidInput producer interface (NativeHidInput.cpp): coordinates in the touch core's axis maxima, x 0..30480, y 0..20320,
// each normalized there to 0..32767; seq is odd while the arrays change.
#define TOUCH_FINGERS_OUT 12
extern "C" volatile uint32_t native_touch_dma_stream;
extern "C" uint8_t *native_touch_dma_va;
extern "C" volatile uint64_t native_touch_dma_pa;

extern "C" {
volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
volatile int native_touch_xs[TOUCH_FINGERS_OUT], native_touch_ys[TOUCH_FINGERS_OUT], native_touch_ids[TOUCH_FINGERS_OUT];
volatile uint32_t native_marble_touch_stats[8];   // [0] stage, [1] error, [2] polls, [3] frames, [4] down events, [5] poll errors
static void (*gTouchSink)(void *);
static void *gTouchSinkContext;
// NativeHidInput imports the buttons sink weakly; the static kernel link needs a definition. No marble buttons driver yet.
void native_buttons_set_sink(void (*)(void *, uint32_t), void *) {}
void native_touch_set_sink(void (*sink)(void *), void *context) {
    gTouchSinkContext = context;
    __atomic_store_n(&gTouchSink, sink, __ATOMIC_RELEASE);
}
}

namespace {
constexpr uint64_t kGccPa = 0x00100000, kTlmmPa = 0x0f100000, kSePa = 0x00990000, kRscPa = 0x17a20000, kCmdDbPa = 0x80860000;
constexpr unsigned kMax = 10;
constexpr uint32_t kGccQupVote = 0x62008, kVoteS4 = 1u << 14, kHaltS4 = 0x274dc, kRcgS4 = 0x274e4, kClkOff = 1u << 31;

// GENI SE registers
constexpr uint32_t GENI_FORCE_DEFAULT = 0x20, GENI_OUTPUT_CTRL = 0x24, GENI_CGC_CTRL = 0x28, GENI_STATUS = 0x40,
    GENI_SER_M_CLK_CFG = 0x48, GENI_IF_DISABLE_RO = 0x64, GENI_FW_REV_RO = 0x68, GENI_CLK_SEL = 0x7c, SPI_CPHA = 0x224,
    SPI_LOOPBACK = 0x22c, SPI_CPOL = 0x230, SPI_DEMUX_OUT_INV = 0x24c, SPI_DEMUX_SEL = 0x250, GENI_BYTE_GRAN = 0x254,
    GENI_DMA_MODE_EN = 0x258, SPI_TRANS_CFG = 0x25c, GENI_TX_PACK_CFG0 = 0x260, GENI_TX_PACK_CFG1 = 0x264, SPI_WORD_LEN = 0x268,
    SPI_TX_TRANS_LEN = 0x26c, SPI_RX_TRANS_LEN = 0x270, GENI_RX_PACK_CFG0 = 0x284, GENI_RX_PACK_CFG1 = 0x288, GENI_M_CMD0 = 0x600,
    GENI_M_IRQ_STATUS = 0x610, GENI_M_IRQ_EN = 0x614, GENI_M_IRQ_CLEAR = 0x618, GENI_S_IRQ_CLEAR = 0x648, GENI_RX_WM = 0x810,
    GENI_RX_RFR_WM = 0x814, SE_DMA_TX_PTR_L = 0xc30, SE_DMA_TX_PTR_H = 0xc34, SE_DMA_TX_ATTR = 0xc38, SE_DMA_TX_LEN = 0xc3c,
    SE_DMA_TX_IRQ_STAT = 0xc40, SE_DMA_TX_IRQ_CLR = 0xc44, SE_DMA_RX_PTR_L = 0xd30, SE_DMA_RX_PTR_H = 0xd34, SE_DMA_RX_ATTR = 0xd38,
    SE_DMA_RX_LEN = 0xd3c, SE_DMA_RX_IRQ_STAT = 0xd40, SE_DMA_RX_IRQ_CLR = 0xd44, SE_GSI_EVENT_EN = 0xe18, SE_IRQ_EN = 0xe1c,
    SE_DMA_GENERAL_CFG = 0xe30;
constexpr uint32_t M_CMD_DONE = 1u << 0, M_ERR_MASK = 0xeu | 3u << 28 | 3u << 24, SPI_TX_ONLY = 1, SPI_RX_ONLY = 2;

// RPMh RSC v2.7, ACTIVE TCS 0..2
constexpr uint32_t RH_TCS_OFF = 0xd00, RH_TCS_STRIDE = 0x2a0, RH_CMD_STRIDE = 0x14, RH_IRQ_EN = 0x00, RH_IRQ_STATUS = 0x04,
    RH_IRQ_CLEAR = 0x08, RH_WAIT = 0x10, RH_CONTROL = 0x14, RH_STATUS = 0x18, RH_ENABLE = 0x1c, RH_MSGID = 0x30, RH_ADDR = 0x34,
    RH_DATA = 0x38, RH_CMD_STATUS = 0x3c, RH_AMC_EN = 1u << 16, RH_TRIGGER = 1u << 24, RH_ISSUED = 1u << 8, RH_COMPLETE = 1u << 16,
    RH_WRITE_ACK = 8u | 1u << 8 | 1u << 16, RH_ACTIVE_N = 3, RH_VRM = 4;

// Goodix Berlin (GT9916 = ic_data D)
constexpr uint32_t GT_IC_INFO_ADDR = 0x10070, IC_INFO_MAX = 512, DMA_MAX = 64;

struct State {
    vm_offset_t gcc, tlmm, se, rsc, db;
    uint8_t *dma;
    uint64_t dmaPa;
    uint32_t active;
    int x[kMax], y[kMax];
    bool log;
} mt;
uint8_t gIcInfo[IC_INFO_MAX];
IOBufferMemoryDescriptor *gDmaBuffer;

uint32_t rd(vm_offset_t base, uint32_t off) {
    uint32_t v = *(volatile uint32_t *)(base + off);
    __asm__ volatile("dmb oshld" ::: "memory");
    return v;
}
void wr(vm_offset_t base, uint32_t off, uint32_t val) {
    __asm__ volatile("dmb oshst" ::: "memory");
    *(volatile uint32_t *)(base + off) = val;
    __asm__ volatile("dsb osh" ::: "memory");
}
bool waitClear(vm_offset_t base, uint32_t off, uint32_t mask, unsigned us) {
    for (unsigned i = 0; i < us; i++) {
        if (!(rd(base, off) & mask)) return true;
        IODelay(1);
    }
    return false;
}

void clockState(const char *tag) {
    printf("marble-touch: %s vote=%#x rcg=%#x cfg=%#x halt=%#x\n", tag, rd(mt.gcc, kGccQupVote), rd(mt.gcc, kRcgS4),
        rd(mt.gcc, kRcgS4 + 4), rd(mt.gcc, kHaltS4));
}
bool se4Clock() {
    clockState("clock before");
    // QUP wrap0 M_AHB, S_AHB, CORE_2X and CORE (ABL votes them, make sure) + SE4
    wr(mt.gcc, kGccQupVote, rd(mt.gcc, kGccQupVote) | (0xfu << 6));
    // XO (19.2 MHz), no divider, then open the SE4 branch.
    wr(mt.gcc, kRcgS4 + 4, 0);
    wr(mt.gcc, kRcgS4 + 8, 0);
    wr(mt.gcc, kRcgS4 + 12, 0);
    wr(mt.gcc, kRcgS4 + 16, 0);
    wr(mt.gcc, kRcgS4, rd(mt.gcc, kRcgS4) | 1u);
    bool upd = waitClear(mt.gcc, kRcgS4, 1u, 1000);
    wr(mt.gcc, kGccQupVote, rd(mt.gcc, kGccQupVote) | kVoteS4);
    bool ok = waitClear(mt.gcc, kHaltS4, kClkOff, 100000);
    printf("marble-touch: clock update=%d branch=%d\n", upd, ok);
    clockState("clock after");
    return ok;
}
// TLMM CFG: [1:0] pull, [4:2] function, [8:5] drive, [9] output enable.
void spiPins() {
    for (unsigned n = 16; n <= 18; n++) wr(mt.tlmm, n * 0x1000u, (1u << 2) | 1u);
    wr(mt.tlmm, 19 * 0x1000u, (1u << 2) | (2u << 5));
}

bool rhSync(vm_offset_t base, uint32_t off, uint32_t v) {
    wr(base, off, v);
    for (unsigned i = 0; i < 1000; i++) {
        if (rd(base, off) == v) return true;
        IODelay(1);
    }
    return false;
}
bool idEqual(const uint8_t *eh, const char *id) {
    bool ended = false;
    for (int i = 0; i < 8; i++) {
        uint8_t want = 0;
        if (!ended && id[i]) want = (uint8_t)id[i];
        else ended = true;
        if (eh[i] != want) return false;
    }
    return true;
}
bool cmdDbFind(const char *id, uint32_t *addr) {
    const uint8_t *db = (const uint8_t *)mt.db;
    if (rd(mt.db, 4) != 0x0c0330dbu) return false;
    for (int r = 0; r < 8; r++) {
        const uint8_t *rsc = db + 8 + r * 16;
        unsigned cnt = rsc[6] | rsc[7] << 8, hoff = rsc[2] | rsc[3] << 8;
        if (cnt > 512 || 144 + hoff + cnt * 24 > 0x20000) continue;
        for (unsigned e = 0; e < cnt; e++) {
            const uint8_t *eh = db + 144 + hoff + e * 24;
            if (idEqual(eh, id)) {
                *addr = eh[16] | eh[17] << 8 | eh[18] << 16 | (uint32_t)eh[19] << 24;
                return true;
            }
        }
    }
    return false;
}
bool tcsFree(vm_offset_t tcs, unsigned t) {
    uint32_t b = t * RH_TCS_STRIDE, st = rd(tcs, b + RH_STATUS);
    return st && st != 0xffffffffu && !rd(tcs, b + RH_CONTROL) && !rd(tcs, b + RH_ENABLE) && !rd(tcs, b + RH_WAIT) &&
        !(rd(tcs, RH_IRQ_STATUS) & (1u << t));
}
// 0 on success, else a code naming the failing stage (same codes as the HakiOS driver).
int vregEnable(const char *res, unsigned mv) {
    vm_offset_t tcs = mt.rsc + RH_TCS_OFF;
    uint32_t address = 0, rscId = rd(mt.rsc, 0);
    int chosen = -1;
    if (((rscId >> 16) & 0xff) != 2 || ((rscId >> 8) & 0xff) != 7) return 1;
    if (!cmdDbFind(res, &address)) return 2;
    if ((address >> 16) != RH_VRM || (address & 15u)) return 3;
    for (unsigned t = 0; t < RH_ACTIVE_N; t++) {
        uint32_t b = t * RH_TCS_STRIDE, en = rd(tcs, b + RH_ENABLE);
        for (unsigned c = 0; c < 16; c++)
            if ((en & (1u << c)) && (rd(tcs, b + RH_ADDR + c * RH_CMD_STRIDE) & ~15u) == address) return 4;
        if (chosen < 0 && tcsFree(tcs, t)) chosen = (int)t;
    }
    if (chosen < 0) return 5;
    unsigned t = (unsigned)chosen;
    uint32_t b = t * RH_TCS_STRIDE, bit = 1u << t, irqEn = rd(tcs, RH_IRQ_EN);
    if (!rhSync(tcs, RH_IRQ_EN, irqEn & ~bit)) return 6;
    static const uint32_t offsets[3] = {0, 8, 4};
    const uint32_t values[3] = {mv, 7, 1};   // mV, HPM, enable last
    for (unsigned c = 0; c < 3; c++) {
        uint32_t cmd = b + c * RH_CMD_STRIDE;
        if (!rhSync(tcs, cmd + RH_MSGID, RH_WRITE_ACK) || !rhSync(tcs, cmd + RH_ADDR, address + offsets[c]) ||
            !rhSync(tcs, cmd + RH_DATA, values[c]))
            return 7;
    }
    if (!rhSync(tcs, b + RH_WAIT, 7) || !rhSync(tcs, b + RH_ENABLE, 7) || !rhSync(tcs, b + RH_CONTROL, 0) ||
        !rhSync(tcs, b + RH_CONTROL, RH_AMC_EN))
        return 8;
    wr(tcs, b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);
    bool done = false;
    for (unsigned us = 0; us < 100000 && !done; us++) {
        uint32_t s0 = rd(tcs, b + RH_CMD_STATUS), s1 = rd(tcs, b + RH_CMD_STATUS + RH_CMD_STRIDE),
            s2 = rd(tcs, b + RH_CMD_STATUS + 2 * RH_CMD_STRIDE);
        const uint32_t ok = RH_ISSUED | RH_COMPLETE;
        done = rd(tcs, b + RH_STATUS) && (s0 & ok) == ok && (s1 & ok) == ok && (s2 & ok) == ok &&
            ((rd(tcs, RH_IRQ_STATUS) & bit) || us > 10);
        IODelay(1);
    }
    if (!done) return 9;   // leave the TCS as is, IRQ stays masked
    if (!rhSync(tcs, b + RH_CONTROL, RH_AMC_EN) || !rhSync(tcs, b + RH_CONTROL, 0) || !rhSync(tcs, b + RH_ENABLE, 0) ||
        !rhSync(tcs, b + RH_WAIT, 0))
        return 10;
    wr(tcs, RH_IRQ_CLEAR, bit);
    (void)rhSync(tcs, RH_IRQ_EN, (rd(tcs, RH_IRQ_EN) & ~bit) | (irqEn & bit));
    return 0;
}
// Linux goodix_berlin_power_on(): vddio, 3 ms, avdd, 15 ms, reset released.
int power() {
    wr(mt.tlmm, 20 * 0x1000u + 4, 0);                        // reset asserted (low)
    wr(mt.tlmm, 20 * 0x1000u, 3u | (3u << 5) | (1u << 9));
    wr(mt.tlmm, 21 * 0x1000u, 3u | (3u << 5));               // irq: input, pull-up
    int r = vregEnable("ldoc2", 1800);
    if (r) return 0x100 | r;
    IODelay(3000);
    r = vregEnable("ldoc9", 3224);
    if (r) return 0x200 | r;
    IODelay(15000);
    wr(mt.tlmm, 20 * 0x1000u + 4, 2);                        // reset released
    return 0;
}

void spiPacking() {
    // geni_se_config_packing(bpw 8, pack_words 4, msb_to_lsb true)
    uint32_t cfg[4];
    for (int i = 0; i < 4; i++) cfg[i] = (uint32_t)(7 + i * 8) << 5 | 1u << 4 | 7u << 1;
    cfg[3] |= 1u;
    uint32_t c0 = cfg[0] | cfg[1] << 10, c1 = cfg[2] | cfg[3] << 10;
    wr(mt.se, GENI_TX_PACK_CFG0, c0);
    wr(mt.se, GENI_TX_PACK_CFG1, c1);
    wr(mt.se, GENI_RX_PACK_CFG0, c0);
    wr(mt.se, GENI_RX_PACK_CFG1, c1);
    wr(mt.se, GENI_BYTE_GRAN, 0);
}
int spiInit(unsigned clkDiv) {
    if (((rd(mt.se, GENI_FW_REV_RO) >> 8) & 0xff) != 1) return 1;   // not the SPI protocol
    if (!(rd(mt.se, GENI_IF_DISABLE_RO) & 1u)) return 2;            // FIFO works here: not what marble has
    wr(mt.se, SE_GSI_EVENT_EN, 0);
    wr(mt.se, GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr(mt.se, GENI_S_IRQ_CLEAR, 0xffffffffu);
    wr(mt.se, SE_DMA_TX_IRQ_CLR, 0xffffffffu);
    wr(mt.se, SE_DMA_RX_IRQ_CLR, 0xffffffffu);
    wr(mt.se, SE_IRQ_EN, 0xffffffffu);
    wr(mt.se, GENI_CGC_CTRL, rd(mt.se, GENI_CGC_CTRL) | 0x7fu);
    wr(mt.se, SE_DMA_GENERAL_CFG, rd(mt.se, SE_DMA_GENERAL_CFG) | 0xfu);
    wr(mt.se, GENI_OUTPUT_CTRL, 0x7f);
    wr(mt.se, GENI_FORCE_DEFAULT, 1);
    wr(mt.se, SE_IRQ_EN, rd(mt.se, SE_IRQ_EN) | 0xfu);
    wr(mt.se, GENI_DMA_MODE_EN, 1);
    wr(mt.se, SE_GSI_EVENT_EN, 0);
    wr(mt.se, GENI_RX_WM, 13);
    wr(mt.se, GENI_RX_RFR_WM, 14);
    wr(mt.se, GENI_M_IRQ_EN, rd(mt.se, GENI_M_IRQ_EN) | M_CMD_DONE | 1u << 30 | 1u << 26 | 1u << 27);
    wr(mt.se, SPI_LOOPBACK, 0);
    wr(mt.se, SPI_DEMUX_SEL, 0);
    wr(mt.se, SPI_CPHA, 0);
    wr(mt.se, SPI_CPOL, 0);
    wr(mt.se, SPI_DEMUX_OUT_INV, 0);
    wr(mt.se, SPI_TRANS_CFG, rd(mt.se, SPI_TRANS_CFG) & ~(1u << 1));
    spiPacking();
    wr(mt.se, SPI_WORD_LEN, 8 - 4);
    wr(mt.se, GENI_CLK_SEL, 0);
    wr(mt.se, GENI_SER_M_CLK_CFG, clkDiv << 4 | 1u);
    return 0;
}
// One full-duplex (rx != nullptr) or write-only transfer, len <= 64, CS held throughout.
int spiXfer(const uint8_t *tx, uint8_t *rx, unsigned len) {
    uint8_t *txb = mt.dma, *rxb = mt.dma + 128;
    uint64_t txa = mt.dmaPa, rxa = mt.dmaPa + 128;
    uint32_t mIrq = 0, txs = 0, rxs = 0;
    unsigned us;
    if (len == 0 || len > DMA_MAX) return 1;
    if (!waitClear(mt.se, GENI_STATUS, 1u, 1000)) return 2;
    for (unsigned i = 0; i < DMA_MAX; i++) {
        txb[i] = i < len ? tx[i] : 0;
        rxb[i] = 0;
    }
    flush_dcache64((addr64_t)txa, DMA_MAX, TRUE);
    flush_dcache64((addr64_t)rxa, DMA_MAX, TRUE);
    wr(mt.se, GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr(mt.se, SE_DMA_TX_IRQ_CLR, 0xffffffffu);
    wr(mt.se, SE_DMA_RX_IRQ_CLR, 0xffffffffu);
    wr(mt.se, SPI_TX_TRANS_LEN, len);
    if (rx) wr(mt.se, SPI_RX_TRANS_LEN, len);
    wr(mt.se, GENI_M_CMD0, (rx ? (SPI_TX_ONLY | SPI_RX_ONLY) : SPI_TX_ONLY) << 27);
    if (rx) {
        wr(mt.se, SE_DMA_RX_PTR_L, (uint32_t)rxa);
        wr(mt.se, SE_DMA_RX_PTR_H, (uint32_t)(rxa >> 32));
        wr(mt.se, SE_DMA_RX_ATTR, 0);
        wr(mt.se, SE_DMA_RX_LEN, len);
    }
    wr(mt.se, SE_DMA_TX_PTR_L, (uint32_t)txa);
    wr(mt.se, SE_DMA_TX_PTR_H, (uint32_t)(txa >> 32));
    wr(mt.se, SE_DMA_TX_ATTR, 1);   // GENI_SE_DMA_EOT_BUF
    wr(mt.se, SE_DMA_TX_LEN, len);
    for (us = 0; us < 200000; us++) {
        mIrq = rd(mt.se, GENI_M_IRQ_STATUS);
        txs = rd(mt.se, SE_DMA_TX_IRQ_STAT);
        rxs = rd(mt.se, SE_DMA_RX_IRQ_STAT);
        if (mIrq & M_ERR_MASK) return 3;
        if ((mIrq & M_CMD_DONE) && (txs & 1u) && (!rx || (rxs & 1u))) break;
        IODelay(1);
    }
    if (us == 200000) {
        native_marble_touch_stats[6] = mIrq;
        native_marble_touch_stats[7] = txs << 16 | (rxs & 0xffff);
        return 5;
    }
    if (rx) {
        flush_dcache64((addr64_t)rxa, DMA_MAX, TRUE);   // drop stale lines, see DMA data
        for (unsigned i = 0; i < len; i++) rx[i] = rxb[i];
    }
    wr(mt.se, GENI_M_IRQ_CLEAR, mIrq);
    return 0;
}

int gtWrite(uint32_t addr, const uint8_t *data, unsigned n) {
    uint8_t tx[5 + 16];
    if (n > 16) return 1;
    tx[0] = 0xf0;
    tx[1] = (uint8_t)(addr >> 24);
    tx[2] = (uint8_t)(addr >> 16);
    tx[3] = (uint8_t)(addr >> 8);
    tx[4] = (uint8_t)addr;
    for (unsigned i = 0; i < n; i++) tx[5 + i] = data[i];
    return spiXfer(tx, nullptr, 5 + n);
}
int gtRead(uint32_t addr, uint8_t *data, unsigned n) {
    uint8_t tx[8 + 48], rx[8 + 48];
    if (n > 48) return 1;
    tx[0] = 0xf1;
    tx[1] = (uint8_t)(addr >> 24);
    tx[2] = (uint8_t)(addr >> 16);
    tx[3] = (uint8_t)(addr >> 8);
    tx[4] = (uint8_t)addr;
    tx[5] = tx[6] = tx[7] = 0xff;
    for (unsigned i = 0; i < n; i++) tx[8 + i] = 0xff;
    int r = spiXfer(tx, rx, 8 + n);
    for (unsigned i = 0; i < n; i++) data[i] = rx[8 + i];
    return r;
}
int gtReadBig(uint32_t addr, uint8_t *dst, unsigned n) {
    while (n) {
        unsigned c = n > 48 ? 48 : n;
        int r = gtRead(addr, dst, c);
        if (r) return r;
        addr += c;
        dst += c;
        n -= c;
    }
    return 0;
}
uint32_t sum16(const uint8_t *p, unsigned n) {
    uint32_t s = 0;
    while (n--) s += *p++;
    return s & 0xffffu;
}
// goodix_berlin_parse_ic_info(): touch_data_addr, or 0 with *why set.
uint32_t touchAddr(uint32_t *why) {
    uint8_t l[2];
    if (gtRead(GT_IC_INFO_ADDR, l, 2)) {*why = 1; return 0;}
    unsigned len = l[0] | l[1] << 8;
    if (len < 64 || len >= IC_INFO_MAX) {*why = 2 | len << 8; return 0;}
    if (gtReadBig(GT_IC_INFO_ADDR, gIcInfo, len)) {*why = 3; return 0;}
    if (sum16(gIcInfo, len - 2) != (uint32_t)(gIcInfo[len - 2] | gIcInfo[len - 1] << 8)) {*why = 4; return 0;}
    unsigned off = 2 + 16 + 10 + 4;   // length, version, feature, drv/sen/button/force
    for (int i = 0; i < 5; i++) {     // five counted le16 lists
        off += 1 + gIcInfo[off] * 2;
        if (off + 48 > len) {*why = 5; return 0;}
    }
    // misc.touch_data_addr is at +44
    return gIcInfo[off + 44] | gIcInfo[off + 45] << 8 | gIcInfo[off + 46] << 16 | (uint32_t)gIcInfo[off + 47] << 24;
}

// Panel pixels (1080x2400 portrait) -> the HID producer's axis maxima (normalized again by NativeHidInput).
void publish(uint32_t mask, const int *x, const int *y) {
    uint32_t seq = native_touch_seq;
    native_touch_seq = seq | 1u;
    __asm__ volatile("dmb ish" ::: "memory");
    unsigned n = 0;
    for (unsigned id = 0; id < kMax && n < TOUCH_FINGERS_OUT; ++id) {
        if (!(mask & (1u << id))) continue;
        native_touch_ids[n] = (int)id;
        native_touch_xs[n] = (int)((int64_t)x[id] * 30480 / 1080);
        native_touch_ys[n] = (int)((int64_t)y[id] * 20320 / 2400);
        ++n;
    }
    native_touch_count = n;
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = (seq | 1u) + 1u;
    void (*sink)(void *) = __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE);
    if (sink) sink(gTouchSinkContext);
}
void report(uint32_t mask, const int *x, const int *y) {
    bool changed = mask != mt.active;
    for (unsigned id = 0; id < kMax; ++id) {
        uint32_t bit = 1u << id;
        if (mask & bit) {
            if (!(mt.active & bit)) {
                native_marble_touch_stats[4] = native_marble_touch_stats[4] + 1;
                if (mt.log) printf("marble-touch: down id=%u x=%d y=%d\n", id, x[id], y[id]);
            }
            if (x[id] != mt.x[id] || y[id] != mt.y[id]) changed = true;
            mt.x[id] = x[id];
            mt.y[id] = y[id];
        } else if (mt.active & bit) {
            if (mt.log) printf("marble-touch: up id=%u x=%d y=%d\n", id, mt.x[id], mt.y[id]);
        }
    }
    mt.active = mask;
    if (changed) publish(mask, x, y);
}
// One poll: status (0x80 touch), count in request_type & 15, header checksum over 6 bytes, 8-byte points (status id<<4, x, y,
// w). Up to 2 points per 26-byte read; more are fetched behind the first 18 bytes. The status byte is zeroed afterwards so the
// firmware can post the next frame.
int pollOnce(uint32_t taddr) {
    uint8_t ev[26 + 64], zero = 0;
    int x[kMax] = {0}, y[kMax] = {0};
    uint32_t mask = 0;
    int r = gtRead(taddr, ev, 26);
    if (r) return r;
    if (!ev[0]) return 0;
    native_marble_touch_stats[3] = native_marble_touch_stats[3] + 1;
    if (sum16(ev, 6) != (uint32_t)(ev[6] | ev[7] << 8)) {
        (void)gtWrite(taddr, &zero, 1);
        return 100;
    }
    if (ev[0] & 0x80) {
        unsigned n = ev[2] & 0xfu;
        if (n > kMax) n = kMax;
        if (n > 2) {
            r = gtReadBig(taddr + 26, ev + 26, (n - 2) * 8);
            if (r) return r;
        }
        for (unsigned i = 0; i < n; i++) {
            const uint8_t *p = &ev[8 + i * 8];
            unsigned id = p[0] >> 4, type = p[0] & 0xfu;
            unsigned px = (p[2] | p[3] << 8) / 10u, py = (p[4] | p[5] << 8) / 10u;
            if (type == 1 || type == 3 || id >= kMax || (mask & (1u << id))) continue;   // stylus / bad id / duplicate
            x[id] = (int)(px > 1079 ? 1079 : px);
            y[id] = (int)(py > 2399 ? 2399 : py);
            mask |= 1u << id;
        }
    }
    (void)gtWrite(taddr, &zero, 1);
    report(mask, x, y);
    return 0;
}

void fail(unsigned stage, int error, const char *what) {
    native_marble_touch_stats[0] = 0x80000000u | stage;
    native_marble_touch_stats[1] = (uint32_t)error;
    printf("marble-touch: FAILED at %s (stage %u, error %#x)\n", what, stage, (unsigned)error);
}

void touchThread(void *, wait_result_t) {
    unsigned delaySeconds = 20, logOn = 1;
    PE_parse_boot_argn("marble-touch-delay", &delaySeconds, sizeof(delaySeconds));
    PE_parse_boot_argn("marble-touch-log", &logOn, sizeof(logOn));
    mt.log = logOn != 0;
    printf("marble-touch: starting in %u s\n", delaySeconds);
    IOSleep(delaySeconds * 1000u);
    native_marble_touch_stats[0] = 1;
    mt.gcc = ml_io_map(kGccPa, 0x80000);   // QUP vote is at +0x62008
    mt.tlmm = ml_io_map(kTlmmPa, 0x40000);
    mt.se = ml_io_map(kSePa, 0x4000);
    mt.rsc = ml_io_map(kRscPa, 0x4000);
    mt.db = ml_io_map(kCmdDbPa, 0x20000);
    if (!mt.gcc || !mt.tlmm || !mt.se || !mt.rsc || !mt.db) {fail(1, 0, "MMIO mapping"); return;}
    // SE-DMA goes through apps-SMMU stream 0x5a3, which this UEFI leaves unmapped: a DMA from an ordinary kernel page resets the phone.
    // NativeUfs sets up a pass-through for it and hands over its DMA page (marble-touch-smmu=1); without that, stop before any DMA.
    if (!(native_touch_dma_stream & 0x80000000u) || !native_touch_dma_va || !native_touch_dma_pa) {
        fail(2, 2, "no SMMU stream for SE4 DMA (boot with marble-touch-smmu=1)"); return;
    }
    mt.dma = native_touch_dma_va;
    mt.dmaPa = native_touch_dma_pa;
    printf("marble-touch: dma stream=%#x\n", native_touch_dma_stream);
    bzero(mt.dma, PAGE_SIZE);
    native_marble_touch_stats[0] = 2;
    if (!se4Clock()) {fail(3, 0, "SE4 clock"); return;}
    spiPins();
    printf("marble-touch: se4 fw=%#x ifdis=%#x dma_pa=%#llx\n", rd(mt.se, GENI_FW_REV_RO), rd(mt.se, GENI_IF_DISABLE_RO),
        (unsigned long long)mt.dmaPa);
    IOSleep(300);     // let the USB log drain: a reset loses the last ~30 ms of lines
    native_marble_touch_stats[0] = 3;
    int r = power();
    if (r) {fail(4, r, "power-up (0x1xx vddio ldoc2, 0x2xx avdd ldoc9)"); return;}
    printf("marble-touch: rails on, reset released\n");
    IOSleep(300);
    native_marble_touch_stats[0] = 4;
    r = spiInit(4);   // 19.2 MHz / 4 = 4.8 MHz
    if (r) {fail(5, r, "SPI init"); return;}
    printf("marble-touch: spi init ok, first DMA next\n");
    IOSleep(300);     // dev-confirm window plus firmware boot (and log drain)
    uint32_t why = 0, taddr = touchAddr(&why);
    printf("marble-touch: touch_data_addr=%#x why=%#x\n", taddr, why);
    if (!taddr) {
        fail(6, (int)why, "ic_info (why 1/3 = SPI xfer, 2 = length, 4 = checksum)");
        printf("marble-touch: last xfer m_irq=%#x tx/rx=%#x\n", native_marble_touch_stats[6], native_marble_touch_stats[7]);
        return;
    }
    native_marble_touch_stats[0] = 5;
    printf("marble-touch: polling (8 ms)\n");
    unsigned errors = 0;
    for (;;) {
        r = pollOnce(taddr);
        native_marble_touch_stats[2] = native_marble_touch_stats[2] + 1;
        if (r) {
            native_marble_touch_stats[5] = native_marble_touch_stats[5] + 1;
            if ((errors++ % 200u) == 0) printf("marble-touch: poll err=%d\n", r);
            if (errors == 10) {
                int z[kMax] = {0};
                report(0, z, z);
            }
        } else {
            errors = 0;
        }
        IOSleep(8);
    }
}
}   // namespace

// Called from native_legacy_display_late_probe (end of bsd_autoconf): the thread waits marble-touch-delay seconds first.
void native_marble_touch_start(void) {
    unsigned on = 0;
    if (!PE_parse_boot_argn("marble-touch", &on, sizeof(on)) || on != 1) return;
    static bool started;
    if (started) return;
    started = true;
    thread_t thread;
    kern_return_t kr = kernel_thread_start(touchThread, nullptr, &thread);
    if (kr == KERN_SUCCESS) thread_deallocate(thread);
    else printf("marble-touch: kernel_thread_start failed %d\n", kr);
}
