/* Exercise real X11 property events on two adjacent, unscaled monitors.
 * This is a GUI test: it creates temporary windows and reserves screen edges.
 */
#include <gtk/gtk.h>
#include <gdk/gdkx.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include "libxfce4windowing/libxfce4windowing.h"
#include "libxfce4windowing/xfw-x11.h"

static void
pump_events(void) {
    for (guint i = 0; i < 32 && g_main_context_iteration(NULL, FALSE); ++i) {
    }
    g_usleep(10000);
}

static XfwWindow *
find_window(XfwScreen *screen, Window xid) {
    for (GList *l = xfw_screen_get_windows(screen); l != NULL; l = l->next) {
        if (xfw_window_x11_get_xid(l->data) == xid) {
            return l->data;
        }
    }
    return NULL;
}

static gboolean
on_monitor(XfwScreen *screen, Window xid, XfwMonitor *monitor) {
    XfwWindow *window = find_window(screen, xid);
    if (window == NULL) {
        return FALSE;
    }
    GList *monitors = xfw_window_get_monitors(window);
    return monitors != NULL && monitors->data == monitor && monitors->next == NULL;
}

static Window
create_window(Display *display, const GdkRectangle *area) {
    int x = area->x + area->width / 3;
    int y = area->y + area->height / 3;
    Window xid = XCreateSimpleWindow(display, DefaultRootWindow(display),
                                     x, y, 160, 80, 0, 0, WhitePixel(display, DefaultScreen(display)));
    XSizeHints size = { .flags = USPosition | USSize, .x = x, .y = y, .width = 160, .height = 80 };
    XWMHints wm = { .flags = InputHint, .input = False };
    XSetWMNormalHints(display, xid, &size);
    XSetWMHints(display, xid, &wm);
    XStoreName(display, xid, "X11 workarea test");
    XMapWindow(display, xid);
    return xid;
}

static void
set_top_strut(Display *display, Window xid, Atom property, const GdkRectangle *area, unsigned long depth, int count) {
    unsigned long values[12] = { 0, 0, depth, 0, 0, 0, 0, 0, area->x, area->x + area->width - 1, 0, 0 };
    XChangeProperty(display, xid, property, XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)values, count);
}

static gboolean
check_areas(XfwMonitor **monitors, const GdkRectangle *baseline, int left_top, int right_top, const char *stage) {
    GdkRectangle expected[2] = { baseline[0], baseline[1] };
    expected[0].y += left_top;
    expected[0].height -= left_top;
    expected[1].y += right_top;
    expected[1].height -= right_top;
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    GdkRectangle actual[2];
    gint64 matched_since = 0;
    do {
        pump_events();
        for (guint i = 0; i < 2; ++i) {
            xfw_monitor_get_workarea(monitors[i], &actual[i]);
        }
        if (gdk_rectangle_equal(&actual[0], &expected[0]) && gdk_rectangle_equal(&actual[1], &expected[1])) {
            if (matched_since == 0) {
                matched_since = g_get_monotonic_time();
            } else if (g_get_monotonic_time() - matched_since >= 100 * G_TIME_SPAN_MILLISECOND) {
                g_print("PASS: %s\n", stage);
                return TRUE;
            }
        } else {
            matched_since = 0;
        }
    } while (g_get_monotonic_time() < deadline);
    for (guint i = 0; i < 2; ++i) {
        g_printerr("%s: monitor %u: %d,%d %dx%d (expected %d,%d %dx%d)\n", stage, i,
                   actual[i].x, actual[i].y, actual[i].width, actual[i].height,
                   expected[i].x, expected[i].y, expected[i].width, expected[i].height);
    }
    return FALSE;
}

int
main(int argc, char **argv) {
    if (!gtk_init_check(&argc, &argv) || !GDK_IS_X11_DISPLAY(gdk_display_get_default())) {
        g_print("SKIP: requires an X11 desktop\n");
        return 77;
    }
    XfwScreen *screen = xfw_screen_get_default();
    GList *list = xfw_screen_get_monitors(screen);
    XfwMonitor *monitors[2];
    GdkRectangle geometry[2], baseline[2];
    Display *display = NULL;
    Window anchor = None, fixture = None;
    int result = 77;
    const char *skip_reason = "requires two adjacent equal-height scale-1 monitors, no top or side reservations, and a full right workarea";

    if (g_list_length(list) != 2) {
        goto cleanup;
    }
    monitors[0] = list->data;
    monitors[1] = list->next->data;
    for (guint i = 0; i < 2; ++i) {
        xfw_monitor_get_physical_geometry(monitors[i], &geometry[i]);
    }
    if (geometry[0].x > geometry[1].x) {
        XfwMonitor *tmp = monitors[0];
        monitors[0] = monitors[1];
        monitors[1] = tmp;
    }
    for (guint i = 0; i < 2; ++i) {
        xfw_monitor_get_physical_geometry(monitors[i], &geometry[i]);
        xfw_monitor_get_workarea(monitors[i], &baseline[i]);
        if (xfw_monitor_get_scale(monitors[i]) != 1 || geometry[i].y != 0 || geometry[i].width < 640 ||
            baseline[i].x != geometry[i].x || baseline[i].y != 0 || baseline[i].width != geometry[i].width ||
            baseline[i].height < 480 || baseline[i].height > geometry[i].height) {
            goto cleanup;
        }
    }
    if (geometry[0].x != 0 || geometry[1].x != geometry[0].width ||
        geometry[0].height != geometry[1].height || !gdk_rectangle_equal(&geometry[1], &baseline[1])) {
        goto cleanup;
    }
    /* Keep monitor objects alive even if the desktop changes during the test. */
    g_object_ref(monitors[0]);
    g_object_ref(monitors[1]);
    display = XOpenDisplay(gdk_display_get_name(gdk_display_get_default()));
    if (display == NULL) {
        skip_reason = "could not open independent X11 connection";
        goto release_monitors;
    }
    result = 1;
    anchor = create_window(display, &geometry[0]);
    fixture = create_window(display, &geometry[1]);
    XSync(display, False);
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while ((!on_monitor(screen, anchor, monitors[0]) || !on_monitor(screen, fixture, monitors[1])) &&
           g_get_monotonic_time() < deadline) {
        pump_events();
    }
    if (!on_monitor(screen, anchor, monitors[0]) || !on_monitor(screen, fixture, monitors[1])) {
        g_printerr("Fixtures did not appear on the expected monitors\n");
        goto destroy_windows;
    }
    if (!check_areas(monitors, baseline, 0, 0, "strutless windows")) {
        goto destroy_windows;
    }
    Atom partial = XInternAtom(display, "_NET_WM_STRUT_PARTIAL", False);
    Atom legacy = XInternAtom(display, "_NET_WM_STRUT", False);
    /* The anchor keeps direct-strut mode active while the other strut is deleted. */
    set_top_strut(display, anchor, partial, &geometry[0], 16, 12);
    XSync(display, False);
    if (!check_areas(monitors, baseline, 16, 0, "anchor reservation")) {
        goto destroy_windows;
    }
    set_top_strut(display, fixture, partial, &geometry[1], 48, 12);
    set_top_strut(display, fixture, legacy, &geometry[1], 24, 4);
    XSync(display, False);
    if (!check_areas(monitors, baseline, 16, 48, "PARTIAL takes precedence over legacy")) {
        goto destroy_windows;
    }
    XDeleteProperty(display, fixture, partial);
    XSync(display, False);
    if (!check_areas(monitors, baseline, 16, 24, "fall back to legacy")) {
        goto destroy_windows;
    }
    XDeleteProperty(display, fixture, legacy);
    XSync(display, False);
    if (!check_areas(monitors, baseline, 16, 0, "delete both hints")) {
        goto destroy_windows;
    }
    set_top_strut(display, fixture, partial, &geometry[1], 48, 12);
    XSync(display, False);
    if (!check_areas(monitors, baseline, 16, 48, "reacquire PARTIAL")) {
        goto destroy_windows;
    }
    XDestroyWindow(display, fixture);
    fixture = None;
    XSync(display, False);
    if (check_areas(monitors, baseline, 16, 0, "destroy strut owner")) {
        result = 0;
    }

destroy_windows:
    if (fixture != None) {
        XDestroyWindow(display, fixture);
    }
    XDestroyWindow(display, anchor);
    XSync(display, False);
    XCloseDisplay(display);
    if (!check_areas(monitors, baseline, 0, 0, "restore original workareas")) {
        result = 1;
    }
release_monitors:
    g_object_unref(monitors[0]);
    g_object_unref(monitors[1]);
cleanup:
    if (result == 77) {
        g_print("SKIP: %s\n", skip_reason);
    }
    g_object_unref(screen);
    return result;
}
