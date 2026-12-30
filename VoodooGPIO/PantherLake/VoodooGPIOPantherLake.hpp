//
//  VoodooGPIOPantherLake.hpp
//  VoodooGPIO
//
//  Panther Lake (PTL / Xe3) GPIO community 3 (GPI3) description.
//
//  Everything below is taken from this machine's own firmware, not from a
//  guessed Linux table:
//
//    DSDT.dsl  Device (GPI3)
//      _HID  = GHID()  -> INTC10BC (PCHS != PCHH branch, DSDT.dsl:12572-12587)
//      _CID  = INTC105F
//      _UID  = 0x03
//      _CRS  = GCRS(0x005B0000): Interrupt (Level, ActiveLow, Shared) +
//              QWordMemory 0x005B0000..0x005BFFFF (64 KiB)
//      _DSD  = intc-gpio-{pad-ownership 0x130, pad-configuration-lock 0x290,
//              host-software-pad-ownership 0x2C0, gpi-interrupt-status 0x300,
//              gpi-interrupt-enable 0x310}, group-count 4, group-stride 0x10
//      GPCS  = 4 groups: 15 / 28 / 28 / 14 pads, offsets 0x0800 / 0x08F0 /
//              0x0AB0 / 0x0C70
//
//  The group offsets are the cross-check that matters: 0x0800 + 15 * 0x10 =
//  0x08F0, + 28 * 0x10 = 0x0AB0, + 28 * 0x10 = 0x0C70. So a pad occupies four
//  dwords (PADCFG0/1/2 + one reserved), which is exactly what
//  PINCTRL_FEATURE_DEBOUNCE encodes in VoodooGPIOIntel::intel_get_padcfg().
//  The feature bits are therefore set explicitly instead of relying on the
//  REVID heuristic (REVID >= 0x94): if PTL ever reports an older REVID, the
//  heuristic would use an 8-byte stride and every pad access would hit the
//  wrong register.
//
//  Only community 3 is described and published as a service on purpose.
//  VoodooI2CDeviceNub's getGPIOController() takes the first VoodooGPIO service
//  it finds, and this machine has five GPIx devices with the same _HID/_CID;
//  publishing more communities would make "which one did we latch onto" depend
//  on probe order.  start() rejects every device whose _UID is not 3 (or whose
//  ACPI name is not GPI3 when _UID cannot be evaluated), but first quiesces
//  that community's GPI_IE/GPI_IS through its _DSD/_CRS so the other four
//  communities cannot hold the shared GSI14 line.
//

#include "../VoodooGPIOIntel.hpp"

#ifndef VoodooGPIOPantherLake_hpp
#define VoodooGPIOPantherLake_hpp

/* Community 3 register offsets, from the _DSD of \_SB.GPI3. */
#define PTL_PAD_OWN         0x0130
#define PTL_PADCFGLOCK      0x0290
#define PTL_HOSTSW_OWN      0x02C0
/* PADCFG0.PMODE/RXEVCFG live in the low dword of each pad; the direct-IRQ
 * routing bits are GPIROUTNMI(17) GPIROUTSMI(18) GPIROUTSCI(19)
 * GPIROUTIOXAPIC(20). */
#define PTL_PADBAR         0x00C
#define PTL_PADCFG0             0x000
#define PTL_PADCFG0_ROUTE_MASK  (0xFu << 17)

#define PTL_GPI_IS          0x0300
#define PTL_GPI_IE          0x0310

/* One pad group; mirrors struct intel_padgroup and Linux' INTEL_GPP(). */
#define PTL_GPP(r, s, e, g)         \
    {                               \
        .reg_num = (r),             \
        .base = (s),                \
        .size = ((e) - (s) + 1),    \
        .gpio_base = (g),           \
    }

#define PTL_COMMUNITY(b, s, e, g)                       \
    {                                                   \
        .barno = (b),                                   \
        .padown_offset = PTL_PAD_OWN,                   \
        .padcfglock_offset = PTL_PADCFGLOCK,            \
        .hostown_offset = PTL_HOSTSW_OWN,               \
        .is_offset = PTL_GPI_IS,                        \
        .ie_offset = PTL_GPI_IE,                        \
        .pin_base = (s),                                \
        .npins = ((e) - (s) + 1),                       \
        .features = PINCTRL_FEATURE_DEBOUNCE |          \
                    PINCTRL_FEATURE_1K_PD |             \
                    PINCTRL_FEATURE_3BIT_PAD_OWN,       \
        .gpps = (g),                                    \
        .ngpps = ARRAY_SIZE(g),                         \
    }

/*
 * 85 pads = sum of the _DSD group pad counts (15 + 28 + 28 + 14), which also
 * equals the gpiochip ngpio Linux exposes for INTC10BC:02 (85), so the ACPI
 * numbering and the hardware numbering agree and pin_base can stay 0.
 *
 * Pin names are intentionally left anonymous: nothing in this kext reads
 * pins[].name, and fabricating names from an unverified Linux table would only
 * invite wrong assumptions. Only pins[].number is used (suspend/resume).
 */
static const struct pinctrl_pin_desc ptl_pins[] = {
    PINCTRL_PIN_ANON(0),   /* CPUJTAG */
    PINCTRL_PIN_ANON(1),
    PINCTRL_PIN_ANON(2),
    PINCTRL_PIN_ANON(3),
    PINCTRL_PIN_ANON(4),
    PINCTRL_PIN_ANON(5),
    PINCTRL_PIN_ANON(6),
    PINCTRL_PIN_ANON(7),
    PINCTRL_PIN_ANON(8),
    PINCTRL_PIN_ANON(9),
    PINCTRL_PIN_ANON(10),
    PINCTRL_PIN_ANON(11),
    PINCTRL_PIN_ANON(12),
    PINCTRL_PIN_ANON(13),
    PINCTRL_PIN_ANON(14),
    PINCTRL_PIN_ANON(15),   /* GPP_H */
    PINCTRL_PIN_ANON(16),
    PINCTRL_PIN_ANON(17),
    PINCTRL_PIN_ANON(18),
    PINCTRL_PIN_ANON(19),
    PINCTRL_PIN_ANON(20),
    PINCTRL_PIN_ANON(21),
    PINCTRL_PIN_ANON(22),
    PINCTRL_PIN_ANON(23),
    PINCTRL_PIN_ANON(24),
    PINCTRL_PIN_ANON(25),
    PINCTRL_PIN_ANON(26),
    PINCTRL_PIN_ANON(27),
    PINCTRL_PIN_ANON(28),
    PINCTRL_PIN_ANON(29),
    PINCTRL_PIN_ANON(30),
    PINCTRL_PIN_ANON(31),
    PINCTRL_PIN_ANON(32),
    PINCTRL_PIN_ANON(33),
    PINCTRL_PIN_ANON(34),
    PINCTRL_PIN_ANON(35),
    PINCTRL_PIN_ANON(36),
    PINCTRL_PIN_ANON(37),
    PINCTRL_PIN_ANON(38),
    PINCTRL_PIN_ANON(39),
    PINCTRL_PIN_ANON(40),
    PINCTRL_PIN_ANON(41),
    PINCTRL_PIN_ANON(42),
    PINCTRL_PIN_ANON(43),   /* GPPASPI0 */
    PINCTRL_PIN_ANON(44),
    PINCTRL_PIN_ANON(45),
    PINCTRL_PIN_ANON(46),
    PINCTRL_PIN_ANON(47),
    PINCTRL_PIN_ANON(48),
    PINCTRL_PIN_ANON(49),
    PINCTRL_PIN_ANON(50),
    PINCTRL_PIN_ANON(51),
    PINCTRL_PIN_ANON(52),
    PINCTRL_PIN_ANON(53),
    PINCTRL_PIN_ANON(54),
    PINCTRL_PIN_ANON(55),
    PINCTRL_PIN_ANON(56),
    PINCTRL_PIN_ANON(57),
    PINCTRL_PIN_ANON(58),
    PINCTRL_PIN_ANON(59),
    PINCTRL_PIN_ANON(60),
    PINCTRL_PIN_ANON(61),
    PINCTRL_PIN_ANON(62),
    PINCTRL_PIN_ANON(63),
    PINCTRL_PIN_ANON(64),
    PINCTRL_PIN_ANON(65),
    PINCTRL_PIN_ANON(66),
    PINCTRL_PIN_ANON(67),
    PINCTRL_PIN_ANON(68),
    PINCTRL_PIN_ANON(69),
    PINCTRL_PIN_ANON(70),
    PINCTRL_PIN_ANON(71),   /* vGPIO_3 */
    PINCTRL_PIN_ANON(72),
    PINCTRL_PIN_ANON(73),
    PINCTRL_PIN_ANON(74),
    PINCTRL_PIN_ANON(75),
    PINCTRL_PIN_ANON(76),
    PINCTRL_PIN_ANON(77),
    PINCTRL_PIN_ANON(78),
    PINCTRL_PIN_ANON(79),
    PINCTRL_PIN_ANON(80),
    PINCTRL_PIN_ANON(81),
    PINCTRL_PIN_ANON(82),
    PINCTRL_PIN_ANON(83),
    PINCTRL_PIN_ANON(84),
};

/*
 * GPCS[2] (DSDT.dsl:13488-13535): {pad_count, group_offset, ...}. The
 * gpio_base column (0 / 0x0F / 0x2B / 0x47) is the running base, i.e. equal to
 * base, so ACPI pin numbers are hardware pin numbers.
 */
static struct intel_padgroup ptl_community_gpps[] = {
    PTL_GPP(0, 0, 14, 0x00),     /* CPUJTAG,  15 pads, offset 0x0800 */
    PTL_GPP(1, 15, 42, 0x0F),    /* GPP_H,    28 pads, offset 0x08F0 */
    PTL_GPP(2, 43, 70, 0x2B),    /* GPPASPI0, 28 pads, offset 0x0AB0 */
    PTL_GPP(3, 71, 84, 0x47),    /* vGPIO_3,  14 pads, offset 0x0C70 */
};

static struct intel_community ptl_communities[] = {
    PTL_COMMUNITY(0, 0, 84, ptl_community_gpps),
};

class VoodooGPIOPantherLake : public VoodooGPIOIntel {
    OSDeclareDefaultStructors(VoodooGPIOPantherLake);

protected:
    bool prepareInterruptHardware() override;
    void quiesceNonTouchpadCommunity(IOACPIPlatformDevice *acpi, UInt32 uid);

public:
    bool start(IOService *provider) override;
};

#endif /* VoodooGPIOPantherLake_hpp */
