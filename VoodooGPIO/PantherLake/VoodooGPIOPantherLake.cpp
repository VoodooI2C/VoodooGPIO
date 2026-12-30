//
//  VoodooGPIOPantherLake.cpp
//  VoodooGPIO
//
//  Panther Lake (PTL / Xe3) GPIO community 3 (GPI3) driver.
//
//  Why this class exists at all: upstream VoodooGPIOIntel::intel_gpio_irq_mask_unmask()
//  and the two IRQ handlers use community->is_offset, and upstream already
//  defaults that to 0x100 for every platform that does not set it. Panther Lake
//  keeps GPI_IS at 0x300 (ACPI _DSD, and what Linux' INTC105F driver programs),
//  so the whole fix is "a community descriptor that carries the right offsets",
//  not a change to the shared interrupt code.
//

#include "VoodooGPIOPantherLake.hpp"

#include <IOKit/IOMemoryDescriptor.h>

OSDefineMetaClassAndStructors(VoodooGPIOPantherLake, VoodooGPIOIntel);

#define PTL_TOUCHPAD_PIN 35

/*
 * Extract a scalar from the nested ACPI _DSD package.  The firmware publishes
 * one flat list of "intc-gpio-*" properties plus hierarchical group nodes; the
 * values we need live in the flat list.  Traverse both shapes defensively and
 * ignore anything that is not the expected string/number pair.
 */
static OSObject *ptl_dsd_property(OSObject *object, const char *key, unsigned depth = 0) {
    OSArray *array = OSDynamicCast(OSArray, object);
    if (!array || depth > 8 || array->getCount() > 512)
        return nullptr;

    if (array->getCount() == 2) {
        OSString *name = OSDynamicCast(OSString, array->getObject(0));
        if (name && name->isEqualTo(key))
            return array->getObject(1);
    }

    for (unsigned i = 0; i < array->getCount(); i++) {
        OSObject *found = ptl_dsd_property(array->getObject(i), key, depth + 1);
        if (found)
            return found;
    }
    return nullptr;
}

static bool ptl_dsd_number(OSObject *object, const char *key, UInt32 *value) {
    OSNumber *number = OSDynamicCast(OSNumber, ptl_dsd_property(object, key));
    if (!number || number->unsigned64BitValue() > 0xFFFFFFFFULL)
        return false;
    *value = number->unsigned32BitValue();
    return true;
}

/*
 * This personality matches every ACPI device carrying INTC10BC/INTC105F, and
 * there are five of them (GPI0/GPI1/GPI3/GPI4/GPI5). Only GPI3 is the community
 * that _SB.PC00.I2C1.TPD0's GpioInt refers to (pin 35), so starting on the other
 * four would give VoodooI2C a GPIO service that programs the wrong BAR -- the
 * touchpad would get no interrupts and unrelated pads could see spurious
 * activity.
 *
 * The gate is here rather than in the personality because
 *   - IOPropertyMatch on _UID is not usable: _UID is not published as a
 *     matchable property of the ACPI nub (it only shows up in the ACPI plane
 *     dump, not as an IOKit matching key), and a match that never fires would
 *     silently disable the driver;
 *   - IOProbeScore only orders probes, it does not stop the loser from being
 *     started later by another pass.
 *
 * Every decision is published on the provider (the ACPI device), which outlives
 * this driver instance even when start() returns false. That is deliberate: the
 * v316 experiment published diagnostics on the driver instance, and a failed
 * instance is detached and released, so the properties were unreadable exactly
 * when they were needed (see docs/ptl-gpio-interrupt.md).
 */
bool VoodooGPIOPantherLake::start(IOService *provider) {
    VoodooGPIOLogInit();

    /*
     * metaCast() by name instead of OSDynamicCast(): the latter emits a
     * reference to IOACPIPlatformDevice::metaClass, which cannot be bound by a
     * kext that is loaded at runtime rather than at boot (kmutil: "could not
     * find a kext which exports this symbol"). Same workaround as
     * VoodooI2C commit 927797d for VoodooGPIO's own metaclass.
     */
    IOACPIPlatformDevice *acpi =
        provider ? static_cast<IOACPIPlatformDevice *>(
                       provider->metaCast("IOACPIPlatformDevice"))
                 : nullptr;
    UInt32 uid = 0;
    IOReturn uidRet = kIOReturnNotAttached;
    const char *name = provider ? provider->getName() : nullptr;

    if (acpi)
        uidRet = acpi->evaluateInteger("_UID", &uid);

    bool nameIsGpi3 = (name != nullptr) && (strcmp(name, "GPI3") == 0);
    bool accept = (uidRet == kIOReturnSuccess) ? (uid == 3) : nameIsGpi3;

    VoodooGPIOLog("ptl start name_gpi3=%u uid=%u uid_ret=0x%x accept=%u memcount=%u",
                  nameIsGpi3 ? 1u : 0u, (unsigned)uid, (unsigned)uidRet,
                  accept ? 1u : 0u,
                  (unsigned)(provider ? provider->getDeviceMemoryCount() : 0));

    if (provider) {
        provider->setProperty("ptl-gpio-uid", (unsigned long long)uid, 32);
        provider->setProperty("ptl-gpio-uid-ret", (unsigned long long)uidRet, 32);
        provider->setProperty("ptl-gpio-accept", accept ? "yes" : "no");
        provider->setProperty("ptl-gpio-memcount",
                              (unsigned long long)provider->getDeviceMemoryCount(), 32);
    }

    if (!accept) {
        /*
         * All five INTC10BC communities share GSI14 on this platform. Linux
         * probes every INTC105F device and runs intel_gpio_irq_init() on each,
         * masking GPI_IE and clearing GPI_IS for every community.  We only
         * publish the touchpad's community as a VoodooGPIO service, but the
         * other four can still hold the shared GSI14 line if firmware left
         * any interrupt enabled/pending.  Quiesce them here before refusing
         * to start; this is write-only register hygiene, no service or IRQ
         * handler is published for them.
         */
        if (acpi && uidRet == kIOReturnSuccess)
            quiesceNonTouchpadCommunity(acpi, uid);
        IOLog("%s::%s is not the touchpad GPIO community (_UID %u, need 3), skipping\n",
              getName(), name ? name : "(null)", (unsigned)uid);
        VoodooGPIOLog("ptl skip community uid=%u name_gpi3=%u",
                      (unsigned)uid, nameIsGpi3 ? 1u : 0u);
        return false;
    }

    this->pins = ptl_pins;
    this->npins = ARRAY_SIZE(ptl_pins);
    this->groups = nullptr;
    this->ngroups = 0;
    this->functions = nullptr;
    this->nfunctions = 0;
    this->communities = ptl_communities;
    this->ncommunities = ARRAY_SIZE(ptl_communities);

    IOLog("%s::Loading GPIO data for Panther Lake GPI3 (85 pads, GPI_IS 0x300)\n",
          getName());
    VoodooGPIOLog("ptl gpi3 loading pins=%zu communities=%zu",
                  this->npins, this->ncommunities);

    extendedIrqPath = true;
    bool result = VoodooGPIOIntel::start(provider);
    VoodooGPIOLog("ptl gpi3 start result=%u", result ? 1u : 0u);
    if (result)
        startInterruptSelfTest(PTL_TOUCHPAD_PIN);
    return result;
}

bool VoodooGPIOPantherLake::prepareInterruptHardware() {
    /*
     * Firmware leaves the touchpad pad routed straight to the IOxAPIC
     * (GPIROUTIOXAPIC=1, PADCFG0=0x80900102). While that bit is set the pad's
     * raw level reaches the interrupt controller independently of the GPIO
     * interrupt logic, so any consumer of the GPI3 interrupt (either the GPIO
     * driver's own ISR or nothing but an enabled line) sees a level storm as
     * soon as a finger asserts the line. Linux clears these bits when a pad is
     * handed to a GPIO client (intel_gpio_set_gpio_mode); do it once before
     * VoodooGPIOIntel::start() masks interrupts or publishes the service, so
     * no client can race the route clear.
     */
    struct intel_community *community = ncommunities ? &communities[0] : NULL;
    if (community && community->regs && community->pad_regs &&
        PTL_TOUCHPAD_PIN >= community->pin_base &&
        PTL_TOUCHPAD_PIN - community->pin_base < community->npins) {
        /* Panther Lake uses 4 dwords per pad (see the header note). */
        unsigned padno = PTL_TOUCHPAD_PIN - community->pin_base;
        IOVirtualAddress padcfg = community->pad_regs + PTL_PADCFG0 + padno * 16;
        UInt32 value = readl(padcfg);
        VoodooGPIOLog("ptl pad%u padcfg0_before=0x%08x",
                      PTL_TOUCHPAD_PIN, (unsigned)value);
        if (value & PTL_PADCFG0_ROUTE_MASK) {
            writel(value & ~PTL_PADCFG0_ROUTE_MASK, padcfg);
            UInt32 after = readl(padcfg);
            IOLog("%s::cleared direct-IRQ route on pin %u (PADCFG0 0x%08x -> 0x%08x)\n",
                  getName(), PTL_TOUCHPAD_PIN, value, after);
            VoodooGPIOLog("ptl pad%u padcfg0_after=0x%08x",
                          PTL_TOUCHPAD_PIN, (unsigned)after);
        }
    }

    return true;
}

static bool ptl_dsd_group_name(OSObject *object, char *out, size_t out_size) {
    OSString *string = OSDynamicCast(OSString, object);
    if (!string || !out || out_size < 5)
        return false;
    const char *name = string->getCStringNoCopy();
    unsigned len = string->getLength();
    if (!name || len < 1 || len > 4 || out_size <= len)
        return false;
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
            return false;
    }
    memcpy(out, name, len);
    out[len] = '\0';
    return true;
}

void VoodooGPIOPantherLake::quiesceNonTouchpadCommunity(IOACPIPlatformDevice *acpi, UInt32 uid) {
    if (!acpi)
        return;

    struct ptl_group_layout {
        UInt32 pad_count;
        UInt32 offset;
    };
    ptl_group_layout groups[8] = {};
    UInt32 group_count = 0;
    UInt32 group_stride = 0;
    UInt32 is_offset = 0;
    UInt32 ie_offset = 0;
    bool have_layout = false;
    bool have_groups = false;
    UInt32 failed_group = 0;
    OSObject *dsd = nullptr;

    if (acpi->evaluateObject("_DSD", &dsd) == kIOReturnSuccess && dsd) {
        have_layout = ptl_dsd_number(dsd, "intc-gpio-group-count", &group_count) &&
                      ptl_dsd_number(dsd, "intc-gpio-group-stride", &group_stride) &&
                      ptl_dsd_number(dsd, "intc-gpio-gpi-interrupt-status-offset", &is_offset) &&
                      ptl_dsd_number(dsd, "intc-gpio-gpi-interrupt-enable-offset", &ie_offset) &&
                      group_count > 0 && group_count <= ARRAY_SIZE(groups) &&
                      group_stride >= 4 && (group_stride % 4) == 0 &&
                      is_offset == PTL_GPI_IS && ie_offset == PTL_GPI_IE;

        if (have_layout) {
            have_groups = true;
            for (UInt32 group = 0; group < group_count; group++) {
                char key[64];
                snprintf(key, sizeof(key),
                         "intc-gpio-group-%u-subproperties", (unsigned)group);
                OSString *child_name = OSDynamicCast(OSString, ptl_dsd_property(dsd, key));
                char name[8] = {};
                if (!ptl_dsd_group_name(child_name, name, sizeof(name))) {
                    failed_group = group;
                    have_groups = false;
                    break;
                }

                OSObject *child = nullptr;
                IOReturn ret = acpi->evaluateObject(name, &child);
                UInt32 pad_count = 0;
                UInt32 group_offset = 0;
                bool valid = ret == kIOReturnSuccess && child &&
                             ptl_dsd_number(child, "intc-gpio-pad-count", &pad_count) &&
                             ptl_dsd_number(child, "intc-gpio-group-offset", &group_offset) &&
                             pad_count > 0 && pad_count <= 32;
                OSSafeReleaseNULL(child);
                if (!valid) {
                    if (!failed_group)
                        failed_group = group;
                    have_groups = false;
                    break;
                }
                groups[group].pad_count = pad_count;
                groups[group].offset = group_offset;
            }
        }
    }
    OSSafeReleaseNULL(dsd);

    VoodooGPIOLog("ptl quiesce uid=%u layout=%u groups_ok=%u groups=%u stride=0x%x is=0x%x ie=0x%x",
                  (unsigned)uid, have_layout ? 1u : 0u, have_groups ? 1u : 0u,
                  (unsigned)group_count, (unsigned)group_stride,
                  (unsigned)is_offset, (unsigned)ie_offset);

    if (!have_layout || !have_groups) {
        acpi->setProperty("ptl-gpio-quiesce", "layout");
        acpi->setProperty("ptl-gpio-quiesce-groups", (unsigned long long)group_count, 32);
        acpi->setProperty("ptl-gpio-quiesce-group", (unsigned long long)failed_group, 32);
        IOLog("%s::community _UID %u: no supported _DSD interrupt/pad layout, not quiesced\n",
              getName(), (unsigned)uid);
        return;
    }

    UInt64 base = 0;
    UInt64 size = 0;
    if (!intel_crs_memory_range(acpi, 0, &base, &size) || !base ||
        size < (UInt64)ie_offset + (UInt64)group_count * 4 ||
        size <= PTL_PADBAR + 4) {
        acpi->setProperty("ptl-gpio-quiesce", "crs");
        acpi->setProperty("ptl-gpio-quiesce-groups", (unsigned long long)group_count, 32);
        IOLog("%s::community _UID %u: could not map _CRS memory for quiesce\n",
              getName(), (unsigned)uid);
        return;
    }

    IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)base, (IOByteCount)size, kIODirectionInOut);
    if (!desc) {
        acpi->setProperty("ptl-gpio-quiesce", "descriptor");
        return;
    }

    IOMemoryMap *map = desc->map(kIOMapAnywhere);
    desc->release();
    if (!map) {
        acpi->setProperty("ptl-gpio-quiesce", "map");
        IOLog("%s::community _UID %u: failed to map MMIO for quiesce\n",
              getName(), (unsigned)uid);
        return;
    }

    IOVirtualAddress regs = (IOVirtualAddress)map->getVirtualAddress();
    UInt32 padbar = readl(regs + PTL_PADBAR);

    bool pads_valid = padbar && (padbar % group_stride) == 0 &&
                      (UInt64)padbar + group_stride <= size;
    for (UInt32 group = 0; pads_valid && group < group_count; group++) {
        UInt64 offset = groups[group].offset;
        UInt64 end = offset + (UInt64)groups[group].pad_count * group_stride;
        if (offset < padbar || end > size ||
            ((offset - padbar) % group_stride) != 0) {
            failed_group = group;
            pads_valid = false;
        }
    }
    if (!pads_valid) {
        acpi->setProperty("ptl-gpio-quiesce", "padbar");
        acpi->setProperty("ptl-gpio-quiesce-group", (unsigned long long)failed_group, 32);
        acpi->setProperty("ptl-gpio-quiesce-padbar", (unsigned long long)padbar, 32);
        map->release();
        IOLog("%s::community _UID %u: invalid pad layout (PADBAR 0x%x, group %u)\n",
              getName(), (unsigned)uid, (unsigned)padbar, (unsigned)failed_group);
        return;
    }

    UInt32 pads_scanned = 0;
    UInt32 pads_cleared = 0;
    for (UInt32 group = 0; group < group_count; group++) {
        for (UInt32 pad = 0; pad < groups[group].pad_count; pad++) {
            UInt64 offset = (UInt64)groups[group].offset + (UInt64)pad * group_stride;
            IOVirtualAddress padcfg = regs + offset + PTL_PADCFG0;
            UInt32 value = readl(padcfg);
            pads_scanned++;
            if (value & PTL_PADCFG0_ROUTE_MASK) {
                writel(value & ~PTL_PADCFG0_ROUTE_MASK, padcfg);
                pads_cleared++;
            }
        }
    }

    for (UInt32 group = 0; group < group_count; group++) {
        writel(0, regs + ie_offset + group * 4);
        writel(0xFFFFFFFFu, regs + is_offset + group * 4);
    }

    UInt32 ie_left = 0;
    UInt32 is_left = 0;
    UInt32 route_left = 0;
    for (UInt32 group = 0; group < group_count; group++) {
        ie_left |= readl(regs + ie_offset + group * 4);
        is_left |= readl(regs + is_offset + group * 4);
        for (UInt32 pad = 0; pad < groups[group].pad_count; pad++) {
            UInt64 offset = (UInt64)groups[group].offset + (UInt64)pad * group_stride;
            route_left |= readl(regs + offset + PTL_PADCFG0) & PTL_PADCFG0_ROUTE_MASK;
        }
    }
    map->release();

    acpi->setProperty("ptl-gpio-quiesce", "ok");
    acpi->setProperty("ptl-gpio-quiesce-groups", (unsigned long long)group_count, 32);
    acpi->setProperty("ptl-gpio-quiesce-padbar", (unsigned long long)padbar, 32);
    acpi->setProperty("ptl-gpio-quiesce-pads", (unsigned long long)pads_scanned, 32);
    acpi->setProperty("ptl-gpio-quiesce-route-cleared", (unsigned long long)pads_cleared, 32);
    acpi->setProperty("ptl-gpio-quiesce-route-left", (unsigned long long)route_left, 32);
    acpi->setProperty("ptl-gpio-quiesce-ie-left", (unsigned long long)ie_left, 32);
    acpi->setProperty("ptl-gpio-quiesce-is-left", (unsigned long long)is_left, 32);
    IOLog("%s::quiesced %u groups / %u pads of non-touchpad community _UID %u (routes cleared %u, left 0x%x)\n",
          getName(), (unsigned)group_count, (unsigned)pads_scanned, (unsigned)uid,
          (unsigned)pads_cleared, (unsigned)route_left);
    VoodooGPIOLog("ptl quiesced uid=%u groups=%u pads=%u cleared=%u route_left=0x%x ie_left=0x%x is_left=0x%x",
                  (unsigned)uid, (unsigned)group_count, (unsigned)pads_scanned,
                  (unsigned)pads_cleared, (unsigned)route_left, ie_left, is_left);
}
