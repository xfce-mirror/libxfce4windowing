/*
 * Copyright (c) 2022 Brian Tarricone <brian@tarricone.org>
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

#include <glib/gi18n-lib.h>
#include <gtk/gtk.h>

#ifdef ENABLE_X11
#include <gdk/gdkx.h>
#include <libwnck/libwnck.h>
#endif

#include "libxfce4windowing-private.h"
#include "xfw-util.h"

#ifdef ENABLE_X11
#include "xfw-wnck-icon.h"
#endif

static gboolean inited = FALSE;
static GHashTable *wm_class_ids = NULL;

void
_libxfce4windowing_init(void) {
    if (!inited) {
        inited = TRUE;
        bindtextdomain(GETTEXT_PACKAGE, LOCALEDIR);
#ifdef HAVE_BIND_TEXTDOMAIN_CODESET
        bind_textdomain_codeset(GETTEXT_PACKAGE, "UTF-8");
#endif
    }
}

#ifdef ENABLE_X11
Window
_xfw_wnck_object_get_x11_window(GObject *wnck_object) {
    g_return_val_if_fail(WNCK_IS_WINDOW(wnck_object) || WNCK_IS_CLASS_GROUP(wnck_object), None);

    if (WNCK_IS_WINDOW(wnck_object)) {
        return wnck_window_get_xid(WNCK_WINDOW(wnck_object));
    } else if (WNCK_IS_CLASS_GROUP(wnck_object)) {
        GList *windows = wnck_class_group_get_windows(WNCK_CLASS_GROUP(wnck_object));
        if (windows != NULL) {
            return wnck_window_get_xid(WNCK_WINDOW(windows->data));
        } else {
            return None;
        }
    } else {
        g_warn_if_reached();
        return None;
    }
}

// Icon search priority:
// 1. Primary icon-name
// 2. _NET_WM_ICON/WMHints Pixmap on window
// 3. Secondary icon-name
// 4. Fallback icon-name
GIcon *
_xfw_wnck_object_get_gicon(GObject *wnck_object,
                           const gchar *primary_icon_name,
                           const gchar *secondary_icon_name,
                           const gchar *fallback_icon_name) {
    GIcon *icon;

    g_return_val_if_fail(WNCK_IS_WINDOW(wnck_object) || WNCK_IS_CLASS_GROUP(wnck_object), NULL);
    g_return_val_if_fail(fallback_icon_name != NULL, NULL);

    icon = _xfw_g_icon_new(primary_icon_name);
    if (icon == NULL) {
        icon = G_ICON(_xfw_wnck_icon_new(wnck_object));
        if (G_UNLIKELY(icon == NULL)) {
            icon = _xfw_g_icon_new(secondary_icon_name);
            if (icon == NULL) {
                icon = g_themed_icon_new_with_default_fallbacks(fallback_icon_name);
            }
        }
    }

    return icon;
}
#endif

static void
wm_class_ids_clear(GAppInfoMonitor *monitor, gpointer data) {
    g_clear_pointer(&wm_class_ids, g_hash_table_destroy);
}

static void
add_startup_wm_classes(GList *app_infos, gboolean nodisplay) {
    for (GList *l = app_infos; l != NULL; l = l->next) {
        if (G_IS_DESKTOP_APP_INFO(l->data) && g_desktop_app_info_get_nodisplay(l->data) == nodisplay) {
            const gchar *wm_class = g_desktop_app_info_get_startup_wm_class(l->data);
            const gchar *id = g_app_info_get_id(l->data);
            if (wm_class != NULL && id != NULL) {
                gchar *key = g_ascii_strdown(wm_class, -1);
                if (g_hash_table_contains(wm_class_ids, key)) {
                    g_free(key);
                } else {
                    g_hash_table_insert(wm_class_ids, key, g_strdup(id));
                }
            }
        }
    }
}

static GDesktopAppInfo *
find_by_startup_wm_class(const gchar *app_id) {
    if (wm_class_ids == NULL) {
        static gboolean monitored = FALSE;
        GList *all = g_app_info_get_all();

        if (!monitored) {
            g_signal_connect(g_app_info_monitor_get(), "changed", G_CALLBACK(wm_class_ids_clear), NULL);
            monitored = TRUE;
        }

        wm_class_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
        // entries shown in menus first, so they win over hidden ones with the same StartupWMClass
        add_startup_wm_classes(all, FALSE);
        add_startup_wm_classes(all, TRUE);
        g_list_free_full(all, g_object_unref);
    }

    gchar *key = g_ascii_strdown(app_id, -1);
    const gchar *id = g_hash_table_lookup(wm_class_ids, key);
    g_free(key);
    return id != NULL ? g_desktop_app_info_new(id) : NULL;
}

/**
 * _xfw_g_desktop_app_info_get:
 * @app_id: an application ID
 *
 * Attempts to find a #GDesktopAppInfo instance for the provided application
 * ID.
 *
 * Return value: (nullable) (transfer full): a #GDesktopAppInfo instance,
 * with the reference owned by the caller, or %NULL.
 **/
GDesktopAppInfo *
_xfw_g_desktop_app_info_get(const gchar *app_id) {
    GDesktopAppInfo *app_info;
    GDesktopAppInfo *hidden = NULL;
    gchar *desktop_id;

    desktop_id = g_strdup_printf("%s.desktop", app_id);
    app_info = g_desktop_app_info_new(desktop_id);
    g_free(desktop_id);
    if (app_info == NULL) {
        gchar *lower = g_ascii_strdown(app_id, -1);
        if (g_strcmp0(lower, app_id) != 0) {
            desktop_id = g_strdup_printf("%s.desktop", lower);
            app_info = g_desktop_app_info_new(desktop_id);
            g_free(desktop_id);
        }
        g_free(lower);

        /* Prefer entries shown in menus: hidden ones (NoDisplay=true) are
         * often helpers, like VS Code's "Code URL Handler" */
        if (app_info == NULL) {
            app_info = find_by_startup_wm_class(app_id);
            if (app_info != NULL && g_desktop_app_info_get_nodisplay(app_info)) {
                hidden = g_steal_pointer(&app_info);
            }
        }

        if (app_info == NULL) {
            gchar ***desktop_ids = g_desktop_app_info_search(app_id);
            for (gchar ***p = desktop_ids; *p != NULL && app_info == NULL; p++) {
                for (gchar **id = *p; *id != NULL && app_info == NULL; id++) {
                    app_info = g_desktop_app_info_new(*id);
                    if (app_info != NULL && g_desktop_app_info_get_nodisplay(app_info)) {
                        if (hidden == NULL) {
                            hidden = g_steal_pointer(&app_info);
                        }
                        g_clear_object(&app_info);
                    }
                }
            }
            for (gchar ***p = desktop_ids; *p != NULL; p++) {
                g_strfreev(*p);
            }
            g_free(desktop_ids);
        }

        if (app_info != NULL) {
            g_clear_object(&hidden);
        } else {
            app_info = hidden;
        }
    }

    return app_info;
}

GdkPixbuf *
_xfw_gicon_load(GIcon *gicon, gint size, gint scale) {
    GtkIconInfo *icon_info;
    GdkPixbuf *icon = NULL;

    icon_info = gtk_icon_theme_lookup_by_gicon_for_scale(gtk_icon_theme_get_default(),
                                                         gicon,
                                                         size,
                                                         scale,
                                                         GTK_ICON_LOOKUP_FORCE_SIZE);
    if (G_LIKELY(icon_info != NULL)) {
        icon = gtk_icon_info_load_icon(icon_info, NULL);
        g_object_unref(icon_info);
    }

    return icon;
}

GIcon *
_xfw_g_icon_new(const gchar *icon_name) {
    if (icon_name != NULL) {
        if (gtk_icon_theme_has_icon(gtk_icon_theme_get_default(), icon_name)) {
            return g_themed_icon_new(icon_name);
        } else if (g_path_is_absolute(icon_name)
                   && g_file_test(icon_name, G_FILE_TEST_IS_REGULAR))
        {
            GFile *file = g_file_new_for_path(icon_name);
            GIcon *icon = g_file_icon_new(file);
            g_object_unref(file);
            return icon;
        } else {
            GtkIconInfo *icon_info = gtk_icon_theme_lookup_icon(gtk_icon_theme_get_default(),
                                                                icon_name,
                                                                16,
                                                                0);
            if (G_LIKELY(icon_info != NULL)) {
                GIcon *icon = g_themed_icon_new(icon_name);
                g_object_unref(icon_info);
                return icon;
            }
        }
    }

    return NULL;
}
