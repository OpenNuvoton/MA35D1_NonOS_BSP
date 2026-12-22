/**************************************************************************//**
 * @file     usbd_main.c
 *
 * @brief
 *           MA35D1 Core1 FreeRTOS USB H.264 Video Sink.
 *
 *           USB Bulk OUT
 *               ¡õ
 *           256 KB Circular Buffer
 *               ¡õ
 *           video_task.c
 *               ¡õ
 *           VC8000 H.264 Decoder
 *****************************************************************************/

#include <stdlib.h>
#include <string.h>

#include "NuMicro.h"
#include "hsusbd.h"
#include "usbd_video_sink.h"

#include "FreeRTOS.h"
#include "task.h"


/**************************************************************************
 * USB RX circular buffer
 **************************************************************************/
uint8_t _rx_mem_poll[VSINK_BUFF_SIZE]
    __attribute__((aligned(32)));

uint8_t _rx_mem_chunk_poll[VSINK_CHUNK_SIZE]
    __attribute__((aligned(32)));


/*
 * Single producer:
 *     vUSBD_MainTask()
 *
 * Single consumer:
 *     vVideo_Task()
 */
volatile uint32_t q_head = 0;
volatile uint32_t q_tail = 0;


/**************************************************************************
 * Timer
 **************************************************************************/
volatile uint32_t g_tmr2_ticks;

extern const uint32_t GTIM_Clock;

#define VSINK_RX_STAMP_COUNT 256

struct vsink_rx_stamp
{
    uint64_t begin;
    uint64_t end;
    uint32_t received_us;
    uint32_t stream_id;
};

static struct vsink_rx_stamp rx_stamps[VSINK_RX_STAMP_COUNT];
static uint32_t rx_stamp_next;
static uint32_t rx_stamp_count;
static uint32_t rx_stream_id;
static uint64_t rx_write_offset;
static uint64_t rx_read_offset;
static uint32_t rx_queue_peak;

static uint32_t vsink_rxq_data_count(void);

uint32_t vsink_time_us(void)
{
    __asm volatile("isb" : : : "memory");
    return (uint32_t)(EL0_GetCurrentPhysicalValue() /
                      (GTIM_Clock / 1000000U));
}

static void vsink_rxq_reset(void)
{
    uint64_t flags = vsink_irq_save();

    q_head = 0;
    q_tail = 0;
    rx_read_offset = rx_write_offset;
    rx_stream_id++;
    rx_stamp_next = 0;
    rx_stamp_count = 0;
    rx_queue_peak = 0;

    vsink_irq_restore(flags);
}

static void vsink_rxq_publish(uint32_t tail, uint32_t len,
                              uint32_t received_us)
{
    uint64_t flags = vsink_irq_save();
    struct vsink_rx_stamp *stamp = &rx_stamps[rx_stamp_next];

    stamp->begin = rx_write_offset;
    rx_write_offset += len;
    stamp->end = rx_write_offset;
    stamp->received_us = received_us;
    stamp->stream_id = rx_stream_id;
    rx_stamp_next = (rx_stamp_next + 1U) % VSINK_RX_STAMP_COUNT;
    if (rx_stamp_count < VSINK_RX_STAMP_COUNT)
        rx_stamp_count++;
    q_tail = (tail + len) % VSINK_BUFF_SIZE;
    if (vsink_rxq_data_count() > rx_queue_peak)
        rx_queue_peak = vsink_rxq_data_count();

    vsink_irq_restore(flags);
}

int vsink_rxq_timestamps(const VSINK_RX_POSITION *position, uint32_t len,
                         uint32_t *first_us, uint32_t *last_us)
{
    uint64_t flags;
    uint64_t last;
    uint32_t i;
    uint32_t found = 0;

    if (len == 0)
        return 0;

    last = position->offset + len - 1U;
    flags = vsink_irq_save();
    if (position->stream_id == rx_stream_id)
    {
        for (i = 0; i < rx_stamp_count; i++)
        {
            uint32_t index = (rx_stamp_next + VSINK_RX_STAMP_COUNT -
                              1U - i) % VSINK_RX_STAMP_COUNT;
            const struct vsink_rx_stamp *stamp = &rx_stamps[index];

            if (stamp->stream_id != position->stream_id)
                continue;
            if (position->offset >= stamp->begin &&
                position->offset < stamp->end)
            {
                *first_us = stamp->received_us;
                found |= 1U;
            }
            if (last >= stamp->begin && last < stamp->end)
            {
                *last_us = stamp->received_us;
                found |= 2U;
            }
            if (found == 3U)
                break;
        }
    }
    vsink_irq_restore(flags);

    return found == 3U;
}


/**************************************************************************
 * Circular buffer helpers
 **************************************************************************/
static uint32_t vsink_rxq_data_count(void)
{
    uint32_t head;
    uint32_t tail;

    head = q_head;
    tail = q_tail;

    if (tail >= head)
        return tail - head;

    return VSINK_BUFF_SIZE - head + tail;
}


static uint32_t vsink_rxq_free_count(void)
{
    /*
     * Keep one byte unused so:
     *
     * q_head == q_tail
     *
     * always means EMPTY, never FULL.
     */
    return VSINK_BUFF_SIZE -
           vsink_rxq_data_count() -
           1;
}

void vsink_rxq_stats(uint32_t *queued, uint32_t *peak)
{
    uint64_t flags = vsink_irq_save();

    *queued = vsink_rxq_data_count();
    *peak = rx_queue_peak;
    rx_queue_peak = *queued;

    vsink_irq_restore(flags);
}


/**************************************************************************
 * TIMER2 IRQ
 **************************************************************************/
void TMR2_IRQHandler(void)
{
    g_tmr2_ticks++;

    TIMER_ClearIntFlag(TIMER2);
}


/**************************************************************************
 * Delay
 **************************************************************************/
void Delay0(uint32_t ticks)
{
    uint32_t tgtTicks;

    tgtTicks = g_tmr2_ticks + ticks;

    while (g_tmr2_ticks < tgtTicks);
}


/**************************************************************************//**
 * Read exactly len bytes from USB RX circular buffer.
 *
 * Return:
 *      len : success
 *      0   : insufficient data
 *****************************************************************************/
uint32_t vsink_rxq_read(uint8_t *pdest,
                        uint32_t len,
                        VSINK_RX_POSITION *position)
{
    uint8_t *rx_buff;
    uint32_t first_part;
    uint32_t head;
    uint64_t flags;
    VSINK_RX_POSITION start;

    rx_buff = nc_ptr(_rx_mem_poll);

    /*
     * All-or-nothing read.
     *
     * IMPORTANT:
     * If queue does not contain enough data,
     * nothing is consumed.
     */
    flags = vsink_irq_save();
    if (vsink_rxq_data_count() < len)
    {
        vsink_irq_restore(flags);
        return 0;
    }

    head = q_head;
    start.offset = rx_read_offset;
    start.stream_id = rx_stream_id;
    vsink_irq_restore(flags);


    /*
     * No wrap
     */
    if (head + len <= VSINK_BUFF_SIZE)
    {
        memcpy(pdest,
               &rx_buff[head],
               len);
    }
    else
    {
        /*
         * Wrap around
         */
        first_part =
            VSINK_BUFF_SIZE - head;

        memcpy(pdest,
               &rx_buff[head],
               first_part);

        memcpy(&pdest[first_part],
               &rx_buff[0],
               len - first_part);
    }


    /*
     * Publish new consumer position only after
     * memcpy is complete.
     */
    flags = vsink_irq_save();
    if (start.stream_id != rx_stream_id)
    {
        vsink_irq_restore(flags);
        return 0;
    }
    q_head = (head + len) % VSINK_BUFF_SIZE;
    rx_read_offset += len;
    *position = start;
    vsink_irq_restore(flags);

    return len;
}


/**************************************************************************//**
 * USB Device Main Task
 *****************************************************************************/
void vUSBD_MainTask(void *pvParameters)
{
    uint8_t *rx_buff;
    uint8_t *rx_chunk;

    uint32_t t0;
    uint32_t tail;
    uint32_t first_part;
    uint32_t received_us;

    int ret;

    (void)pvParameters;


    rx_buff =
        nc_ptr(_rx_mem_poll);

    rx_chunk =
        nc_ptr(_rx_mem_chunk_poll);


    vsink_rxq_reset();


    sysprintf("\n\n");
    sysprintf("USBD VideoSink Task\n");


    while (1)
    {
        /******************************************************************
         * Wait for USB attached + configured
         ******************************************************************/
        while (1)
        {
            if (HSUSBD_IS_ATTACHED())
            {
                HSUSBD_Start();

                t0 = g_tmr2_ticks;

                while ((g_tmr2_ticks - t0) < 1000)
                {
                    if (g_hsusbd_Configured || !HSUSBD_IS_ATTACHED())
                        break;
                    vTaskDelay(1);
                }

                if (HSUSBD_IS_ATTACHED() &&
                    g_hsusbd_Configured)
                {
                    break;
                }
            }

            /*
             * Avoid burning CPU while USB is disconnected.
             */
            vTaskDelay(1);
        }


        /******************************************************************
         * USB streaming
         ******************************************************************/
        while (HSUSBD_IS_ATTACHED() &&
               g_hsusbd_Configured)
        {
            /*
             * ---------------------------------------------------------
             * IMPORTANT
             *
             * Check queue FREE SPACE BEFORE receiving another USB chunk.
             *
             * Previous code checked this AFTER q_tail was advanced.
             * That creates a risk of overwriting unread H.264 data when
             * producer is faster than consumer.
             * ---------------------------------------------------------
             */
            while (vsink_rxq_free_count() <
                   VSINK_CHUNK_SIZE)
            {
                /*
                 * USB disconnected while waiting.
                 */
                if (!HSUSBD_IS_ATTACHED() ||
                    !g_hsusbd_Configured)
                {
                    break;
                }

                /*
                 * Let video task consume queue.
                 *
                 * Do not use vTaskDelay(100) here.
                 * 100 ticks is too long for streaming.
                 */
                vTaskDelay(1);
            }


            if (!HSUSBD_IS_ATTACHED() ||
                !g_hsusbd_Configured)
            {
                break;
            }


            tail = q_tail;


            /**************************************************************
             * Case 1:
             *
             * At least one complete 16 KB area exists before buffer end.
             *
             * USB DMA can write directly into circular buffer.
             **************************************************************/
            if ((VSINK_BUFF_SIZE - tail) >=
                VSINK_CHUNK_SIZE)
            {
                ret =
                    usbd_vsink_bulk_rx(
                        &rx_buff[tail], &received_us);

                /*
                 * No packet / disconnected / error.
                 */
                if (ret <= 0)
                {
                    if (ret < 0 ||
                        !HSUSBD_IS_ATTACHED() ||
                        !g_hsusbd_Configured)
                    {
                        break;
                    }

                    vTaskDelay(1);
                    continue;
                }


                /*
                 * Defensive check.
                 */
                if (ret > VSINK_CHUNK_SIZE)
                {
                    sysprintf(
                        "USB RX invalid length: %d\n",
                        ret);

                    continue;
                }


                /*
                 * Publish q_tail only after USB data
                 * is completely available.
                 */
                vsink_rxq_publish(tail, (uint32_t)ret, received_us);
            }


            /**************************************************************
             * Case 2:
             *
             * Less than 16 KB contiguous space remains before buffer end.
             *
             * Receive into temporary chunk buffer and copy into circular
             * buffer with wrap-around.
             **************************************************************/
            else
            {
                ret =
                    usbd_vsink_bulk_rx(
                        rx_chunk, &received_us);


                /*
                 * IMPORTANT:
                 *
                 * Original code did not check ret <= 0 here before using
                 * ret in pointer arithmetic and memcpy().
                 */
                if (ret <= 0)
                {
                    if (ret < 0 ||
                        !HSUSBD_IS_ATTACHED() ||
                        !g_hsusbd_Configured)
                    {
                        break;
                    }

                    vTaskDelay(1);
                    continue;
                }


                if (ret > VSINK_CHUNK_SIZE)
                {
                    sysprintf(
                        "USB RX invalid length: %d\n",
                        ret);

                    continue;
                }


                first_part =
                    VSINK_BUFF_SIZE - tail;


                /*
                 * Packet crosses circular buffer end.
                 */
                if ((uint32_t)ret > first_part)
                {
                    memcpy(&rx_buff[tail],
                           rx_chunk,
                           first_part);

                    memcpy(&rx_buff[0],
                           &rx_chunk[first_part],
                           (uint32_t)ret -
                           first_part);
                }


                /*
                 * Entire packet still fits before buffer end.
                 */
                else
                {
                    memcpy(&rx_buff[tail],
                           rx_chunk,
                           (uint32_t)ret);
                }


                /*
                 * Publish producer pointer LAST.
                 */
                vsink_rxq_publish(tail, (uint32_t)ret, received_us);
            }
        }


        /******************************************************************
         * USB disconnected
         *
         * Drop old stream data.
         *
         * When host reconnects we want video_task to re-sync from a new
         * stream instead of consuming stale data.
         ******************************************************************/
        usbd_vsink_rx_stop();
        vsink_rxq_reset();

        vTaskDelay(1);
    }
}


/**************************************************************************//**
 * USB initialization
 *****************************************************************************/
int usbd_init(void)
{
    SYS_UnlockReg();


    sysprintf("usbd_init\n");
    fflush(stdout);


    /**********************************************************************
     * TIMER2
     **********************************************************************/
    CLK_EnableModuleClock(TMR2_MODULE);

    CLK_SetModuleClock(TMR2_MODULE,
                       CLK_CLKSEL1_TMR2SEL_HXT,
                       0);

    TIMER_Open(TIMER2,
               TIMER_PERIODIC_MODE,
               TMR2_TICKS_PER_SEC);


    g_tmr2_ticks = 0;


    TIMER_EnableInt(TIMER2);

    IRQ_SetHandler(
        (IRQn_ID_t)TMR2_IRQn,
        TMR2_IRQHandler);

    IRQ_Enable(
        (IRQn_ID_t)TMR2_IRQn);

    TIMER_Start(TIMER2);


    /**********************************************************************
     * USB Device
     **********************************************************************/
    CLK_EnableModuleClock(USBD_MODULE);


    /*
     * HSUSBD VBUS detect pin - PF15
     */
    SYS->GPF_MFPH &=
        ~SYS_GPE_MFPH_PE15MFP_Msk;

    SYS->GPF_MFPH |=
        SYS_GPF_MFPH_PF15MFP_HSUSB0_VBUSVLD;


    SYS_ResetModule(HSUSBD_RST);


    HSUSBD_Open(&gsHSInfo,
                usbd_vsink_class_request,
                NULL);


    /*
     * Endpoint configuration
     */
    usbd_vsink_config();


    /*
     * Enable HSUSBD interrupt
     */
    IRQ_SetHandler(
        (IRQn_ID_t)HSUSBD_IRQn,
        HSUSBD_IRQHandler);

    IRQ_Enable(
        (IRQn_ID_t)HSUSBD_IRQn);


    /**********************************************************************
     * Start USB task
     **********************************************************************/
    xTaskCreate(vUSBD_MainTask,
                "USBDMAIN",
                configMINIMAL_STACK_SIZE,
                NULL,
                tskIDLE_PRIORITY + 1,
                NULL);


    return 0;
}
