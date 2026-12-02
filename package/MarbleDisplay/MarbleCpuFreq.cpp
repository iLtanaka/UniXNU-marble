// marble (POCO F5, SM7475) CPU frequency through the EPSS block, port of HakiOS xnu/patches/0085-marble-cpufreq-epss.patch.
//
// Mainline sm8450.dtsi cpufreq@17d91000 ("qcom,cpufreq-epss"): three frequency domains, one 0x1000 window each:
// cores 0-3 (A510), 4-6 (A710), 7 (X2). Register layout = epss_soc_data in Linux drivers/cpufreq/qcom-cpufreq-hw.c:
// frequency LUT of 4-byte rows at +0x100 (bits 31:30 clock source, 7:0 L value; source 0 = the fixed 300 MHz alternate
// clock, otherwise L * 19.2 MHz), performance-state register at +0x320 (selects a LUT row; the hardware switches the
// clock and voltage itself). Linux ends the table at the first repeated frequency.
//
// Boot args: marble-cpufreq=1 sets every domain to its fastest row (marble-cpufreq-max=<MHz> caps it); marble-cpufreq=2
// only logs the tables and the current state. Called once from native_legacy_display_late_probe.
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <kern/thread.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern "C" void native_marble_cpufreq_init(void);
extern "C" {volatile uint32_t native_marble_cpufreq_state[3];}   // per domain: chosen row | kHz/1000 << 8, bit 31 written

namespace {
constexpr uint32_t kDomain0 = 0x17d91000u, kDomainSize = 0x1000u, kDomains = 3, kLut = 0x100u, kPerfState = 0x320u, kRows = 40;
inline uint32_t rd(vm_offset_t base, uint32_t off) {return *reinterpret_cast<volatile uint32_t *>(base + off);}
inline uint32_t khz(uint32_t row) {return (row >> 30) ? (row & 0xffu) * 19200u : 300000u;}
}

// Display boot 23 (2026-12-03): with the call made directly from the late probe the phone reset before the USB log came up (gray screen).
// Run it on its own thread after marble-cpufreq-delay seconds (default 30) so the log is up, and print before every first access.
static void cpufreqThread(void *, wait_result_t) {
    unsigned mode = 0, capMhz = 0, delay = 30;
    PE_parse_boot_argn("marble-cpufreq", &mode, sizeof(mode));
    PE_parse_boot_argn("marble-cpufreq-delay", &delay, sizeof(delay));
    IOSleep(delay * 1000u);
    PE_parse_boot_argn("marble-cpufreq-max", &capMhz, sizeof(capMhz));
    static const char *const names[kDomains] = {"A510 cpu0-3", "A710 cpu4-6", "X2 cpu7"};
    for (unsigned d = 0; d < kDomains; d++) {
        const vm_offset_t base = ml_io_map(kDomain0 + d * kDomainSize, kDomainSize);
        if (!base) {IOLog("marble-cpufreq: domain %u map failed\n", d); continue;}
        IOLog("marble-cpufreq: domain %u mapped %#x, reading LUT\n", d, kDomain0 + d * kDomainSize); IOSleep(300);
        int best = -1;
        uint32_t bestKhz = 0, prevKhz = 0, rows = 0;
        for (unsigned i = 0; i < kRows; i++) {
            const uint32_t row = rd(base, kLut + i * 4), f = khz(row);
            if ((row & 0xffu) == 0 || (i > 0 && f == prevKhz)) break;
            prevKhz = f; rows++;
            if (capMhz && f > capMhz * 1000u) continue;
            if (f > bestKhz) {bestKhz = f; best = (int)i;}
        }
        const uint32_t before = rd(base, kPerfState);
        IOLog("marble-cpufreq: %s rows=%u current row %u = %u MHz, fastest%s row %d = %u MHz\n", names[d], rows, before,
              before < rows ? khz(rd(base, kLut + before * 4)) / 1000u : 0u, capMhz ? " allowed" : "", best, bestKhz / 1000u);
        if (best < 0) continue;
        native_marble_cpufreq_state[d] = (uint32_t)best | (bestKhz / 1000u) << 8;
        if (mode != 1) continue;
        *reinterpret_cast<volatile uint32_t *>(base + kPerfState) = (uint32_t)best;
        __asm__ volatile("dsb sy" ::: "memory");
        IODelay(20000);
        native_marble_cpufreq_state[d] |= 0x80000000u;
        IOLog("marble-cpufreq: %s perf state %u -> %d, reads back %u\n", names[d], before, best, rd(base, kPerfState));
    }
}

void native_marble_cpufreq_init(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("marble-cpufreq", &mode, sizeof(mode)) || (mode != 1 && mode != 2)) return;
    thread_t thread;
    if (kernel_thread_start(cpufreqThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
