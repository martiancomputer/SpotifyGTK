/*
 * smooth_scroll.h — animated mouse-wheel scrolling for any GtkScrolledWindow.
 *
 * Dragging a scrollbar moves its adjustment continuously, one position per
 * frame. A mouse wheel delivers discrete notches that GtkScrolledWindow applies
 * as instantaneous jumps. The difference is visible: the same view feels smooth
 * under the scrollbar and steppy under the wheel.
 *
 * This treats a notch as a destination rather than a displacement and eases
 * toward it per frame, so both inputs produce the same motion.
 *
 * Touchpads are left to GTK. Their deltas are already continuous and GTK's own
 * handling has kinetic follow-through, which this would fight.
 */

#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

/* Prefer this constructor for app-owned scrollable surfaces. */
GtkWidget *spotifygtk_smooth_scroll_new (GtkOrientation orientation);

/* External scrollbars and zoom overflow share the normal wheel behaviour. */
void spotifygtk_smooth_scroll_bind_bar (GtkScrolledWindow *scroller, GtkScrollbar *bar);
void spotifygtk_smooth_scroll_bind_overflow (GtkWidget *host,
                                             GtkAdjustment *horizontal,
                                             GtkAdjustment *vertical);

/* Animate to an already calculated destination without reporting wheel intent. */
void spotifygtk_smooth_scroll_to (GtkScrolledWindow *scroller, double destination);

/*
 * Attach to `scroller`. `orientation` is the axis that actually scrolls:
 * VERTICAL for an ordinary list or grid, HORIZONTAL for a shelf.
 *
 * A horizontal target also captures the vertical wheel, because a wheel only
 * ever reports dy and a shelf would otherwise ignore it entirely.
 *
 * The event is consumed only while that axis can still move, so a scroller
 * nested in another one hands the wheel back at its ends instead of trapping
 * it. Repeated calls reuse the existing setup; state dies with the widget.
 */
void spotifygtk_smooth_scroll_attach (GtkScrolledWindow *scroller,
                                      GtkOrientation     orientation);
/* A virtual list with tall section headings can make large anchor
 * corrections. Direct mouse/keyboard input and unmap explicitly take over. */
void spotifygtk_smooth_scroll_set_variable_rows (GtkScrolledWindow *scroller);

/* Return the destination of an active scroll animation. Consumers such as a
 * virtualised list can use this to prepare the rows the viewport is moving
 * toward instead of trying to reconstruct intent from eased adjustment
 * updates. FALSE means there is no pending animated target. */
gboolean spotifygtk_smooth_scroll_get_target (GtkScrolledWindow *scroller,
                                              gdouble           *target);

/* Drop an in-flight wheel target before programmatic navigation changes the
 * contents of a scroller. Does not otherwise move its adjustment. */
void spotifygtk_smooth_scroll_cancel (GtkScrolledWindow *scroller);

/* Observe a destination requested by wheel, keyboard or touchpad input. Layout and
 * interpolation never call this observer. Owner is weakly held. */
typedef void (*SpotifyGtkScrollIntentFunc) (GtkScrolledWindow *scroller,
                                             double destination, double delta,
                                             gpointer owner);
void spotifygtk_smooth_scroll_set_intent_observer (GtkScrolledWindow *scroller,
                                                    SpotifyGtkScrollIntentFunc observer,
                                                    GObject *owner);

/* Time-based edge scrolling while reordering either list. */
gboolean spotifygtk_drag_scroll_edge (GtkWidget *view, GdkFrameClock *clock,
                                     GtkAdjustment *adj, double y, gint64 *last_frame);

G_END_DECLS
