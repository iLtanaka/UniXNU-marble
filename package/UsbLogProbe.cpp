// SPDX-License-Identifier: BSD-2-Clause-Patent
// marble board entry of the polled CDC-ACM kernel-log gadget (package/MarbleUsbLog.c):
// boot-argument gate and worker thread, modelled on UniXNU-sheng package/UsbProbe.cpp:17-47
// (sheng_usb_probe: PE_parse_boot_argn gate, kernel_thread_start worker, thread_deallocate).
// Nothing here runs unless the kernel command line carries usblog=1 (probe only)
// or usblog=2 (full gadget), so the default boot is untouched.
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <kern/misc_protos.h>

extern "C" void marble_usb_log_start(void);

static void worker(void *, wait_result_t) {
    // Let the early boot settle before the first register touches, as the
    // sheng USB worker does (UsbProbe.cpp:18).
    IOSleep(3000);
    marble_usb_log_start();
    thread_terminate(current_thread());
}

extern "C" void marble_usb_log_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("usblog", &enabled, sizeof enabled) || !enabled) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else printf("usblog: worker thread could not start\n");
}
