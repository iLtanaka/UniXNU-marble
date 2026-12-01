// SPDX-License-Identifier: BSD-2-Clause-Patent
// Start the source-built MarbleUfs adapter after the original storage family loads.
// Modeled on UniXNU-sheng package/SourceStorage.cpp, reduced to its registration core:
// the policy bundle only in NATIVE_VERIFIED_BLOCK builds, no Data RAM disk, no BootLog, no benchmark, no BootReset. The hook that calls
// native_source_storage_start is patches/xnu-12377/marble-source-storage-runtime.patch
// (bsd_init.c, weak import), the same hook sheng uses.
//
// Boot argument native-source-storage=1 gates the whole path; without it nothing
// registers and no MMIO is touched (MarbleUfs's own probe/root arguments add the
// second gate, see package/MarbleUfs/MARBLE.md).
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>

extern kmod_info_t g_kernel_kmod_info;
// The deferred static constructors of the source archive's late-registered objects
// (build-marble-ufs.py globalizes them via llvm-objcopy).
extern "C" void source_storage_base_init(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
extern "C" void source_storage_ufs_init(void) __asm__("__GLOBAL__sub_I_NativeUfs.cpp");
extern "C" IOService *native_ufs_source_create(void);
// marble-ios27-bringup.patch (from sheng) references these weakly; sheng defines them in BootLog.c and BootWatchdogPolicy.c.
// The kernel's static link needs a definition: no log writer (bsd_init skips its wait), no launchd job policy.
extern "C" __attribute__((weak, visibility("hidden"))) volatile uint32_t boot_log_rounds = 0;
extern "C" __attribute__((weak, visibility("hidden"))) int sheng_boot_watchdog_policy(void *, uint64_t) { return 0; }

#if defined(MARBLE_RAM_BLOCK) && MARBLE_RAM_BLOCK
// UniXNU drivers/RamBlock: the Data seed disk (build-marble-ufs.py adds it with CONFIG_XNU_NATIVE_RAM_BLOCK).
extern "C" void source_storage_ram_init(void) __asm__("__GLOBAL__sub_I_NativeRamBlock.cpp");
// RamBlock weak-imports the loader-memory release of the macOS profile (payload-addon-release.patch), which this
// iOS kernel does not carry; the static kernel link cannot leave it undefined. false = keep the seed pages
// (only consulted with boot-payload-release=1).
extern "C" __attribute__((weak, visibility("hidden"))) bool ml_static_mfree_prepare(vm_offset_t, vm_size_t) { return false; }

// The Data seed the loader placed in /chosen/memory-map (as sheng SourceStorage.cpp start_data_disk).
static void start_data_disk(IOService *provider)
{
    IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    const bool seed = map && (map->getProperty("PackedRAMDisk") || map->getProperty("RAMDisk"));
    OSSafeReleaseNULL(map);
    if (!seed) return;
    IOService *disk = OSDynamicCast(IOService, OSMetaClass::allocClassWithName("NativeRamBlock"));
    if (!disk) panic("MarbleSourceStorage: cannot allocate the Data disk");
    const char *step = !disk->init() ? "init" : !disk->attach(provider) ? "attach" : !disk->start(provider) ? "start" : nullptr;
    if (step) panic("MarbleSourceStorage: Data disk %s failed", step);
    printf("MarbleSourceStorage: Data disk started\n");
}
#endif
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
// package/SourceRootPolicies.cpp: copies and authenticates the /chosen/memory-map RootPolicies bundle.
extern "C" bool native_source_root_policies_load(void);
#endif
// NativeUfs records how far root start got and the last soft-failure reason.
extern "C" volatile uint32_t native_ufs_root_step;
extern "C" const char *volatile native_ufs_root_failure;

// NativeUfs polls the optional board diagnostic during window reads. The minimal
// kernel does not include it; a weak definition keeps the archive linkable and is
// replaced when a diagnostic component is built in.
extern "C" __attribute__((weak)) void boot_progress_poll(void) {}

static const OSMetaClass *storageParent;

// Used only by the deferred source IOBlockStorageDevice metaclass constructor.
// The C++ class name stays unchanged for compiler-authored arm64e discriminators
// (build-marble-ufs.py registers it as "UniXNUBlockStorageDevice" below the
// original kext class, as sheng's build does).
extern "C" const OSMetaClass *native_source_storage_parent(void)
{
    if (!storageParent) panic("MarbleSourceStorage: metaclass initialized before original family");
    return storageParent;
}

extern "C" void native_source_storage_start(void)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("native-source-storage", &enabled, sizeof(enabled)) || enabled != 1)
        return;
    OSReturn status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
    if (status != kOSReturnSuccess)
        panic("MarbleSourceStorage: IOStorageFamily load failed %x", status);
    const OSSymbol *name = OSSymbol::withCString("IOBlockStorageDevice");
    storageParent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    if (name) name->release();
    if (!storageParent || storageParent->getClassSize() != sizeof(IOBlockStorageDevice))
        panic("MarbleSourceStorage: original base layout %u differs from source %lu",
              storageParent ? storageParent->getClassSize() : 0, sizeof(IOBlockStorageDevice));
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
    // As sheng SourceStorage.cpp: authenticate the policies before registering hardware-facing
    // classes (NativeUfs selects a window's policy from them), and load APFS for the root mount.
    if (!native_source_root_policies_load())
        panic("MarbleSourceStorage: root policy handoff or authentication failed");
    status = OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs");
    if (status != kOSReturnSuccess)
        panic("MarbleSourceStorage: APFS load failed %x", status);
#endif
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) panic("MarbleSourceStorage: cannot begin class registration");
    source_storage_base_init();
    source_storage_ufs_init();
#if defined(MARBLE_RAM_BLOCK) && MARBLE_RAM_BLOCK
    source_storage_ram_init();
#endif
    status = OSMetaClass::postModLoad(handle);
    if (status != kOSReturnSuccess)
        panic("MarbleSourceStorage: class registration failed %x", status);

    OSDictionary *matching = IOService::serviceMatching("IOPlatformExpertDevice");
    IOService *provider = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    if (!provider) panic("MarbleSourceStorage: platform root unavailable");
    IOService *driver = native_ufs_source_create();
    if (!driver) panic("MarbleSourceStorage: cannot allocate UFS service");
    const char *step = !driver->init() ? "init" : !driver->attach(provider) ? "attach" :
                       !driver->start(provider) ? "start" : nullptr;
    if (step)
        panic("MarbleSourceStorage: UFS %s failed (root step %u: %s)", step, native_ufs_root_step,
              native_ufs_root_failure ? native_ufs_root_failure : "no reason recorded");
    printf("MarbleSourceStorage: UFS started through public IOStorageFamily interface\n");
#if defined(MARBLE_RAM_BLOCK) && MARBLE_RAM_BLOCK
    start_data_disk(provider);
#endif
}
