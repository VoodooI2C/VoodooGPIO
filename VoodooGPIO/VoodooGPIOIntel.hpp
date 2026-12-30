//
//  VoodooGPIOIntel.hpp
//  VoodooGPIO
//
//  Created by Visual on 5/3/23.
//  Copyright © 2017 CoolStar. All rights reserved.
//  Copyright © 2023 Visual/Noot Inc/ChefKiss Inc. All rights reserved.
//

#ifndef VoodooGPIOIntel_h
#define VoodooGPIOIntel_h
#include "VoodooGPIO.hpp"

#include <os/log.h>

class IOTimerEventSource;

/*
 * Unified-logging handle for the GPIO driver.  Messages are default-level so
 * the Unified Logging system keeps them in memory and on disk across reboots;
 * os_log_create() must only be called from a safe (non-interrupt) context.
 * Primary interrupt handlers stay silent here: os_log() drops the unified
 * stream when interrupts/preemption are disabled.
 */
extern os_log_t gVoodooGPIOLog;
void VoodooGPIOLogInit(void);

#define VoodooGPIOLog(fmt, ...) \
    do { \
        if (gVoodooGPIOLog) \
            os_log(gVoodooGPIOLog, fmt, ##__VA_ARGS__); \
    } while (0)

/**
 * struct intel_pingroup - Description about group of pins
 * @name: Name of the groups
 * @pins: All pins in this group
 * @npins: Number of pins in this groups
 * @mode: Native mode in which the group is muxed out @pins. Used if @modes
 *        is %NULL.
 * @modes: If not %NULL this will hold mode for each pin in @pins
 */
struct intel_pingroup {
    char *name;
    unsigned *pins;
    size_t npins;
    unsigned short mode;
    unsigned *modes;
};

/**
 * struct intel_function - Description about a function
 * @name: Name of the function
 * @groups: An array of groups for this function
 * @ngroups: Number of groups in @groups
 */
struct intel_function {
    char *name;
    char * const *groups;
    size_t ngroups;
};

/**
 * struct intel_padgroup - Hardware pad group information
 * @reg_num: GPI_IS register number
 * @base: Starting pin of this group
 * @size: Size of this group (maximum is 32).
 * @gpio_base: Starting GPIO base of this group (%0 if matches with @base,
 *             and %-1 if no GPIO mapping should be created)
 * @padown_num: PAD_OWN register number (assigned by the core driver)
 *
 * If pad groups of a community are not the same size, use this structure
 * to specify them.
 */
struct intel_padgroup {
    UInt32 reg_num;
    UInt32 base;
    UInt32 size;
    SInt32 gpio_base;
    UInt32 padown_num;
};

/**
 * struct intel_community - Intel pin community description
 * @barno: MMIO BAR number where registers for this community reside
 * @padown_offset: Register offset of PAD_OWN register from @regs. If %0
 *                 then there is no support for owner.
 * @padcfglock_offset: Register offset of PADCFGLOCK from @regs. If %0 then
 *                     locking is not supported.
 * @hostown_offset: Register offset of HOSTSW_OWN from @regs. If %0 then it
 *                  is assumed that the host owns the pin (rather than
 *                  ACPI).
 * @is_offset: Register offset of GPI_IS from @regs (%0 defaults to 0x100).
 * @ie_offset: Register offset of GPI_IE from @regs.
 * @pin_base: Starting pin of pins in this community
 * @gpp_size: Maximum number of pads in each group, such as PADCFGLOCK,
 *            HOSTSW_OWN,  GPI_IS, GPI_IE, etc. Used when @gpps is %NULL.
 * @gpp_num_padown_regs: Number of pad registers each pad group consumes at
 *             minimum. Use %0 if the number of registers can be
 *             determined by the size of the group.
 * @npins: Number of pins in this community
 * @features: Additional features supported by the hardware
 * @gpps: Pad groups if the controller has variable size pad groups
 * @ngpps: Number of pad groups in this community
 * @regs: Community specific common registers (reserved for core driver)
 * @pad_regs: Community specific pad registers (reserved for core driver)
 *
 * Most Intel GPIO host controllers this driver supports each pad group is
 * of equal size (except the last one). In that case the driver can just
 * fill in @gpp_size field and let the core driver to handle the rest. If
 * the controller has pad groups of variable size the client driver can
 * pass custom @gpps and @ngpps instead.
 */
struct intel_community {
    unsigned barno;
    unsigned padown_offset;
    unsigned padcfglock_offset;
    unsigned hostown_offset;
    unsigned is_offset;
    unsigned ie_offset;
    unsigned pin_base;
    unsigned gpp_size;
    unsigned gpp_num_padown_regs;
    size_t npins;
    unsigned features;
    struct intel_padgroup *gpps;
    size_t ngpps;
    bool gpps_alloc;
    /* Original table restored by stop() when gpps points at an allocated copy. */
    struct intel_padgroup *gpps_source;
    size_t ngpps_source;
    /* Reserved for the core driver */
    IOMemoryMap *mmap;
    IOVirtualAddress regs;
    IOVirtualAddress pad_regs;

    unsigned *interruptTypes;
    OSObject **pinInterruptActionOwners;
    IOInterruptAction *pinInterruptAction;
    void **pinInterruptRefcons;
    UInt8 *pinInterruptEnabled;
    UInt32 *pinInterruptStormCounts;
    AbsoluteTime *pinInterruptStormStarts;
};

struct intel_pad_context {
    uint32_t padcfg0;
    uint32_t padcfg1;
    uint32_t padcfg2;
};

struct intel_community_context {
    uint32_t *intmask;
    uint32_t *hostown;
};

struct intel_pinctrl_context {
    struct intel_pad_context *pads;
    struct intel_community_context *communities;
};

/* Additional features supported by the hardware */
#define PINCTRL_FEATURE_DEBOUNCE    1
#define PINCTRL_FEATURE_1K_PD       2
#define PINCTRL_FEATURE_3BIT_PAD_OWN 4

/**
 * PIN_GROUP - Declare a pin group
 * @n: Name of the group
 * @p: An array of pins this group consists
 * @m: Mode which the pins are put when this group is active. Can be either
 *     a single integer or an array of integers in which case mode is per
 *     pin.
 */
#define PIN_GROUP(n, p, m)                          \
{                                                   \
    .name = (n),                                    \
    .pins = (p),                                    \
    .npins = ARRAY_SIZE((p)),                       \
    .mode = __builtin_choose_expr(                  \
            __builtin_constant_p((m)), (m), 0),     \
    .modes = __builtin_choose_expr(                 \
            __builtin_constant_p((m)), NULL, (m)),  \
}

#define FUNCTION(n, g)          \
{                               \
    .name = (n),                \
    .groups = (g),              \
    .ngroups = ARRAY_SIZE((g)), \
}

class VoodooGPIOIntel : public VoodooGPIO {
    OSDeclareDefaultStructors(VoodooGPIOIntel);

protected:
    struct intel_pingroup *groups;
    size_t ngroups;
    struct intel_function *functions;
    size_t nfunctions;
    struct intel_community *communities;
    size_t ncommunities;

    /*
     * Optional platform hook run after all communities are mapped and their
     * padgroups are prepared, but before interrupts are masked/cleared and
     * before the service is published. Subclasses can use it to quiesce
     * firmware-configured routes without racing client probe/registration.
     */
    virtual bool prepareInterruptHardware();

    /* Return the @index-th memory range found in a device's _CRS buffer. */
    static bool intel_crs_memory_range(IOACPIPlatformDevice *acpi, unsigned int index,
                                       UInt64 *base, UInt64 *size);

    /*
     * Manual software interrupt self-test for bring-up diagnostics. It is
     * registered on PTL but does NOT arm or fire automatically; the system
     * boot must not be destabilized by a diagnostic. Runtime control is via
     * sysctl kern.voodoo_gpio_selftest (read stage; write 0 stop, write N>0
     * arm after max(N,1000) ms). Arming registers a dummy level-triggered
     * IOInterruptEventSource on @pin, injects a synthetic pending bit, and
     * triggers the registered parent IRQ path. Results are published as
     * ptl-gpio-selftest-* properties on the provider.
     */
    void startInterruptSelfTest(int pin);

public:
    void triggerInterruptSelfTest(unsigned delay_ms);
    UInt32 interruptSelfTestStage() const { return selftest_stage; }

protected:
    /* Opt-in for the new PTL IRQ path. Existing platforms keep the upstream path. */
    bool extendedIrqPath = false;

 private:
    struct intel_pinctrl_context context;
    UInt32 nInactiveCommunities;
    IOSimpleLock *storm_lock = nullptr;
    IOSimpleLock *irq_state_lock = nullptr;
    IOLock *irq_setup_lock = nullptr;
    bool parent_irq_enabled = false;
    bool command_gate_attached = false;

    /*
     * IRQ-context-safe copy of the registered hardware pins. registered_pin_list
     * (OSArray) is only mutated from thread context under irq_setup_lock; this
     * fixed-size array is the only pin table the primary interrupt handler
     * reads, under irq_state_lock.
     */
    static const unsigned kIntelGPIOIrqPinMax = 64;
    unsigned irq_registered_pins[kIntelGPIOIrqPinMax] = {};
    unsigned irq_registered_count = 0;

    IOTimerEventSource *selftest_timer = nullptr;
    IOInterruptEventSource *selftest_irq = nullptr;
    unsigned selftest_pin = 0;
    volatile UInt32 selftest_active = 0;
    volatile UInt32 selftest_pending = 0;
    volatile UInt32 selftest_primary_entries = 0;
    volatile UInt32 selftest_dispatch_count = 0;
    volatile UInt32 selftest_action_count = 0;
    volatile UInt32 selftest_enable_count = 0;
    volatile UInt32 selftest_stage = 0;
    UInt32 selftest_before_entries = 0;
    UInt32 selftest_cause_ret = (UInt32)kIOReturnSuccess;
    UInt32 selftest_fallback = 0;

    void selftestTimerAction(OSObject *owner, IOTimerEventSource *sender);
    void selftestInterruptAction(OSObject *owner, IOInterruptEventSource *sender, int count);
    void selftestSetProperty(const char *key, unsigned long long value, unsigned int width = 32);
    void selftestSetString(const char *key, const char *value);
    void armInterruptSelfTest(unsigned delay);
    void stopInterruptSelfTest();
    IOReturn triggerInterruptSelfTestGated(OSObject *owner, void *arg0, void *arg1,
                                           void *arg2, void *arg3);
    IOReturn stopInterruptSelfTestGated(OSObject *owner, void *arg0, void *arg1,
                                        void *arg2, void *arg3);
    void unregisterInterruptSelfTest();

    struct intel_community *intel_get_community(unsigned pin);
    struct intel_padgroup *intel_community_get_padgroup(struct intel_community *community, unsigned pin);
    IOVirtualAddress intel_get_padcfg(unsigned pin, unsigned reg);

    bool intel_pad_owned_by_host(unsigned pin);
    bool intel_pad_acpi_mode(unsigned pin);
    int intel_pad_locked(unsigned pin);
    bool intel_pad_is_unlocked(unsigned int pin);

    SInt32 intel_gpio_to_pin(UInt32 offset,
                             struct intel_community **community,
                             struct intel_padgroup **padgrp);
    void intel_gpio_irq_mask_unmask_locked(unsigned pin, bool mask);
    void intel_gpio_irq_mask_unmask(unsigned pin, bool mask);
    bool intel_gpio_irq_set_type(unsigned pin, unsigned type);

    bool intel_pinctrl_add_padgroups(intel_community *community);

    /*
     * Map the MMIO window of community @index.
     *
     * Default path is the provider's device memory (unchanged). Platforms whose
     * _CRS uses a QWordMemory descriptor are not materialised as device memory
     * by the ACPI platform expert (observed on Panther Lake: a _CRS of
     * Interrupt + QWordMemory yields getDeviceMemoryCount() == 0), so this
     * method also knows how to map the physical range described by _CRS.
     */
    virtual IOMemoryMap *mapCommunityMemory(IOService *provider, unsigned int index);

    bool intel_pinctrl_should_save(unsigned pin);
    bool intel_pinctrl_pm_init();
    void intel_pinctrl_pm_release();
    void intel_pinctrl_suspend();
    void intel_gpio_irq_init();
    UInt32 intel_gpio_is_requested(int base, unsigned int size);
    UInt32 intel_gpio_update_pad_mode(IOVirtualAddress hostown, UInt32 mask, UInt32 value);
    void intel_pinctrl_resume();

    void intel_gpio_pin_irq_handler(unsigned hw_pin);
    void intel_gpio_irq_clear_unhandled();

    void InterruptOccurred(void *refCon, IOService *nub, int source);

 public:
    IOReturn getInterruptType(int pin, int *interruptType) override;
    IOReturn registerInterrupt(int pin, OSObject *target, IOInterruptAction handler, void *refcon) override;
    IOReturn unregisterInterrupt(int pin) override;

    IOReturn enableInterrupt(int pin) override;
    IOReturn disableInterrupt(int pin) override;

    IOReturn setInterruptTypeForPin(int pin, int type) override;

    bool init(OSDictionary* properties) override;

    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    IOReturn setPowerState(unsigned long powerState, IOService *whatDevice) override;
};

#endif /* VoodooGPIOIntel_h */
