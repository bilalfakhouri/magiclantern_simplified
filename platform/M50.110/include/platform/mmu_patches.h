#ifndef __PLATFORM_MMU_PATCHES_H__
#define __PLATFORM_MMU_PATCHES_H__

#include "patch.h"
#include "consts.h"

extern void raw_lv_pitch_hook(void);

#if CONFIG_FW_VERSION == 110 // ensure our hard-coded patch addresses are not broken
                             // by a FW upgrade

// Data patches this early on Digic 8 don't seem to work.
// It looks like ROM1 isn't properly mapped or initialised
// at that time, so accesses fail.
struct patch early_data_patches[] =
{

};

struct patch normal_data_patches[] =
{

};


struct function_hook_patch early_code_patches[] =
{

};

struct function_hook_patch normal_code_patches[] =
{
    {
        // pitch for 12 / 10-bit RAW LiveView, see raw.c
        .patch_addr = RAW_LV_PITCH_ADDR,
        .orig_content = RAW_LV_PITCH_ORIG,
        .target_function_addr = (uint32_t)raw_lv_pitch_hook,
        .description = "RAW pitch"
    }
};

#endif // M50 FW_VERSION 110

#endif // __PLATFORM_MMU_PATCHES_H__
