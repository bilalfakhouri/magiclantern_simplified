/** \file
 * edmac-memcpy.c reimplementation for Digic 8 in general.
 */
/*
 * Copyright (C) 2024 Magic Lantern Team
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the
 * Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 */

// mimic edmac-memcpy.c
#include <dryos.h>
#include <edmac.h>
#include <edmac-memcpy.h>

#ifdef CONFIG_EDMAC_MEMCPY_D8
/*
 * EDMAC mem2mem copy
 */

/*
 * On D8 those take a list of subchips (0-6), terminated with 7.
 * Those seem to match channels: EDOMAIN_EDMAC_1_* to EDOMAIN_EDMAC_7_*
 * where SubChipID is N-1 from above.
 * If you don't wake SubChip before any edmac mmio r/w attempt, camera will
 * hard lock.
 */
extern void PwrMng_WakeSubChips(const uint32_t *list);
extern void PwrMng_SuspendSubChips(const uint32_t *list);

/*
 * Some setup for mem2mem EDMAC copy, through Canon's MemoryToMemoryEsub5.c.
 * Values are from Canon's own Esub5 user, same on M50 (0xE0B1B3BC, 0xE0B1B3F4)
 * and M6 II (0xE0CF49C0, 0xE0CF49D0).
 */
#define EDMAC_MEM2MEM_RD_CH         61  // Esub5 takes read channels 58..63
#define EDMAC_MEM2MEM_WR_CH         24
#define EDMAC_MEM2MEM_MODE          0x1 // 1 - 32bit, 2 - 64bit, 3 - 128bit
#define EDMAC_MEM2MEM_BYTES         4   // per transfer, for the mode above

static const uint32_t mem2mem_devices[] = { 4, 7 };
static uint32_t mem2mem_resources[] = { 0x5001F, 0x50023 };
#define MEM2MEM_WAIT_MS 200

/*
 * Semaphore given by the CBR.
 * We use this to distinguish between a successfull and failed data copy
 */
static struct semaphore *mem2mem_sem = NULL;

/*
 * Canon's MemoryToMemoryEsub5 methods.
 * Arrays take the read channel value first, then the write channel one.
 */
extern void MemToMemEsub5_Setup(const uint32_t channels[2]);
extern void MemToMemEsub5_Cleanup(void);
extern void MemToMemEsub5_RegisterCBR(void (*cbr)(void *), void *ctx);
extern void MemToMemEsub5_ResetCBR(void);
extern void MemToMemEsub5_SetAddress(const uint32_t addresses[2]);
extern void MemToMemEsub5_SetSize(const uintptr_t args[3]);    // read info, write info, mode
extern void MemToMemEsub5_Start(void);

/* Canon calls this once, when both channels are done */
static void mem2mem_CBR(void *arg)
{
    give_semaphore(mem2mem_sem);
}

/* returns 0 if the copy is done, an error if it timed out */
static int mem2mem_edmac_copy_d8(void *src, void *dst, struct edmac_info *src_info, struct edmac_info *dst_info)
{
    const uint32_t channels[2] = { EDMAC_MEM2MEM_RD_CH, EDMAC_MEM2MEM_WR_CH };
    const uint32_t addresses[2] = { (uint32_t)src, (uint32_t)dst };
    const uintptr_t sizes[3] = { (uintptr_t)src_info, (uintptr_t)dst_info, EDMAC_MEM2MEM_MODE };

    // drop a give from a copy that ended after its timeout
    while (take_semaphore_now(mem2mem_sem) == 0)
    {
    }

    MemToMemEsub5_Setup(channels);
    MemToMemEsub5_RegisterCBR(mem2mem_CBR, NULL);
    MemToMemEsub5_SetAddress(addresses);
    MemToMemEsub5_SetSize(sizes);
    MemToMemEsub5_Start();

    // Wait for transfer to either end or timeout
    int err = take_semaphore(mem2mem_sem, MEM2MEM_WAIT_MS);

    MemToMemEsub5_Cleanup();
    MemToMemEsub5_ResetCBR();

    return err;
}

static struct LockEntry *mem2mem_lock = NULL;
static int mem2mem_locked = 0;

void edmac_memcpy_res_lock()
{
    if (mem2mem_locked)
    {
        return;
    }

    if (!mem2mem_lock)
    {
        mem2mem_lock = CreateResLockEntry(mem2mem_resources, COUNT(mem2mem_resources));
    }

    if (!mem2mem_lock || (LockEngineResources(mem2mem_lock) & 1))
    {
        printf("EDMAC copy: ResLock fail\n");
        return;
    }

    PwrMng_WakeSubChips(mem2mem_devices);
    mem2mem_locked = 1;
}

void edmac_memcpy_res_unlock()
{
    if (!mem2mem_locked)
    {
        return;
    }

    mem2mem_locked = 0;
    PwrMng_SuspendSubChips(mem2mem_devices);
    UnLockEngineResources(mem2mem_lock);
}

// reimplement this wonderful function with mem2mem_edmac_copy_d8
void* edmac_copy_rectangle_cbr_start(void *dst, void *src,
                                     int src_width, int src_x, int src_y,
                                     int dst_width, int dst_x, int dst_y,
                                     int w, int h,
                                     void (*cbr_r)(void *), void (*cbr_w)(void *), void *cbr_ctx)
{
    // "src_width" is width of the frame including dark areas, borders etc.
    // "w" is the width of the region to copy out, e.g. if stripping the borders.

    if (!src || !dst || w <= 0 || h <= 0 || !mem2mem_sem || !mem2mem_locked)
    {
        //ASSERT(0);
        return NULL;
    }

    // w * h must be mod number of bytes per transfer, see edmac-memcpy.c
    if ((w * h) % EDMAC_MEM2MEM_BYTES)
    {
        printf("Invalid EDMAC output size: %d x %d\n", w, h);
        return NULL;
    }

    // Old code doesn't explain why it checks this, my guess is
    // because DMA transfers don't invalidate CPU cache, since
    // they're outside of the CPU.
    //ASSERT(dst == UNCACHEABLE(dst));

    /* clean the cache before reading from regular (cacheable) memory */
    /* see FIO_WriteFile for more info */
    if (src != UNCACHEABLE(src)) // inverted to make 2GB compatible
    {
        sync_caches();
    }

    /* note: src_adjusted, dst_adjusted are necessary to crop black borders, original code is:                   */
    /* uint32_t src_adjusted = ((uint32_t)src & 0x1FFFFFFF) + src_x + src_y * src_width;                         */
    /* uint32_t dst_adjusted = ((uint32_t)dst & 0x1FFFFFFF) + dst_x + dst_y * dst_width;                         */
    /* which gave courrpted frames on M5O, probably also on D8 cams, it's CACHEABLE vs UNCACHEABLE memory issue? */

    uint32_t src_adjusted = ((uint32_t)src) + src_x + src_y * src_width;
    uint32_t dst_adjusted = ((uint32_t)dst) + dst_x + dst_y * dst_width;

    struct edmac_info src_region = {
        .off1b = src_width - w,
        .xb = w,
        .yb = h - 1,
    };

    struct edmac_info dst_region = {
        .off1b = dst_width - w,
        .xb = w,
        .yb = h - 1,
    };

    if (mem2mem_edmac_copy_d8((void*)src_adjusted, (void*)dst_adjusted, &src_region, &dst_region))
    {
        // no cbr_w: mlv_lite reports "EDMAC timeout"
        return NULL;
    }

    if (cbr_r)
    {
        cbr_r(cbr_ctx);
    }
    if (cbr_w)
    {
        cbr_w(cbr_ctx); // clears edmac_active, we have no CBR to do this
    }
    return dst;
}

// dummy stubs to make mlv_lite happy
void edmac_copy_rectangle_adv_cleanup()
{
}

uint32_t edmac_read_chan = 0x6; // dummy, don't use
uint32_t edmac_write_chan = 0x6; // dummy, don't use

static void edmac_memcpy_d8_init()
{
    mem2mem_sem = create_named_semaphore("Mem2MemD8Copy", SEM_CREATE_LOCKED);
}

INIT_FUNC("edmac_memcpy_d8", edmac_memcpy_d8_init);

#endif /* CONFIG_EDMAC_MEMCPY_D8 */
