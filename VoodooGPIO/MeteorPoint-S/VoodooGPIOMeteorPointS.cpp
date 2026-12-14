//
//  VoodooGPIOMeteorPointS.cpp
//  VoodooGPIO
//

#include "VoodooGPIOMeteorPointS.hpp"
#include <i386/cpuid.h>
#include <IOKit/IODeviceMemory.h>
#include <pexpert/pexpert.h>

OSDefineMetaClassAndStructors(VoodooGPIOMeteorPointS, VoodooGPIOIntel);

bool VoodooGPIOMeteorPointS::start(IOService *provider) {
    auto acpi = OSDynamicCast(IOACPIPlatformDevice, provider);
    if (!acpi || provider->getDeviceMemoryCount())
        return false; // Reject the old SSDT with fixed SoC addresses.

    // Only the hardware numbers are needed to save and restore pad state.
    for (unsigned i = 0; i < ARRAY_SIZE(mtps_pins); i++)
        mtps_pins[i].number = i;
    configureHostIRQ = true;
    pins = mtps_pins;
    npins = ARRAY_SIZE(mtps_pins);
    communities = mtps_communities;
    ncommunities = ARRAY_SIZE(mtps_communities);

    // PGPI._CRS order, omitting the non-GPIO community at 0x6c0000.
    static const UInt32 offsets[] = { 0x6e0000, 0x6d0000, 0x6b0000, 0x6a0000, 0x690000 };
    static_assert(ARRAY_SIZE(offsets) == ARRAY_SIZE(mtps_communities), "PGPI BAR count");
    UInt64 base = 0;
    UInt32 allow = 0;
    bool enabled = PE_parse_boot_argn("-vgpio-mtp-allow-irq", &allow, sizeof(allow)) ||
                   PE_parse_boot_argn("vgpio-mtp-allow-irq", &allow, sizeof(allow));
    IOReturn status = acpi->evaluateInteger("RBAR", &base);
    setProperty("PCHBaseStatus", status, 32);
    setProperty("PCHBase", base, 64);
    UInt32 cpu[4];
    do_cpuid(0x80000008, cpu);
    if (enabled && allow && status == kIOReturnSuccess && base && !(base & 0xffffff) &&
        (base >> (cpu[0] & 0xff)) == 0) {
        OSArray *ranges = OSArray::withCapacity(ARRAY_SIZE(offsets));
        if (!ranges)
            return false;
        for (UInt32 offset : offsets) {
            IODeviceMemory *range = IODeviceMemory::withRange(base + offset, 0x10000);
            bool added = range && ranges->setObject(range);
            OSSafeReleaseNULL(range);
            if (!added) {
                ranges->release();
                return false;
            }
        }
        provider->setDeviceMemory(ranges);
        ranges->release();
    }

    return VoodooGPIOIntel::start(provider);
}
