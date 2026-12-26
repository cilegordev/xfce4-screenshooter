#ifndef __HAVE_SNIP_H__
#define __HAVE_SNIP_H__

#include <gtk/gtk.h>

/* Shows the Snipping Tool like overlay. Returns the chosen image,
 * or NULL if the user cancelled. In video mode it returns NULL and sets
 * record_area (screen pixels) to the area chosen for recording. */
GdkPixbuf *screenshooter_snip_run        (gint delay, gboolean show_mouse,
                                          GdkRectangle *record_area);

/* Folder chosen in Preferences, ~/Pictures by default. Free with g_free(). */
gchar     *screenshooter_snip_get_dir    (void);
void       screenshooter_snip_set_dir    (const gchar *dir);

/* Same for screen recordings, ~/Videos by default. */
gchar     *screenshooter_snip_get_record_dir (void);
void       screenshooter_snip_set_record_dir (const gchar *dir);

/* Saves the image as a PNG in that folder. Returns the path (g_free it),
 * or NULL on failure. */
gchar     *screenshooter_snip_save       (GdkPixbuf *image);

/* Plays the shutter sound and shows a "Screenshot taken" notification with a
 * button that opens the file. */
void       screenshooter_snip_notify     (const gchar *path);

/* The notification alone, also used for recordings. */
void       screenshooter_snip_notify_saved (const gchar *path, const gchar *icon,
                                            const gchar *title, const gchar *button);

/* Puts the image on the clipboard and keeps serving it until another
 * owner takes the clipboard over and the notification is gone. Blocks. */
void       screenshooter_snip_clipboard  (GdkPixbuf *image);

#endif
