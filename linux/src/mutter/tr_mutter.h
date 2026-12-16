#pragma once

#include "tr_capture.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct tr_mutter_capture tr_mutter_capture_t;

/* Populate XDG_RUNTIME_DIR / DBUS_SESSION_BUS_ADDRESS / WAYLAND_DISPLAY when
 * launched from SSH or a service without graphical session env vars. */
void tr_mutter_ensure_session_env(void);

/* Returns true when running under GNOME/Mutter (and not Hyprland) with
 * org.gnome.Mutter.ScreenCast reachable on the session D-Bus. */
bool tr_mutter_available(void);

/* Enumerate physical Mutter monitors + active virtual TAILREMOTE display. */
int tr_mutter_list_displays(tr_display_t *out, int max_out);

/* Configure (or resize) the Mutter virtual display ("TAILREMOTE"). */
int tr_mutter_ensure_headless(int width, int height, int fps, float scale,
                              char *out_name, size_t out_cap);

/* Remove the virtual display configuration. */
int tr_mutter_remove_headless(const char *name);

/* Capture lifecycle backed by Mutter ScreenCast + PipeWire + linked RemoteDesktop. */
tr_mutter_capture_t *tr_mutter_capture_create(const char *display_id, int target_fps,
                                              tr_frame_cb on_frame, tr_cursor_cb on_cursor,
                                              void *userdata);
int  tr_mutter_capture_start(tr_mutter_capture_t *mc);
void tr_mutter_capture_stop(tr_mutter_capture_t *mc);
void tr_mutter_capture_set_show_cursor(tr_mutter_capture_t *mc, bool show);
void tr_mutter_capture_disable_dmabuf(tr_mutter_capture_t *mc);
void tr_mutter_capture_request_settle(tr_mutter_capture_t *mc);
void tr_mutter_capture_destroy(tr_mutter_capture_t *mc);

/* Input injection routed through the active Mutter RemoteDesktop session. */
void tr_mutter_input_mouse_move(const char *display_id, double norm_x, double norm_y);
void tr_mutter_input_mouse_button(const char *display_id, uint32_t evdev_btn, bool down);
void tr_mutter_input_mouse_wheel(const char *display_id, double dx, double dy);
void tr_mutter_input_key(const char *display_id, uint32_t evdev_keycode, bool down);

#ifdef __cplusplus
}
#endif
