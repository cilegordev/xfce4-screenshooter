/*
 *  Screen recording with GStreamer (ximagesrc + PulseAudio), Snipping Tool style.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <gst/gst.h>
#include <libxfce4util/libxfce4util.h>

#include "screenshooter-record.h"
#include "screenshooter-snip.h"

typedef struct
{
  GdkRectangle area;               /* screen pixels */
  GtkWidget   *bar, *start, *start_label, *time, *mic, *sound, *close;
  GtkWidget   *border[4];
  GtkWidget   *frame, *handle;     /* full bar / collapsed indicator */
  GdkRectangle monitor;
  gboolean     collapsible;        /* the bar is inside the recorded area */
  gint64       last_hover;
  GstElement  *pipeline;
  gchar       *path;
  gint64       started;
  guint        timer, watchdog, bus_watch;
  gint         lock;
  gboolean     stopping;
} Recorder;

typedef struct
{
  const gchar *element;
  const gchar *chain;      /* everything between the converter and the muxer */
} Codec;

/* MP4 video, H.264 first */
static const Codec h264_codecs[] = {
  { "x264enc",     "x264enc tune=zerolatency speed-preset=veryfast pass=qual quantizer=23 ! h264parse" },
  { "openh264enc", "openh264enc complexity=low rate-control=bitrate bitrate=8000000 ! h264parse" },
  { "nvh264enc",   "nvh264enc ! h264parse" },
};

/* MP4 without an H.264 encoder: VP9 if mp4mux takes it, otherwise MPEG-4 */
static const Codec mp4_vp9 =
  { "vp9enc", "vp9enc deadline=1 cpu-used=8 threads=4 row-mt=true target-bitrate=6000000 ! vp9parse" };

static const Codec mp4_mpeg4 =
  { "avenc_mpeg4", "avenc_mpeg4 bitrate=12000000" };

/* WebM is the last resort */
static const Codec vp_codecs[] = {
  { "vp8enc", "vp8enc deadline=1 cpu-used=8 threads=4 end-usage=vbr target-bitrate=8000000" },
  { "vp9enc", "vp9enc deadline=1 cpu-used=8 threads=4 row-mt=true target-bitrate=6000000" },
};

static const Codec mp4_audio[] = {
  { "fdkaacenc",  "fdkaacenc bitrate=160000 ! aacparse" },
  { "voaacenc",   "voaacenc bitrate=160000 ! aacparse" },
  { "avenc_aac",  "avenc_aac bitrate=160000 ! aacparse" },
  { "lamemp3enc", "lamemp3enc target=bitrate bitrate=160 cbr=true ! mpegaudioparse" },
};

static const Codec webm_audio[] = {
  { "vorbisenc", "vorbisenc" },
  { "opusenc",   "opusenc" },
};

static gboolean
have (const gchar *element)
{
  GstElementFactory *factory = gst_element_factory_find (element);

  if (factory == NULL)
    return FALSE;
  gst_object_unref (factory);
  return TRUE;
}

static const Codec *
first_codec (const Codec *codecs, guint n)
{
  for (guint i = 0; i < n; i++)
    if (have (codecs[i].element))
      return &codecs[i];
  return NULL;
}

#define FIRST(list) first_codec (list, G_N_ELEMENTS (list))

/* older mp4mux releases do not accept VP9 */
static gboolean
mp4mux_takes_vp9 (void)
{
  GstElementFactory *factory = gst_element_factory_find ("mp4mux");
  GstCaps *caps;
  gboolean result;

  if (factory == NULL)
    return FALSE;
  caps = gst_caps_new_empty_simple ("video/x-vp9");
  result = gst_element_factory_can_sink_any_caps (factory, caps);
  gst_caps_unref (caps);
  gst_object_unref (factory);
  return result;
}

/* NULL when no MP4 recording is possible */
static const Codec *
mp4_video (void)
{
  const Codec *h264;

  if (!have ("mp4mux"))
    return NULL;
  h264 = have ("h264parse") ? FIRST (h264_codecs) : NULL;
  if (h264 != NULL)
    return h264;
  if (have (mp4_vp9.element) && have ("vp9parse") && mp4mux_takes_vp9 ())
    return &mp4_vp9;
  return have (mp4_mpeg4.element) ? &mp4_mpeg4 : NULL;
}

gboolean
screenshooter_record_available (void)
{
  return gst_init_check (NULL, NULL, NULL)
    && have ("ximagesrc")
    && (mp4_video ()
        || (FIRST (vp_codecs) && have ("webmmux")));
}

static gchar *
lock_path (void)
{
  return g_build_filename (g_get_user_runtime_dir (), "xfce4-screenshooter-record.lock", NULL);
}

/* The lock, not the file, tells whether a recorder is alive, so a crash
 * never leaves anything stale behind. */
static gint
take_lock (void)
{
  gchar *path = lock_path ();
  gint fd = g_open (path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);

  g_free (path);
  if (fd >= 0 && flock (fd, LOCK_EX | LOCK_NB) != 0)
    {
      close (fd);
      fd = -1;
    }
  return fd;
}

gboolean
screenshooter_record_stop_running (void)
{
  gchar *path, *text = NULL;
  gint fd = take_lock ();

  if (fd >= 0)
    {
      close (fd);
      return FALSE;
    }

  path = lock_path ();
  if (g_file_get_contents (path, &text, NULL, NULL) && atoi (text) > 1)
    kill (atoi (text), SIGUSR1);
  g_free (text);
  g_free (path);
  return TRUE;
}

/* "<default sink>.monitor" is what is being played on the speakers */
static gchar *
system_audio_source (void)
{
  gchar *out = NULL, *result = NULL;
  gchar *argv[] = { "pactl", "info", NULL };
  gchar **env = g_environ_setenv (g_get_environ (), "LC_ALL", "C", TRUE);

  if (g_spawn_sync (NULL, argv, env, G_SPAWN_SEARCH_PATH, NULL, NULL,
                    &out, NULL, NULL, NULL) && out != NULL)
    {
      gchar *line = strstr (out, "Default Sink: ");
      if (line != NULL)
        {
          line += strlen ("Default Sink: ");
          result = g_strdup_printf ("%.*s.monitor", (int) strcspn (line, "\n"), line);
        }
    }

  g_strfreev (env);
  g_free (out);
  return result != NULL ? result : g_strdup ("@DEFAULT_MONITOR@");
}

static gchar *
new_video_path (const gchar *extension)
{
  gchar *dir = screenshooter_snip_get_record_dir ();
  GDateTime *now = g_date_time_new_now_local ();
  gchar *stamp = g_date_time_format (now, "Recording_%Y-%m-%d_%H-%M-%S");
  gchar *path = NULL;

  if (g_mkdir_with_parents (dir, 0755) != 0 || g_access (dir, W_OK) != 0)
    {
      g_warning ("Folder %s is not writable, using ~/Videos", dir);
      g_free (dir);
      dir = g_build_filename (g_get_home_dir (), "Videos", NULL);
      g_mkdir_with_parents (dir, 0755);
    }

  for (gint i = 1; path == NULL || g_file_test (path, G_FILE_TEST_EXISTS); i++)
    {
      gchar *name = i == 1 ? g_strdup_printf ("%s.%s", stamp, extension)
                           : g_strdup_printf ("%s_%d.%s", stamp, i, extension);
      g_free (path);
      path = g_build_filename (dir, name, NULL);
      g_free (name);
    }

  g_date_time_unref (now);
  g_free (stamp);
  g_free (dir);
  return path;
}

static void
set_string (GstElement *pipeline, const gchar *name, const gchar *property, const gchar *value)
{
  GstElement *element = gst_bin_get_by_name (GST_BIN (pipeline), name);

  g_object_set (element, property, value, NULL);
  gst_object_unref (element);
}

#define AUDIO_CONVERT "queue ! audioconvert ! audioresample ! audio/x-raw,rate=48000,channels=2"

static GstElement *
build_pipeline (Recorder *r, gboolean mic, gboolean sound, GError **error)
{
  const Codec *mp4 = mp4_video ();
  const Codec *video = mp4 ? mp4 : FIRST (vp_codecs);
  const Codec *audio = NULL;
  GString *d;
  GstElement *pipeline;

  if (video == NULL)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                           "No H.264, VP9, MPEG-4 or VP8 encoder found in GStreamer");
      return NULL;
    }

  if (mic || sound)
    {
      audio = mp4 ? FIRST (mp4_audio) : FIRST (webm_audio);
      if (audio == NULL)
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                               "No audio encoder found in GStreamer");
          return NULL;
        }
    }

  d = g_string_new (NULL);
  g_string_printf (d,
    "ximagesrc use-damage=false show-pointer=true startx=%d starty=%d endx=%d endy=%d"
    " ! video/x-raw,framerate=30/1 ! queue ! videoconvert ! video/x-raw,format=I420"
    " ! queue ! %s ! queue ! %s",
    r->area.x, r->area.y,
    r->area.x + r->area.width - 1, r->area.y + r->area.height - 1,
    video->chain,
    mp4 ? "mp4mux name=mux faststart=true" : "webmmux name=mux");
  g_string_append (d, " ! filesink name=out");

  if (audio != NULL)
    {
      /* audiorate evens out timestamp jumps, which vorbisenc would reject */
      if (mic && sound)
        g_string_append (d, " audiomixer name=mix latency=200000000"
                            " ! audioconvert ! audiorate name=rate");
      else
        g_string_append (d, mic ? " pulsesrc ! " AUDIO_CONVERT " ! audiorate name=rate"
                                : " pulsesrc name=speakers ! " AUDIO_CONVERT " ! audiorate name=rate");
      g_string_append_printf (d, " ! audioconvert ! %s ! queue ! mux.", audio->chain);
      if (mic && sound)
        g_string_append (d, " pulsesrc name=speakers ! " AUDIO_CONVERT " ! mix."
                            " pulsesrc ! " AUDIO_CONVERT " ! mix.");
    }

  pipeline = gst_parse_launch (d->str, error);
  g_string_free (d, TRUE);
  if (pipeline == NULL || *error != NULL)
    {
      g_clear_object (&pipeline);
      return NULL;
    }

  r->path = new_video_path (mp4 ? "mp4" : "webm");
  set_string (pipeline, "out", "location", r->path);
  if (sound)
    {
      gchar *source = system_audio_source ();
      set_string (pipeline, "speakers", "device", source);
      g_free (source);
    }

  return pipeline;
}

static void
quit_recorder (Recorder *r)
{
  if (r->lock >= 0)
    close (r->lock);
  r->lock = -1;
  gtk_main_quit ();
}

static void
show_error (const gchar *message)
{
  GtkWidget *dialog = gtk_message_dialog_new (NULL, 0, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE,
                                              "%s", _("Screen recording failed"));

  gtk_message_dialog_format_secondary_text (GTK_MESSAGE_DIALOG (dialog), "%s", message);
  gtk_dialog_run (GTK_DIALOG (dialog));
  gtk_widget_destroy (dialog);
}

static void
hide_all (Recorder *r)
{
  gtk_widget_hide (r->bar);
  for (gint i = 0; i < 4; i++)
    gtk_widget_hide (r->border[i]);
}

/* The file is complete (error == NULL) or the recording broke down */
static void
finish (Recorder *r, const gchar *error)
{
  if (r->timer)
    g_source_remove (r->timer);
  if (r->watchdog)
    g_source_remove (r->watchdog);
  if (r->bus_watch)
    g_source_remove (r->bus_watch);
  r->timer = r->watchdog = r->bus_watch = 0;

  gst_element_set_state (r->pipeline, GST_STATE_NULL);
  gst_object_unref (r->pipeline);
  r->pipeline = NULL;
  hide_all (r);
  close (r->lock);
  r->lock = -1;

  if (error == NULL)
    {
      /* quits the main loop once the notification is gone */
      screenshooter_snip_notify_saved (r->path, "video-x-generic",
                                       _("Screen recording saved"), _("View video"));
    }
  else
    {
      show_error (error);
      gtk_main_quit ();
    }
}

static gboolean
cb_bus (GstBus *bus, GstMessage *message, gpointer data)
{
  Recorder *r = data;

  if (GST_MESSAGE_TYPE (message) == GST_MESSAGE_EOS)
    {
      r->bus_watch = 0;
      finish (r, NULL);
      return G_SOURCE_REMOVE;
    }
  else if (GST_MESSAGE_TYPE (message) == GST_MESSAGE_ERROR)
    {
      GError *error = NULL;

      gchar *debug = NULL;

      gst_message_parse_error (message, &error, &debug);
      g_warning ("%s: %s", error->message, debug ? debug : "");
      g_free (debug);
      r->bus_watch = 0;
      finish (r, error->message);
      g_error_free (error);
      return G_SOURCE_REMOVE;
    }

  return G_SOURCE_CONTINUE;
}

static gboolean
cb_watchdog (gpointer data)
{
  Recorder *r = data;

  r->watchdog = 0;
  finish (r, "GStreamer did not finish the file in time");
  return G_SOURCE_REMOVE;
}

static void
stop (Recorder *r)
{
  if (r->pipeline == NULL)
    {
      /* nothing recorded yet; after a recording only the notification waits */
      if (r->path == NULL)
        {
          hide_all (r);
          quit_recorder (r);
        }
    }
  else if (!r->stopping)
    {
      /* end-of-stream lets the muxer finish the file properly */
      r->stopping = TRUE;
      gst_element_send_event (r->pipeline, gst_event_new_eos ());
      r->watchdog = g_timeout_add_seconds (20, cb_watchdog, r);
    }
}

static gboolean
cb_signal (gpointer data)
{
  stop (data);
  return G_SOURCE_CONTINUE;
}

static void
set_collapsed (Recorder *r, gboolean collapsed)
{
  gint width;

  if (collapsed == gtk_widget_get_visible (r->handle))
    return;

  gtk_widget_set_visible (r->frame, !collapsed);
  gtk_widget_set_visible (r->handle, collapsed);
  gtk_window_resize (GTK_WINDOW (r->bar), 1, 1);
  if (collapsed)
    width = 120;
  else
    gtk_widget_get_preferred_width (r->frame, NULL, &width);
  gtk_window_move (GTK_WINDOW (r->bar),
                   r->monitor.x + (r->monitor.width - width) / 2, r->monitor.y);
}

/* Like Windows 11: collapse to a small tab at the top edge, open it again
 * while the pointer is on it. */
static void
update_collapsed (Recorder *r)
{
  GdkDisplay *display = gdk_display_get_default ();
  GdkDevice *pointer = gdk_seat_get_pointer (gdk_display_get_default_seat (display));
  GdkRectangle bar;
  gint x, y;

  gdk_device_get_position (pointer, NULL, &x, &y);
  gtk_window_get_position (GTK_WINDOW (r->bar), &bar.x, &bar.y);
  gtk_window_get_size (GTK_WINDOW (r->bar), &bar.width, &bar.height);

  if (x >= bar.x && x < bar.x + bar.width && y >= bar.y && y < bar.y + bar.height)
    {
      r->last_hover = g_get_monotonic_time ();
      set_collapsed (r, FALSE);
    }
  else if (g_get_monotonic_time () - r->last_hover > 1500 * G_TIME_SPAN_MILLISECOND)
    set_collapsed (r, TRUE);
}

static gboolean
cb_tick (gpointer data)
{
  Recorder *r = data;
  gint s = (g_get_monotonic_time () - r->started) / G_USEC_PER_SEC;
  gchar *text = g_strdup_printf ("%02d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);

  gtk_label_set_text (GTK_LABEL (r->time), text);
  g_free (text);

  /* windows opened or focused during the recording must not cover the bar */
  gdk_window_raise (gtk_widget_get_window (r->bar));
  if (r->collapsible)
    update_collapsed (r);

  return G_SOURCE_CONTINUE;
}

/* Keep the bar out of the video by moving it outside the recorded area. When
 * there is no room (full screen) it collapses to a small tab instead, so the
 * recording can always be seen and stopped. */
static void
keep_bar_out_of_video (Recorder *r)
{
  GdkDisplay *display = gdk_display_get_default ();
  GdkMonitor *monitor = gdk_display_get_primary_monitor (display);
  gint scale = gtk_widget_get_scale_factor (r->bar);
  GdkRectangle m, area, bar, unused;
  gint x, ys[3];

  gdk_monitor_get_geometry (monitor ? monitor : gdk_display_get_monitor (display, 0), &m);
  r->monitor = m;
  area.x = r->area.x / scale;
  area.y = r->area.y / scale;
  area.width = (r->area.width + scale - 1) / scale;
  area.height = (r->area.height + scale - 1) / scale;
  gtk_window_get_size (GTK_WINDOW (r->bar), &bar.width, &bar.height);
  x = m.x + (m.width - bar.width) / 2;
  ys[0] = m.y + 24;                                     /* top of the screen */
  ys[1] = area.y + area.height + 8;                     /* below the area    */
  ys[2] = m.y + m.height - bar.height - 24;             /* bottom            */

  for (gint i = 0; i < 3; i++)
    {
      bar.x = x;
      bar.y = ys[i];
      if (bar.y + bar.height <= m.y + m.height && !gdk_rectangle_intersect (&bar, &area, &unused))
        {
          gtk_window_move (GTK_WINDOW (r->bar), bar.x, bar.y);
          return;
        }
    }

  r->collapsible = TRUE;
  r->last_hover = g_get_monotonic_time ();
  gtk_window_move (GTK_WINDOW (r->bar), x, m.y);
}

static void
start (Recorder *r)
{
  gboolean mic = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (r->mic));
  gboolean sound = gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (r->sound));
  GError *error = NULL;
  GstBus *bus;

  r->pipeline = build_pipeline (r, mic, sound, &error);
  if (r->pipeline == NULL)
    {
      hide_all (r);
      show_error (error->message);
      g_error_free (error);
      quit_recorder (r);
      return;
    }

  keep_bar_out_of_video (r);
  gdk_display_sync (gdk_display_get_default ());

  bus = gst_element_get_bus (r->pipeline);
  r->bus_watch = gst_bus_add_watch (bus, cb_bus, r);
  gst_object_unref (bus);
  /* failures arrive as error messages on the bus */
  gst_element_set_state (r->pipeline, GST_STATE_PLAYING);

  gtk_label_set_text (GTK_LABEL (r->start_label), _("Stop"));
  gtk_widget_set_sensitive (r->mic, FALSE);
  gtk_widget_set_sensitive (r->sound, FALSE);
  gtk_widget_set_sensitive (r->close, FALSE);
  r->started = g_get_monotonic_time ();
  r->timer = g_timeout_add (250, cb_tick, r);
}

static void
cb_start (GtkButton *button, Recorder *r)
{
  if (r->pipeline == NULL)
    start (r);
  else
    stop (r);
}

static void
cb_close (GtkButton *button, Recorder *r)
{
  stop (r);
}

static void
cb_audio_toggled (GtkToggleButton *button, gpointer mic)
{
  gboolean on = gtk_toggle_button_get_active (button);
  const gchar *icon = mic
    ? (on ? "microphone-sensitivity-high-symbolic" : "microphone-sensitivity-muted-symbolic")
    : (on ? "audio-volume-high-symbolic" : "audio-volume-muted-symbolic");

  gtk_button_set_image (GTK_BUTTON (button),
                        gtk_image_new_from_icon_name (icon, GTK_ICON_SIZE_BUTTON));
}

static GtkWidget *
audio_button (GtkWidget *box, gboolean mic, const gchar *tooltip)
{
  GtkWidget *b = gtk_toggle_button_new ();

  gtk_button_set_always_show_image (GTK_BUTTON (b), TRUE);
  gtk_widget_set_tooltip_text (b, tooltip);
  g_signal_connect (b, "toggled", G_CALLBACK (cb_audio_toggled), GINT_TO_POINTER (mic));
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (b), !mic);   /* mic starts muted */
  cb_audio_toggled (GTK_TOGGLE_BUTTON (b), GINT_TO_POINTER (mic));
  gtk_box_pack_start (GTK_BOX (box), b, FALSE, FALSE, 0);
  return b;
}

/* red tab with a black edge: "recording" */
static gboolean
cb_handle_draw (GtkWidget *widget, cairo_t *cr, gpointer data)
{
  gint w = gtk_widget_get_allocated_width (widget);
  gint h = gtk_widget_get_allocated_height (widget);

  cairo_set_source_rgb (cr, 0, 0, 0);
  cairo_paint (cr);
  cairo_set_source_rgb (cr, 0.91, 0.07, 0.14);
  cairo_rectangle (cr, 2, 2, w - 4, h - 4);
  cairo_fill (cr);
  return TRUE;
}

static void
build_bar (Recorder *r)
{
  GtkWidget *frame = gtk_event_box_new ();
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  GtkWidget *content = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  GtkCssProvider *css = gtk_css_provider_new ();

  gtk_css_provider_load_from_data (css,
    "#snipbarwindow { background: #2c2c2c; }"
    "#snipbar label { color: #fff; }"
    "#snipbar button.record { background: #9be7ff; }"
    "#snipbar button.record label, #snipbar button.record image { color: #000; }",
    -1, NULL);
  gtk_style_context_add_provider_for_screen (gdk_screen_get_default (), GTK_STYLE_PROVIDER (css),
                                             GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
  g_object_unref (css);

  r->bar = gtk_window_new (GTK_WINDOW_POPUP);
  gtk_widget_set_name (r->bar, "snipbarwindow");
  gtk_widget_set_name (frame, "snipbar");

  r->start = gtk_button_new ();
  gtk_style_context_add_class (gtk_widget_get_style_context (r->start), "record");
  r->start_label = gtk_label_new (_("Start"));
  gtk_box_pack_start (GTK_BOX (content),
    gtk_image_new_from_icon_name ("media-record-symbolic", GTK_ICON_SIZE_BUTTON), FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (content), r->start_label, FALSE, FALSE, 0);
  gtk_container_add (GTK_CONTAINER (r->start), content);
  gtk_box_pack_start (GTK_BOX (box), r->start, FALSE, FALSE, 0);
  g_signal_connect (r->start, "clicked", G_CALLBACK (cb_start), r);

  r->time = gtk_label_new ("00:00:00");
  gtk_box_pack_start (GTK_BOX (box), r->time, FALSE, FALSE, 8);
  r->mic = audio_button (box, TRUE, _("Microphone"));
  r->sound = audio_button (box, FALSE, _("System audio"));

  r->close = gtk_button_new_from_icon_name ("window-close-symbolic", GTK_ICON_SIZE_BUTTON);
  g_signal_connect (r->close, "clicked", G_CALLBACK (cb_close), r);
  gtk_box_pack_start (GTK_BOX (box), r->close, FALSE, FALSE, 0);

  /* GtkEventBox ignores CSS padding: keep the buttons off the black border */
  gtk_container_set_border_width (GTK_CONTAINER (box), 6);
  gtk_container_add (GTK_CONTAINER (frame), box);

  r->frame = frame;
  r->handle = gtk_drawing_area_new ();
  gtk_widget_set_size_request (r->handle, 120, 10);
  gtk_widget_set_no_show_all (r->handle, TRUE);
  g_signal_connect (r->handle, "draw", G_CALLBACK (cb_handle_draw), NULL);

  content = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_box_pack_start (GTK_BOX (content), r->frame, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (content), r->handle, FALSE, FALSE, 0);
  gtk_container_add (GTK_CONTAINER (r->bar), content);
}

static gboolean
cb_border_draw (GtkWidget *widget, cairo_t *cr, gpointer data)
{
  const double dashes[] = { 8, 5 };
  gint w = gtk_widget_get_allocated_width (widget);
  gint h = gtk_widget_get_allocated_height (widget);

  cairo_set_source_rgb (cr, 0, 0, 0);
  cairo_paint (cr);
  cairo_set_source_rgb (cr, 1, 1, 1);
  cairo_set_dash (cr, dashes, 2, 0);
  cairo_set_line_width (cr, MIN (w, h));
  cairo_move_to (cr, w > h ? 0 : w / 2.0, w > h ? h / 2.0 : 0);
  cairo_line_to (cr, w > h ? w : w / 2.0, w > h ? h / 2.0 : h);
  cairo_stroke (cr);
  return TRUE;
}

/* Four thin windows just outside the area, so they are not recorded */
static void
build_border (Recorder *r)
{
  gint scale = gtk_widget_get_scale_factor (r->bar);
  gint x = r->area.x / scale, y = r->area.y / scale;
  gint w = (r->area.width + scale - 1) / scale, h = (r->area.height + scale - 1) / scale;
  GdkRectangle sides[4] = {
    { x - 2, y - 2, w + 4, 2 }, { x - 2, y + h, w + 4, 2 },
    { x - 2, y, 2, h },         { x + w, y, 2, h },
  };

  for (gint i = 0; i < 4; i++)
    {
      r->border[i] = gtk_window_new (GTK_WINDOW_POPUP);
      gtk_widget_set_app_paintable (r->border[i], TRUE);
      g_signal_connect (r->border[i], "draw", G_CALLBACK (cb_border_draw), NULL);
      gtk_window_move (GTK_WINDOW (r->border[i]), sides[i].x, sides[i].y);
      gtk_window_resize (GTK_WINDOW (r->border[i]), sides[i].width, sides[i].height);
    }
}

void
screenshooter_record_run (const GdkRectangle *area)
{
  static Recorder r;     /* used by callbacks until the process exits */
  gchar *pid;
  guint signals[3];

  r.area = *area;
  r.area.width &= ~1;    /* H.264 with yuv420p needs even sizes */
  r.area.height &= ~1;
  if (r.area.width < 2 || r.area.height < 2)
    return;

  r.lock = take_lock ();
  if (r.lock < 0)
    return;

  signals[0] = g_unix_signal_add (SIGUSR1, cb_signal, &r);
  signals[1] = g_unix_signal_add (SIGINT, cb_signal, &r);
  signals[2] = g_unix_signal_add (SIGTERM, cb_signal, &r);
  pid = g_strdup_printf ("%d\n", getpid ());
  if (ftruncate (r.lock, 0) != 0 || write (r.lock, pid, strlen (pid)) < 0)
    g_warning ("Unable to write the lock file");
  g_free (pid);

  gst_init (NULL, NULL);
  build_bar (&r);
  build_border (&r);
  for (gint i = 0; i < 4; i++)
    gtk_widget_show (r.border[i]);
  gtk_widget_show_all (r.bar);
  {
    GdkDisplay *display = gdk_display_get_default ();
    GdkMonitor *monitor = gdk_display_get_primary_monitor (display);
    GdkRectangle m;
    gint w;

    gdk_monitor_get_geometry (monitor ? monitor : gdk_display_get_monitor (display, 0), &m);
    gtk_window_get_size (GTK_WINDOW (r.bar), &w, NULL);
    gtk_window_move (GTK_WINDOW (r.bar), m.x + (m.width - w) / 2, m.y + 24);
  }

  gtk_main ();

  for (guint i = 0; i < 3; i++)
    g_source_remove (signals[i]);
}
