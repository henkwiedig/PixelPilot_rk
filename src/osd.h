#ifndef OSD_H
#define OSD_H
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#ifndef USE_SIMULATOR
#include "drm.h"
#endif

extern int enable_osd;
extern bool osd_custom_message;
extern pthread_mutex_t osd_mutex;

#define TAG_MAX_LEN 64

typedef struct {
    char key[TAG_MAX_LEN];
    char val[TAG_MAX_LEN];
} osd_tag;

#ifdef __cplusplus
extern "C" {
#endif
// Batch functions are when you publish several facts from the same place
// It has optimized publishing algorithm - takes the lock only once per-batch
void *osd_batch_init(uint n);
void osd_publish_batch(void *batch);
void osd_add_bool_fact(void *batch, char const *name, osd_tag *tags, int n_tags, bool value);
void osd_add_int_fact(void *batch, char const *name, osd_tag *tags, int n_tags, long value);
void osd_add_uint_fact(void *batch, char const *name, osd_tag *tags, int n_tags, ulong value);
void osd_add_double_fact(void *batch, char const *name, osd_tag *tags, int n_tags, double value);
void osd_add_str_fact(void *batch, char const *name, osd_tag *tags, int n_tags, const char *value);

// Publish individual facts
void osd_publish_bool_fact(char const *name, osd_tag *tags, int n_tags, bool value);
void osd_publish_int_fact(char const *name, osd_tag *tags, int n_tags, long value);
void osd_publish_uint_fact(char const *name, osd_tag *tags, int n_tags, ulong value);
void osd_publish_double_fact(char const *name, osd_tag *tags, int n_tags, double value);
void osd_publish_str_fact(char const *name, osd_tag *tags, int n_tags, const char *value);
// Reset the facts whose name starts with one of `prefixes` back to undefined;
// the active sources re-publish theirs. Scoped by name on purpose - facts that
// are published only once (video.width/height, video.codec, ...) would never
// come back from a global flush.
void osd_flush_facts(const char *const *prefixes, int n_prefixes);

struct lv_obj_t;
// Build the OSD widgets from the JSON layout at `config_path` into a full-screen
// container on `parent` and start the fact processor thread. `assets_override`
// (may be NULL) replaces the layout's assets_dir, e.g. for the simulator; it is
// never written back. Call with the OSD lock held (see osd_lock).
void osd_engine_start(struct lv_obj_t *parent, int screen_w, int screen_h,
                      const char *config_path, const char *assets_override);
// The OSD size: "small", "medium" (what layouts are written for) or "large".
// Text, icons, fixed sizes and distances from the anchors scale together
// (GS > System Settings > Display > OSD Size, --osd-size). Before
// osd_engine_start it picks the size to start with; afterwards it rebuilds the
// OSD (call with the OSD lock held, as menu callbacks are). False for an
// unknown name.
bool osd_set_size(const char *name);
// Developer mode's OSD layout: on = osd-developer.json next to the --osd-config
// file osd.json (any <name>.json: <name>-developer.json), where there is one;
// off = the --osd-config file again. Before osd_engine_start it picks the layout
// to start with; afterwards it reloads the OSD (OSD lock held, as menu callbacks
// are). The menu's developer mode calls it (colmenu_set_developer).
void osd_set_developer_layout(bool on);
// The lock serialising all LVGL work: the render loop (tick + lv_task_handler, which
// runs the menu callbacks) and the fact processor thread. Not recursive.
void osd_lock(void);
void osd_unlock(void);
// Call once per pass of the OSD render loop: runs the widgets' frameTick()
// (widgets presenting their own frames, like the MSP OSD) every time, and
// lets them refresh from their latest facts (tick()) at most once per
// refresh_frequency_ms. Call with the OSD lock held.
void osd_tick_if_due(void);

#ifndef USE_SIMULATOR
uint32_t osd_gl_process(struct modeset_buf* buf);
#endif
#ifdef __cplusplus
}
#endif

#endif
