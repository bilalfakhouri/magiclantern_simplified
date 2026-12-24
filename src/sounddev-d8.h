/** \file
 * Sound recording through Canon's SoundDev movie path (DIGIC 8).
 *
 * DIGIC 8 cameras don't have the ASIF functions older cameras use for
 * sound recording (StartASIFDMAADC and friends). Canon records movie
 * sound through layers of its own code instead:
 *
 *   ACTRL      state machine that owns the audio device (AudioCtrl.c)
 *   SoundDev   the API used here (SoundApi.c)
 *   AStrm      the stream that delivers recorded chunks ("[ASIF]" in logs)
 *   AprocCtrl  owns the buffer the sound is recorded into
 *
 * sounddev-d8.c provides the old ASIF functions on top of this, so
 * modules like mlv_snd work unchanged. Found on EOS M50 1.1.0; the
 * M6 Mark II and EOS R have the same functions by name.
 *
 * M6 Mark II 1.1.1 (Canon's newer AudioDS code) takes a larger
 * parameter block in SoundDev_SetRecParam, with the same fields in
 * other places: CONFIG_SOUNDDEV_REC_PARAM_V2.
 */

#ifndef _sounddev_d8_h_
#define _sounddev_d8_h_

#include <stdint.h>
#include "compiler.h"     /* SIZE_CHECK_STRUCT */

/* ---- SoundDev_SetRecParam's parameter block ---- */

#define SOUNDDEV_FORMAT_AAC     0   /* Canon encodes AAC-LC itself */
#define SOUNDDEV_FORMAT_LPCM    1   /* plain 16-bit PCM */

struct sounddev_rec_event;

#ifndef CONFIG_SOUNDDEV_REC_PARAM_V2

/* 0x3C bytes */
struct sounddev_rec_param
{
    uint32_t sample_rate;                       /* 0x00: 48000 */
    uint32_t bits;                              /* 0x04: 16 */
    uint32_t channels;                          /* 0x08: 2 */
    uint32_t format;                            /* 0x0C: SOUNDDEV_FORMAT_* */
    uint32_t codec_delay;                       /* 0x10: AAC only, 0..5000 */
    uint32_t unknown_14;                        /* 0x14: 0 */
    uint32_t movie_sync;                        /* 0x18: 0..7, 1 in Canon's test */
    void (*start_cbr)(void *ctx, uint32_t status);  /* 0x1C: required */
    void (*rec_cbr)(void *ctx, struct sounddev_rec_event *event);   /* 0x20: required */
    void (*stop_cbr)(void *ctx, void *event);       /* 0x24: required */
    void *unknown_28;                           /* 0x28: 0 */
    void (*error_cbr)(void *ctx, uint32_t id);      /* 0x2C: Canon's default if NULL */
    void *unknown_30;                           /* 0x30: 0 */
    void (*pause_cbr)(void *ctx, void *event);      /* 0x34: not seen called */
    uint32_t is_mute;                           /* 0x38: 0 or 1 */
};
SIZE_CHECK_STRUCT(sounddev_rec_param, 0x3C);

#else

/* 0x4C bytes, M6 Mark II; from SoundDev_SetRecParam and the defaults
 * of Canon's factory test TEST_Audio_SetRecParam */
struct sounddev_rec_param
{
    uint32_t unknown_00;                        /* 0x00: 0 */
    uint32_t hdmi_delay;                        /* 0x04: 0, checked by SetAudioInit */
    uint32_t movie_sync;                        /* 0x08: 1 in Canon's test */
    void (*pause_cbr)(void *ctx, void *event);      /* 0x0C */
    uint32_t is_mute;                           /* 0x10: 0 or 1 */
    uint32_t unknown_14;                        /* 0x14: 0 */
    uint32_t unknown_18;                        /* 0x18: 0 */
    uint32_t format;                            /* 0x1C: SOUNDDEV_FORMAT_* */
    uint32_t sample_rate;                       /* 0x20: 48000 */
    uint32_t bits;                              /* 0x24: 16 */
    uint32_t channels;                          /* 0x28: 2 */
    uint32_t unknown_2c;                        /* 0x2C: not used by Canon */
    uint32_t codec_delay;                       /* 0x30: AAC only */
    uint32_t unknown_34;                        /* 0x34: 0 */
    void (*start_cbr)(void *ctx, uint32_t status);  /* 0x38: required */
    void (*rec_cbr)(void *ctx, struct sounddev_rec_event *event);   /* 0x3C: required */
    void (*stop_cbr)(void *ctx, void *event);       /* 0x40: required */
    void *unknown_44;                           /* 0x44: 0 */
    void (*error_cbr)(void *ctx, uint32_t id);      /* 0x48: Canon's default if NULL */
};
SIZE_CHECK_STRUCT(sounddev_rec_param, 0x4C);

#endif

/* ---- The record callback's event, only the chunks are known ---- */

struct sounddev_rec_event
{
    uint8_t unknown_00[0xD4];
    struct
    {
        uint32_t addr;
        uint32_t size;
    } chunk[2];                                 /* 0xD4: the second when the ring buffer wraps */
};
SIZE_CHECK_STRUCT(sounddev_rec_event, 0xE4);

/* ---- Command values ---- */

#define SOUNDDEV_AUDIO_INIT_REC     1   /* SetAudioInit:  -> ACTRL_RecDeviceOn  */
#define SOUNDDEV_MOVIE_START_REC    2   /* SetMovieStart: -> ACTRL_RecStart     */
#define SOUNDDEV_MOVIE_STOP_REC     3   /* SetMovieStop:  -> ACTRL_RecStop      */
#define SOUNDDEV_AUDIO_END_REC      4   /* SetAudioEnd:   -> ACTRL_RecDeviceOff */

/* ACTRL asserts if asked to record while it's in one of these states
 * (2 and 3, "playing"); ACTRL_IsActiveState() checks a mask of states */
#define ACTRL_STATES_PLAYING        0x11

/* ---- Canon functions (stubs.S) ---- */

extern int SoundDev_SetAudioInit(int command, int unknown, int movie_sync, int format);
extern int SoundDev_SetRecParam(const struct sounddev_rec_param *param);
extern int SoundDev_SetMovieStart(int command);
extern int SoundDev_SetInStart(void);
extern int SoundDev_SetMovieStop(int command);
extern int SoundDev_SetAudioEnd(int command);
extern int ACTRL_IsActiveState(int state_mask, int lock);

/* ---- For modules ---- */

/* The only format this camera records: returns 1 and fills in the
 * values. Modules declare it weak, so it returns 0 on other cameras. */
int sounddev_d8_get_format(uint32_t *sample_rate, uint32_t *bits, uint32_t *channels);

#endif /* _sounddev_d8_h_ */
