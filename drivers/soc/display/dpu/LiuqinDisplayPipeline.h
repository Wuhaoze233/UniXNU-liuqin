/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Snapdragon 8+ Gen 1)
 * Phase 3 Display Pipeline:
 *   - Dual-DSI DSC panel geometry (1800x2880 portrait scanout / 2880x1800 landscape)
 *   - Dual Layer-Mixer (LM0/LM1 900+900) SSPP source/destination rect splitting
 *   - 64x64 ARGB8888 hardware cursor plane rotation (0/90/180/270) & clipping
 *   - Zero-copy triple-buffered multi-pipe swapchain with generation fences
 *   - 60 / 120 / 144 Hz refresh rate timing profiles & HiDPI virtual scaling table
 *   - Kinetic KTZ8866 (i2c1@0x984000, addr 0x11) CIE-1931 11-bit brightness curve,
 *     thermal/low-power dimming cap, smooth frame-stepped ramp & blank preservation
 *
 * Pure ISO C11, zero dynamic allocation, zero floating point.
 * Compatible with Linux host tests and arm64e-apple-ios27.0 (-mkernel -Werror).
 */

#ifndef LIUQIN_DISPLAY_PIPELINE_H
#define LIUQIN_DISPLAY_PIPELINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Hardware geometry & SM8475 DPU 8.1 constants (aligned with board.toml/gop.toml)
 * ------------------------------------------------------------------------- */

#define LIUQIN_PANEL_PORTRAIT_W       1800u
#define LIUQIN_PANEL_PORTRAIT_H       2880u
#define LIUQIN_PANEL_LANDSCAPE_W      2880u
#define LIUQIN_PANEL_LANDSCAPE_H      1800u
#define LIUQIN_PANEL_LANDSCAPE_STRIDE 11520u /* 2880 * 4 bytes (x8r8g8b8) */
#define LIUQIN_PANEL_DPI              309u

#define LIUQIN_DPU_LM_COUNT           2u
#define LIUQIN_DPU_LM_WIDTH           900u
#define LIUQIN_DPU_LM_SPLIT_X         900u
#define LIUQIN_DPU_DSC_SLICES_PER_LM  2u
#define LIUQIN_DPU_DSC_SLICE_WIDTH    450u

#define LIUQIN_DPU_MDP_BASE           0x0AE01000ULL
#define LIUQIN_DPU_CTL0_FLUSH_OFF     0x15018u
#define LIUQIN_DPU_SPLASH_BASE        0xB8000000ULL
#define LIUQIN_DPU_SPLASH_SIZE        0x02B00000ULL

/* SM8475 DPU 8.1 SSPP register block offsets & CTL0_FLUSH bits */
#define LIUQIN_DPU_SSPP_VIG0_OFF      0x04000u
#define LIUQIN_DPU_SSPP_VIG1_OFF      0x06000u
#define LIUQIN_DPU_SSPP_VIG2_OFF      0x08000u
#define LIUQIN_DPU_SSPP_VIG3_OFF      0x0A000u
#define LIUQIN_DPU_SSPP_DMA0_OFF      0x24000u
#define LIUQIN_DPU_SSPP_DMA1_OFF      0x26000u
#define LIUQIN_DPU_SSPP_DMA2_OFF      0x28000u
#define LIUQIN_DPU_SSPP_DMA3_OFF      0x2A000u

#define LIUQIN_DPU_FLUSH_VIG0         (1u << 0)
#define LIUQIN_DPU_FLUSH_VIG1         (1u << 1)
#define LIUQIN_DPU_FLUSH_VIG2         (1u << 2)
#define LIUQIN_DPU_FLUSH_VIG3         (1u << 18)
#define LIUQIN_DPU_FLUSH_DMA0         (1u << 11)
#define LIUQIN_DPU_FLUSH_DMA1         (1u << 12)
#define LIUQIN_DPU_FLUSH_DMA2         (1u << 24)
#define LIUQIN_DPU_FLUSH_DMA3         (1u << 25)
#define LIUQIN_DPU_FLUSH_LM0          (1u << 6)
#define LIUQIN_DPU_FLUSH_LM1          (1u << 7)

/* Panel vendor identifiers (boards/liuqin/board.toml) */
#define LIUQIN_PANEL_ID_CSOT          0x5973u
#define LIUQIN_PANEL_ID_TIANMA        0x5974u

/* Timing IDs aligned with NativeLegacyDisplay.cpp IOAVVideoTimingElement */
#define LIUQIN_TIMING_ID_120HZ        1000u
#define LIUQIN_TIMING_ID_144HZ        1001u
#define LIUQIN_TIMING_ID_60HZ         1002u

#define LIUQIN_REFRESH_MIN_HZ         60u
#define LIUQIN_REFRESH_DEFAULT_HZ     120u
#define LIUQIN_REFRESH_MAX_HZ         144u
#define LIUQIN_REFRESH_PROFILE_COUNT  3u

/* Hardware cursor plane constants (64x64 ARGB8888) */
#define LIUQIN_CURSOR_WIDTH           64u
#define LIUQIN_CURSOR_HEIGHT          64u
#define LIUQIN_CURSOR_BPP             4u
#define LIUQIN_CURSOR_STRIDE          256u
#define LIUQIN_CURSOR_PIXELS          (LIUQIN_CURSOR_WIDTH * LIUQIN_CURSOR_HEIGHT)
#define LIUQIN_CURSOR_BYTES           (LIUQIN_CURSOR_PIXELS * LIUQIN_CURSOR_BPP)

/* Zero-copy triple-buffered swapchain depth */
#define LIUQIN_SWAPCHAIN_DEPTH        3u

/* HiDPI virtual scaling modes */
#define LIUQIN_HIDPI_MODE_COUNT       5u

/* Kinetic KTZ8866 backlight controller (i2c1 @ 0x00984000, addr 0x11) */
#define LIUQIN_KTZ8866_I2C_BASE       0x00984000ULL
#define LIUQIN_KTZ8866_I2C_ADDR       0x11u
#define LIUQIN_KTZ8866_REG_BRT_LSB    0x04u /* bits [2:0] */
#define LIUQIN_KTZ8866_REG_BRT_MSB    0x05u /* bits [7:0] */
#define LIUQIN_KTZ8866_NUM_SINKS      5u
#define LIUQIN_KTZ8866_MAX_LEVEL      2047u
#define LIUQIN_KTZ8866_MIN_VISIBLE    64u
#define LIUQIN_KTZ8866_DEFAULT_LEVEL  1024u

#define LIUQIN_BRIGHTNESS_MAX_U16     65535u
#define LIUQIN_BRIGHTNESS_MAX_1024    1024u

/* -------------------------------------------------------------------------
 * Status codes & enumerations
 * ------------------------------------------------------------------------- */

typedef enum LiuqinDisplayStatus {
    LIUQIN_DISP_OK               = 0,
    LIUQIN_DISP_ERR_INVALID_ARG  = -1,
    LIUQIN_DISP_ERR_UNSUPPORTED  = -2,
    LIUQIN_DISP_ERR_BUSY         = -3,
    LIUQIN_DISP_ERR_STATE        = -4,
    LIUQIN_DISP_ERR_FENCE        = -5,
    LIUQIN_DISP_ERR_BOUNDS       = -6,
    LIUQIN_DISP_ERR_ZERO_COPY    = -7
} LiuqinDisplayStatus;

typedef enum LiuqinPixelFormat {
    LIUQIN_FMT_BGRX8888 = 0x42475241u, /* 'BGRA' / x8r8g8b8 opaque scanout */
    LIUQIN_FMT_BGRA8888 = 0x26424741u, /* '&BGA' alpha-blended plane */
    LIUQIN_FMT_ARGB8888 = 0x41524742u, /* 'ARGB' hardware cursor plane */
    LIUQIN_FMT_RGBA16F  = 0x52476841u  /* 'RGhA' 64-bit half-float surface */
} LiuqinPixelFormat;

typedef enum LiuqinRotation {
    LIUQIN_ROT_0   = 0u,
    LIUQIN_ROT_90  = 90u,
    LIUQIN_ROT_180 = 180u,
    LIUQIN_ROT_270 = 270u
} LiuqinRotation;

typedef enum LiuqinSsppPipeId {
    LIUQIN_SSPP_VIG0 = 0u,
    LIUQIN_SSPP_VIG1 = 1u,
    LIUQIN_SSPP_VIG2 = 2u,
    LIUQIN_SSPP_VIG3 = 3u,
    LIUQIN_SSPP_DMA0 = 4u,
    LIUQIN_SSPP_DMA1 = 5u,
    LIUQIN_SSPP_DMA2 = 6u,
    LIUQIN_SSPP_DMA3 = 7u,
    LIUQIN_SSPP_COUNT = 8u
} LiuqinSsppPipeId;

typedef enum LiuqinSwapSlotState {
    LIUQIN_SLOT_UNREGISTERED = 0u,
    LIUQIN_SLOT_FREE         = 1u,
    LIUQIN_SLOT_ACQUIRED     = 2u,
    LIUQIN_SLOT_QUEUED       = 3u,
    LIUQIN_SLOT_SCANNING     = 4u,
    LIUQIN_SLOT_RETIRED      = 5u
} LiuqinSwapSlotState;

/* -------------------------------------------------------------------------
 * Refresh-rate timing profiles (60 / 120 / 144 Hz)
 * ------------------------------------------------------------------------- */

typedef struct LiuqinRefreshProfile {
    uint32_t timing_id;
    uint32_t refresh_hz;
    uint32_t active_w;       /* Landscape desktop active width (2880) */
    uint32_t active_h;       /* Landscape desktop active height (1800) */
    uint32_t panel_w;        /* Native portrait scanout width (1800) */
    uint32_t panel_h;        /* Native portrait scanout height (2880) */
    uint32_t h_front_porch;
    uint32_t h_sync_width;
    uint32_t h_back_porch;
    uint32_t h_total;
    uint32_t v_front_porch;
    uint32_t v_sync_width;
    uint32_t v_back_porch;
    uint32_t v_total;
    uint64_t pixel_clock_hz; /* Exact integer pixel clock */
    uint32_t frame_period_ns;
    uint32_t frame_period_us;
} LiuqinRefreshProfile;

const LiuqinRefreshProfile *liuqin_display_get_refresh_profile(uint32_t refresh_hz);
const LiuqinRefreshProfile *liuqin_display_get_refresh_profile_by_id(uint32_t timing_id);
bool liuqin_display_refresh_hz_supported(uint32_t refresh_hz);

/* -------------------------------------------------------------------------
 * HiDPI virtual scaling table
 * ------------------------------------------------------------------------- */

typedef struct LiuqinHidpiMode {
    uint32_t mode_id;
    uint32_t logical_width;
    uint32_t logical_height;
    uint32_t backing_width;
    uint32_t backing_height;
    uint32_t scale_factor; /* 1 (@1x) or 2 (@2x) */
    bool     is_hidpi;
    bool     is_default;
    const char *label;
} LiuqinHidpiMode;

uint32_t liuqin_hidpi_mode_count(void);
const LiuqinHidpiMode *liuqin_hidpi_get_mode(uint32_t index);
const LiuqinHidpiMode *liuqin_hidpi_default_mode(void);
const LiuqinHidpiMode *liuqin_hidpi_find_mode(uint32_t logical_w,
                                              uint32_t logical_h,
                                              uint32_t scale_factor);

/* -------------------------------------------------------------------------
 * Dual Layer-Mixer (LM0 + LM1, 900 + 900 px) SSPP plane splitting
 * ------------------------------------------------------------------------- */

typedef struct LiuqinSsppPipeInfo {
    LiuqinSsppPipeId pipe_id;
    uint32_t         mmio_offset;
    uint32_t         flush_bit;
    bool             supports_scale;
} LiuqinSsppPipeInfo;

typedef struct LiuqinDpuPlaneReq {
    uint64_t         iova;
    uint32_t         surface_w;
    uint32_t         surface_h;
    uint32_t         stride_bytes;
    uint32_t         bpp;        /* 4 for 32-bit BGRA/ARGB, 8 for RGBA16F */
    uint32_t         src_x;
    uint32_t         src_y;
    uint32_t         src_w;
    uint32_t         src_h;
    int32_t          dst_x;      /* Native portrait scanout space [0, 1800) */
    int32_t          dst_y;      /* Native portrait scanout space [0, 2880) */
    uint32_t         dst_w;
    uint32_t         dst_h;
    LiuqinSsppPipeId left_pipe;  /* SSPP assigned to LM0 [0, 900) */
    LiuqinSsppPipeId right_pipe; /* SSPP assigned to LM1 [900, 1800) */
} LiuqinDpuPlaneReq;

typedef struct LiuqinDpuLmSlice {
    bool             enabled;
    uint8_t          lm_index;      /* 0 = LM0 [0..900), 1 = LM1 [900..1800) */
    LiuqinSsppPipeId pipe_id;
    uint32_t         sspp_mmio_off;
    uint32_t         flush_bit;
    uint64_t         fetch_iova;    /* Base IOVA + src_y*stride + src_x*bpp */
    uint32_t         stride_bytes;
    uint32_t         src_x;
    uint32_t         src_y;
    uint32_t         src_w;
    uint32_t         src_h;
    uint32_t         panel_dst_x;   /* Global panel X coordinate */
    uint32_t         lm_dst_x;      /* Local LM X coordinate [0, 900) */
    uint32_t         dst_y;         /* Panel Y coordinate [0, 2880) */
    uint32_t         dst_w;
    uint32_t         dst_h;
} LiuqinDpuLmSlice;

typedef struct LiuqinDpuDualLmPlan {
    bool             visible;
    bool             spans_seam;
    uint8_t          lm_mask;       /* bit 0 = LM0, bit 1 = LM1 */
    uint32_t         ctl_flush_mask;
    LiuqinDpuLmSlice left;
    LiuqinDpuLmSlice right;
} LiuqinDpuDualLmPlan;

const LiuqinSsppPipeInfo *liuqin_dpu_pipe_info(LiuqinSsppPipeId pipe_id);

LiuqinDisplayStatus liuqin_dpu_split_plane_dual_lm(const LiuqinDpuPlaneReq *req,
                                                   LiuqinDpuDualLmPlan *out_plan);

/* -------------------------------------------------------------------------
 * 64x64 ARGB8888 hardware cursor plane (rotation + placement + dual-LM clip)
 * ------------------------------------------------------------------------- */

typedef struct LiuqinCursorConfig {
    uint64_t iova;       /* Backing IOVA of rotated 64x64 ARGB8888 surface */
    int32_t  pos_x;      /* Cursor logical desktop X (can be negative / edge) */
    int32_t  pos_y;      /* Cursor logical desktop Y (can be negative / edge) */
    uint32_t hot_x;      /* Hotspot X in unrotated 64x64 bitmap [0..63] */
    uint32_t hot_y;      /* Hotspot Y in unrotated 64x64 bitmap [0..63] */
    bool     visible;
} LiuqinCursorConfig;

typedef struct LiuqinCursorPlacement {
    bool                visible;
    LiuqinRotation      rotation;
    uint32_t            rotated_hot_x;
    uint32_t            rotated_hot_y;
    int32_t             panel_box_x;  /* Unclipped 64x64 top-left on 1800x2880 panel */
    int32_t             panel_box_y;
    int32_t             panel_hot_x;  /* Hotspot X in panel space */
    int32_t             panel_hot_y;  /* Hotspot Y in panel space */
    LiuqinDpuDualLmPlan lm_plan;      /* Clipped & split across LM0/LM1 seam */
} LiuqinCursorPlacement;

LiuqinDisplayStatus liuqin_cursor_rotate_argb8888(const uint32_t *src_pixels,
                                                  uint32_t *dst_pixels,
                                                  LiuqinRotation rotation,
                                                  uint32_t hot_x,
                                                  uint32_t hot_y,
                                                  uint32_t *out_hot_x,
                                                  uint32_t *out_hot_y);

LiuqinDisplayStatus liuqin_cursor_place(const LiuqinCursorConfig *cursor,
                                        LiuqinRotation panel_rotation,
                                        LiuqinSsppPipeId left_pipe,
                                        LiuqinSsppPipeId right_pipe,
                                        LiuqinCursorPlacement *out_placement);

/* -------------------------------------------------------------------------
 * Zero-copy triple-buffered multi-pipe swapchain
 * ------------------------------------------------------------------------- */

typedef struct LiuqinSwapBuffer {
    uint32_t            slot_index;
    LiuqinSwapSlotState state;
    uint64_t            iova;
    uint64_t            phys_addr;
    uint32_t            width;
    uint32_t            height;
    uint32_t            stride_bytes;
    LiuqinPixelFormat   format;
    uint64_t            generation;
    uint64_t            submit_time_ns;
    uint64_t            latch_time_ns;
    uint64_t            retire_time_ns;
    bool                zero_copy;
} LiuqinSwapBuffer;

typedef struct LiuqinVsyncResult {
    bool     flipped;
    bool     retired;
    uint32_t scanning_slot;
    uint64_t scanning_fence;
    uint32_t retired_slot;
    uint64_t retired_fence;
    uint64_t vsync_time_ns;
    LiuqinDpuDualLmPlan scanout_plan;
} LiuqinVsyncResult;

typedef struct LiuqinSwapchain {
    LiuqinSwapBuffer    slots[LIUQIN_SWAPCHAIN_DEPTH];
    uint32_t            pending_queue[LIUQIN_SWAPCHAIN_DEPTH];
    uint32_t            pending_head;
    uint32_t            pending_tail;
    uint32_t            pending_count;
    int32_t             scanning_slot; /* -1 when none latched yet */
    uint64_t            next_generation;
    uint64_t            last_retired_fence;
    uint32_t            refresh_hz;
    uint32_t            frame_period_ns;
    uint32_t            width;
    uint32_t            height;
    uint32_t            stride_bytes;
    LiuqinSsppPipeId    left_pipe;
    LiuqinSsppPipeId    right_pipe;
    uint64_t            vsync_count;
    uint64_t            flips_completed;
    uint64_t            zero_copy_flips;
    uint64_t            cpu_copy_bytes;
    uint64_t            acquire_busy_count;
    uint64_t            last_vsync_ns;
} LiuqinSwapchain;

LiuqinDisplayStatus liuqin_swapchain_init(LiuqinSwapchain *sc,
                                          uint32_t refresh_hz,
                                          uint32_t width,
                                          uint32_t height,
                                          uint32_t stride_bytes);

LiuqinDisplayStatus liuqin_swapchain_register_buffer(LiuqinSwapchain *sc,
                                                     uint32_t slot_index,
                                                     uint64_t iova,
                                                     uint64_t phys_addr,
                                                     uint32_t width,
                                                     uint32_t height,
                                                     uint32_t stride_bytes,
                                                     LiuqinPixelFormat format);

LiuqinDisplayStatus liuqin_swapchain_set_refresh_hz(LiuqinSwapchain *sc,
                                                    uint32_t refresh_hz);

LiuqinDisplayStatus liuqin_swapchain_acquire(LiuqinSwapchain *sc,
                                             uint32_t *out_slot,
                                             uint64_t *out_fence);

LiuqinDisplayStatus liuqin_swapchain_queue(LiuqinSwapchain *sc,
                                           uint32_t slot_index,
                                           uint64_t fence,
                                           uint64_t submit_time_ns);

LiuqinDisplayStatus liuqin_swapchain_vsync_retire(LiuqinSwapchain *sc,
                                                  uint64_t vsync_time_ns,
                                                  LiuqinVsyncResult *out_result);

LiuqinDisplayStatus liuqin_swapchain_release(LiuqinSwapchain *sc,
                                             uint32_t slot_index,
                                             uint64_t fence);

/* -------------------------------------------------------------------------
 * Kinetic KTZ8866 CIE-1931 brightness curve, thermal cap, ramp & blank state
 * ------------------------------------------------------------------------- */

typedef struct LiuqinKtz8866Regs {
    uint16_t level; /* 11-bit level [0..2047] */
    uint8_t  lsb;   /* BL_BRT_LSB (0x04) bits [2:0] */
    uint8_t  msb;   /* BL_BRT_MSB (0x05) bits [7:0] */
} LiuqinKtz8866Regs;

typedef struct LiuqinBrightnessController {
    uint16_t user_u16;           /* Requested macOS normalized brightness [0..65535] */
    uint16_t desired_hw;         /* Uncapped CIE-1931 KTZ8866 target [0..2047] */
    uint16_t effective_target_hw;/* Clamped by thermal & low-power caps [0..2047] */
    uint16_t current_hw;         /* Currently programmed hardware level [0..2047] */
    uint16_t saved_unblank_u16;  /* Preserved across blank/unblank */
    uint16_t saved_unblank_hw;   /* Preserved across blank/unblank */
    uint16_t thermal_cap_hw;     /* Max allowed hardware code [0..2047] */
    uint16_t low_power_cap_hw;   /* Low-power dimming ceiling [0..2047] */
    bool     low_power_enabled;
    bool     blanked;
    uint16_t ramp_start_hw;
    uint16_t ramp_step_index;
    uint16_t ramp_total_steps;
} LiuqinBrightnessController;

void liuqin_ktz8866_pack_regs(uint16_t level, LiuqinKtz8866Regs *out_regs);
uint16_t liuqin_ktz8866_unpack_regs(uint8_t lsb, uint8_t msb);

uint16_t liuqin_ktz8866_u16_to_level(uint16_t value_u16);
uint16_t liuqin_ktz8866_1024_to_level(uint32_t value_1024);
uint16_t liuqin_ktz8866_level_to_u16(uint16_t hw_level);
uint32_t liuqin_ktz8866_level_to_1024(uint16_t hw_level);

void liuqin_brightness_init(LiuqinBrightnessController *ctrl, uint16_t initial_hw_level);

LiuqinDisplayStatus liuqin_brightness_set_target_u16(LiuqinBrightnessController *ctrl,
                                                     uint16_t value_u16,
                                                     uint16_t ramp_frames,
                                                     LiuqinKtz8866Regs *out_immediate);

LiuqinDisplayStatus liuqin_brightness_set_target_1024(LiuqinBrightnessController *ctrl,
                                                      uint32_t value_1024,
                                                      uint16_t ramp_frames,
                                                      LiuqinKtz8866Regs *out_immediate);

LiuqinDisplayStatus liuqin_brightness_set_thermal_cap(LiuqinBrightnessController *ctrl,
                                                      uint16_t max_hw_level,
                                                      uint16_t ramp_frames,
                                                      LiuqinKtz8866Regs *out_immediate);

LiuqinDisplayStatus liuqin_brightness_set_low_power(LiuqinBrightnessController *ctrl,
                                                    bool enabled,
                                                    uint16_t cap_hw_level,
                                                    uint16_t ramp_frames,
                                                    LiuqinKtz8866Regs *out_immediate);

bool liuqin_brightness_step_frame(LiuqinBrightnessController *ctrl,
                                  LiuqinKtz8866Regs *out_regs);

LiuqinDisplayStatus liuqin_brightness_set_blank(LiuqinBrightnessController *ctrl,
                                                bool blank,
                                                uint16_t unblank_ramp_frames,
                                                LiuqinKtz8866Regs *out_regs);

bool liuqin_brightness_is_ramping(const LiuqinBrightnessController *ctrl);

/* -------------------------------------------------------------------------
 * IOKit / Host Display-Backlight Bridge C ABI (LiuqinDisplayBacklightBridge.cpp)
 * ------------------------------------------------------------------------- */

typedef void (*LiuqinBacklightHwWriteFn)(uint16_t level,
                                         uint8_t lsb,
                                         uint8_t msb,
                                         void *ctx);

typedef void (*LiuqinBacklightHwBlankFn)(bool blank, void *ctx);

typedef struct LiuqinDisplayBridgeStatus {
    bool     initialized;
    bool     blanked;
    bool     low_power_enabled;
    bool     ramping;
    uint16_t user_u16;
    uint32_t user_1024;
    uint16_t current_hw_level;
    uint16_t target_hw_level;
    uint16_t thermal_cap_hw;
    uint8_t  last_lsb;
    uint8_t  last_msb;
    uint32_t hidpi_mode_index;
    uint32_t logical_width;
    uint32_t logical_height;
    uint32_t scale_factor;
    uint32_t refresh_hz;
    uint32_t timing_id;
    uint64_t hw_write_count;
} LiuqinDisplayBridgeStatus;

LiuqinDisplayStatus liuqin_display_bridge_init(uint16_t initial_ktz_level,
                                               uint32_t initial_refresh_hz);
void liuqin_display_bridge_shutdown(void);
void liuqin_display_bridge_set_hw_hook(LiuqinBacklightHwWriteFn write_fn,
                                       LiuqinBacklightHwBlankFn blank_fn,
                                       void *ctx);
LiuqinDisplayStatus liuqin_display_bridge_set_brightness_1024(uint32_t value_1024,
                                                              uint16_t ramp_frames);
LiuqinDisplayStatus liuqin_display_bridge_set_brightness_u16(uint16_t value_u16,
                                                             uint16_t ramp_frames);
bool liuqin_display_bridge_tick_vsync(void);
LiuqinDisplayStatus liuqin_display_bridge_set_blank(bool blank,
                                                    uint16_t unblank_ramp_frames);
LiuqinDisplayStatus liuqin_display_bridge_set_thermal_cap(uint16_t max_hw_level,
                                                          uint16_t ramp_frames);
LiuqinDisplayStatus liuqin_display_bridge_set_low_power(bool enabled,
                                                        uint16_t cap_hw_level,
                                                        uint16_t ramp_frames);
LiuqinDisplayStatus liuqin_display_bridge_select_hidpi_mode(uint32_t mode_index);
LiuqinDisplayStatus liuqin_display_bridge_set_refresh_hz(uint32_t refresh_hz);
LiuqinDisplayStatus liuqin_display_bridge_get_status(LiuqinDisplayBridgeStatus *out_status);
#ifdef KERNEL
void liuqin_display_bridge_start_service(uint16_t initial_ktz_level);
#endif

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_DISPLAY_PIPELINE_H */
