/*
 * Copyright (c) 2024 Brian Tarricone <brian@tarricone.org>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston,
 * MA 02110-1301 USA
 */

#include <X11/X.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/randr.h>
#include <X11/extensions/render.h>
#include <gdk/gdkx.h>
#include <glib/gi18n-lib.h>
#include <libdisplay-info/info.h>
#include <stdlib.h>

#include "xfw-monitor-private.h"
#include "xfw-monitor-x11.h"
#include "xfw-monitor.h"
#include "xfw-screen-x11.h"
#include "xfw-screen.h"
#include "xfw-workarea-x11.h"
#include "xfw-workspace.h"
#include "xfw-x11.h"
#include "xsettings-x11.h"

struct _XfwMonitorManagerX11 {
    XfwScreenX11 *screen;
    int xrandr_event_base;
    XSettingsX11 *xsettings;
    gint scale;
    gboolean refresh_monitors_pending;
    guint workarea_idle_id;
    GArray *reservations;  // One XfwWorkareaX11Strut per visible strut client
    GHashTable *strutless_windows;  // XIDs confirmed to have neither strut property
};

struct _XfwMonitorX11 {
    XfwMonitor parent;
};


G_DEFINE_FINAL_TYPE(XfwMonitorX11, xfw_monitor_x11, XFW_TYPE_MONITOR)


static void
xfw_monitor_x11_class_init(XfwMonitorX11Class *klass) {}

static void
xfw_monitor_x11_init(XfwMonitorX11 *monitor) {}

static int
xrandr_init(Display *dpy, const gchar **error) {
    int evbase, errbase;
    if (!XRRQueryExtension(dpy, &evbase, &errbase)) {
        *error = "extension not found";
        return -1;
    }

    int major, minor;
    if (!XRRQueryVersion(dpy, &major, &minor)) {
        *error = "version query failed";
        return -1;
    }
    if (major != 1 || minor < 5) {
        *error = "version 1.5 or better required";
        return -1;
    }

    return evbase;
}

static inline XfwMonitorSubpixel
xfw_subpixel_from_x11(SubpixelOrder x11_subpixel) {
    switch (x11_subpixel) {
        case SubPixelNone:
            return XFW_MONITOR_SUBPIXEL_NONE;
        case SubPixelHorizontalRGB:
            return XFW_MONITOR_SUBPIXEL_HRGB;
        case SubPixelHorizontalBGR:
            return XFW_MONITOR_SUBPIXEL_HBGR;
        case SubPixelVerticalRGB:
            return XFW_MONITOR_SUBPIXEL_VRGB;
        case SubPixelVerticalBGR:
            return XFW_MONITOR_SUBPIXEL_VBGR;
        default:
            return XFW_MONITOR_SUBPIXEL_UNKNOWN;
    }
}

static inline XfwMonitorTransform
xfw_transform_from_x11(Rotation x11_rotation) {
    switch (x11_rotation) {
        case RR_Rotate_90:
            return XFW_MONITOR_TRANSFORM_90;
        case RR_Rotate_180:
            return XFW_MONITOR_TRANSFORM_180;
        case RR_Rotate_270:
            return XFW_MONITOR_TRANSFORM_270;
        case (RR_Rotate_0 | RR_Reflect_X):
            return XFW_MONITOR_TRANSFORM_FLIPPED;
        case (RR_Rotate_90 | RR_Reflect_X):
            return XFW_MONITOR_TRANSFORM_FLIPPED_90;
        case (RR_Rotate_180 | RR_Reflect_X):
            return XFW_MONITOR_TRANSFORM_FLIPPED_180;
        case (RR_Rotate_270 | RR_Reflect_X):
            return XFW_MONITOR_TRANSFORM_FLIPPED_270;
        case (RR_Rotate_0 | RR_Reflect_Y):
            return XFW_MONITOR_TRANSFORM_FLIPPED_180;
        case (RR_Rotate_90 | RR_Reflect_Y):
            return XFW_MONITOR_TRANSFORM_FLIPPED_270;
        case (RR_Rotate_180 | RR_Reflect_Y):
            return XFW_MONITOR_TRANSFORM_FLIPPED;
        case (RR_Rotate_270 | RR_Reflect_Y):
            return XFW_MONITOR_TRANSFORM_FLIPPED_90;
        default:
            return XFW_MONITOR_TRANSFORM_NORMAL;
    }
}

static gboolean
get_cardinal_prop(GdkDisplay *display, Window xroot, const char *prop_name, gint *value) {
    Display *dpy = gdk_x11_display_get_xdisplay(display);
    Atom actual_type;
    int actual_format;
    gulong nitems = 0;
    gulong bytes_after = 0;
    guchar *prop = NULL;

    gdk_x11_display_error_trap_push(display);
    int ret = XGetWindowProperty(dpy,
                                 xroot,
                                 XInternAtom(dpy, prop_name, False),
                                 0,
                                 sizeof(gint),
                                 False,
                                 XA_CARDINAL,
                                 &actual_type,
                                 &actual_format,
                                 &nitems,
                                 &bytes_after,
                                 &prop);
    if (gdk_x11_display_error_trap_pop(display) != 0
        || ret != Success
        || actual_type != XA_CARDINAL
        || actual_format != 32
        || nitems != 1
        || bytes_after != 0)
    {
        g_clear_pointer(&prop, XFree);
        return FALSE;
    } else {
        *value = ((gulong *)(gpointer)prop)[0];
        XFree(prop);
        return TRUE;
    }
}

/* Bound reads, reject truncated or wrongly typed properties, and trap clients
 * disappearing between the libwnck snapshot and the property request. */
static gulong *
read_cardinals(GdkDisplay *display, Window window, const gchar *name, gulong limit, gulong *length, gboolean *absent) {
    Atom type = None;
    gint format;
    gulong remaining;
    guchar *data = NULL;
    Display *dpy = gdk_x11_display_get_xdisplay(display);
    gdk_x11_display_error_trap_push(display);
    gint status = XGetWindowProperty(dpy, window, XInternAtom(dpy, name, False),
                                     0, limit, False, XA_CARDINAL,
                                     &type, &format, length, &remaining, &data);
    gint error = gdk_x11_display_error_trap_pop(display);
    *absent = error == 0 && status == Success && type == None;
    if (error != 0 || status != Success
        || type != XA_CARDINAL || format != 32 || remaining != 0) {
        g_clear_pointer(&data, XFree);
        *length = 0;
    }
    return (gulong *)(gpointer)data;
}

static void
update_struts(XfwMonitorManagerX11 *manager, gint cur_workspace_num) {
    XfwScreenX11 *screen = manager->screen;
    GdkScreen *gscreen = _xfw_screen_get_gdk_screen(XFW_SCREEN(screen));
    GdkDisplay *display = gdk_screen_get_display(gscreen);
    Screen *xscreen = gdk_x11_screen_get_xscreen(gscreen);
    gint root_width = WidthOfScreen(xscreen), root_height = HeightOfScreen(xscreen);
    XWindowAttributes root_attrs;
    gdk_x11_display_error_trap_push(display);
    Status root_status = XGetWindowAttributes(gdk_x11_display_get_xdisplay(display),
                                              gdk_x11_window_get_xid(gdk_screen_get_root_window(gscreen)), &root_attrs);
    if (gdk_x11_display_error_trap_pop(display) == 0 && root_status != 0) {
        root_width = root_attrs.width;
        root_height = root_attrs.height;
    }
    g_array_set_size(manager->reservations, 0);
    for (GList *l = xfw_screen_get_windows(XFW_SCREEN(screen)); l != NULL; l = l->next) {
        XfwWindow *window = l->data;
        Window xid = xfw_window_x11_get_xid(window);
        if (g_hash_table_contains(manager->strutless_windows, GSIZE_TO_POINTER(xid))) {
            continue;
        }
        XfwWorkareaX11Strut strut = { .xid = xid };
        gulong partial_length, legacy_length = 0;
        gboolean partial_absent, legacy_absent = FALSE;
        gulong *partial = read_cardinals(display, xid, "_NET_WM_STRUT_PARTIAL", 12,
                                         &partial_length, &partial_absent);
        gulong *legacy = NULL;
        /* A rejected or failed PARTIAL read must not broaden into a legacy strut. */
        if (partial_absent) {
            legacy = read_cardinals(display, xid, "_NET_WM_STRUT", 4,
                                    &legacy_length, &legacy_absent);
        }
        /* Failed or malformed reads are not evidence that a property is absent. */
        if (partial_absent && legacy_absent) {
            g_hash_table_add(manager->strutless_windows, GSIZE_TO_POINTER(xid));
        }
        gboolean valid = _xfw_workarea_x11_select_strut(!partial_absent,
                                                        partial, partial_length,
                                                        legacy, legacy_length,
                                                        root_width, root_height, strut.edges);
        g_clear_pointer(&partial, XFree);
        g_clear_pointer(&legacy, XFree);
        if (valid) {
            XfwWorkspace *workspace = xfw_window_get_workspace(window);
            XfwWindowState state = xfw_window_get_state(window);
            XWindowAttributes attrs;
            gdk_x11_display_error_trap_push(display);
            Status status = XGetWindowAttributes(gdk_x11_display_get_xdisplay(display), xid, &attrs);
            gint error = gdk_x11_display_error_trap_pop(display);
            /* Shading can unmap the client while its frame stays visible. */
            gboolean visible = error == 0 && status != 0
                               && (attrs.map_state == IsViewable || (state & XFW_WINDOW_STATE_SHADED));
            if (_xfw_workarea_x11_client_applies(state & XFW_WINDOW_STATE_MINIMIZED,
                                                 state & XFW_WINDOW_STATE_PINNED,
                                                 workspace != NULL ? (gint)xfw_workspace_get_number(workspace) : -1,
                                                 cur_workspace_num, visible, strut.edges)) {
                strut.geometry = *xfw_window_get_geometry(window);
                g_array_append_val(manager->reservations, strut);
            }
        }
    }
}

static void
update_monitor_workarea(XfwMonitorManagerX11 *manager, XfwMonitor *monitor, gint cur_workspace_num, gboolean use_struts) {
    XfwScreenX11 *screen = manager->screen;
    GdkRectangle geometry, logical, result;
    xfw_monitor_get_physical_geometry(monitor, &geometry);
    xfw_monitor_get_logical_geometry(monitor, &logical);

    GArray *workareas = _xfw_screen_x11_get_workareas(screen);
    if (workareas == NULL
        || cur_workspace_num < 0
        || (guint)cur_workspace_num >= workareas->len) {
        g_debug("We're on workspace %d, but only have %u workareas",
                cur_workspace_num,
                workareas != NULL ? workareas->len : 0);
    }

    if (use_struts) {
        const XfwWorkareaX11Strut *reservations = (const XfwWorkareaX11Strut *)(const void *)manager->reservations->data;
        _xfw_workarea_x11_apply(&geometry, reservations, manager->reservations->len, &result);
        _xfw_workarea_x11_to_logical(&geometry, &logical, xfw_monitor_get_scale(monitor), &result);
    } else {
        /* WMs with only global margins cannot supply exact local exclusions. */
        const GdkRectangle *global_workareas =
            workareas != NULL && workareas->len > 0
                ? (const GdkRectangle *)(const void *)workareas->data
                : NULL;
        _xfw_workarea_x11_fallback(&logical,
                                   global_workareas,
                                   workareas != NULL ? workareas->len : 0,
                                   cur_workspace_num, &result);
    }
    _xfw_monitor_set_workarea(monitor, &result);
}

static void
set_monitor_workareas(XfwMonitorManagerX11 *manager, GList *monitors, gint cur_workspace_num) {
    const XfwWorkareaX11Strut *reservations = (const XfwWorkareaX11Strut *)(const void *)manager->reservations->data;
    gboolean use_struts = FALSE;

    /* Use direct mode screen-wide only if a reservation affects a monitor.
     * Otherwise fall back to the WM's desktop-wide workarea. Do not mix the
     * two sources: the global rectangle cannot identify a margin's monitor.
     * Additional WM margins not represented by struts may be lost. */
    if (manager->reservations->len > 0) {
        for (GList *l = monitors; l != NULL; l = l->next) {
            GdkRectangle geometry, result;
            xfw_monitor_get_physical_geometry(l->data, &geometry);
            if (_xfw_workarea_x11_apply(&geometry, reservations, manager->reservations->len, &result)) {
                use_struts = TRUE;
                break;
            }
        }
    }

    for (GList *l = monitors; l != NULL; l = l->next) {
        update_monitor_workarea(manager, l->data, cur_workspace_num, use_struts);
    }
}

static void
update_global_workareas(XfwMonitorManagerX11 *manager) {
    GdkScreen *gdkscreen = _xfw_screen_get_gdk_screen(XFW_SCREEN(manager->screen));
    GdkWindow *root = gdk_screen_get_root_window(gdkscreen);
    Window xroot = gdk_x11_window_get_xid(root);

    GdkDisplay *display = gdk_screen_get_display(gdkscreen);
    Display *dpy = gdk_x11_display_get_xdisplay(display);

    gint workspace_count = 1;
    if (!get_cardinal_prop(display, xroot, "_NET_NUMBER_OF_DESKTOPS", &workspace_count)) {
        g_message("Failed to fetch _NET_NUMBER_OF_DESKTOPS; assuming 1");
    }

    Atom actual_type;
    int actual_format;
    gulong nitems = 0;
    gulong bytes_after = 0;
    guchar *prop = NULL;

    GArray *workareas;

    gdk_x11_display_error_trap_push(display);
    int ret = XGetWindowProperty(dpy,
                                 xroot,
                                 XInternAtom(dpy, "_NET_WORKAREA", False),
                                 0,
                                 sizeof(unsigned int) * 4 * workspace_count,
                                 False,
                                 XA_CARDINAL,
                                 &actual_type,
                                 &actual_format,
                                 &nitems,
                                 &bytes_after,
                                 &prop);
    if (gdk_x11_display_error_trap_pop(display) != 0
        || ret != Success
        || actual_type != XA_CARDINAL
        || actual_format != 32
        || nitems < 4
        || nitems % 4 != 0)
    {
        g_message("Failed to get _NET_WORKAREA; using full screen dimensions");
        Screen *xscreen = gdk_x11_screen_get_xscreen(gdkscreen);
        GdkRectangle screen_geom = {
            .x = 0,
            .y = 0,
            .width = WidthOfScreen(xscreen),
            .height = HeightOfScreen(xscreen),
        };
        workareas = g_array_sized_new(FALSE, TRUE, sizeof(GdkRectangle), workspace_count);
        for (gint i = 0; i < workspace_count; ++i) {
            g_array_append_val(workareas, screen_geom);
        }
    } else {
        gint nworkareas = nitems / 4;
        long *workareas_raw = (long *)(gpointer)prop;

        if (nworkareas < workspace_count) {
            g_message("We got %d as the workspace count, but there are only %d workareas returned",
                      workspace_count,
                      nworkareas);
        }

        workareas = g_array_sized_new(FALSE, TRUE, sizeof(GdkRectangle), nworkareas);
        for (gint i = 0; i < nworkareas; ++i) {
            GdkRectangle workarea = {
                .x = workareas_raw[i * 4] / manager->scale,
                .y = workareas_raw[i * 4 + 1] / manager->scale,
                .width = workareas_raw[i * 4 + 2] / manager->scale,
                .height = workareas_raw[i * 4 + 3] / manager->scale,
            };
            g_array_append_val(workareas, workarea);
        }
    }
    g_clear_pointer(&prop, XFree);

    _xfw_screen_x11_set_workareas(manager->screen, workareas);
}

/* Calculate a complete snapshot before the caller publishes monitor changes. */
static void
update_monitor_workareas(XfwMonitorManagerX11 *manager, GList *monitors) {
    GdkScreen *gscreen = _xfw_screen_get_gdk_screen(XFW_SCREEN(manager->screen));
    GdkDisplay *display = gdk_screen_get_display(gscreen);
    Window root = gdk_x11_window_get_xid(gdk_screen_get_root_window(gscreen));

    update_global_workareas(manager);
    gint cur_workspace_num = 0;
    if (!get_cardinal_prop(display, root, "_NET_CURRENT_DESKTOP", &cur_workspace_num)) {
        g_message("Failed to fetch _NET_CURRENT_DESKTOP; assuming 0");
    }

    update_struts(manager, cur_workspace_num);
    set_monitor_workareas(manager, monitors, cur_workspace_num);
}

static void refresh_monitors(XfwMonitorManagerX11 *manager);

static gboolean
update_workareas_idled(gpointer data) {
    XfwMonitorManagerX11 *manager = data;
    gboolean refresh_layout = manager->refresh_monitors_pending;
    manager->workarea_idle_id = 0;
    manager->refresh_monitors_pending = FALSE;

    if (refresh_layout) {
        refresh_monitors(manager);
    } else {
        GList *monitors = xfw_screen_get_monitors(XFW_SCREEN(manager->screen));
        update_monitor_workareas(manager, monitors);
        for (GList *l = monitors; l != NULL; l = l->next) {
            _xfw_monitor_notify_pending_changes(XFW_MONITOR(l->data));
        }
    }
    return G_SOURCE_REMOVE;
}

void
_xfw_monitor_manager_x11_queue_workareas(XfwMonitorManagerX11 *manager) {
    if (manager != NULL && manager->workarea_idle_id == 0) {
        /* Coalesce updates at default idle priority so layout changes can make progress. */
        manager->workarea_idle_id = g_idle_add(update_workareas_idled, manager);
    }
}

static void
window_workarea_notify(GObject *window, GParamSpec *pspec, XfwMonitorManagerX11 *manager) {
    Window xid = xfw_window_x11_get_xid(XFW_WINDOW(window));
    if (!g_hash_table_contains(manager->strutless_windows, GSIZE_TO_POINTER(xid))) {
        _xfw_monitor_manager_x11_queue_workareas(manager);
    }
}

static void
window_workarea_state_changed(XfwWindow *window, XfwWindowState changed_mask, XfwWindowState new_state, XfwMonitorManagerX11 *manager) {
    Window xid = xfw_window_x11_get_xid(window);
    if ((changed_mask & (XFW_WINDOW_STATE_MINIMIZED | XFW_WINDOW_STATE_PINNED | XFW_WINDOW_STATE_SHADED))
        && !g_hash_table_contains(manager->strutless_windows, GSIZE_TO_POINTER(xid))) {
        _xfw_monitor_manager_x11_queue_workareas(manager);
    }
}

static void
window_workarea_monitors_changed(GObject *window, GParamSpec *pspec, XfwMonitorManagerX11 *manager) {
    Window xid = xfw_window_x11_get_xid(XFW_WINDOW(window));
    const XfwWorkareaX11Strut *reservations = (const XfwWorkareaX11Strut *)(const void *)manager->reservations->data;
    for (guint i = 0; i < manager->reservations->len; ++i) {
        if (reservations[i].xid == xid) {
            /* A layout change alone can change membership without moving the client. */
            if (!gdk_rectangle_equal(&reservations[i].geometry, xfw_window_get_geometry(XFW_WINDOW(window)))) {
                _xfw_monitor_manager_x11_queue_workareas(manager);
            }
            break;
        }
    }
}

static void
connect_workarea_window(XfwWindow *window, XfwMonitorManagerX11 *manager) {
    g_signal_connect(window, "state-changed", G_CALLBACK(window_workarea_state_changed), manager);
    g_signal_connect(window, "notify::workspace", G_CALLBACK(window_workarea_notify), manager);
    g_signal_connect(window, "notify::monitors", G_CALLBACK(window_workarea_monitors_changed), manager);
}

static void
workarea_window_opened(XfwScreen *screen, XfwWindow *window, XfwMonitorManagerX11 *manager) {
    g_hash_table_remove(manager->strutless_windows, GSIZE_TO_POINTER(xfw_window_x11_get_xid(window)));
    connect_workarea_window(window, manager);
    _xfw_monitor_manager_x11_queue_workareas(manager);
}

static void
workarea_window_closed(XfwScreen *screen, XfwWindow *window, XfwMonitorManagerX11 *manager) {
    g_signal_handlers_disconnect_by_data(window, manager);
    if (!g_hash_table_remove(manager->strutless_windows, GSIZE_TO_POINTER(xfw_window_x11_get_xid(window)))) {
        _xfw_monitor_manager_x11_queue_workareas(manager);
    }
}

static void
workarea_window_manager_changed(XfwScreen *screen, XfwMonitorManagerX11 *manager) {
    g_hash_table_remove_all(manager->strutless_windows);
    _xfw_monitor_manager_x11_queue_workareas(manager);
}

static XfwMonitor *
steal_monitor_by_connector(GList **monitors, const char *connector) {
    for (GList *l = *monitors; l != NULL; l = l->next) {
        XfwMonitor *monitor = XFW_MONITOR(l->data);
        if (g_strcmp0(connector, xfw_monitor_get_connector(monitor)) == 0) {
            *monitors = g_list_delete_link(*monitors, l);
            return monitor;
        }
    }
    return NULL;
}

static XfwMonitor *
create_fallback_monitor(Display *dpy) {
    XfwMonitor *monitor = g_object_new(XFW_TYPE_MONITOR_X11, NULL);

    _xfw_monitor_set_connector(monitor, "default");
    _xfw_monitor_set_scale(monitor, 1);
    _xfw_monitor_set_fractional_scale(monitor, 1.0);
    _xfw_monitor_set_physical_size(monitor, DisplayWidthMM(dpy, 0), DisplayHeightMM(dpy, 0));

    GdkRectangle geometry = {
        .x = 0,
        .y = 0,
        .width = DisplayWidth(dpy, 0),
        .height = DisplayHeight(dpy, 0),
    };
    _xfw_monitor_set_physical_geometry(monitor, &geometry);
    _xfw_monitor_set_logical_geometry(monitor, &geometry);

    _xfw_monitor_set_make(monitor, _("Unknown"));
    _xfw_monitor_set_model(monitor, _("Unknown"));

    const char *make = xfw_monitor_get_make(monitor);
    const char *model = xfw_monitor_get_model(monitor);
    const char *serial = xfw_monitor_get_serial(monitor);
    const char *connector = xfw_monitor_get_connector(monitor);

    gchar *identifier = _xfw_monitor_build_identifier(make, model, serial, connector);
    _xfw_monitor_set_identifier(monitor, identifier);
    g_free(identifier);

    _xfw_monitor_set_description(monitor, _("Default Monitor"));

    return monitor;
}

static GList *
enumerate_monitors(XfwMonitorManagerX11 *manager, GList **new_monitors, GList **previous_monitors) {
    GdkScreen *gscreen = _xfw_screen_get_gdk_screen(XFW_SCREEN(manager->screen));
    GdkDisplay *display = gdk_screen_get_display(gscreen);
    Display *dpy = gdk_x11_display_get_xdisplay(display);
    Window root = XDefaultRootWindow(dpy);

    XRRScreenResources *resources = XRRGetScreenResourcesCurrent(dpy, root);
    if (resources == NULL) {
        g_message("XRRGetScreenResourcesCurrent() failed");
        return NULL;
    }

    int nmonitors = 0;
    XRRMonitorInfo *rrmonitors = XRRGetMonitors(dpy, root, True, &nmonitors);

    GList *monitors = NULL;
    XfwMonitor *primary_monitor = NULL;

    for (int i = 0; i < nmonitors; ++i) {
        RROutput output = rrmonitors[i].outputs[0];

        gdk_x11_display_error_trap_push(display);
        XRROutputInfo *oinfo = XRRGetOutputInfo(dpy, resources, output);
        if (gdk_x11_display_error_trap_pop(display) != 0
            || oinfo == NULL
            || oinfo->connection == RR_Disconnected
            || oinfo->crtc == None)
        {
            if (oinfo != NULL) {
                XRRFreeOutputInfo(oinfo);
            }
            continue;
        }

        gdk_x11_display_error_trap_push(display);
        XRRCrtcInfo *crtc = XRRGetCrtcInfo(dpy, resources, oinfo->crtc);
        if (gdk_x11_display_error_trap_pop(display) != 0 || crtc == NULL) {
            XRRFreeOutputInfo(oinfo);
            continue;
        }

        gchar *connector = g_strdup(gdk_x11_get_xatom_name_for_display(display, rrmonitors[i].name));
        XfwMonitor *monitor = steal_monitor_by_connector(previous_monitors, connector);
        if (monitor == NULL) {
            monitor = g_object_new(XFW_TYPE_MONITOR_X11, NULL);
            *new_monitors = g_list_append(*new_monitors, monitor);
            _xfw_monitor_set_connector(monitor, connector);
        }

        _xfw_monitor_set_scale(monitor, manager->scale);
        _xfw_monitor_set_fractional_scale(monitor, manager->scale);
        _xfw_monitor_set_physical_size(monitor, oinfo->mm_width, oinfo->mm_height);
        _xfw_monitor_set_subpixel(monitor, xfw_subpixel_from_x11(oinfo->subpixel_order));
        _xfw_monitor_set_transform(monitor, xfw_transform_from_x11(crtc->rotation));

        for (gint j = 0; j < resources->nmode; ++j) {
            XRRModeInfo *mode = &resources->modes[j];
            if (mode->id == crtc->mode) {
                if (mode->hTotal > 0 && mode->vTotal > 0) {
                    _xfw_monitor_set_refresh(monitor, (mode->dotClock * 1000) / (mode->hTotal * mode->vTotal));
                    break;
                }
            }
        }

        GdkRectangle geometry = {
            .x = rrmonitors[i].x,
            .y = rrmonitors[i].y,
            .width = rrmonitors[i].width,
            .height = rrmonitors[i].height,
        };
        _xfw_monitor_set_physical_geometry(monitor, &geometry);

        geometry.x /= manager->scale;
        geometry.y /= manager->scale;
        geometry.width /= manager->scale;
        geometry.height /= manager->scale;
        _xfw_monitor_set_logical_geometry(monitor, &geometry);

        XRRFreeCrtcInfo(crtc);

        Atom edid_atom = XInternAtom(dpy, RR_PROPERTY_RANDR_EDID, False);

        gdk_x11_display_error_trap_push(display);

        Atom actual_type = None;
        int actual_format = 0;
        unsigned long nbytes = 0;
        unsigned long bytes_left = 0;
        unsigned char *edid_data = NULL;

        XRRGetOutputProperty(dpy,
                             output,
                             edid_atom,
                             0,
                             256,
                             False,
                             False,
                             AnyPropertyType,
                             &actual_type,
                             &actual_format,
                             &nbytes,
                             &bytes_left,
                             &edid_data);

        if (gdk_x11_display_error_trap_pop(display) == 0 && edid_data != NULL && nbytes > 0) {
            struct di_info *edid_info = di_info_parse_edid(edid_data, nbytes);
            if (edid_info != NULL) {
                char *make = di_info_get_make(edid_info);
                if (make != NULL) {
                    _xfw_monitor_set_make(monitor, make);
                }
                free(make);

                char *model = di_info_get_model(edid_info);
                if (model != NULL) {
                    _xfw_monitor_set_model(monitor, model);
                }
                free(model);

                char *serial = di_info_get_serial(edid_info);
                if (serial != NULL) {
                    _xfw_monitor_set_serial(monitor, serial);
                }
                free(serial);

                di_info_destroy(edid_info);
            }

            _xfw_monitor_set_edid(monitor, edid_data, nbytes);
        }
        if (edid_data != NULL) {
            XFree(edid_data);
        }

        const char *make = xfw_monitor_get_make(monitor);
        const char *model = xfw_monitor_get_model(monitor);
        const char *serial = xfw_monitor_get_serial(monitor);

        gchar *identifier = _xfw_monitor_build_identifier(make, model, serial, connector);
        _xfw_monitor_set_identifier(monitor, identifier);
        g_free(identifier);

        char *description;
        if (make != NULL && model != NULL && serial != NULL) {
            description = g_strdup_printf("%s %s %s (%s)", make, model, serial, connector);
        } else if (make != NULL && model != NULL) {
            description = g_strdup_printf("%s %s (%s)", make, model, connector);
        } else if (make != NULL) {
            description = g_strdup_printf("%s (%s)", make, connector);
        } else {
            description = g_strdup(connector);
        }
        _xfw_monitor_set_description(monitor, description);
        g_free(description);

        _xfw_monitor_set_is_primary(monitor, !!rrmonitors[i].primary);
        if (rrmonitors[i].primary) {
            primary_monitor = monitor;
        }

        monitors = g_list_prepend(monitors, monitor);

        g_free(connector);
        XRRFreeOutputInfo(oinfo);
    }
    monitors = g_list_reverse(monitors);

    XRRFreeScreenResources(resources);
    if (rrmonitors != NULL) {
        XRRFreeMonitors(rrmonitors);
    }

    if (monitors == NULL) {
        monitors = g_list_append(monitors, create_fallback_monitor(dpy));
    }

    if (primary_monitor == NULL) {
        primary_monitor = _xfw_monitor_guess_primary_monitor(monitors);
        if (primary_monitor != NULL) {
            _xfw_monitor_set_is_primary(primary_monitor, TRUE);
        }
    }

    update_monitor_workareas(manager, monitors);
    return monitors;
}

static void
refresh_monitors(XfwMonitorManagerX11 *manager) {
    GList *new_monitors = NULL;
    GList *previous_monitors = _xfw_screen_steal_monitors(XFW_SCREEN(manager->screen));
    GList *monitors = enumerate_monitors(manager, &new_monitors, &previous_monitors);

    _xfw_screen_set_monitors(XFW_SCREEN(manager->screen), monitors, new_monitors, previous_monitors);

    g_list_free(new_monitors);
    g_list_free_full(previous_monitors, g_object_unref);
}

static void
queue_monitor_refresh(XfwMonitorManagerX11 *manager) {
    manager->refresh_monitors_pending = TRUE;
    _xfw_monitor_manager_x11_queue_workareas(manager);
}

static GdkFilterReturn
rootwin_event_filter(GdkXEvent *gxevent, GdkEvent *event, gpointer data) {
    XfwMonitorManagerX11 *manager = data;
    XEvent *xevent = (XEvent *)gxevent;
    GdkScreen *gscreen = _xfw_screen_get_gdk_screen(XFW_SCREEN(manager->screen));
    Window root = gdk_x11_window_get_xid(gdk_screen_get_root_window(gscreen));

    if (manager->xrandr_event_base != -1
        && (xevent->type - manager->xrandr_event_base == RRScreenChangeNotify
            || xevent->type - manager->xrandr_event_base == RRNotify))
    {
        queue_monitor_refresh(manager);
    } else if (xevent->type == ConfigureNotify && xevent->xconfigure.window == root) {
        _xfw_monitor_manager_x11_queue_workareas(manager);
    } else if (xevent->type == PropertyNotify
               && xevent->xproperty.window == root
               && (xevent->xproperty.atom == XInternAtom(xevent->xproperty.display, "_NET_WORKAREA", False)
                   || xevent->xproperty.atom == XInternAtom(xevent->xproperty.display, "_NET_CURRENT_DESKTOP", False)
                   || xevent->xproperty.atom == XInternAtom(xevent->xproperty.display, "_NET_NUMBER_OF_DESKTOPS", False))) {
        _xfw_monitor_manager_x11_queue_workareas(manager);
    }

    return GDK_FILTER_CONTINUE;
}

static GdkFilterReturn
strut_event_filter(GdkXEvent *gxevent, GdkEvent *event, gpointer data) {
    XfwMonitorManagerX11 *manager = data;
    XEvent *xevent = gxevent;
    GdkScreen *gscreen = _xfw_screen_get_gdk_screen(XFW_SCREEN(manager->screen));
    Display *dpy = gdk_x11_display_get_xdisplay(gdk_screen_get_display(gscreen));
    if (xevent->xany.display != dpy) {
        return GDK_FILTER_CONTINUE;
    }

    Window xid;
    switch (xevent->type) {
        case PropertyNotify:
            if (xevent->xproperty.atom != XInternAtom(dpy, "_NET_WM_STRUT_PARTIAL", False)
                && xevent->xproperty.atom != XInternAtom(dpy, "_NET_WM_STRUT", False)) {
                return GDK_FILTER_CONTINUE;
            }
            xid = xevent->xproperty.window;
            /* Invalidate on both property replacement and deletion. */
            g_hash_table_remove(manager->strutless_windows, GSIZE_TO_POINTER(xid));
            break;
        case MapNotify:
            xid = xevent->xmap.window;
            break;
        case UnmapNotify:
            xid = xevent->xunmap.window;
            break;
        case DestroyNotify:
            xid = xevent->xdestroywindow.window;
            break;
        default:
            return GDK_FILTER_CONTINUE;
    }

    if (!g_hash_table_contains(manager->strutless_windows, GSIZE_TO_POINTER(xid))) {
        for (GList *l = xfw_screen_get_windows(XFW_SCREEN(manager->screen)); l != NULL; l = l->next) {
            if (xfw_window_x11_get_xid(l->data) == xid) {
                _xfw_monitor_manager_x11_queue_workareas(manager);
                break;
            }
        }
    }
    return GDK_FILTER_CONTINUE;
}

static void
scale_factor_changed(gint scale, gpointer data) {
    XfwMonitorManagerX11 *manager = data;
    if (scale != manager->scale) {
        manager->scale = scale;
        if (manager->xrandr_event_base != -1) {
            queue_monitor_refresh(manager);
        } else {
            GList *monitors = _xfw_screen_steal_monitors(XFW_SCREEN(manager->screen));

            for (GList *l = monitors; l != NULL; l = l->next) {
                XfwMonitor *monitor = XFW_MONITOR(l->data);
                _xfw_monitor_set_scale(monitor, manager->scale);
                _xfw_monitor_set_fractional_scale(monitor, manager->scale);

                GdkRectangle geom;
                xfw_monitor_get_physical_geometry(monitor, &geom);
                geom.x /= manager->scale;
                geom.y /= manager->scale;
                geom.width /= manager->scale;
                geom.height /= manager->scale;
                _xfw_monitor_set_logical_geometry(monitor, &geom);
            }

            update_monitor_workareas(manager, monitors);
            _xfw_screen_set_monitors(XFW_SCREEN(manager->screen), monitors, NULL, NULL);
        }
    }
}

static gboolean
parse_gdk_scale_env(gint *scale) {
    const gchar *gdk_scale_str = g_getenv("GDK_SCALE");
    char *endptr = NULL;
    errno = 0;
    gint gdk_scale = gdk_scale_str != NULL ? strtol(gdk_scale_str, &endptr, 10) : 0;
    if (gdk_scale > 0 && endptr != NULL && *endptr == '\0' && errno == 0) {
        *scale = gdk_scale;
        return TRUE;
    } else {
        return FALSE;
    }
}

XfwMonitorManagerX11 *
_xfw_monitor_manager_x11_new(XfwScreenX11 *xscreen) {
    XfwMonitorManagerX11 *manager = g_new0(XfwMonitorManagerX11, 1);
    manager->screen = xscreen;
    manager->reservations = g_array_new(FALSE, FALSE, sizeof(XfwWorkareaX11Strut));
    manager->strutless_windows = g_hash_table_new(g_direct_hash, g_direct_equal);
    manager->scale = 1;

    XfwScreen *screen = XFW_SCREEN(xscreen);
    GdkScreen *gscreen = _xfw_screen_get_gdk_screen(screen);

    if (!parse_gdk_scale_env(&manager->scale)) {
        manager->xsettings = _xsettings_x11_new(gscreen, scale_factor_changed, manager);
        manager->scale = _xsettings_x11_get_scale(manager->xsettings);
    }

    GdkDisplay *display = gdk_screen_get_display(gscreen);
    Display *dpy = gdk_x11_display_get_xdisplay(gdk_screen_get_display(gscreen));
    GdkWindow *rootwin = gdk_screen_get_root_window(gscreen);
    Window xrootwin = gdk_x11_window_get_xid(rootwin);

    const gchar *error = NULL;
    manager->xrandr_event_base = xrandr_init(dpy, &error);
    if (manager->xrandr_event_base == -1) {
        g_message("XRandR initialization error: %s", error);
        g_message("Will advertise only a single monitor");

        const gchar *connector = "X11-1";

        XfwMonitor *monitor = g_object_new(XFW_TYPE_MONITOR_X11, NULL);
        _xfw_monitor_set_connector(monitor, connector);
        _xfw_monitor_set_description(monitor, "X11 Monitor (X11-1)");
        _xfw_monitor_set_refresh(monitor, 60000);

        Screen *x11screen = gdk_x11_screen_get_xscreen(gscreen);
        GdkRectangle geom = {
            .x = 0,
            .y = 0,
            .width = WidthOfScreen(x11screen),
            .height = HeightOfScreen(x11screen),
        };
        _xfw_monitor_set_physical_geometry(monitor, &geom);

        _xfw_monitor_set_scale(monitor, manager->scale);
        _xfw_monitor_set_fractional_scale(monitor, manager->scale);
        geom.width /= manager->scale;
        geom.height /= manager->scale;
        _xfw_monitor_set_logical_geometry(monitor, &geom);

        GChecksum *identifier_cksum = g_checksum_new(G_CHECKSUM_SHA1);
        g_checksum_update(identifier_cksum, (guchar *)connector, strlen(connector));
        _xfw_monitor_set_identifier(monitor, g_checksum_get_string(identifier_cksum));
        g_checksum_free(identifier_cksum);

        _xfw_monitor_set_is_primary(monitor, TRUE);

        GList *monitors = g_list_append(NULL, monitor);
        update_monitor_workareas(manager, monitors);
        _xfw_screen_set_monitors(screen, monitors, monitors, NULL);
    } else {
        gdk_x11_register_standard_event_type(display, manager->xrandr_event_base, RRNumberEvents);

        gdk_x11_display_error_trap_push(display);
        XRRSelectInput(dpy,
                       xrootwin,
                       RRScreenChangeNotifyMask | RRCrtcChangeNotifyMask | RROutputPropertyNotifyMask);
        gdk_x11_display_error_trap_pop_ignored(display);

        refresh_monitors(manager);
    }

    gdk_x11_display_error_trap_push(display);
    XWindowAttributes winattrs;
    XGetWindowAttributes(dpy, xrootwin, &winattrs);
    XSelectInput(dpy, xrootwin, winattrs.your_event_mask | PropertyChangeMask | StructureNotifyMask);
    gdk_x11_display_error_trap_pop_ignored(display);
    gdk_window_add_filter(rootwin, rootwin_event_filter, manager);
    gdk_window_add_filter(NULL, strut_event_filter, manager);
    g_signal_connect(screen, "window-opened", G_CALLBACK(workarea_window_opened), manager);
    g_signal_connect(screen, "window-closed", G_CALLBACK(workarea_window_closed), manager);
    g_signal_connect(screen, "window-manager-changed", G_CALLBACK(workarea_window_manager_changed), manager);
    for (GList *l = xfw_screen_get_windows(screen); l != NULL; l = l->next) {
        connect_workarea_window(l->data, manager);
    }

    return manager;
}

void
_xfw_monitor_manager_x11_destroy(XfwMonitorManagerX11 *manager) {
    if (manager->workarea_idle_id != 0) {
        g_source_remove(manager->workarea_idle_id);
    }
    g_signal_handlers_disconnect_by_data(manager->screen, manager);
    for (GList *l = xfw_screen_get_windows(XFW_SCREEN(manager->screen)); l != NULL; l = l->next) {
        g_signal_handlers_disconnect_by_data(l->data, manager);
    }
    gdk_window_remove_filter(NULL, strut_event_filter, manager);

    if (manager->xsettings != NULL) {
        _xsettings_x11_destroy(manager->xsettings);
    }

    GdkScreen *gscreen = _xfw_screen_get_gdk_screen(XFW_SCREEN(manager->screen));
    GdkWindow *rootwin = gdk_screen_get_root_window(gscreen);
    gdk_window_remove_filter(rootwin, rootwin_event_filter, manager);

    g_hash_table_destroy(manager->strutless_windows);
    g_array_free(manager->reservations, TRUE);
    g_free(manager);
}
