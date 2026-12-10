/*
 * usb.c - Open-source Synopsys DWC2 OTG (0xE2200000) + Infineon PHY (0xE4800000)
 *         USB 2.0 Device Driver for PMB8815 / XMM2150 (GT-S5222)
 *
 * Supports:
 *  - Warm handover from Boot ROM USB session (058b:0041, EP 0x02 OUT / EP 0x83 IN)
 *  - Cold PHY + DWC2 reset & full EP0 enumeration (Device/Config/CDC-ACM/Strings)
 *  - Direct DMA Bulk IN/OUT transfers with write-buffer drain & ZLP handling
 */

#include "usb.h"
#include "board.h"

/* DWC2 Global Registers (0xE2200000) */
#define DWC2_GOTGCTL        (DWC2_BASE + 0x000U)
#define DWC2_GAHBCFG        (DWC2_BASE + 0x008U)
#define DWC2_GUSBCFG        (DWC2_BASE + 0x00CU)
#define DWC2_GRSTCTL        (DWC2_BASE + 0x010U)
#define DWC2_GINTSTS        (DWC2_BASE + 0x014U)
#define DWC2_GINTMSK        (DWC2_BASE + 0x018U)
#define DWC2_GRXFSIZ        (DWC2_BASE + 0x024U)
#define DWC2_GNPTXFSIZ      (DWC2_BASE + 0x028U)
#define DWC2_GSNPSID        (DWC2_BASE + 0x040U)
#define DWC2_GHWCFG1        (DWC2_BASE + 0x044U)
#define DWC2_DIEPTXF(n)     (DWC2_BASE + 0x104U + ((uint32_t)(n) - 1U) * 4U)

/* DWC2 Device Registers (0xE2200800) */
#define DWC2_DCFG           (DWC2_BASE + 0x800U)
#define DWC2_DCTL           (DWC2_BASE + 0x804U)
#define DWC2_DSTS           (DWC2_BASE + 0x808U)
#define DWC2_DIEPMSK        (DWC2_BASE + 0x810U)
#define DWC2_DOEPMSK        (DWC2_BASE + 0x814U)
#define DWC2_DAINT          (DWC2_BASE + 0x818U)
#define DWC2_DAINTMSK       (DWC2_BASE + 0x81CU)

/* DWC2 Endpoint Registers (0xE2200900 IN / 0xE2200B00 OUT) */
#define DWC2_DIEPCTL(n)     (DWC2_BASE + 0x900U + (uint32_t)(n) * 0x20U)
#define DWC2_DIEPINT(n)     (DWC2_BASE + 0x908U + (uint32_t)(n) * 0x20U)
#define DWC2_DIEPTSIZ(n)    (DWC2_BASE + 0x910U + (uint32_t)(n) * 0x20U)
#define DWC2_DIEPDMA(n)     (DWC2_BASE + 0x914U + (uint32_t)(n) * 0x20U)

#define DWC2_DOEPCTL(n)     (DWC2_BASE + 0xB00U + (uint32_t)(n) * 0x20U)
#define DWC2_DOEPINT(n)     (DWC2_BASE + 0xB08U + (uint32_t)(n) * 0x20U)
#define DWC2_DOEPTSIZ(n)    (DWC2_BASE + 0xB10U + (uint32_t)(n) * 0x20U)
#define DWC2_DOEPDMA(n)     (DWC2_BASE + 0xB14U + (uint32_t)(n) * 0x20U)

/* Bit definitions */
#define GAHBCFG_GLBLINTR    (1U << 0)
#define GAHBCFG_DMAEN       (1U << 5)

#define GRSTCTL_CSFTRST     (1U << 0)
#define GRSTCTL_RXFFLSH     (1U << 4)
#define GRSTCTL_TXFFLSH     (1U << 5)
#define GRSTCTL_AHBIDLE     (1U << 31)

#define GINTSTS_USBRST      (1U << 12)
#define GINTSTS_ENUMDONE    (1U << 13)
#define GINTSTS_IEPINT      (1U << 18)
#define GINTSTS_OEPINT      (1U << 19)

#define DCTL_SFTDISCON      (1U << 1)
#define DCFG_DEVADDR_MASK   (0x7FU << 4)

#define DEPCTL_USBAEP       (1U << 15)
#define DEPCTL_STALL        (1U << 21)
#define DEPCTL_TXFNUM_SHIFT 22U
#define DEPCTL_CNAK         (1U << 26)
#define DEPCTL_SNAK         (1U << 27)
#define DEPCTL_SETD0PID     (1U << 28)
#define DEPCTL_EPDIS        (1U << 30)
#define DEPCTL_EPENA        (1U << 31)

#define EP_TYPE_BULK        (2U << 18)

#define DIEPINT_XFERCOMPL   (1U << 0)
#define DEPINT_EPDISBLD     (1U << 1)
#define DIEPINT_TIMEOUT     (1U << 3)
#define DOEPINT_XFERCOMPL   (1U << 0)
#define DOEPINT_SETUP       (1U << 3)

#define BULK_OUT_EP         2U
#define BULK_IN_EP          3U

#define USB_DMA_CHUNK_MAX   32768U
#define USB_SRAM_DMA_MAX    2048U
#define USB_POLL_TIMEOUT    40000000U

/* Dedicated 4-byte aligned DMA bounce buffers in SYSRAM (above stack) */
#define SRAM_TX_DMA_BUF     ((uint8_t *)0x0008E600U)
#define SRAM_RX_DMA_BUF     ((uint8_t *)0x0008EE00U)
#define EP0_SETUP_BUF       ((uint8_t *)0x0008F600U)
#define EP0_DATA_BUF        ((uint8_t *)0x0008F640U)

static uint32_t g_bulk_mps = 64U;
static uint32_t g_bulk_mps_shift = 6U;
static volatile uint32_t g_configured = 0U;

/* Standard USB descriptors for 058b:0041 (Infineon CDC/Bulk) */
static const uint8_t s_dev_desc[18] = {
    18, 0x01, 0x00, 0x02,       /* bLength, DEVICE, USB 2.00 */
    0x02, 0x00, 0x00, 64,       /* Class CDC (0x02), Sub 0, Proto 0, MPS0 64 */
    0x8B, 0x05, 0x41, 0x00,     /* idVendor 0x058B, idProduct 0x0041 */
    0x00, 0x01, 1, 2, 0, 1      /* bcdDevice 1.00, iMfg=1, iProd=2, iSer=0, NumCfg=1 */
};

static const uint8_t s_cfg_desc[67] = {
    /* Configuration Descriptor */
    9, 0x02, 67, 0x00, 2, 1, 0, 0xC0, 50,
    /* Interface 0: CDC Control */
    9, 0x04, 0, 0, 1, 0x02, 0x02, 0x01, 0,
    /* CDC Header */
    5, 0x24, 0x00, 0x10, 0x01,
    /* CDC Call Management */
    5, 0x24, 0x01, 0x03, 1,
    /* CDC ACM */
    4, 0x24, 0x02, 0x02,
    /* CDC Union */
    5, 0x24, 0x06, 0, 1,
    /* EP 1 IN (Interrupt, dummy for CDC) */
    7, 0x05, 0x81, 0x03, 16, 0, 16,
    /* Interface 1: CDC Data */
    9, 0x04, 1, 0, 2, 0x0A, 0x00, 0x00, 0,
    /* EP 2 OUT (Bulk) */
    7, 0x05, 0x02, 0x02, 64, 0, 0,
    /* EP 3 IN (Bulk) */
    7, 0x05, 0x83, 0x02, 64, 0, 0
};

static const uint8_t s_str0_desc[4] = { 4, 0x03, 0x09, 0x04 };
static const uint8_t s_str1_desc[18] = {
    18, 0x03, 'I',0, 'n',0, 'f',0, 'i',0, 'n',0, 'e',0, 'o',0, 'n',0
};
static const uint8_t s_str2_desc[22] = {
    22, 0x03, 'X',0, 'M',0, 'M',0, '2',0, '1',0, '5',0, '0',0, 'U',0, 'S',0, 'B',0
};
static uint8_t s_cdc_line_coding[7] = { 0x00, 0xC2, 0x01, 0x00, 0, 0, 8 }; /* 115200 8N1 */

static void safe_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uint32_t)dst | (uint32_t)src) & 3U) == 0U) {
        uint32_t *d32 = (uint32_t *)dst;
        const uint32_t *s32 = (const uint32_t *)src;
        uint32_t words = n >> 2;
        for (uint32_t i = 0U; i < words; i++) {
            d32[i] = s32[i];
        }
        for (uint32_t i = words << 2; i < n; i++) {
            d[i] = s[i];
        }
    } else {
        for (uint32_t i = 0U; i < n; i++) {
            d[i] = s[i];
        }
    }
}

static void dwc2_flush_rx_fifo(void) {
    wr32(DWC2_GRSTCTL, rd32(DWC2_GRSTCTL) | GRSTCTL_RXFFLSH);
    uint32_t n = 1000000U;
    while ((rd32(DWC2_GRSTCTL) & GRSTCTL_RXFFLSH) != 0U && --n != 0U) {}
}

static void dwc2_flush_tx_fifo(uint32_t fifo_num) {
    uint32_t r = rd32(DWC2_GRSTCTL);
    r = (r & ~(0x1FU << 6)) | ((fifo_num & 0x1FU) << 6) | GRSTCTL_TXFFLSH;
    wr32(DWC2_GRSTCTL, r);
    uint32_t n = 1000000U;
    while ((rd32(DWC2_GRSTCTL) & GRSTCTL_TXFFLSH) != 0U && --n != 0U) {}
}

static void dwc2_configure_fifos(void) {
    uint32_t enumspd = (rd32(DWC2_DSTS) & 7U) >> 1;
    uint32_t rx_sz = (enumspd == 0U) ? 0x125U : 0x45U;
    uint32_t tx_sz = (enumspd == 0U) ? 0x100U : 0x10U;

    wr32(DWC2_GRXFSIZ, rx_sz);
    wr32(DWC2_GNPTXFSIZ, (tx_sz << 16) | rx_sz);

    uint32_t addr = rx_sz + tx_sz;
    for (uint32_t i = 1U; i <= 4U; i++) {
        wr32(DWC2_DIEPTXF(i), (tx_sz << 16) | addr);
        addr += tx_sz;
    }

    dwc2_flush_rx_fifo();
    dwc2_flush_tx_fifo(0x10U);

    g_bulk_mps = (enumspd == 0U) ? 512U : 64U;
    g_bulk_mps_shift = (enumspd == 0U) ? 9U : 6U;
}

static void dwc2_enable_bulk_eps(int reset_pid) {
    uint32_t mps = g_bulk_mps & 0x7FFU;

    uint32_t out_ctl = rd32(DWC2_DOEPCTL(BULK_OUT_EP));
    out_ctl = (out_ctl & ~0x7FFU) | mps | DEPCTL_USBAEP | EP_TYPE_BULK | DEPCTL_CNAK;
    if (reset_pid) {
        out_ctl |= DEPCTL_SETD0PID;
    }
    wr32(DWC2_DOEPCTL(BULK_OUT_EP), out_ctl);

    uint32_t in_ctl = rd32(DWC2_DIEPCTL(BULK_IN_EP));
    in_ctl = (in_ctl & ~(0x7FFU | (0xFU << DEPCTL_TXFNUM_SHIFT))) |
             mps | DEPCTL_USBAEP | EP_TYPE_BULK | (BULK_IN_EP << DEPCTL_TXFNUM_SHIFT) | DEPCTL_CNAK;
    if (reset_pid) {
        in_ctl |= DEPCTL_SETD0PID;
    }
    wr32(DWC2_DIEPCTL(BULK_IN_EP), in_ctl);
}

static void ep0_arm_setup(void) {
    wr32(DWC2_DOEPTSIZ(0U), (1U << 29) | (1U << 19) | 8U);
    wr32(DWC2_DOEPDMA(0U), (uint32_t)EP0_SETUP_BUF);
    cp15_drain_write_buffer();
    uint32_t ctl = rd32(DWC2_DOEPCTL(0U)) & ~(DEPCTL_STALL | DEPCTL_SNAK | 0x3U);
    wr32(DWC2_DOEPCTL(0U), ctl | DEPCTL_EPENA | DEPCTL_CNAK);
}

static void ep0_status_out(void) {
    wr32(DWC2_DOEPINT(0U), 0xFFFFFFFFU);
    wr32(DWC2_DOEPTSIZ(0U), (1U << 19) | 0U);
    wr32(DWC2_DOEPDMA(0U), (uint32_t)EP0_DATA_BUF);
    cp15_drain_write_buffer();
    uint32_t ctl = rd32(DWC2_DOEPCTL(0U)) & ~(DEPCTL_STALL | DEPCTL_SNAK | 0x3U);
    wr32(DWC2_DOEPCTL(0U), ctl | DEPCTL_EPENA | DEPCTL_CNAK);

    volatile uint32_t t = 5000000U;
    while (((rd32(DWC2_DOEPINT(0U)) & DOEPINT_XFERCOMPL) == 0U) && --t) {}
    wr32(DWC2_DOEPINT(0U), 0xFFFFFFFFU);
}

/* Arm EP0 OUT for one DATA stage of up to len bytes and wait for it.
 * Returns the number of bytes actually received (DOEPTSIZ holds the
 * remaining transfer size after completion). */
static uint32_t ep0_recv_data(uint8_t *dst, uint32_t len) {
    wr32(DWC2_DOEPINT(0U), 0xFFFFFFFFU);
    wr32(DWC2_DOEPTSIZ(0U), (1U << 19) | (len & 0x7FFFFU));
    wr32(DWC2_DOEPDMA(0U), (uint32_t)(uintptr_t)dst);
    cp15_drain_write_buffer();
    uint32_t ctl = rd32(DWC2_DOEPCTL(0U)) & ~(DEPCTL_STALL | DEPCTL_SNAK | 0x3U);
    wr32(DWC2_DOEPCTL(0U), ctl | DEPCTL_EPENA | DEPCTL_CNAK);

    volatile uint32_t t = 5000000U;
    while (((rd32(DWC2_DOEPINT(0U)) & DOEPINT_XFERCOMPL) == 0U) && --t) {}
    wr32(DWC2_DOEPINT(0U), 0xFFFFFFFFU);
    if (t == 0U) {
        return 0U;
    }
    uint32_t remaining = rd32(DWC2_DOEPTSIZ(0U)) & 0x7FFFFU;
    return (remaining <= len) ? (len - remaining) : 0U;
}

static void ep0_send_data(const void *buf, uint32_t len) {
    if (len > 0U && buf != EP0_DATA_BUF) {
        safe_memcpy(EP0_DATA_BUF, buf, len);
    }
    uint32_t pktcnt = (len == 0U) ? 1U : ((len + 63U) / 64U);
    wr32(DWC2_DIEPINT(0U), 0xFFFFFFFFU);
    wr32(DWC2_DIEPTSIZ(0U), (pktcnt << 19) | (len & 0x7FFFFU));
    wr32(DWC2_DIEPDMA(0U), (uint32_t)EP0_DATA_BUF);
    cp15_drain_write_buffer();
    uint32_t ctl = rd32(DWC2_DIEPCTL(0U)) & ~(DEPCTL_STALL | DEPCTL_SNAK | DEPCTL_EPDIS | 0x3U);
    wr32(DWC2_DIEPCTL(0U), ctl | DEPCTL_EPENA | DEPCTL_CNAK);

    volatile uint32_t t = 5000000U;
    while (((rd32(DWC2_DIEPINT(0U)) & DIEPINT_XFERCOMPL) == 0U) && --t) {}
    wr32(DWC2_DIEPINT(0U), 0xFFFFFFFFU);
}

static void ep0_handle_setup(void) {
    volatile const uint8_t *s = (volatile const uint8_t *)EP0_SETUP_BUF;
    uint8_t bmReq = s[0];
    uint8_t bReq  = s[1];
    uint16_t wVal = (uint16_t)s[2] | ((uint16_t)s[3] << 8);
    uint16_t wIdx = (uint16_t)s[4] | ((uint16_t)s[5] << 8);
    uint16_t wLen = (uint16_t)s[6] | ((uint16_t)s[7] << 8);

    if ((bmReq & 0x60U) == 0x00U) {
        if (bReq == 0x05U) { /* SET_ADDRESS */
            wr32(DWC2_DCFG, (rd32(DWC2_DCFG) & ~DCFG_DEVADDR_MASK) | (((uint32_t)wVal & 0x7FU) << 4));
            ep0_send_data(0, 0U);
        } else if (bReq == 0x09U) { /* SET_CONFIGURATION */
            dwc2_configure_fifos();
            dwc2_enable_bulk_eps(1);
            g_configured = (wVal != 0U) ? 1U : 0U;
            ep0_send_data(0, 0U);
        } else if (bReq == 0x06U) { /* GET_DESCRIPTOR */
            uint8_t dtype = (uint8_t)(wVal >> 8);
            uint8_t didx  = (uint8_t)(wVal & 0xFFU);
            const uint8_t *ptr = 0;
            uint32_t dlen = 0U;
            if (dtype == 1U) {
                ptr = s_dev_desc; dlen = sizeof(s_dev_desc);
            } else if (dtype == 2U) {
                ptr = s_cfg_desc; dlen = sizeof(s_cfg_desc);
            } else if (dtype == 3U) {
                if (didx == 0U) { ptr = s_str0_desc; dlen = sizeof(s_str0_desc); }
                else if (didx == 1U) { ptr = s_str1_desc; dlen = sizeof(s_str1_desc); }
                else { ptr = s_str2_desc; dlen = sizeof(s_str2_desc); }
            }
            if (ptr != 0) {
                if (dlen > wLen) dlen = wLen;
                ep0_send_data(ptr, dlen);
                ep0_status_out();
            } else {
                wr32(DWC2_DIEPCTL(0U), rd32(DWC2_DIEPCTL(0U)) | DEPCTL_STALL);
            }
        } else if (bReq == 0x00U) { /* GET_STATUS */
            EP0_DATA_BUF[0] = 0U;
            EP0_DATA_BUF[1] = 0U;
            ep0_send_data(EP0_DATA_BUF, (wLen < 2U) ? wLen : 2U);
            ep0_status_out();
        } else if (bReq == 0x01U) { /* CLEAR_FEATURE */
            /* EP0 halt state is cleared by ep0_arm_setup() below and the
             * device has no per-feature state to clear, so this is a
             * harmless no-op the host may legitimately send mid-enumeration. */
            ep0_send_data(0, 0U);
        } else if (bReq == 0x0AU) { /* GET_INTERFACE */
            EP0_DATA_BUF[0] = 0U; /* the only altsetting on every interface */
            ep0_send_data(EP0_DATA_BUF, (wLen < 1U) ? wLen : 1U);
            ep0_status_out();
        } else if (bReq == 0x0BU) { /* SET_INTERFACE */
            if (wVal == 0U && wIdx <= 1U) {
                ep0_send_data(0, 0U);
            } else {
                wr32(DWC2_DIEPCTL(0U), rd32(DWC2_DIEPCTL(0U)) | DEPCTL_STALL);
            }
        } else {
            /* Unsupported standard request: STALL is the spec-correct
             * answer (a ZLP here makes strict hosts hang or misdetect). */
            wr32(DWC2_DIEPCTL(0U), rd32(DWC2_DIEPCTL(0U)) | DEPCTL_STALL);
        }
    } else if ((bmReq & 0x60U) == 0x20U) { /* CDC class requests */
        if (bReq == 0x21U) { /* GET_LINE_CODING */
            ep0_send_data(s_cdc_line_coding, (wLen < 7U) ? wLen : 7U);
            ep0_status_out();
        } else if (bReq == 0x20U) { /* SET_LINE_CODING: 7-byte DATA OUT stage */
            uint32_t got = ep0_recv_data(EP0_DATA_BUF, sizeof(s_cdc_line_coding));
            if (got > sizeof(s_cdc_line_coding)) {
                got = sizeof(s_cdc_line_coding);
            }
            for (uint32_t i = 0U; i < got; i++) {
                s_cdc_line_coding[i] = EP0_DATA_BUF[i];
            }
            ep0_send_data(0, 0U); /* status stage */
        } else { /* SET_CONTROL_LINE_STATE (0x22) and others: no data stage */
            ep0_send_data(0, 0U);
        }
    } else {
        wr32(DWC2_DIEPCTL(0U), rd32(DWC2_DIEPCTL(0U)) | DEPCTL_STALL);
    }

    ep0_arm_setup();
}

void usb_poll_ep0(void) {
    uint32_t gint = rd32(DWC2_GINTSTS);

    if (gint & GINTSTS_USBRST) {
        wr32(DWC2_GINTSTS, GINTSTS_USBRST);
        wr32(DWC2_DCFG, rd32(DWC2_DCFG) & ~DCFG_DEVADDR_MASK);
        wr32(DWC2_DIEPCTL(0U), rd32(DWC2_DIEPCTL(0U)) & ~(DEPCTL_STALL | 0x3U));
        wr32(DWC2_DOEPCTL(0U), rd32(DWC2_DOEPCTL(0U)) & ~(DEPCTL_STALL | 0x3U));
        g_configured = 0U;
        ep0_arm_setup();
    }
    if (gint & GINTSTS_ENUMDONE) {
        wr32(DWC2_GINTSTS, GINTSTS_ENUMDONE);
        dwc2_configure_fifos();
        ep0_arm_setup();
    }
    uint32_t doep0 = rd32(DWC2_DOEPINT(0U));
    if (doep0 & DOEPINT_SETUP) {
        wr32(DWC2_DOEPINT(0U), 0xFFFFFFFFU);
        ep0_handle_setup();
    } else if (doep0 != 0U) {
        wr32(DWC2_DOEPINT(0U), doep0);
    }
}

/*
 * FUN_00085a18: PMU/AFE USB-PHY power/mux bring-up (0xE4A00000).
 *
 * Stock PSI calls this from FUN_0008c054 immediately after FUN_0008b2fc
 * (USB PHY init) and before the USB HAL init.  It resets the PMU/AFE block
 * (0xE4A00004: 0 -> 0x100) and toggles the PHY clock/config mux bits
 * 18..19 of 0xE4A00220 (clear, poll, set, poll).
 *
 * The warm-handover path never needs it (the Boot ROM already did it), but
 * a cold DWC2/PHY re-init without this leaves the PHY unpowered/unclocked,
 * so the core never connects and the host never enumerates.
 */
static void usb_pmu_afe_phy_power(void) {
    wr32(0xE4A00004U, 0U);
    for (volatile uint32_t i = 0U; i < 1000U; i++) {}

    wr32(0xE4A00004U, 0x100U);
    for (uint32_t i = 0U; i < 150U && rd32(0xE4A00004U) != 0x100U; i++) {}

    for (uint32_t i = 0U;
         i < 150U && (rd32(0xE4A00220U) & 0x003C0000U) != 0U; i++) {
        wr32(0xE4A00220U, rd32(0xE4A00220U) & ~0x003C0000U);
    }
    for (uint32_t i = 0U;
         i < 150U && (rd32(0xE4A00220U) & 0x003C0000U) != 0x003C0000U; i++) {
        wr32(0xE4A00220U, rd32(0xE4A00220U) | 0x003C0000U);
    }
}

/* FUN_0008b2fc: Infineon USB PHY / SCU+0x900 init (stock pulse: set b3, clear b3, set b3) */
static int usb_phy_init(void) {
    uint32_t v = rd32(SCU_BASE + 0x900U);
    v &= ~3U;
    v |= 0xCU;
    v &= ~0x300U;
    wr32(SCU_BASE + 0x900U, v); /* FUN_0008c054 first write: b2+b3 high */

    v &= ~8U;
    wr32(SCU_BASE + 0x900U, v);
    for (volatile uint32_t i = 0U; i < 100000U; i++) {}

    wr32(USB_PHY_BASE + 0x10U, 0x00000625U);
    int rc = ((rd32(USB_PHY_BASE + 0x144U) & 1U) == 0U) ? 0 : -1;

    wr32(SCU_BASE + 0x900U, v | 8U);
    return rc;
}

static int usb_cold_init(void) {
    if (usb_phy_init() != 0) {
        return -1;
    }
    usb_pmu_afe_phy_power();

    wr32(DWC2_GUSBCFG, rd32(DWC2_GUSBCFG) | (1U << 6)); /* FS PHY before core reset */
    wr32(DWC2_GRSTCTL, rd32(DWC2_GRSTCTL) | GRSTCTL_CSFTRST);
    uint32_t dwait = 10000000U;
    while ((rd32(DWC2_GRSTCTL) & GRSTCTL_CSFTRST) != 0U && --dwait != 0U) {}
    if (dwait == 0U) return -1;
    wr32(DWC2_GRSTCTL, rd32(DWC2_GRSTCTL) | (1U << 1));
    dwait = 10000000U;
    while ((rd32(DWC2_GRSTCTL) & (1U << 1)) != 0U && --dwait != 0U) {}
    if (dwait == 0U) return -1;
    dwait = 10000000U;
    while ((rd32(DWC2_GRSTCTL) & GRSTCTL_AHBIDLE) == 0U && --dwait != 0U) {}
    if (dwait == 0U) return -1;

    wr32(DWC2_GRSTCTL, rd32(DWC2_GRSTCTL) | GRSTCTL_RXFFLSH);
    dwait = 10000000U;
    while ((rd32(DWC2_GRSTCTL) & GRSTCTL_RXFFLSH) != 0U && --dwait != 0U) {}
    if (dwait == 0U) return -1;

    wr32(DWC2_GINTMSK, 0U);
    wr32(DWC2_DAINTMSK, 0U);
    wr32(DWC2_GUSBCFG, rd32(DWC2_GUSBCFG) | (1U << 30)); /* ForceDevMode */
    wr32(DWC2_DCTL, rd32(DWC2_DCTL) | DCTL_SFTDISCON);
    wr32(DWC2_GAHBCFG, (rd32(DWC2_GAHBCFG) & ~0x1FU) | 2U | GAHBCFG_DMAEN);

    /* FS PHY configuration matching live hardware (GUSBCFG=0x2447, DCFG DevSpd=3) */
    uint32_t gcfg = rd32(DWC2_GUSBCFG);
    gcfg &= ~((1U << 17) | (1U << 7) | (1U << 5) | (1U << 4) | (1U << 3) | (0xFU << 10));
    gcfg |= (1U << 6) | 0x2400U | 7U;
    wr32(DWC2_GUSBCFG, gcfg);

    wr32(DWC2_DCFG, (rd32(DWC2_DCFG) & ~3U) | 7U); /* DevSpd=3 (FS) + NZStsOUTHShk */
    dwc2_configure_fifos();
    wr32(DWC2_GINTSTS, 0xFFFFFFFFU);
    wr32(DWC2_DCTL, rd32(DWC2_DCTL) & ~DCTL_SFTDISCON); /* Connect */

    g_configured = 0U;
    ep0_arm_setup();
    dwait = 5000000U;
    while (g_configured == 0U && --dwait != 0U) {
        usb_poll_ep0();
    }
    return (dwait == 0U) ? -1 : 0;
}

/* ---------------------------------------------------------------------------
 * Warm handover (Boot ROM already enumerated the device) support.
 *
 * The ROM leaves DWC2 with EP0 and the bulk endpoints armed and its own DMA
 * state. Taking that state over as-is is fragile, so we put the device side
 * into a deterministic state first: mask interrupts, disable every endpoint
 * we use, flush FIFOs, clear stale interrupts, (re)configure FIFOs, re-arm
 * EP0 and enable the bulk endpoints with Data0 toggle. If any sanity check
 * fails, usb_init() falls back to a full cold re-initialisation (the device
 * re-enumerates and the host re-opens the device).
 * ------------------------------------------------------------------------- */

#define DEPINT_EPDISBLD_BIT  DEPINT_EPDISBLD

static int dwc2_core_present(void) {
    return (rd32(DWC2_GSNPSID) == 0x4F54270AU);
}

static void dwc2_mask_all_interrupts(void) {
    wr32(DWC2_GINTMSK, 0U);
    wr32(DWC2_DAINTMSK, 0U);
    wr32(DWC2_DIEPMSK, 0U);
    wr32(DWC2_DOEPMSK, 0U);
    wr32(DWC2_GAHBCFG, (rd32(DWC2_GAHBCFG) & ~GAHBCFG_GLBLINTR) | GAHBCFG_DMAEN);
}

static void dwc2_clear_pending_irqs(void) {
    wr32(DWC2_GINTSTS, 0xFFFFFFFFU);
    for (uint32_t i = 0U; i <= 3U; i++) {
        wr32(DWC2_DIEPINT(i), 0xFFFFFFFFU);
        wr32(DWC2_DOEPINT(i), 0xFFFFFFFFU);
    }
}

/* Disable one endpoint (if enabled) and leave it unstalled with NAK cleared. */
static void dwc2_ep_force_idle(uint32_t ctl_reg, uint32_t int_reg) {
    uint32_t ctl = rd32(ctl_reg);
    if ((ctl & DEPCTL_EPENA) != 0U) {
        wr32(ctl_reg, ctl | DEPCTL_EPDIS);
        for (uint32_t i = 0U; i < 10000U; i++) {
            if ((rd32(int_reg) & DEPINT_EPDISBLD_BIT) != 0U) break;
        }
    }
    ctl = rd32(ctl_reg);
    ctl &= ~(DEPCTL_EPENA | DEPCTL_EPDIS | DEPCTL_STALL | DEPCTL_SNAK);
    ctl |= DEPCTL_CNAK;
    wr32(ctl_reg, ctl);
    wr32(int_reg, 0xFFFFFFFFU);
}

static int usb_warm_rearm(void) {
    /* Sanity checks: the core must be alive and the ROM session enumerated. */
    if (!dwc2_core_present()) return -1;
    if ((rd32(DWC2_DCTL) & DCTL_SFTDISCON) != 0U) return -1;
    if ((rd32(DWC2_DCFG) & DCFG_DEVADDR_MASK) == 0U) return -1;

    dwc2_mask_all_interrupts();

    /* Deterministic endpoint state: never reuse the ROM's armed transfers. */
    dwc2_ep_force_idle(DWC2_DOEPCTL(0U), DWC2_DOEPINT(0U));
    dwc2_ep_force_idle(DWC2_DIEPCTL(0U), DWC2_DIEPINT(0U));
    dwc2_ep_force_idle(DWC2_DOEPCTL(BULK_OUT_EP), DWC2_DOEPINT(BULK_OUT_EP));
    dwc2_ep_force_idle(DWC2_DIEPCTL(BULK_IN_EP), DWC2_DIEPINT(BULK_IN_EP));

    dwc2_flush_rx_fifo();
    dwc2_flush_tx_fifo(0x10U);
    dwc2_clear_pending_irqs();

    dwc2_configure_fifos();
    dwc2_clear_pending_irqs();

    ep0_arm_setup();
    dwc2_enable_bulk_eps(1); /* reset data toggle to DATA0 */
    g_configured = 1U;
    return 0;
}

int usb_init(void) {
    if (usb_warm_rearm() == 0) {
        return 0;
    }

    /* Warm takeover failed: do a full cold init (device re-enumerates and the
     * host has to re-open the USB device). */
    return usb_cold_init();
}

/* Explicit cold recovery, used by the boot path when the warm session turns
 * out to be unusable (e.g. the first beacon transfer times out). */
int usb_recover_cold(void) {
    return usb_cold_init();
}

/* Asynchronous single-chunk bulk transfers (one outstanding per direction).
 * The synchronous wrappers below keep the exact same register sequence and
 * behaviour as before; the async pair lets streaming handlers overlap a
 * DWC2 DMA transfer with OneNAND work on the other buffer (ping-pong). */
static int dwc2_bulk_in_start(const void *dma_buf, uint32_t len) {
    uint32_t mps = g_bulk_mps;
    uint32_t pktcnt = (len == 0U) ? 1U : ((len + mps - 1U) >> g_bulk_mps_shift);

    wr32(DWC2_DIEPINT(BULK_IN_EP), 0xFFFFFFFFU);
    wr32(DWC2_DIEPTSIZ(BULK_IN_EP), (pktcnt << 19) | (len & 0x7FFFFU));
    wr32(DWC2_DIEPDMA(BULK_IN_EP), (uint32_t)dma_buf);
    cp15_drain_write_buffer();

    uint32_t ctl = rd32(DWC2_DIEPCTL(BULK_IN_EP));
    ctl &= ~(DEPCTL_STALL | DEPCTL_EPDIS | DEPCTL_SNAK);
    wr32(DWC2_DIEPCTL(BULK_IN_EP), ctl | DEPCTL_EPENA | DEPCTL_CNAK);
    return 0;
}

/* 1 = transfer complete, 0 = still pending. Check DIEPINT before
 * usb_poll_ep0(), exactly like the original synchronous loop: calling
 * poll_ep0 first can disrupt a just-started transfer (its ENUMDONE/USBRST
 * handling reconfigures FIFOs/endpoints), which breaks payloads of a few
 * packets while short responses survive (verified on hardware). */
static int dwc2_bulk_in_poll(void) {
    if ((rd32(DWC2_DIEPINT(BULK_IN_EP)) & DIEPINT_XFERCOMPL) != 0U) {
        wr32(DWC2_DIEPINT(BULK_IN_EP), 0xFFFFFFFFU);
        return 1;
    }
    usb_poll_ep0();
    return 0;
}

static int dwc2_bulk_in_dma(const void *dma_buf, uint32_t len) {
    if (dwc2_bulk_in_start(dma_buf, len) != 0) {
        return -1;
    }
    volatile uint32_t timeout = USB_POLL_TIMEOUT;
    while (dwc2_bulk_in_poll() == 0 && --timeout) {
    }
    return (timeout == 0U) ? -1 : 0;
}

static int dwc2_bulk_out_start(void *dma_buf, uint32_t len) {
    uint32_t mps = g_bulk_mps;
    uint32_t pktcnt = (len == 0U) ? 1U : ((len + mps - 1U) >> g_bulk_mps_shift);

    wr32(DWC2_DOEPINT(BULK_OUT_EP), 0xFFFFFFFFU);
    wr32(DWC2_DOEPTSIZ(BULK_OUT_EP), (pktcnt << 19) | (len & 0x7FFFFU));
    wr32(DWC2_DOEPDMA(BULK_OUT_EP), (uint32_t)dma_buf);
    cp15_drain_write_buffer();

    uint32_t ctl = rd32(DWC2_DOEPCTL(BULK_OUT_EP));
    ctl &= ~(DEPCTL_STALL | DEPCTL_EPDIS | DEPCTL_SNAK);
    wr32(DWC2_DOEPCTL(BULK_OUT_EP), ctl | DEPCTL_EPENA | DEPCTL_CNAK);
    return 0;
}

/* 1 = transfer complete, 0 = still pending. DIEPINT first, then poll_ep0
 * (see dwc2_bulk_in_poll). */
static int dwc2_bulk_out_poll(void) {
    if ((rd32(DWC2_DOEPINT(BULK_OUT_EP)) & DOEPINT_XFERCOMPL) != 0U) {
        wr32(DWC2_DOEPINT(BULK_OUT_EP), 0xFFFFFFFFU);
        return 1;
    }
    usb_poll_ep0();
    return 0;
}

static int dwc2_bulk_out_dma(void *dma_buf, uint32_t len) {
    if (dwc2_bulk_out_start(dma_buf, len) != 0) {
        return -1;
    }
    volatile uint32_t timeout = USB_POLL_TIMEOUT;
    while (dwc2_bulk_out_poll() == 0 && --timeout) {
    }
    return (timeout == 0U) ? -1 : 0;
}

static int is_dma_direct_buf(const void *buf, uint32_t len) {
    uint32_t addr = (uint32_t)buf;
    if ((addr & 3U) != 0U || len == 0U) return 0;
    if (addr >= 0x60000000U && addr < 0x64000000U) return 1;
    if (addr >= 0x00080000U && addr < 0x000B0000U) return 1;
    return 0;
}

int usb_send(const void *buf, uint32_t len) {
    if (!buf && len != 0U) return -1;
    if (len == 0U) {
        return dwc2_bulk_in_dma(SRAM_TX_DMA_BUF, 0U);
    }

    const uint8_t *p = (const uint8_t *)buf;
    int direct = is_dma_direct_buf(buf, len);
    uint32_t max_chunk = direct ? USB_DMA_CHUNK_MAX : USB_SRAM_DMA_MAX;
    uint32_t offset = 0U;

    while (offset < len) {
        uint32_t chunk = len - offset;
        if (chunk > max_chunk) chunk = max_chunk;

        const void *dma_ptr = direct ? (const void *)(p + offset) : (const void *)SRAM_TX_DMA_BUF;
        if (!direct) {
            safe_memcpy(SRAM_TX_DMA_BUF, p + offset, chunk);
        }
        if (dwc2_bulk_in_dma(dma_ptr, chunk) != 0) {
            return -1;
        }
        offset += chunk;
    }
    /* No trailing ZLP for MPS-multiple lengths: every OFLS v4 payload is
     * read by the host with an exact byte count, so a ZLP would only be
     * sent on a future IN token that never comes until the host's next
     * read -- meanwhile the host's next header write waits for this CPU
     * to reach the OUT receive again. That deadlocks the session after
     * the first MPS-multiple payload (e.g. a 128 KiB NAND_READ_AT). */
    return 0;
}

int usb_recv(void *buf, uint32_t len) {
    if (!buf || len == 0U) return -1;

    uint8_t *p = (uint8_t *)buf;
    int direct = is_dma_direct_buf(buf, len);
    uint32_t max_chunk = direct ? USB_DMA_CHUNK_MAX : USB_SRAM_DMA_MAX;
    uint32_t offset = 0U;

    while (offset < len) {
        uint32_t chunk = len - offset;
        if (chunk > max_chunk) chunk = max_chunk;

        void *dma_ptr = direct ? (void *)(p + offset) : (void *)SRAM_RX_DMA_BUF;
        if (dwc2_bulk_out_dma(dma_ptr, chunk) != 0) {
            return -1;
        }
        if (!direct) {
            safe_memcpy(p + offset, SRAM_RX_DMA_BUF, chunk);
        }
        offset += chunk;
    }
    return 0;
}

/* Discard whatever the host has already pushed into the RX FIFO. Used to
 * resynchronise after a header CRC / session error, where the device does
 * not consume the announced payload. */
void usb_flush_rx(void) {
    dwc2_flush_rx_fifo();
    wr32(DWC2_DOEPINT(BULK_OUT_EP), 0xFFFFFFFFU);
}


