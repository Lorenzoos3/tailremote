#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_mutter.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef TAILREMOTE_HAS_MUTTER
#include <dbus/dbus.h>
#include <pipewire/pipewire.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>
#endif

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

#define TR_DRM_MOD_LINEAR       0ULL
#define TR_I915_MOD_X_TILED     0x0100000000000001ULL
#define TR_I915_MOD_Y_TILED     0x0100000000000002ULL

void tr_mutter_ensure_session_env(void) {
    char rt_dir[128];
    const char *xdg_rt = getenv("XDG_RUNTIME_DIR");
    if (!xdg_rt || !xdg_rt[0]) {
        snprintf(rt_dir, sizeof(rt_dir), "/run/user/%u", (unsigned)geteuid());
        struct stat st;
        if (stat(rt_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
            setenv("XDG_RUNTIME_DIR", rt_dir, 0);
            xdg_rt = getenv("XDG_RUNTIME_DIR");
        }
    }
    if (!xdg_rt || !xdg_rt[0]) {
        return;
    }

    const char *dbus_addr = getenv("DBUS_SESSION_BUS_ADDRESS");
    if (!dbus_addr || !dbus_addr[0]) {
        char bus_path[256];
        snprintf(bus_path, sizeof(bus_path), "%s/bus", xdg_rt);
        if (access(bus_path, F_OK) == 0) {
            char addr[288];
            snprintf(addr, sizeof(addr), "unix:path=%s", bus_path);
            setenv("DBUS_SESSION_BUS_ADDRESS", addr, 0);
        }
    }

    const char *wl = getenv("WAYLAND_DISPLAY");
    if (!wl || !wl[0]) {
        char wl_path[256];
        snprintf(wl_path, sizeof(wl_path), "%s/wayland-0", xdg_rt);
        if (access(wl_path, F_OK) == 0) {
            setenv("WAYLAND_DISPLAY", "wayland-0", 0);
        }
    }
}

#ifndef TAILREMOTE_HAS_MUTTER

bool tr_mutter_available(void) { return false; }
int tr_mutter_list_displays(tr_display_t *out, int max_out) {
    (void)out; (void)max_out; return -1;
}
int tr_mutter_ensure_headless(int width, int height, int fps, float scale,
                              char *out_name, size_t out_cap) {
    (void)width; (void)height; (void)fps; (void)scale; (void)out_name; (void)out_cap; return -1;
}
int tr_mutter_remove_headless(const char *name) { (void)name; return -1; }
tr_mutter_capture_t *tr_mutter_capture_create(const char *display_id, int target_fps,
                                              tr_frame_cb on_frame, tr_cursor_cb on_cursor,
                                              void *userdata) {
    (void)display_id; (void)target_fps; (void)on_frame; (void)on_cursor; (void)userdata; return NULL;
}
int  tr_mutter_capture_start(tr_mutter_capture_t *mc) { (void)mc; return -1; }
void tr_mutter_capture_stop(tr_mutter_capture_t *mc) { (void)mc; }
void tr_mutter_capture_set_show_cursor(tr_mutter_capture_t *mc, bool show) { (void)mc; (void)show; }
void tr_mutter_capture_disable_dmabuf(tr_mutter_capture_t *mc) { (void)mc; }
void tr_mutter_capture_request_settle(tr_mutter_capture_t *mc) { (void)mc; }
void tr_mutter_capture_destroy(tr_mutter_capture_t *mc) { (void)mc; }
void tr_mutter_input_mouse_move(const char *display_id, double norm_x, double norm_y) {
    (void)display_id; (void)norm_x; (void)norm_y;
}
void tr_mutter_input_mouse_button(const char *display_id, uint32_t evdev_btn, bool down) {
    (void)display_id; (void)evdev_btn; (void)down;
}
void tr_mutter_input_mouse_wheel(const char *display_id, double dx, double dy) {
    (void)display_id; (void)dx; (void)dy;
}
void tr_mutter_input_key(const char *display_id, uint32_t evdev_keycode, bool down) {
    (void)display_id; (void)evdev_keycode; (void)down;
}

#else /* TAILREMOTE_HAS_MUTTER */

#define TR_MUTTER_MAX_SESSIONS 8
#define TR_MUTTER_SETTLE_STEPS 6

static const int k_mutter_settle_ms[TR_MUTTER_SETTLE_STEPS] = {35, 50, 70, 95, 120, 150};

static pthread_once_t g_init_once = PTHREAD_ONCE_INIT;

static void init_libs_once(void) {
    dbus_threads_init_default();
    pw_init(NULL, NULL);
}

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

static bool is_virtual_id(const char *id) {
    return id && (strcmp(id, "TAILREMOTE") == 0 || strcmp(id, "virtual") == 0);
}

/* ---------- Virtual Display State ---------- */
static pthread_mutex_t g_virt_mu = PTHREAD_MUTEX_INITIALIZER;
static bool  g_virt_active = false;
static int   g_virt_w      = 1920;
static int   g_virt_h      = 1080;
static int   g_virt_fps    = 60;
static float g_virt_scale  = 1.0f;

/* ---------- Active Capture Sessions Registry (for Input Routing) ---------- */
struct tr_mutter_capture {
    char         display_id[64];
    int          target_fps;
    bool         is_virtual;
    tr_frame_cb  on_frame;
    tr_cursor_cb on_cursor;
    void        *userdata;

    atomic_bool  started;
    atomic_bool  stopping;
    atomic_bool  show_cursor;
    atomic_bool  dmabuf_disabled;

    /* Private D-Bus session (shared between capture teardown and input calls) */
    pthread_mutex_t dbus_mu;
    DBusConnection *dbus;
    char            rd_path[256];
    char            sc_path[256];
    char            stream_path[256];
    char            mapping_id[128];
    uint32_t        pw_node_id;

    /* PipeWire video stream */
    struct pw_thread_loop *pw_loop;
    struct pw_stream      *pw_stream;
    struct spa_hook        pw_listener;
    struct spa_source     *settle_timer;
    struct spa_video_info_raw video_info;
    bool                   has_format;
    bool                   use_dmabuf;
    uint32_t               stream_w;
    uint32_t               stream_h;
    uint32_t               drm_format;
    uint64_t               drm_modifier;

    /* Last copied frame for zero-stall PipeWire queueing & static settle frames */
    pthread_mutex_t frame_mu;
    uint8_t        *last_buf;
    size_t          last_cap;
    size_t          last_size;
    uint32_t        last_w;
    uint32_t        last_h;
    uint32_t        last_stride;
    uint32_t        last_drm_fmt;
    bool            has_last_frame;
    int             settle_remaining;

    /* Logical dimensions for pointer coordinate scaling */
    atomic_uint     logical_w;
    atomic_uint     logical_h;
};

static pthread_mutex_t      g_sess_mu = PTHREAD_MUTEX_INITIALIZER;
static tr_mutter_capture_t *g_sessions[TR_MUTTER_MAX_SESSIONS];

static void register_session(tr_mutter_capture_t *mc) {
    pthread_mutex_lock(&g_sess_mu);
    for (int i = 0; i < TR_MUTTER_MAX_SESSIONS; ++i) {
        if (!g_sessions[i]) {
            g_sessions[i] = mc;
            break;
        }
    }
    pthread_mutex_unlock(&g_sess_mu);
}

static void unregister_session(tr_mutter_capture_t *mc) {
    pthread_mutex_lock(&g_sess_mu);
    for (int i = 0; i < TR_MUTTER_MAX_SESSIONS; ++i) {
        if (g_sessions[i] == mc) {
            g_sessions[i] = NULL;
        }
    }
    pthread_mutex_unlock(&g_sess_mu);
}

/* ---------- D-Bus Helpers ---------- */

static DBusConnection *open_private_session_bus(void) {
    tr_mutter_ensure_session_env();
    pthread_once(&g_init_once, init_libs_once);

    DBusError err;
    dbus_error_init(&err);
    DBusConnection *conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
    if (!conn) {
        if (dbus_error_is_set(&err)) {
            fprintf(stderr, "[mutter] D-Bus connect failed: %s\n", err.message);
            dbus_error_free(&err);
        }
        return NULL;
    }
    dbus_connection_set_exit_on_disconnect(conn, FALSE);
    return conn;
}

static void close_private_bus(DBusConnection *conn) {
    if (!conn) return;
    dbus_connection_flush(conn);
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
}

static void append_dict_str(DBusMessageIter *dict, const char *key, const char *val) {
    DBusMessageIter entry, var;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &val);
    dbus_message_iter_close_container(&entry, &var);
    dbus_message_iter_close_container(dict, &entry);
}

static void append_dict_u32(DBusMessageIter *dict, const char *key, uint32_t val) {
    DBusMessageIter entry, var;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "u", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_UINT32, &val);
    dbus_message_iter_close_container(&entry, &var);
    dbus_message_iter_close_container(dict, &entry);
}

static void append_dict_bool(DBusMessageIter *dict, const char *key, bool val) {
    DBusMessageIter entry, var;
    dbus_bool_t b = val ? TRUE : FALSE;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "b", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &b);
    dbus_message_iter_close_container(&entry, &var);
    dbus_message_iter_close_container(dict, &entry);
}

bool tr_mutter_available(void) {
    static pthread_mutex_t probe_mu = PTHREAD_MUTEX_INITIALIZER;
    static int cached = -1;

    tr_mutter_ensure_session_env();

    const char *hypr_sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (hypr_sig && hypr_sig[0] != '\0') {
        return false;
    }

    pthread_mutex_lock(&probe_mu);
    if (cached >= 0) {
        bool res = (cached == 1);
        pthread_mutex_unlock(&probe_mu);
        return res;
    }

    bool avail = false;
    DBusConnection *conn = open_private_session_bus();
    if (conn) {
        DBusMessage *msg = dbus_message_new_method_call(
            "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "NameHasOwner");
        if (msg) {
            const char *name = "org.gnome.Mutter.ScreenCast";
            dbus_message_append_args(msg, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID);
            DBusError err;
            dbus_error_init(&err);
            DBusMessage *reply = dbus_connection_send_with_reply_and_block(conn, msg, 1500, &err);
            dbus_message_unref(msg);
            if (reply) {
                dbus_bool_t has_owner = FALSE;
                if (dbus_message_get_args(reply, &err, DBUS_TYPE_BOOLEAN, &has_owner, DBUS_TYPE_INVALID)) {
                    avail = (has_owner == TRUE);
                }
                dbus_message_unref(reply);
            }
            if (dbus_error_is_set(&err)) {
                dbus_error_free(&err);
            }
        }
        close_private_bus(conn);
    }

    cached = avail ? 1 : 0;
    pthread_mutex_unlock(&probe_mu);
    return avail;
}

/* ---------- Display Enumeration via org.gnome.Mutter.DisplayConfig ---------- */

static int query_physical_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) return 0;

    DBusConnection *conn = open_private_session_bus();
    if (!conn) return 0;

    DBusMessage *msg = dbus_message_new_method_call(
        "org.gnome.Mutter.DisplayConfig",
        "/org/gnome/Mutter/DisplayConfig",
        "org.gnome.Mutter.DisplayConfig",
        "GetCurrentState");
    if (!msg) {
        close_private_bus(conn);
        return 0;
    }

    DBusError err;
    dbus_error_init(&err);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(conn, msg, 2000, &err);
    dbus_message_unref(msg);
    if (!reply) {
        if (dbus_error_is_set(&err)) dbus_error_free(&err);
        close_private_bus(conn);
        return 0;
    }

    int count = 0;
    DBusMessageIter root;
    if (!dbus_message_iter_init(reply, &root)) {
        dbus_message_unref(reply);
        close_private_bus(conn);
        return 0;
    }

    /* arg 0: uint32 serial */
    if (dbus_message_iter_get_arg_type(&root) == DBUS_TYPE_UINT32) {
        dbus_message_iter_next(&root);
    }

    /* arg 1: monitors a((ssss)a(siiddada{sv})a{sv}) */
    if (dbus_message_iter_get_arg_type(&root) == DBUS_TYPE_ARRAY) {
        DBusMessageIter mon_arr;
        dbus_message_iter_recurse(&root, &mon_arr);
        while (dbus_message_iter_get_arg_type(&mon_arr) == DBUS_TYPE_STRUCT && count < max_out) {
            DBusMessageIter mon;
            dbus_message_iter_recurse(&mon_arr, &mon);

            char connector[64] = {0};
            char vendor[64]    = {0};
            char product[64]   = {0};
            char disp_name[128] = {0};

            /* (ssss) monitor spec */
            if (dbus_message_iter_get_arg_type(&mon) == DBUS_TYPE_STRUCT) {
                DBusMessageIter spec;
                dbus_message_iter_recurse(&mon, &spec);
                const char *s = NULL;
                if (dbus_message_iter_get_arg_type(&spec) == DBUS_TYPE_STRING) {
                    dbus_message_iter_get_basic(&spec, &s);
                    if (s) snprintf(connector, sizeof(connector), "%s", s);
                    dbus_message_iter_next(&spec);
                }
                if (dbus_message_iter_get_arg_type(&spec) == DBUS_TYPE_STRING) {
                    dbus_message_iter_get_basic(&spec, &s);
                    if (s) snprintf(vendor, sizeof(vendor), "%s", s);
                    dbus_message_iter_next(&spec);
                }
                if (dbus_message_iter_get_arg_type(&spec) == DBUS_TYPE_STRING) {
                    dbus_message_iter_get_basic(&spec, &s);
                    if (s) snprintf(product, sizeof(product), "%s", s);
                }
                dbus_message_iter_next(&mon);
            }

            /* a(siiddada{sv}) modes */
            int32_t cur_w = 0, cur_h = 0, cur_hz = 60;
            float cur_scale = 1.0f;
            bool found_current = false;

            if (dbus_message_iter_get_arg_type(&mon) == DBUS_TYPE_ARRAY) {
                DBusMessageIter modes;
                dbus_message_iter_recurse(&mon, &modes);
                while (dbus_message_iter_get_arg_type(&modes) == DBUS_TYPE_STRUCT) {
                    DBusMessageIter mode;
                    dbus_message_iter_recurse(&modes, &mode);
                    int32_t mw = 0, mh = 0;
                    double mhz = 60.0, mscale = 1.0;
                    bool is_cur = false;

                    if (dbus_message_iter_get_arg_type(&mode) == DBUS_TYPE_STRING) dbus_message_iter_next(&mode);
                    if (dbus_message_iter_get_arg_type(&mode) == DBUS_TYPE_INT32) {
                        dbus_message_iter_get_basic(&mode, &mw);
                        dbus_message_iter_next(&mode);
                    }
                    if (dbus_message_iter_get_arg_type(&mode) == DBUS_TYPE_INT32) {
                        dbus_message_iter_get_basic(&mode, &mh);
                        dbus_message_iter_next(&mode);
                    }
                    if (dbus_message_iter_get_arg_type(&mode) == DBUS_TYPE_DOUBLE) {
                        dbus_message_iter_get_basic(&mode, &mhz);
                        dbus_message_iter_next(&mode);
                    }
                    if (dbus_message_iter_get_arg_type(&mode) == DBUS_TYPE_DOUBLE) {
                        dbus_message_iter_get_basic(&mode, &mscale);
                        dbus_message_iter_next(&mode);
                    }
                    /* supported_scales ad */
                    if (dbus_message_iter_get_arg_type(&mode) == DBUS_TYPE_ARRAY) {
                        dbus_message_iter_next(&mode);
                    }
                    /* mode props a{sv} */
                    if (dbus_message_iter_get_arg_type(&mode) == DBUS_TYPE_ARRAY) {
                        DBusMessageIter props;
                        dbus_message_iter_recurse(&mode, &props);
                        while (dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY) {
                            DBusMessageIter entry, var;
                            dbus_message_iter_recurse(&props, &entry);
                            const char *k = NULL;
                            dbus_message_iter_get_basic(&entry, &k);
                            dbus_message_iter_next(&entry);
                            if (k && strcmp(k, "is-current") == 0 &&
                                dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
                                dbus_message_iter_recurse(&entry, &var);
                                if (dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_BOOLEAN) {
                                    dbus_bool_t b = FALSE;
                                    dbus_message_iter_get_basic(&var, &b);
                                    is_cur = (b == TRUE);
                                }
                            }
                            dbus_message_iter_next(&props);
                        }
                    }

                    if (is_cur || !found_current) {
                        cur_w = mw;
                        cur_h = mh;
                        cur_hz = (int32_t)lround(mhz);
                        cur_scale = (mscale > 0.1) ? (float)mscale : 1.0f;
                        if (is_cur) found_current = true;
                    }
                    dbus_message_iter_next(&modes);
                }
                dbus_message_iter_next(&mon);
            }

            /* monitor props a{sv} */
            if (dbus_message_iter_get_arg_type(&mon) == DBUS_TYPE_ARRAY) {
                DBusMessageIter props;
                dbus_message_iter_recurse(&mon, &props);
                while (dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY) {
                    DBusMessageIter entry, var;
                    dbus_message_iter_recurse(&props, &entry);
                    const char *k = NULL;
                    dbus_message_iter_get_basic(&entry, &k);
                    dbus_message_iter_next(&entry);
                    if (k && strcmp(k, "display-name") == 0 &&
                        dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
                        dbus_message_iter_recurse(&entry, &var);
                        if (dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING) {
                            const char *dn = NULL;
                            dbus_message_iter_get_basic(&var, &dn);
                            if (dn && dn[0]) snprintf(disp_name, sizeof(disp_name), "%s", dn);
                        }
                    }
                    dbus_message_iter_next(&props);
                }
            }

            bool is_mutter_virtual = (strncmp(connector, "Meta-", 5) == 0) ||
                                     (strcmp(vendor, "MetaVendor") == 0);
            if (connector[0] && !is_mutter_virtual && cur_w > 0 && cur_h > 0 && found_current) {
                tr_display_t d;
                memset(&d, 0, sizeof(d));
                snprintf(d.id, sizeof(d.id), "%s", connector);
                if (disp_name[0]) {
                    snprintf(d.name, sizeof(d.name), "%s", disp_name);
                } else if (vendor[0] && product[0]) {
                    snprintf(d.name, sizeof(d.name), "%s %s", vendor, product);
                } else {
                    snprintf(d.name, sizeof(d.name), "%s", connector);
                }
                d.width = cur_w;
                d.height = cur_h;
                d.refresh_hz = cur_hz > 0 ? cur_hz : 60;
                d.scale = cur_scale;
                d.primary = false;
                d.headless = false;
                out[count++] = d;
            }
            dbus_message_iter_next(&mon_arr);
        }
        dbus_message_iter_next(&root);
    }

    /* arg 2: logical_monitors a(iiduba(ssss)a{sv}) -> fill x, y, scale, primary */
    if (count > 0 && dbus_message_iter_get_arg_type(&root) == DBUS_TYPE_ARRAY) {
        DBusMessageIter lm_arr;
        dbus_message_iter_recurse(&root, &lm_arr);
        while (dbus_message_iter_get_arg_type(&lm_arr) == DBUS_TYPE_STRUCT) {
            DBusMessageIter lm;
            dbus_message_iter_recurse(&lm_arr, &lm);
            int32_t lx = 0, ly = 0;
            double lscale = 1.0;
            dbus_bool_t lprimary = FALSE;

            if (dbus_message_iter_get_arg_type(&lm) == DBUS_TYPE_INT32) {
                dbus_message_iter_get_basic(&lm, &lx);
                dbus_message_iter_next(&lm);
            }
            if (dbus_message_iter_get_arg_type(&lm) == DBUS_TYPE_INT32) {
                dbus_message_iter_get_basic(&lm, &ly);
                dbus_message_iter_next(&lm);
            }
            if (dbus_message_iter_get_arg_type(&lm) == DBUS_TYPE_DOUBLE) {
                dbus_message_iter_get_basic(&lm, &lscale);
                dbus_message_iter_next(&lm);
            }
            /* transform u */
            if (dbus_message_iter_get_arg_type(&lm) == DBUS_TYPE_UINT32) {
                dbus_message_iter_next(&lm);
            }
            if (dbus_message_iter_get_arg_type(&lm) == DBUS_TYPE_BOOLEAN) {
                dbus_message_iter_get_basic(&lm, &lprimary);
                dbus_message_iter_next(&lm);
            }
            /* monitors a(ssss) */
            if (dbus_message_iter_get_arg_type(&lm) == DBUS_TYPE_ARRAY) {
                DBusMessageIter specs;
                dbus_message_iter_recurse(&lm, &specs);
                while (dbus_message_iter_get_arg_type(&specs) == DBUS_TYPE_STRUCT) {
                    DBusMessageIter sp;
                    dbus_message_iter_recurse(&specs, &sp);
                    if (dbus_message_iter_get_arg_type(&sp) == DBUS_TYPE_STRING) {
                        const char *conn_name = NULL;
                        dbus_message_iter_get_basic(&sp, &conn_name);
                        if (conn_name) {
                            for (int i = 0; i < count; ++i) {
                                if (strcmp(out[i].id, conn_name) == 0) {
                                    out[i].x = lx;
                                    out[i].y = ly;
                                    if (lscale > 0.1) out[i].scale = (float)lscale;
                                    out[i].primary = (lprimary == TRUE);
                                }
                            }
                        }
                    }
                    dbus_message_iter_next(&specs);
                }
            }
            dbus_message_iter_next(&lm_arr);
        }
    }

    dbus_message_unref(reply);
    close_private_bus(conn);
    return count;
}

int tr_mutter_list_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) return -1;

    int count = query_physical_displays(out, max_out);

    pthread_mutex_lock(&g_virt_mu);
    bool virt = g_virt_active;
    int vw = g_virt_w, vh = g_virt_h, vfps = g_virt_fps;
    float vscale = g_virt_scale;
    pthread_mutex_unlock(&g_virt_mu);

    if (virt && count < max_out) {
        tr_display_t vd;
        memset(&vd, 0, sizeof(vd));
        snprintf(vd.id, sizeof(vd.id), "%s", "TAILREMOTE");
        snprintf(vd.name, sizeof(vd.name), "%s", "Virtual Display");
        vd.width      = vw;
        vd.height     = vh;
        vd.refresh_hz = vfps;
        vd.scale      = vscale > 0.1f ? vscale : 1.0f;
        vd.primary    = (count == 0);
        vd.headless   = true;
        out[count++]  = vd;
    }

    bool any_primary = false;
    for (int i = 0; i < count; ++i) {
        if (out[i].primary) any_primary = true;
    }
    if (count > 0 && !any_primary) {
        out[0].primary = true;
    }
    return count;
}

/* Forward declaration for live virtual display resize */
static void trigger_virtual_stream_resize(int width, int height, int fps);

int tr_mutter_ensure_headless(int width, int height, int fps, float scale,
                              char *out_name, size_t out_cap) {
    if (width <= 0)  width = 1920;
    if (height <= 0) height = 1080;
    if (fps <= 0)    fps = 60;
    if (scale <= 0.0f) scale = 1.0f;

    /* Keep dimensions even for H.264/HEVC NV12 encoding */
    width  = (width + 1) & ~1;
    height = (height + 1) & ~1;

    pthread_mutex_lock(&g_virt_mu);
    bool changed = !g_virt_active || g_virt_w != width || g_virt_h != height || g_virt_fps != fps;
    g_virt_active = true;
    g_virt_w      = width;
    g_virt_h      = height;
    g_virt_fps    = fps;
    g_virt_scale  = scale;
    pthread_mutex_unlock(&g_virt_mu);

    if (out_name && out_cap > 0) {
        snprintf(out_name, out_cap, "%s", "TAILREMOTE");
    }

    if (changed) {
        trigger_virtual_stream_resize(width, height, fps);
    }
    return 0;
}

int tr_mutter_remove_headless(const char *name) {
    (void)name;
    pthread_mutex_lock(&g_virt_mu);
    g_virt_active = false;
    pthread_mutex_unlock(&g_virt_mu);
    return 0;
}

/* ---------- PipeWire Video Stream ---------- */

static uint32_t spa_video_fmt_to_drm(enum spa_video_format fmt) {
    switch (fmt) {
    case SPA_VIDEO_FORMAT_BGRA: return TR_DRM_FORMAT_ARGB8888;
    case SPA_VIDEO_FORMAT_BGRx: return TR_DRM_FORMAT_XRGB8888;
    case SPA_VIDEO_FORMAT_RGBA: return TR_DRM_FORMAT_ABGR8888;
    case SPA_VIDEO_FORMAT_RGBx: return TR_DRM_FORMAT_XBGR8888;
    default:                    return TR_DRM_FORMAT_XRGB8888;
    }
}

static uint32_t build_video_format_pods(struct spa_pod_builder *b,
                                        bool is_virtual,
                                        int req_w, int req_h, int fps,
                                        bool allow_dmabuf,
                                        const struct spa_pod *out_params[2]) {
    if (fps <= 0) fps = 60;
    struct spa_rectangle def_size = SPA_RECTANGLE((uint32_t)req_w, (uint32_t)req_h);
    struct spa_rectangle min_size = is_virtual ? def_size : SPA_RECTANGLE(16, 16);
    struct spa_rectangle max_size = is_virtual ? def_size : SPA_RECTANGLE(8192, 8192);
    struct spa_fraction def_fps = SPA_FRACTION((uint32_t)fps, 1);
    struct spa_fraction min_fps = SPA_FRACTION(0, 1);
    struct spa_fraction max_fps = SPA_FRACTION((uint32_t)fps, 1);

    uint32_t n = 0;
    if (allow_dmabuf) {
        struct spa_pod_frame f0, f1;
        spa_pod_builder_push_object(b, &f0, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
        spa_pod_builder_add(
            b,
            SPA_FORMAT_mediaType,    SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(
                5,
                SPA_VIDEO_FORMAT_BGRx,
                SPA_VIDEO_FORMAT_BGRx,
                SPA_VIDEO_FORMAT_BGRA,
                SPA_VIDEO_FORMAT_RGBx,
                SPA_VIDEO_FORMAT_RGBA),
            SPA_FORMAT_VIDEO_size,         SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size),
            SPA_FORMAT_VIDEO_framerate,    SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps),
            SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps),
            0);
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
        spa_pod_builder_push_choice(b, &f1, SPA_CHOICE_Enum, 0);
        spa_pod_builder_long(b, (int64_t)TR_DRM_MOD_LINEAR);
        spa_pod_builder_long(b, (int64_t)TR_DRM_MOD_LINEAR);
        spa_pod_builder_long(b, (int64_t)TR_I915_MOD_X_TILED);
        spa_pod_builder_long(b, (int64_t)TR_I915_MOD_Y_TILED);
        spa_pod_builder_pop(b, &f1);
        out_params[n++] = spa_pod_builder_pop(b, &f0);
    }

    out_params[n++] = spa_pod_builder_add_object(
        b,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType,    SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(
            5,
            SPA_VIDEO_FORMAT_BGRx,
            SPA_VIDEO_FORMAT_BGRx,
            SPA_VIDEO_FORMAT_BGRA,
            SPA_VIDEO_FORMAT_RGBx,
            SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size,          SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size),
        SPA_FORMAT_VIDEO_framerate,     SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps),
        SPA_FORMAT_VIDEO_maxFramerate,  SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps));
    return n;
}

static void schedule_settle_timer_locked(tr_mutter_capture_t *mc) {
    if (!mc || !mc->settle_timer || !mc->pw_loop) return;
    if (mc->settle_remaining <= 0) return;

    int idx = TR_MUTTER_SETTLE_STEPS - mc->settle_remaining;
    if (idx < 0) idx = 0;
    if (idx >= TR_MUTTER_SETTLE_STEPS) idx = TR_MUTTER_SETTLE_STEPS - 1;
    int ms = k_mutter_settle_ms[idx];

    struct timespec val;
    val.tv_sec  = ms / 1000;
    val.tv_nsec = (long)(ms % 1000) * 1000000L;
    struct timespec zero = {0, 0};
    pw_loop_update_timer(pw_thread_loop_get_loop(mc->pw_loop), mc->settle_timer, &val, &zero, false);
}

static void on_settle_timer(void *userdata, uint64_t expirations) {
    (void)expirations;
    tr_mutter_capture_t *mc = (tr_mutter_capture_t *)userdata;
    if (!mc || atomic_load(&mc->stopping)) return;

    tr_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    bool emit = false;

    pthread_mutex_lock(&mc->frame_mu);
    if (mc->has_last_frame && mc->last_buf && mc->last_size > 0 && mc->settle_remaining > 0) {
        frame.width      = mc->last_w;
        frame.height     = mc->last_h;
        frame.stride     = mc->last_stride;
        frame.drm_format = mc->last_drm_fmt;
        frame.dmabuf_fd  = -1;
        frame.shm_data   = mc->last_buf;
        frame.shm_size   = mc->last_size;
        frame.pts_us     = mono_us();
        frame.is_dmabuf  = false;
        frame.is_settle  = true;
        mc->settle_remaining--;
        emit = true;
    }
    pthread_mutex_unlock(&mc->frame_mu);

    if (emit && mc->on_frame) {
        mc->on_frame(&frame, mc->userdata);
    }

    pthread_mutex_lock(&mc->frame_mu);
    if (mc->settle_remaining > 0 && !atomic_load(&mc->stopping)) {
        schedule_settle_timer_locked(mc);
    }
    pthread_mutex_unlock(&mc->frame_mu);
}

static void on_pw_state_changed(void *userdata, enum pw_stream_state old_state,
                                enum pw_stream_state state, const char *error) {
    (void)userdata;
    (void)old_state;
    if (state == PW_STREAM_STATE_ERROR) {
        fprintf(stderr, "[mutter] PipeWire stream error: %s\n", error ? error : "unknown");
    }
}

static void on_pw_param_changed(void *userdata, uint32_t id, const struct spa_pod *param) {
    tr_mutter_capture_t *mc = (tr_mutter_capture_t *)userdata;
    if (!mc || !param || id != SPA_PARAM_Format) return;

    if (spa_format_video_raw_parse(param, &mc->video_info) < 0) {
        return;
    }

    mc->stream_w   = mc->video_info.size.width;
    mc->stream_h   = mc->video_info.size.height;
    mc->drm_format = spa_video_fmt_to_drm(mc->video_info.format);
    mc->has_format = (mc->stream_w > 0 && mc->stream_h > 0);

    const struct spa_pod_prop *mod_prop = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_modifier);
    mc->use_dmabuf   = false;
    mc->drm_modifier = TR_DRM_MOD_LINEAR;
    if (mod_prop && !atomic_load(&mc->dmabuf_disabled)) {
        int64_t mod = 0;
        if (spa_pod_get_long(&mod_prop->value, &mod) == 0) {
            mc->use_dmabuf   = true;
            mc->drm_modifier = (uint64_t)mod;
        } else {
            uint32_t n_vals = 0, choice = 0;
            const struct spa_pod *vals = spa_pod_get_values(&mod_prop->value, &n_vals, &choice);
            if (vals && n_vals > 0 && vals->type == SPA_TYPE_Long) {
                const int64_t *arr = (const int64_t *)SPA_POD_BODY(vals);
                mc->use_dmabuf   = true;
                mc->drm_modifier = (uint64_t)arr[0];
            }
        }
    }

    if (mc->has_format) {
        atomic_store(&mc->logical_w, mc->stream_w);
        atomic_store(&mc->logical_h, mc->stream_h);
    }

    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const struct spa_pod *params[1];
    if (mc->use_dmabuf) {
        uint32_t data_types = (1u << SPA_DATA_DmaBuf);
        params[0] = spa_pod_builder_add_object(
            &b,
            SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_buffers,  SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
            SPA_PARAM_BUFFERS_blocks,   SPA_POD_Int(1),
            SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(data_types));
    } else {
        uint32_t data_types = (1u << SPA_DATA_MemPtr) | (1u << SPA_DATA_MemFd);
        params[0] = spa_pod_builder_add_object(
            &b,
            SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_buffers,  SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
            SPA_PARAM_BUFFERS_blocks,   SPA_POD_Int(1),
            SPA_PARAM_BUFFERS_size,     SPA_POD_Int((int32_t)(mc->stream_w * mc->stream_h * 4u)),
            SPA_PARAM_BUFFERS_stride,   SPA_POD_Int((int32_t)(mc->stream_w * 4u)),
            SPA_PARAM_BUFFERS_align,    SPA_POD_Int(16),
            SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(data_types));
    }
    pw_stream_update_params(mc->pw_stream, params, 1);
}

static void on_pw_process(void *userdata) {
    tr_mutter_capture_t *mc = (tr_mutter_capture_t *)userdata;
    if (!mc || !mc->pw_stream || !mc->has_format || atomic_load(&mc->stopping)) {
        return;
    }

    /* Drain queued buffers and keep only the latest for minimum latency */
    struct pw_buffer *latest = NULL;
    struct pw_buffer *b = NULL;
    while ((b = pw_stream_dequeue_buffer(mc->pw_stream)) != NULL) {
        if (latest) {
            pw_stream_queue_buffer(mc->pw_stream, latest);
        }
        latest = b;
    }
    if (!latest) return;

    struct spa_buffer *sbuf = latest->buffer;
    if (!sbuf || sbuf->n_datas < 1) {
        pw_stream_queue_buffer(mc->pw_stream, latest);
        return;
    }

    struct spa_data *d = &sbuf->datas[0];
    uint32_t w = mc->stream_w;
    uint32_t h = mc->stream_h;
    uint32_t stride = (d->chunk && d->chunk->stride > 0) ? (uint32_t)d->chunk->stride : (w * 4u);
    uint32_t offset = d->chunk ? d->chunk->offset : 0u;
    uint32_t size   = (d->chunk && d->chunk->size > 0) ? d->chunk->size : (stride * h);

    if (w == 0 || h == 0 || stride < w * 4u) {
        pw_stream_queue_buffer(mc->pw_stream, latest);
        return;
    }

    /* Zero-copy GPU DMA-BUF fast path (Intel/AMD VA-VPP hardware RGB->NV12 + scale) */
    if (d->type == SPA_DATA_DmaBuf && d->fd >= 0 && !atomic_load(&mc->dmabuf_disabled)) {
        if (mc->on_frame && !atomic_load(&mc->stopping)) {
            tr_frame_t f;
            memset(&f, 0, sizeof(f));
            f.width        = w;
            f.height       = h;
            f.stride       = stride;
            f.drm_format   = mc->drm_format;
            f.drm_modifier = mc->drm_modifier;
            f.dmabuf_id    = (uint64_t)(uintptr_t)latest;
            f.dmabuf_fd    = (int)d->fd;
            f.pts_us       = mono_us();
            f.is_dmabuf    = true;
            f.is_settle    = false;
            mc->on_frame(&f, mc->userdata);
        }
        pw_stream_queue_buffer(mc->pw_stream, latest);
        return;
    }

    size_t need_bytes = (size_t)stride * (size_t)h;
    const uint8_t *src_ptr = NULL;
    void *mapped = NULL;
    size_t mapped_len = 0;

    if (d->data != NULL) {
        if ((size_t)offset + need_bytes <= d->maxsize || size >= need_bytes) {
            src_ptr = (const uint8_t *)d->data + offset;
        }
    } else if (d->type == SPA_DATA_MemFd && d->fd >= 0) {
        mapped_len = (size_t)d->mapoffset + (size_t)d->maxsize;
        if (mapped_len >= (size_t)offset + need_bytes) {
            mapped = mmap(NULL, mapped_len, PROT_READ, MAP_SHARED, (int)d->fd, 0);
            if (mapped != MAP_FAILED) {
                src_ptr = (const uint8_t *)mapped + d->mapoffset + offset;
            } else {
                mapped = NULL;
            }
        }
    }

    if (!src_ptr) {
        if (mapped) munmap(mapped, mapped_len);
        pw_stream_queue_buffer(mc->pw_stream, latest);
        return;
    }

    int64_t pts = mono_us();
    bool copied = false;

    pthread_mutex_lock(&mc->frame_mu);
    if (mc->last_cap < need_bytes) {
        uint8_t *nb = (uint8_t *)realloc(mc->last_buf, need_bytes);
        if (nb) {
            mc->last_buf = nb;
            mc->last_cap = need_bytes;
        }
    }
    if (mc->last_buf && mc->last_cap >= need_bytes) {
        memcpy(mc->last_buf, src_ptr, need_bytes);
        mc->last_size        = need_bytes;
        mc->last_w           = w;
        mc->last_h           = h;
        mc->last_stride      = stride;
        mc->last_drm_fmt     = mc->drm_format;
        mc->has_last_frame   = true;
        mc->settle_remaining = TR_MUTTER_SETTLE_STEPS;
        copied = true;
    }
    pthread_mutex_unlock(&mc->frame_mu);

    if (mapped) munmap(mapped, mapped_len);
    pw_stream_queue_buffer(mc->pw_stream, latest);

    if (copied && mc->on_frame && !atomic_load(&mc->stopping)) {
        tr_frame_t f;
        memset(&f, 0, sizeof(f));
        f.width      = w;
        f.height     = h;
        f.stride     = stride;
        f.drm_format = mc->drm_format;
        f.dmabuf_fd  = -1;
        f.shm_data   = mc->last_buf;
        f.shm_size   = need_bytes;
        f.pts_us     = pts;
        f.is_dmabuf  = false;
        f.is_settle  = false;
        mc->on_frame(&f, mc->userdata);

        pthread_mutex_lock(&mc->frame_mu);
        schedule_settle_timer_locked(mc);
        pthread_mutex_unlock(&mc->frame_mu);
    }
}

static const struct pw_stream_events k_pw_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_pw_state_changed,
    .param_changed = on_pw_param_changed,
    .process       = on_pw_process,
};

typedef struct {
    tr_mutter_capture_t *mc;
    int width;
    int height;
    int fps;
} resize_req_t;

static int invoke_virtual_resize(struct spa_loop *loop, bool async, uint32_t seq,
                                 const void *data, size_t size, void *user_data) {
    (void)loop; (void)async; (void)seq; (void)data; (void)size;
    resize_req_t *req = (resize_req_t *)user_data;
    if (req && req->mc && req->mc->pw_stream && !atomic_load(&req->mc->stopping)) {
        uint8_t pod_buf[2048];
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
        const struct spa_pod *params[2];
        uint32_t n = build_video_format_pods(&b, req->mc->is_virtual, req->width, req->height,
                                             req->fps, !atomic_load(&req->mc->dmabuf_disabled), params);
        pw_stream_update_params(req->mc->pw_stream, params, n);
    }
    return 0;
}

static void trigger_virtual_stream_resize(int width, int height, int fps) {
    pthread_mutex_lock(&g_sess_mu);
    for (int i = 0; i < TR_MUTTER_MAX_SESSIONS; ++i) {
        tr_mutter_capture_t *mc = g_sessions[i];
        if (mc && mc->is_virtual && mc->pw_loop && mc->pw_stream && !atomic_load(&mc->stopping)) {
            resize_req_t req = { .mc = mc, .width = width, .height = height, .fps = fps };
            pw_loop_invoke(pw_thread_loop_get_loop(mc->pw_loop),
                           invoke_virtual_resize, 1, NULL, 0, false, &req);
        }
    }
    pthread_mutex_unlock(&g_sess_mu);
}

/* ---------- Mutter Session Setup / Teardown ---------- */

static bool dbus_get_string_prop(DBusConnection *conn, const char *dest, const char *path,
                                 const char *iface, const char *prop,
                                 char *out, size_t cap) {
    DBusMessage *msg = dbus_message_new_method_call(
        dest, path, "org.freedesktop.DBus.Properties", "Get");
    if (!msg) return false;
    dbus_message_append_args(msg, DBUS_TYPE_STRING, &iface,
                             DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID);
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(conn, msg, 3000, &err);
    dbus_message_unref(msg);
    if (!reply) {
        if (dbus_error_is_set(&err)) dbus_error_free(&err);
        return false;
    }

    bool ok = false;
    DBusMessageIter it, var;
    if (dbus_message_iter_init(reply, &it) &&
        dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_VARIANT) {
        dbus_message_iter_recurse(&it, &var);
        if (dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING) {
            const char *s = NULL;
            dbus_message_iter_get_basic(&var, &s);
            if (s && s[0]) {
                snprintf(out, cap, "%s", s);
                ok = true;
            }
        }
    }
    dbus_message_unref(reply);
    return ok;
}

static bool dbus_get_stream_params(DBusConnection *conn, const char *stream_path,
                                   char *mapping_out, size_t mapping_cap,
                                   uint32_t *out_logical_w, uint32_t *out_logical_h) {
    const char *iface = "org.gnome.Mutter.ScreenCast.Stream";
    const char *prop  = "Parameters";
    DBusMessage *msg = dbus_message_new_method_call(
        "org.gnome.Mutter.ScreenCast", stream_path,
        "org.freedesktop.DBus.Properties", "Get");
    if (!msg) return false;
    dbus_message_append_args(msg, DBUS_TYPE_STRING, &iface,
                             DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID);
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(conn, msg, 3000, &err);
    dbus_message_unref(msg);
    if (!reply) {
        if (dbus_error_is_set(&err)) dbus_error_free(&err);
        return false;
    }

    bool ok = false;
    DBusMessageIter it, var, dict;
    if (dbus_message_iter_init(reply, &it) &&
        dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_VARIANT) {
        dbus_message_iter_recurse(&it, &var);
        if (dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_ARRAY) {
            dbus_message_iter_recurse(&var, &dict);
            while (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY) {
                DBusMessageIter entry, evar;
                dbus_message_iter_recurse(&dict, &entry);
                const char *k = NULL;
                dbus_message_iter_get_basic(&entry, &k);
                dbus_message_iter_next(&entry);
                if (k && strcmp(k, "mapping-id") == 0 &&
                    dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
                    dbus_message_iter_recurse(&entry, &evar);
                    if (dbus_message_iter_get_arg_type(&evar) == DBUS_TYPE_STRING) {
                        const char *val = NULL;
                        dbus_message_iter_get_basic(&evar, &val);
                        if (val && val[0]) {
                            snprintf(mapping_out, mapping_cap, "%s", val);
                            ok = true;
                        }
                    }
                } else if (k && strcmp(k, "size") == 0 &&
                           dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
                    dbus_message_iter_recurse(&entry, &evar);
                    if (dbus_message_iter_get_arg_type(&evar) == DBUS_TYPE_STRUCT) {
                        DBusMessageIter st;
                        dbus_message_iter_recurse(&evar, &st);
                        int32_t sw = 0, sh = 0;
                        if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_INT32) {
                            dbus_message_iter_get_basic(&st, &sw);
                            dbus_message_iter_next(&st);
                        }
                        if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_INT32) {
                            dbus_message_iter_get_basic(&st, &sh);
                        }
                        if (sw > 0 && sh > 0) {
                            if (out_logical_w) *out_logical_w = (uint32_t)sw;
                            if (out_logical_h) *out_logical_h = (uint32_t)sh;
                        }
                    }
                }
                dbus_message_iter_next(&dict);
            }
        }
    }
    dbus_message_unref(reply);
    return ok;
}

static bool mutter_open_dbus_session(tr_mutter_capture_t *mc) {
    DBusConnection *conn = open_private_session_bus();
    if (!conn) return false;

    DBusError err;
    dbus_error_init(&err);

    /* 1. org.gnome.Mutter.RemoteDesktop.CreateSession() */
    DBusMessage *msg = dbus_message_new_method_call(
        "org.gnome.Mutter.RemoteDesktop", "/org/gnome/Mutter/RemoteDesktop",
        "org.gnome.Mutter.RemoteDesktop", "CreateSession");
    DBusMessage *reply = msg ? dbus_connection_send_with_reply_and_block(conn, msg, 3000, &err) : NULL;
    if (msg) dbus_message_unref(msg);
    if (!reply) {
        fprintf(stderr, "[mutter] RemoteDesktop.CreateSession failed: %s\n",
                dbus_error_is_set(&err) ? err.message : "unknown");
        dbus_error_free(&err);
        close_private_bus(conn);
        return false;
    }
    const char *rd_path = NULL;
    if (!dbus_message_get_args(reply, &err, DBUS_TYPE_OBJECT_PATH, &rd_path, DBUS_TYPE_INVALID) || !rd_path) {
        dbus_message_unref(reply);
        dbus_error_free(&err);
        close_private_bus(conn);
        return false;
    }
    snprintf(mc->rd_path, sizeof(mc->rd_path), "%s", rd_path);
    dbus_message_unref(reply);

    /* 2. Get SessionId property from RemoteDesktop session */
    char session_id[128] = {0};
    if (!dbus_get_string_prop(conn, "org.gnome.Mutter.RemoteDesktop", mc->rd_path,
                              "org.gnome.Mutter.RemoteDesktop.Session", "SessionId",
                              session_id, sizeof(session_id))) {
        fprintf(stderr, "[mutter] Failed to read RemoteDesktop SessionId\n");
        close_private_bus(conn);
        return false;
    }

    /* 3. org.gnome.Mutter.ScreenCast.CreateSession({"remote-desktop-session-id": session_id}) */
    msg = dbus_message_new_method_call(
        "org.gnome.Mutter.ScreenCast", "/org/gnome/Mutter/ScreenCast",
        "org.gnome.Mutter.ScreenCast", "CreateSession");
    if (!msg) {
        close_private_bus(conn);
        return false;
    }
    DBusMessageIter iter, dict;
    dbus_message_iter_init_append(msg, &iter);
    dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &dict);
    append_dict_str(&dict, "remote-desktop-session-id", session_id);
    dbus_message_iter_close_container(&iter, &dict);

    reply = dbus_connection_send_with_reply_and_block(conn, msg, 3000, &err);
    dbus_message_unref(msg);
    if (!reply) {
        fprintf(stderr, "[mutter] ScreenCast.CreateSession failed: %s\n",
                dbus_error_is_set(&err) ? err.message : "unknown");
        dbus_error_free(&err);
        close_private_bus(conn);
        return false;
    }
    const char *sc_path = NULL;
    if (!dbus_message_get_args(reply, &err, DBUS_TYPE_OBJECT_PATH, &sc_path, DBUS_TYPE_INVALID) || !sc_path) {
        dbus_message_unref(reply);
        dbus_error_free(&err);
        close_private_bus(conn);
        return false;
    }
    snprintf(mc->sc_path, sizeof(mc->sc_path), "%s", sc_path);
    dbus_message_unref(reply);

    /* 4. RecordVirtual or RecordMonitor */
    uint32_t cursor_mode = atomic_load(&mc->show_cursor) ? 1u : 0u; /* 0=hidden, 1=embedded */
    if (mc->is_virtual) {
        msg = dbus_message_new_method_call(
            "org.gnome.Mutter.ScreenCast", mc->sc_path,
            "org.gnome.Mutter.ScreenCast.Session", "RecordVirtual");
        if (!msg) {
            close_private_bus(conn);
            return false;
        }
        dbus_message_iter_init_append(msg, &iter);
        dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &dict);
        append_dict_u32(&dict, "cursor-mode", cursor_mode);
        append_dict_bool(&dict, "is-platform", false);
        dbus_message_iter_close_container(&iter, &dict);
    } else {
        msg = dbus_message_new_method_call(
            "org.gnome.Mutter.ScreenCast", mc->sc_path,
            "org.gnome.Mutter.ScreenCast.Session", "RecordMonitor");
        if (!msg) {
            close_private_bus(conn);
            return false;
        }
        const char *connector = mc->display_id;
        dbus_message_iter_init_append(msg, &iter);
        dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &connector);
        dbus_message_iter_open_container(&iter, DBUS_TYPE_ARRAY, "{sv}", &dict);
        append_dict_u32(&dict, "cursor-mode", cursor_mode);
        dbus_message_iter_close_container(&iter, &dict);
    }

    reply = dbus_connection_send_with_reply_and_block(conn, msg, 3000, &err);
    dbus_message_unref(msg);
    if (!reply) {
        fprintf(stderr, "[mutter] %s failed: %s\n",
                mc->is_virtual ? "RecordVirtual" : "RecordMonitor",
                dbus_error_is_set(&err) ? err.message : "unknown");
        dbus_error_free(&err);
        close_private_bus(conn);
        return false;
    }
    const char *stream_path = NULL;
    if (!dbus_message_get_args(reply, &err, DBUS_TYPE_OBJECT_PATH, &stream_path, DBUS_TYPE_INVALID) || !stream_path) {
        dbus_message_unref(reply);
        dbus_error_free(&err);
        close_private_bus(conn);
        return false;
    }
    snprintf(mc->stream_path, sizeof(mc->stream_path), "%s", stream_path);
    dbus_message_unref(reply);

    /* 5. Subscribe to PipeWireStreamAdded before Start() */
    char match_rule[384];
    snprintf(match_rule, sizeof(match_rule),
             "type='signal',interface='org.gnome.Mutter.ScreenCast.Stream',"
             "member='PipeWireStreamAdded',path='%s'",
             mc->stream_path);
    dbus_bus_add_match(conn, match_rule, &err);
    if (dbus_error_is_set(&err)) {
        dbus_error_free(&err);
    }
    dbus_connection_flush(conn);

    /* 6. Start the linked RemoteDesktop + ScreenCast session */
    msg = dbus_message_new_method_call(
        "org.gnome.Mutter.RemoteDesktop", mc->rd_path,
        "org.gnome.Mutter.RemoteDesktop.Session", "Start");
    reply = msg ? dbus_connection_send_with_reply_and_block(conn, msg, 5000, &err) : NULL;
    if (msg) dbus_message_unref(msg);
    if (!reply) {
        fprintf(stderr, "[mutter] RemoteDesktop.Session.Start failed: %s\n",
                dbus_error_is_set(&err) ? err.message : "unknown");
        dbus_error_free(&err);
        close_private_bus(conn);
        return false;
    }
    dbus_message_unref(reply);

    /* 7. Wait for PipeWireStreamAdded(uint32 node_id) signal (up to 5s) */
    uint32_t node_id = 0;
    int64_t deadline = mono_us() + 5000000LL;
    while (node_id == 0 && mono_us() < deadline) {
        dbus_connection_read_write(conn, 100);
        DBusMessage *sig = NULL;
        while ((sig = dbus_connection_pop_message(conn)) != NULL) {
            if (dbus_message_is_signal(sig, "org.gnome.Mutter.ScreenCast.Stream", "PipeWireStreamAdded") &&
                dbus_message_has_path(sig, mc->stream_path)) {
                dbus_uint32_t nid = 0;
                if (dbus_message_get_args(sig, NULL, DBUS_TYPE_UINT32, &nid, DBUS_TYPE_INVALID)) {
                    node_id = (uint32_t)nid;
                }
            }
            dbus_message_unref(sig);
            if (node_id != 0) break;
        }
    }

    if (node_id == 0) {
        fprintf(stderr, "[mutter] Timed out waiting for PipeWireStreamAdded\n");
        msg = dbus_message_new_method_call(
            "org.gnome.Mutter.RemoteDesktop", mc->rd_path,
            "org.gnome.Mutter.RemoteDesktop.Session", "Stop");
        if (msg) {
            dbus_message_set_no_reply(msg, TRUE);
            dbus_connection_send(conn, msg, NULL);
            dbus_message_unref(msg);
        }
        close_private_bus(conn);
        return false;
    }

    /* 8. Fetch mapping-id (and logical stream size if advertised) for pointer injection */
    uint32_t param_w = 0, param_h = 0;
    (void)dbus_get_stream_params(conn, mc->stream_path, mc->mapping_id, sizeof(mc->mapping_id),
                                 &param_w, &param_h);
    if (param_w > 0 && param_h > 0) {
        atomic_store(&mc->logical_w, param_w);
        atomic_store(&mc->logical_h, param_h);
    }

    mc->pw_node_id = node_id;
    mc->dbus       = conn;
    return true;
}

tr_mutter_capture_t *tr_mutter_capture_create(const char *display_id, int target_fps,
                                              tr_frame_cb on_frame, tr_cursor_cb on_cursor,
                                              void *userdata) {
    if (!on_frame) return NULL;
    tr_mutter_capture_t *mc = (tr_mutter_capture_t *)calloc(1, sizeof(*mc));
    if (!mc) return NULL;

    if (display_id && display_id[0]) {
        snprintf(mc->display_id, sizeof(mc->display_id), "%s", display_id);
    }
    mc->target_fps = target_fps > 0 ? target_fps : 60;
    mc->on_frame   = on_frame;
    mc->on_cursor  = on_cursor;
    mc->userdata   = userdata;

    pthread_mutex_init(&mc->dbus_mu, NULL);
    pthread_mutex_init(&mc->frame_mu, NULL);
    atomic_init(&mc->started, false);
    atomic_init(&mc->stopping, false);
    atomic_init(&mc->show_cursor, false);
    atomic_init(&mc->dmabuf_disabled, false);
    atomic_init(&mc->logical_w, 1920u);
    atomic_init(&mc->logical_h, 1080u);
    return mc;
}

int tr_mutter_capture_start(tr_mutter_capture_t *mc) {
    if (!mc || atomic_load(&mc->started)) return -1;
    pthread_once(&g_init_once, init_libs_once);

    atomic_store(&mc->stopping, false);

    /* Resolve whether display_id is virtual or a physical connector */
    tr_display_t phys[16];
    int n_phys = query_physical_displays(phys, 16);
    bool match_phys = false;
    int req_w = 1920, req_h = 1080;

    if (mc->display_id[0] && !is_virtual_id(mc->display_id)) {
        for (int i = 0; i < n_phys; ++i) {
            if (strcmp(phys[i].id, mc->display_id) == 0) {
                match_phys = true;
                req_w = phys[i].width;
                req_h = phys[i].height;
                float sc = phys[i].scale > 0.1f ? phys[i].scale : 1.0f;
                atomic_store(&mc->logical_w, (uint32_t)lroundf((float)phys[i].width / sc));
                atomic_store(&mc->logical_h, (uint32_t)lroundf((float)phys[i].height / sc));
                break;
            }
        }
    } else if (!mc->display_id[0] && n_phys > 0) {
        snprintf(mc->display_id, sizeof(mc->display_id), "%s", phys[0].id);
        match_phys = true;
        req_w = phys[0].width;
        req_h = phys[0].height;
        float sc = phys[0].scale > 0.1f ? phys[0].scale : 1.0f;
        atomic_store(&mc->logical_w, (uint32_t)lroundf((float)phys[0].width / sc));
        atomic_store(&mc->logical_h, (uint32_t)lroundf((float)phys[0].height / sc));
    }

    mc->is_virtual = !match_phys;
    if (mc->is_virtual) {
        pthread_mutex_lock(&g_virt_mu);
        req_w = g_virt_w > 0 ? g_virt_w : 1920;
        req_h = g_virt_h > 0 ? g_virt_h : 1080;
        float sc = g_virt_scale > 0.1f ? g_virt_scale : 1.0f;
        pthread_mutex_unlock(&g_virt_mu);
        atomic_store(&mc->logical_w, (uint32_t)lroundf((float)req_w / sc));
        atomic_store(&mc->logical_h, (uint32_t)lroundf((float)req_h / sc));
    }

    if (!mutter_open_dbus_session(mc)) {
        return -1;
    }

    mc->pw_loop = pw_thread_loop_new("tailremote-mutter", NULL);
    if (!mc->pw_loop) {
        goto fail_dbus;
    }

    pw_thread_loop_lock(mc->pw_loop);

    mc->settle_timer = pw_loop_add_timer(pw_thread_loop_get_loop(mc->pw_loop),
                                         on_settle_timer, mc);

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE,     "Video",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE,     "Screen",
        NULL);
    mc->pw_stream = pw_stream_new_simple(
        pw_thread_loop_get_loop(mc->pw_loop),
        "tailremote-screen",
        props,
        &k_pw_stream_events,
        mc);
    if (!mc->pw_stream) {
        pw_thread_loop_unlock(mc->pw_loop);
        goto fail_pw;
    }

    uint8_t pod_buf[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    const struct spa_pod *params[2];
    uint32_t n_params = build_video_format_pods(&b, mc->is_virtual, req_w, req_h, mc->target_fps,
                                                !atomic_load(&mc->dmabuf_disabled), params);

    int rc = pw_stream_connect(
        mc->pw_stream,
        PW_DIRECTION_INPUT,
        mc->pw_node_id,
        PW_STREAM_FLAG_AUTOCONNECT,
        params,
        n_params);
    if (rc < 0) {
        fprintf(stderr, "[mutter] pw_stream_connect(node %u) failed: %d\n", mc->pw_node_id, rc);
        pw_stream_destroy(mc->pw_stream);
        mc->pw_stream = NULL;
        pw_thread_loop_unlock(mc->pw_loop);
        goto fail_pw;
    }

    if (pw_thread_loop_start(mc->pw_loop) < 0) {
        pw_stream_destroy(mc->pw_stream);
        mc->pw_stream = NULL;
        pw_thread_loop_unlock(mc->pw_loop);
        goto fail_pw;
    }
    pw_thread_loop_unlock(mc->pw_loop);

    register_session(mc);
    atomic_store(&mc->started, true);
    return 0;

fail_pw:
    if (mc->settle_timer && mc->pw_loop) {
        pw_loop_destroy_source(pw_thread_loop_get_loop(mc->pw_loop), mc->settle_timer);
        mc->settle_timer = NULL;
    }
    if (mc->pw_loop) {
        pw_thread_loop_destroy(mc->pw_loop);
        mc->pw_loop = NULL;
    }
fail_dbus:
    pthread_mutex_lock(&mc->dbus_mu);
    if (mc->dbus) {
        if (mc->rd_path[0]) {
            DBusMessage *stop_msg = dbus_message_new_method_call(
                "org.gnome.Mutter.RemoteDesktop", mc->rd_path,
                "org.gnome.Mutter.RemoteDesktop.Session", "Stop");
            if (stop_msg) {
                dbus_message_set_no_reply(stop_msg, TRUE);
                dbus_connection_send(mc->dbus, stop_msg, NULL);
                dbus_message_unref(stop_msg);
            }
        }
        close_private_bus(mc->dbus);
        mc->dbus = NULL;
    }
    pthread_mutex_unlock(&mc->dbus_mu);
    return -1;
}

void tr_mutter_capture_stop(tr_mutter_capture_t *mc) {
    if (!mc || !atomic_exchange(&mc->started, false)) return;

    atomic_store(&mc->stopping, true);
    unregister_session(mc);

    if (mc->pw_loop) {
        pw_thread_loop_lock(mc->pw_loop);
        if (mc->settle_timer) {
            pw_loop_destroy_source(pw_thread_loop_get_loop(mc->pw_loop), mc->settle_timer);
            mc->settle_timer = NULL;
        }
        if (mc->pw_stream) {
            pw_stream_destroy(mc->pw_stream);
            mc->pw_stream = NULL;
        }
        pw_thread_loop_unlock(mc->pw_loop);
        pw_thread_loop_stop(mc->pw_loop);
        pw_thread_loop_destroy(mc->pw_loop);
        mc->pw_loop = NULL;
    }

    pthread_mutex_lock(&mc->dbus_mu);
    if (mc->dbus) {
        if (mc->rd_path[0]) {
            DBusMessage *stop_msg = dbus_message_new_method_call(
                "org.gnome.Mutter.RemoteDesktop", mc->rd_path,
                "org.gnome.Mutter.RemoteDesktop.Session", "Stop");
            if (stop_msg) {
                dbus_message_set_no_reply(stop_msg, TRUE);
                dbus_connection_send(mc->dbus, stop_msg, NULL);
                dbus_message_unref(stop_msg);
            }
        }
        close_private_bus(mc->dbus);
        mc->dbus = NULL;
    }
    pthread_mutex_unlock(&mc->dbus_mu);
}

void tr_mutter_capture_set_show_cursor(tr_mutter_capture_t *mc, bool show) {
    if (!mc) return;
    atomic_store(&mc->show_cursor, show);
}

void tr_mutter_capture_disable_dmabuf(tr_mutter_capture_t *mc) {
    if (!mc) return;
    if (!atomic_exchange(&mc->dmabuf_disabled, true) && mc->pw_loop && mc->pw_stream &&
        !atomic_load(&mc->stopping)) {
        int rw = mc->stream_w ? (int)mc->stream_w : 1920;
        int rh = mc->stream_h ? (int)mc->stream_h : 1080;
        resize_req_t req = { .mc = mc, .width = rw, .height = rh, .fps = mc->target_fps };
        pw_loop_invoke(pw_thread_loop_get_loop(mc->pw_loop),
                       invoke_virtual_resize, 1, NULL, 0, false, &req);
    }
}

static int invoke_settle_kick(struct spa_loop *loop, bool async, uint32_t seq,
                              const void *data, size_t size, void *user_data) {
    (void)loop; (void)async; (void)seq; (void)data; (void)size;
    tr_mutter_capture_t *mc = (tr_mutter_capture_t *)user_data;
    if (!mc || atomic_load(&mc->stopping)) return 0;
    pthread_mutex_lock(&mc->frame_mu);
    mc->settle_remaining = TR_MUTTER_SETTLE_STEPS;
    schedule_settle_timer_locked(mc);
    pthread_mutex_unlock(&mc->frame_mu);
    return 0;
}

void tr_mutter_capture_request_settle(tr_mutter_capture_t *mc) {
    if (!mc || !mc->pw_loop || atomic_load(&mc->stopping)) return;
    pw_loop_invoke(pw_thread_loop_get_loop(mc->pw_loop),
                   invoke_settle_kick, 1, NULL, 0, false, mc);
}

void tr_mutter_capture_destroy(tr_mutter_capture_t *mc) {
    if (!mc) return;
    tr_mutter_capture_stop(mc);
    pthread_mutex_lock(&mc->frame_mu);
    free(mc->last_buf);
    mc->last_buf = NULL;
    mc->last_cap = 0;
    pthread_mutex_unlock(&mc->frame_mu);
    pthread_mutex_destroy(&mc->frame_mu);
    pthread_mutex_destroy(&mc->dbus_mu);
    free(mc);
}

/* ---------- Input Injection via Linked Mutter RemoteDesktop Session ---------- */

static tr_mutter_capture_t *find_input_session_locked(const char *display_id) {
    tr_mutter_capture_t *fallback = NULL;
    for (int i = 0; i < TR_MUTTER_MAX_SESSIONS; ++i) {
        tr_mutter_capture_t *mc = g_sessions[i];
        if (!mc || atomic_load(&mc->stopping)) continue;
        if (!fallback) fallback = mc;
        if (display_id && display_id[0]) {
            if (strcmp(mc->display_id, display_id) == 0 ||
                (is_virtual_id(display_id) && mc->is_virtual)) {
                return mc;
            }
        }
    }
    return fallback;
}

void tr_mutter_input_mouse_move(const char *display_id, double norm_x, double norm_y) {
    pthread_mutex_lock(&g_sess_mu);
    tr_mutter_capture_t *mc = find_input_session_locked(display_id);
    if (mc) {
        pthread_mutex_lock(&mc->dbus_mu);
        if (mc->dbus && mc->rd_path[0] && mc->stream_path[0]) {
            uint32_t lw = atomic_load(&mc->logical_w);
            uint32_t lh = atomic_load(&mc->logical_h);
            if (lw == 0) lw = 1920u;
            if (lh == 0) lh = 1080u;
            double px = norm_x * (double)lw;
            double py = norm_y * (double)lh;
            const char *stream = mc->stream_path;

            DBusMessage *msg = dbus_message_new_method_call(
                "org.gnome.Mutter.RemoteDesktop", mc->rd_path,
                "org.gnome.Mutter.RemoteDesktop.Session", "NotifyPointerMotionAbsolute");
            if (msg) {
                dbus_message_append_args(msg,
                                         DBUS_TYPE_STRING, &stream,
                                         DBUS_TYPE_DOUBLE, &px,
                                         DBUS_TYPE_DOUBLE, &py,
                                         DBUS_TYPE_INVALID);
                dbus_message_set_no_reply(msg, TRUE);
                dbus_connection_send(mc->dbus, msg, NULL);
                dbus_connection_flush(mc->dbus);
                dbus_message_unref(msg);
            }
        }
        pthread_mutex_unlock(&mc->dbus_mu);
    }
    pthread_mutex_unlock(&g_sess_mu);
}

void tr_mutter_input_mouse_button(const char *display_id, uint32_t evdev_btn, bool down) {
    pthread_mutex_lock(&g_sess_mu);
    tr_mutter_capture_t *mc = find_input_session_locked(display_id);
    if (mc) {
        pthread_mutex_lock(&mc->dbus_mu);
        if (mc->dbus && mc->rd_path[0]) {
            dbus_int32_t btn = (dbus_int32_t)evdev_btn;
            dbus_bool_t state = down ? TRUE : FALSE;
            DBusMessage *msg = dbus_message_new_method_call(
                "org.gnome.Mutter.RemoteDesktop", mc->rd_path,
                "org.gnome.Mutter.RemoteDesktop.Session", "NotifyPointerButton");
            if (msg) {
                dbus_message_append_args(msg,
                                         DBUS_TYPE_INT32, &btn,
                                         DBUS_TYPE_BOOLEAN, &state,
                                         DBUS_TYPE_INVALID);
                dbus_message_set_no_reply(msg, TRUE);
                dbus_connection_send(mc->dbus, msg, NULL);
                dbus_connection_flush(mc->dbus);
                dbus_message_unref(msg);
            }
        }
        pthread_mutex_unlock(&mc->dbus_mu);
    }
    pthread_mutex_unlock(&g_sess_mu);
}

void tr_mutter_input_mouse_wheel(const char *display_id, double dx, double dy) {
    pthread_mutex_lock(&g_sess_mu);
    tr_mutter_capture_t *mc = find_input_session_locked(display_id);
    if (mc) {
        pthread_mutex_lock(&mc->dbus_mu);
        if (mc->dbus && mc->rd_path[0]) {
            dbus_uint32_t flags = 0; /* continuous axis */
            DBusMessage *msg = dbus_message_new_method_call(
                "org.gnome.Mutter.RemoteDesktop", mc->rd_path,
                "org.gnome.Mutter.RemoteDesktop.Session", "NotifyPointerAxis");
            if (msg) {
                dbus_message_append_args(msg,
                                         DBUS_TYPE_DOUBLE, &dx,
                                         DBUS_TYPE_DOUBLE, &dy,
                                         DBUS_TYPE_UINT32, &flags,
                                         DBUS_TYPE_INVALID);
                dbus_message_set_no_reply(msg, TRUE);
                dbus_connection_send(mc->dbus, msg, NULL);
                dbus_connection_flush(mc->dbus);
                dbus_message_unref(msg);
            }
        }
        pthread_mutex_unlock(&mc->dbus_mu);
    }
    pthread_mutex_unlock(&g_sess_mu);
}

void tr_mutter_input_key(const char *display_id, uint32_t evdev_keycode, bool down) {
    pthread_mutex_lock(&g_sess_mu);
    tr_mutter_capture_t *mc = find_input_session_locked(display_id);
    if (mc) {
        pthread_mutex_lock(&mc->dbus_mu);
        if (mc->dbus && mc->rd_path[0]) {
            dbus_uint32_t kc = (dbus_uint32_t)evdev_keycode;
            dbus_bool_t state = down ? TRUE : FALSE;
            DBusMessage *msg = dbus_message_new_method_call(
                "org.gnome.Mutter.RemoteDesktop", mc->rd_path,
                "org.gnome.Mutter.RemoteDesktop.Session", "NotifyKeyboardKeycode");
            if (msg) {
                dbus_message_append_args(msg,
                                         DBUS_TYPE_UINT32, &kc,
                                         DBUS_TYPE_BOOLEAN, &state,
                                         DBUS_TYPE_INVALID);
                dbus_message_set_no_reply(msg, TRUE);
                dbus_connection_send(mc->dbus, msg, NULL);
                dbus_connection_flush(mc->dbus);
                dbus_message_unref(msg);
            }
        }
        pthread_mutex_unlock(&mc->dbus_mu);
    }
    pthread_mutex_unlock(&g_sess_mu);
}

#endif /* TAILREMOTE_HAS_MUTTER */
