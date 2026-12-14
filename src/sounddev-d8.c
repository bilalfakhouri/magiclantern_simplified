/** \file
 * ASIF sound recording interface on top of Canon's SoundDev movie path,
 * for DIGIC 8 cameras (CONFIG_SOUNDDEV_D8).
 *
 * Older cameras record sound with Canon's ASIF functions: the DMA fills
 * two buffers given by ML, and a callback asks for the next one when a
 * buffer is full. DIGIC 8 cameras don't have these functions. This file
 * provides them with the same names and behaviour, so mlv_snd and other
 * users need no camera-specific code.
 *
 * Canon's calls, the same as its factory test TEST_Audio_RecStart /
 * TEST_Audio_RecStop (M50 1.1.0 E027E416 / E027E388):
 *
 *   start  SoundDev_SetWindCutMode(0), SoundDev_SetAttenuatorMode(0),
 *          SoundDev_SetInVolume(0, 0x2F)
 *          SoundDev_SetAudioInit(1, 0, 1, LPCM)   ACTRL_RecDeviceOn
 *          SoundDev_SetRecParam(&param)
 *          SoundDev_SetMovieStart(2)              ACTRL_RecStart, state 4 -> 5
 *          start callback with status 0 -> SoundDev_SetInStart()
 *   data   record callback every 0.5 s with one chunk in Canon's ring
 *          buffer: 96096 bytes of 48 kHz 16-bit stereo (0.5005 s)
 *   stop   SoundDev_SetMovieStop(3)               ACTRL_RecStop
 *          wait for the stop callback
 *          SoundDev_SetAudioEnd(4)                ACTRL_RecDeviceOff, state 5 -> 4
 *
 * Tested on M50 1.1.0 in movie LiveView with a run_test: clean 48 kHz
 * 16-bit stereo PCM, no gaps between chunks.
 *
 * Canon's calls take ACTRL's semaphores and may wait, while callers like
 * mlv_snd start recording from mlv_lite's frame processing. So the
 * Canon calls run on our own task, and StartASIFDMAADC() returns at
 * once, as on older cameras.
 */

#include "dryos.h"
#include "mem.h"
#include "sounddev-d8.h"

#ifdef CONFIG_SOUNDDEV_D8

/* ================= 1. Settings ================= */

#define SOUNDDEV_D8_SAMPLE_RATE     48000
#define SOUNDDEV_D8_BITS            16
#define SOUNDDEV_D8_CHANNELS        2
#define SOUNDDEV_D8_IN_VOLUME       0x2F    /* Canon's factory test value */

#define STOP_CBR_TIMEOUT_MS         500     /* Canon's chunks come every 0.5 s */
#define STOP_DONE_TIMEOUT_MS        2000

/* ================= 2. State ================= */

enum sounddev_d8_state
{
    SOUNDDEV_D8_IDLE,
    SOUNDDEV_D8_STARTING,       /* start requested, task not done yet */
    SOUNDDEV_D8_RUNNING,        /* Canon is recording */
};

enum sounddev_d8_command
{
    SOUNDDEV_D8_CMD_START = 1,
    SOUNDDEV_D8_CMD_STOP,
};

static volatile int state = SOUNDDEV_D8_IDLE;
static volatile int stop_cbr_called = 0;
static volatile uint32_t error_count = 0;

static struct msg_queue *command_queue = NULL;
static struct semaphore *stop_done_sem = NULL;
static struct sounddev_rec_param rec_param;

/* The two ASIF buffers: the one being filled, and the one queued next */
static uint8_t * volatile cur_buf = NULL;
static volatile uint32_t cur_size = 0;
static volatile uint32_t cur_pos = 0;
static uint8_t * volatile next_buf = NULL;
static volatile uint32_t next_size = 0;
static void (* volatile buffer_full_cbr)(void) = NULL;

/* ================= 3. Copying Canon's chunks into the ASIF buffers ================= */

/* Switch to the queued buffer, then tell the user, as ASIF does:
 * the user's callback queues the next one with SetNextASIFADCBuffer() */
static void switch_to_next_buffer(void)
{
    cur_buf = next_buf;
    cur_size = next_size;
    cur_pos = 0;
    next_buf = NULL;
    next_size = 0;

    if (buffer_full_cbr)
        buffer_full_cbr();
}

static void copy_chunk(uint32_t addr, uint32_t size)
{
    if (!addr || !size)
        return;

    /* Canon's audio DMA wrote it: read around the CPU cache */
    const uint8_t *src = UNCACHEABLE(addr);

    while (size && state == SOUNDDEV_D8_RUNNING)
    {
        if (!cur_buf || !cur_size)
            return;     /* the user gave no buffer: drop the rest */

        uint32_t n = MIN(size, cur_size - cur_pos);
        memcpy(cur_buf + cur_pos, src, n);
        cur_pos += n;
        src += n;
        size -= n;

        if (cur_pos == cur_size)
            switch_to_next_buffer();
    }
}

/* ================= 4. Canon callbacks (called from Canon's tasks) ================= */

static void sounddev_start_cbr(void *ctx, uint32_t status)
{
    /* as in Canon's factory test: start the input on status 0 */
    if (status == 0)
        SoundDev_SetInStart();
    else
        error_count++;
}

static void sounddev_rec_cbr(void *ctx, void *event)
{
    if (!event)
        return;

    uint8_t *ev = event;
    copy_chunk(MEM(ev + SOUNDDEV_EVENT_CHUNK1_ADDR), MEM(ev + SOUNDDEV_EVENT_CHUNK1_SIZE));
    copy_chunk(MEM(ev + SOUNDDEV_EVENT_CHUNK2_ADDR), MEM(ev + SOUNDDEV_EVENT_CHUNK2_SIZE));
}

static void sounddev_stop_cbr(void *ctx, void *event)
{
    stop_cbr_called = 1;
}

static void sounddev_error_cbr(void *ctx, uint32_t id)
{
    error_count++;
}

static void sounddev_unused_cbr(void *ctx, void *event)
{
}

/* ================= 5. Canon's start and stop sequences ================= */

/* Canon's sound parts must exist, and ACTRL must not be playing,
 * or ACTRL asserts */
static int sounddev_ready(void)
{
    return MEM(SOUNDDEV_APROCCTRL_PTR) && MEM(SOUNDDEV_ACTRL_PTR) &&
           MEM(SOUNDDEV_ASTRM_PTR) && MEM(SOUNDDEV_REC_PARAM_PTR) &&
           !ACTRL_IsActiveState(ACTRL_STATES_PLAYING, 0);
}

static int sounddev_start(void)
{
    if (!sounddev_ready())
    {
        printf("[sounddev] not ready\n");
        return -1;
    }

    memset(&rec_param, 0, sizeof(rec_param));
    rec_param.sample_rate = SOUNDDEV_D8_SAMPLE_RATE;
    rec_param.bits        = SOUNDDEV_D8_BITS;
    rec_param.channels    = SOUNDDEV_D8_CHANNELS;
    rec_param.format      = SOUNDDEV_FORMAT_LPCM;
    rec_param.movie_sync  = 1;
    rec_param.start_cbr   = sounddev_start_cbr;
    rec_param.rec_cbr     = sounddev_rec_cbr;
    rec_param.stop_cbr    = sounddev_stop_cbr;
    rec_param.error_cbr   = sounddev_error_cbr;
    rec_param.cbr_34      = sounddev_unused_cbr;

    stop_cbr_called = 0;
    error_count = 0;

    SoundDev_SetWindCutMode(0);
    SoundDev_SetAttenuatorMode(0);
    SoundDev_SetInVolume(0, SOUNDDEV_D8_IN_VOLUME);

    int err = SoundDev_SetAudioInit(SOUNDDEV_AUDIO_INIT_REC, 0,
                                    rec_param.movie_sync, rec_param.format);
    if (err)
    {
        printf("[sounddev] SetAudioInit: %d\n", err);
        return err;
    }

    err = SoundDev_SetRecParam(&rec_param);
    if (err)
    {
        printf("[sounddev] SetRecParam: %d\n", err);
        SoundDev_SetAudioEnd(SOUNDDEV_AUDIO_END_REC);
        return err;
    }

    /* the record callback may come as soon as the input starts */
    state = SOUNDDEV_D8_RUNNING;

    err = SoundDev_SetMovieStart(SOUNDDEV_MOVIE_START_REC);
    if (err)
    {
        printf("[sounddev] SetMovieStart: %d\n", err);
        state = SOUNDDEV_D8_STARTING;
        SoundDev_SetAudioEnd(SOUNDDEV_AUDIO_END_REC);
        return err;
    }

    return 0;
}

static void sounddev_stop(void)
{
    /* stop copying first: the user may free its buffers after we return */
    state = SOUNDDEV_D8_STARTING;

    SoundDev_SetMovieStop(SOUNDDEV_MOVIE_STOP_REC);

    for (int t = 0; t < STOP_CBR_TIMEOUT_MS && !stop_cbr_called; t += 10)
        msleep(10);

    SoundDev_SetAudioEnd(SOUNDDEV_AUDIO_END_REC);

    if (error_count)
        printf("[sounddev] %d errors while recording\n", error_count);
}

/* ================= 6. Task running the Canon calls ================= */

static void forget_buffers(void)
{
    cur_buf = NULL;
    cur_size = 0;
    cur_pos = 0;
    next_buf = NULL;
    next_size = 0;
    buffer_full_cbr = NULL;
}

static void sounddev_d8_task(void *unused)
{
    command_queue = msg_queue_create("sounddev_d8_mq", 4);
    stop_done_sem = create_named_semaphore("sounddev_d8_stop", 0);

    TASK_LOOP
    {
        uint32_t command;
        if (msg_queue_receive(command_queue, &command, 500))
            continue;

        switch (command)
        {
            case SOUNDDEV_D8_CMD_START:
                if (sounddev_start() != 0)
                {
                    /* the user gets no callbacks: its recording stays silent */
                    forget_buffers();
                    state = SOUNDDEV_D8_IDLE;
                }
                break;

            case SOUNDDEV_D8_CMD_STOP:
                if (state == SOUNDDEV_D8_RUNNING)
                    sounddev_stop();
                forget_buffers();
                state = SOUNDDEV_D8_IDLE;
                give_semaphore(stop_done_sem);
                break;
        }
    }
}

TASK_CREATE("sounddev_d8", sounddev_d8_task, 0, 0x16, 0x1000);

/* ================= 7. ASIF interface ================= */

/* Start recording into buffer1, then buffer2. cbr is called each time a
 * buffer is full; it should queue the next with SetNextASIFADCBuffer().
 * Returns at once; Canon's start runs on our task. */
int StartASIFDMAADC(void *buffer1, uint32_t size1, void *buffer2, uint32_t size2,
                    void (*cbr)(void), uint32_t cbr_ctx)
{
    if (!command_queue || state != SOUNDDEV_D8_IDLE)
        return -1;
    if (!buffer1 || !size1 || !cbr)
        return -1;

    cur_buf = buffer1;
    cur_size = size1;
    cur_pos = 0;
    next_buf = buffer2;
    next_size = buffer2 ? size2 : 0;
    buffer_full_cbr = cbr;

    state = SOUNDDEV_D8_STARTING;
    msg_queue_post(command_queue, SOUNDDEV_D8_CMD_START);
    return 0;
}

int SetNextASIFADCBuffer(void *buffer, uint32_t size)
{
    next_buf = buffer;
    next_size = size;
    return 0;
}

/* Stop recording; returns when Canon has stopped and the buffers
 * are no longer used. */
int StopASIFDMAADC(void)
{
    if (!command_queue || state == SOUNDDEV_D8_IDLE)
        return 0;

    msg_queue_post(command_queue, SOUNDDEV_D8_CMD_STOP);
    return take_semaphore(stop_done_sem, STOP_DONE_TIMEOUT_MS);
}

/* Only 48 kHz is supported: the format is fixed in SetRecParam */
void SetSamplingRate(int sample_rate, int channels)
{
    if (sample_rate != SOUNDDEV_D8_SAMPLE_RATE)
        printf("[sounddev] %d Hz not supported, recording at %d Hz\n",
               sample_rate, SOUNDDEV_D8_SAMPLE_RATE);
}

int sounddev_d8_get_format(uint32_t *sample_rate, uint32_t *bits, uint32_t *channels)
{
    *sample_rate = SOUNDDEV_D8_SAMPLE_RATE;
    *bits = SOUNDDEV_D8_BITS;
    *channels = SOUNDDEV_D8_CHANNELS;
    return 1;
}

#endif /* CONFIG_SOUNDDEV_D8 */
