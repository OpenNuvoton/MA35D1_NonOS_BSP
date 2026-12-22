/**************************************************************************//**
 * @file     video_task.c
 *
 * @brief    VC8000 VPU Decoding Task and Display Controller (DCUltra) Management.
 *
 * @details  This file implements the core video processing task on MA35D1 Core1:
 *           - Initializes the VC8000 VPU hardware for H.264 decoding.
 *           - Manages the interaction between the USB stream buffer and the VPU.
 *           - Copies USB ring data into an accumulation buffer and uses
 *             Annex-B AUD NALs to delimit complete access units (AUs).
 *           - Selects the PP direct-to-display destination, with RGB888
 *             output and a 1024x600 parallel RGB panel configuration.
 *           - Reports decode/AU statistics and sampled latency estimates.
 *
 * @note     - Input must contain AUD NALs; MP4 containers are not parsed.
 *           - USB, parser and decoder buffers are not end-to-end zero-copy.
 *           - A VSYNC timestamp is not proof of when a pixel became visible.
 *
 * @copyright (C) 2026 Nuvoton Technology Corp. All rights reserved.
 *****************************************************************************/
#include "NuMicro.h"
#include "displib.h"
#include "vc8000_lib.h"
#include "usbd_video_sink.h"
#include "FreeRTOS.h"
#include "task.h"
#include "cache.h"

#define FPS_CAL_INTV        5

#define LCD_WIDTH           1024
#define LCD_HEIGHT          600

#define VIDEO_WIDTH         1024
#define VIDEO_HEIGHT        600

#define H264_FRAME_MAX_SIZE VC8K_FRAME_MAX_SIZE

/* Only the parser/input buffer switches aliases. Cached CPU writes must be
 * cleaned before VC8000 reads them; do not mix both aliases for this buffer. */
#ifndef H264_CACHED_INPUT
#define H264_CACHED_INPUT   1
#endif

#if H264_CACHED_INPUT != 0 && H264_CACHED_INPUT != 1
#error H264_CACHED_INPUT must be 0 or 1
#endif

#if H264_CACHED_INPUT
#define H264_INPUT_MODE "CACHED parser, clean+DSB"
#else
#define H264_INPUT_MODE "NON-CACHE parser"
#endif

#define H264_INPUT_ALIGNMENT 64U
_Static_assert(VC8K_STRM_BUFSZ % H264_INPUT_ALIGNMENT == 0,
               "H264 input must occupy complete cache lines");

/* LCD attributes 1024x600 */
DISP_LCD_INFO LcdPanelInfo =
{
    /* Panel Resolution */
    LCD_WIDTH,
    LCD_HEIGHT,
    /* DISP_LCD_TIMING */
    {
        51000000,
        1024,
        1,
        160,
        160,
        600,
        1,
        23,
        12,
        ePolarity_Positive,
        ePolarity_Positive
    },
    /* DISP_PANEL_CONF */
    {
        eDPIFmt_D24,
        ePolarity_Positive,
        ePolarity_Positive,
        ePolarity_Positive
    },
};

uint8_t _vc8k_mem_poll[VC8K_STRM_BUFSZ]
    __attribute__((aligned(H264_INPUT_ALIGNMENT)));

extern const uint32_t GTIM_Clock;

enum video_profile_stage
{
    VIDEO_PROF_READ,
    VIDEO_PROF_SCAN,
    VIDEO_PROF_MOVE,
    VIDEO_PROF_CLEAN,
    VIDEO_PROF_DECODE,
    VIDEO_PROF_UART,
    VIDEO_PROF_WAIT,
    VIDEO_PROF_COUNT
};

struct video_profile_stat
{
    uint64_t ticks;
    uint64_t max_ticks;
    uint64_t bytes;
    uint32_t calls;
};

static struct video_profile_stat video_profile[VIDEO_PROF_COUNT];
static uint64_t video_profile_epoch;
static int video_profile_running;

static uint64_t video_profile_now(void)
{
    __asm volatile("isb" : : : "memory");
    return EL0_GetCurrentPhysicalValue();
}

static uint64_t video_profile_us(uint64_t ticks)
{
    return (ticks / GTIM_Clock) * 1000000U +
           ((ticks % GTIM_Clock) * 1000000U) / GTIM_Clock;
}

static void video_profile_add(enum video_profile_stage stage,
                               uint64_t begin, uint32_t bytes)
{
    struct video_profile_stat *stat = &video_profile[stage];
    uint64_t elapsed = video_profile_now() - begin;

    if (!video_profile_running)
        return;

    stat->ticks += elapsed;
    if (elapsed > stat->max_ticks)
        stat->max_ticks = elapsed;
    stat->bytes += bytes;
    stat->calls++;
}

#define VIDEO_LOG(...)                                                      \
    do {                                                                    \
        uint64_t log_begin = video_profile_now();                             \
        sysprintf(__VA_ARGS__);                                              \
        video_profile_add(VIDEO_PROF_UART, log_begin, 0);                     \
    } while (0)

static void video_buffer_move(uint8_t *dest, const uint8_t *src, uint32_t len)
{
    uint64_t begin = video_profile_now();

    memmove(dest, src, len);
    video_profile_add(VIDEO_PROF_MOVE, begin, len);
}

#if H264_CACHED_INPUT
static void video_input_clean(uint8_t *buffer)
{
    uint64_t begin = video_profile_now();

    /* Include parser lookahead, and keep maintenance inside this allocation. */
    dcache_clean_by_mva(buffer, VC8K_STRM_BUFSZ);
    __DSB();
    video_profile_add(VIDEO_PROF_CLEAN, begin, VC8K_STRM_BUFSZ);
}
#endif

static void video_profile_reset(void)
{
    memset(video_profile, 0, sizeof(video_profile));
    video_profile_epoch = video_profile_now();
    video_profile_running = 1;
}

static void video_profile_report(uint32_t aus)
{
    struct video_profile_stat snapshot[VIDEO_PROF_COUNT];
    uint32_t ms[VIDEO_PROF_COUNT];
    uint32_t avg_us[VIDEO_PROF_COUNT];
    uint32_t max_us[VIDEO_PROF_COUNT];
    uint64_t now = video_profile_now();
    uint64_t elapsed = now - video_profile_epoch;
    uint64_t accounted = 0;
    uint32_t i;

    memcpy(snapshot, video_profile, sizeof(snapshot));
    memset(video_profile, 0, sizeof(video_profile));
    video_profile_epoch = now;

    for (i = 0; i < VIDEO_PROF_COUNT; i++)
    {
        accounted += snapshot[i].ticks;
        ms[i] = (uint32_t)(video_profile_us(snapshot[i].ticks) / 1000U);
        avg_us[i] = snapshot[i].calls ?
                    (uint32_t)video_profile_us(snapshot[i].ticks /
                                               snapshot[i].calls) : 0;
        max_us[i] = (uint32_t)video_profile_us(snapshot[i].max_ticks);
    }

    /* Reset before printing: this report's UART cost belongs to the next window. */
    if (accounted > elapsed)
    {
        VIDEO_LOG("[PROF] accounting error: stage total exceeds wall interval\n");
    }
    else
    {
        VIDEO_LOG("[PROF] ms wall=%u read=%u scan=%u move=%u clean=%u decode=%u "
                  "uart=%u wait=%u other=%u AU=%u\n",
                  (uint32_t)(video_profile_us(elapsed) / 1000U),
                  ms[VIDEO_PROF_READ], ms[VIDEO_PROF_SCAN], ms[VIDEO_PROF_MOVE],
                  ms[VIDEO_PROF_CLEAN],
                  ms[VIDEO_PROF_DECODE], ms[VIDEO_PROF_UART], ms[VIDEO_PROF_WAIT],
                  (uint32_t)(video_profile_us(elapsed - accounted) / 1000U), aus);
    }
    VIDEO_LOG("[PROF] calls read=%u scan=%u move=%u clean=%u decode=%u uart=%u wait=%u\n",
              snapshot[VIDEO_PROF_READ].calls, snapshot[VIDEO_PROF_SCAN].calls,
              snapshot[VIDEO_PROF_MOVE].calls, snapshot[VIDEO_PROF_CLEAN].calls,
              snapshot[VIDEO_PROF_DECODE].calls,
              snapshot[VIDEO_PROF_UART].calls, snapshot[VIDEO_PROF_WAIT].calls);
    VIDEO_LOG("[PROF] avg_us read=%u scan=%u move=%u clean=%u decode=%u uart=%u wait=%u\n",
              avg_us[VIDEO_PROF_READ], avg_us[VIDEO_PROF_SCAN],
              avg_us[VIDEO_PROF_MOVE], avg_us[VIDEO_PROF_CLEAN],
              avg_us[VIDEO_PROF_DECODE],
              avg_us[VIDEO_PROF_UART], avg_us[VIDEO_PROF_WAIT]);
    VIDEO_LOG("[PROF] max_us read=%u scan=%u move=%u clean=%u decode=%u uart=%u wait=%u\n",
              max_us[VIDEO_PROF_READ], max_us[VIDEO_PROF_SCAN],
              max_us[VIDEO_PROF_MOVE], max_us[VIDEO_PROF_CLEAN],
              max_us[VIDEO_PROF_DECODE],
              max_us[VIDEO_PROF_UART], max_us[VIDEO_PROF_WAIT]);
    VIDEO_LOG("[PROF] bytes read=%u move=%u clean=%u\n",
              (uint32_t)snapshot[VIDEO_PROF_READ].bytes,
              (uint32_t)snapshot[VIDEO_PROF_MOVE].bytes,
              (uint32_t)snapshot[VIDEO_PROF_CLEAN].bytes);
}

#define LATENCY_SAMPLE_US    1000000U
#define LATENCY_VSYNC_US      100000U

enum
{
    LATENCY_IDLE,
    LATENCY_DECODING,
    LATENCY_WAIT_VSYNC,
    LATENCY_READY
};

enum
{
    LATENCY_OK,
    LATENCY_NO_OUTPUT,
    LATENCY_NO_VSYNC
};

struct video_latency_sample
{
    uint32_t au;
    uint32_t usb_first_us;
    uint32_t usb_us;
    uint32_t decode_us;
    uint32_t output_us;
    uint32_t vsync_us;
    uint32_t overlap;
    int result;
};

static struct video_latency_sample latency_sample;
static volatile uint32_t latency_state;
static uint32_t latency_last_us;
static uint32_t latency_au;

/* These callbacks only timestamp hardware milestones. Reporting stays in the
 * video task; the next VSYNC is an estimate, not a frame-identity handshake. */
static void video_latency_output(void)
{
    uint64_t flags = vsink_irq_save();
    uint32_t now = vsink_time_us();

    if (latency_state == LATENCY_DECODING)
    {
        latency_sample.output_us = now;
        latency_state = LATENCY_WAIT_VSYNC;
    }
    vsink_irq_restore(flags);
}

static void video_latency_vsync(void)
{
    uint64_t flags = vsink_irq_save();
    uint32_t now = vsink_time_us();

    if (latency_state == LATENCY_WAIT_VSYNC)
    {
        latency_sample.vsync_us = now;
        latency_state = LATENCY_READY;
    }
    vsink_irq_restore(flags);
}

static void video_latency_poll(void)
{
    struct video_latency_sample sample;
    uint64_t flags = vsink_irq_save();
    uint32_t now = vsink_time_us();

    if (latency_state == LATENCY_WAIT_VSYNC &&
        (uint32_t)(now - latency_sample.output_us) >= LATENCY_VSYNC_US)
    {
        latency_sample.result = LATENCY_NO_VSYNC;
        latency_state = LATENCY_READY;
    }
    if (latency_state != LATENCY_READY)
    {
        vsink_irq_restore(flags);
        return;
    }
    sample = latency_sample;
    latency_state = LATENCY_IDLE;
    vsink_irq_restore(flags);

    if (sample.result == LATENCY_OK)
    {
        VIDEO_LOG("[LAT] au=%u 1-2=%u us 2-3~=%u us 1-3~=%u us "
                  "decode=%u us usbSpan=%u us overlap=%u\n",
                  sample.au,
                  (uint32_t)(sample.decode_us - sample.usb_us),
                  (uint32_t)(sample.vsync_us - sample.decode_us),
                  (uint32_t)(sample.vsync_us - sample.usb_us),
                  (uint32_t)(sample.output_us - sample.decode_us),
                  (uint32_t)(sample.usb_us - sample.usb_first_us),
                  sample.overlap);
    }
    else if (sample.result == LATENCY_NO_OUTPUT)
        VIDEO_LOG("[LAT] au=%u no decoder output; no display estimate\n",
                  sample.au);
    else if (sample.result == LATENCY_NO_VSYNC)
        VIDEO_LOG("[LAT] au=%u no VSYNC within %u us; no display estimate\n",
                  sample.au, LATENCY_VSYNC_US);
    else
        VIDEO_LOG("[LAT] au=%u decode error=%d; no display estimate\n",
                  sample.au, sample.result);
}

static void video_latency_begin(const VSINK_RX_POSITION *position,
                                 uint32_t len)
{
    uint32_t first_us;
    uint32_t last_us;
    uint32_t now;
    uint64_t flags;

    video_latency_poll();
    latency_au++;
    flags = vsink_irq_save();
    if (latency_state == LATENCY_WAIT_VSYNC)
        latency_sample.overlap = 1;
    vsink_irq_restore(flags);

    now = vsink_time_us();
    if (latency_state != LATENCY_IDLE ||
        (uint32_t)(now - latency_last_us) < LATENCY_SAMPLE_US)
        return;

    latency_last_us = now;
    if (!vsink_rxq_timestamps(position, len, &first_us, &last_us))
    {
        VIDEO_LOG("[LAT] au=%u USB timestamps expired/session changed; skipped\n",
                  latency_au);
        return;
    }

    flags = vsink_irq_save();
    latency_sample.au = latency_au;
    latency_sample.usb_first_us = first_us;
    latency_sample.usb_us = last_us;
    latency_sample.output_us = 0;
    latency_sample.vsync_us = 0;
    latency_sample.overlap = 0;
    latency_sample.result = LATENCY_OK;
    latency_sample.decode_us = vsink_time_us();
    latency_state = LATENCY_DECODING;
    vsink_irq_restore(flags);
}

static void video_latency_finish(int result)
{
    uint64_t flags = vsink_irq_save();

    if (latency_state == LATENCY_DECODING)
    {
        latency_sample.result = result ? result : LATENCY_NO_OUTPUT;
        latency_state = LATENCY_READY;
    }
    else if (result != 0 && latency_state != LATENCY_IDLE)
    {
        latency_sample.result = result;
        latency_state = LATENCY_READY;
    }
    vsink_irq_restore(flags);
}

void DISP_Open(void)
{
    /* Set EPLL/2 as DISP Core Clock source */
    DISP_EnableDCUClk();

    /* Waiting EPLL ready */
    CLK_WaitClockReady(CLK_STATUS_STABLE_EPLL);

    /* Enable DISP Core Clock */
    CLK_EnableModuleClock(DCU_MODULE);

    /* Select DISP pixel clock source to VPLL */
    DISP_GeneratePixelClk(LcdPanelInfo.sLcdTiming.u32PCF);

    /* Select DISP pixel clock source */
    CLK_SetModuleClock(DCUP_MODULE, CLK_CLKSEL0_DCUSEL_EPLL_DIV2, 0);

    /* Set multi-function pins for LCD Display Controller */
    SYS->GPG_MFPH = SYS->GPG_MFPH & ~(SYS_GPG_MFPH_PG8MFP_Msk | SYS_GPG_MFPH_PG9MFP_Msk | SYS_GPG_MFPH_PG10MFP_Msk) |
                    (SYS_GPG_MFPH_PG8MFP_LCM_VSYNC | SYS_GPG_MFPH_PG9MFP_LCM_HSYNC | SYS_GPG_MFPH_PG10MFP_LCM_CLK);
    SYS->GPK_MFPL = SYS->GPK_MFPL & ~(SYS_GPK_MFPL_PK4MFP_Msk) | SYS_GPK_MFPL_PK4MFP_LCM_DEN;

    SYS->GPI_MFPH = SYS->GPI_MFPH & ~(SYS_GPI_MFPH_PI8MFP_Msk | SYS_GPI_MFPH_PI9MFP_Msk | SYS_GPI_MFPH_PI10MFP_Msk | SYS_GPI_MFPH_PI11MFP_Msk |
                     SYS_GPI_MFPH_PI12MFP_Msk | SYS_GPI_MFPH_PI13MFP_Msk | SYS_GPI_MFPH_PI14MFP_Msk | SYS_GPI_MFPH_PI15MFP_Msk);
    SYS->GPI_MFPH |= (SYS_GPI_MFPH_PI8MFP_LCM_DATA0 | SYS_GPI_MFPH_PI9MFP_LCM_DATA1 | SYS_GPI_MFPH_PI10MFP_LCM_DATA2 |
                      SYS_GPI_MFPH_PI11MFP_LCM_DATA3 | SYS_GPI_MFPH_PI12MFP_LCM_DATA4 | SYS_GPI_MFPH_PI13MFP_LCM_DATA5 | SYS_GPI_MFPH_PI14MFP_LCM_DATA6 | SYS_GPI_MFPH_PI15MFP_LCM_DATA7);
    SYS->GPH_MFPL = SYS->GPH_MFPL & ~(SYS_GPH_MFPL_PH0MFP_Msk | SYS_GPH_MFPL_PH1MFP_Msk | SYS_GPH_MFPL_PH2MFP_Msk | SYS_GPH_MFPL_PH3MFP_Msk |
                    SYS_GPH_MFPL_PH4MFP_Msk | SYS_GPH_MFPL_PH5MFP_Msk | SYS_GPH_MFPL_PH6MFP_Msk | SYS_GPH_MFPL_PH7MFP_Msk);
    SYS->GPH_MFPL |= (SYS_GPH_MFPL_PH0MFP_LCM_DATA8 | SYS_GPH_MFPL_PH1MFP_LCM_DATA9 | SYS_GPH_MFPL_PH2MFP_LCM_DATA10 | SYS_GPH_MFPL_PH3MFP_LCM_DATA11 |
                      SYS_GPH_MFPL_PH4MFP_LCM_DATA12 | SYS_GPH_MFPL_PH5MFP_LCM_DATA13 | SYS_GPH_MFPL_PH6MFP_LCM_DATA14 | SYS_GPH_MFPL_PH7MFP_LCM_DATA15);

    SYS->GPC_MFPH = SYS->GPC_MFPH & ~(SYS_GPC_MFPH_PC12MFP_Msk | SYS_GPC_MFPH_PC13MFP_Msk | SYS_GPC_MFPH_PC14MFP_Msk | SYS_GPC_MFPH_PC15MFP_Msk);
    SYS->GPC_MFPH |= (SYS_GPC_MFPH_PC12MFP_LCM_DATA16 | SYS_GPC_MFPH_PC13MFP_LCM_DATA17 | SYS_GPC_MFPH_PC14MFP_LCM_DATA18 | SYS_GPC_MFPH_PC15MFP_LCM_DATA19);
    SYS->GPH_MFPH = SYS->GPH_MFPH & ~(SYS_GPH_MFPH_PH12MFP_Msk | SYS_GPH_MFPH_PH13MFP_Msk | SYS_GPH_MFPH_PH14MFP_Msk | SYS_GPH_MFPH_PH15MFP_Msk);
    SYS->GPH_MFPH |= (SYS_GPH_MFPH_PH12MFP_LCM_DATA20 | SYS_GPH_MFPH_PH13MFP_LCM_DATA21 | SYS_GPH_MFPH_PH14MFP_LCM_DATA22 | SYS_GPH_MFPH_PH15MFP_LCM_DATA23);
}



/* Find Annex-B AUD (NAL type 9). A subsequent AUD terminates the current AU,
 * so a final AU without a following AUD is not flushed at end-of-file. */
static int h264_find_aud(uint8_t *buf, uint32_t len, uint32_t start, uint32_t *sc_len)
{
    uint32_t i;
    uint8_t nal_type;

    for (i = start; i + 4 < len; i++)
    {
        /* 00 00 00 01 */
        if ((buf[i] == 0x00) &&
            (buf[i + 1] == 0x00) &&
            (buf[i + 2] == 0x00) &&
            (buf[i + 3] == 0x01))
        {
            nal_type = buf[i + 4] & 0x1F;

            if (nal_type == 9)
            {
                *sc_len = 4;
                return (int)i;
            }

            i += 3;
            continue;
        }

        /* 00 00 01 */
        if ((buf[i] == 0x00) &&
            (buf[i + 1] == 0x00) &&
            (buf[i + 2] == 0x01))
        {
            nal_type = buf[i + 3] & 0x1F;

            if (nal_type == 9)
            {
                *sc_len = 3;
                return (int)i;
            }

            i += 2;
        }
    }

    return -1;
}


static int h264_get_first_nal_type(uint8_t *buf,
                                   uint32_t len,
                                   uint32_t *offset)
{
    uint32_t i;

    if ((buf == NULL) || (len < 4))
        return -1;

    for (i = 0; i + 4 < len; i++)
    {
        /*
         * 00 00 00 01 xx
         */
        if ((buf[i] == 0x00) &&
            (buf[i + 1] == 0x00) &&
            (buf[i + 2] == 0x00) &&
            (buf[i + 3] == 0x01))
        {
            if (i + 4 < len)
            {
                if (offset != NULL)
                    *offset = i;

                return buf[i + 4] & 0x1F;
            }
        }

        /*
         * 00 00 01 xx
         */
        if ((buf[i] == 0x00) &&
            (buf[i + 1] == 0x00) &&
            (buf[i + 2] == 0x01))
        {
            if (i + 3 < len)
            {
                if (offset != NULL)
                    *offset = i;

                return buf[i + 3] & 0x1F;
            }
        }
    }

    return -1;
}

static void h264_dump_au_nals(uint8_t *buf, uint32_t len)
{
    uint32_t i = 0;
    uint32_t count = 0;

    VIDEO_LOG("[NAL] ");

    while ((i + 4 < len) && (count < 16))
    {
        uint32_t sc_len = 0;

        if ((buf[i] == 0x00) &&
            (buf[i + 1] == 0x00) &&
            (buf[i + 2] == 0x00) &&
            (buf[i + 3] == 0x01))
        {
            sc_len = 4;
        }
        else if ((buf[i] == 0x00) &&
                 (buf[i + 1] == 0x00) &&
                 (buf[i + 2] == 0x01))
        {
            sc_len = 3;
        }

        if (sc_len != 0)
        {
            if (i + sc_len < len)
            {
                uint8_t nal_type =
                    buf[i + sc_len] & 0x1F;

                VIDEO_LOG("%u@%u ",
                          nal_type,
                          i);

                count++;
            }

            i += sc_len;
        }
        else
        {
            i++;
        }
    }

    VIDEO_LOG("\n");
}

void vVideo_Task(void *pvParameters)
{
    struct pp_params pp;
    uint8_t *sbuff;
    VSINK_RX_POSITION stream_position;
    VSINK_RX_POSITION read_position;

    uint32_t data_len;
    uint32_t scan_pos;
    uint32_t sc_len;
    uint32_t frame_len;
    uint32_t remain;

    uint32_t frame_count;
    uint32_t total_frame;
    uint32_t last_t0;
    uint32_t report_t0;
    uint32_t elapsed_ticks;
    uint32_t fps_tenths;
    uint32_t queued_bytes;
    uint32_t peak_queued_bytes;
    uint32_t remain_log_t0;
    uint32_t remain_count;
    uint32_t max_remain;

    /* H.264 AU statistics */
    uint32_t last_frame_len;
    uint32_t max_frame_len;

    /* Decode time statistics */
    uint32_t decode_t0;
    uint32_t decode_dt;
    uint32_t max_decode_dt;

    /* USB statistics */
    uint64_t usb_total_bytes;
    uint32_t usb_interval_bytes;
    uint32_t usb_wait_count;
    uint32_t usb_wait_max;

    uint32_t usb_rate_kbps;
    uint32_t usb_total_mb;
    uint32_t usb_total_kb;

    uint32_t h264_free;
    uint64_t stage_begin;

    int have_frame;
    int handle;
    int ret;
    int pos;
    int rx_len;

    uint32_t consumed;
    uint32_t remain_offset;
    uint32_t remain_nal_offset;

    int remain_nal_type;

#define H264_READ_SIZE      4096

restart:

    video_profile_running = 0;
    video_latency_poll();
    ret = VC8000_Init(VC8K_BUFF_BASE, VC8K_BUFF_SIZE);

    if (ret < 0)
    {
        VIDEO_LOG("VC8000_Init failed! (%d)\n", ret);
        while (1);
    }

    /*
     * PP configuration.
     */
    pp.frame_buf_w = LCD_WIDTH;
    pp.frame_buf_h = LCD_HEIGHT;

    pp.img_out_x = 0;
    pp.img_out_y = 0;

    pp.img_out_w = VIDEO_WIDTH;
    pp.img_out_h = VIDEO_HEIGHT;

    pp.img_out_fmt = VC8000_PP_F_RGB888;
    pp.rotation = VC8000_PP_ROTATION_NONE;

    /* The library owns the PP/display handoff; no decoded-frame memcpy is
     * performed by this task. This does not eliminate input-buffer copies. */
    pp.pp_out_dst = VC8000_PP_OUT_DST_DISPLAY;

    pp.contrast = 8;
    pp.brightness = 0;
    pp.saturation = 32;
    pp.alpha = 255;
    pp.transparency = 0;

    /*
     * Open H.264 decoder.
     */
    handle = VC8000_H264_Open_Instance();

    if (handle < 0)
    {
        VIDEO_LOG("VC8000_H264_Open_Instance failed! (%d)\n", handle);
        while (1);
    }

    /*
     * Enable VC8000 PP.
     */
    ret = VC8000_H264_Enable_PP(handle, &pp);

    if (ret < 0)
    {
        VIDEO_LOG("VC8000_H264_Enable_PP failed! (%d)\n", ret);

        VC8000_H264_Close_Instance(handle);

        return;
    }

    /*
     * VC8000 stream buffer.
     */
#if H264_CACHED_INPUT
    configASSERT(dcache_line_bytes() == H264_INPUT_ALIGNMENT);
    sbuff = _vc8k_mem_poll;
#else
    sbuff = nc_ptr(_vc8k_mem_poll);
#endif

    /*
     * H.264 parser state.
     */
    data_len = 0;
    scan_pos = 0;
    have_frame = 0;
    stream_position.offset = 0;
    stream_position.stream_id = 0;

    /*
     * FPS statistics.
     */
    frame_count = 0;
    total_frame = 0;

    /*
     * H.264 AU size statistics.
     */
    last_frame_len = 0;
    max_frame_len = 0;

    /*
     * Decode statistics.
     */
    decode_t0 = 0;
    decode_dt = 0;
    max_decode_dt = 0;

    /*
     * USB statistics.
     */
    usb_total_bytes = 0;
    usb_interval_bytes = 0;

    usb_wait_count = 0;
    usb_wait_max = 0;

    usb_rate_kbps = 0;

    last_t0 = g_tmr2_ticks;
    remain_log_t0 = last_t0 - TMR2_TICKS_PER_SEC;
    remain_count = 0;
    max_remain = 0;

    VIDEO_LOG("\n");
    VIDEO_LOG("========================================\n");
    VIDEO_LOG(" H264 AUD Access Unit diagnostic mode\n");
    VIDEO_LOG(" Video      : %u x %u\n",
              VIDEO_WIDTH,
              VIDEO_HEIGHT);
    VIDEO_LOG(" USB Read   : %u KB\n",
              H264_READ_SIZE / 1024);
    VIDEO_LOG(" H264 Buffer: %u KB\n",
              VC8K_STRM_BUFSZ / 1024);
    VIDEO_LOG(" Max AU     : %u KB\n",
              H264_FRAME_MAX_SIZE / 1024);
    VIDEO_LOG(" Timer      : %u ticks/sec\n",
              TMR2_TICKS_PER_SEC);
    VIDEO_LOG(" Latency    : 1 sample/sec, us; T3 = next VSYNC estimate\n");
    VIDEO_LOG(" T1         : USB DMA completion containing AU's last byte\n");
    VIDEO_LOG(" Profile    : wall time by stage every 5 sec, includes preemption\n");
    VIDEO_LOG(" H264 memory: " H264_INPUT_MODE "; DCache=%u line=%u B\n",
              (uint32_t)((raw_read_sctlr_el3() & SCTLR_C) != 0),
              dcache_line_bytes());
    VIDEO_LOG("========================================\n");

    last_t0 = g_tmr2_ticks;
    video_profile_reset();

    while (1)
    {
        video_latency_poll();
        /*
         * ---------------------------------------------------------
         * Check H.264 accumulation buffer.
         * ---------------------------------------------------------
         */
        if (data_len + H264_READ_SIZE > VC8K_STRM_BUFSZ)
        {
            VIDEO_LOG("\n");
            VIDEO_LOG("!!! H264 BUFFER OVERFLOW !!!\n");
            VIDEO_LOG("data_len=%u bytes (%u KB)\n",
                      data_len,
                      data_len / 1024);

            /*
             * Drop corrupted/incomplete stream and
             * wait for next AUD.
             */
            data_len = 0;
            scan_pos = 0;
            have_frame = 0;

            continue;
        }

        /*
         * ---------------------------------------------------------
         * Read 4 KB continuous USB H.264 data.
         *
         * Only count USB bytes after we really get H264_READ_SIZE.
         * ---------------------------------------------------------
         */
        while (1)
        {
            stage_begin = video_profile_now();
            rx_len = (int)vsink_rxq_read(&sbuff[data_len],
                                         H264_READ_SIZE,
                                         &read_position);
            video_profile_add(VIDEO_PROF_READ, stage_begin,
                              rx_len == H264_READ_SIZE ? H264_READ_SIZE : 0);

            if (rx_len == H264_READ_SIZE)
                break;

            /*
             * USB currently does not have enough data.
             */
            usb_wait_count++;

            video_latency_poll();
            stage_begin = video_profile_now();
            vTaskDelay(1);
            video_profile_add(VIDEO_PROF_WAIT, stage_begin, 0);
        }

        /*
         * USB successfully delivered 4 KB.
         */
        /* Physical byte offsets and stream IDs track USB resets independently
         * of ring wrap, so old partial AUs/timestamps cannot span sessions. */
        if (data_len == 0)
            stream_position = read_position;
        else if (stream_position.stream_id != read_position.stream_id ||
                 stream_position.offset + data_len != read_position.offset)
        {
            video_buffer_move(sbuff, &sbuff[data_len], H264_READ_SIZE);
            data_len = 0;
            scan_pos = 0;
            have_frame = 0;
            stream_position = read_position;
            VIDEO_LOG("[LAT] USB session changed; resynchronizing AUD\n");
        }
        data_len += H264_READ_SIZE;

        usb_total_bytes += H264_READ_SIZE;
        usb_interval_bytes += H264_READ_SIZE;

rescan:

        /*
         * ---------------------------------------------------------
         * Search next H.264 AUD.
         * ---------------------------------------------------------
         */
        stage_begin = video_profile_now();
        pos = h264_find_aud(sbuff,
                            data_len,
                            scan_pos,
                            &sc_len);
        video_profile_add(VIDEO_PROF_SCAN, stage_begin, 0);

        if (pos < 0)
        {
            /*
             * Keep 5-byte overlap because Annex-B start code
             * may cross two USB reads.
             */
            if (data_len > 5)
                scan_pos = data_len - 5;
            else
                scan_pos = 0;

            continue;
        }

        /*
         * ---------------------------------------------------------
         * First AUD synchronization.
         *
         * USB may start from middle of a frame.
         * Drop everything before first AUD.
         * ---------------------------------------------------------
         */
        if (!have_frame)
        {
            if (pos > 0)
            {
                video_buffer_move(sbuff,
                        &sbuff[pos],
                        data_len - (uint32_t)pos);

                data_len -= (uint32_t)pos;
                stream_position.offset += (uint32_t)pos;
            }

            have_frame = 1;

            /*
             * Current AUD is at offset 0.
             * Search next AUD.
             */
            scan_pos = sc_len + 1;

            VIDEO_LOG("H264 sync: first AUD found\n");

            goto rescan;
        }

        /*
         * AUD at offset 0 is current frame.
         * Do not treat it as the next frame.
         */
        if (pos == 0)
        {
            scan_pos = sc_len + 1;

            goto rescan;
        }

        /*
         * ---------------------------------------------------------
         * One complete H.264 Access Unit:
         *
         * sbuff[0 ... pos-1]
         *
         * next AUD starts from sbuff[pos].
         * ---------------------------------------------------------
         */
        frame_len = (uint32_t)pos;

        /*
         * Sanity check.
         */
        if (frame_len == 0)
        {
            VIDEO_LOG("Invalid H264 AU len=0\n");

            scan_pos = sc_len + 1;

            goto rescan;
        }

        /*
         * Check AU maximum size.
         */
        if (frame_len > H264_FRAME_MAX_SIZE)
        {
            VIDEO_LOG("\n");
            VIDEO_LOG("!!! H264 AU TOO LARGE !!!\n");

            VIDEO_LOG("AU=%u bytes (%u KB), max=%u bytes (%u KB)\n",
                      frame_len,
                      frame_len / 1024,
                      H264_FRAME_MAX_SIZE,
                      H264_FRAME_MAX_SIZE / 1024);

            /*
             * Drop current oversized AU.
             * Keep next AUD at offset 0.
             */
            video_buffer_move(sbuff,
                    &sbuff[pos],
                    data_len - (uint32_t)pos);

            data_len -= (uint32_t)pos;
            stream_position.offset += (uint32_t)pos;

            scan_pos = sc_len + 1;
            have_frame = 1;

            goto rescan;
        }

        /*
         * ---------------------------------------------------------
         * AU size statistics.
         * ---------------------------------------------------------
         */
        last_frame_len = frame_len;

        if (frame_len > max_frame_len)
        {
            max_frame_len = frame_len;
        }

        /*
         * ---------------------------------------------------------
         * Decode exactly ONE complete Access Unit.
         *
         * Measure VC8000 Decode + PP processing time.
         *
         * TMR2 = 1000 Hz
         * therefore:
         *
         * 1 tick = 1 ms
         * ---------------------------------------------------------
         */
        remain = 0;

#if H264_CACHED_INPUT
        /* The decoder consumes CPU-produced bytes via DMA, not the CPU cache. */
        video_input_clean(sbuff);
#endif
        video_latency_begin(&stream_position, frame_len);
        stage_begin = video_profile_now();
        decode_t0 = g_tmr2_ticks;

        ret = VC8000_H264_Decode_Run(handle,
                                     sbuff,
                                     frame_len,
                                     NULL,
                                     &remain);

        decode_dt = g_tmr2_ticks - decode_t0;
        video_profile_add(VIDEO_PROF_DECODE, stage_begin, 0);
        video_latency_finish(ret);

        /*
         * Maximum decode time.
         */
        if (decode_dt > max_decode_dt)
        {
            max_decode_dt = decode_dt;
        }

        /*
         * Decoder error.
         */
        if (ret != 0)
        {
            VIDEO_LOG("\n");
            VIDEO_LOG("!!! H264 DECODE ERROR !!!\n");

            VIDEO_LOG("ret=%d frame=%u AU=%u remain=%u dec=%u ms\n",
                      ret,
                      total_frame,
                      frame_len,
                      remain,
                      decode_dt);

            VC8000_H264_Close_Instance(handle);

            goto restart;
        }

        /*
         * ---------------------------------------------------------
         * Check what VC8000 left in this Access Unit.
         * ---------------------------------------------------------
         */
        if (remain != 0)
        {
            if (remain > frame_len)
            {
                VIDEO_LOG("H264 INVALID remain: frame=%u AU=%u remain=%u\n",
                          total_frame,
                          frame_len,
                          remain);
            }
            else
            {
                remain_count++;
                if (remain > max_remain)
                    max_remain = remain;
            }

            if (remain <= frame_len &&
                (uint32_t)(g_tmr2_ticks - remain_log_t0) >= TMR2_TICKS_PER_SEC)
            {
                remain_log_t0 = g_tmr2_ticks;
                consumed = frame_len - remain;
                remain_offset = consumed;

                remain_nal_offset = 0;

                stage_begin = video_profile_now();
                remain_nal_type =
                    h264_get_first_nal_type(&sbuff[remain_offset],
                                            remain,
                                            &remain_nal_offset);
                video_profile_add(VIDEO_PROF_SCAN, stage_begin, 0);

                VIDEO_LOG("H264 remain: frame=%u AU=%u consumed=%u remain=%u",
                          total_frame,
                          frame_len,
                          consumed,
                          remain);

                if (remain_nal_type >= 0)
                {
                    VIDEO_LOG(" nextNAL=%d offset=%u",
                              remain_nal_type,
                              remain_nal_offset);
                }
                else
                {
                    VIDEO_LOG(" nextNAL=NONE");
                }

                /*
                 * Common H.264 NAL types:
                 *
                 * 1  = non-IDR slice
                 * 5  = IDR slice
                 * 6  = SEI
                 * 7  = SPS
                 * 8  = PPS
                 * 9  = AUD
                 * 12 = filler_data
                 */
                if (remain_nal_type == 12)
                {
                    VIDEO_LOG(" [FILLER]");
                }
                else if (remain_nal_type == 1)
                {
                    VIDEO_LOG(" [NON-IDR]");
                }
                else if (remain_nal_type == 5)
                {
                    VIDEO_LOG(" [IDR]");
                }
                else if (remain_nal_type == 6)
                {
                    VIDEO_LOG(" [SEI]");
                }
                else if (remain_nal_type == 7)
                {
                    VIDEO_LOG(" [SPS]");
                }
                else if (remain_nal_type == 8)
                {
                    VIDEO_LOG(" [PPS]");
                }
                else if (remain_nal_type == 9)
                {
                    VIDEO_LOG(" [AUD]");
                }

                VIDEO_LOG("\n");
            }
        }

        /*
         * Successful frame.
         */
        frame_count++;
        total_frame++;

        /*
         * Print first 20 frames.
         */
        if (total_frame <= 20)
        {
            VIDEO_LOG("Decode frame=%u AU=%u remain=%u dec=%u ms\n",
                      total_frame,
                      frame_len,
                      remain,
                      decode_dt);
        }

        /*
         * ---------------------------------------------------------
         * Diagnostic report every FPS_CAL_INTV seconds.
         * ---------------------------------------------------------
         */
        report_t0 = g_tmr2_ticks;
        elapsed_ticks = report_t0 - last_t0;
        if (elapsed_ticks >=
            (FPS_CAL_INTV * TMR2_TICKS_PER_SEC))
        {
            video_profile_report(frame_count);
            /*
             * Bitrate consumed from the USB ring during the actual interval.
             *
             * kbps =
             *
             * bytes * 8
             * ----------------
             * seconds * 1000
             */
            usb_rate_kbps =
                (uint32_t)(((uint64_t)usb_interval_bytes * 8U *
                            TMR2_TICKS_PER_SEC) /
                           ((uint64_t)elapsed_ticks * 1000U));
            fps_tenths =
                (uint32_t)(((uint64_t)frame_count * 10U *
                            TMR2_TICKS_PER_SEC) / elapsed_ticks);
            vsink_rxq_stats(&queued_bytes, &peak_queued_bytes);

            /*
             * Total USB data received.
             */
            usb_total_mb =
                (uint32_t)(usb_total_bytes / (1024ULL * 1024ULL));

            usb_total_kb =
                (uint32_t)((usb_total_bytes / 1024ULL) % 1024ULL);

            /*
             * H.264 accumulation buffer free space.
             */
            h264_free = VC8K_STRM_BUFSZ - data_len;

            /*
             * Record worst USB wait count.
             */
            if (usb_wait_count > usb_wait_max)
                usb_wait_max = usb_wait_count;

            VIDEO_LOG("\n");

            VIDEO_LOG("[MON] fps=%u.%u total=%u interval=%u ms\n",
                      fps_tenths / 10U,
                      fps_tenths % 10U,
                      total_frame,
                      (uint32_t)((uint64_t)elapsed_ticks * 1000U /
                                 TMR2_TICKS_PER_SEC));

            VIDEO_LOG("[MON] AU=%u B (%u KB)  maxAU=%u B (%u KB)\n",
                      last_frame_len,
                      last_frame_len / 1024,
                      max_frame_len,
                      max_frame_len / 1024);

            VIDEO_LOG("[MON] Decode=%u ms  maxDecode=%u ms\n",
                      decode_dt,
                      max_decode_dt);

            VIDEO_LOG("[MON] USB=%u B (%u KB)  USBRate=%u kbps\n",
                      usb_interval_bytes,
                      usb_interval_bytes / 1024,
                      usb_rate_kbps);

            VIDEO_LOG("[MON] USBTotal=%u MB + %u KB\n",
                      usb_total_mb,
                      usb_total_kb);

            VIDEO_LOG("[MON] H264Buf=%u B (%u KB)  Free=%u B (%u KB)\n",
                      data_len,
                      data_len / 1024,
                      h264_free,
                      h264_free / 1024);

            VIDEO_LOG("[MON] USBWait=%u  maxUSBWait=%u\n",
                      usb_wait_count,
                      usb_wait_max);
            VIDEO_LOG("[MON] RXQ=%u B peakRXQ=%u B  RemainAU=%u maxRemain=%u B\n",
                      queued_bytes,
                      peak_queued_bytes,
                      remain_count,
                      max_remain);

            /*
             * Reset interval statistics.
             */
            frame_count = 0;
            usb_interval_bytes = 0;
            usb_wait_count = 0;
            remain_count = 0;
            max_remain = 0;

            /* Keep reporting cost in the next interval's elapsed time. */
            last_t0 = report_t0;
        }

        /*
         * ---------------------------------------------------------
         * Remove decoded AU.
         * This diagnostic mode logs decoder 'remain' but still removes the
         * whole submitted AU; remaining bytes are not submitted again.
         *
         * Before:
         *
         * [current AU][next AUD.............]
         *             ^
         *             pos
         *
         * After:
         *
         * [next AUD.............]
         * ---------------------------------------------------------
         */
        video_buffer_move(sbuff,
                &sbuff[pos],
                data_len - (uint32_t)pos);

        data_len -= (uint32_t)pos;
        stream_position.offset += (uint32_t)pos;

        /*
         * Next AUD is now offset 0.
         */
        have_frame = 1;
        scan_pos = sc_len + 1;

        /*
         * sbuff may already contain several complete AUs.
         * Decode immediately before doing another USB read.
         */
        goto rescan;
    }
}


int video_init(void)
{
    int ret;

    /* Open DISP IP Clock and set multi-function pins */
    DISP_Open();

    /* Configure display attributes of LCD panel */
    DISPLIB_LCDInit(LcdPanelInfo);

    /* PP output format and DCU framebuffer format are separate API settings.
     * Preserve this pairing and the externally reserved framebuffer base. */
    DISPLIB_SetFBConfig(eFBFmt_A8R8G8B8, LcdPanelInfo.u32ResolutionWidth,
                        LcdPanelInfo.u32ResolutionHeight, DISP_BUFF_BASE);

    latency_last_us = vsink_time_us() - LATENCY_SAMPLE_US;
    VC8000_InstallH264DecCallback(video_latency_output);
    ret = DISPLIB_InstallVSyncCallback(video_latency_vsync);
    if (ret != 0)
    {
        VIDEO_LOG("Failed to install latency VSYNC callback: %d\n", ret);
        return ret;
    }

    /* Start to display */
    DISPLIB_EnableOutput(eLayer_Video);

    xTaskCreate(vVideo_Task, "VIDEOTASK", configMINIMAL_STACK_SIZE, NULL,
                tskIDLE_PRIORITY + 1, NULL);

    return 0;
}
