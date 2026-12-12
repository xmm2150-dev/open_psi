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

/* ---------------------------------------------------------------------------
 * Timeouts (B10)
 *
 * Every constant below is an *iteration count* of a loop whose body performs
 * at least one MMIO access, so the elapsed time is dominated by the AHB
 * access, not by the CPU clock. The PSI CPU clock for this board is not
 * documented in the repository (and TIMER0 is only initialised by the flash
 * variant in board.c), so these are deliberately generous *upper* bounds,
 * not calibrated values: at ~100 MHz with slow MMIO one iteration is >= 10 ns,
 * so USB_POLL_TIMEOUT alone is at least ~0.4 s and USB_CORE_RESET_TIMEOUT
 * ~0.1 s. They are grouped here so a single hardware measurement can retune
 * all of them. A timeout must always end in an error return plus an endpoint
 * abort - never in an unbounded loop: a wedged DWC2 channel has to be
 * reported to the host, not turned into a silent hang.
 * ------------------------------------------------------------------------- */
#define USB_POLL_TIMEOUT        40000000U /* bulk transfer watchdog */
#define USB_EP0_TIMEOUT          5000000U /* EP0 data/status stage and cold-enum wait */
#define USB_FIFO_FLUSH_TIMEOUT   1000000U /* GRSTCTL RX/TX FIFO flush completion */
#define USB_EP_DISABLE_TIMEOUT     10000U /* DEPINT.EPDISBLD after DEPCTL.EPDIS */
#define USB_CORE_RESET_TIMEOUT  10000000U /* GRSTCTL.CSFTRST / PHY clock reset / AHB idle */

/* TSIZ.PKTCNT is a 10-bit field (bits 28:19). USB_DMA_CHUNK_MAX is what keeps
 * every pktcnt computation inside it: with the slowest bulk MPS used here
 * (64 bytes, full speed) one chunk is 32768/64 = 512 packets. (B18) */
#define USB_DMA_CHUNK_MAX        32768U /* max bytes per single DWC2 DMA chunk */
#define USB_TSIZ_PKTCNT_MAX       1023U
_Static_assert(USB_DMA_CHUNK_MAX / 64U <= USB_TSIZ_PKTCNT_MAX,
               "USB_DMA_CHUNK_MAX overflows the 10-bit TSIZ.PKTCNT field");

/* (B13) Memory the DWC2 AHB master may DMA to/from:
 *   - SDRAM staging window 0x60000000..0x63FFFFFF (OFLS BATCH_BUF/BATCH_BUF2),
 *   - SYSRAM 0x00080000..0x000AFFFF: loaded image, .bss statics, and the
 *     agent stacks (0x0008D108..0x0009FFF0). DMA from a live stack buffer is
 *     only safe because the CPU is parked in the polling loop for the whole
 *     transfer; callers must hand over quiescent storage.
 * All current OFLS callers pass 4-byte aligned buffers from these windows,
 * so usb_send/usb_recv take the direct path. The 2 KiB bounce buffers below
 * are kept *only* as a safety net for a future caller with an unaligned (or
 * foreign) buffer; g_usb_bounce_transfers makes that path observable.
 * The bounce buffers themselves live in the SVC stack span (they are above
 * the FIQ stack top 0x0008E408 and below the SVC stack top 0x0009FFF0), so
 * deep SVC stack use would clash - one more reason the direct path is the
 * only one that runs in practice. */
#define USB_DMA_WINDOW_SDRAM_LO 0x60000000U
#define USB_DMA_WINDOW_SDRAM_HI 0x64000000U
#define USB_DMA_WINDOW_SRAM_LO  0x00080000U
#define USB_DMA_WINDOW_SRAM_HI  0x000B0000U

/* Dedicated 4-byte aligned DMA bounce buffers in SYSRAM (above stack) */
#define SRAM_TX_DMA_BUF     ((uint8_t *)0x0008E600U)
#define SRAM_RX_DMA_BUF     ((uint8_t *)0x0008EE00U)
#define USB_SRAM_DMA_MAX    2048U
#define EP0_SETUP_BUF       ((uint8_t *)0x0008F600U)
#define EP0_DATA_BUF        ((uint8_t *)0x0008F640U)

/* Timeout observability (B10): nonzero means the corresponding watchdog fired.
 * Kept non-static so they show up in a symbol/memory dump of a stuck agent. */
volatile uint32_t g_usb_ep0_timeouts = 0U;
volatile uint32_t g_usb_bulk_timeouts = 0U;
volatile uint32_t g_usb_bounce_transfers = 0U;

/* Source address for zero-length bulk IN (ZLP): DWC2 still latches a DMA
 * address although nothing is transferred, so use a private aligned word
 * instead of the old stack-adjacent TX bounce buffer. */
static uint32_t s_zlp_word;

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
    uint32_t n = USB_FIFO_FLUSH_TIMEOUT;
    while ((rd32(DWC2_GRSTCTL) & GRSTCTL_RXFFLSH) != 0U && --n != 0U) {}
}

static void dwc2_flush_tx_fifo(uint32_t fifo_num) {
    uint32_t r = rd32(DWC2_GRSTCTL);
    r = (r & ~(0x1FU << 6)) | ((fifo_num & 0x1FU) << 6) | GRSTCTL_TXFFLSH;
    wr32(DWC2_GRSTCTL, r);
    uint32_t n = USB_FIFO_FLUSH_TIMEOUT;
    while ((rd32(DWC2_GRSTCTL) & GRSTCTL_TXFFLSH) != 0U && --n != 0U) {}
}

/* Poll GRSTCTL until (value & mask) == want. Returns 0 when reached, -1 on
 * timeout (the iteration count is USB_CORE_RESET_TIMEOUT). */
static int dwc2_grstctl_wait(uint32_t mask, uint32_t want) {
    uint32_t n = USB_CORE_RESET_TIMEOUT;
    while ((rd32(DWC2_GRSTCTL) & mask) != want && --n != 0U) {}
    return (n == 0U) ? -1 : 0;
}

/* Disable one DWC2 endpoint and leave it idle (unstalled, NAK cleared).
 * Datasheet sequence (DWC2 databook, device mode "Endpoint Disable"):
 *   1. If DEPCTL.EPENA is set, write DEPCTL.EPDIS=1 (keeping the other
 *      control bits) - the core owns TSIZ/DMA while the endpoint is enabled,
 *      so the transfer has to be taken down before those registers may be
 *      reprogrammed again. The disable is not instantaneous: the core
 *      reports completion through DEPINT.EPDISBLD.
 *   2. Wait for EPDISBLD (bounded by USB_EP_DISABLE_TIMEOUT).
 *   3. On success clear EPENA/EPDIS/STALL/SNAK, set CNAK and drop the
 *      endpoint's pending interrupts.
 * Returns 0 when the endpoint is disabled (or was already idle) and -1 when
 * EPDISBLD never arrived; in the failure case EPENA is deliberately left set
 * so the caller can escalate (FIFO flush, core soft reset) instead of
 * pretending the endpoint is idle. This is the primitive behind B1/B10. */
static int dwc2_ep_disable(uint32_t ctl_reg, uint32_t int_reg) {
    uint32_t ctl = rd32(ctl_reg);

    if ((ctl & DEPCTL_EPENA) != 0U) {
        wr32(ctl_reg, ctl | DEPCTL_EPDIS);
        uint32_t n = USB_EP_DISABLE_TIMEOUT;
        while (n-- != 0U) {
            if ((rd32(int_reg) & DEPINT_EPDISBLD) != 0U) break;
        }
        if ((rd32(int_reg) & DEPINT_EPDISBLD) == 0U) {
            return -1;
        }
    }

    ctl = rd32(ctl_reg);
    ctl &= ~(DEPCTL_EPENA | DEPCTL_EPDIS | DEPCTL_STALL | DEPCTL_SNAK);
    wr32(ctl_reg, ctl | DEPCTL_CNAK);
    wr32(int_reg, 0xFFFFFFFFU);
    return 0;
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
    /* TSIZ/DMA may only be programmed while the endpoint is disabled
     * (DWC2 databook). The core auto-disables EP0 OUT when it latches a
     * SETUP packet, so EPENA set here means a previous stage never
     * completed: tear that transfer down instead of reprogramming a live
     * channel (same failure mode as B1 for the bulk endpoints). */
    if ((rd32(DWC2_DOEPCTL(0U)) & DEPCTL_EPENA) != 0U) {
        (void)dwc2_ep_disable(DWC2_DOEPCTL(0U), DWC2_DOEPINT(0U));
    }
    wr32(DWC2_DOEPTSIZ(0U), (1U << 29) | (1U << 19) | 8U);
    wr32(DWC2_DOEPDMA(0U), (uint32_t)EP0_SETUP_BUF);
    cp15_drain_write_buffer();
    uint32_t ctl = rd32(DWC2_DOEPCTL(0U)) & ~(DEPCTL_STALL | DEPCTL_SNAK | 0x3U);
    wr32(DWC2_DOEPCTL(0U), ctl | DEPCTL_EPENA | DEPCTL_CNAK);
}

/* 0 = status stage completed, -1 = watchdog expired (counter bumped and the
 * endpoint torn down so the next ep0_arm_setup() starts from a known state). */
static int ep0_status_out(void) {
    if ((rd32(DWC2_DOEPCTL(0U)) & DEPCTL_EPENA) != 0U) {
        (void)dwc2_ep_disable(DWC2_DOEPCTL(0U), DWC2_DOEPINT(0U));
    }
    wr32(DWC2_DOEPINT(0U), 0xFFFFFFFFU);
    wr32(DWC2_DOEPTSIZ(0U), (1U << 19) | 0U);
    wr32(DWC2_DOEPDMA(0U), (uint32_t)EP0_DATA_BUF);
    cp15_drain_write_buffer();
    uint32_t ctl = rd32(DWC2_DOEPCTL(0U)) & ~(DEPCTL_STALL | DEPCTL_SNAK | 0x3U);
    wr32(DWC2_DOEPCTL(0U), ctl | DEPCTL_EPENA | DEPCTL_CNAK);

    uint32_t t = USB_EP0_TIMEOUT;
    while (((rd32(DWC2_DOEPINT(0U)) & DOEPINT_XFERCOMPL) == 0U) && --t != 0U) {}
    wr32(DWC2_DOEPINT(0U), 0xFFFFFFFFU);
    if (t == 0U) {
        g_usb_ep0_timeouts++;
        (void)dwc2_ep_disable(DWC2_DOEPCTL(0U), DWC2_DOEPINT(0U));
        return -1;
    }
    return 0;
}

/* Arm EP0 OUT for one DATA stage of up to len bytes and wait for it.
 * Returns 0 on completion and stores the number of bytes actually received
 * (DOEPTSIZ holds the remaining transfer size afterwards) in *got_out;
 * returns -1 on watchdog expiry (*got_out = 0). */
static int ep0_recv_data(uint8_t *dst, uint32_t len, uint32_t *got_out) {
    *got_out = 0U;
    if ((rd32(DWC2_DOEPCTL(0U)) & DEPCTL_EPENA) != 0U) {
        (void)dwc2_ep_disable(DWC2_DOEPCTL(0U), DWC2_DOEPINT(0U));
    }
    wr32(DWC2_DOEPINT(0U), 0xFFFFFFFFU);
    wr32(DWC2_DOEPTSIZ(0U), (1U << 19) | (len & 0x7FFFFU));
    wr32(DWC2_DOEPDMA(0U), (uint32_t)(uintptr_t)dst);
    cp15_drain_write_buffer();
    uint32_t ctl = rd32(DWC2_DOEPCTL(0U)) & ~(DEPCTL_STALL | DEPCTL_SNAK | 0x3U);
    wr32(DWC2_DOEPCTL(0U), ctl | DEPCTL_EPENA | DEPCTL_CNAK);

    uint32_t t = USB_EP0_TIMEOUT;
    while (((rd32(DWC2_DOEPINT(0U)) & DOEPINT_XFERCOMPL) == 0U) && --t != 0U) {}
    wr32(DWC2_DOEPINT(0U), 0xFFFFFFFFU);
    if (t == 0U) {
        g_usb_ep0_timeouts++;
        (void)dwc2_ep_disable(DWC2_DOEPCTL(0U), DWC2_DOEPINT(0U));
        return -1;
    }
    uint32_t remaining = rd32(DWC2_DOEPTSIZ(0U)) & 0x7FFFFU;
    *got_out = (remaining <= len) ? (len - remaining) : 0U;
    return 0;
}

/* 0 = IN data stage completed, -1 = watchdog expired. */
static int ep0_send_data(const void *buf, uint32_t len) {
    if (len > 0U && buf != EP0_DATA_BUF) {
        safe_memcpy(EP0_DATA_BUF, buf, len);
    }
    if ((rd32(DWC2_DIEPCTL(0U)) & DEPCTL_EPENA) != 0U) {
        (void)dwc2_ep_disable(DWC2_DIEPCTL(0U), DWC2_DIEPINT(0U));
    }
    uint32_t pktcnt = (len == 0U) ? 1U : ((len + 63U) / 64U);
    wr32(DWC2_DIEPINT(0U), 0xFFFFFFFFU);
    wr32(DWC2_DIEPTSIZ(0U), (pktcnt << 19) | (len & 0x7FFFFU));
    wr32(DWC2_DIEPDMA(0U), (uint32_t)EP0_DATA_BUF);
    cp15_drain_write_buffer();
    uint32_t ctl = rd32(DWC2_DIEPCTL(0U)) & ~(DEPCTL_STALL | DEPCTL_SNAK | DEPCTL_EPDIS | 0x3U);
    wr32(DWC2_DIEPCTL(0U), ctl | DEPCTL_EPENA | DEPCTL_CNAK);

    uint32_t t = USB_EP0_TIMEOUT;
    while (((rd32(DWC2_DIEPINT(0U)) & DIEPINT_XFERCOMPL) == 0U) && --t != 0U) {}
    wr32(DWC2_DIEPINT(0U), 0xFFFFFFFFU);
    if (t == 0U) {
        g_usb_ep0_timeouts++;
        (void)dwc2_ep_disable(DWC2_DIEPCTL(0U), DWC2_DIEPINT(0U));
        return -1;
    }
    return 0;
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
            (void)ep0_send_data(0, 0U);
        } else if (bReq == 0x09U) { /* SET_CONFIGURATION */
            dwc2_configure_fifos();
            dwc2_enable_bulk_eps(1);
            g_configured = (wVal != 0U) ? 1U : 0U;
            (void)ep0_send_data(0, 0U);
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
                /* Only run the status stage when the IN data stage actually
                 * completed; on a timeout the ep0_send_data() error path has
                 * already torn EP0 down (B10). */
                if (ep0_send_data(ptr, dlen) == 0) {
                    (void)ep0_status_out();
                }
            } else {
                wr32(DWC2_DIEPCTL(0U), rd32(DWC2_DIEPCTL(0U)) | DEPCTL_STALL);
            }
        } else if (bReq == 0x00U) { /* GET_STATUS */
            EP0_DATA_BUF[0] = 0U;
            EP0_DATA_BUF[1] = 0U;
            if (ep0_send_data(EP0_DATA_BUF, (wLen < 2U) ? wLen : 2U) == 0) {
                (void)ep0_status_out();
            }
        } else if (bReq == 0x01U) { /* CLEAR_FEATURE */
            /* EP0 halt state is cleared by ep0_arm_setup() below and the
             * device has no per-feature state to clear, so this is a
             * harmless no-op the host may legitimately send mid-enumeration. */
            (void)ep0_send_data(0, 0U);
        } else if (bReq == 0x0AU) { /* GET_INTERFACE */
            EP0_DATA_BUF[0] = 0U; /* the only altsetting on every interface */
            if (ep0_send_data(EP0_DATA_BUF, (wLen < 1U) ? wLen : 1U) == 0) {
                (void)ep0_status_out();
            }
        } else if (bReq == 0x0BU) { /* SET_INTERFACE */
            if (wVal == 0U && wIdx <= 1U) {
                (void)ep0_send_data(0, 0U);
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
            if (ep0_send_data(s_cdc_line_coding, (wLen < 7U) ? wLen : 7U) == 0) {
                (void)ep0_status_out();
            }
        } else if (bReq == 0x20U) { /* SET_LINE_CODING: 7-byte DATA OUT stage */
            uint32_t got = 0U;
            if (ep0_recv_data(EP0_DATA_BUF, sizeof(s_cdc_line_coding), &got) != 0) {
                /* Watchdog expired: STALL so the host aborts this request
                 * instead of waiting for a status stage we cannot complete. */
                wr32(DWC2_DIEPCTL(0U), rd32(DWC2_DIEPCTL(0U)) | DEPCTL_STALL);
            } else {
                if (got > sizeof(s_cdc_line_coding)) {
                    got = sizeof(s_cdc_line_coding);
                }
                for (uint32_t i = 0U; i < got; i++) {
                    s_cdc_line_coding[i] = EP0_DATA_BUF[i];
                }
                (void)ep0_send_data(0, 0U); /* status stage */
            }
        } else { /* SET_CONTROL_LINE_STATE (0x22) and others: no data stage */
            (void)ep0_send_data(0, 0U);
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
    /* Poll PHY status bit instead of a single sample (verified in CatFishOS dwc2.c:
     * an immediate single read after writing +0x10 is marginal and can miss
     * settlement or stay 1 when the ROM already powered the PHY). */
    int rc = -1;
    for (uint32_t i = 0U; i < 1000000U; i++) {
        if ((rd32(USB_PHY_BASE + 0x144U) & 1U) == 0U) {
            rc = 0;
            break;
        }
    }

    wr32(SCU_BASE + 0x900U, v | 8U);
    return rc;
}

/* Core soft reset (GRSTCTL.CSFTRST + AHB idle + RX FIFO flush) - the last
 * resort of the bulk abort path and the first step of the cold path.
 * Returns 0 when the core reached the idle state, -1 on a watchdog expiry. */
static int dwc2_core_soft_reset(void) {
    wr32(DWC2_GRSTCTL, rd32(DWC2_GRSTCTL) | GRSTCTL_CSFTRST);
    if (dwc2_grstctl_wait(GRSTCTL_CSFTRST, 0U) != 0) return -1;
    if (dwc2_grstctl_wait(GRSTCTL_AHBIDLE, GRSTCTL_AHBIDLE) != 0) return -1;
    wr32(DWC2_GRSTCTL, rd32(DWC2_GRSTCTL) | GRSTCTL_RXFFLSH);
    if (dwc2_grstctl_wait(GRSTCTL_RXFFLSH, 0U) != 0) return -1;
    return 0;
}

/* Cold reset sequence: FS PHY select, core soft reset, PHY clock reset,
 * wait for AHB idle and flush the RX FIFO (bounded by USB_CORE_RESET_TIMEOUT). */
static int dwc2_core_hard_reset(void) {
    wr32(DWC2_GUSBCFG, rd32(DWC2_GUSBCFG) | (1U << 6)); /* FS PHY before core reset */
    wr32(DWC2_GRSTCTL, rd32(DWC2_GRSTCTL) | GRSTCTL_CSFTRST);
    if (dwc2_grstctl_wait(GRSTCTL_CSFTRST, 0U) != 0) return -1;
    wr32(DWC2_GRSTCTL, rd32(DWC2_GRSTCTL) | (1U << 1)); /* PHY clock reset */
    if (dwc2_grstctl_wait(1U << 1, 0U) != 0) return -1;
    if (dwc2_grstctl_wait(GRSTCTL_AHBIDLE, GRSTCTL_AHBIDLE) != 0) return -1;
    wr32(DWC2_GRSTCTL, rd32(DWC2_GRSTCTL) | GRSTCTL_RXFFLSH);
    if (dwc2_grstctl_wait(GRSTCTL_RXFFLSH, 0U) != 0) return -1;
    return 0;
}

/* Program the device side after a core reset: mask interrupts, force device
 * mode, partition the FIFOs, configure the FS PHY/DCFG, connect and arm EP0
 * for SETUP. Register values are the ones verified live on this board
 * (GUSBCFG=0x2447, DCFG DevSpd=3 + NZStsOUTHShk). */
static void dwc2_program_device(void) {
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
    ep0_arm_setup();
}

static int usb_cold_init(void) {
    /* Best-effort PHY pulse: in Boot ROM handover the PHY is already powered
     * and +0x144 bit 0 may stay 1; never bail out before resetting/reconnecting
     * DWC2 (verified in CatFishOS dwc2.c). */
    (void)usb_phy_init();
    usb_pmu_afe_phy_power();

    if (dwc2_core_hard_reset() != 0) {
        return -1;
    }
    dwc2_program_device();

    g_configured = 0U;
    uint32_t dwait = USB_EP0_TIMEOUT; /* budget for the host to configure us */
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

/* Disable one endpoint (if enabled) and leave it unstalled with NAK cleared.
 * On Boot ROM warm handover, OUT endpoints are armed on a quiescent USB bus,
 * so EPDISBLD does not arrive without an OUT token / SGOUTNAK; match the
 * hardware-verified handover sequence by clearing EPENA/EPDIS/STALL/SNAK
 * afterwards instead of aborting the warm session into cold re-init. */
static void dwc2_ep_force_idle(uint32_t ctl_reg, uint32_t int_reg) {
    if (dwc2_ep_disable(ctl_reg, int_reg) != 0) {
        uint32_t ctl = rd32(ctl_reg);
        ctl &= ~(DEPCTL_EPENA | DEPCTL_EPDIS | DEPCTL_STALL | DEPCTL_SNAK);
        wr32(ctl_reg, ctl | DEPCTL_CNAK);
        wr32(int_reg, 0xFFFFFFFFU);
    }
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

/* ---------------------------------------------------------------------------
 * Bulk transfer teardown (B1/B10).
 *
 * A bulk transfer that hits USB_POLL_TIMEOUT used to return -1 while leaving
 * DEPCTL.EPENA set. The next dwc2_bulk_*_start() then reprogrammed DOEPTSIZ/
 * DOEPDMA (DIEPTSIZ/DIEPDMA) on an *enabled* endpoint - undefined per the
 * DWC2 databook - which leaves the channel latched to the previous buffer:
 * the new payload is handed to the old DMA address and the transfer never
 * completes. The order below removes that state:
 *
 *   1. DEPCTL.EPDIS=1, wait for DEPINT.EPDISBLD (dwc2_ep_disable). The core
 *      finishes the disable at the next transfer/SOF boundary, so this is a
 *      bounded wait, not an assumption.
 *   2. If EPDISBLD never arrives, flush the endpoint FIFO (TXFLSH for the IN
 *      endpoint, RXFLSH for OUT) to drop the stranded payload and retry the
 *      disable once.
 *   3. Still wedged -> GRSTCTL.CSFTRST (core soft reset) and reprogram the
 *      device side. That resets FIFOs, endpoint state and DCFG.DevAddr, so
 *      the host has to re-enumerate; g_configured returns to 0 and the next
 *      SET_CONFIGURATION re-enables the bulk endpoints. This is a last
 *      resort: without it a wedged channel stays wedged forever, but it does
 *      cost the running OFLS session.
 *
 * In every case the endpoint is left disabled/unarmed, which is the
 * invariant dwc2_bulk_*_start() also checks before programming TSIZ/DMA.
 * ------------------------------------------------------------------------- */
static void dwc2_bulk_abort(int is_in) {
    uint32_t ctl_reg = is_in ? DWC2_DIEPCTL(BULK_IN_EP) : DWC2_DOEPCTL(BULK_OUT_EP);
    uint32_t int_reg = is_in ? DWC2_DIEPINT(BULK_IN_EP) : DWC2_DOEPINT(BULK_OUT_EP);

    if (dwc2_ep_disable(ctl_reg, int_reg) == 0) {
        return;
    }

    /* The endpoint is still enabled: flush its FIFO and retry the disable. */
    if (is_in) {
        dwc2_flush_tx_fifo(BULK_IN_EP);
    } else {
        dwc2_flush_rx_fifo();
    }
    if (dwc2_ep_disable(ctl_reg, int_reg) == 0) {
        return;
    }

    /* Wedged transfer engine: reset the core and put the device back into a
     * known state (the host will re-enumerate: DevAddr is cleared). */
    if (dwc2_core_soft_reset() == 0) {
        dwc2_program_device();
        g_configured = 0U;
    }
}

/* pktcnt for a bulk transfer. len <= USB_DMA_CHUNK_MAX and the bulk MPS is
 * >= 64, so the result never exceeds USB_TSIZ_PKTCNT_MAX (see the
 * _Static_assert at the top of this file). (B18) */
static uint32_t bulk_pktcnt(uint32_t len) {
    return (len == 0U) ? 1U : ((len + g_bulk_mps - 1U) >> g_bulk_mps_shift);
}

/* Asynchronous single-chunk bulk transfers (one outstanding per direction).
 * The synchronous wrappers below keep the exact same register sequence and
 * behaviour as before; the async pair lets streaming handlers overlap a
 * DWC2 DMA transfer with OneNAND work on the other buffer (ping-pong). */
static int dwc2_bulk_in_start(const void *dma_buf, uint32_t len) {
    /* Never program TSIZ/DMA while the endpoint is enabled (databook); if a
     * previous timeout leaked EPENA, take the channel down first (B1). */
    if ((rd32(DWC2_DIEPCTL(BULK_IN_EP)) & DEPCTL_EPENA) != 0U) {
        dwc2_bulk_abort(1);
    }
    uint32_t pktcnt = bulk_pktcnt(len);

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
    uint32_t timeout = USB_POLL_TIMEOUT;
    while (dwc2_bulk_in_poll() == 0 && --timeout != 0U) {
    }
    if (timeout == 0U) {
        /* Watchdog: never leave the channel armed (B1/B10). */
        g_usb_bulk_timeouts++;
        dwc2_bulk_abort(1);
        return -1;
    }
    return 0;
}

static int dwc2_bulk_out_start(void *dma_buf, uint32_t len) {
    /* See dwc2_bulk_in_start(): take a leaked enabled endpoint down before
     * programming TSIZ/DMA (B1). */
    if ((rd32(DWC2_DOEPCTL(BULK_OUT_EP)) & DEPCTL_EPENA) != 0U) {
        dwc2_bulk_abort(0);
    }
    uint32_t pktcnt = bulk_pktcnt(len);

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
    uint32_t timeout = USB_POLL_TIMEOUT;
    while (dwc2_bulk_out_poll() == 0 && --timeout != 0U) {
    }
    if (timeout == 0U) {
        /* Watchdog: never leave the channel armed (B1/B10). */
        g_usb_bulk_timeouts++;
        dwc2_bulk_abort(0);
        return -1;
    }
    return 0;
}

/* 1 = the buffer can be handed to the DWC2 DMA engine as-is (4-byte aligned
 * and entirely inside one of the two DMA windows), 0 = the caller must go
 * through the bounce buffers. See the USB_DMA_WINDOW_* comment at the top. */
static int is_dma_direct_buf(const void *buf, uint32_t len) {
    uint32_t addr = (uint32_t)(uintptr_t)buf;
    if (len == 0U || (addr & 3U) != 0U) return 0;
    if (len > 0xFFFFFFFFU - addr) return 0; /* end-address overflow guard */
    uint32_t end = addr + len;
    if (addr >= USB_DMA_WINDOW_SDRAM_LO && end <= USB_DMA_WINDOW_SDRAM_HI) return 1;
    if (addr >= USB_DMA_WINDOW_SRAM_LO && end <= USB_DMA_WINDOW_SRAM_HI) return 1;
    return 0;
}

int usb_send(const void *buf, uint32_t len) {
    if (!buf && len != 0U) return -1;
    if (len == 0U) {
        /* ZLP: DWC2 latches the DMA address but moves no data. */
        return dwc2_bulk_in_dma(&s_zlp_word, 0U);
    }

    const uint8_t *p = (const uint8_t *)buf;
    int direct = is_dma_direct_buf(buf, len);
    uint32_t max_chunk = direct ? USB_DMA_CHUNK_MAX : USB_SRAM_DMA_MAX;
    uint32_t offset = 0U;

    if (!direct) {
        /* Unaligned or out-of-window buffer: bounce through the aligned
         * SYSRAM scratch buffer (B13 - observable, see the counter). */
        g_usb_bounce_transfers++;
    }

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

    if (!direct) {
        g_usb_bounce_transfers++;
    }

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


