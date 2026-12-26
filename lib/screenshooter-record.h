#ifndef __HAVE_RECORD_H__
#define __HAVE_RECORD_H__

#include <gtk/gtk.h>

/* Whether GStreamer has what is needed to record the screen. */
gboolean screenshooter_record_available    (void);

/* If a recorder is already running, tell it to stop (or to close its bar)
 * and return TRUE. */
gboolean screenshooter_record_stop_running (void);

/* Shows the small recording bar for area (in screen pixels) and blocks until
 * the recording is saved or cancelled. */
void     screenshooter_record_run          (const GdkRectangle *area);

#endif
