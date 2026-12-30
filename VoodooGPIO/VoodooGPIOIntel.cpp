//
//  VoodooGPIOIntel.cpp
//  VoodooGPIO
//
//  Created by CoolStar on 8/14/17.
//  Copyright © 2017 CoolStar. All rights reserved.
//  Copyright © 2023 Visual/Noot Inc/ChefKiss Inc. All rights reserved.
//

#include "VoodooGPIOIntel.hpp"

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <libkern/OSAtomic.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

os_log_t gVoodooGPIOLog = nullptr;

static VoodooGPIOIntel *gVoodooGPIOSelftestInstance = nullptr;
static bool gVoodooGPIOSelftestSysctlRegistered = false;
static IOLock *gVoodooGPIOSelftestStateLock = nullptr;
static UInt32 gVoodooGPIOSelftestInFlight = 0;
static int gVoodooGPIOSelftestDrainEvent;

static IOLock *voodooGPIOSelftestLock(void) {
    IOLock *lock = gVoodooGPIOSelftestStateLock;
    if (lock)
        return lock;

    IOLock *created = IOLockAlloc();
    if (!created)
        return nullptr;

    if (!OSCompareAndSwapPtr(nullptr, created,
                             (void * volatile *)&gVoodooGPIOSelftestStateLock)) {
        IOLockFree(created);
        return gVoodooGPIOSelftestStateLock;
    }
    return created;
}

static VoodooGPIOIntel *voodooGPIOSelftestAcquire(void) {
    IOLock *lock = voodooGPIOSelftestLock();
    if (!lock)
        return nullptr;

    IOLockLock(lock);
    VoodooGPIOIntel *inst = gVoodooGPIOSelftestInstance;
    if (inst)
        gVoodooGPIOSelftestInFlight++;
    IOLockUnlock(lock);
    return inst;
}

static void voodooGPIOSelftestRelease(void) {
    IOLock *lock = voodooGPIOSelftestLock();
    if (!lock)
        return;

    IOLockLock(lock);
    if (gVoodooGPIOSelftestInFlight > 0)
        gVoodooGPIOSelftestInFlight--;
    if (gVoodooGPIOSelftestInFlight == 0)
        IOLockWakeup(lock, &gVoodooGPIOSelftestDrainEvent, false);
    IOLockUnlock(lock);
}

static inline void selftestCounterIncrement(volatile UInt32 *counter) {
    OSIncrementAtomic((volatile SInt32 *)counter);
}

static inline UInt32 selftestCounterLoad(volatile UInt32 *counter) {
    return (UInt32)OSAddAtomic(0, (volatile SInt32 *)counter);
}

static inline void selftestCounterStore(volatile UInt32 *counter, UInt32 value) {
    UInt32 old;
    do {
        old = (UInt32)OSAddAtomic(0, (volatile SInt32 *)counter);
    } while (!OSCompareAndSwap(old, value, (volatile UInt32 *)counter));
}

static int voodooGPIOInterruptSelfTestHandler SYSCTL_HANDLER_ARGS;

SYSCTL_PROC(_kern, OID_AUTO, voodoo_gpio_selftest,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY, 0, 0,
            voodooGPIOInterruptSelfTestHandler, "I",
            "VoodooGPIO PTL software interrupt self-test: read=stage, write 0=stop, N>0=re-arm after N ms");

static int voodooGPIOInterruptSelfTestHandler SYSCTL_HANDLER_ARGS {
    int value = 0;
    if (req->newptr == 0) {
        VoodooGPIOIntel *inst = voodooGPIOSelftestAcquire();
        if (inst) {
            value = (int)inst->interruptSelfTestStage();
            voodooGPIOSelftestRelease();
        }
    }

    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || req->newptr == 0)
        return error;

    VoodooGPIOIntel *inst = voodooGPIOSelftestAcquire();
    if (!inst)
        return ENOENT;
    if (value <= 0)
        inst->triggerInterruptSelfTest(0);
    else
        inst->triggerInterruptSelfTest((unsigned)value);
    voodooGPIOSelftestRelease();
    return 0;
}

void VoodooGPIOLogInit(void) {
    if (!gVoodooGPIOLog) {
        gVoodooGPIOLog = os_log_create("org.coolstar.VoodooGPIO", "irq");
        if (!gVoodooGPIOLog)
            gVoodooGPIOLog = OS_LOG_DEFAULT;
    }
}

/* Offset from regs */
#define REVID               0x000
#define REVID_SHIFT         16
#define REVID_MASK          GENMASK(31, 16)

#define PADBAR              0x00c
/*
 * Default GPI_IS offset, used by most PCHs. Some move the register
 * (Alder Lake-S: 0x200) and set intel_community::is_offset instead; a
 * community that leaves is_offset at 0 falls back to this value in start().
 */
#define GPI_IS              0x100

#define PADOWN_BITS         4
#define PADOWN_SHIFT(p)     ((p) % 8 * PADOWN_BITS)
#define PADOWN_MASK(p)      (GENMASK(3, 0) << PADOWN_SHIFT(p))
#define PADOWN_GPP(p)       ((p) / 8)

/* Offset from pad_regs */
#define PADCFG0                     0x000
#define PADCFG0_RXEVCFG_SHIFT       25
#define PADCFG0_RXEVCFG_MASK        GENMASK(26, 25)
#define PADCFG0_RXEVCFG_LEVEL       0
#define PADCFG0_RXEVCFG_EDGE        1
#define PADCFG0_RXEVCFG_DISABLED    2
#define PADCFG0_RXEVCFG_EDGE_BOTH   3
#define PADCFG0_PREGFRXSEL          BIT(24)
#define PADCFG0_RXINV               BIT(23)
#define PADCFG0_GPIROUTIOXAPIC      BIT(20)
#define PADCFG0_GPIROUTSCI          BIT(19)
#define PADCFG0_GPIROUTSMI          BIT(18)
#define PADCFG0_GPIROUTNMI          BIT(17)
#define PADCFG0_PMODE_SHIFT         10
#define PADCFG0_PMODE_MASK          GENMASK(13, 10)
#define PADCFG0_GPIORXDIS           BIT(9)
#define PADCFG0_GPIOTXDIS           BIT(8)
#define PADCFG0_GPIORXSTATE         BIT(1)
#define PADCFG0_GPIOTXSTATE         BIT(0)

#define PADCFG1                     0x004
#define PADCFG1_TERM_UP             BIT(13)
#define PADCFG1_TERM_SHIFT          10
#define PADCFG1_TERM_MASK           GENMASK(12, 10)
#define PADCFG1_TERM_20K            4
#define PADCFG1_TERM_2K             3
#define PADCFG1_TERM_5K             2
#define PADCFG1_TERM_1K             1

#define PADCFG2                     0x008
#define PADCFG2_DEBEN               BIT(0)
#define PADCFG2_DEBOUNCE_SHIFT      1
#define PADCFG2_DEBOUNCE_MASK       GENMASK(4, 1)

#define DEBOUNCE_PERIOD             31250 /* ns */

#define pin_to_padno(c, p)      ((p) - (c)->pin_base)
#define padgroup_offset(g, p)   ((p) - (g)->base)

OSDefineMetaClassAndStructors(VoodooGPIOIntel, VoodooGPIO);

struct intel_community *VoodooGPIOIntel::intel_get_community(unsigned pin) {
    struct intel_community *community;
    for (int i = 0; i < ncommunities; i++) {
        community = &communities[i];
        if (pin >= community->pin_base && pin < community->pin_base + community->npins)
            return community;
    }

    TryLog("%s::Failed to find community for pin %u", getName(), pin);
    return NULL;
}

struct intel_padgroup *VoodooGPIOIntel::intel_community_get_padgroup(struct intel_community *community, unsigned pin) {
    for (int i = 0; i < community->ngpps; i++) {
        struct intel_padgroup *padgrp = &community->gpps[i];
        if (pin >= padgrp->base && pin < padgrp->base + padgrp->size)
            return padgrp;
    }

    TryLog("%s::Failed to find padgroup for pin %u", getName(), pin);
    return NULL;
}

IOVirtualAddress VoodooGPIOIntel::intel_get_padcfg(unsigned pin, unsigned reg) {
    struct intel_community *community;
    unsigned padno;
    size_t nregs;

    community = intel_get_community(pin);
    if (!community)
        return 0;

    padno = pin_to_padno(community, pin);
    nregs = (community->features & PINCTRL_FEATURE_DEBOUNCE) ? 4 : 2;

    if (reg >= nregs * 4)
        return 0;

    return community->pad_regs + reg + padno * nregs * 4;
}

bool VoodooGPIOIntel::intel_pad_owned_by_host(unsigned pin) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            struct intel_community *community;
            struct intel_padgroup *padgrp;
            unsigned gpp, offset, gpp_offset;
            IOVirtualAddress padown;

            community = intel_get_community(pin);
            if (!community)
                return false;
            if (!community->padown_offset)
                return true;

            padgrp = intel_community_get_padgroup(community, pin);
            if (!padgrp)
                return false;

            gpp_offset = padgroup_offset(padgrp, pin);
            gpp = PADOWN_GPP(gpp_offset);

            offset = community->padown_offset + padgrp->padown_num * 4 + gpp * 4;
            padown = community->regs + offset;

            return !(readl(padown) & PADOWN_MASK(gpp_offset));
    }

    struct intel_community *community;
    struct intel_padgroup *padgrp;
    unsigned gpp, offset, gpp_offset;
    IOVirtualAddress padown;

    community = intel_get_community(pin);
    if (!community)
        return false;
    if (!community->padown_offset)
        return true;

    padown = community->regs + community->padown_offset;

    /* New HW generations (Chassis rev 1.1, e.g. Panther Lake REVID 0x110)
     * use one 3-bit PAD_OWN field per pad instead of the packed 4-bit
     * fields of older controllers (Linux commit 1ca468e78ea9). */
    if (community->features & PINCTRL_FEATURE_3BIT_PAD_OWN)
        return !(readl(padown + pin_to_padno(community, pin) * 4) & 7);

    padgrp = intel_community_get_padgroup(community, pin);
    if (!padgrp)
        return false;

    gpp_offset = padgroup_offset(padgrp, pin);
    gpp = PADOWN_GPP(gpp_offset);

    offset = padgrp->padown_num * 4 + gpp * 4;
    padown = padown + offset;

    return !(readl(padown) & PADOWN_MASK(gpp_offset));
}

bool VoodooGPIOIntel::intel_pad_acpi_mode(unsigned pin) {
    struct intel_community *community;
    struct intel_padgroup *padgrp;
    unsigned offset, gpp_offset;
    IOVirtualAddress hostown;

    community = intel_get_community(pin);
    if (!community)
        return true;
    if (!community->hostown_offset)
        return false;

    padgrp = intel_community_get_padgroup(community, pin);
    if (!padgrp)
        return true;

    gpp_offset = padgroup_offset(padgrp, pin);
    offset = community->hostown_offset + padgrp->reg_num * 4;
    hostown = community->regs + offset;

    UInt32 hostownval = readl(hostown);
    if ((hostownval & BIT(gpp_offset)) == 0) {
        IOLog("%s::Pin owned by ACPI...Attempting to take ownership\n", getName());

        hostownval |= BIT(gpp_offset);
        writel(hostownval, hostown);
    } else {
        return false;
    }

    // Second read to double check we actually got ownership
    return !(readl(hostown) & BIT(gpp_offset));
}

/**
 * enum - Locking variants of the pad configuration.
 *
 * @PAD_UNLOCKED:    Pad is fully controlled by the configuration registers
 * @PAD_LOCKED:      Pad configuration registers, except TX state, are locked
 * @PAD_LOCKED_TX:   Pad configuration TX state is locked
 * @PAD_LOCKED_FULL: Pad configuration registers are locked completely
 *
 * Locking is considered as read-only mode for corresponding registers and
 * their respective fields. That said, TX state bit is locked separately from
 * the main locking scheme.
 */
enum {
   PAD_UNLOCKED    = 0,
   PAD_LOCKED      = 1,
   PAD_LOCKED_TX   = 2,
   PAD_LOCKED_FULL = PAD_LOCKED | PAD_LOCKED_TX,
};

int VoodooGPIOIntel::intel_pad_locked(unsigned int pin) {
    struct intel_community *community;
    struct intel_padgroup *padgrp;
    unsigned offset, gpp_offset;
    UInt32 value;
    int ret = PAD_UNLOCKED;

    community = intel_get_community(pin);
    if (!community)
        return PAD_LOCKED_FULL;
    if (!community->padcfglock_offset)
        return PAD_UNLOCKED;

    padgrp = intel_community_get_padgroup(community, pin);
    if (!padgrp)
        return PAD_LOCKED_FULL;

    gpp_offset = padgroup_offset(padgrp, pin);

    /*
     * If PADCFGLOCK and PADCFGLOCKTX bits are both clear for this pad,
     * the pad is considered unlocked. Any other case means that it is
     * either fully or partially locked.
     */
    offset = community->padcfglock_offset + 0 + padgrp->reg_num * 8;
    value = readl(community->regs + offset);
    if (value & BIT(gpp_offset))
        ret |= PAD_LOCKED;

    offset = community->padcfglock_offset + 4 + padgrp->reg_num * 8;
    value = readl(community->regs + offset);
    if (value & BIT(gpp_offset))
        ret |= PAD_LOCKED_TX;

    return ret;
}

bool VoodooGPIOIntel::intel_pad_is_unlocked(unsigned int pin) {
   return (intel_pad_locked(pin) & PAD_LOCKED) == PAD_UNLOCKED;
}

/**
 * Translate GPIO offset to hardware pin (They are not always the same).
 * Putting appropriate community and padgroup in the variables.
 *
 * @param offset GPIO pin number.
 * @param community Matching community for hardware pin number.
 * @param padgrp Matching padgroup for hardware pin number.
 * @return Hardware GPIO pin number. -1 if not found.
 */
SInt32 VoodooGPIOIntel::intel_gpio_to_pin(UInt32 offset,
                                     struct intel_community **community,
                                     struct intel_padgroup **padgrp) {
    int i;
    for (i = 0; i < ncommunities; i++) {
        struct intel_community *comm = &communities[i];
        int j;
        for (j = 0; j < comm->ngpps; j++) {
            struct intel_padgroup *pgrp = &comm->gpps[j];
            if (pgrp->gpio_base < 0)
                continue;

            if (offset >= pgrp->gpio_base &&
                offset < pgrp->gpio_base + pgrp->size) {
                int pin;

                pin = pgrp->base + offset - pgrp->gpio_base;
                if (community)
                    *community = comm;
                if (padgrp)
                    *padgrp = pgrp;
                return pin;
            }
        }
    }

    TryLog("%s::Failed getting hardware pin for GPIO pin %u", getName(), offset);
    return -1;
}

/**
 * @param pin Hardware GPIO pin number to mask.
 * @param mask Whether to mask or unmask.
 *
 * Caller must hold irq_state_lock.
 */
void VoodooGPIOIntel::intel_gpio_irq_mask_unmask_locked(unsigned pin, bool mask) {
    struct intel_community *community = intel_get_community(pin);
    if (community) {
        struct intel_padgroup *padgrp = intel_community_get_padgroup(community, pin);
        if (!padgrp)
            return;

        unsigned gpp, gpp_offset;
        IOVirtualAddress reg, is;
        UInt32 value;

        gpp = padgrp->reg_num;
        gpp_offset = padgroup_offset(padgrp, pin);

        reg = community->regs + community->ie_offset + gpp * 4;
        is = community->regs + community->is_offset + gpp * 4;

        value = readl(reg);
        if (mask) {
            value &= ~BIT(gpp_offset);
            writel(value, reg);
            /* Clear interrupt status after masking to avoid re-latching while active */
            writel(static_cast<UInt32>(BIT(gpp_offset)), is);
        } else {
            /* Clear interrupt status first to avoid unexpected interrupt */
            writel(static_cast<UInt32>(BIT(gpp_offset)), is);
            value |= BIT(gpp_offset);
            writel(value, reg);
        }
    }
}

void VoodooGPIOIntel::intel_gpio_irq_mask_unmask(unsigned pin, bool mask) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            struct intel_community *community = intel_get_community(pin);
            if (community) {
                struct intel_padgroup *padgrp = intel_community_get_padgroup(community, pin);
                if (!padgrp)
                    return;

                unsigned gpp, gpp_offset;
                IOVirtualAddress reg, is;
                UInt32 value;

                gpp = padgrp->reg_num;
                gpp_offset = padgroup_offset(padgrp, pin);

                reg = community->regs + community->ie_offset + gpp * 4;
                is = community->regs + community->is_offset + gpp * 4;

                value = readl(reg);
                if (mask) {
                    value &= ~BIT(gpp_offset);
                    writel(value, reg);
                    /* Clear interrupt status after masking to avoid re-latching while active */
                    writel(static_cast<UInt32>(BIT(gpp_offset)), is);
                } else {
                    /* Clear interrupt status first to avoid unexpected interrupt */
                    writel(static_cast<UInt32>(BIT(gpp_offset)), is);
                    value |= BIT(gpp_offset);
                    writel(value, reg);
                }
            }
            return;
    }

    if (!irq_state_lock) {
        intel_gpio_irq_mask_unmask_locked(pin, mask);
        return;
    }
    IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
    intel_gpio_irq_mask_unmask_locked(pin, mask);
    IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
}

/**
 * @param pin Hardware GPIO pin number to set its type.
 * @param type Type to set.
 */
bool VoodooGPIOIntel::intel_gpio_irq_set_type(unsigned pin, unsigned type) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            IOVirtualAddress reg;
            UInt32 value;

            reg = intel_get_padcfg(pin, PADCFG0);
            if (!reg)
                return false;

            /*
             * If the pin is in ACPI mode it is still usable as a GPIO but it
             * cannot be used as IRQ because GPI_IS status bit will not be
             * updated by the host controller hardware.
             */
            if (intel_pad_acpi_mode(pin)) {
                TryLog("%s:: pin %u cannot be used as IRQ\n", getName(), pin);
                return false;
            }

            value = readl(reg);

            /* Pmode of zero makes sure pin is muxed into the GPIO controller logic */
            value &= ~(PADCFG0_RXEVCFG_MASK | PADCFG0_RXINV | PADCFG0_PMODE_MASK);

            if ((type & IRQ_TYPE_EDGE_BOTH) == IRQ_TYPE_EDGE_BOTH) {
                value |= PADCFG0_RXEVCFG_EDGE_BOTH << PADCFG0_RXEVCFG_SHIFT;
            } else if (type & IRQ_TYPE_EDGE_FALLING) {
                value |= PADCFG0_RXEVCFG_EDGE << PADCFG0_RXEVCFG_SHIFT;
                value |= PADCFG0_RXINV;
            } else if (type & IRQ_TYPE_EDGE_RISING) {
                value |= PADCFG0_RXEVCFG_EDGE << PADCFG0_RXEVCFG_SHIFT;
            } else if (type & IRQ_TYPE_LEVEL_MASK) {
                if (type & IRQ_TYPE_LEVEL_LOW)
                    value |= PADCFG0_RXINV;
            } else {
                value |= PADCFG0_RXEVCFG_DISABLED << PADCFG0_RXEVCFG_SHIFT;
            }

            writel(value, reg);
            return true;
    }

    IOVirtualAddress reg;
    UInt32 value;

    reg = intel_get_padcfg(pin, PADCFG0);
    if (!reg)
        return false;

    /*
     * If the pin is in ACPI mode it is still usable as a GPIO but it
     * cannot be used as IRQ because GPI_IS status bit will not be
     * updated by the host controller hardware.
     */
    if (intel_pad_acpi_mode(pin)) {
        TryLog("%s:: pin %u cannot be used as IRQ\n", getName(), pin);
        return false;
    }

    value = readl(reg);

    /*
     * Put the pad into GPIO mode with input direction enabled, and drop the
     * direct-IRQ routing bits (NMI/SMI/SCI/IOxAPIC) that firmware may have left
     * enabled for ACPI/Windows use. This mirrors Linux' intel_gpio_set_gpio_mode()
     * (pinctrl-intel.c), which is called from intel_gpio_irq_type() before the
     * RXEVCFG/RXINV fields are programmed.
     *
     * While GPIROUTIOXAPIC is set the pad's raw level reaches the IOxAPIC
     * independently of the GPIO interrupt logic, so masking GPI_IE no longer
     * deasserts the line and a level-triggered interrupt re-enters immediately
     * after every EOI -- the whole system starves.
     */
    value &= ~(PADCFG0_RXEVCFG_MASK | PADCFG0_RXINV | PADCFG0_PMODE_MASK |
               PADCFG0_GPIORXDIS |
               PADCFG0_GPIROUTNMI | PADCFG0_GPIROUTSMI |
               PADCFG0_GPIROUTSCI | PADCFG0_GPIROUTIOXAPIC);
    value |= PADCFG0_GPIOTXDIS;

    if ((type & IRQ_TYPE_EDGE_BOTH) == IRQ_TYPE_EDGE_BOTH) {
        value |= PADCFG0_RXEVCFG_EDGE_BOTH << PADCFG0_RXEVCFG_SHIFT;
    } else if (type & IRQ_TYPE_EDGE_FALLING) {
        value |= PADCFG0_RXEVCFG_EDGE << PADCFG0_RXEVCFG_SHIFT;
        value |= PADCFG0_RXINV;
    } else if (type & IRQ_TYPE_EDGE_RISING) {
        value |= PADCFG0_RXEVCFG_EDGE << PADCFG0_RXEVCFG_SHIFT;
    } else if (type & IRQ_TYPE_LEVEL_MASK) {
        if (type & IRQ_TYPE_LEVEL_LOW)
            value |= PADCFG0_RXINV;
    } else {
        value |= PADCFG0_RXEVCFG_DISABLED << PADCFG0_RXEVCFG_SHIFT;
    }

    writel(value, reg);
    VoodooGPIOLog("gpio set_type hw_pin=%u type=0x%x padcfg0=0x%08x",
                  pin, type, (unsigned)value);
    return true;
}

bool VoodooGPIOIntel::intel_pinctrl_add_padgroups(intel_community *community) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            struct intel_padgroup *gpps;
            unsigned padown_num = 0;
            size_t ngpps;

            if (community->gpps)
                ngpps = community->ngpps;
            else
                ngpps = DIV_ROUND_UP(community->npins, community->gpp_size);

            gpps = IONew(intel_padgroup, ngpps);

            for (int i = 0; i < ngpps; i++) {
                if (community->gpps) {
                    gpps[i] = community->gpps[i];
                } else {
                    unsigned gpp_size = community->gpp_size;
                    gpps[i].reg_num = i;
                    gpps[i].base = community->pin_base + i * gpp_size;
                    gpps[i].size = (UInt32)min(gpp_size, npins);
                    gpps[i].gpio_base = 0;
                    npins -= gpps[i].size;
                }

                if (gpps[i].size > 32) {
                    IOLog("%s::Invalid GPP size for pad group %d\n", getName(), i);
                    return false;
                }

                // Set gpio_base to base if not specified
                if (!gpps[i].gpio_base)
                    gpps[i].gpio_base = gpps[i].base;

                gpps[i].padown_num = padown_num;

                /*
                 * In older hardware the number of padown registers per
                 * group is fixed regardless of the group size.
                 */
                if (community->gpp_num_padown_regs)
                    padown_num += community->gpp_num_padown_regs;
                else
                    padown_num += DIV_ROUND_UP(gpps[i].size * 4, 32);
            }
            community->gpps = gpps;
            community->ngpps = ngpps;
            community->gpps_alloc = true;
            return true;
    }

    struct intel_padgroup *gpps;
    unsigned padown_num = 0;
    size_t ngpps;
    size_t pins_left = community->npins;

    if (!community->gpps && !community->gpp_size) {
        IOLog("%s::Missing GPP size and padgroup table\n", getName());
        return false;
    }

    if (community->gpps)
        ngpps = community->ngpps;
    else
        ngpps = DIV_ROUND_UP(community->npins, community->gpp_size);

    if (!ngpps) {
        IOLog("%s::Community has no padgroups\n", getName());
        return false;
    }

    gpps = IONew(intel_padgroup, ngpps);
    if (!gpps) {
        IOLog("%s::Error allocating padgroups\n", getName());
        return false;
    }

    for (size_t i = 0; i < ngpps; i++) {
        if (community->gpps) {
            gpps[i] = community->gpps[i];
        } else {
            unsigned gpp_size = community->gpp_size;
            gpps[i].reg_num = (UInt32)i;
            gpps[i].base = community->pin_base + (UInt32)(i * gpp_size);
            gpps[i].size = (UInt32)min((size_t)gpp_size, pins_left);
            gpps[i].gpio_base = 0;
            pins_left -= gpps[i].size;
        }

        if (!gpps[i].size || gpps[i].size > 32) {
            IOLog("%s::Invalid GPP size %u for pad group %zu\n",
                  getName(), gpps[i].size, i);
            IODelete(gpps, intel_padgroup, ngpps);
            return false;
        }

        // Set gpio_base to base if not specified
        if (!gpps[i].gpio_base)
            gpps[i].gpio_base = gpps[i].base;

        gpps[i].padown_num = padown_num;

        /*
         * In older hardware the number of padown registers per
         * group is fixed regardless of the group size.
         */
        if (community->gpp_num_padown_regs)
            padown_num += community->gpp_num_padown_regs;
        else
            padown_num += DIV_ROUND_UP(gpps[i].size * 4, 32);
    }
    if (!community->gpps_alloc) {
        community->gpps_source = community->gpps;
        community->ngpps_source = community->ngpps;
    }
    community->gpps = gpps;
    community->ngpps = ngpps;
    community->gpps_alloc = true;
    return true;
}

bool VoodooGPIOIntel::intel_pinctrl_should_save(unsigned pin) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            if (!(intel_pad_owned_by_host(pin) && intel_pad_is_unlocked(pin)))
                return false;

            struct intel_community *community = intel_get_community(pin);

            unsigned communityidx = pin - community->pin_base;

            /*
             * Only restore the pin if it is actually in use by the kernel (or
             * by userspace). It is possible that some pins are used by the
             * BIOS during resume and those are not always locked down so leave
             * them alone.
             */
            if (community->pinInterruptActionOwners[communityidx])
                return true;

            return false;
    }

    if (!(intel_pad_owned_by_host(pin) && intel_pad_is_unlocked(pin)))
        return false;

    struct intel_community *community = intel_get_community(pin);

    unsigned communityidx = pin - community->pin_base;

    /*
     * Only restore the pin if it is actually in use by the kernel (or
     * by userspace). It is possible that some pins are used by the
     * BIOS during resume and those are not always locked down so leave
     * them alone.
     */
    if (!irq_state_lock)
        return false;
    IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
    bool in_use = community->pinInterruptActionOwners &&
                  community->pinInterruptActionOwners[communityidx] != NULL;
    IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
    return in_use;
}

bool VoodooGPIOIntel::intel_pinctrl_pm_init() {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            context.pads = IONew(intel_pad_context, npins);
            memset(context.pads, 0, npins * sizeof(intel_pad_context));

            context.communities = IONew(intel_community_context, ncommunities);
            memset(context.communities, 0, ncommunities * sizeof(intel_community_context));

            for (int i = 0; i < ncommunities; i++) {
                intel_community *community = &communities[i];

                context.communities[i].intmask = IONew(UInt32, community->ngpps);
                context.communities[i].hostown = IONew(UInt32, community->ngpps);
            }
            return true;
    }

    context.pads = IONew(intel_pad_context, npins);
    if (!context.pads) {
        IOLog("%s::Error allocating PM pad context\n", getName());
        return false;
    }
    memset(context.pads, 0, npins * sizeof(intel_pad_context));

    context.communities = IONew(intel_community_context, ncommunities);
    if (!context.communities) {
        IOLog("%s::Error allocating PM community context\n", getName());
        intel_pinctrl_pm_release();
        return false;
    }
    memset(context.communities, 0, ncommunities * sizeof(intel_community_context));

    for (int i = 0; i < ncommunities; i++) {
        intel_community *community = &communities[i];

        if (!community->ngpps)
            continue;

        context.communities[i].intmask = IONew(UInt32, community->ngpps);
        if (!context.communities[i].intmask) {
            IOLog("%s::Error allocating PM intmask for community %d\n", getName(), i);
            intel_pinctrl_pm_release();
            return false;
        }

        context.communities[i].hostown = IONew(UInt32, community->ngpps);
        if (!context.communities[i].hostown) {
            IOLog("%s::Error allocating PM hostown for community %d\n", getName(), i);
            intel_pinctrl_pm_release();
            return false;
        }
    }

    return true;
}

void VoodooGPIOIntel::intel_pinctrl_pm_release() {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            for (int i = 0; i < ncommunities; i++) {
                intel_community *community = &communities[i];
                IOSafeDeleteNULL(context.communities[i].intmask, UInt32, community->ngpps);
                IOSafeDeleteNULL(context.communities[i].hostown, UInt32, community->ngpps);
            }

            IOSafeDeleteNULL(context.communities, intel_community_context, ncommunities);

            IOSafeDeleteNULL(context.pads, intel_pad_context, npins);
            return;
    }

    /*
     * Must tolerate being called before intel_pinctrl_pm_init(): start() calls
     * stop() on several failure paths (workloop, command gate, unmappable
     * community), and stop() calls this. Indexing context.communities
     * unconditionally would fault while unwinding an already failing start.
     */
    if (context.communities) {
        for (int i = 0; i < ncommunities; i++) {
            intel_community *community = &communities[i];
            IOSafeDeleteNULL(context.communities[i].intmask, UInt32, community->ngpps);
            IOSafeDeleteNULL(context.communities[i].hostown, UInt32, community->ngpps);
        }
    }

    IOSafeDeleteNULL(context.communities, intel_community_context, ncommunities);

    IOSafeDeleteNULL(context.pads, intel_pad_context, npins);
}

void VoodooGPIOIntel::intel_pinctrl_suspend() {
    struct intel_pad_context *pads = context.pads;
    for (int i = 0; i < npins; i++) {
        const struct pinctrl_pin_desc *desc = &pins[i];
        IOVirtualAddress padcfg;
        uint32_t val;

        if (!intel_pinctrl_should_save(desc->number))
            continue;

        padcfg = intel_get_padcfg(desc->number, PADCFG0);
        if (!padcfg)
            continue;

        val = readl(padcfg);
        pads[i].padcfg0 = val & ~PADCFG0_GPIORXSTATE;

        padcfg = intel_get_padcfg(desc->number, PADCFG1);
        if (!padcfg)
            continue;

        val = readl(padcfg);
        pads[i].padcfg1 = val;

        padcfg = intel_get_padcfg(desc->number, PADCFG2);
        if (padcfg)
            pads[i].padcfg2 = readl(padcfg);
    }

    struct intel_community_context *communityContexts = context.communities;
    for (int i = 0; i < ncommunities; i++) {
        struct intel_community *community = &communities[i];
        IOVirtualAddress base = 0;

        base = community->regs + community->ie_offset;
        for (unsigned int gpp = 0; gpp < community->ngpps; gpp++)
            communityContexts[i].intmask[gpp] = readl(base + gpp * 4);

        base = community->regs + community->hostown_offset;
        for (unsigned int gpp = 0; gpp < community->ngpps; gpp++)
            communityContexts[i].hostown[gpp] = readl(base + gpp * 4);
    }
}

void VoodooGPIOIntel::intel_gpio_irq_init() {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            for (size_t i = 0; i < ncommunities; i++) {
                struct intel_community *community = &communities[i];
                IOVirtualAddress base = community->regs;

                for (unsigned gpp = 0; gpp < community->ngpps; gpp++) {
                    /* Mask and clear all interrupts */
                    writel(0, base + community->ie_offset + gpp * 4);
                    writel(static_cast<UInt32>(GENMASK(community->gpps[gpp].size - 1, 0)), base + community->is_offset + gpp * 4);
                }
            }
            return;
    }

    for (size_t i = 0; i < ncommunities; i++) {
        struct intel_community *community = &communities[i];
        IOVirtualAddress base = community->regs;

        /* A community whose MMIO mapping failed or whose padgroups are bad
         * must not be dereferenced. */
        if (!base || !community->gpps)
            continue;

        for (unsigned gpp = 0; gpp < community->ngpps; gpp++) {
            unsigned size = community->gpps[gpp].size;
            UInt32 status_mask;

            if (!size)
                status_mask = 0;
            else if (size >= 32)
                status_mask = 0xFFFFFFFFu;
            else
                status_mask = static_cast<UInt32>(GENMASK(size - 1, 0));

            /* Mask and clear all interrupts */
            writel(0, base + community->ie_offset + gpp * 4);
            writel(status_mask, base + community->is_offset + gpp * 4);
        }
        VoodooGPIOLog("gpio irq_init community=%zu ngpps=%zu is=0x%x ie=0x%x",
                      i, community->ngpps, community->is_offset, community->ie_offset);
    }
}

UInt32 VoodooGPIOIntel::intel_gpio_is_requested(int base, unsigned int size) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            UInt32 requested = 0;

            for (unsigned int pin_offset = 0; pin_offset < size; pin_offset++) {
                UInt32 gpio_pin = base + pin_offset;
                SInt32 hw_pin = intel_gpio_to_pin(gpio_pin, nullptr, nullptr);
                if (hw_pin < 0)
                    continue;

                for (unsigned int registered_idx = 0; registered_idx < registered_pin_list->getCount(); registered_idx++) {
                    OSNumber* registered_pin = OSDynamicCast(OSNumber, registered_pin_list->getObject(registered_idx));
                    if (registered_pin && registered_pin->unsigned32BitValue() == hw_pin) {
                        requested |= BIT(pin_offset);
                        break;
                    }
                }
            }

            return requested;
    }

    UInt32 requested = 0;
    if (!irq_state_lock)
        return 0;

    IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
    for (unsigned int pin_offset = 0; pin_offset < size; pin_offset++) {
        UInt32 gpio_pin = base + pin_offset;
        SInt32 hw_pin = intel_gpio_to_pin(gpio_pin, nullptr, nullptr);
        if (hw_pin < 0)
            continue;

        for (unsigned int registered_idx = 0;
             registered_idx < irq_registered_count; registered_idx++) {
            if (irq_registered_pins[registered_idx] == (unsigned)hw_pin) {
                requested |= BIT(pin_offset);
                break;
            }
        }
    }
    IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);

    return requested;
}

UInt32 VoodooGPIOIntel::intel_gpio_update_pad_mode(IOVirtualAddress hostown, UInt32 mask, UInt32 value) {
    UInt32 curr, updated;

    curr = readl(hostown);
    updated = (curr & ~mask) | (value & mask);
    writel(updated, hostown);

    return curr;
}

void VoodooGPIOIntel::intel_pinctrl_resume() {
    /* Mask all interrupts */
    intel_gpio_irq_init();

    struct intel_pad_context *pads = context.pads;
    for (int i = 0; i < npins; i++) {
        const struct pinctrl_pin_desc *desc = &pins[i];
        IOVirtualAddress padcfg;
        uint32_t val;

        if (!intel_pinctrl_should_save(desc->number))
            continue;

        padcfg = intel_get_padcfg(desc->number, PADCFG0);
        if (!padcfg)
            continue;

        val = readl(padcfg) & ~PADCFG0_GPIORXSTATE;
        if (val != pads[i].padcfg0)
            writel(pads[i].padcfg0, padcfg);

        padcfg = intel_get_padcfg(desc->number, PADCFG1);
        if (!padcfg)
            continue;

        val = readl(padcfg);
        if (val != pads[i].padcfg1) {
            writel(pads[i].padcfg1, padcfg);
        }

        padcfg = intel_get_padcfg(desc->number, PADCFG2);
        if (padcfg) {
            val = readl(padcfg);
            if (val != pads[i].padcfg2) {
                writel(pads[i].padcfg2, padcfg);
            }
        }
    }

    struct intel_community_context *communityContexts = context.communities;
    for (int i = 0; i < ncommunities; i++) {
        struct intel_community *community = &communities[i];
        IOVirtualAddress base = 0;

        base = community->regs + community->ie_offset;
        for (unsigned int gpp = 0; gpp < community->ngpps; gpp++) {
            writel(communityContexts[i].intmask[gpp], base + gpp * 4);
        }

        base = community->regs + community->hostown_offset;
        for (unsigned int gpp = 0; gpp < community->ngpps; gpp++) {
            const struct intel_padgroup *padgrp = &community->gpps[gpp];
            UInt32 requested = 0, value = 0;
            UInt32 saved = communityContexts[i].hostown[gpp];

            if (padgrp->gpio_base < 0)
                continue;

            requested = intel_gpio_is_requested(padgrp->gpio_base, padgrp->size);
            value = intel_gpio_update_pad_mode(base + gpp * 4, requested, saved);
            if ((value ^ saved) & requested) {
                IOLog("%s::restore hostown %d/%u %#8x->%#8x\n", getName(), i, gpp, value, saved);
            }
        }
    }
}

bool VoodooGPIOIntel::init(OSDictionary* properties) {
    if (!IOService::init(properties))
        return false;

    memset(&context, 0, sizeof(intel_pinctrl_context));

    return true;
}

/*
 * Map the MMIO window of community @index.
 *
 * The historical path is provider->mapDeviceMemoryWithIndex(), which works on
 * every platform whose _CRS uses Memory32Fixed. Panther Lake's GPIx _CRS is
 * "Interrupt + QWordMemory" and the ACPI platform expert publishes no device
 * memory for it at all (getDeviceMemoryCount() == 0), so that lookup returns
 * NULL and the community would stay unmapped -- which is exactly the
 * "VoodooGPIO publishes no instance" failure seen on this machine.
 *
 * Fallback order, each step only reached when the previous one fails:
 *   1. provider device memory                       (upstream behaviour)
 *   2. parse _CRS and map the physical range          (QWordMemory case)
 */
IOMemoryMap *VoodooGPIOIntel::mapCommunityMemory(IOService *provider, unsigned int index) {
    if (!provider)
        return NULL;

    IOMemoryMap *map = provider->mapDeviceMemoryWithIndex(index);
    if (map)
        return map;

    IOACPIPlatformDevice *acpi =
        static_cast<IOACPIPlatformDevice *>(provider->metaCast("IOACPIPlatformDevice"));
    if (!acpi)
        return NULL;

    /*
     * Deliberately no getResources() retry: on this platform it does not
     * publish the QWordMemory either, and requesting the device's resources can
     * have side effects on the ACPI interrupt wiring that we do not want just
     * to obtain a mapping.
     */

    UInt64 base = 0;
    UInt64 size = 0;
    if (!intel_crs_memory_range(acpi, index, &base, &size)) {
        IOLog("%s::community %u: no device memory and no usable _CRS memory range\n",
              getName(), index);
        return NULL;
    }

    IOLog("%s::community %u: mapping _CRS memory 0x%llx (+0x%llx)\n",
          getName(), index, base, size);

    IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)base, (IOByteCount)size, kIODirectionInOut);
    if (!desc)
        return NULL;

    map = desc->map(kIOMapAnywhere);
    desc->release();

    return map;
}

/*
 * Walk an ACPI _CRS resource buffer and return the @index-th memory range.
 *
 * Handles large items (QWordMemory 0x8A, Memory32Fixed 0x86) and skips small
 * items with their 1 + (n & 7) length encoding. The QWordMemory payload starts
 * right after the 3-byte header: resource type, general flags, type flags,
 * granularity (8), minimum (8), maximum (8), translation (8), length (8), i.e.
 * minimum at +14 and length at +38 relative to the item.
 */
bool VoodooGPIOIntel::intel_crs_memory_range(IOACPIPlatformDevice *acpi, unsigned int index,
                                             UInt64 *base, UInt64 *size) {
    if (!acpi || !base || !size)
        return false;

    OSObject *result = NULL;
    if (acpi->evaluateObject("_CRS", &result) != kIOReturnSuccess || !result)
        return false;

    OSData *data = OSDynamicCast(OSData, result);
    if (!data) {
        result->release();
        return false;
    }

    const UInt8 *b = (const UInt8 *)data->getBytesNoCopy();
    UInt32 len = (UInt32)data->getLength();
    UInt32 found = 0;
    UInt32 i = 0;
    bool ok = false;

    while (i + 3 <= len) {
        UInt8 op = b[i];

        if (op & 0x80) {
            UInt32 dlen = (UInt32)b[i + 1] | ((UInt32)b[i + 2] << 8);

            /*
             * Never trust a length that runs past the buffer: _CRS is firmware
             * data and a truncated descriptor would make us read out of bounds
             * in kernel space.
             */
            if (i + 3 + dlen > len)
                break;

            if (op == 0x8A && dlen >= 43) {         /* QWordMemory */
                UInt64 mn, ln;
                memcpy(&mn, b + i + 14, 8);
                memcpy(&ln, b + i + 38, 8);
                if (found++ == index) {
                    *base = mn;
                    *size = ln;
                    ok = true;
                    break;
                }
            } else if (op == 0x86 && dlen >= 8) {   /* Memory32Fixed */
                UInt32 mn, ln;
                memcpy(&mn, b + i + 3, 4);
                memcpy(&ln, b + i + 7, 4);
                if (found++ == index) {
                    *base = mn;
                    *size = ln;
                    ok = true;
                    break;
                }
            }

            i += 3 + dlen;
        } else {
            if (op == 0x79)                     /* EndTag */
                break;
            i += 1 + (op & 0x07);
        }
    }

    data->release();

    if (!ok)
        return false;

    if (*size == 0)
        return false;

    return true;
}

bool VoodooGPIOIntel::prepareInterruptHardware() {
    return true;
}

void VoodooGPIOIntel::selftestSetProperty(const char *key, unsigned long long value,
                                          unsigned int width) {
    IOService *provider = getProvider();
    if (provider)
        provider->setProperty(key, value, width);
    else
        setProperty(key, value, width);
}

void VoodooGPIOIntel::selftestSetString(const char *key, const char *value) {
    IOService *provider = getProvider();
    if (provider)
        provider->setProperty(key, value);
    else
        setProperty(key, value);
}

void VoodooGPIOIntel::armInterruptSelfTest(unsigned delay) {
    if (!workLoop || !getProvider())
        return;

    stopInterruptSelfTest();

    selftestCounterStore(&selftest_pending, 0);
    selftestCounterStore(&selftest_active, 1);
    selftestCounterStore(&selftest_primary_entries, 0);
    selftestCounterStore(&selftest_dispatch_count, 0);
    selftestCounterStore(&selftest_action_count, 0);
    selftestCounterStore(&selftest_enable_count, 0);
    selftest_fallback = 0;
    selftest_stage = 1;

    selftestSetString("ptl-gpio-selftest", "scheduled");
    selftestSetProperty("ptl-gpio-selftest-stage", selftest_stage);
    selftestSetProperty("ptl-gpio-selftest-pin", selftest_pin);
    selftestSetProperty("ptl-gpio-selftest-delay", delay);

    selftest_timer = IOTimerEventSource::timerEventSource(
        this, OSMemberFunctionCast(IOTimerEventSource::Action, this,
                                   &VoodooGPIOIntel::selftestTimerAction));
    if (!selftest_timer || workLoop->addEventSource(selftest_timer) != kIOReturnSuccess) {
        selftestSetString("ptl-gpio-selftest", "timer-failed");
        stopInterruptSelfTest();
        return;
    }

    selftest_timer->setTimeoutMS(delay);
    selftest_timer->enable();
    VoodooGPIOLog("gpio selftest scheduled pin=%u delay=%u", selftest_pin, delay);
}

void VoodooGPIOIntel::startInterruptSelfTest(int pin) {
    selftest_pin = (unsigned)pin;
    selftestCounterStore(&selftest_active, 0);
    selftestCounterStore(&selftest_pending, 0);
    selftest_stage = 0;
    selftestSetString("ptl-gpio-selftest", "manual");
    selftestSetProperty("ptl-gpio-selftest-stage", 0);
    selftestSetProperty("ptl-gpio-selftest-pin", selftest_pin);

    IOLock *lock = voodooGPIOSelftestLock();
    if (!lock) {
        IOLog("%s::Failed to allocate self-test state lock\n", getName());
        return;
    }
    IOLockLock(lock);
    gVoodooGPIOSelftestInstance = this;
    if (!gVoodooGPIOSelftestSysctlRegistered) {
        gVoodooGPIOSelftestSysctlRegistered = true;
        sysctl_register_oid(&sysctl__kern_voodoo_gpio_selftest);
    }
    IOLockUnlock(lock);
}

void VoodooGPIOIntel::unregisterInterruptSelfTest() {
    IOLock *lock = voodooGPIOSelftestLock();
    if (!lock) {
        if (gVoodooGPIOSelftestInstance == this)
            gVoodooGPIOSelftestInstance = nullptr;
        return;
    }

    bool unregister_oid = false;
    IOLockLock(lock);
    if (gVoodooGPIOSelftestInstance == this) {
        gVoodooGPIOSelftestInstance = nullptr;
        if (gVoodooGPIOSelftestSysctlRegistered) {
            gVoodooGPIOSelftestSysctlRegistered = false;
            unregister_oid = true;
        }
    }
    IOLockUnlock(lock);

    if (unregister_oid)
        sysctl_unregister_oid(&sysctl__kern_voodoo_gpio_selftest);

    IOLockLock(lock);
    while (gVoodooGPIOSelftestInFlight > 0)
        IOLockSleep(lock, &gVoodooGPIOSelftestDrainEvent, THREAD_UNINT);
    IOLockUnlock(lock);
}

void VoodooGPIOIntel::triggerInterruptSelfTest(unsigned delay_ms) {
    if (!command_gate || !workLoop)
        return;
    command_gate->runAction(
        OSMemberFunctionCast(IOCommandGate::Action, this,
                             &VoodooGPIOIntel::triggerInterruptSelfTestGated),
        (void *)(uintptr_t)delay_ms);
}

IOReturn VoodooGPIOIntel::triggerInterruptSelfTestGated(OSObject *owner, void *arg0,
                                                        void *arg1, void *arg2,
                                                        void *arg3) {
    unsigned delay_ms = (unsigned)(uintptr_t)arg0;
    if (!selftest_pin || !workLoop || !getProvider())
        return kIOReturnNotReady;
    if (delay_ms == 0) {
        stopInterruptSelfTest();
        selftestSetString("ptl-gpio-selftest", "stopped");
        selftestSetProperty("ptl-gpio-selftest-stage", 0);
        return kIOReturnSuccess;
    }
    if (delay_ms < 1000)
        delay_ms = 1000;
    armInterruptSelfTest(delay_ms);
    return kIOReturnSuccess;
}

IOReturn VoodooGPIOIntel::stopInterruptSelfTestGated(OSObject *owner, void *arg0,
                                                     void *arg1, void *arg2,
                                                     void *arg3) {
    stopInterruptSelfTest();
    return kIOReturnSuccess;
}

void VoodooGPIOIntel::stopInterruptSelfTest() {
    selftestCounterStore(&selftest_active, 0);
    __sync_synchronize();
    selftestCounterStore(&selftest_pending, 0);

    if (selftest_timer) {
        selftest_timer->disable();
        if (workLoop)
            workLoop->removeEventSource(selftest_timer);
        OSSafeReleaseNULL(selftest_timer);
    }
    if (selftest_irq) {
        selftest_irq->disable();
        if (workLoop)
            workLoop->removeEventSource(selftest_irq);
        OSSafeReleaseNULL(selftest_irq);
    }
    selftest_stage = 0;
}

void VoodooGPIOIntel::selftestInterruptAction(OSObject *owner,
                                              IOInterruptEventSource *sender,
                                              int count) {
    selftestCounterIncrement(&selftest_action_count);
    UInt32 action_count = selftestCounterLoad(&selftest_action_count);
    UInt32 primary_entries = selftestCounterLoad(&selftest_primary_entries);
    selftestSetProperty("ptl-gpio-selftest-action", action_count);
    selftestSetProperty("ptl-gpio-selftest-action-auto",
                        (sender && sender->getAutoDisable()) ? 1ULL : 0ULL);
    VoodooGPIOLog("gpio selftest action count=%u interrupts=%u",
                  action_count, primary_entries);
}

void VoodooGPIOIntel::selftestTimerAction(OSObject *owner, IOTimerEventSource *sender) {
    switch (selftest_stage) {
    case 1: {
        unsigned registered = 0;
        if (irq_state_lock) {
            IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
            registered = irq_registered_count;
            IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
        }
        selftestSetProperty("ptl-gpio-selftest-registered", registered);
        if (!registered_pin_list || registered != 0) {
            selftestSetString("ptl-gpio-selftest", "busy");
            selftestSetProperty("ptl-gpio-selftest-stage", 0);
            selftest_stage = 0;
            return;
        }

        IOReturn set_ret = setInterruptTypeForPin((int)selftest_pin, IRQ_TYPE_LEVEL_LOW);
        selftestSetProperty("ptl-gpio-selftest-set-type-ret", (unsigned)set_ret);
        if (set_ret != kIOReturnSuccess) {
            selftestSetString("ptl-gpio-selftest", "set-type-failed");
            selftestSetProperty("ptl-gpio-selftest-stage", 0);
            selftest_stage = 0;
            return;
        }

        selftest_irq = IOInterruptEventSource::interruptEventSource(
            this,
            OSMemberFunctionCast(IOInterruptEventSource::Action, this,
                                 &VoodooGPIOIntel::selftestInterruptAction),
            this, (int)selftest_pin);
        if (!selftest_irq) {
            selftestSetString("ptl-gpio-selftest", "source-failed");
            selftestSetProperty("ptl-gpio-selftest-stage", 0);
            selftest_stage = 0;
            return;
        }
        selftestSetProperty("ptl-gpio-selftest-autodisable",
                            selftest_irq->getAutoDisable() ? 1ULL : 0ULL);

        IOReturn add_ret = workLoop->addEventSource(selftest_irq);
        selftestSetProperty("ptl-gpio-selftest-add-ret", (unsigned)add_ret);
        if (add_ret != kIOReturnSuccess) {
            OSSafeReleaseNULL(selftest_irq);
            selftestSetString("ptl-gpio-selftest", "add-failed");
            selftestSetProperty("ptl-gpio-selftest-stage", 0);
            selftest_stage = 0;
            return;
        }

        selftest_irq->enable();
        selftestSetString("ptl-gpio-selftest", "armed");
        selftestSetProperty("ptl-gpio-selftest-stage", 2);
        selftest_stage = 2;
        VoodooGPIOLog("gpio selftest armed pin=%u autodisable=%u",
                      selftest_pin, selftest_irq->getAutoDisable() ? 1u : 0u);
        sender->setTimeoutMS(1000);
        return;
    }
    case 2: {
        selftestCounterStore(&selftest_pending, 1);
        __sync_synchronize();
        selftest_before_entries = selftestCounterLoad(&selftest_primary_entries);
        selftest_cause_ret = (UInt32)kIOReturnNotAttached;
        if (getProvider())
            selftest_cause_ret = (UInt32)getProvider()->causeInterrupt(0);
        selftestSetProperty("ptl-gpio-selftest-cause-ret", selftest_cause_ret);
        selftestSetString("ptl-gpio-selftest", "triggered");
        selftestSetProperty("ptl-gpio-selftest-stage", 3);
        selftest_stage = 3;
        VoodooGPIOLog("gpio selftest trigger cause_ret=0x%x", selftest_cause_ret);
        sender->setTimeoutMS(500);
        return;
    }
    case 3: {
        if (selftestCounterLoad(&selftest_dispatch_count) == 0) {
            selftest_fallback = 1;
            selftestSetProperty("ptl-gpio-selftest-fallback", selftest_fallback);
            VoodooGPIOLog("gpio selftest fallback direct");
            InterruptOccurred(nullptr, getProvider(), 0);
        }
        selftestSetProperty("ptl-gpio-selftest-primary",
                            selftestCounterLoad(&selftest_primary_entries));
        selftestSetString("ptl-gpio-selftest", "wait-action");
        selftestSetProperty("ptl-gpio-selftest-stage", 4);
        selftest_stage = 4;
        sender->setTimeoutMS(500);
        return;
    }
    case 4: {
        UInt32 primary_entries = selftestCounterLoad(&selftest_primary_entries);
        UInt32 dispatch_count = selftestCounterLoad(&selftest_dispatch_count);
        UInt32 action_count = selftestCounterLoad(&selftest_action_count);
        UInt32 enable_count = selftestCounterLoad(&selftest_enable_count);
        selftestSetProperty("ptl-gpio-selftest-primary", primary_entries);
        selftestSetProperty("ptl-gpio-selftest-dispatch", dispatch_count);
        selftestSetProperty("ptl-gpio-selftest-action", action_count);
        selftestSetProperty("ptl-gpio-selftest-enable", enable_count);
        selftestSetProperty("ptl-gpio-selftest-pending-left",
                            selftestCounterLoad(&selftest_pending));
        selftestSetString("ptl-gpio-selftest", "done");
        selftestSetProperty("ptl-gpio-selftest-stage", 5);
        selftest_stage = 5;
        if (selftest_irq)
            selftest_irq->disable();
        VoodooGPIOLog("gpio selftest done primary=%u dispatch=%u action=%u enable=%u",
                      primary_entries, dispatch_count, action_count, enable_count);
        return;
    }
    default:
        return;
    }
}

bool VoodooGPIOIntel::start(IOService *provider) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            if (!pins || !npins || !communities || !ncommunities) {
                IOLog("%s::Missing Platform Data! Aborting!\n", getName());
                return false;
            }

            if (!IOService::start(provider))
                return false;

            isInterruptBusy = true;

            workLoop = IOWorkLoop::workLoop();
            if (!workLoop) {
                IOLog("%s::Failed to set workloop!\n", getName());
                stop(provider);
                return false;
            }
            workLoop->retain();

            command_gate = IOCommandGate::commandGate(this);
            if (!command_gate || (workLoop->addEventSource(command_gate) != kIOReturnSuccess)) {
                IOLog("%s Could not open command gate\n", getName());
                stop(provider);
                return false;
            }

            IOLog("%s::VoodooGPIO Init!\n", getName());

            for (int i = 0; i < ncommunities; i++) {
                IOLog("%s::VoodooGPIO Initializing Community %d\n", getName(), i);
                intel_community *community = &communities[i];

                if (!community->is_offset)
                    community->is_offset = GPI_IS;

                community->regs = 0;
                community->pad_regs = 0;

                community->mmap = provider->mapDeviceMemoryWithIndex(i);
                if (!community->mmap) {
                    IOLog("%s:VoodooGPIO error mapping community %d\n", getName(), i);
                    continue;
                }

                IOVirtualAddress regs = community->mmap->getVirtualAddress();
                community->regs = regs;

                /*
                 * Determine community features based on the revision if
                 * not specified already.
                 */
                if (!community->features) {
                    UInt32 rev;
                    rev = (readl(regs + REVID) & REVID_MASK) >> REVID_SHIFT;
                    if (rev >= 0x94) {
                        community->features |= PINCTRL_FEATURE_DEBOUNCE;
                        community->features |= PINCTRL_FEATURE_1K_PD;
                    }
                }

                /* Read offset of the pad configuration registers */
                UInt32 padbar = readl(regs + PADBAR);

                community->pad_regs = regs + padbar;

                if (!intel_pinctrl_add_padgroups(community)) {
                    IOLog("%s::Error adding padgroups to community %d\n", getName(), i);
                }
            }

            for (int i = 0; i < ncommunities; i++) {
                communities[i].pinInterruptActionOwners = IONew(OSObject*, communities[i].npins);
                if (!communities[i].pinInterruptActionOwners) {
                    IOLog("%s::Error allocating pinInterruptActionOwners for community %d\n", getName(), i);
                    continue;
                }
                memset(communities[i].pinInterruptActionOwners, 0, sizeof(OSObject *) * communities[i].npins);

                communities[i].pinInterruptAction = IONew(IOInterruptAction, communities[i].npins);
                if (!communities[i].pinInterruptAction) {
                    IOLog("%s::Error allocating pinInterruptAction for community %d\n", getName(), i);
                    continue;
                }
                memset(communities[i].pinInterruptAction, 0, sizeof(IOInterruptAction) * communities[i].npins);

                communities[i].interruptTypes = IONew(unsigned, communities[i].npins);
                if (!communities[i].interruptTypes) {
                    IOLog("%s::Error allocating interruptTypes for community %d\n", getName(), i);
                    continue;
                }
                memset(communities[i].interruptTypes, 0, sizeof(unsigned) * communities[i].npins);

                communities[i].pinInterruptRefcons = IONew(void *, communities[i].npins);
                if (!communities[i].pinInterruptRefcons) {
                    IOLog("%s::Error allocating pinInterruptRefcons for community %d\n", getName(), i);
                    continue;
                }
                memset(communities[i].pinInterruptRefcons, 0, sizeof(void *) * communities[i].npins);
            }
            nInactiveCommunities = (UInt32)ncommunities - 1;

            registered_pin_list = OSArray::withCapacity(2);
            if (!registered_pin_list) {
                stop(provider);
                return false;
            }

            intel_pinctrl_pm_init();

            isInterruptBusy = false;
            controllerIsAwake = true;

            registerService();

            // Declare an array of two IOPMPowerState structures (kMyNumberOfStates = 2).

        #define kMyNumberOfStates 2

            static IOPMPowerState myPowerStates[kMyNumberOfStates];
            // Zero-fill the structures.
            bzero(myPowerStates, sizeof(myPowerStates));
            // Fill in the information about your device's off state:
            myPowerStates[0].version = 1;
            myPowerStates[0].capabilityFlags = kIOPMPowerOff;
            myPowerStates[0].outputPowerCharacter = kIOPMPowerOff;
            myPowerStates[0].inputPowerRequirement = kIOPMPowerOff;
            // Fill in the information about your device's on state:
            myPowerStates[1].version = 1;
            myPowerStates[1].capabilityFlags = kIOPMPowerOn;
            myPowerStates[1].outputPowerCharacter = kIOPMPowerOn;
            myPowerStates[1].inputPowerRequirement = kIOPMPowerOn;

            PMinit();
            provider->joinPMtree(this);

            registerPowerDriver(this, myPowerStates, kMyNumberOfStates);

            return true;
    }

    VoodooGPIOLogInit();
    VoodooGPIOLog("gpio start provider_memcount=%u",
                  (unsigned)(provider ? provider->getDeviceMemoryCount() : 0));

    if (!pins || !npins || !communities || !ncommunities) {
        IOLog("%s::Missing Platform Data! Aborting!\n", getName());
        VoodooGPIOLog("gpio start missing platform data");
        return false;
    }

    if (!IOService::start(provider))
        return false;

    isInterruptBusy = true;

    workLoop = IOWorkLoop::workLoop();
    if (!workLoop) {
        IOLog("%s::Failed to set workloop!\n", getName());
        stop(provider);
        return false;
    }
    workLoop->retain();

    command_gate = IOCommandGate::commandGate(this);
    if (!command_gate || (workLoop->addEventSource(command_gate) != kIOReturnSuccess)) {
        IOLog("%s Could not open command gate\n", getName());
        stop(provider);
        return false;
    }
    command_gate_attached = true;

    storm_lock = IOSimpleLockAlloc();
    irq_state_lock = IOSimpleLockAlloc();
    irq_setup_lock = IOLockAlloc();
    if (!storm_lock || !irq_state_lock || !irq_setup_lock) {
        IOLog("%s::Failed to allocate GPIO interrupt locks!\n", getName());
        stop(provider);
        return false;
    }

    IOLog("%s::VoodooGPIO Init!\n", getName());

    UInt32 mappedCommunities = 0;

    for (int i = 0; i < ncommunities; i++) {
        IOLog("%s::VoodooGPIO Initializing Community %d\n", getName(), i);
        intel_community *community = &communities[i];

        if (!community->is_offset)
            community->is_offset = GPI_IS;

        community->regs = 0;
        community->pad_regs = 0;

        community->mmap = mapCommunityMemory(provider, i);
        if (!community->mmap) {
            /*
             * A community that cannot be mapped is unusable: leaving
             * community->regs == 0 makes every later readl()/writel() in the
             * interrupt path dereference near-NULL and panic instead of the
             * driver failing cleanly. Log the device memory count as well,
             * because "no mapping" and "no _CRS memory at all" look identical
             * from the outside and have very different fixes.
             */
            IOLog("%s:VoodooGPIO error mapping community %d (getDeviceMemoryCount=%u)\n",
                  getName(), i, (unsigned)provider->getDeviceMemoryCount());
            continue;
        }

        mappedCommunities++;

        IOVirtualAddress regs = community->mmap->getVirtualAddress();
        community->regs = regs;

        /*
         * Determine community features based on the revision if
         * not specified already.
         */
        if (!community->features) {
            UInt32 rev;
            rev = (readl(regs + REVID) & REVID_MASK) >> REVID_SHIFT;
            if (rev >= 0x94) {
                community->features |= PINCTRL_FEATURE_DEBOUNCE;
                community->features |= PINCTRL_FEATURE_1K_PD;
            }
        }

        /* Read offset of the pad configuration registers */
        UInt32 padbar = readl(regs + PADBAR);

        community->pad_regs = regs + padbar;
        VoodooGPIOLog("gpio community=%d padbar=0x%x is=0x%x ie=0x%x gpp_size=%u",
                      i, padbar, community->is_offset, community->ie_offset,
                      community->gpp_size);

        if (!intel_pinctrl_add_padgroups(community)) {
            IOLog("%s::Error adding padgroups to community %d\n", getName(), i);
            stop(provider);
            return false;
        }
    }

    if (mappedCommunities == 0) {
        /*
         * Refuse to publish a GPIO service whose registers are not mapped.
         * VoodooI2C would attach to it and fault on the first register access,
         * which is a far worse failure mode than a clean start() failure.
         */
        IOLog("%s::No GPIO community could be mapped, refusing to start\n", getName());
        stop(provider);
        return false;
    }

    if (!prepareInterruptHardware()) {
        IOLog("%s::Error preparing platform interrupt hardware\n", getName());
        stop(provider);
        return false;
    }

    /*
     * Mask and clear every pin interrupt before the service is published,
     * matching intel_gpio_irq_init_hw() in Linux' pinctrl-intel. Linux 7.3
     * calls this from GPIO chip registration and 7.5 moved it ahead of the
     * parent IRQ request; on macOS doing it before registerService() means no
     * client can enable the parent line first. Firmware may leave GPI_IE/GPI_IS
     * set, and a stale status bit would fire as soon as the parent line is
     * enabled in registerInterrupt().
     */
    intel_gpio_irq_init();

    for (int i = 0; i < ncommunities; i++) {
        intel_community *community = &communities[i];
        size_t npins = community->npins;

        community->pinInterruptActionOwners = IONew(OSObject*, npins);
        if (!community->pinInterruptActionOwners) {
            IOLog("%s::Error allocating pinInterruptActionOwners for community %d\n", getName(), i);
            stop(provider);
            return false;
        }
        memset(community->pinInterruptActionOwners, 0, sizeof(OSObject *) * npins);

        community->pinInterruptAction = IONew(IOInterruptAction, npins);
        if (!community->pinInterruptAction) {
            IOLog("%s::Error allocating pinInterruptAction for community %d\n", getName(), i);
            stop(provider);
            return false;
        }
        memset(community->pinInterruptAction, 0, sizeof(IOInterruptAction) * npins);

        community->interruptTypes = IONew(unsigned, npins);
        if (!community->interruptTypes) {
            IOLog("%s::Error allocating interruptTypes for community %d\n", getName(), i);
            stop(provider);
            return false;
        }
        memset(community->interruptTypes, 0, sizeof(unsigned) * npins);

        community->pinInterruptRefcons = IONew(void *, npins);
        if (!community->pinInterruptRefcons) {
            IOLog("%s::Error allocating pinInterruptRefcons for community %d\n", getName(), i);
            stop(provider);
            return false;
        }
        memset(community->pinInterruptRefcons, 0, sizeof(void *) * npins);

        community->pinInterruptEnabled = IONew(UInt8, npins);
        if (!community->pinInterruptEnabled) {
            IOLog("%s::Error allocating pinInterruptEnabled for community %d\n", getName(), i);
            stop(provider);
            return false;
        }
        memset(community->pinInterruptEnabled, 0, sizeof(UInt8) * npins);

        community->pinInterruptStormCounts = IONew(UInt32, npins);
        if (!community->pinInterruptStormCounts) {
            IOLog("%s::Error allocating pinInterruptStormCounts for community %d\n", getName(), i);
            stop(provider);
            return false;
        }
        memset(community->pinInterruptStormCounts, 0, sizeof(UInt32) * npins);

        community->pinInterruptStormStarts = IONew(AbsoluteTime, npins);
        if (!community->pinInterruptStormStarts) {
            IOLog("%s::Error allocating pinInterruptStormStarts for community %d\n", getName(), i);
            stop(provider);
            return false;
        }
        memset(community->pinInterruptStormStarts, 0, sizeof(AbsoluteTime) * npins);
    }
    registered_pin_list = OSArray::withCapacity(2);
    if (!registered_pin_list) {
        stop(provider);
        return false;
    }

    if (!intel_pinctrl_pm_init()) {
        stop(provider);
        return false;
    }

    isInterruptBusy = false;
    controllerIsAwake = true;
    parent_irq_enabled = false;

    VoodooGPIOLog("gpio start publishing communities=%zu mapped=%u",
                  ncommunities, (unsigned)mappedCommunities);
    registerService();

    // Declare an array of two IOPMPowerState structures (kMyNumberOfStates = 2).

#define kMyNumberOfStates 2

    static IOPMPowerState myPowerStates[kMyNumberOfStates];
    // Zero-fill the structures.
    bzero(myPowerStates, sizeof(myPowerStates));
    // Fill in the information about your device's off state:
    myPowerStates[0].version = 1;
    myPowerStates[0].capabilityFlags = kIOPMPowerOff;
    myPowerStates[0].outputPowerCharacter = kIOPMPowerOff;
    myPowerStates[0].inputPowerRequirement = kIOPMPowerOff;
    // Fill in the information about your device's on state:
    myPowerStates[1].version = 1;
    myPowerStates[1].capabilityFlags = kIOPMPowerOn;
    myPowerStates[1].outputPowerCharacter = kIOPMPowerOn;
    myPowerStates[1].inputPowerRequirement = kIOPMPowerOn;

    PMinit();
    provider->joinPMtree(this);

    registerPowerDriver(this, myPowerStates, kMyNumberOfStates);

    return true;
}

void VoodooGPIOIntel::stop(IOService *provider) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            IOLog("%s::VoodooGPIO stop!\n", getName());

            if (this->command_gate) {
                if (this->workLoop) {
                    this->workLoop->removeEventSource(this->command_gate);
                }
                OSSafeReleaseNULL(this->command_gate);
            }

            intel_pinctrl_pm_release();

            for (int i = 0; i < ncommunities; i++) {
                if (communities[i].gpps_alloc) {
                    IOSafeDeleteNULL(communities[i].gpps, intel_padgroup, communities[i].ngpps);
                }

                IOSafeDeleteNULL(communities[i].pinInterruptActionOwners, OSObject*, communities[i].npins);
                IOSafeDeleteNULL(communities[i].pinInterruptAction, IOInterruptAction, communities[i].npins);
                IOSafeDeleteNULL(communities[i].interruptTypes, unsigned, communities[i].npins);
                IOSafeDeleteNULL(communities[i].pinInterruptRefcons, void*, communities[i].npins);
                OSSafeReleaseNULL(communities[i].mmap);
            }

            if (registered_pin_list) {
                if (registered_pin_list->getCount() > 0) {
                    IOLog("%s::Interrupt has not been unregistered by client\n", getName());
                    getProvider()->unregisterInterrupt(0);
                }
                OSSafeReleaseNULL(this->registered_pin_list);
            }

            OSSafeReleaseNULL(workLoop);

            PMstop();

            IOService::stop(provider);
            return;
    }

    IOLog("%s::VoodooGPIO stop!\n", getName());

    unregisterInterruptSelfTest();
    if (workLoop && command_gate && command_gate_attached) {
        IOReturn gate_ret = command_gate->runAction(
            OSMemberFunctionCast(IOCommandGate::Action, this,
                                 &VoodooGPIOIntel::stopInterruptSelfTestGated));
        if (gate_ret != kIOReturnSuccess)
            stopInterruptSelfTest();
    } else {
        stopInterruptSelfTest();
    }

    if (this->command_gate) {
        if (this->workLoop && command_gate_attached) {
            this->workLoop->removeEventSource(this->command_gate);
        }
        command_gate_attached = false;
        OSSafeReleaseNULL(this->command_gate);
    }

    /*
     * Detach the parent IRQ before freeing anything the handler touches
     * (padgroups, per-pin arrays, storm lock, MMIO maps). The old order freed
     * them first and only then unregistered the parent line, leaving a window
     * where a pending hardware interrupt could enter a freed handler context.
     */
    {
        bool had_registered = false;
        if (irq_state_lock) {
            IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
            had_registered = irq_registered_count > 0;
            irq_registered_count = 0;
            for (unsigned i = 0; i < kIntelGPIOIrqPinMax; i++)
                irq_registered_pins[i] = 0;
            parent_irq_enabled = false;
            IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
        } else if (registered_pin_list) {
            had_registered = registered_pin_list->getCount() > 0;
            parent_irq_enabled = false;
        }
        if (had_registered) {
            IOLog("%s::Interrupt has not been unregistered by client\n", getName());
            if (getProvider())
                getProvider()->unregisterInterrupt(0);
        }
        if (registered_pin_list)
            OSSafeReleaseNULL(this->registered_pin_list);
    }

    intel_pinctrl_pm_release();

    for (int i = 0; i < ncommunities; i++) {
        intel_community *community = &communities[i];

        if (community->gpps_alloc) {
            IOSafeDeleteNULL(community->gpps, intel_padgroup, community->ngpps);
            community->gpps = community->gpps_source;
            community->ngpps = community->ngpps_source;
            community->gpps_source = nullptr;
            community->ngpps_source = 0;
            community->gpps_alloc = false;
        }

        IOSafeDeleteNULL(community->pinInterruptActionOwners, OSObject*, community->npins);
        IOSafeDeleteNULL(community->pinInterruptAction, IOInterruptAction, community->npins);
        IOSafeDeleteNULL(community->interruptTypes, unsigned, community->npins);
        IOSafeDeleteNULL(community->pinInterruptRefcons, void*, community->npins);
        IOSafeDeleteNULL(community->pinInterruptEnabled, UInt8, community->npins);
        IOSafeDeleteNULL(community->pinInterruptStormCounts, UInt32, community->npins);
        IOSafeDeleteNULL(community->pinInterruptStormStarts, AbsoluteTime, community->npins);
        OSSafeReleaseNULL(community->mmap);
        community->regs = 0;
        community->pad_regs = 0;
    }

    if (irq_state_lock) {
        IOSimpleLockFree(irq_state_lock);
        irq_state_lock = nullptr;
    }

    if (storm_lock) {
        IOSimpleLockFree(storm_lock);
        storm_lock = nullptr;
    }

    if (irq_setup_lock) {
        IOLockFree(irq_setup_lock);
        irq_setup_lock = nullptr;
    }

    OSSafeReleaseNULL(workLoop);

    PMstop();

    IOService::stop(provider);
}

IOReturn VoodooGPIOIntel::setPowerState(unsigned long powerState, IOService *whatDevice) {
    if (whatDevice != this)
        return kIOPMAckImplied;

    if (powerState == 0) {
        controllerIsAwake = false;

        intel_pinctrl_suspend();
        IOLog("%s::Going to Sleep!\n", getName());
    } else {
        if (!controllerIsAwake) {
            controllerIsAwake = true;

            intel_pinctrl_resume();
            IOLog("%s::Woke up from Sleep!\n", getName());
        } else {
            IOLog("%s::GPIO Controller is already awake! Not reinitializing.\n", getName());
        }
    }
    return kIOPMAckImplied;
}

void VoodooGPIOIntel::intel_gpio_pin_irq_handler(unsigned hw_pin) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            intel_community *community = intel_get_community(hw_pin);
            intel_padgroup *pad_group = NULL;
            if (!community || !(pad_group = intel_community_get_padgroup(community, hw_pin))) {
                return;
            }

            unsigned long pending, enabled;
            IOVirtualAddress pending_address = community->regs + community->is_offset + pad_group->reg_num * 4;
            pending = readl(pending_address);
            enabled = readl(community->regs + community->ie_offset + pad_group->reg_num * 4);

            /* Only interrupts that are enabled */
            pending &= enabled;

            if (!pending) {
                return;
            }

            int pad_group_i = hw_pin - pad_group->base;
            if (!((pending >> pad_group_i) & 0x1)) {
                return;
            }

            int community_i = hw_pin - community->pin_base;
            OSObject *owner = community->pinInterruptActionOwners[community_i];
            if (owner) {
                IOInterruptAction handler = community->pinInterruptAction[community_i];
                void *refcon = community->pinInterruptRefcons[community_i];
                handler(owner, refcon, this, pad_group_i + pad_group->gpio_base);
            }

            /* Clear interrupt status */
            writel(static_cast<UInt32>(BIT(pad_group_i)), pending_address);
            return;
    }

    intel_community *community = intel_get_community(hw_pin);
    intel_padgroup *pad_group = NULL;
    if (!community || !(pad_group = intel_community_get_padgroup(community, hw_pin))) {
        return;
    }

    unsigned long pending, enabled;
    IOVirtualAddress pending_address =
        community->regs + community->is_offset + pad_group->reg_num * 4;
    pending = readl(pending_address);
    enabled = readl(community->regs + community->ie_offset + pad_group->reg_num * 4);

    int pad_group_i = hw_pin - pad_group->base;
    static_assert(sizeof(unsigned long) >= 4, "BUG: sizeof(long) < 4");

    int community_i = (int)hw_pin - (int)community->pin_base;
    if (community_i < 0 || (unsigned)community_i >= community->npins)
        return;

    /*
     * Snapshot the per-pin dispatch state under the interrupt-safe spinlock.
     * registerInterrupt()/unregisterInterrupt()/enableInterrupt() only mutate
     * these arrays under the same lock, and the arrays stay allocated until
     * stop() has detached the parent IRQ.
     */
    OSObject *owner = NULL;
    IOInterruptAction handler = NULL;
    void *refcon = NULL;
    unsigned interrupt_type = 0;
    if (irq_state_lock) {
        IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
        if (community->interruptTypes)
            interrupt_type = community->interruptTypes[community_i];
        if (community->pinInterruptActionOwners &&
            community->pinInterruptAction &&
            community->pinInterruptRefcons) {
            owner = community->pinInterruptActionOwners[community_i];
            handler = community->pinInterruptAction[community_i];
            refcon = community->pinInterruptRefcons[community_i];
        }
        IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
    }

    if (selftestCounterLoad(&selftest_active) &&
        selftestCounterLoad(&selftest_pending) &&
        hw_pin == selftest_pin) {
        /*
         * Software-injected pending bit; still exercise the real
         * mask/ack/unmask path. Only one concurrent interrupt may consume it.
         */
        if (OSCompareAndSwap(1, 0, (volatile UInt32 *)&selftest_pending)) {
            pending = static_cast<unsigned long>(BIT(pad_group_i));
            enabled = pending;
            selftestCounterIncrement(&selftest_dispatch_count);
        }
    }

    /* Only interrupts that are enabled */
    pending &= enabled;

    if (!pending) {
        return;
    }

    if (!((pending >> pad_group_i) & 0x1)) {
        return;
    }

    bool is_level = (interrupt_type & IRQ_TYPE_LEVEL_MASK) != 0;

    /*
     * Linux' handle_level_irq() masks the line before acking and dispatching,
     * then unmasks it only if the interrupt was not disabled in the meantime.
     * Without the initial mask, clearing GPI_IS while the level remains
     * asserted lets the hardware immediately re-raise the same interrupt.
     */
    if (is_level)
        intel_gpio_irq_mask_unmask(hw_pin, true);

    /*
     * Acknowledge the pin before dispatching to the client, like Linux'
     * intel_gpio_irq_ack(): handle_edge_irq()/handle_level_irq() clear GPI_IS
     * before running the handler. If GPI_IS stays set while the handler runs
     * the parent line remains asserted, so the same pin can re-enter the ISR
     * before the driver has read the HID report that deasserts the source.
     */
    writel(static_cast<UInt32>(BIT(pad_group_i)), pending_address);

    /*
     * Storm guard.
     *
     * A level-triggered line that never deasserts (or one whose direct IOxAPIC
     * route is still enabled) turns into an interrupt storm: the ISR clears
     * GPI_IS, the hardware re-asserts it immediately, and the machine locks up
     * hard -- no keyboard either. If a pin fires far faster than any report
     * rate can justify, drop the direct route and mask the pin so the failure
     * degrades to "no touchpad" instead of "no machine".
     *
     * Counters are per pin and protected by storm_lock so multiple pins,
     * controllers, or CPUs cannot corrupt each other's windows.
     */
    bool trigger_storm = false;
    if (storm_lock && community->pinInterruptStormCounts && community->pinInterruptStormStarts) {
        IOInterruptState storm_state = IOSimpleLockLockDisableInterrupt(storm_lock);

        UInt32 storm_count = community->pinInterruptStormCounts[community_i];
        if (storm_count == 0)
            clock_get_uptime(&community->pinInterruptStormStarts[community_i]);

        storm_count++;
        if (storm_count >= 512) {
            AbsoluteTime elapsed;
            UInt64 ns = 0;

            clock_get_uptime(&elapsed);
            SUB_ABSOLUTETIME(&elapsed, &community->pinInterruptStormStarts[community_i]);
            absolutetime_to_nanoseconds(elapsed, &ns);

            if (ns < 100ULL * 1000ULL * 1000ULL)
                trigger_storm = true;

            storm_count = 0;
        }
        community->pinInterruptStormCounts[community_i] = storm_count;

        IOSimpleLockUnlockEnableInterrupt(storm_lock, storm_state);
    }

    if (trigger_storm) {
        /* > 5k interrupts/s on one pin: stop the line. */
        UInt32 ie_val = readl(community->regs + community->ie_offset +
                              pad_group->reg_num * 4);
        writel(ie_val & ~static_cast<UInt32>(BIT(pad_group_i)),
               community->regs + community->ie_offset + pad_group->reg_num * 4);
        if (irq_state_lock) {
            IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
            if (community->pinInterruptEnabled)
                community->pinInterruptEnabled[community_i] = 0;
            IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
        }

        IOVirtualAddress padcfg = intel_get_padcfg(hw_pin, PADCFG0);
        if (padcfg) {
            UInt32 v = readl(padcfg);
            v &= ~(PADCFG0_GPIROUTNMI | PADCFG0_GPIROUTSMI |
                   PADCFG0_GPIROUTSCI | PADCFG0_GPIROUTIOXAPIC);
            writel(v, padcfg);
        }
    }

    if (owner && handler)
        handler(owner, refcon, this, pad_group_i + pad_group->gpio_base);

    /*
     * A level source disabled by the client (IOInterruptEventSource does this
     * from primary interrupt context when autoDisable is set) must stay
     * masked until the client explicitly enables it again.
     */
    bool reenable = false;
    if (irq_state_lock) {
        IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
        if (community->pinInterruptEnabled)
            reenable = community->pinInterruptEnabled[community_i] != 0;
        IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
    }
    if (is_level && reenable)
        intel_gpio_irq_mask_unmask(hw_pin, false);
}

/**
 * @param pin 'Software' pin number (i.e. GpioInt)
 * @param interruptType variable to store interrupt type for specified GPIO pin.
 */
IOReturn VoodooGPIOIntel::getInterruptType(int pin, int *interruptType) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            struct intel_community *community;
            SInt32 hw_pin = intel_gpio_to_pin(pin, &community, nullptr);
            if (hw_pin < 0)
                return kIOReturnNoInterrupt;

            unsigned communityidx = hw_pin - community->pin_base;
            if (community->interruptTypes[communityidx] & IRQ_TYPE_LEVEL_MASK) {
                *interruptType = kIOInterruptTypeLevel;
            } else {
                *interruptType = kIOInterruptTypeEdge;
            }

            return kIOReturnSuccess;
    }

    struct intel_community *community;
    SInt32 hw_pin = intel_gpio_to_pin(pin, &community, nullptr);
    if (hw_pin < 0 || !community)
        return kIOReturnNoInterrupt;

    unsigned communityidx = (unsigned)hw_pin - community->pin_base;
    if (!irq_state_lock || communityidx >= community->npins)
        return kIOReturnNoResources;

    unsigned type = 0;
    {
        IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
        if (community->interruptTypes)
            type = community->interruptTypes[communityidx];
        IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
    }
    if (type & IRQ_TYPE_LEVEL_MASK) {
        *interruptType = kIOInterruptTypeLevel;
    } else {
        *interruptType = kIOInterruptTypeEdge;
    }

    return kIOReturnSuccess;
}

/**
 * @param pin 'Software' pin number (i.e. GpioInt).
 */
IOReturn VoodooGPIOIntel::registerInterrupt(int pin, OSObject *target, IOInterruptAction handler, void *refcon) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            struct intel_community *community;
            struct intel_padgroup *padgrp;
            SInt32 hw_pin = intel_gpio_to_pin(pin, &community, &padgrp);
            if (hw_pin < 0)
                return kIOReturnNoInterrupt;

            IOLog("%s::Registering hardware pin 0x%02X for GPIO IRQ pin 0x%02X\n", getName(), hw_pin, pin);

            unsigned communityidx = hw_pin - community->pin_base;

            if (community->pinInterruptActionOwners[communityidx])
                return kIOReturnNoResources;

            if (OSNumber* registered_pin = OSNumber::withNumber(hw_pin, 32)) {
                if (!registered_pin_list->setObject(registered_pin)) {
                    IOLog("%s::Unable to register pin into list\n", getName());
                    registered_pin->release();
                    return kIOReturnNoResources;
                }
                registered_pin->release();

                community->pinInterruptActionOwners[communityidx] = target;
                community->pinInterruptAction[communityidx] = handler;
                community->pinInterruptRefcons[communityidx] = refcon;
            } else {
                IOLog("%s::Unable to allocate interrupt pin", getName());
                return kIOReturnNoResources;
            }

            IOLog("%s::Successfully registered hardware pin 0x%02X for GPIO IRQ pin 0x%02X\n", getName(), hw_pin, pin);

            if (registered_pin_list->getCount() == 1) {
                return getProvider()->registerInterrupt(0, this, OSMemberFunctionCast(IOInterruptAction, this, &VoodooGPIOIntel::InterruptOccurred));
            }
            return kIOReturnSuccess;
    }

    struct intel_community *community;
    struct intel_padgroup *padgrp;
    SInt32 hw_pin = intel_gpio_to_pin(pin, &community, &padgrp);
    if (hw_pin < 0 || !community)
        return kIOReturnNoInterrupt;

    if (!registered_pin_list || !handler || !irq_setup_lock || !irq_state_lock)
        return kIOReturnNoResources;

    unsigned communityidx = (unsigned)hw_pin - community->pin_base;
    if (communityidx >= community->npins ||
        !community->pinInterruptActionOwners ||
        !community->pinInterruptAction ||
        !community->interruptTypes ||
        !community->pinInterruptRefcons ||
        !community->pinInterruptEnabled ||
        !community->pinInterruptStormCounts ||
        !community->pinInterruptStormStarts)
        return kIOReturnNoResources;

    IOLockLock(irq_setup_lock);

    IOReturn ret = kIOReturnSuccess;
    bool first = false;
    unsigned existing = 0;
    bool full = false;
    {
        IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
        existing = community->pinInterruptActionOwners[communityidx] != NULL;
        full = irq_registered_count >= kIntelGPIOIrqPinMax;
        IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
    }
    if (existing || full) {
        IOLockUnlock(irq_setup_lock);
        return kIOReturnNoResources;
    }

    IOLog("%s::Registering hardware pin 0x%02X for GPIO IRQ pin 0x%02X\n", getName(), hw_pin, pin);
    VoodooGPIOLog("gpio register pin=%u hw_pin=%u", pin, (unsigned)hw_pin);

    if (OSNumber* registered_pin = OSNumber::withNumber(hw_pin, 32)) {
        if (!registered_pin_list->setObject(registered_pin)) {
            IOLog("%s::Unable to register pin into list\n", getName());
            registered_pin->release();
            IOLockUnlock(irq_setup_lock);
            return kIOReturnNoResources;
        }
        registered_pin->release();
    } else {
        IOLog("%s::Unable to allocate interrupt pin", getName());
        IOLockUnlock(irq_setup_lock);
        return kIOReturnNoResources;
    }

    {
        IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
        unsigned slot = irq_registered_count;
        irq_registered_pins[slot] = (unsigned)hw_pin;
        irq_registered_count = slot + 1;
        first = irq_registered_count == 1;

        community->pinInterruptActionOwners[communityidx] = target;
        community->pinInterruptAction[communityidx] = handler;
        community->pinInterruptRefcons[communityidx] = refcon;
        community->pinInterruptEnabled[communityidx] = 0;
        community->pinInterruptStormCounts[communityidx] = 0;
        community->pinInterruptStormStarts[communityidx] = 0;
        community->interruptTypes[communityidx] = 0;
        IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
    }

    if (first) {
        if (!getProvider()) {
            ret = kIOReturnNotAttached;
        } else {
            ret = getProvider()->registerInterrupt(
                0, this,
                OSMemberFunctionCast(IOInterruptAction, this, &VoodooGPIOIntel::InterruptOccurred));
            IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
            parent_irq_enabled = false;
            IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
            VoodooGPIOLog("gpio parent register ret=0x%x", ret);
        }
    }

    if (ret != kIOReturnSuccess) {
        IOLog("%s::Failed to register hardware pin 0x%02X (0x%x), rolling back\n",
              getName(), hw_pin, ret);
        VoodooGPIOLog("gpio register failed hw_pin=%u ret=0x%x", (unsigned)hw_pin, ret);

        {
            IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
            community->pinInterruptActionOwners[communityidx] = NULL;
            community->pinInterruptAction[communityidx] = NULL;
            community->pinInterruptRefcons[communityidx] = NULL;
            community->interruptTypes[communityidx] = 0;
            community->pinInterruptEnabled[communityidx] = 0;
            community->pinInterruptStormCounts[communityidx] = 0;
            community->pinInterruptStormStarts[communityidx] = 0;
            for (unsigned i = 0; i < irq_registered_count; i++) {
                if (irq_registered_pins[i] == (unsigned)hw_pin) {
                    for (unsigned j = i + 1; j < irq_registered_count; j++)
                        irq_registered_pins[j - 1] = irq_registered_pins[j];
                    irq_registered_count--;
                    break;
                }
            }
            IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
        }

        for (int i = registered_pin_list->getCount() - 1; i >= 0; i--) {
            OSNumber* registered_pin = OSDynamicCast(OSNumber, registered_pin_list->getObject(i));
            if (registered_pin && registered_pin->unsigned32BitValue() == (UInt32)hw_pin)
                registered_pin_list->removeObject(i);
        }
        IOLockUnlock(irq_setup_lock);
        return ret;
    }

    IOLog("%s::Successfully registered hardware pin 0x%02X for GPIO IRQ pin 0x%02X\n", getName(), hw_pin, pin);
    VoodooGPIOLog("gpio register ok pin=%u hw_pin=%u count=%u",
                  pin, (unsigned)hw_pin, irq_registered_count);
    IOLockUnlock(irq_setup_lock);
    return kIOReturnSuccess;
}

/**
 * @param pin 'Software' pin number (i.e. GpioInt).
 */
IOReturn VoodooGPIOIntel::unregisterInterrupt(int pin) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            struct intel_community *community;
            SInt32 hw_pin = intel_gpio_to_pin(pin, &community, nullptr);
            if (hw_pin < 0)
                return kIOReturnNoInterrupt;

            IOLog("%s::Unregistering hardware pin 0x%02X for GPIO IRQ pin 0x%02X\n", getName(), hw_pin, pin);

            intel_gpio_irq_mask_unmask(hw_pin, true);

            unsigned communityidx = hw_pin - community->pin_base;
            community->pinInterruptActionOwners[communityidx] = NULL;
            community->pinInterruptAction[communityidx] = NULL;
            community->interruptTypes[communityidx] = 0;
            community->pinInterruptRefcons[communityidx] = NULL;

            for (int i = registered_pin_list->getCount() - 1; i >= 0; i--) {
                OSNumber* registered_pin = OSDynamicCast(OSNumber, registered_pin_list->getObject(i));
                if (registered_pin && registered_pin->unsigned32BitValue() == hw_pin) {
                    registered_pin_list->removeObject(i);
                }
            }

            if (registered_pin_list->getCount() == 0) {
                return getProvider()->unregisterInterrupt(0);
            }
            return kIOReturnSuccess;
    }

    struct intel_community *community;
    SInt32 hw_pin = intel_gpio_to_pin(pin, &community, nullptr);
    if (hw_pin < 0 || !community)
        return kIOReturnNoInterrupt;

    if (!registered_pin_list || !irq_setup_lock || !irq_state_lock)
        return kIOReturnNoResources;

    IOLockLock(irq_setup_lock);

    IOLog("%s::Unregistering hardware pin 0x%02X for GPIO IRQ pin 0x%02X\n", getName(), hw_pin, pin);
    VoodooGPIOLog("gpio unregister pin=%u hw_pin=%u", pin, (unsigned)hw_pin);

    intel_gpio_irq_mask_unmask(hw_pin, true);

    unsigned communityidx = (unsigned)hw_pin - community->pin_base;
    bool last = false;
    {
        IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
        if (communityidx < community->npins) {
            if (community->pinInterruptEnabled)
                community->pinInterruptEnabled[communityidx] = 0;
            if (community->pinInterruptActionOwners)
                community->pinInterruptActionOwners[communityidx] = NULL;
            if (community->pinInterruptAction)
                community->pinInterruptAction[communityidx] = NULL;
            if (community->interruptTypes)
                community->interruptTypes[communityidx] = 0;
            if (community->pinInterruptRefcons)
                community->pinInterruptRefcons[communityidx] = NULL;
        }
        bool removed = false;
        for (unsigned i = 0; i < irq_registered_count; i++) {
            if (irq_registered_pins[i] == (unsigned)hw_pin) {
                for (unsigned j = i + 1; j < irq_registered_count; j++)
                    irq_registered_pins[j - 1] = irq_registered_pins[j];
                irq_registered_count--;
                removed = true;
                break;
            }
        }
        last = removed && irq_registered_count == 0;
        if (last)
            parent_irq_enabled = false;
        IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
    }

    if (storm_lock && communityidx < community->npins &&
        community->pinInterruptStormCounts && community->pinInterruptStormStarts) {
        IOInterruptState storm_state = IOSimpleLockLockDisableInterrupt(storm_lock);
        community->pinInterruptStormCounts[communityidx] = 0;
        community->pinInterruptStormStarts[communityidx] = 0;
        IOSimpleLockUnlockEnableInterrupt(storm_lock, storm_state);
    }

    for (int i = registered_pin_list->getCount() - 1; i >= 0; i--) {
        OSNumber* registered_pin = OSDynamicCast(OSNumber, registered_pin_list->getObject(i));
        if (registered_pin && registered_pin->unsigned32BitValue() == (UInt32)hw_pin) {
            registered_pin_list->removeObject(i);
        }
    }

    IOReturn ret = kIOReturnSuccess;
    if (last) {
        if (!getProvider()) {
            ret = kIOReturnNotAttached;
        } else {
            ret = getProvider()->unregisterInterrupt(0);
            VoodooGPIOLog("gpio parent unregister ret=0x%x", ret);
        }
    }
    IOLockUnlock(irq_setup_lock);
    return ret;
}

/**
 * @param pin 'Software' pin number (i.e. GpioInt).
 */
IOReturn VoodooGPIOIntel::enableInterrupt(int pin) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            struct intel_community *community;
            SInt32 hw_pin = intel_gpio_to_pin(pin, &community, nullptr);
            if (hw_pin < 0)
                return kIOReturnNoInterrupt;

            unsigned communityidx = hw_pin - community->pin_base;
            if (community->pinInterruptActionOwners[communityidx]) {
                intel_gpio_irq_mask_unmask(hw_pin, false);
                return getProvider()->enableInterrupt(0);
            }
            return kIOReturnNoInterrupt;
    }

    struct intel_community *community;
    SInt32 hw_pin = intel_gpio_to_pin(pin, &community, nullptr);
    if (hw_pin < 0 || !community)
        return kIOReturnNoInterrupt;

    if (!irq_state_lock || !irq_setup_lock)
        return kIOReturnNoResources;

    unsigned communityidx = (unsigned)hw_pin - community->pin_base;

    /*
     * This runs from client/workloop context (unlike disableInterrupt(), which
     * IOInterruptEventSource calls from primary interrupt time when a level
     * source auto-disables). Serializing with registerInterrupt() and
     * unregisterInterrupt() prevents the parent line from being enabled after
     * the last pin has already been unregistered, and prevents a failed parent
     * enable from being observed as enabled by another caller.
     */
    IOLockLock(irq_setup_lock);

    bool have_owner = false;
    bool enable_parent = false;
    {
        IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
        if (communityidx < community->npins &&
            community->pinInterruptActionOwners &&
            community->pinInterruptActionOwners[communityidx] &&
            community->pinInterruptEnabled) {
            have_owner = true;
            enable_parent = !parent_irq_enabled;
        }
        IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
    }
    if (!have_owner) {
        IOLockUnlock(irq_setup_lock);
        return kIOReturnNoInterrupt;
    }

    VoodooGPIOLog("gpio enable pin=%u hw_pin=%u first_parent=%u",
                  pin, (unsigned)hw_pin, enable_parent ? 1u : 0u);
    if (enable_parent) {
        if (!getProvider()) {
            IOLockUnlock(irq_setup_lock);
            return kIOReturnNotAttached;
        }
        /*
         * Match Linux/upstream ordering: register the parent handler first,
         * but only enable the community line when the client first enables
         * its pin (after the event source is attached to the workloop). Publish
         * parent_irq_enabled only after the provider accepted the enable.
         */
        IOReturn ret = getProvider()->enableInterrupt(0);
        VoodooGPIOLog("gpio parent enable ret=0x%x", ret);
        if (ret != kIOReturnSuccess) {
            IOLockUnlock(irq_setup_lock);
            return ret;
        }
        IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
        parent_irq_enabled = true;
        IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
    }

    bool enabled = false;
    {
        IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
        if (communityidx < community->npins &&
            community->pinInterruptActionOwners &&
            community->pinInterruptActionOwners[communityidx] &&
            community->pinInterruptEnabled) {
            community->pinInterruptEnabled[communityidx] = 1;
            if (selftestCounterLoad(&selftest_active) && pin == (int)selftest_pin)
                selftestCounterIncrement(&selftest_enable_count);
            intel_gpio_irq_mask_unmask_locked(hw_pin, false);
            enabled = true;
        }
        IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
    }
    IOLockUnlock(irq_setup_lock);
    if (!enabled)
        return kIOReturnNoInterrupt;

    VoodooGPIOLog("gpio enabled hw_pin=%u", (unsigned)hw_pin);
    return kIOReturnSuccess;
}

/**
 * @param pin 'Software' pin number (i.e. GpioInt).
 */
IOReturn VoodooGPIOIntel::disableInterrupt(int pin) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            SInt32 hw_pin = intel_gpio_to_pin(pin, nullptr, nullptr);
            if (hw_pin < 0)
                return kIOReturnNoInterrupt;

            intel_gpio_irq_mask_unmask(hw_pin, true);
            return getProvider()->disableInterrupt(0);
    }

    struct intel_community *community;
    SInt32 hw_pin = intel_gpio_to_pin(pin, &community, nullptr);
    if (hw_pin < 0 || !community)
        return kIOReturnNoInterrupt;

    if (!irq_state_lock)
        return kIOReturnNoResources;

    unsigned communityidx = (unsigned)hw_pin - community->pin_base;
    {
        IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
        if (communityidx < community->npins && community->pinInterruptEnabled)
            community->pinInterruptEnabled[communityidx] = 0;
        /*
         * Acknowledge at the pin only.
         *
         * This method is called by IOInterruptEventSource from *primary
         * interrupt time* for level-triggered sources (see
         * IOInterruptEventSource.h: "the event source automatically disables
         * the interrupt source at primary interrupt time"), i.e. while this
         * driver's own interrupt handler is on the stack. IOService::
         * disableInterrupt is documented to block until the interrupt routine
         * completes -- calling it here therefore waits for the handler that is
         * calling it, and the machine locks up. Masking GPI_IE is enough to
         * deassert the community line, which is also all Linux' pinctrl-intel
         * does (intel_gpio_irq_mask()).
         *
         * Only the interrupt-safe spinlock is taken here; never a blocking
         * mutex, because this path runs in primary interrupt context.
         */
        intel_gpio_irq_mask_unmask_locked(hw_pin, true);
        IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
    }
    return kIOReturnSuccess;
}

/**
 * @param pin 'Software' pin number (i.e. GpioInt).
 * @param type Interrupt type to set for specified pin.
 */
IOReturn VoodooGPIOIntel::setInterruptTypeForPin(int pin, int type) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            struct intel_community *community;
            SInt32 hw_pin = intel_gpio_to_pin(pin, &community, nullptr);
            if (hw_pin < 0)
                return kIOReturnNoInterrupt;

            unsigned communityidx = hw_pin - community->pin_base;
            community->interruptTypes[communityidx] = type;
            intel_gpio_irq_set_type(hw_pin, type);
            return kIOReturnSuccess;
    }

    struct intel_community *community;
    SInt32 hw_pin = intel_gpio_to_pin(pin, &community, nullptr);
    if (hw_pin < 0 || !community)
        return kIOReturnNoInterrupt;

    unsigned communityidx = (unsigned)hw_pin - community->pin_base;
    if (!irq_state_lock || communityidx >= community->npins)
        return kIOReturnNoResources;
    bool configured = intel_gpio_irq_set_type(hw_pin, type);
    VoodooGPIOLog("gpio set_type_for_pin pin=%u hw_pin=%u type=0x%x ok=%u",
                  pin, (unsigned)hw_pin, type, configured ? 1u : 0u);
    if (!configured)
        return kIOReturnNoInterrupt;
    {
        IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
        if (community->interruptTypes)
            community->interruptTypes[communityidx] = (unsigned)type;
        IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
    }
    return kIOReturnSuccess;
}

void VoodooGPIOIntel::intel_gpio_irq_clear_unhandled() {
    /*
     * Linux' intel_gpio_irq() walks every padgroup of every community and
     * dispatches every pending+enabled bit. On PTL all INTC10BC communities
     * share GSI14; a pending enabled bit with no client would keep the shared
     * level line asserted forever while InterruptOccurred only looks at the
     * registered pins. Mask and acknowledge such stray bits so the shared
     * line can deassert.
     */
    for (size_t i = 0; i < ncommunities; i++) {
        intel_community *community = &communities[i];
        if (!community->regs || !community->gpps || !community->npins)
            continue;

        for (size_t g = 0; g < community->ngpps; g++) {
            const intel_padgroup *padgrp = &community->gpps[g];
            IOVirtualAddress is =
                community->regs + community->is_offset + padgrp->reg_num * 4;
            IOVirtualAddress ie =
                community->regs + community->ie_offset + padgrp->reg_num * 4;
            UInt32 pending = readl(is) & readl(ie);

            if (!pending)
                continue;

            for (unsigned bit = 0; bit < padgrp->size && bit < 32; bit++) {
                UInt32 mask = static_cast<UInt32>(BIT(bit));
                if (!(pending & mask))
                    continue;

                unsigned hw_pin = padgrp->base + bit;
                unsigned community_i = hw_pin - community->pin_base;
                bool owned = false;
                if (irq_state_lock) {
                    IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
                    owned = community_i < community->npins &&
                            community->pinInterruptActionOwners &&
                            community->pinInterruptActionOwners[community_i] != NULL;
                    IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
                }
                if (owned)
                    continue;

                writel(mask, is);
                UInt32 value = readl(ie);
                writel(value & ~mask, ie);
            }
        }
    }
}

void VoodooGPIOIntel::InterruptOccurred(void *refCon, IOService *nub, int source) {
    /* Preserve upstream behavior for platforms that do not opt into the extended IRQ path. */
    if (!extendedIrqPath) {
            for (int i = 0; i < registered_pin_list->getCount(); i++) {
                if (OSNumber* registered_pin = OSDynamicCast(OSNumber, registered_pin_list->getObject(i))) {
                    intel_gpio_pin_irq_handler(registered_pin->unsigned32BitValue());
                }
            }
            return;
    }

    if (selftestCounterLoad(&selftest_active))
        selftestCounterIncrement(&selftest_primary_entries);

    /*
     * Copy the fixed registered-pin array under the spinlock; never walk the
     * OSArray (mutated from thread context) from primary interrupt context.
     */
    unsigned hw_pins[kIntelGPIOIrqPinMax];
    unsigned count = 0;
    if (irq_state_lock) {
        IOInterruptState irq_state = IOSimpleLockLockDisableInterrupt(irq_state_lock);
        count = irq_registered_count;
        if (count > kIntelGPIOIrqPinMax)
            count = kIntelGPIOIrqPinMax;
        for (unsigned i = 0; i < count; i++)
            hw_pins[i] = irq_registered_pins[i];
        IOSimpleLockUnlockEnableInterrupt(irq_state_lock, irq_state);
    }

    for (unsigned i = 0; i < count; i++)
        intel_gpio_pin_irq_handler(hw_pins[i]);
    intel_gpio_irq_clear_unhandled();
}
