#ifndef USB_H
#define USB_H

#include <stdint.h>

/* Synopsys DesignWare USB 2.0 OTG v2.70a (GSNPSID = 0x4F54270A) */
#define DWC2_BASE           0xE2200000U
/* Infineon USB PHY / Wrapper */
#define USB_PHY_BASE        0xE4800000U

int usb_init(void);
int usb_recover_cold(void);
int usb_send(const void *buf, uint32_t len);
int usb_recv(void *buf, uint32_t len);
void usb_poll_ep0(void);

/* Async single-chunk DMA transfers (ping-pong streaming in OFLS v4).
 * Buffers must be DMA-direct (aligned SDRAM/SYSRAM), len <= 32768.
 * poll returns 1 when complete, 0 while pending. */
int usb_send_async_start(const void *buf, uint32_t len);
int usb_send_async_poll(void);
int usb_recv_async_start(void *buf, uint32_t len);
int usb_recv_async_poll(void);
/* Discard pending RX FIFO data (resync after header/session errors). */
void usb_flush_rx(void);

/* Compatibility ABI for Stage-2 agents (open_flasher / ram_dumper) */
int psi_abi_recv(uint32_t handle, void *buf, uint32_t len, uint32_t param);
int psi_abi_send(uint32_t handle, const void *buf, uint32_t len, uint32_t param);

#endif
