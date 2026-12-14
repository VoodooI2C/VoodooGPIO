//
//  VoodooGPIOMeteorPointS.hpp
//  VoodooGPIO
//
//  Intel Meteor Point PCH-S GPIO controller (ACPI INTC1084).
//
//  Pin, pad group and community data follow Linux
//  drivers/pinctrl/intel/pinctrl-meteorpoint.c (mtps_*).
//
//  The tested ACPI device is \_SB.PGPI, whose _CRS exposes the five
//  communities in Linux BAR order (0x6E0000, 0x6D0000, 0x6B0000, 0x6A0000,
//  0x690000) plus a single shared interrupt. The pad group sizes recorded in
//  PGPI.GPCS (25/14/18/31, 15/12/22, 9/24/20/4/8/31, 8/23/14/24, 21/16) and
//  the per-group PAD_OWN / HOSTSW_OWN / PADCFGLOCK offsets match the Linux
//  tables exactly, so the tables are used as-is.
//

#ifndef VoodooGPIOMeteorPointS_hpp
#define VoodooGPIOMeteorPointS_hpp

#include "../VoodooGPIOIntel.hpp"

#define MTP_PAD_OWN        0x0b0
#define MTP_PADCFGLOCK     0x110
#define MTP_HOSTSW_OWN     0x150

// Host GPIO interrupts use GPI_IS/IE. The ACPI GPE pair is at 0x240/0x260.
#define MTP_GPI_IS         0x200
#define MTP_GPI_IE         0x220

#define MTP_GPP(r, s, e, g)         \
    {                               \
        .reg_num = (r),             \
        .base = (s),                \
        .size = ((e) - (s) + 1),    \
        .gpio_base = (g),           \
    }

#define MTP_COMMUNITY(b, s, e, g)               \
    {                                           \
        .barno = (b),                           \
        .padown_offset = MTP_PAD_OWN,           \
        .padcfglock_offset = MTP_PADCFGLOCK,    \
        .hostown_offset = MTP_HOSTSW_OWN,       \
        .is_offset = MTP_GPI_IS,                \
        .ie_offset = MTP_GPI_IE,                \
        .pin_base = (s),                        \
        .npins = ((e) - (s) + 1),               \
        .features = PINCTRL_FEATURE_DEBOUNCE | PINCTRL_FEATURE_1K_PD, \
        .expected_padbar = 0x600,               \
        .gpps = (g),                            \
        .ngpps = ARRAY_SIZE(g),                 \
    }

static struct intel_padgroup mtps_community0_gpps[] = {
    MTP_GPP(0, 0, 24, 0),
    MTP_GPP(1, 25, 38, 32),
    MTP_GPP(2, 39, 56, 64),
    MTP_GPP(3, 57, 87, 96),
};

static struct intel_padgroup mtps_community1_gpps[] = {
    MTP_GPP(0, 88, 102, 128),
    MTP_GPP(1, 103, 114, 160),
    MTP_GPP(2, 115, 136, 192),
};

static struct intel_padgroup mtps_community3_gpps[] = {
    MTP_GPP(0, 137, 145, 224),
    MTP_GPP(1, 146, 169, 256),
    MTP_GPP(2, 170, 189, 288),
    MTP_GPP(3, 190, 193, 320),
    MTP_GPP(4, 194, 201, 352),
    MTP_GPP(5, 202, 232, 384),
};

static struct intel_padgroup mtps_community4_gpps[] = {
    MTP_GPP(0, 233, 240, 416),
    MTP_GPP(1, 241, 263, 448),
    MTP_GPP(2, 264, 277, 480),
    MTP_GPP(3, 278, 301, 512),
};

static struct intel_padgroup mtps_community5_gpps[] = {
    MTP_GPP(0, 302, 322, 544),
    MTP_GPP(1, 323, 338, 576),
};

static struct intel_community mtps_communities[] = {
    MTP_COMMUNITY(0, 0, 87, mtps_community0_gpps),
    MTP_COMMUNITY(1, 88, 136, mtps_community1_gpps),
    MTP_COMMUNITY(2, 137, 232, mtps_community3_gpps),
    MTP_COMMUNITY(3, 233, 301, mtps_community4_gpps),
    MTP_COMMUNITY(4, 302, 338, mtps_community5_gpps),
};

class VoodooGPIOMeteorPointS : public VoodooGPIOIntel {
    OSDeclareDefaultStructors(VoodooGPIOMeteorPointS);

    pinctrl_pin_desc mtps_pins[339] {};
    bool start(IOService *provider) override;
};

#endif /* VoodooGPIOMeteorPointS_hpp */
