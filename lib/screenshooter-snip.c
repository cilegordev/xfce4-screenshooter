/*
 *  Windows 11 Snipping Tool like capture overlay.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  The screen is captured first and shown frozen and dimmed, so the toolbar
 *  never ends up in the result. Every mode crops from that frozen image.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <math.h>
#include <unistd.h>
#include <glib/gstdio.h>
#include <libxfce4util/libxfce4util.h>

#ifdef ENABLE_X11
#include <gdk/gdkx.h>
#include <X11/Xatom.h>
#endif

#include "screenshooter-snip.h"
#include "screenshooter-record.h"
#include "screenshooter-capture.h"
#include "screenshooter-global.h"

typedef enum { SNIP_RECT, SNIP_WINDOW } SnipMode;

typedef struct
{
  GtkWidget       *window, *area;
  GdkPixbuf       *frozen, *result;
  cairo_surface_t *surface;
  SnipMode         mode;
  gboolean         video;
  GdkRectangle    *record_area;
  gdouble          scale;          /* image pixels per logical pixel */
  gboolean         dragging;
  gdouble          x0, y0, x1, y1;
  GArray          *windows;        /* GdkRectangle, top-most first */
  gint             hover;
  GMainLoop       *loop;
} Snip;

static void
snip_finish (Snip *s, GdkPixbuf *result)
{
  s->result = result;
  g_main_loop_quit (s->loop);
}

/* Window list (X11 only), taken before the overlay is mapped */

#ifdef ENABLE_X11
/* Client side decorated windows include their invisible shadow in the
 * frame extents; cut it off. */
static void
remove_shadow (GdkWindow *win, GdkRectangle *r)
{
  GdkDisplay *display = gdk_window_get_display (win);
  Atom type;
  int format;
  unsigned long n, after;
  unsigned char *data = NULL;
  gint scale = gdk_window_get_scale_factor (win);

  gdk_x11_display_error_trap_push (display);
  if (XGetWindowProperty (gdk_x11_display_get_xdisplay (display),
                          gdk_x11_window_get_xid (win),
                          gdk_x11_get_xatom_by_name_for_display (display, "_GTK_FRAME_EXTENTS"),
                          0, 4, False, XA_CARDINAL, &type, &format, &n, &after,
                          &data) == Success && data != NULL && format == 32 && n == 4)
    {
      long *e = (long *) data; /* left, right, top, bottom */
      r->x += e[0] / scale;
      r->y += e[2] / scale;
      r->width -= (e[0] + e[1]) / scale;
      r->height -= (e[2] + e[3]) / scale;
    }
  if (data != NULL)
    XFree (data);
  gdk_x11_display_error_trap_pop_ignored (display);
}
#endif

static GArray *
list_windows (void)
{
  GArray *rects = g_array_new (FALSE, FALSE, sizeof (GdkRectangle));
#ifdef ENABLE_X11
  if (GDK_IS_X11_DISPLAY (gdk_display_get_default ()))
    {
      GdkScreen *screen = gdk_screen_get_default ();
      GList *stack = gdk_screen_get_window_stack (screen);
      guint32 desktop = gdk_x11_screen_get_current_desktop (screen);

      /* the stack is bottom to top */
      for (GList *l = g_list_last (stack); l != NULL; l = l->prev)
        {
          GdkWindow *win = l->data;
          GdkRectangle r;
          GdkWindowTypeHint type = gdk_window_get_type_hint (win);
          guint32 d = gdk_x11_window_get_desktop (win);

          if (type == GDK_WINDOW_TYPE_HINT_DESKTOP || type == GDK_WINDOW_TYPE_HINT_DOCK)
            continue;
          if (gdk_window_get_state (win) & (GDK_WINDOW_STATE_ICONIFIED | GDK_WINDOW_STATE_WITHDRAWN))
            continue;
          if (d != desktop && d != 0xFFFFFFFF)
            continue;

          gdk_window_get_frame_extents (win, &r);
          remove_shadow (win, &r);
          g_array_append_val (rects, r);
        }
      g_list_free_full (stack, g_object_unref);
    }
#endif
  return rects;
}

/* Cropping */

static GdkPixbuf *
crop (Snip *s, gdouble x, gdouble y, gdouble w, gdouble h)
{
  gint pw = gdk_pixbuf_get_width (s->frozen);
  gint ph = gdk_pixbuf_get_height (s->frozen);
  gint left = CLAMP ((gint) floor (x * s->scale), 0, pw);
  gint top = CLAMP ((gint) floor (y * s->scale), 0, ph);
  gint right = CLAMP ((gint) ceil ((x + w) * s->scale), 0, pw);
  gint bottom = CLAMP ((gint) ceil ((y + h) * s->scale), 0, ph);
  GdkPixbuf *sub, *copy;

  if (right - left < 1 || bottom - top < 1)
    return NULL;

  if (s->video)
    {
      s->record_area->x = left;
      s->record_area->y = top;
      s->record_area->width = right - left;
      s->record_area->height = bottom - top;
    }

  sub = gdk_pixbuf_new_subpixbuf (s->frozen, left, top, right - left, bottom - top);
  copy = gdk_pixbuf_copy (sub);
  g_object_unref (sub);
  return copy;
}

/* Drawing */

static void
paint_frozen (cairo_t *cr, Snip *s)
{
  cairo_save (cr);
  cairo_scale (cr, 1 / s->scale, 1 / s->scale);
  cairo_set_source_surface (cr, s->surface, 0, 0);
  cairo_paint (cr);
  cairo_restore (cr);
}

static gboolean
cb_draw (GtkWidget *widget, cairo_t *cr, Snip *s)
{
  gboolean selected = FALSE;
  GdkRectangle r = { 0, 0, 0, 0 };

  paint_frozen (cr, s);
  cairo_set_source_rgba (cr, 0, 0, 0, 0.45);
  cairo_paint (cr);

  if (s->mode == SNIP_RECT && s->dragging)
    {
      r.x = MIN (s->x0, s->x1);
      r.y = MIN (s->y0, s->y1);
      r.width = ABS (s->x1 - s->x0);
      r.height = ABS (s->y1 - s->y0);
      selected = TRUE;
    }
  else if (s->mode == SNIP_WINDOW && s->hover >= 0)
    {
      r = g_array_index (s->windows, GdkRectangle, s->hover);
      selected = TRUE;
    }

  cairo_set_line_width (cr, 2);
  if (selected)
    {
      cairo_save (cr);
      gdk_cairo_rectangle (cr, &r);
      cairo_clip (cr);
      paint_frozen (cr, s);
      cairo_restore (cr);
      gdk_cairo_rectangle (cr, &r);
      cairo_set_source_rgb (cr, 1, 1, 1);
      cairo_stroke (cr);
    }

  return TRUE;
}

/* Input */

static gint
window_at (Snip *s, gdouble x, gdouble y)
{
  for (guint i = 0; i < s->windows->len; i++)
    {
      GdkRectangle *r = &g_array_index (s->windows, GdkRectangle, i);
      if (x >= r->x && y >= r->y && x < r->x + r->width && y < r->y + r->height)
        return i;
    }
  return -1;
}

static gboolean
cb_press (GtkWidget *widget, GdkEventButton *e, Snip *s)
{
  if (e->button == GDK_BUTTON_SECONDARY)
    snip_finish (s, NULL);
  if (e->button != GDK_BUTTON_PRIMARY || e->type != GDK_BUTTON_PRESS)
    return TRUE;

  if (s->mode == SNIP_WINDOW)
    {
      gint i = window_at (s, e->x, e->y);
      if (i >= 0)
        {
          GdkRectangle *r = &g_array_index (s->windows, GdkRectangle, i);
          snip_finish (s, crop (s, r->x, r->y, r->width, r->height));
        }
      return TRUE;
    }

  s->dragging = TRUE;
  s->x0 = s->x1 = e->x;
  s->y0 = s->y1 = e->y;
  return TRUE;
}

static gboolean
cb_motion (GtkWidget *widget, GdkEventMotion *e, Snip *s)
{
  if (s->mode == SNIP_WINDOW)
    s->hover = window_at (s, e->x, e->y);
  else if (s->dragging)
    {
      s->x1 = e->x;
      s->y1 = e->y;
    }
  gtk_widget_queue_draw (s->area);
  return TRUE;
}

static gboolean
cb_release (GtkWidget *widget, GdkEventButton *e, Snip *s)
{
  GdkPixbuf *image;

  if (e->button != GDK_BUTTON_PRIMARY || !s->dragging)
    return TRUE;
  s->dragging = FALSE;

  if (ABS (e->x - s->x0) < 3 || ABS (e->y - s->y0) < 3)
    image = NULL;   /* a plain click: let the user try again */
  else
    image = crop (s, MIN (s->x0, e->x), MIN (s->y0, e->y),
                  ABS (e->x - s->x0), ABS (e->y - s->y0));

  if (image != NULL)
    snip_finish (s, image);
  else
    gtk_widget_queue_draw (s->area);
  return TRUE;
}

static gboolean
cb_key (GtkWidget *widget, GdkEventKey *e, Snip *s)
{
  if (e->keyval == GDK_KEY_Escape)
    {
      snip_finish (s, NULL);
      return TRUE;
    }
  return FALSE;
}

/* Toolbar */

static void
cb_mode (GtkToggleButton *button, Snip *s)
{
  if (!gtk_toggle_button_get_active (button))
    return;
  s->mode = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (button), "mode"));
  s->dragging = FALSE;
  s->hover = -1;
  gtk_widget_queue_draw (s->area);
}

static void
cb_fullscreen (GtkButton *button, Snip *s)
{
  if (s->video)
    {
      s->record_area->x = s->record_area->y = 0;
      s->record_area->width = gdk_pixbuf_get_width (s->frozen);
      s->record_area->height = gdk_pixbuf_get_height (s->frozen);
    }
  snip_finish (s, g_object_ref (s->frozen));
}

static void
cb_close (GtkButton *button, Snip *s)
{
  snip_finish (s, NULL);
}

static GtkWidget *
add_button (GtkWidget *box, GtkWidget *button, const gchar *icon, const gchar *label)
{
  GtkWidget *content = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);

  gtk_box_pack_start (GTK_BOX (content),
                      gtk_image_new_from_icon_name (icon, GTK_ICON_SIZE_BUTTON), FALSE, FALSE, 0);
  if (label != NULL)
    gtk_box_pack_start (GTK_BOX (content), gtk_label_new (label), FALSE, FALSE, 0);
  gtk_container_add (GTK_CONTAINER (button), content);
  gtk_widget_set_can_focus (button, FALSE);
  gtk_box_pack_start (GTK_BOX (box), button, FALSE, FALSE, 0);
  return button;
}

static void
cb_video (GtkToggleButton *button, Snip *s)
{
  s->video = gtk_toggle_button_get_active (button);
}

static GtkWidget *
build_toolbar (Snip *s, gboolean has_windows)
{
  const struct { SnipMode mode; const gchar *icon, *label; } modes[] = {
    { SNIP_RECT,     "org.xfce.screenshooter", N_("Rectangle") },
    { SNIP_WINDOW,   "window-new-symbolic",    N_("Window") },
  };
  GtkWidget *bar = gtk_event_box_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  GtkWidget *group = NULL, *button;
  GtkCssProvider *css = gtk_css_provider_new ();

  gtk_css_provider_load_from_data (css,
    "#snipbar, #snipbar * { border-radius: 0; }"
    "#snipbar { background: #2c2c2c; border: 2px solid #000000; padding: 6px; }"
    "#snipbar separator { background: #000000; min-width: 2px; }"
    "#snipbar button { background: transparent; border: none; box-shadow: none;"
    "  color: #fff; text-shadow: none; padding: 8px 12px; }"
    "#snipbar button:hover { background: #3d3d3d; }"
    "#snipbar button:checked { background: #454545; box-shadow: inset 0 -3px #4cc2ff; }",
    -1, NULL);
  gtk_style_context_add_provider_for_screen (gdk_screen_get_default (), GTK_STYLE_PROVIDER (css),
                                             GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref (css);

  gtk_widget_set_name (bar, "snipbar");

  /* photo / video switch, video only if GStreamer can do it */
  {
    GtkWidget *photo = gtk_radio_button_new (NULL);
    GtkWidget *video = gtk_radio_button_new_from_widget (GTK_RADIO_BUTTON (photo));

    gtk_toggle_button_set_mode (GTK_TOGGLE_BUTTON (photo), FALSE);
    gtk_toggle_button_set_mode (GTK_TOGGLE_BUTTON (video), FALSE);
    add_button (box, photo, "camera-photo-symbolic", NULL);
    add_button (box, video, "camera-video-symbolic", NULL);
    gtk_widget_set_tooltip_text (photo, _("Screenshot"));
    gtk_widget_set_tooltip_text (video, _("Screen recording"));
    gtk_widget_set_sensitive (video, screenshooter_record_available ());
    g_signal_connect (video, "toggled", G_CALLBACK (cb_video), s);
    gtk_box_pack_start (GTK_BOX (box), gtk_separator_new (GTK_ORIENTATION_VERTICAL), FALSE, FALSE, 4);
  }

  for (guint i = 0; i < G_N_ELEMENTS (modes); i++)
    {
      button = gtk_radio_button_new_from_widget (GTK_RADIO_BUTTON (group));
      group = group ? group : button;
      gtk_toggle_button_set_mode (GTK_TOGGLE_BUTTON (button), FALSE);
      g_object_set_data (G_OBJECT (button), "mode", GINT_TO_POINTER (modes[i].mode));
      g_signal_connect (button, "toggled", G_CALLBACK (cb_mode), s);
      add_button (box, button, modes[i].icon, _(modes[i].label));
      if (modes[i].mode == SNIP_WINDOW)
        gtk_widget_set_sensitive (button, has_windows);
    }

  button = add_button (box, gtk_button_new (), "view-fullscreen-symbolic", _("Full screen"));
  g_signal_connect (button, "clicked", G_CALLBACK (cb_fullscreen), s);
  button = add_button (box, gtk_button_new (), "window-close-symbolic", NULL);
  g_signal_connect (button, "clicked", G_CALLBACK (cb_close), s);

  /* GtkEventBox ignores CSS padding: keep the buttons off the black border */
  gtk_container_set_border_width (GTK_CONTAINER (box), 6);
  gtk_container_add (GTK_CONTAINER (bar), box);
  return bar;
}

/* The shortcut that started us may still hold the keyboard for a moment */
static gboolean
grab_input (GtkWidget *window)
{
  GdkSeat *seat = gdk_display_get_default_seat (gtk_widget_get_display (window));

  for (gint i = 0; i < 100; i++)
    {
      if (gdk_seat_grab (seat, gtk_widget_get_window (window), GDK_SEAT_CAPABILITY_ALL,
                         TRUE, NULL, NULL, NULL, NULL) == GDK_GRAB_SUCCESS)
        return TRUE;
      g_usleep (20000);
    }
  return FALSE;
}

GdkPixbuf *
screenshooter_snip_run (gint delay, gboolean show_mouse, GdkRectangle *record_area)
{
  Snip s = { 0 };
  GtkWidget *overlay, *toolbar;
  GdkScreen *screen = gdk_screen_get_default ();
  GdkRectangle monitor;
  gint width, height;
  GdkCursor *cursor;

  s.record_area = record_area;
  record_area->width = record_area->height = 0;

  if (delay > 0)
    g_usleep ((gulong) delay * G_USEC_PER_SEC);

  s.frozen = screenshooter_capture_screenshot (FULLSCREEN, 0, show_mouse, FALSE);
  if (s.frozen == NULL)
    return NULL;

  s.windows = list_windows ();
  s.hover = -1;
  s.loop = g_main_loop_new (NULL, FALSE);
  s.surface = gdk_cairo_surface_create_from_pixbuf (s.frozen, 1, NULL);

G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  width = gdk_screen_get_width (screen);
  height = gdk_screen_get_height (screen);
G_GNUC_END_IGNORE_DEPRECATIONS
  s.scale = (gdouble) gdk_pixbuf_get_width (s.frozen) / width;

  /* override-redirect, so it covers the panels and every monitor */
  s.window = gtk_window_new (GTK_WINDOW_POPUP);
  gtk_window_move (GTK_WINDOW (s.window), 0, 0);
  gtk_window_resize (GTK_WINDOW (s.window), width, height);

  overlay = gtk_overlay_new ();
  s.area = gtk_drawing_area_new ();
  gtk_widget_add_events (s.area, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK
                                 | GDK_POINTER_MOTION_MASK);
  gtk_container_add (GTK_CONTAINER (s.window), overlay);
  gtk_container_add (GTK_CONTAINER (overlay), s.area);

  toolbar = build_toolbar (&s, s.windows->len > 0);
  gdk_monitor_get_geometry (gdk_display_get_primary_monitor (gdk_display_get_default ())
                              ? gdk_display_get_primary_monitor (gdk_display_get_default ())
                              : gdk_display_get_monitor (gdk_display_get_default (), 0),
                            &monitor);
  gtk_widget_set_halign (toolbar, GTK_ALIGN_START);
  gtk_widget_set_valign (toolbar, GTK_ALIGN_START);
  gtk_widget_show_all (toolbar);
  {
    GtkRequisition size;
    gtk_widget_get_preferred_size (toolbar, NULL, &size);
    gtk_widget_set_margin_start (toolbar, monitor.x + MAX (0, (monitor.width - size.width) / 2));
    gtk_widget_set_margin_top (toolbar, monitor.y + 24);
  }
  gtk_overlay_add_overlay (GTK_OVERLAY (overlay), toolbar);

  g_signal_connect (s.area, "draw", G_CALLBACK (cb_draw), &s);
  g_signal_connect (s.area, "button-press-event", G_CALLBACK (cb_press), &s);
  g_signal_connect (s.area, "button-release-event", G_CALLBACK (cb_release), &s);
  g_signal_connect (s.area, "motion-notify-event", G_CALLBACK (cb_motion), &s);
  g_signal_connect (s.window, "key-press-event", G_CALLBACK (cb_key), &s);

  gtk_widget_show_all (s.window);
  cursor = gdk_cursor_new_from_name (gtk_widget_get_display (s.window), "crosshair");
  gdk_window_set_cursor (gtk_widget_get_window (s.area), cursor);
  g_clear_object (&cursor);

  /* without a grab Esc would not work, so never leave a stuck overlay */
  if (grab_input (s.window))
    g_main_loop_run (s.loop);
  else
    g_warning ("Unable to grab the keyboard and pointer");

  gdk_seat_ungrab (gdk_display_get_default_seat (gdk_display_get_default ()));
  gtk_widget_destroy (s.window);
  gdk_display_flush (gdk_display_get_default ());

  cairo_surface_destroy (s.surface);
  g_object_unref (s.frozen);
  g_array_free (s.windows, TRUE);
  g_main_loop_unref (s.loop);

  if (s.video)
    g_clear_object (&s.result);

  return s.result;
}

static XfceRc *
open_rc (gboolean readonly)
{
  gchar *file = xfce_resource_save_location (XFCE_RESOURCE_CONFIG,
                                             "xfce4/xfce4-screenshooter", TRUE);
  XfceRc *rc = file ? xfce_rc_simple_open (file, readonly) : NULL;

  g_free (file);
  return rc;
}

static gchar *
read_dir (const gchar *key, const gchar *fallback)
{
  XfceRc *rc = open_rc (TRUE);
  gchar *dir = NULL;

  if (rc != NULL)
    {
      dir = g_strdup (xfce_rc_read_entry (rc, key, NULL));
      xfce_rc_close (rc);
    }

  if (dir == NULL || *dir == '\0')
    {
      g_free (dir);
      dir = g_build_filename (g_get_home_dir (), fallback, NULL);
    }

  return dir;
}

static void
write_dir (const gchar *key, const gchar *dir)
{
  XfceRc *rc = open_rc (FALSE);

  if (rc != NULL)
    {
      xfce_rc_write_entry (rc, key, dir);
      xfce_rc_close (rc);
    }
}

gchar *screenshooter_snip_get_dir (void) { return read_dir ("snip_dir", "Pictures"); }
void screenshooter_snip_set_dir (const gchar *dir) { write_dir ("snip_dir", dir); }
gchar *screenshooter_snip_get_record_dir (void) { return read_dir ("record_dir", "Videos"); }
void screenshooter_snip_set_record_dir (const gchar *dir) { write_dir ("record_dir", dir); }

/* Never overwrites an older screenshot */
gchar *
screenshooter_snip_save (GdkPixbuf *image)
{
  gchar *dir = screenshooter_snip_get_dir ();
  GDateTime *now = g_date_time_new_now_local ();
  gchar *stamp = g_date_time_format (now, "Screenshot_%Y-%m-%d_%H-%M-%S");
  gchar *path = NULL;
  GError *error = NULL;

  /* fall back to the default if the chosen folder can no longer be used */
  if (g_mkdir_with_parents (dir, 0755) != 0 || g_access (dir, W_OK) != 0)
    {
      g_warning ("Folder %s is not writable, using ~/Pictures", dir);
      g_free (dir);
      dir = g_build_filename (g_get_home_dir (), "Pictures", NULL);
      g_mkdir_with_parents (dir, 0755);
    }

  for (gint i = 1; path == NULL || g_file_test (path, G_FILE_TEST_EXISTS); i++)
    {
      gchar *name = i == 1 ? g_strdup_printf ("%s.png", stamp)
                           : g_strdup_printf ("%s_%d.png", stamp, i);
      g_free (path);
      path = g_build_filename (dir, name, NULL);
      g_free (name);
    }

  if (!gdk_pixbuf_save (image, path, "png", &error, NULL))
    {
      g_warning ("Unable to save %s: %s", path, error->message);
      g_error_free (error);
      g_clear_pointer (&path, g_free);
    }

  g_free (stamp);
  g_date_time_unref (now);
  g_free (dir);
  return path;
}

/* The process stays alive while either of these is true */
static gboolean clipboard_owned = FALSE;
static guint    notification_timeout = 0;

static GDBusConnection *bus = NULL;
static guint32          notification_id = 0;
static guint            notification_signals = 0;

static void
maybe_quit (void)
{
  if (!clipboard_owned && notification_timeout == 0 && gtk_main_level () > 0)
    gtk_main_quit ();
}

static void
notification_done (void)
{
  if (notification_signals != 0)
    g_dbus_connection_signal_unsubscribe (bus, notification_signals);
  notification_signals = 0;
  if (notification_timeout != 0)
    g_source_remove (notification_timeout);
  notification_timeout = 0;
  maybe_quit ();
}

/* in case the notification daemon never reports that it closed */
static gboolean
cb_notification_timeout (gpointer data)
{
  notification_timeout = 0;
  notification_done ();
  return G_SOURCE_REMOVE;
}

static void
cb_notification_signal (GDBusConnection *connection, const gchar *sender,
                        const gchar *object, const gchar *interface,
                        const gchar *signal, GVariant *params, gpointer path)
{
  guint32 id = 0;

  g_variant_get_child (params, 0, "u", &id);
  if (id != notification_id)
    return;

  if (g_strcmp0 (signal, "ActionInvoked") == 0)
    {
      GError *error = NULL;
      gchar *uri = g_filename_to_uri (path, NULL, NULL);

      if (!g_app_info_launch_default_for_uri (uri, NULL, &error))
        {
          g_warning ("Unable to open %s: %s", uri, error->message);
          g_error_free (error);
        }
      g_free (uri);
      notification_done ();
    }
  else if (g_strcmp0 (signal, "NotificationClosed") == 0)
    notification_done ();
}

static void
play_sound (void)
{
  const gchar *sound = "/usr/share/sounds/freedesktop/stereo/screen-capture.oga";
  gchar *argv[] = { "paplay", (gchar *) sound, NULL };

  if (g_file_test (sound, G_FILE_TEST_EXISTS))
    g_spawn_async (NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL);
}

void
screenshooter_snip_notify_saved (const gchar *path, const gchar *icon,
                                 const gchar *title, const gchar *button)
{
  GVariantBuilder actions, hints;
  GVariant *reply;
  GError *error = NULL;

  bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  if (bus == NULL)
    {
      g_warning ("No session bus: %s", error->message);
      g_error_free (error);
      maybe_quit ();
      return;
    }

  notification_signals = g_dbus_connection_signal_subscribe (bus,
    "org.freedesktop.Notifications", "org.freedesktop.Notifications", NULL,
    "/org/freedesktop/Notifications", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
    cb_notification_signal, g_strdup (path), g_free);

  g_variant_builder_init (&actions, G_VARIANT_TYPE ("as"));
  g_variant_builder_add (&actions, "s", "open");
  g_variant_builder_add (&actions, "s", button);
  g_variant_builder_init (&hints, G_VARIANT_TYPE ("a{sv}"));

  reply = g_dbus_connection_call_sync (bus,
    "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
    "org.freedesktop.Notifications", "Notify",
    g_variant_new ("(susssasa{sv}i)", "xfce4-screenshooter", 0, icon,
                   title, "", &actions, &hints, -1),
    G_VARIANT_TYPE ("(u)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &error);

  if (reply == NULL)
    {
      g_warning ("Unable to show the notification: %s", error->message);
      g_error_free (error);
      notification_done ();
      return;
    }

  g_variant_get (reply, "(u)", &notification_id);
  g_variant_unref (reply);
  notification_timeout = g_timeout_add_seconds (60, cb_notification_timeout, NULL);
}

void
screenshooter_snip_notify (const gchar *path)
{
  play_sound ();
  screenshooter_snip_notify_saved (path, path, _("Screenshot taken"), _("View image"));
}

/* Clipboard: an X11 selection only exists while its owner is alive, so we
 * stay in the background until someone else copies something. */

static void
cb_clipboard_get (GtkClipboard *clipboard, GtkSelectionData *data, guint info, gpointer image)
{
  gtk_selection_data_set_pixbuf (data, image);
}

static void
cb_clipboard_clear (GtkClipboard *clipboard, gpointer image)
{
  g_object_unref (image);
  clipboard_owned = FALSE;
  maybe_quit ();
}

void
screenshooter_snip_clipboard (GdkPixbuf *image)
{
  GtkClipboard *clipboard = gtk_clipboard_get (GDK_SELECTION_CLIPBOARD);
  GtkTargetList *list = gtk_target_list_new (NULL, 0);
  GtkTargetEntry *targets;
  gint n;

  gtk_target_list_add_image_targets (list, 0, TRUE);
  targets = gtk_target_table_new_from_list (list, &n);

  clipboard_owned = gtk_clipboard_set_with_data (clipboard, targets, n, cb_clipboard_get,
                                                 cb_clipboard_clear, g_object_ref (image));
  if (!clipboard_owned)
    g_warning ("Unable to take ownership of the clipboard");

  if (clipboard_owned || notification_timeout != 0)
    gtk_main ();

  gtk_target_table_free (targets, n);
  gtk_target_list_unref (list);
}
