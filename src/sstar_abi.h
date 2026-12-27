#ifndef EGOMOD_SSTAR_ABI_H
#define EGOMOD_SSTAR_ABI_H

#include <stdint.h>

/*
 * Binary-verified SigmaStar M6 (SSC338Q) MI_* ABI structures
 * extracted from firmware update_v3.0.17.ego (libmi_disp.so, libmi_scl.so, eagle, cardv).
 */

typedef struct {
    uint16_t u16X;
    uint16_t u16Y;
    uint16_t u16Width;
    uint16_t u16Height;
} MI_SYS_WindowRect_t; /* 8 bytes */

typedef MI_SYS_WindowRect_t MI_DISP_VidWinRect_t; /* 8 bytes */

typedef struct {
    MI_DISP_VidWinRect_t stDispWin; /* +0..7 */
    uint16_t u16SrcWidth;           /* +8..9 */
    uint16_t u16SrcHeight;          /* +10..11 */
} MI_DISP_InputPortAttr_t;          /* 12 bytes */

typedef struct {
    MI_SYS_WindowRect_t stSCLOutCropRect; /* +0x00..0x07 (8 bytes: crop in SCL input coords) */
    uint16_t            u16OutWidth;      /* +0x08..0x09 (scaled output width) */
    uint16_t            u16OutHeight;     /* +0x0a..0x0b (scaled output height) */
    uint8_t             bMirror;          /* +0x0c */
    uint8_t             bFlip;            /* +0x0d */
    uint8_t             _pad[2];          /* +0x0e..0x0f */
    uint32_t            ePixelFormat;     /* +0x10..0x13 */
    uint32_t            eCompressMode;    /* +0x14..0x17 */
} MI_SCL_OutPortParam_t;                  /* 24 bytes (0x18, verified in libmi_scl.so @ 0xe9c) */

typedef struct {
    uint32_t ePixelFormat;  /* +0x00 */
    uint32_t u32Width;      /* +0x04 */
    uint32_t u32Height;     /* +0x08 */
    uint32_t _pad;          /* +0x0c (8-byte align for phyAddr) */
    uint64_t phyAddr[2];    /* +0x10..0x1f */
    uint32_t u32Stride[2];  /* +0x20..0x27 */
    uint32_t u32BuffSize;   /* +0x28..0x2b */
    uint32_t _pad2;         /* +0x2c..0x2f -> total 0x30 (48 bytes) */
} MI_SCL_DirectBuf_t;

typedef struct {
    uint32_t u32Width;
    uint32_t u32Height;
    uint32_t u32PixelFormat;
    uint32_t u32ChnW;
    uint32_t u32ChnH;
} MI_JPD_StreamInfo_raw_t; /* 20 bytes (sp+0x0c..0x20 in KSSCameraPlayer::displayJpg) */

typedef struct {
    uint8_t raw[44];
} MI_JPD_DirectOutputBuf_raw_t; /* 44 bytes (sp+0x20..0x4c in KSSCameraPlayer::displayJpg) */

/*
 * IPC message from libegomod_eagle.so -> libegomod_cardv.so
 * over abstract UNIX datagram socket "\0egomod_zoom".
 */
#define EGOMOD_ZOOM_SOCK_NAME "egomod_zoom"
#define EGOMOD_ZOOM_MAGIC     0x45474F5Au /* "EGOZ" */

typedef struct {
    uint32_t magic;
    uint32_t seq;
    float    zoom;     /* 1.0 = no zoom, >1.0 = magnified preview */
    float    pan_x;    /* 0.0..1.0 normalized viewport center X (landscape) */
    float    pan_y;    /* 0.0..1.0 normalized viewport center Y (landscape) */
    uint32_t flags;    /* bit 0 = force reset; value 2 = query live VCM focus distance */
} egomod_zoom_msg_t;

#define EGOMOD_FLAG_RESET_ZOOM     1u
#define EGOMOD_FLAG_QUERY_FOCUS    2u
#define EGOMOD_FLAG_USER_ACTIVITY  3u /* wake sensor from idle FPS */
#define EGOMOD_FLAG_PLAYBACK_STATE 4u /* zoom > 0.5 => entered album, <= 0.5 => left album */
#define EGOMOD_FLAG_VIDEO_CFG      5u /* zoom = preset index (0..6) for custom video recording */

#define EGOMOD_VIDEO_CFG_PATH      "/data/egomod_video.cfg"

typedef struct {
    const char *label;    /* concise label on Settings main page */
    const char *detail;   /* full label inside Video Mode submenu */
    uint32_t    w;
    uint32_t    h;
    uint32_t    fps;
    uint32_t    bitrate;
    uint32_t    snr_mode; /* OV48B mode: 3=1080p60, 4=1080p30, 6=720p120(VTS=833) */
} egomod_video_preset_t;

#define EGOMOD_VIDEO_PRESET_COUNT 7

static const egomod_video_preset_t g_egomod_video_presets[EGOMOD_VIDEO_PRESET_COUNT] = {
    { "原厂默认", "默认 (原厂 30/60fps)", 0,    0,   0,        0, 0 },
    { "1080P 60", "3840x1080 60fps",      3840, 1080,  60, 60000000, 3 },
    { "1080P 30", "3840x1080 30fps",      3840, 1080,  30, 40000000, 4 },
    { "720P 120", "2560x720 120fps",      2560,  720, 120, 50000000, 6 },
    { "720P 60",  "2560x720 60fps",       2560,  720,  60, 30000000, 3 },
    { "540P 120", "1920x540 120fps",      1920,  540, 120, 30000000, 6 },
    { "360P 120", "1280x360 120fps",      1280,  360, 120, 15000000, 6 },
};

typedef struct {
    uint32_t magic;    /* EGOMOD_ZOOM_MAGIC */
    uint32_t dist_mm;  /* live VCM focus distance in mm (0 if unavailable) */
    uint16_t dac0;     /* raw VCM DAC cam0 */
    uint16_t dac1;     /* raw VCM DAC cam1 */
} egomod_focus_reply_t;

/*
 * Runtime configuration read from /data/egomod.conf (optional).
 */
typedef struct {
    int   enable_stepless_focus; /* default 1 */
    int   focus_min_mm;          /* default 80 (8.0 cm) */
    int   focus_max_mm;          /* default 5000 (500 cm) */
    int   enable_preview_zoom;   /* default 1 */
    int   enable_album_zoom;     /* default 1 */
    float preview_max_zoom;      /* default 4.0 */
    float album_max_zoom;        /* default 8.0 */
    int   preview_zoom_backend;  /* 0=auto (DISP), 1=SCL0, 2=DISP */
    int   touch_swap_xy;         /* default 1 (matches rotate=270) */
    int   touch_inv_x;           /* default 1 */
    int   touch_inv_y;           /* default 1 */
    int   pan_inv_x;             /* default 0 */
    int   pan_inv_y;             /* default 0 */
    /* Extreme power & thermal optimizations */
    int   enable_imu_sleep;      /* default 1: pause IMU FIFO when not recording video */
    int   enable_audio_sleep;    /* default 1: pause MI_AI ADC & AudioIn_Task when not recording */
    int   enable_sensor_idle;    /* default 1: drop preview FPS when untouched */
    int   idle_timeout_sec;      /* default 8s before entering idle preview FPS */
    int   idle_preview_fps;      /* default 30 fps during untouched preview */
    int   enable_album_snr_off;  /* default 1: suspend dual OV48B sensors in Album Playback */
    int   enable_idle_cpu_cap;   /* default 1: dynamically cap CPU to cpu_min_khz (400MHz) on idle/album */
    int   enable_idle_dim;       /* default 1: gently dim LCD backlight when untouched */
    int   idle_dim_sec;          /* default 15s before gentle backlight dim */
    int   idle_dim_pct;          /* default 40% of current brightness when dimmed */
    int   enable_cpu_dvfs;       /* default 1: unlock 400..800 MHz cpufreq DVFS */
    int   cpu_min_khz;           /* default 400000 */
    int   cpu_max_khz;           /* default 800000 */
    int   enable_sys_cleanup;    /* default 1: silence logs, down eth0/1, rmmod unused */
    int   unload_unused_wifi;    /* default 1: rmmod bcmdhd if Wi-Fi is off */
    /* Eagle periodic refresh / repaint refactoring */
    int   eagle_date_check_ms;    /* default 60000: date-range safety check cadence */
    int   eagle_battery_poll_ms;  /* default 2000: camera battery/storage polling cadence */
    int   eagle_battery_dedupe;   /* default 1: skip unchanged top-bar battery updates */
    int   debug_log;             /* default 0 (set 1 to log to /tmp/egomod_*.log) */
} egomod_cfg_t;

#endif /* EGOMOD_SSTAR_ABI_H */
