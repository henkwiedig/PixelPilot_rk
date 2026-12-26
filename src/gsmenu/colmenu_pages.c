/*
 * colmenu_pages — the full PixelPilot menu tree as data. This replaces the
 * lv_menu builders in ui.c / gs_*.c / air_*.c. Every parameter maps to the same
 * `gsmenu.sh get/set <type> <page> <param>` protocol the old menu used.
 *
 * Parameter pages are plain tables. Actions and WiFi are dynamic (build fns).
 * A few device screens (DVR-Player, TX-Profiles) are launched via the app's
 * existing screens; see colmenu_pages_open_*.
 */
#include <lvgl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <strings.h>      /* strcasecmp */
#include <sys/stat.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include "colmenu.h"
#include "colmenu_pages.h"
#include "osd_editor_menu.h"
#include "bind_dialog.h"    /* bind_dialog_trigger(): GS -> Artosyn -> Bind */
#include "datetime_dialog.h"
#include "helper.h"       /* show_restart_notice(), find_first_focusable_obj() */
#include "../menu.h"      /* MenuAction, screens */
#include "../main.h"      /* sig_handler() — graceful shutdown / restart */
#include "../osd.h"       /* osd_flush_facts() — clear stale per-mode facts on RX mode switch */
#ifndef USE_SIMULATOR
#include "../drm.h"       /* gamma_lut_controller, gamma_lut_enable/disable */
#endif
#include "gs_scripts.h"   /* dynamic /media/dvr/scripts lookup + runner */
#include "headtrack.h"    /* gs-headtrack: installed?, re-centre */

extern MenuAction airactions[]; extern size_t airactions_count;
extern MenuAction gsactions[];  extern size_t gsactions_count;
extern enum RXMode RXMODE;

extern int  audio_get_enabled(void);
extern void audio_set_enabled(int enabled);
extern void audio_set_device(const char * device);
extern void audio_set_volume(int percent);

/* Live Colortrans / Video scale apply their effect to the DRM/GL pipeline live,
 * as the old gs_system.c widget callbacks did — a gsmenu.sh set alone won't. */
extern bool  enable_live_colortrans;
extern float live_colortrans_gain;
extern float live_colortrans_offset;
#ifndef USE_SIMULATOR
extern gamma_lut_controller lut_ctrl;
extern bool mavlink_dvr_on_arm;              /* main.cpp */
void dvr_reenc_notify_colortrans(int enabled);
void drm_set_video_scale(float factor);
#ifndef USE_SIMULATOR
int vsync_lock_active(void);                 /* main.cpp */
void vsync_lock_set_smoothness(int level);   /* main.cpp */
#endif
/* DVR backend live setters — mirror the old gs_system.c widget callbacks so a
 * change takes effect immediately (a gsmenu.sh set alone only applies on restart). */
void dvr_reenc_set_osd(int enabled);
void dvr_reenc_set_fps(int fps);
void dvr_reenc_set_bitrate(int kbps);
void dvr_reenc_set_codec(int idx);
void dvr_reenc_set_resolution(int idx);
void dvr_set_mode(int mode);
void dvr_set_max_size(int mb);
void dvr_start_all(void);
void dvr_stop_all(void);
#endif

static void on_live_colortrans(const char * value)
{
    bool on = value && strcmp(value, "on") == 0;
    if(on) {
#ifndef USE_SIMULATOR
        gamma_lut_enable(&lut_ctrl, live_colortrans_offset, live_colortrans_gain);
#endif
        enable_live_colortrans = true;
    } else {
#ifndef USE_SIMULATOR
        gamma_lut_disable(&lut_ctrl);
#endif
        enable_live_colortrans = false;
    }
    lv_obj_invalidate(lv_screen_active());
#ifndef USE_SIMULATOR
    dvr_reenc_notify_colortrans(on ? 1 : 0);
#endif
    printf("Live colortrans %s (offset=%f, gain=%f)\n",
           on ? "ENABLED" : "DISABLED", live_colortrans_offset, live_colortrans_gain);
    fflush(stdout);
}

static void on_video_scale(const char * value)
{
    float factor = value ? (float)atof(value) : 1.0f;
#ifndef USE_SIMULATOR
    drm_set_video_scale(factor);
#else
    printf("drm_set_video_scale(%.2f);\n", factor);
    fflush(stdout);
#endif
}

/* OSD Size: the goggles' own OSD rebuilt at once at the new size (osd_set_size);
 * gsmenu.sh keeps it in /etc/default/pixelpilot (PIXELPILOT_OSD_SIZE) for the
 * next start. Menu callbacks run with the OSD lock held, as it needs. */
static void on_osd_size(const char * value)
{
    if(value && !osd_set_size(value)) printf("unknown OSD size %s\n", value);
}

/* Smoothness: the vsync lock's quantile + margin limit + extra wait (VsyncLock::smoothness),
 * applied live as the slider moves; gsmenu.sh keeps the level in
 * /etc/default/pixelpilot (PIXELPILOT_VSYNC_SMOOTHNESS) for the next start.
 * Only while the display is locked to the video (--vsync-lock). */
static void on_smoothness(const char * value)
{
    int level = value ? atoi(value) : 4;
#ifndef USE_SIMULATOR
    vsync_lock_set_smoothness(level);
#else
    printf("vsync_lock_set_smoothness(%d);\n", level);
    fflush(stdout);
#endif
}
static bool smoothness_available(void)
{
#ifndef USE_SIMULATOR
    return vsync_lock_active() != 0;
#else
    return true;
#endif
}

/* ── GS live-apply hooks ─────────────────────────────────────────────────────
 * These restore the "apply immediately" behaviour the old gs_system.c widget
 * callbacks had. Without them a menu change would only persist to config
 * (gsmenu.sh) and take effect on the next restart. Used by the DVR, audio and
 * other receiver settings. The value strings come straight from gsmenu.sh's
 * option lists. In the simulator there's no backend, so we just print the call. */
#ifdef USE_SIMULATOR
#define MENU_LIVE(call, fmt, ...) do { printf(fmt "\n", __VA_ARGS__); fflush(stdout); } while(0)
#else
#define MENU_LIVE(call, fmt, ...) do { call; } while(0)
#endif

static void on_rec_enabled(const char * value)   /* start/stop recording now */
{
    int on = value && strcmp(value, "on") == 0;
    if(on) MENU_LIVE(dvr_start_all(), "dvr_start_all()%s", "");
    else   MENU_LIVE(dvr_stop_all(),  "dvr_stop_all()%s",  "");
}
static void on_dvr_osd(const char * value)       /* burn OSD into the re-encode */
{
    int on = (value && strcmp(value, "on") == 0) ? 1 : 0;
    MENU_LIVE(dvr_reenc_set_osd(on), "dvr_reenc_set_osd(%d)", on);
}
static void on_dvr_mode(const char * value)      /* raw=0, reencode=1, both=2 */
{
    int mode = 0;
    if(value) { if(!strcmp(value, "reencode")) mode = 1; else if(!strcmp(value, "both")) mode = 2; }
    MENU_LIVE(dvr_set_mode(mode), "dvr_set_mode(%d)", mode);
}
static void on_dvr_max_size(const char * value)  /* param is in units of 100 MB */
{
    int mb = (value ? atoi(value) : 0) * 100;
    MENU_LIVE(dvr_set_max_size(mb), "dvr_set_max_size(%d)", mb);
}
static void on_dvr_reenc_codec(const char * value)      /* h264=0, h265=1 */
{
    int idx = (value && strcmp(value, "h265") == 0) ? 1 : 0;
    MENU_LIVE(dvr_reenc_set_codec(idx), "dvr_reenc_set_codec(%d)", idx);
}
static void on_dvr_reenc_resolution(const char * value) /* 720p=0, 1080p=1 */
{
    int idx = (value && strcmp(value, "1080p") == 0) ? 1 : 0;
    MENU_LIVE(dvr_reenc_set_resolution(idx), "dvr_reenc_set_resolution(%d)", idx);
}
static void on_dvr_reenc_fps(const char * value)
{
    int fps = value ? atoi(value) : 0;
    if(fps > 0) MENU_LIVE(dvr_reenc_set_fps(fps), "dvr_reenc_set_fps(%d)", fps);
}
static void on_dvr_reenc_bitrate(const char * value)
{
    int kbps = value ? atoi(value) : 0;
    if(kbps > 0) MENU_LIVE(dvr_reenc_set_bitrate(kbps), "dvr_reenc_set_bitrate(%d)", kbps);
}

/* Full-screen editors reached from the menu (built by the app elsewhere). Each
 * has its own input group; on exit they restore a group we set before launch. */
extern lv_indev_t * indev_drv;
extern lv_obj_t   * dvr_screen;
extern lv_obj_t   * txprofiles_screen;
extern lv_group_t * dvr_group;               /* dvr player controls            */
extern lv_group_t * dvr_page_group;          /* Stop returns here              */
extern lv_group_t * tx_profile_group;        /* txprofiles table               */
extern lv_group_t * txprofiles_return_group; /* txprofiles back/save return    */
extern const char * dvr_template;
void change_playbutton_label(const char * label);
#ifndef USE_SIMULATOR
void switch_pipeline_source(const char * type, const char * path);
#endif

/* TX-Profiles editor lives in the drone ALink menu. */
static void open_txprofiles(void)
{
    txprofiles_return_group = lv_indev_get_group(indev_drv);
    lv_screen_load(txprofiles_screen);
    lv_indev_set_group(indev_drv, tx_profile_group);
    lv_obj_t * first = find_first_focusable_obj(txprofiles_screen);
    if(first) lv_group_focus_obj(first);
    /* swallow the release of the ENTER that opened this, so it doesn't
     * immediately click the focused (Back) button */
    lv_indev_wait_release(indev_drv);
}

static void notify_restart(const char * v) { (void)v; show_restart_notice(); }

static void on_audio_enabled(const char * value)  /* toggle Opus audio playback now */
{
    int on = (value && strcmp(value, "on") == 0) ? 1 : 0;
    MENU_LIVE(audio_set_enabled(on), "audio_set_enabled(%d)", on);
}
static void on_audio_device(const char * value)   /* switch the ALSA output card now */
{
    const char * dev = value ? value : "";
    MENU_LIVE(audio_set_device(dev), "audio_set_device(%s)", dev);
}
static void on_audio_volume(const char * value)   /* software output volume 0-100% */
{
    int pct = value ? atoi(value) : 100;
    MENU_LIVE(audio_set_volume(pct), "audio_set_volume(%d)", pct);
}

/* Map the gsmenu.sh rx_mode string to the RXMode enum. Unknown/empty -> WFB. */
static enum RXMode rx_mode_from_string(const char * v)
{
    if(v && strcmp(v, "apfpv")   == 0) return APFPV;
    if(v && strcmp(v, "artosyn") == 0) return ARTOSYN;
    return WFB;
}

/* Apply the receiver mode: set RXMODE and the env vars the rest of the app reads
 * (REMOTE_IP / AIR_FIRMWARE_TYPE). Called both at startup and on a mode change, so
 * the env is always in sync with the actual mode. */
static void apply_rx_mode(enum RXMode mode)
{
    bool changed = (RXMODE != mode);
    RXMODE = mode;
    switch(mode) {
    case APFPV:
        setenv("REMOTE_IP",         "192.168.0.1", 1);
        setenv("AIR_FIRMWARE_TYPE", "apfpv",       1);
        break;
    case ARTOSYN:
        /* The air unit sits at 192.168.100.1 over the ar8030 TUN bridge
         * (ar_net0): sbc-groundstations' own package/ar8030/files/etc/network/
         * interfaces.d/ar_net0 assigns the GS side 192.168.100.2, and the
         * matching air-side overlay in OpenIPC/builder
         * (devices/hi3516cv6xx_fpv_caddx-ascent-lite/.../ar_net0) assigns
         * 192.168.100.1. */
        setenv("REMOTE_IP",         "192.168.100.1", 1);
        setenv("AIR_FIRMWARE_TYPE", "artosyn",       1);
        break;
    case WFB:
    default:
        setenv("REMOTE_IP",         "10.5.0.10", 1);
        setenv("AIR_FIRMWARE_TYPE", "wfb",       1);
        break;
    }
    /* Drop the previous mode's stale facts: wfbcli.* (the wfbcli thread only runs in
     * WFB), os_mon.wifi.* (WiFiMonitor only runs in apfpv) and ar8030.* (the
     * lifecycled poller only publishes in Artosyn). The active source re-publishes its
     * own. Only these prefixes - a blanket flush would also clear facts nobody
     * re-publishes, e.g. video.width/height (published once per decoder frame-info
     * change), leaving the VideoWidget stuck on "?x?". */
#ifndef USE_SIMULATOR
    if (changed) {
        static const char *const stale_prefixes[] = { "wfbcli.", "os_mon.wifi.", "ar8030." };
        osd_flush_facts(stale_prefixes,                     // osd.cpp isn't in the sim build
                        (int)(sizeof(stale_prefixes) / sizeof(stale_prefixes[0])));
    }
#else
    (void)changed;
#endif
}

/* Receiver mode drives which link pages are shown. Read from the backend, kept
 * in the RXMODE global (shared with the rest of the app). */
static void mode_is_apfpv(void)
{
    char * v = colmenu_get("gs", "system", "rx_mode", NULL);
    apply_rx_mode(rx_mode_from_string(v));
    free(v);
}

/* Switching RX mode: apply the env the rest of the app expects and rebuild the
 * menu so the mode-specific pages appear. */
static void on_rx_mode_change(const char * value)
{
    apply_rx_mode(rx_mode_from_string(value));
    colmenu_rebuild();
}

/* ── Drone / air ───────────────────────────────────────────────────────────── */

static const colmenu_item_t air_wfbng_items[] = {
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Power",     .param="power" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Frequency", .param="air_channel" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Bandwidth", .param="width" },
    { .kind=COLMENU_SLIDER,   .icon=LV_SYMBOL_SETTINGS, .label="MCS Index", .param="mcs_index" },
    { .kind=COLMENU_SWITCH,   .icon=LV_SYMBOL_SETTINGS, .label="STBC",      .param="stbc" },
    { .kind=COLMENU_SWITCH,   .icon=LV_SYMBOL_SETTINGS, .label="LDPC",      .param="ldpc" },
    { .kind=COLMENU_SLIDER,   .icon=LV_SYMBOL_SETTINGS, .label="FEC_K",     .param="fec_k" },
    { .kind=COLMENU_SLIDER,   .icon=LV_SYMBOL_SETTINGS, .label="FEC_N",     .param="fec_n" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="MLink",     .param="mlink" },
    { .kind=COLMENU_LABEL,    .label="Adaptive Link" },
    { .kind=COLMENU_SWITCH,   .icon=LV_SYMBOL_SETTINGS, .label="Enabled",   .param="adaptivelink" },
};
static const colmenu_page_t air_wfbng_page = { "WFB-NG", "air", "wfbng", air_wfbng_items, 11 };

static const colmenu_item_t air_alink_items[] = {
    { .kind=COLMENU_DROPDOWN, .label="Desired power output (0 pit, 4 highest)", .param="power_level_0_to_4" },
    { .kind=COLMENU_SLIDER,   .label="GS heartbeat lost fallback (ms)",         .param="fallback_ms" },
    { .kind=COLMENU_SLIDER,   .label="Keep link low for min (s)",               .param="hold_fallback_mode_s" },
    { .kind=COLMENU_SLIDER,   .label="Limit time between link changes (ms)",    .param="min_between_changes_ms" },
    { .kind=COLMENU_SLIDER,   .label="Wait before increasing link speed (s)",   .param="hold_modes_down_s" },
    { .kind=COLMENU_SLIDER,   .label="Hysteresis (%)",                          .param="hysteresis_percent" },
    { .kind=COLMENU_SLIDER,   .label="Hysteresis down (%)",                     .param="hysteresis_percent_down" },
    { .kind=COLMENU_SLIDER,   .label="exp_smoothing_factor",       .precision=1, .param="exp_smoothing_factor" },
    { .kind=COLMENU_SLIDER,   .label="exp_smoothing_factor_down",  .precision=1, .param="exp_smoothing_factor_down" },
    { .kind=COLMENU_SWITCH,   .label="Lost GS packet requests keyframe",        .param="allow_request_keyframe" },
    { .kind=COLMENU_SWITCH,   .label="tx_dropped requests keyframe",            .param="allow_rq_kf_by_tx_d" },
    { .kind=COLMENU_SLIDER,   .label="How often to check driver-xtx",           .param="check_xtx_period_ms" },
    { .kind=COLMENU_SLIDER,   .label="Limit between keyframe requests",         .param="request_keyframe_interval_ms" },
    { .kind=COLMENU_SWITCH,   .label="Keyframe at every link change",           .param="idr_every_change" },
    { .kind=COLMENU_DROPDOWN, .label="OSD Details",                             .param="osd_level" },
    { .kind=COLMENU_SLIDER,   .label="Font Size",                  .precision=1, .param="multiply_font_size_by" },
    { .kind=COLMENU_ACTION,   .icon=LV_SYMBOL_LIST, .label="TX-Profiles", .on_activate=open_txprofiles },
};
static const colmenu_page_t air_alink_page = { "ALink", "air", "alink", air_alink_items, 17 };

static const colmenu_item_t air_aalink_items[] = {
    { .kind=COLMENU_LABEL,    .label="WiFi Settings" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Channel",       .param="channel" },
    { .kind=COLMENU_LABEL,    .label="AALink Settings" },
    { .kind=COLMENU_SLIDER,   .icon=LV_SYMBOL_SETTINGS, .label="VTX Power Output", .precision=1, .param="SCALE_TX_POWER" },
    { .kind=COLMENU_SLIDER,   .icon=LV_SYMBOL_SETTINGS, .label="Link resilience (dB)", .param="THRESH_SHIFT" },
    { .kind=COLMENU_SLIDER,   .icon=LV_SYMBOL_SETTINGS, .label="OSD Size",      .precision=1, .param="OSD_SCALE" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="OSD Level",     .param="OSD_LEVEL" },
    { .kind=COLMENU_SWITCH,   .icon=LV_SYMBOL_SETTINGS, .label="OSD Signal Bars", .param="SHOW_SIGNAL_BARS" },
    { .kind=COLMENU_SLIDER,   .icon=LV_SYMBOL_SETTINGS, .label="Max Throughput (%)", .param="THROUGHPUT_PCT" },
    { .kind=COLMENU_SLIDER,   .icon=LV_SYMBOL_SETTINGS, .label="Temp Throttle (°C)", .param="HIGH_TEMP" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="LQ Consideration", .param="MCS_SOURCE" },
};
static const colmenu_page_t air_aalink_page = { "AALink", "air", "aalink", air_aalink_items, 11 };

static const colmenu_item_t air_artosyn_items[] = {
    /* All five are ar8030-lifecycled's own persisted settings (survive
     * reboots). Channel is owned by the air unit (AP): "auto" or an entry of
     * the chip's own channel table ("<index> (<MHz> MHz)", listed by
     * gsmenu.sh from the live device, so it can't go stale); changing it
     * retunes both ends together over the live link. Output Power offers
     * this side's own levels (air: 400/200/100/25 mW). Frame Structure is
     * the AP's BB_SET_FRAME_CHANGE mode: 1 most throughput, 2 a short
     * uplink slot (lower latency, ~15% less throughput), 0 the chip's own.
     * Low Power When Disarmed: the air unit drops to its standby power
     * (lifecycled --standby-dbm, 10 dBm) while the FC reports disarmed;
     * the image sets the default (on for the P1 and Ascent, off for the
     * SinYine F1). Off when the air unit has no low-power mode. */
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Bandwidth",       .param="bandwidth" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Output Power",    .param="power" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Channel",         .param="channel" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Frame Structure", .param="frame_change" },
    { .kind=COLMENU_SWITCH,   .icon=LV_SYMBOL_SETTINGS, .label="Low Power When Disarmed", .param="standby" },
};
static const colmenu_page_t air_artosyn_page = { "Artosyn", "air", "artosyn", air_artosyn_items, 5 };

/* Camera sub-pages (all type=air page=camera) */
static const colmenu_item_t cam_video_items[] = {
    /* Size and FPS are WFB-specific; APFPV direct connection has fixed camera modes. */
    { .kind=COLMENU_DROPDOWN, .label="Size",       .param="size",       .mode_mask=COLMENU_MODE_WFB },
    { .kind=COLMENU_DROPDOWN, .label="Video Mode", .param="video_mode", .mode_mask=COLMENU_MODE_APFPV },
    { .kind=COLMENU_DROPDOWN, .label="FPS",        .param="fps",        .mode_mask=COLMENU_MODE_WFB },
    { .kind=COLMENU_DROPDOWN, .label="Bitrate",    .param="bitrate" },
    { .kind=COLMENU_DROPDOWN, .label="Codec",      .param="codec" },
    { .kind=COLMENU_SLIDER,   .label="Gopsize",    .param="gopsize" },
    { .kind=COLMENU_DROPDOWN, .label="RC Mode",    .param="rc_mode" },
};
static const colmenu_page_t cam_video_page = { "Video", "air", "camera", cam_video_items, 7 };
static const colmenu_item_t cam_image_items[] = {
    { .kind=COLMENU_SWITCH, .label="Mirror",     .param="mirror" },
    { .kind=COLMENU_SWITCH, .label="Flip",       .param="flip" },
    { .kind=COLMENU_SLIDER, .label="Contrast",   .param="contrast" },
    { .kind=COLMENU_SLIDER, .label="Hue",        .param="hue" },
    { .kind=COLMENU_SLIDER, .label="Saturation", .param="saturation" },
    { .kind=COLMENU_SLIDER, .label="Luminance",  .param="luminace" },
};
static const colmenu_page_t cam_image_page = { "Image", "air", "camera", cam_image_items, 6 };
static const colmenu_item_t cam_rec_items[] = {
    { .kind=COLMENU_SWITCH, .label="Enabled",  .param="rec_enable" },
    { .kind=COLMENU_SLIDER, .label="Split",    .param="rec_split" },
    { .kind=COLMENU_SLIDER, .label="Maxusage", .param="rec_maxusage" },
};
static const colmenu_page_t cam_rec_page = { "Recording", "air", "camera", cam_rec_items, 3 };
static const colmenu_item_t cam_isp_items[] = {
    { .kind=COLMENU_SLIDER,   .label="Exposure",    .param="exposure" },
    { .kind=COLMENU_DROPDOWN, .label="Antiflicker", .param="antiflicker" },
    { .kind=COLMENU_DROPDOWN, .label="Sensor File", .param="sensor_file" },
};
static const colmenu_page_t cam_isp_page = { "ISP", "air", "camera", cam_isp_items, 3 };
static const colmenu_item_t cam_fpv_items[] = {
    { .kind=COLMENU_SWITCH, .label="Enabled",    .param="fpv_enable" },
    { .kind=COLMENU_SLIDER, .label="Noiselevel", .param="noiselevel" },
};
static const colmenu_page_t cam_fpv_page = { "FPV", "air", "camera", cam_fpv_items, 2 };
/* Air-unit audio (majestic.yaml audio.*). Applied on the air side via gsmenu.sh
 * (cli -s + majestic restart); no local hooks needed. */
static const colmenu_item_t cam_audio_items[] = {
    { .kind=COLMENU_SWITCH,   .label="Enabled",     .param="audio_enabled" },
    { .kind=COLMENU_SLIDER,   .label="Volume",      .param="audio_volume" },
    { .kind=COLMENU_DROPDOWN, .label="Sample Rate", .param="audio_srate" },
};
static const colmenu_page_t cam_audio_page = { "Audio", "air", "camera", cam_audio_items, 3 };
static const colmenu_item_t camera_items[] = {
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_VIDEO,    .label="Video",     .sub=&cam_video_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_IMAGE,    .label="Image",     .sub=&cam_image_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_VIDEO,    .label="Recording", .sub=&cam_rec_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_EYE_OPEN, .label="ISP",       .sub=&cam_isp_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_GPS,      .label="FPV",       .sub=&cam_fpv_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_AUDIO,    .label="Audio",     .sub=&cam_audio_page },
};
static const colmenu_page_t camera_page = { "Camera", "air", "camera", camera_items, 6 };

/* Waybeam (Artosyn) camera sub-pages (all type=air page=waybeam). Rudimentary
 * first pass - REST API fields fan out through gsmenu.sh exactly like the
 * majestic "air camera" items above; the actual curl/jq REST calls live in the
 * integrator's real gsmenu.sh, not in this app. Param names are prefixed
 * (image_flip, video_size, ...) to stay visually distinct from majestic's
 * flip/size/bitrate in gsmenu.sh's case statement, even though the different
 * `page` value already keeps the two dispatches separate. */
static const colmenu_item_t wb_sensor_items[] = {
    { .kind=COLMENU_DROPDOWN, .label="Mode", .param="sensor_mode" },
};
static const colmenu_page_t wb_sensor_page = { "Sensor", "air", "waybeam", wb_sensor_items, 1 };
static const colmenu_item_t wb_isp_items[] = {
    /* waybeam's REST API itself has no endpoint to enumerate available .bin
     * files (isp.sensorBin is just a full path); gsmenu.sh's real
     * implementation lists /etc/sensors/*.bin on the air unit over SSH instead
     * (list_waybeam_sensor_bins), the same way majestic's sensor_file does. */
    { .kind=COLMENU_DROPDOWN, .label="Bin File", .param="isp_binfile" },
    /* Placeholder for more ISP fields once waybeam's REST surface is known. */
};
static const colmenu_page_t wb_isp_page = { "ISP", "air", "waybeam", wb_isp_items, 1 };
static const colmenu_item_t wb_image_items[] = {
    /* waybeam's image.rotate isn't supported on this backend (cv610); flip and
     * mirror only ever get set together (flip+mirror == a 180deg rotation), so
     * this is one switch, not two independent ones. */
    { .kind=COLMENU_SWITCH, .label="Rotate 180°", .param="image_rotate180" },
    /* Live ISP tuning via waybeam's /api/v1/iq/set -- NOT persisted: the sensor
     * tuning file's values come back whenever waybeam restarts or the air unit
     * reboots. EV steps are relative to the tuning file's own AE target;
     * saturation/sharpness/contrast are 0-10 or auto (see gsmenu.sh). */
    { .kind=COLMENU_DROPDOWN, .label="EV",         .param="image_ev" },
    { .kind=COLMENU_DROPDOWN, .label="Saturation", .param="image_saturation" },
    { .kind=COLMENU_DROPDOWN, .label="Sharpness",  .param="image_sharpness" },
    { .kind=COLMENU_DROPDOWN, .label="Contrast",   .param="image_contrast" },
};
static const colmenu_page_t wb_image_page = { "Image", "air", "waybeam", wb_image_items, 5 };
static const colmenu_item_t wb_video_items[] = {
    { .kind=COLMENU_DROPDOWN, .label="Size",       .param="video_size" },
    /* No manual bitrate control -- waybeam's rate control is fully adaptive
     * (video0.rcMode), a fixed bitrate override doesn't apply here. */
    { .kind=COLMENU_DROPDOWN, .label="Resilience", .param="video_resilience" },
    /* P1 (AR9311) strips: % of the quality gap between the strips the
     * bitrate closes (waybeam video0.stripBalance); evens out the seam at
     * the cost of latency, so for trying out only. n/a on other air units. */
    { .kind=COLMENU_DROPDOWN, .label="Strip Balance (%)", .param="video_strip_balance", .dev_only=true },
    /* P1 (AR9311): how the resilience preset's intra refresh renews the
     * picture (waybeam video0.refreshStyle): classic = the firmware's band of
     * intra rows, rows / scattered = the wave5 refresh map, finer coded and
     * clean after one pass. For test flights; n/a on other air units. */
    { .kind=COLMENU_DROPDOWN, .label="Refresh Style", .param="video_refresh_style", .dev_only=true },
    /* Focus mode: below the air's tx -F rate the centre keeps more detail
     * than the edges (waybeam fpv.roi*, switched on and off by the tx).
     * Off sets its strength, fpv.roiQp, to 0. P1 and Ascent; a P1 without
     * the wave5 focus offsets refuses the switch. */
    { .kind=COLMENU_SWITCH, .label="Focus Mode", .param="video_focus", .dev_only=true },
    /* PC video: the air unit sends the picture of a computer on its USB port
     * in place of its camera's (ar8030-netfeed; gsmenu.sh runs the air's
     * "netfeed-video on|off" over ssh). The camera's encoder is stopped
     * meanwhile, so the other rows of the Camera pages show their fallback
     * values and set nothing until it is off again. Not saved: a reboot of the air unit
     * brings the camera back. An air unit without it refuses the switch. */
    { .kind=COLMENU_SWITCH, .label="PC Video Input", .param="video_pc_input", .dev_only=true },
};
static const colmenu_page_t wb_video_page = { "Video", "air", "waybeam", wb_video_items, 6 };
static const colmenu_item_t wb_audio_items[] = {
    { .kind=COLMENU_SWITCH, .label="Enabled", .param="audio_enabled" },
};
static const colmenu_page_t wb_audio_page = { "Audio", "air", "waybeam", wb_audio_items, 1 };
static const colmenu_item_t waybeam_items[] = {
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_EYE_OPEN, .label="Sensor", .sub=&wb_sensor_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_EYE_OPEN, .label="ISP",    .sub=&wb_isp_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_IMAGE,    .label="Image",  .sub=&wb_image_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_VIDEO,    .label="Video",  .sub=&wb_video_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_AUDIO,    .label="Audio",  .sub=&wb_audio_page },
};
static const colmenu_page_t waybeam_page = { "Camera", "air", "waybeam", waybeam_items, 5 };

static const colmenu_item_t air_tel_items[] = {
    { .kind=COLMENU_DROPDOWN, .label="Serial Port", .param="serial" },
    /* Router and MSPOSD are WFB-specific; not used in direct APFPV WiFi mode. */
    { .kind=COLMENU_DROPDOWN, .label="Router",      .param="router", .mode_mask=COLMENU_MODE_WFB },
    { .kind=COLMENU_LABEL,    .label="MSPOSD Settings", .mode_mask=COLMENU_MODE_WFB },
    { .kind=COLMENU_SLIDER,   .label="OSD FPS",     .param="osd_fps", .mode_mask=COLMENU_MODE_WFB },
    { .kind=COLMENU_SWITCH,   .label="GS Rendering", .param="gs_rendering",
      .tip="On: the drone sends its OSD to the goggles, which draw it (turn on "
           "GS Rendering in System Settings > Display too). Off: the drone draws "
           "it into the video." },
};
static const colmenu_page_t air_tel_page = { "Telemetry", "air", "telemetry", air_tel_items, 5 };

/* ── Actions (dynamic: Reboot + script-provided actions) ───────────────────── */

#ifdef USE_SIMULATOR
/* The simulator links simulator.c instead of main.cpp, so sig_handler() is
 * undefined there; provide a local one that just exits with the given code. */
void sig_handler(int code) { exit(code); }
#endif

/* Restart / Exit PixelPilot go through the app's own graceful-shutdown path:
 * sig_handler() sets return_value = code and trips signal_flag, so main() returns
 * that code. The pixelpilot.sh launcher loop restarts on any exit code except
 * 2/143/137 — hence exit(1) restarts PixelPilot and exit(2) quits it for good. */
static void run_restart_pp(void * c) { (void)c; sig_handler(1); }
static void run_exit_pp   (void * c) { (void)c; sig_handler(2); }

static void run_reboot_air(void * c) { (void)c; colmenu_exec("gsmenu.sh button air actions Reboot"); }
static void run_reboot_gs (void * c) { (void)c; colmenu_exec("gsmenu.sh button gs actions Reboot"); }
static void run_action(void * ctx)   { colmenu_exec((const char *)ctx); }

/* Factory reset: gsmenu.sh runs `firstboot` on the unit, which puts its
 * settings back to the firmware's and reboots it. Behind a confirm dialog,
 * with its output in the scripts' window. */
static void run_factory_reset_air(void * c)
{
    (void)c;
    const char * argv[] = { "gsmenu.sh", "button", "air", "actions", "Factory reset", NULL };
    gs_scripts_run_cmd("Factory reset",
        RXMODE == ARTOSYN ?
        "Reset the drone's settings to its firmware's defaults?\n\n"
        "It reboots and forgets its pairing: bind it again afterwards "
        "(GS -> Artosyn -> Bind)." :
        "Reset the drone's settings to its firmware's defaults?\n\n"
        "It reboots, with its default link settings.", argv);
}
static void run_factory_reset_gs(void * c)
{
    (void)c;
    const char * argv[] = { "gsmenu.sh", "button", "gs", "actions", "Factory reset", NULL };
    gs_scripts_run_cmd("Factory reset",
        "Reset this ground station's settings to its firmware's defaults?\n\n"
        "It reboots. Its settings, WiFi networks and drone pairing are lost; "
        "recordings on the SD card stay.", argv);
}

/* ── Drone → Actions → OTA update (Artosyn air units) ─────────────────────────
 * Lists the air-unit update images in the SD card's root -- *.img, and *.bin
 * for the SinYine F1 TX's (SinYine_F1_TX_*.bin, the P1 board's image under the
 * name SinYine's goggles take; the header decides) -- and hands the chosen
 * one to `air-ota` (sbc-gs ar8030-transport-rx), which runs the matching tool
 * (p1-ota for the BetaFPV P1, ascent-ota for the Caddx Ascent) over the link.
 * Stock images are listed too (p1-ota warns that the drone is then gone
 * from this link). Images for both P1 air units are listed, the P1 SKY air
 * unit's (NAND) and the P1 SKY AIO's (NOR): which one the drone is, only the
 * drone can tell, so p1-ota asks it and refuses an image for the other
 * before copying anything (the drone's sysupgrade refuses it too).
 * The run shows in the scripts' output window and cannot be closed while it
 * flashes. */
#define OTA_DIR "/media/dvr"

/* An image the OTA tools take, by its header: an Artosyn ARTO image ("OTRA")
 * whose product (at 0x80) is a P1 air unit's ("HM" since 2.1, "P1_SKY..."
 * before; BetaFPV's ground images say IGNORE or P1_GND_...), for NAND (byte
 * 6 = 2, the P1 SKY air unit) or NOR (byte 6 = 0, the P1 SKY AIO); for NAND
 * also SinYine's stock one, Artosyn's reference firmware ("0.17.11-00", the
 * SDK release -- its VRX image says the same, so that one goes by SinYine's
 * file name); or a Caddx ASW container ("ASW\0"). */
static bool is_air_image(const char * path, const char * name)
{
    unsigned char h[0xc0];
    FILE * f = fopen(path, "rb");
    if(!f) return false;
    size_t n = fread(h, 1, sizeof(h), f);
    fclose(f);
    if(n >= 4 && memcmp(h, "ASW\0", 4) == 0) return true;
    if(n < sizeof(h) || memcmp(h, "OTRA", 4) != 0 || (h[6] != 2 && h[6] != 0)) return false;
    char product[0x41], c;
    unsigned a, b, d, e;
    memcpy(product, h + 0x80, 0x40);
    product[0x40] = '\0';
    if(strcmp(product, "HM") == 0 || strncmp(product, "P1_SKY", 6) == 0) return true;
    return h[6] == 2 && sscanf(product, "%u.%u.%u-%u%c", &a, &b, &d, &e, &c) == 4 &&
           strncasecmp(name, "SinYine_F1_VR", 13) != 0;
}

static void run_air_ota(void * ctx)
{
    const char * name = ctx;
    char path[512], prompt[640];
    snprintf(path, sizeof(path), "%s/%s", OTA_DIR, name);
    snprintf(prompt, sizeof(prompt),
             "Flash %s to the drone?\n\n"
             "It reboots into the new firmware. Keep the drone powered and the "
             "link up until it is back.", name);
    const char * argv[] = { "air-ota", path, NULL };
    gs_scripts_run_cmd("OTA update", prompt, argv);
}

static int cmp_name(const void * a, const void * b)
{
    return strcmp(*(char * const *)a, *(char * const *)b);
}

static void build_air_ota(colmenu_emit_t * e)
{
    char * names[64];
    int n = 0;
    DIR * d = opendir(OTA_DIR);   /* autofs: opening it mounts the card */
    if(d) {
        struct dirent * de;
        while((de = readdir(d)) && n < (int)(sizeof(names) / sizeof(names[0]))) {
            size_t l = strlen(de->d_name);
            if(de->d_name[0] == '.' || l < 5 ||
               (strcasecmp(de->d_name + l - 4, ".img") != 0 && strcasecmp(de->d_name + l - 4, ".bin") != 0))
                continue;
            char path[512];
            struct stat st;
            snprintf(path, sizeof(path), "%s/%s", OTA_DIR, de->d_name);
            if(stat(path, &st) != 0 || !S_ISREG(st.st_mode) || !is_air_image(path, de->d_name))
                continue;
            names[n++] = strdup(de->d_name);
        }
        closedir(d);
    }
    qsort(names, n, sizeof(names[0]), cmp_name);
    for(int i = 0; i < n; i++)      /* the name is the row's ctx (freed with it) */
        colmenu_emit_action(e, LV_SYMBOL_UPLOAD, names[i], run_air_ota, names[i]);
    if(n == 0)
        colmenu_emit_label(e, "No air update image on the SD card");
}
static const colmenu_page_t air_ota_page = { .title="OTA update", .type="air", .page="ota", .build=build_air_ota };

static void build_air_actions(colmenu_emit_t * e)
{
    colmenu_emit_action(e, LV_SYMBOL_POWER, "Reboot", run_reboot_air, NULL);
    colmenu_emit_action(e, LV_SYMBOL_TRASH, "Factory reset", run_factory_reset_air, NULL);
    if(RXMODE == ARTOSYN)
        colmenu_emit_submenu(e, LV_SYMBOL_UPLOAD, "OTA update", &air_ota_page);
    for(size_t i = 0; i < airactions_count; i++)
        colmenu_emit_action(e, LV_SYMBOL_PLAY, airactions[i].label, run_action, strdup(airactions[i].action));
}
static void run_custom_script(void * ctx) { gs_scripts_run((const char *)ctx); }

static void build_gs_actions(colmenu_emit_t * e)
{
    colmenu_emit_action(e, LV_SYMBOL_REFRESH, "Restart PixelPilot", run_restart_pp, NULL);
    colmenu_emit_action(e, LV_SYMBOL_CLOSE,   "Exit PixelPilot",    run_exit_pp,    NULL);
    colmenu_emit_action(e, LV_SYMBOL_POWER, "Reboot", run_reboot_gs, NULL);
    colmenu_emit_action(e, LV_SYMBOL_TRASH, "Factory reset", run_factory_reset_gs, NULL);
    for(size_t i = 0; i < gsactions_count; i++)
        colmenu_emit_action(e, LV_SYMBOL_PLAY, gsactions[i].label, run_action, strdup(gsactions[i].action));

    /* dynamic custom scripts scanned from /media/dvr/scripts */
    char * scripts[128];
    int n = gs_scripts_collect(scripts, 128);
    for(int i = 0; i < n; i++)      /* names are strdup'd; ownership passes to the row ctx */
        colmenu_emit_action(e, LV_SYMBOL_DIRECTORY, scripts[i], run_custom_script, scripts[i]);
}
static const colmenu_page_t air_actions_page = { .title="Actions", .type="air", .page="actions", .build=build_air_actions };
static const colmenu_page_t gs_actions_page  = { .title="Actions", .type="gs",  .page="actions", .build=build_gs_actions };

/* ── GS ────────────────────────────────────────────────────────────────────── */

static const colmenu_item_t gs_wfbng_items[] = {
    { .kind=COLMENU_LABEL,    .label="WFB-NG" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Channel",   .param="gs_channel" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Bandwidth", .param="bandwidth" },
    { .kind=COLMENU_SLIDER,   .icon=LV_SYMBOL_SETTINGS, .label="TXPower (%)", .param="txpower" },
    { .kind=COLMENU_LABEL,    .label="Adaptive Link" },
    { .kind=COLMENU_SWITCH,   .icon=LV_SYMBOL_SETTINGS, .label="Enabled",   .param="adaptivelink" },
};
static const colmenu_page_t gs_wfbng_page = { "WFB-NG", "gs", "wfbng", gs_wfbng_items, 6 };

/* Bind: the bind button's dialog (/usr/bin/bind, the board's pairing script),
 * for units without a bind button or with it out of reach. Only where the
 * board ships that script. */
static bool bind_available(void) { return access("/usr/bin/bind", X_OK) == 0; }

/* GS-side Artosyn link page: this ground unit's own ar8030-lifecycled HTTP
 * API (127.0.0.1:8899, always local -- see gsmenu.sh's lifecycled_url()), so
 * unlike air_artosyn_page this isn't gated on drone detection: it's the local
 * radio's own state, queryable/settable whether or not the air unit is
 * currently linked. */
static const colmenu_item_t gs_artosyn_items[] = {
    /* No channel here: the air unit owns it (air_artosyn_page). No
     * bandwidth: the ground's TX is the uplink, which stays at the chip
     * config's 2.5 MHz (sbc-groundstations S98ar8030-transport-rx); Status
     * shows it. Output Power offers the ground's own levels
     * (auto/500/200/100/25 mW). */
    { .kind=COLMENU_VALUE,    .icon=LV_SYMBOL_WIFI,     .label="Status",       .param="status" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Output Power", .param="power" },
    { .kind=COLMENU_ACTION,   .icon=LV_SYMBOL_REFRESH,  .label="Bind",
      .on_activate=bind_dialog_trigger, .available=bind_available },
};
static const colmenu_page_t gs_artosyn_page = { "Artosyn", "gs", "artosyn", gs_artosyn_items, 3 };

/* System → Receiver / Display / DVR */
static const colmenu_item_t sys_receiver_items[] = {
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Codec",   .param="rx_codec" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="RX Mode", .param="rx_mode", .on_change=on_rx_mode_change },
};
static const colmenu_page_t sys_receiver_page = { "Receiver", "gs", "system", sys_receiver_items, 2 };
/* System → Audio only with a sound card to play to (the BetaFPV VR04 has
 * none: /proc/asound/cards says "--- no soundcards ---", or is missing). */
static bool audio_available(void)
{
    char line[64] = "";
    FILE * f = fopen("/proc/asound/cards", "r");
    if(!f) return false;
    bool none = !fgets(line, sizeof(line), f) || strstr(line, "no soundcards");
    fclose(f);
    return !none;
}

/* Rows that only do something on the Rockchip platform: the V4L2 one
 * (BetaFPV VR04) has no copy engine for the front buffer, no GL pass for live
 * colortrans, and its overlay planes show the video 1:1 (no scaling). */
#ifdef PIXELPILOT_V4L2
static bool rockchip_only(void) { return false; }
#define ROCKCHIP_ONLY .available = rockchip_only
#else
#define ROCKCHIP_ONLY .available = NULL
#endif

static const colmenu_item_t sys_audio_items[] = {
    { .kind=COLMENU_SWITCH,   .icon=LV_SYMBOL_AUDIO,      .label="Audio",  .param="audio",        .on_change=on_audio_enabled },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_AUDIO,      .label="Output", .param="audio_device", .on_change=on_audio_device },
    { .kind=COLMENU_SLIDER,   .icon=LV_SYMBOL_VOLUME_MAX, .label="Volume", .param="audio_volume", .on_change=on_audio_volume, .on_live=on_audio_volume },
};
static const colmenu_page_t sys_audio_page = { "Audio", "gs", "system", sys_audio_items, 3 };
static const colmenu_item_t sys_display_items[] = {
    /* Artosyn air units always send the MSP OSD, WFB-NG/APFPV ones only with
     * the air's own GS Rendering on (air_tel_items). */
    { .kind=COLMENU_SWITCH,   .icon=LV_SYMBOL_SETTINGS, .label="GS Rendering",   .param="gs_rendering",
      .tip="Draws the flight controller's OSD on the goggles. On WFB-NG and APFPV "
           "the drone has to send it: turn on GS Rendering in Drone Settings > "
           "Telemetry too. Artosyn drones always send it." },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="OSD Size",       .param="osd_size",
      .on_change=on_osd_size,
      .tip="Size of the goggles' own OSD (link, latency, recording, ...): text, "
           "icons and spacing grow or shrink together. The flight controller's "
           "OSD keeps its size." },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Connector",      .param="connector" },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_SETTINGS, .label="Resolution",     .param="resolution", .on_change=notify_restart },
    /* 0 = least latency, most dropped frames; 5 = fewest drops, ~8 ms more;
     * 6, 7 = 5 + a fixed 8 / 17 ms. The tip's numbers are the bench's
     * (vsync_lock.cpp, kSmoothness). */
    { .kind=COLMENU_SLIDER,   .icon=LV_SYMBOL_SETTINGS, .label="Smoothness",     .param="vsync_smoothness",
      .on_change=on_smoothness, .on_live=on_smoothness, .available=smoothness_available,
      .tip="How long each frame waits before it is shown, so late frames still "
           "make it. Lower: less latency, but more late frames are dropped "
           "(stutter). Up to 5 each step waits ~1.5 ms longer; 0 drops ~8x as "
           "many frames as 4 (default). 6 and 7 wait a fixed 8 / 17 ms more: "
           "almost no drops." },
    { .kind=COLMENU_SLIDER,   .icon=LV_SYMBOL_SETTINGS, .label="Video scale factor", .precision=2, .param="video_scale", .on_change=on_video_scale, .on_live=on_video_scale, ROCKCHIP_ONLY },
    { .kind=COLMENU_SWITCH,   .icon=LV_SYMBOL_SETTINGS, .label="Live Colortrans", .param="gs_live_colortrans", .on_change=on_live_colortrans, ROCKCHIP_ONLY },
    /* --front-buffer: RGA copy into the scanned-out buffer, no vblank wait,
     * may tear. The buffer is set up with the decoder, so it needs a restart. */
    { .kind=COLMENU_SWITCH,   .icon=LV_SYMBOL_SETTINGS, .label="Front Buffer",   .param="gs_front_buffer", .on_change=notify_restart, ROCKCHIP_ONLY },
};
static const colmenu_page_t sys_display_page = { "Display", "gs", "system", sys_display_items,
                                                 sizeof(sys_display_items) / sizeof(sys_display_items[0]) };
static const colmenu_item_t sys_dvr_items[] = {
    { .kind=COLMENU_SWITCH,   .label="Enabled",           .param="rec_enabled",          .on_change=on_rec_enabled },
    { .kind=COLMENU_DROPDOWN, .label="Mode",              .param="dvr_mode",             .on_change=on_dvr_mode },
    /* The rest only in developer mode: the defaults are what holds up on each
     * board, the knobs are for trying things out. */
    { .kind=COLMENU_SLIDER,   .label="Max file size (MB)", .param="dvr_max_size",         .on_change=on_dvr_max_size, .display_scale=100, .dev_only=true },
    { .kind=COLMENU_DROPDOWN, .label="Codec",             .param="dvr_reenc_codec",      .on_change=on_dvr_reenc_codec,      .dev_only=true },
    { .kind=COLMENU_DROPDOWN, .label="Resolution",        .param="dvr_reenc_resolution", .on_change=on_dvr_reenc_resolution, .dev_only=true },
    { .kind=COLMENU_DROPDOWN, .label="Re-encode FPS",     .param="dvr_reenc_fps",        .on_change=on_dvr_reenc_fps,        .dev_only=true },
    { .kind=COLMENU_DROPDOWN, .label="Bitrate (kbps)",    .param="dvr_reenc_bitrate",    .on_change=on_dvr_reenc_bitrate,    .dev_only=true },
    { .kind=COLMENU_SWITCH,   .label="Record OSD in DVR", .param="dvr_osd",              .on_change=on_dvr_osd,              .dev_only=true },
};
static const colmenu_page_t sys_dvr_page = { "DVR", "gs", "system", sys_dvr_items, 8 };

/* Restream to phone/laptop over the local WiFi. Both rows are served by the app
 * itself, not gsmenu.sh — colmenu.c intercepts the "restream_" params on read
 * and write. The Target dropdown's options are the discovered clients, with
 * "Auto" (pick whoever shows up) as the first entry. */
static const colmenu_item_t restream_items[] = {
    { .kind=COLMENU_SWITCH,   .icon=LV_SYMBOL_WIFI, .label="Enabled", .param="restream_enabled",
      .tip="Sends the live video on to a phone or laptop on the goggles' WiFi "
           "hotspot or USB, as RTP to its UDP port 5600. Off again after every "
           "restart." },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_WIFI, .label="Target",  .param="restream_target"  },
};
static const colmenu_page_t sys_restream_page = { "Restream", "gs", "system", restream_items, 2 };

/* System → Fan: goggle fan control through the board's gs-fan helper (VRX
 * Pro), which runs the control loop; boards without one don't show this.
 * Auto follows the hotter of the SoC/GPU temperature; moving the speed slider
 * switches to Manual. */
static bool gs_fan_available(void)
{
    return access("/usr/bin/gs-fan", X_OK) == 0;
}
static const colmenu_item_t sys_fan_items[] = {
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_REFRESH, .label="Mode",          .param="fan_mode" },
    { .kind=COLMENU_SLIDER,   .icon=LV_SYMBOL_REFRESH, .label="Speed (%)",     .param="fan_speed" },
};
static const colmenu_page_t sys_fan_page = { "Fan", "gs", "system", sys_fan_items, 2 };

/* System → Head tracking: the goggles' IMU drives a gimbal on the air unit over
 * the Artosyn link, or channels of the ExpressLRS radio over the ELRS backpack
 * (the board's gs-headtrack, so only boards that ship it show this, and only in
 * Artosyn mode). Output starts/stops it and keeps the choice over reboots (off
 * by default); gsmenu.sh lists the backpack only while that is on. With the
 * menu closed, the VRX Pro's BACK button re-centres too (adc_input.cpp). */
static void headtrack_recentre_action(void) { headtrack_recentre(); }
static const colmenu_item_t sys_headtrack_items[] = {
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_EYE_OPEN, .label="Output",  .param="headtrack" },
    { .kind=COLMENU_ACTION, .icon=LV_SYMBOL_HOME,     .label="Re-centre", .on_activate=headtrack_recentre_action },
    { .kind=COLMENU_LABEL,  .label="BACK re-centres while the menu is closed" },
};
static const colmenu_page_t sys_headtrack_page = { "Head tracking", "gs", "system", sys_headtrack_items, 3 };

/* System → ELRS Backpack: the goggles' WiFi chip listens to the ExpressLRS
 * radio (the board's gs-backpack, so only boards that ship it show this).
 * It reports the radio's DVR switch as the armed flag of a MAVLink heartbeat:
 * pixelpilot.sh adds --mavlink-dvr-on-arm while the backpack is on, on_backpack
 * does the same for the running PixelPilot. */
static bool backpack_available(void) { return access("/usr/bin/gs-backpack", X_OK) == 0; }
static void on_backpack(const char * value)
{
#ifndef USE_SIMULATOR
    mavlink_dvr_on_arm = strcmp(value, "on") == 0;
#else
    (void)value;
#endif
}
static void backpack_phrase_done(void * ctx, int rc) { (void)ctx; if(rc == 0) colmenu_rescan(); }
/* Handed over in a file: a command line would be logged and need quoting. */
static void backpack_phrase_ok(const char * phrase, void * user)
{
    (void)user;
    int fd = open("/run/backpack.phrase", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if(fd >= 0) {
        dprintf(fd, "%s\n", phrase);
        close(fd);
    }
    colmenu_exec_cb("gsmenu.sh set gs system backpack_phrase", backpack_phrase_done, NULL);
}
static void backpack_phrase_action(void) { colmenu_prompt("ELRS bind phrase", backpack_phrase_ok, NULL); }
static const colmenu_item_t sys_backpack_items[] = {
    { .kind=COLMENU_SWITCH, .icon=LV_SYMBOL_WIFI, .label="Enabled", .param="backpack", .on_change=on_backpack,
      .tip="The DVR switch of your ExpressLRS radio starts and stops the "
           "recording (needs a TX backpack with DVR Rec set). Normal WiFi is "
           "off meanwhile. Head tracking can use it too." },
    { .kind=COLMENU_ACTION, .icon=LV_SYMBOL_EDIT, .label="Bind phrase", .on_activate=backpack_phrase_action,
      .tip="The bind phrase of your radio's TX backpack, normally your ExpressLRS "
           "one. The goggles listen to that radio only." },
    { .kind=COLMENU_VALUE,  .icon=LV_SYMBOL_LIST, .label="Radio",   .param="backpack_radio" },
};
static const colmenu_page_t sys_backpack_page = { "ELRS Backpack", "gs", "system", sys_backpack_items, 3 };

/* System → Date & Time: every board has an RTC (rtc0: the VRX Pro's battery-
 * backed HYM8563, the Radxa boards' RK817), so no availability gate. Region/City
 * set /etc/localtime via gsmenu.sh; a Region change rebuilds the page so City
 * lists that region's zones (and "Now" follows the new zone). */
#ifndef USE_SIMULATOR
static void on_datetime_done(bool changed) { if(changed) colmenu_rescan(); }
static void open_datetime(void)            { datetime_dialog_open(on_datetime_done); }
static void on_tz_change(const char * value) { (void)value; colmenu_rescan(); }
static const colmenu_item_t sys_datetime_items[] = {
    { .kind=COLMENU_VALUE,    .icon=LV_SYMBOL_BELL,     .label="Now",               .param="datetime" },
    { .kind=COLMENU_ACTION,   .icon=LV_SYMBOL_EDIT,     .label="Set date & time",   .on_activate=open_datetime },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_GPS,      .label="Region",            .param="tz_region", .on_change=on_tz_change },
    { .kind=COLMENU_DROPDOWN, .icon=LV_SYMBOL_GPS,      .label="City",              .param="tz_city",   .on_change=on_tz_change },
};
static const colmenu_page_t sys_datetime_page = { "Date & Time", "gs", "system", sys_datetime_items, 4 };
#endif

/* WiFi. The WiFi page shows the live connection (get gs wifi ssid) — entering the
 * connected network gives Disconnect / Forget. "Networks" lists only AVAILABLE
 * networks to join: open ones and those whose password the GS already saved
 * connect straight away; other secured ones prompt for a password. There is no
 * standalone "set password" — the password is passed at connect time. */

static char g_wifi_ssid[128];       /* SSID awaiting a typed password              */
static char g_connected_ssid[128];  /* the network the connected-submenu acts on   */

static void wifi_connect_with_password(const char * password, void * user)
{
    (void)user;
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "gsmenu.sh set gs wifi connect \"%s\" \"%s\"", g_wifi_ssid, password);
    colmenu_exec(cmd);
}

typedef struct { char ssid[96]; bool secured; char saved[128]; } wifi_net_t;
static void connect_network(void * ctx)
{
    wifi_net_t * net = ctx;
    if(!net->secured || net->saved[0]) {          /* open, or password already known */
        char cmd[512];
        if(net->saved[0])
            snprintf(cmd, sizeof(cmd), "gsmenu.sh set gs wifi connect \"%s\" \"%s\"", net->ssid, net->saved);
        else
            snprintf(cmd, sizeof(cmd), "gsmenu.sh set gs wifi connect \"%s\"", net->ssid);
        colmenu_exec(cmd);
    } else {                                        /* secured, unknown → ask */
        snprintf(g_wifi_ssid, sizeof(g_wifi_ssid), "%s", net->ssid);
        char title[160];
        snprintf(title, sizeof(title), "Password for %s", net->ssid);
        colmenu_prompt(title, wifi_connect_with_password, NULL);
    }
}
static void wifi_rescan(void * ctx) { (void)ctx; colmenu_rescan(); }

/* Saved-networks blob is "SSID:password" per line ('\:' escapes a colon in the
 * SSID). Copy the password for `ssid` into `out` (empty if not saved). */
static void wifi_saved_password(const char * blob, const char * ssid, char * out, size_t outsz)
{
    out[0] = '\0';
    if(!blob || !*blob) return;
    char * dup = strdup(blob), * save = NULL;
    for(char * line = strtok_r(dup, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if(line[0] == '\0') continue;
        int len = (int)strlen(line), colon = -1;
        for(int j = 0; j < len; j++)
            if(line[j] == ':' && (j == 0 || line[j-1] != '\\')) { colon = j; break; }
        if(colon < 0) continue;
        const char * pwd = line + colon + 1;
        line[colon] = '\0';
        char name[96]; int si = 0, di = 0;
        while(line[si] && di < (int)sizeof(name) - 1) {
            if(line[si] == '\\' && line[si+1] == ':') { name[di++] = ':'; si += 2; }
            else name[di++] = line[si++];
        }
        name[di] = '\0';
        if(strcmp(name, ssid) == 0) { snprintf(out, outsz, "%s", pwd); break; }
    }
    free(dup);
}

/* Scan line format from `gsmenu.sh get gs wifi networks`:  SSID:SECURITY:SIGNAL
 * (literal ':' in the SSID escaped as '\:'; SECURITY "--" = open, else secured). */
static void build_networks(colmenu_emit_t * e)
{
    char * saved = colmenu_get("gs", "wifi", "savednetworks", NULL);
    char * out   = colmenu_get("gs", "wifi", "networks", NULL);
    int n = 0;
    if(out && *out) {
        char * save = NULL;
        for(char * line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            if(line[0] == '\0') continue;
            /* split on the last two UNescaped colons: SSID : SECURITY : SIGNAL */
            int len = (int)strlen(line), last = -1, prev = -1;
            for(int i = 0; i < len; i++)
                if(line[i] == ':' && (i == 0 || line[i-1] != '\\')) { prev = last; last = i; }
            if(last < 0 || prev < 0) continue;
            const char * security = line + prev + 1;
            line[last] = '\0';
            line[prev] = '\0';
            char ssid[96]; int si = 0, di = 0;          /* unescape '\:' → ':' */
            while(line[si] && di < (int)sizeof(ssid) - 1) {
                if(line[si] == '\\' && line[si+1] == ':') { ssid[di++] = ':'; si += 2; }
                else ssid[di++] = line[si++];
            }
            ssid[di] = '\0';
            if(ssid[0] == '\0') continue;

            wifi_net_t * net = malloc(sizeof(*net));
            snprintf(net->ssid, sizeof(net->ssid), "%s", ssid);
            net->secured = (security[0] != '\0' && strcmp(security, "--") != 0);
            wifi_saved_password(saved, ssid, net->saved, sizeof(net->saved));

            const char * icon = !net->secured ? LV_SYMBOL_WIFI      /* open           */
                              : net->saved[0] ? LV_SYMBOL_OK         /* password known */
                              : LV_SYMBOL_EYE_CLOSE;                 /* needs password */
            colmenu_emit_action(e, icon, ssid, connect_network, net);
            n++;
        }
    }
    free(out);
    free(saved);
    if(n == 0) colmenu_emit_label(e, "No networks found");
    /* Always present + focusable — re-scan, and keeps an empty list navigable. */
    colmenu_emit_action(e, LV_SYMBOL_REFRESH, "Rescan", wifi_rescan, NULL);
}
/* `networks` triggers the (slow) iw scan; warm both it and the saved list on a
 * worker thread behind a spinner so opening/rescanning doesn't freeze the UI. */
static const char * const networks_prefetch[] = { "networks", "savednetworks", NULL };
static const colmenu_page_t networks_page = { .title="Networks", .type="gs", .page="wifi", .build=build_networks, .prefetch=networks_prefetch };

/* Connected-network submenu: Disconnect + Forget. (Forget is best-effort — the
 * backend may not implement `set gs wifi forget`.) */
static void wifi_disconnect(void * ctx) { (void)ctx; colmenu_exec("gsmenu.sh set gs wifi disconnect"); }
static void wifi_forget(void * ctx)
{
    (void)ctx;
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "gsmenu.sh set gs wifi forget \"%s\"", g_connected_ssid);
    colmenu_exec(cmd);
}
static void build_connected(colmenu_emit_t * e)
{
    colmenu_emit_value(e, LV_SYMBOL_WIFI,  "Network",    g_connected_ssid);
    colmenu_emit_action(e, LV_SYMBOL_CLOSE, "Disconnect", wifi_disconnect, NULL);
    colmenu_emit_action(e, LV_SYMBOL_TRASH, "Forget",     wifi_forget,     NULL);
}
static const colmenu_page_t wifi_connected_page = { .title="Connected", .type="gs", .page="wifi", .build=build_connected };

/* WiFi main page (dynamic — reflects the live connection state). */
static void build_wifi(colmenu_emit_t * e)
{
    char * ip = colmenu_get("gs", "wifi", "IP", NULL);
    colmenu_emit_value(e, LV_SYMBOL_SETTINGS, "IP", (ip && *ip) ? ip : "-");
    free(ip);

    char * ssid = colmenu_get("gs", "wifi", "ssid", NULL);
    if(ssid && *ssid) {                              /* connected → enter for actions */
        snprintf(g_connected_ssid, sizeof(g_connected_ssid), "%s", ssid);
        char lbl[160];
        snprintf(lbl, sizeof(lbl), LV_SYMBOL_OK " %s", ssid);
        colmenu_emit_submenu(e, LV_SYMBOL_WIFI, lbl, &wifi_connected_page);
    } else {
        colmenu_emit_value(e, LV_SYMBOL_WIFI, "Not connected", "");
    }
    free(ssid);

    colmenu_emit_submenu(e, LV_SYMBOL_WIFI, "Networks", &networks_page);
    colmenu_emit_switch (e, LV_SYMBOL_WIFI, "Hotspot", "gs", "wifi", "hotspot", NULL);
}
static const colmenu_page_t wifi_page = { .title="WiFi", .type="gs", .page="wifi", .build=build_wifi };

/* System → WiFi only with a wlan0: gsmenu.sh's `gs wifi` runs on wlan0 alone
 * and does nothing without it (the VR04 has only the wlx video adapters). */
static bool wifi_available(void)
{
    return access("/sys/class/net/wlan0", F_OK) == 0;
}

/* ── System Settings → Version: the ground's and the air unit's /etc/os-release ──
 * The two differ in layout: sbc-groundstations writes NAME/VERSION/BUILD_CONFIG/
 * BUILD_DATE, the OpenIPC air firmware is Buildroot's file plus OPENIPC_VERSION,
 * GITHUB_VERSION, BUILD_ID, BUILD_PLATFORM and TIME_STAMP. One table covers both:
 * each row shows the first of its keys the file has, rows with none are left out
 * (the names and URLs aren't version information, so they stay out too). */
typedef struct { const char * label; const char * keys[3]; } version_field_t;
static const version_field_t version_fields[] = {
    { "Version",  { "VERSION" } },
    { "OpenIPC",  { "OPENIPC_VERSION" } },
    { "Build",    { "GITHUB_VERSION" } },
    { "Build ID", { "BUILD_ID" } },
    { "Platform", { "BUILD_CONFIG", "BUILD_PLATFORM" } },
    { "Built",    { "BUILD_DATE", "TIME_STAMP" } },
};

/* KEY's value in os-release text (the last assignment wins, like sourcing it),
 * without its quotes; false when the key is missing or empty. */
static bool os_release_value(const char * text, const char * key, char * out, size_t len)
{
    const size_t klen = strlen(key);
    bool found = false;
    for(const char * l = text; l && *l; ) {
        const char * eol = strchr(l, '\n');
        const size_t n = eol ? (size_t)(eol - l) : strlen(l);
        if(n > klen && strncmp(l, key, klen) == 0 && l[klen] == '=') {
            const char * v = l + klen + 1;
            size_t vn = n - klen - 1;
            if(vn >= 2 && (v[0] == '"' || v[0] == '\'') && v[vn - 1] == v[0]) { v++; vn -= 2; }
            if(vn >= len) vn = len - 1;
            memcpy(out, v, vn);
            out[vn] = '\0';
            found = vn > 0;
        }
        l = eol ? eol + 1 : NULL;
    }
    return found;
}

/* Developer mode on, Android style: ENTER 7 times on the ground's Version row
 * (counted per visit of the page). Persisted through gsmenu.sh into
 * /etc/default/pixelpilot (PIXELPILOT_DEVELOPER, pixelpilot.sh passes
 * --developer); the menu is rebuilt so the developer rows show. */
#define DEVELOPER_TAPS 7
static int g_version_taps;

static void developer_rebuild(int choice, void * user) { (void)choice; (void)user; colmenu_rebuild(); }

static void developer_saved(void * ctx, int rc)
{
    (void)ctx;
    if(rc != 0) return;   /* colmenu_exec_cb shows the error */
    colmenu_set_developer(true);
    colmenu_dialog("Developer mode",
                   "Developer mode is on: the menu now shows the developer settings.\n"
                   "Switch it off again in System Settings, Developer Mode.",
                   NULL, developer_rebuild, NULL);
}

static void version_tap(void * ctx)
{
    (void)ctx;
    if(++g_version_taps < DEVELOPER_TAPS) return;
    g_version_taps = 0;
    if(colmenu_developer())
        colmenu_dialog("Developer mode", "Developer mode is already on.", NULL, NULL, NULL);
    else
        colmenu_exec_cb("gsmenu.sh set gs system developer on", developer_saved, NULL);
}

/* System Settings -> Developer Mode (shown only while on): off again. gsmenu.sh
 * has persisted it by the time this runs. */
static void on_developer(const char * value)
{
    colmenu_set_developer(strcmp(value, "on") == 0);
    colmenu_rebuild();
}

/* `tap`: the Version row becomes an ENTER-able row calling it (the ground's). */
static void emit_os_release(colmenu_emit_t * e, const char * text, void (*tap)(void * ctx))
{
    int rows = 0;
    for(size_t i = 0; i < sizeof(version_fields) / sizeof(version_fields[0]); i++) {
        const version_field_t * f = &version_fields[i];
        for(int k = 0; k < 3 && f->keys[k]; k++) {
            char v[128];
            if(!os_release_value(text, f->keys[k], v, sizeof(v))) continue;
            /* TIME_STAMP is the build time in epoch seconds */
            if(strcmp(f->keys[k], "TIME_STAMP") == 0) {
                time_t t = (time_t)strtoll(v, NULL, 10);
                struct tm tm;
                if(t > 0 && localtime_r(&t, &tm)) strftime(v, sizeof(v), "%Y-%m-%d %H:%M", &tm);
            }
            if(tap && strcmp(f->keys[k], "VERSION") == 0)
                colmenu_emit_action_value(e, NULL, f->label, v, tap, NULL);
            else
                colmenu_emit_value(e, NULL, f->label, v);
            rows++;
            break;
        }
    }
    if(rows == 0) colmenu_emit_value(e, NULL, "No version information", "");
}

static void build_version(colmenu_emit_t * e)
{
    char text[4096] = "";
    FILE * f = fopen("/etc/os-release", "r");
    if(f) {
        text[fread(text, 1, sizeof(text) - 1, f)] = '\0';
        fclose(f);
    }
    g_version_taps = 0;
    colmenu_emit_label(e, "Ground");
    emit_os_release(e, text, version_tap);

    /* The air unit only when it answers: gsmenu.sh prints nothing without a
     * link (prefetched on the loader thread, so opening the page never blocks). */
    char * air = colmenu_get("gs", "version", "air", NULL);
    if(air && *air) {
        colmenu_emit_label(e, "Air");
        emit_os_release(e, air, NULL);
    }
    free(air);
}
static const char * const version_prefetch[] = { "air", NULL };
static const colmenu_page_t sys_version_page = { .title="Version", .type="gs", .page="version",
                                                .build=build_version, .prefetch=version_prefetch };

static const colmenu_item_t system_items[] = {
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_WIFI,  .label="Receiver", .sub=&sys_receiver_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_AUDIO, .label="Audio",    .sub=&sys_audio_page, .available=audio_available },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_IMAGE, .label="Display",  .sub=&sys_display_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_VIDEO, .label="DVR",      .sub=&sys_dvr_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_WIFI,  .label="Restream", .sub=&sys_restream_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_WIFI,  .label="WiFi",     .sub=&wifi_page, .available=wifi_available },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_EDIT,  .label="OSD",      .sub=&osd_editor_page },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_REFRESH, .label="Fan",    .sub=&sys_fan_page, .available=gs_fan_available },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_EYE_OPEN, .label="Head tracking", .sub=&sys_headtrack_page,
      .mode_mask=COLMENU_MODE_ARTOSYN, .available=headtrack_available },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_WIFI,  .label="ELRS Backpack", .sub=&sys_backpack_page, .available=backpack_available },
#ifndef USE_SIMULATOR
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_BELL,  .label="Date & Time", .sub=&sys_datetime_page },
#endif
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_LIST,  .label="Version",  .sub=&sys_version_page },
    { .kind=COLMENU_SWITCH,  .icon=LV_SYMBOL_SETTINGS, .label="Developer Mode", .param="developer",
      .on_change=on_developer, .dev_only=true },
};
static const colmenu_page_t system_page = { "System", "gs", "system", system_items,
                                            sizeof(system_items) / sizeof(system_items[0]) };

/* DVR-Player: a recordings browser (like the old create_gs_dvr_menu); selecting
 * a file starts playback on dvr_screen, and the player's Stop button returns. */
static void play_recording(void * ctx)
{
    dvr_page_group = lv_indev_get_group(indev_drv);   /* Stop returns to this list */
#ifndef USE_SIMULATOR
    switch_pipeline_source("file", (const char *)ctx);
#endif
    lv_screen_load(dvr_screen);
    lv_indev_set_group(indev_drv, dvr_group);
    lv_indev_wait_release(indev_drv);   /* don't let the ENTER release hit a control */
    change_playbutton_label(LV_SYMBOL_PAUSE);
}
static void build_dvr(colmenu_emit_t * e)
{
    char dir[256] = "./";
    if(dvr_template) {
        const char * sl = strrchr(dvr_template, '/');
        if(sl) { size_t n = sl - dvr_template + 1; if(n < sizeof(dir)) { memcpy(dir, dvr_template, n); dir[n] = '\0'; } }
    }
    colmenu_emit_label(e, "Recordings");
    int n = 0;
    DIR * d = opendir(dir);
    if(d) {
        struct dirent * ent;
        while((ent = readdir(d))) {
            char * ext = strrchr(ent->d_name, '.');
            if(ext && strcmp(ext, ".mp4") == 0) {
                char full[512];
                snprintf(full, sizeof(full), "%s%s", dir, ent->d_name);
                colmenu_emit_action(e, LV_SYMBOL_VIDEO, ent->d_name, play_recording, strdup(full));
                n++;
            }
        }
        closedir(d);
    }
    if(n == 0) colmenu_emit_label(e, "No recordings found");
}
static const colmenu_page_t dvr_page = { .title="DVR-Player", .type="gs", .page="dvr", .build=build_dvr };

/* GS APFPV connection page (shown in APFPV mode) */
static void reset_apfpv_action(void) { colmenu_exec("gsmenu.sh set gs apfpv reset"); }

/* Per-wlx-adapter enable + connection status, listed dynamically from the live
 * interface set (the old apfpv page did this inline). Enable toggles the adapter
 * (gsmenu.sh set gs apfpv <iface> on/off); status is read-only ("status <iface>"). */
static void build_apfpv_adapters(colmenu_emit_t * e)
{
    FILE * fp = popen("ip -o link show | awk -F': ' '{print $2}' | grep '^wlx' 2>/dev/null", "r");
    int n = 0;
    if(fp) {
        char line[128];
        while(fgets(line, sizeof(line), fp)) {
            line[strcspn(line, " \t\r\n")] = '\0';   /* trim to bare iface name */
            if(line[0] == '\0') continue;
            n++;
            char lbl[160];
            snprintf(lbl, sizeof(lbl), "Enable %s", line);
            colmenu_emit_switch(e, LV_SYMBOL_WIFI, lbl, "gs", "apfpv", line, NULL);

            char sparam[160];
            snprintf(sparam, sizeof(sparam), "status %s", line);
            char * st = colmenu_get("gs", "apfpv", sparam, NULL);
            colmenu_emit_value(e, LV_SYMBOL_SETTINGS, "Status", st ? st : "-");
            free(st);
        }
        pclose(fp);
    }
    if(n == 0) colmenu_emit_label(e, "No wlx adapters found");
}
static const colmenu_page_t apfpv_adapters_page = { .title="Adapters", .type="gs", .page="apfpv", .build=build_apfpv_adapters };

static const colmenu_item_t gs_apfpv_items[] = {
    { .kind=COLMENU_TEXT,    .icon=LV_SYMBOL_WIFI,      .label="SSID",        .param="ssid" },
    { .kind=COLMENU_TEXT,    .icon=LV_SYMBOL_EYE_CLOSE, .label="Password",    .param="password" },
    { .kind=COLMENU_SUBMENU, .icon=LV_SYMBOL_LIST,      .label="Adapters",    .sub=&apfpv_adapters_page },
    { .kind=COLMENU_ACTION,  .icon=LV_SYMBOL_REFRESH,   .label="Reset APFPV", .on_activate=reset_apfpv_action },
};
static const colmenu_page_t gs_apfpv_page = { "APFPV", "gs", "apfpv", gs_apfpv_items, 4 };

/* ── root (mode-dependent) ──────────────────────────────────────────────────── */

static void build_root(colmenu_emit_t * e)
{
    /* RXMODE is set from the backend at open, and updated live by
     * on_rx_mode_change(). */
    const colmenu_page_t * camera = &camera_page;

    /* Drone (air) pages are gated on VTX detection — greyed until the drone is
     * seen (mirrors the old check_connection_timer behaviour). */
    colmenu_emit_label(e, "Drone Settings");
    switch(RXMODE) {
    case APFPV:
        colmenu_emit_submenu_gated(e, LV_SYMBOL_WIFI, "AALink", &air_aalink_page);
        break;
    case ARTOSYN:
        colmenu_emit_submenu_gated(e, LV_SYMBOL_WIFI, "Artosyn", &air_artosyn_page);
        camera = &waybeam_page;
        break;
    case WFB:
    default:
        colmenu_emit_submenu_gated(e, LV_SYMBOL_WIFI, "WFB-NG", &air_wfbng_page);
        colmenu_emit_submenu_gated(e, LV_SYMBOL_WIFI, "ALink",  &air_alink_page);
        break;
    }
    colmenu_emit_submenu_gated(e, LV_SYMBOL_IMAGE,    "Camera",    camera);
    /* Artosyn air units have a single serial port and the OSD is always
     * rendered on the ground, so there is nothing to configure here. */
    if(RXMODE != ARTOSYN)
        colmenu_emit_submenu_gated(e, LV_SYMBOL_DOWNLOAD, "Telemetry", &air_tel_page);
    colmenu_emit_submenu_gated(e, LV_SYMBOL_PLAY,     "Actions",   &air_actions_page);

    colmenu_emit_label(e, "GS Settings");
    switch(RXMODE) {
    case APFPV:   colmenu_emit_submenu(e, LV_SYMBOL_WIFI, "APFPV",   &gs_apfpv_page);   break;
    case ARTOSYN: colmenu_emit_submenu(e, LV_SYMBOL_WIFI, "Artosyn", &gs_artosyn_page); break;
    case WFB:
    default:      colmenu_emit_submenu(e, LV_SYMBOL_WIFI, "WFB-NG",  &gs_wfbng_page);   break;
    }
    colmenu_emit_submenu(e, LV_SYMBOL_VIDEO,    "DVR-Player",      &dvr_page);
    colmenu_emit_submenu(e, LV_SYMBOL_SETTINGS, "System Settings", &system_page);
    colmenu_emit_submenu(e, LV_SYMBOL_PLAY,     "Actions",         &gs_actions_page);
}
static const colmenu_page_t root_page = { .title="Menu", .build=build_root };

const colmenu_page_t * colmenu_pages_root(void)
{
    mode_is_apfpv();   /* initialise RXMODE from the backend before first build */
    return &root_page;
}
