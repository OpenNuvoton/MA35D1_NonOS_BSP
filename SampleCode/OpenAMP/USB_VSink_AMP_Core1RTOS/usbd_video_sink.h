/***************************************************************************//**
 * @file     usbd_video_sink.h
 * @brief    MA35 USB Device Video Sink driver header
 *
 * SPDX-License-Identifier: Apache-2.0
 * @copyright (C) 2026 Nuvoton Technology Corp. All rights reserved.
 ******************************************************************************/
#ifndef _USBD_VIDEO_SINK_H_
#define _USBD_VIDEO_SINK_H_

/* Define the vendor id and product id */
#define USBD_VID                    0x0416
#define USBD_PID                    0x8888
//#define USBD_PID                    0x5963

/* Define EP maximum packet size */
#define EP0_MAX_PKT_SIZE            64
#define EP0_OTHER_MAX_PKT_SIZE      64
#define EP1_MAX_PKT_SIZE            512
#define EP1_OTHER_MAX_PKT_SIZE      64

/* Define the interrupt In EP number */
#define BULK_IN_EP_NUM              0x01
#define BULK_OUT_EP_NUM             0x01

/* Define Descriptor information */
#define USBD_SELF_POWERED           0
#define USBD_REMOTE_WAKEUP          0
#define USBD_MAX_POWER              50  /* The unit is in 2mA. ex: 50 * 2mA = 100mA */

/* Core1-local single-producer/single-consumer ring, not an OpenAMP shared ring.
 * usbd_main.c reserves one byte to distinguish empty from full. */
#define VSINK_BUFF_SIZE             (256 * 1024)
#define VSINK_CHUNK_SIZE            (16 * 1024)

#define TMR2_TICKS_PER_SEC          1000

/* These physical regions must be reserved by Core0/the loader. The linker
 * only places this firmware; it does not reserve the VPU or display pools. */
#define VC8K_BUFF_BASE              0x8A800000
#define VC8K_BUFF_SIZE              0x02000000
#define VC8K_STRM_BUFSZ             (256 * 1024)
#define VC8K_FRAME_MAX_SIZE         (256 * 1024)
#define DISP_BUFF_BASE              0x8C800000

extern volatile uint32_t g_tmr2_ticks;
extern S_HSUSBD_INFO_T gsHSInfo;

typedef struct
{
    /* Absolute byte position plus USB session, independent of ring wrap. */
    uint64_t offset;
    uint32_t stream_id;
} VSINK_RX_POSITION;

/* Preserve the caller's IRQ mask for short trace/queue bookkeeping. */
static inline uint64_t vsink_irq_save(void)
{
    uint64_t flags;

    __asm volatile("mrs %0, daif\n"
                   "msr daifset, #2\n"
                   "isb"
                   : "=r"(flags) : : "memory");
    return flags;
}

static inline void vsink_irq_restore(uint64_t flags)
{
    __asm volatile("dmb sy\n"
                   "msr daif, %0\n"
                   "isb"
                   : : "r"(flags) : "memory");
}

uint32_t vsink_time_us(void);
void HSUSBD_IRQHandler(void);
void usbd_vsink_config(void);
void usbd_vsink_class_request(void);
/* 0: empty completion or pending DMA; retry with the SAME buffer. -1: reset. */
int usbd_vsink_bulk_rx(void *buff, uint32_t *received_us);
void usbd_vsink_rx_stop(void);
void vsink_rxq_stats(uint32_t *queued, uint32_t *peak);
uint32_t vsink_rxq_read(uint8_t *pdest, uint32_t len,
                        VSINK_RX_POSITION *position);
/* Returns 0 if either USB-chunk timestamp has expired or the session changed.
 * Callers must skip that latency sample rather than reuse stale timestamps. */
int vsink_rxq_timestamps(const VSINK_RX_POSITION *position, uint32_t len,
                         uint32_t *first_us, uint32_t *last_us);
int video_init(void);

#endif /* _USBD_VIDEO_SINK_H_ */
