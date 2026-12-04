// SPDX-FileCopyrightText: 2021 Stiliyan Varbanov <https://www.fiverr.com/stilvar>
// SPDX-FileCopyrightText: 2022-2025 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: LGPL-3.0-or-later

/*
 * A Dial widget for GTK-4 similar to GtkScale.
 * 2021 Stiliyan Varbanov www.fiverr.com/stilvar
 */

#include <stdlib.h>
#include <glib-2.0/glib.h>
#include <glib-object.h>
#include <cairo/cairo.h>
#include <stdio.h>
#include <graphene-1.0/graphene.h>

#include <math.h>

#include "gtkdial.h"
#include "glow.h"
#include "db.h"
#include "peak-tracker.h"

#define DIAL_MIN_WIDTH 50
#define DIAL_MAX_WIDTH 70

static int set_value(GtkDial *dial, double newval);
static int set_level(GtkDial *dial, double newlevel);

static void gtk_dial_set_property(
  GObject      *object,
  guint         prop_id,
  const GValue *value,
  GParamSpec   *pspec
);

static void gtk_dial_get_property(
  GObject    *object,
  guint       prop_id,
  GValue     *value,
  GParamSpec *pspec
);

static void gtk_dial_move_slider(GtkDial *dial, GtkScrollType scroll);

static void gtk_dial_drag_gesture_begin(
  GtkGestureDrag *gesture,
  double          offset_x,
  double          offset_y,
  GtkDial        *dial
);

static void gtk_dial_drag_gesture_update(
  GtkGestureDrag *gesture,
  double          offset_x,
  double          offset_y,
  GtkDial        *dial
);

static void gtk_dial_drag_gesture_end(
  GtkGestureDrag *gesture,
  double          offset_x,
  double          offset_y,
  GtkDial        *dial
);

static void gtk_dial_click_gesture_pressed(
  GtkGestureClick *gesture,
  int              n_press,
  double           x,
  double           y,
  GtkDial         *dial
);

static gboolean gtk_dial_scroll_controller_scroll(
  GtkEventControllerScroll *scroll,
  double                    dx,
  double                    dy,
  GtkDial                  *dial
);

static void gtk_dial_dispose(GObject *o);

typedef enum {
  GRAB_NONE,
  GRAB_SLIDER
} e_grab;

enum {
  PROP_0,
  PROP_ADJUSTMENT,
  PROP_ROUND_DIGITS,
  PROP_ZERO_DB,
  PROP_OFF_DB,
  PROP_IS_LINEAR,
  PROP_TAPER,
  PROP_CAN_CONTROL,
  PROP_PEAK_HOLD,
  PROP_LEVEL,
  PROP_SHOW_LEVEL,
  PROP_SHOW_VALUE,
  LAST_PROP
};

enum {
  SIGNAL_0,
  VALUE_CHANGED,
  MOVE_SLIDER,
  LAST_SIGNAL
};

static guint signals[LAST_SIGNAL];
static GParamSpec *properties[LAST_PROP];

struct _GtkDial {
  GtkWidget parent_instance;
  GtkAdjustment *adj;       // for value (gain setting)
  GtkAdjustment *level_adj; // for level metering (dB scale)

  GtkGesture *drag_gesture, *click_gesture;
  GtkEventController *scroll_controller;
  e_grab grab;
  double dvalp;

  int round_digits;
  double zero_db;
  double off_db;
  gboolean is_linear;
  int taper;
  gboolean can_control;

  int properties_updated;

  // linear taper breakpoints array
  double *taper_breakpoints;
  double *taper_outputs;
  int taper_breakpoints_count;

  // when set, the dial only takes these values: set_value() snaps to
  // the nearest entry and stepping moves through the entries
  double *valid_values;
  int valid_values_count;

  // level meter colour breakpoints array
  const int *level_breakpoints;
  const double *level_colours;
  int level_breakpoints_count;

  // cached static layer (background, value arc, knob, focus ring)
  cairo_surface_t *static_cache;
  int static_cache_valid;

  // variables derived from the widget's dynamic properties (size and
  // configuration, excluding the value)
  int    dim;
  double w;
  double h;
  double radius;
  double slider_thickness;
  double knob_radius;
  double slider_radius;
  double background_radius;
  double cx;
  double cy;
  double zero_db_x;
  double zero_db_y;
  double *level_breakpoint_angles;

  // pango resources for displaying the peak value
  PangoLayout *peak_layout;
  PangoFontDescription *peak_font_desc;

  // variables derived from the dial value (gain setting)
  double valp;
  double angle;
  double slider_cx;
  double slider_cy;

  // level metering (separate from value)
  double level;           // current signal level in dB
  double level_valp;      // normalised level position (0-1)
  double level_angle;     // angle for level arc
  gboolean show_level;    // whether to show level meter
  gboolean show_value;    // whether to show value arc (defaults TRUE)

  // peak tracking (applies to level, not value)
  double peak_angle;

  // value history for displaying peak
  struct peak_tracker peak_tracker;
};

G_DEFINE_TYPE(GtkDial, gtk_dial, GTK_TYPE_WIDGET)

static void dial_snapshot(GtkWidget *widget, GtkSnapshot *snapshot);
static void dial_measure(
  GtkWidget      *widget,
  GtkOrientation  orientation,
  int             for_size,
  int            *minimum,
  int            *natural,
  int            *minimum_baseline,
  int            *natural_baseline
);

#define add_slider_binding(w_class, binding_set, keyval, mask, scroll) \
  gtk_widget_class_add_binding_signal(w_class,       \
                                      keyval, mask,  \
                                      "move-slider", \
                                      "(i)", scroll)

// BEGIN SECTION HELPERS

#define TOTAL_ROTATION_DEGREES 290
#define TOTAL_ROTATION (2 * M_PI * TOTAL_ROTATION_DEGREES / 360)
#define ANGLE_START (-M_PI / 2 - TOTAL_ROTATION / 2)
#define ANGLE_END (-M_PI / 2 + TOTAL_ROTATION / 2)

#define DRAG_FACTOR 0.5

// level arc colour fade: segment size and the overlap between segments
#define FADE_STEP (2 * M_PI / 360 * 2)
#define FADE_OVERLAP (2 * M_PI / 360 * 0.5)

// convert val from mn..mx to 0..1 with clamp
static double calc_valp(double val, double mn, double mx) {
  if (val <= mn)
    return 0.0;
  if (val >= mx)
    return 1.0;

  return (val - mn) / (mx - mn);
}

static double taper_linear(double val, double *bp, double *out, int count) {
  if (count < 3)
    return val;

  if (val <= bp[0])
    return out[0];

  for (int i = 0; i < count - 1; i++) {
    if (val > bp[i + 1])
      continue;

    double scale = (out[i + 1] - out[i]) / (bp[i + 1] - bp[i]);
    return out[i] + scale * (val - bp[i]);
  }

  return out[count - 1];
}

static double taper_log(double val) {

  // 10^(val - 1) converts it to 0.1..1 with a nice curve
  val = pow(10, val - 1);

  // convert to 0..1 again
  return (val - 0.1) / 0.9;
}

// calc_taper_adj: calculate taper using a specific adjustment's range
// use_linear_conversion: apply is_linear conversion (only for value, not level)
static double calc_taper_adj(
  GtkDial       *dial,
  GtkAdjustment *adj,
  double         val,
  gboolean       use_linear_conversion
) {
  double mn = gtk_adjustment_get_lower(adj);
  double mx = gtk_adjustment_get_upper(adj);
  double off_db = gtk_dial_get_off_db(dial);

  if (use_linear_conversion && gtk_dial_get_is_linear(dial)) {
    val = linear_value_to_cdb(val, mn, mx, -8000, 1200) / 100.0;
    mn = -60;
    mx = 12;
  }

  // if off_db is set, then values below it are considered as
  // almost-silence, so we clamp them to 0.01
  // only apply this for level display (not for value taper)
  if (!use_linear_conversion && off_db > mn) {
    if (val <= mn)
      val = 0;
    else if (val <= off_db)
      val = 0.01;
    else
      val = calc_valp(val, off_db, mx) * 0.99 + 0.01;
  } else {
    val = calc_valp(val, mn, mx);
  }

  if (dial->taper == GTK_DIAL_TAPER_LINEAR)
    return taper_linear(
      val,
      dial->taper_breakpoints,
      dial->taper_outputs,
      dial->taper_breakpoints_count
    );

  if (dial->taper == GTK_DIAL_TAPER_LOG)
    return taper_log(val);

  g_warning("Invalid taper value: %d", dial->taper);

  return val;
}

// calc_taper: calculate taper for value using dial->adj
static double calc_taper(GtkDial *dial, double val) {
  return calc_taper_adj(dial, dial->adj, val, TRUE);
}

static double calc_val(double valp, double mn, double mx) {
  return (mx - mn) * valp + mn;
}

/* Where the drawing sits relative to the radius: the arcs are stroked
 * about the slider radius, half the slider thickness inside it, and
 * the ticks straddle the arcs out to the background radius.
 */
#define ARC_RATIO  (1.0 - 1.0 / 2.2 / 2)
#define TICK_RATIO (ARC_RATIO + 1.0 / 2.2 / 4)

/* Half the widest stroke drawn on each: the value arc, the level
 * blur, which is only on the slider arc when there is no value to
 * show, and a tick.
 */
#define ARC_STROKE   2.0
#define LEVEL_STROKE 3.0
#define TICK_STROKE  1.0

/* How far, in pixels, the drawing reaches from the centre in each
 * direction. The arc sweeps through straight up and out to both
 * sides, so it sets those; below the centre it stops where the sweep
 * opens out. The ticks, at zero dB and at each end of the sweep,
 * stick out past the arc but only in their own direction.
 */
struct dial_reach {
  double up, down, side;
};

static void add_tick_reach(
  struct dial_reach *reach,
  double             radius,
  double             angle
) {
  double tick = radius * TICK_RATIO + TICK_STROKE;
  double x = fabs(cos(angle)) * tick;
  double y = sin(angle) * tick;

  if (x > reach->side)
    reach->side = x;
  if (-y > reach->up)
    reach->up = -y;
  if (y > reach->down)
    reach->down = y;
}

static struct dial_reach dial_get_reach(GtkDial *dial, double radius) {
  struct dial_reach reach;

  // the arc the marks are stroked about, and the outermost of them
  double ring = radius * ARC_RATIO;
  double arc = ring + ARC_STROKE;

  /* A level-only dial draws a shadow arc half the slider thickness
   * wide about the background radius, which takes it out to the full
   * radius on all but the smallest dials.
   */
  if (dial->show_level && !dial->show_value) {
    if (radius > ring + LEVEL_STROKE) {
      ring = radius * TICK_RATIO;
      arc = radius;
    } else {
      arc = ring + LEVEL_STROKE;
    }
  }

  reach.up = arc;
  reach.side = arc;

  // the sweep's ends, plus the round cap drawn on them
  reach.down = sin(ANGLE_END) * ring + (arc - ring);

  add_tick_reach(&reach, radius, ANGLE_START);
  add_tick_reach(&reach, radius, ANGLE_END);

  double zero_db = gtk_dial_get_zero_db(dial);

  // the taper needs the adjustment, which a dial may not have yet
  if (dial->adj && zero_db != -G_MAXDOUBLE)
    add_tick_reach(
      &reach, radius,
      calc_val(calc_taper(dial, zero_db), ANGLE_START, ANGLE_END)
    );

  return reach;
}

/* The largest radius whose drawing fits in the given space. Which
 * mark is outermost changes with the radius, so close in on it rather
 * than inverting the reach.
 */
static double dial_radius_for_size(GtkDial *dial, double w, double h) {
  double lo = 0, hi = DIAL_MAX_WIDTH / 2.0;

  for (int i = 0; i < 24; i++) {
    double mid = (lo + hi) / 2;
    struct dial_reach reach = dial_get_reach(dial, mid);

    if (reach.side * 2 <= w && reach.up + reach.down <= h)
      lo = mid;
    else
      hi = mid;
  }

  return lo;
}

static int update_dial_properties(GtkDial *dial) {

  int dim = !gtk_widget_is_sensitive(GTK_WIDGET(dial)) && dial->can_control;
  if (dial->dim != dim)
    dial->static_cache_valid = 0;
  dial->dim = dim;

  // the rest of the values only depend on the widget size and
  // configuration
  double width = gtk_widget_get_width(GTK_WIDGET(dial));
  double height = gtk_widget_get_height(GTK_WIDGET(dial));

  if (dial->w == width && dial->h == height && !dial->properties_updated)
    return 0;

  dial->w = width;
  dial->h = height;
  dial->properties_updated = 0;

  /* Fit the drawing to the space by how far it reaches rather than by
   * its radius, so that the marks touch the edges of the allocation
   * instead of floating inside it.
   */
  dial->radius = dial_radius_for_size(dial, width, height);

  struct dial_reach reach = dial_get_reach(dial, dial->radius);

  // centre what is drawn in whatever space is left over
  dial->cx = dial->w / 2;
  dial->cy = (dial->h - reach.up - reach.down) / 2.0 + reach.up;

  dial->slider_thickness = dial->radius / 2.2;
  dial->knob_radius = dial->radius - dial->slider_thickness;
  dial->slider_radius = dial->radius - dial->slider_thickness / 2;
  dial->background_radius = dial->slider_radius + dial->slider_thickness / 4;

  // calculate zero_db marker position
  double zero_db = gtk_dial_get_zero_db(dial);

  if (zero_db != -G_MAXDOUBLE) {
    double zero_db_valp = calc_taper(dial, zero_db);
    double zero_db_angle = calc_val(zero_db_valp, ANGLE_START, ANGLE_END);

    dial->zero_db_x = cos(zero_db_angle) * dial->slider_radius + dial->cx;
    dial->zero_db_y = sin(zero_db_angle) * dial->slider_radius + dial->cy;
  }

  // init pango layout for peak value
  if (dial->peak_layout)
    g_object_unref(dial->peak_layout);
  if (dial->peak_font_desc)
    pango_font_description_free(dial->peak_font_desc);

  PangoContext *context = gtk_widget_create_pango_context(GTK_WIDGET(dial));
  dial->peak_layout = pango_layout_new(context);
  dial->peak_font_desc = pango_context_get_font_description(context);
  int size = pango_font_description_get_size(dial->peak_font_desc) * 0.6;
  dial->peak_font_desc = pango_font_description_copy(dial->peak_font_desc);
  pango_font_description_set_size(dial->peak_font_desc, size);
  pango_layout_set_font_description(dial->peak_layout, dial->peak_font_desc);
  g_object_unref(context);

  // calculate level meter breakpoint angles using level_adj (dB range)
  if (dial->level_breakpoint_angles)
    free(dial->level_breakpoint_angles);

  if (dial->level_breakpoints_count) {
    dial->level_breakpoint_angles = malloc(
      dial->level_breakpoints_count * sizeof(double)
    );
    for (int i = 0; i < dial->level_breakpoints_count; i++) {
      double valp = calc_taper_adj(
        dial, dial->level_adj, dial->level_breakpoints[i], FALSE
      );
      dial->level_breakpoint_angles[i] =
        calc_val(valp, ANGLE_START, ANGLE_END);
    }
  }

  return 1;
}

static void update_dial_values(GtkDial *dial) {
  dial->valp = calc_taper(dial, gtk_adjustment_get_value(dial->adj));
  dial->angle = calc_val(dial->valp, ANGLE_START, ANGLE_END);
  dial->slider_cx = cos(dial->angle) * dial->slider_radius + dial->cx;
  dial->slider_cy = sin(dial->angle) * dial->slider_radius + dial->cy;
}

static void update_dial_level_values(GtkDial *dial) {
  // update level display values using level_adj (dB range)
  dial->level_valp = calc_taper_adj(dial, dial->level_adj, dial->level, FALSE);
  dial->level_angle = calc_val(dial->level_valp, ANGLE_START, ANGLE_END);

  if (!dial->peak_tracker.hold_ms)
    return;

  double peak_valp = calc_taper_adj(
    dial, dial->level_adj, dial->peak_tracker.peak, FALSE
  );
  dial->peak_angle = calc_val(peak_valp, ANGLE_START, ANGLE_END);
}

static double pdist2(double x1, double y1, double x2, double y2) {
  double dx = x2 - x1;
  double dy = y2 - y1;

  return dx * dx + dy * dy;
}

static gboolean circle_contains_point(
  double cx,
  double cy,
  double r,
  double px,
  double py
) {
  return pdist2(cx, cy, px, py) <= r * r;
}

// END SECTION HELPERS

static void gtk_dial_state_flags_changed(
  GtkWidget    *widget,
  GtkStateFlags previous_flags
) {
  GTK_DIAL(widget)->static_cache_valid = 0;
  gtk_widget_queue_draw(widget);
}

static void gtk_dial_class_init(GtkDialClass *klass) {
  GtkWidgetClass *w_class = GTK_WIDGET_CLASS(klass);
  GObjectClass *g_class = G_OBJECT_CLASS(klass);
  GtkWidgetClass *p_class = GTK_WIDGET_CLASS(gtk_dial_parent_class);

  g_class->set_property = &gtk_dial_set_property;
  g_class->get_property = &gtk_dial_get_property;
  g_class->dispose = &gtk_dial_dispose;

  w_class->size_allocate = p_class->size_allocate;
  w_class->measure = &dial_measure;
  w_class->snapshot = &dial_snapshot;
  w_class->grab_focus = p_class->grab_focus;
  w_class->focus = p_class->focus;
  w_class->state_flags_changed = &gtk_dial_state_flags_changed;

  klass->move_slider = &gtk_dial_move_slider;
  klass->value_changed = NULL;

  gtk_widget_class_set_css_name(w_class, "dial");

  /**
   * GtkDial:adjustment: (attributes org.gtk.Method.get=gtk_dial_get_adjustment org.gtk.Method.set=gtk_dial_set_adjustment)
   *
   * The GtkAdjustment that contains the current value of this dial object.
   */
  properties[PROP_ADJUSTMENT] = g_param_spec_object(
    "adjustment",
    "Adjustment",
    "The GtkAdjustment that contains the current value of this dial object",
    GTK_TYPE_ADJUSTMENT,
    G_PARAM_READWRITE | G_PARAM_CONSTRUCT
  );

  /**
   * GtkDial:round_digits: (attributes org.gtk.Method.get=gtk_dial_get_round_digits org.gtk.Method.set=gtk_dial_set_round_digits)
   *
   * Limits the number of decimal points this GtkDial will store (default 0: integers).
   */
  properties[PROP_ROUND_DIGITS] = g_param_spec_int(
    "round_digits",
    "RoundDigits",
    "Limits the number of decimal points this GtkDial will store",
    -1, 1000,
    -1,
    G_PARAM_READWRITE | G_PARAM_CONSTRUCT
  );

  /**
   * GtkDial:zero_db: (attributes org.gtk.Method.get=gtk_dial_get_zero_db org.gtk.Method.set=gtk_dial_set_zero_db)
   *
   * The zero-dB value of the dial.
   */
  properties[PROP_ZERO_DB] = g_param_spec_double(
    "zero_db",
    "ZerodB",
    "The zero-dB value of the dial",
    -G_MAXDOUBLE, G_MAXDOUBLE,
    -G_MAXDOUBLE,
    G_PARAM_READWRITE | G_PARAM_CONSTRUCT
  );

  /**
   * GtkDial:off_db: (attributes org.gtk.Method.get=gtk_dial_get_off_db org.gtk.Method.set=gtk_dial_set_off_db)
   *
   * Values above the lower value of the adjustment up to this value
   * will be considered as the minimum value + 1 (so will display as
   * just-above-zero).
   */
  properties[PROP_OFF_DB] = g_param_spec_double(
    "off_db",
    "OffdB",
    "Values up to this value will be considered as almost-silence",
    -G_MAXDOUBLE, G_MAXDOUBLE,
    -G_MAXDOUBLE,
    G_PARAM_READWRITE | G_PARAM_CONSTRUCT
  );

  /**
   * GtkDial:is_linear: (attributes org.gtk.Method.get=gtk_dial_get_is_linear org.gtk.Method.set=gtk_dial_set_is_linear)
   *
   * Whether the dial values are linear or dB.
   */
  properties[PROP_IS_LINEAR] = g_param_spec_boolean(
    "is_linear",
    "IsLinear",
    "Whether the dial values are linear or dB",
    FALSE,
    G_PARAM_READWRITE | G_PARAM_CONSTRUCT
  );

  /**
   * GtkDial:taper: (attributes org.gtk.Method.get=gtk_dial_get_taper org.gtk.Method.set=gtk_dial_set_taper)
   *
   * The taper of the dial.
   */
  properties[PROP_TAPER] = g_param_spec_int(
    "taper",
    "Taper",
    "The taper of the dial",
    GTK_DIAL_TAPER_LINEAR, GTK_DIAL_TAPER_LOG,
    GTK_DIAL_TAPER_LINEAR,
    G_PARAM_READWRITE | G_PARAM_CONSTRUCT
  );

  /**
   * GtkDial:can-control: (attributes org.gtk.Method.get=gtk_dial_get_can_control org.gtk.Method.set=gtk_dial_set_can_control)
   *
   * Whether the dial can be controlled by the user (even though it
   * might sometimes be insensitive).
   */
  properties[PROP_CAN_CONTROL] = g_param_spec_boolean(
    "can-control",
    "CanControl",
    "Whether the dial can be controlled by the user",
    TRUE,
    G_PARAM_READWRITE | G_PARAM_CONSTRUCT
  );

  /**
   * GtkDial:peak-hold: (attributes org.gtk.Method.get=gtk_dial_get_peak_hold org.gtk.Method.set=gtk_dial_set_peak_hold)
   *
   * The number of milliseconds to hold the peak value.
   */
  properties[PROP_PEAK_HOLD] = g_param_spec_int(
    "peak-hold",
    "PeakHold",
    "The number of milliseconds to hold the peak value",
    0, 1000,
    0,
    G_PARAM_READWRITE | G_PARAM_CONSTRUCT
  );

  /**
   * GtkDial:level: (attributes org.gtk.Method.get=gtk_dial_get_level org.gtk.Method.set=gtk_dial_set_level)
   *
   * The signal level for metering (in dB).
   */
  properties[PROP_LEVEL] = g_param_spec_double(
    "level",
    "Level",
    "The signal level for metering",
    -G_MAXDOUBLE, G_MAXDOUBLE,
    -80.0,
    G_PARAM_READWRITE | G_PARAM_CONSTRUCT
  );

  /**
   * GtkDial:show-level: (attributes org.gtk.Method.get=gtk_dial_get_show_level org.gtk.Method.set=gtk_dial_set_show_level)
   *
   * Whether to show the level meter.
   */
  properties[PROP_SHOW_LEVEL] = g_param_spec_boolean(
    "show-level",
    "ShowLevel",
    "Whether to show the level meter",
    FALSE,
    G_PARAM_READWRITE | G_PARAM_CONSTRUCT
  );

  /**
   * GtkDial:show-value: (attributes org.gtk.Method.get=gtk_dial_get_show_value org.gtk.Method.set=gtk_dial_set_show_value)
   *
   * Whether to show the value arc (defaults TRUE).
   */
  properties[PROP_SHOW_VALUE] = g_param_spec_boolean(
    "show-value",
    "ShowValue",
    "Whether to show the value arc",
    TRUE,
    G_PARAM_READWRITE | G_PARAM_CONSTRUCT
  );

  g_object_class_install_properties(g_class, LAST_PROP, properties);

  /**
   * GtkDial::value-changed:
   * @dial: the `GtkDial` that received the signal
   *
   * Emitted when the dial value changes.
   */
  signals[VALUE_CHANGED] = g_signal_new(
    "value-changed",
    G_TYPE_FROM_CLASS(g_class),
    G_SIGNAL_RUN_LAST,
    G_STRUCT_OFFSET(GtkDialClass, value_changed),
    NULL, NULL,
    NULL,
    G_TYPE_NONE, 0
  );

 /**
   * GtkDial::move-slider:
   * @Dial: the `GtkDial` that received the signal
   * @step: how to move the slider
   *
   * Virtual function that moves the slider.
   *
   * Used for keybindings.
   */
  signals[MOVE_SLIDER] = g_signal_new(
    "move-slider",
    G_TYPE_FROM_CLASS(g_class),
    G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION,
    G_STRUCT_OFFSET(GtkDialClass, move_slider),
    NULL, NULL,
    NULL,
    G_TYPE_NONE, 1,
    GTK_TYPE_SCROLL_TYPE
  );

  add_slider_binding(w_class, binding_set, GDK_KEY_Left, 0, GTK_SCROLL_STEP_LEFT);
  add_slider_binding(w_class, binding_set, GDK_KEY_Down, 0, GTK_SCROLL_STEP_LEFT);
  add_slider_binding(w_class, binding_set, GDK_KEY_Right, 0, GTK_SCROLL_STEP_RIGHT);
  add_slider_binding(w_class, binding_set, GDK_KEY_Up, 0, GTK_SCROLL_STEP_RIGHT);
  add_slider_binding(w_class, binding_set, GDK_KEY_Page_Up, 0, GTK_SCROLL_PAGE_RIGHT);
  add_slider_binding(w_class, binding_set, GDK_KEY_Page_Down, 0, GTK_SCROLL_PAGE_LEFT);
  add_slider_binding(w_class, binding_set, GDK_KEY_Home, 0, GTK_SCROLL_START);
  add_slider_binding(w_class, binding_set, GDK_KEY_End, 0, GTK_SCROLL_END);
}

static void gtk_dial_focus_change_cb(
  GtkEventControllerFocus *controller, GtkDial *dial
) {
  dial->static_cache_valid = 0;
  gtk_widget_queue_draw(GTK_WIDGET(dial));
}

static void gtk_dial_init(GtkDial *dial) {
  gtk_widget_set_focusable(GTK_WIDGET(dial), TRUE);

  dial->adj = NULL;

  dial->grab = GRAB_NONE;
  dial->drag_gesture = gtk_gesture_drag_new();
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(dial->drag_gesture), 0);
  g_signal_connect(
    dial->drag_gesture, "drag-begin",
    G_CALLBACK(gtk_dial_drag_gesture_begin), dial
  );
  g_signal_connect(
    dial->drag_gesture, "drag-update",
    G_CALLBACK(gtk_dial_drag_gesture_update), dial
  );
  g_signal_connect(
    dial->drag_gesture, "drag-end",
    G_CALLBACK(gtk_dial_drag_gesture_end), dial
  );
  gtk_widget_add_controller(
    GTK_WIDGET(dial), GTK_EVENT_CONTROLLER(dial->drag_gesture)
  );

  dial->click_gesture = gtk_gesture_click_new();
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(dial->click_gesture), 0);
  g_signal_connect(
    dial->click_gesture, "pressed",
    G_CALLBACK(gtk_dial_click_gesture_pressed), dial
  );
  gtk_widget_add_controller(
    GTK_WIDGET(dial), GTK_EVENT_CONTROLLER(dial->click_gesture)
  );
  gtk_gesture_group(dial->click_gesture, dial->drag_gesture);

  dial->scroll_controller = gtk_event_controller_scroll_new(
    GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES
  );
  g_signal_connect(
    dial->scroll_controller, "scroll",
    G_CALLBACK(gtk_dial_scroll_controller_scroll), dial
  );
  gtk_widget_add_controller(GTK_WIDGET(dial), dial->scroll_controller);

  GtkEventController *controller = gtk_event_controller_focus_new();
  g_signal_connect(
    controller, "enter", G_CALLBACK(gtk_dial_focus_change_cb), dial
  );
  g_signal_connect(
    controller, "leave", G_CALLBACK(gtk_dial_focus_change_cb), dial
  );
  gtk_widget_add_controller(GTK_WIDGET(dial), controller);

  peak_tracker_init(&dial->peak_tracker);

  dial->level = -80.0;
  dial->show_level = FALSE;

  // create level adjustment with dB range
  dial->level_adj = gtk_adjustment_new(-80.0, -80.0, 0.0, 1.0, 6.0, 0.0);
  g_object_ref_sink(dial->level_adj);
}

static void dial_measure(
  GtkWidget      *widget,
  GtkOrientation  orientation,
  int             for_size,
  int            *minimum,
  int            *natural,
  int            *minimum_baseline,
  int            *natural_baseline
) {
  GtkDial *dial = GTK_DIAL(widget);
  struct dial_reach min = dial_get_reach(dial, DIAL_MIN_WIDTH / 2.0);
  struct dial_reach max = dial_get_reach(dial, DIAL_MAX_WIDTH / 2.0);

  if (orientation == GTK_ORIENTATION_HORIZONTAL) {
    *minimum = ceil(min.side * 2);
    *natural = ceil(max.side * 2);
  } else {
    *minimum = ceil(min.up + min.down);
    *natural = ceil(max.up + max.down);
  }
  *minimum_baseline = -1;
  *natural_baseline = -1;
}

// internal replacement for cairo_set_source_rgba() that dims the
// color if the widget is insensitive
static void cairo_set_source_rgba_dim(
  cairo_t *cr,
  double   r,
  double   g,
  double   b,
  double   a,
  int      dim
) {
  if (dim)
    cairo_set_source_rgba(cr, r * 0.5, g * 0.5, b * 0.5, a);
  else
    cairo_set_source_rgba(cr, r, g, b, a);
}

static void draw_peak(GtkDial *dial, cairo_t *cr, double radius) {

  // don't draw if peak is at or below minimum
  if (dial->peak_angle <= ANGLE_START)
    return;

  double angle_start = dial->peak_angle - M_PI / 180;
  if (angle_start < ANGLE_START)
    angle_start = ANGLE_START;

  // determine the colour of the peak
  int count = dial->level_breakpoints_count;

  // if there are no colours, don't draw the peak
  if (!count)
    return;

  double r, g, b;

  interpolate_band_colour(
    dial->level_breakpoints, dial->level_colours, count,
    dial->peak_tracker.peak, &r, &g, &b
  );

  cairo_set_source_rgba_dim(cr, r, g, b, 0.5, 0);
  cairo_set_line_width(cr, 2);
  cairo_arc(cr, dial->cx, dial->cy, radius, ANGLE_START, dial->peak_angle);
  cairo_stroke(cr);

  cairo_set_source_rgba_dim(cr, r, g, b, 1, 0);
  cairo_set_line_width(cr, 4);
  cairo_arc(cr, dial->cx, dial->cy, radius, angle_start, dial->peak_angle);
  cairo_stroke(cr);
}

static void show_peak_value(GtkDial *dial, cairo_t *cr) {
  double value = round(dial->peak_tracker.peak);

  if (value <= gtk_adjustment_get_lower(dial->level_adj))
    return;

  char s[20];
  char *p = s;
  if (value < 0)
    p += sprintf(p, "−");
  snprintf(p, 10, "%.0f", fabs(value));

  pango_layout_set_text(dial->peak_layout, s, -1);

  int width, height;
  pango_layout_get_pixel_size(dial->peak_layout, &width, &height);

  cairo_set_source_rgba_dim(cr, 1, 1, 1, 0.5, 0);

  cairo_move_to(
    cr,
    dial->cx - width / 2 - 1,
    dial->cy - height / 2
  );

  pango_cairo_show_layout(cr, dial->peak_layout);
}

// One band of the level arc, from angle_start up to angle_limit, fading
// from the band's colour to the next band's colour as the arc advances
// from angle_start to angle_end. Drawn as short segments of a flat
// colour, as cairo cannot gradient along an arc.
static void draw_level_arc_band(
  GtkDial *dial,
  cairo_t *cr,
  double   radius,
  double   alpha,
  int      band,
  double   angle_start,
  double   angle_end,
  double   angle_limit
) {
  int count = dial->level_breakpoints_count;
  const double *low = &dial->level_colours[band * 3];

  // the top band has nothing to fade towards
  if (band == count - 1 || angle_end <= angle_start) {
    cairo_set_source_rgba_dim(cr, low[0], low[1], low[2], alpha, 0);
    cairo_arc(cr, dial->cx, dial->cy, radius, angle_start, angle_limit);
    cairo_stroke(cr);
    return;
  }

  const double *high = &dial->level_colours[(band + 1) * 3];

  for (double a = angle_start; a < angle_limit; a += FADE_STEP) {
    double to = MIN(a + FADE_STEP, angle_limit);

    // colour at the midpoint of the segment
    double frac = ((a + to) / 2 - angle_start) / (angle_end - angle_start);

    cairo_set_source_rgba_dim(
      cr,
      low[0] + (high[0] - low[0]) * frac,
      low[1] + (high[1] - low[1]) * frac,
      low[2] + (high[2] - low[2]) * frac,
      alpha,
      0
    );

    // overlap the next segment slightly so no seam shows between them
    cairo_arc(
      cr, dial->cx, dial->cy, radius, a, MIN(to + FADE_OVERLAP, angle_limit)
    );
    cairo_stroke(cr);
  }
}

// draw the level arc (coloured, uses level_angle)
static void draw_level_arc(
  GtkDial  *dial,
  cairo_t  *cr,
  double    radius,
  double    thickness,
  double    alpha
) {
  cairo_set_line_width(cr, thickness);

  int count = dial->level_breakpoints_count;

  if (!count) {
    cairo_arc(cr, dial->cx, dial->cy, radius, ANGLE_START, dial->level_angle);
    cairo_set_source_rgba_dim(cr, 1, 1, 1, alpha, 0);
    cairo_stroke(cr);
    return;
  }

  // if the last breakpoint is at the upper limit, then the maximum
  // value is displayed with the whole arc in that colour
  if (dial->level_breakpoint_angles[count - 1] == ANGLE_END &&
      dial->level_angle == ANGLE_END) {
    const double *colours = &dial->level_colours[(count - 1) * 3];

    cairo_set_source_rgba_dim(
      cr,
      colours[0], colours[1], colours[2],
      alpha,
      0
    );

    cairo_arc(cr, dial->cx, dial->cy, radius, ANGLE_START, ANGLE_END);
    cairo_stroke(cr);
    return;
  }

  for (int i = 0; i < count; i++) {
    double angle_start = dial->level_breakpoint_angles[i];
    double angle_end =
      i == count - 1
        ? ANGLE_END
        : dial->level_breakpoint_angles[i + 1];

    gboolean last = dial->level_angle < angle_end;
    double angle_limit = last ? dial->level_angle : angle_end;

    draw_level_arc_band(
      dial, cr, radius, alpha, i, angle_start, angle_end, angle_limit
    );

    if (last)
      return;
  }
}

// draw the gain setting independently of the live level
static void draw_value_arc(
  GtkDial *dial,
  cairo_t *cr,
  double   radius
) {
  if (dial->valp <= 0.0)
    return;

  cairo_set_line_width(cr, 3);
  cairo_arc(cr, dial->cx, dial->cy, radius, ANGLE_START, dial->angle);
  cairo_set_source_rgba_dim(cr, 0.64, 0.79, 0.96, 1, dial->dim);
  cairo_stroke(cr);
}

// draw level indicator with blur/glow at specified radius
static void draw_level_indicator(
  GtkDial  *dial,
  cairo_t  *cr,
  double    radius,
  double    shadow_radius
) {
  if (dial->level_valp <= 0.0)
    return;

  // outside level shadow
  draw_level_arc(dial, cr, shadow_radius, dial->slider_thickness / 2, 0.1);
  // level blur 2
  draw_level_arc(dial, cr, radius, 6, 0.3);
  // level blur 1
  draw_level_arc(dial, cr, radius, 4, 0.5);
  // level arc (keep bright)
  draw_level_arc(dial, cr, radius, 2, 1);
}

// draw a tick mark symmetrical about the arc path
static void draw_arc_tick(
  GtkDial *dial,
  cairo_t *cr,
  double   dx,     // unit direction x (from centre)
  double   dy,     // unit direction y (from centre)
  double   alpha,
  double   offset  // extent either side of arc
) {
  double inner_r = dial->slider_radius - offset;
  double outer_r = dial->slider_radius + offset;
  cairo_move_to(cr, dial->cx + dx * inner_r, dial->cy + dy * inner_r);
  cairo_line_to(cr, dial->cx + dx * outer_r, dial->cy + dy * outer_r);
  cairo_set_line_width(cr, 2);
  cairo_set_source_rgba_dim(cr, 1, 1, 1, alpha, dial->dim);
  cairo_stroke(cr);
}

// draw the static parts of the dial to the cache surface
static void dial_draw_static(GtkDial *dial) {
  int w = (int)dial->w;
  int h = (int)dial->h;

  if (dial->static_cache)
    cairo_surface_destroy(dial->static_cache);

  dial->static_cache = cairo_image_surface_create(
    CAIRO_FORMAT_ARGB32, w, h
  );

  cairo_t *cr = cairo_create(dial->static_cache);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);

  // 1. background line (thin grey arc showing full range)
  cairo_arc(
    cr, dial->cx, dial->cy,
    dial->slider_radius, ANGLE_START, ANGLE_END
  );
  cairo_set_line_width(cr, 2);
  cairo_set_source_rgba_dim(cr, 1, 1, 1, 0.17, dial->dim);
  cairo_stroke(cr);

  // 2. dim tick at zero dB
  double zero_db = gtk_dial_get_zero_db(dial);
  double tick_large = dial->slider_thickness / 4;
  double tick_small = dial->slider_thickness / 6;
  if (zero_db != -G_MAXDOUBLE) {
    draw_arc_tick(
      dial, cr,
      (dial->zero_db_x - dial->cx) / dial->slider_radius,
      (dial->zero_db_y - dial->cy) / dial->slider_radius,
      0.17, tick_large
    );
  }

  // 3. value arc (for dials with show_value)
  if (dial->show_value) {
    double value = gtk_dial_get_value(dial);
    int at_min = value == gtk_adjustment_get_lower(dial->adj);
    if (at_min ||
        value == gtk_adjustment_get_upper(dial->adj) ||
        (zero_db != -G_MAXDOUBLE && value == zero_db)) {
      draw_arc_tick(
        dial, cr,
        (dial->slider_cx - dial->cx) / dial->slider_radius,
        (dial->slider_cy - dial->cy) / dial->slider_radius,
        0.5, at_min ? tick_small : tick_large
      );
    }

    draw_value_arc(dial, cr, dial->slider_radius);
  }

  // 4. fill the knob circle
  int has_focus = gtk_widget_has_focus(GTK_WIDGET(dial));
  cairo_set_source_rgba_dim(cr, 0.14, 0.19, 0.25, 1, dial->dim);
  cairo_arc(
    cr, dial->cx, dial->cy, dial->knob_radius, 0, 2 * M_PI
  );
  cairo_fill(cr);

  // 5. draw the knob outline
  cairo_set_source_rgba_dim(cr, 0.32, 0.39, 0.48, 1, dial->dim);
  cairo_arc(
    cr, dial->cx, dial->cy, dial->knob_radius, 0, 2 * M_PI
  );
  cairo_set_line_width(cr, 1);
  cairo_stroke(cr);

  // 6. focus ring
  if (has_focus) {
    cairo_new_path(cr);
    cairo_set_source_rgba(cr, 0.50, 0.84, 0.75, 1);
    cairo_set_line_width(cr, 2);
    cairo_arc(
      cr, dial->cx, dial->cy,
      dial->knob_radius + 2, 0, 2 * M_PI
    );
    cairo_stroke(cr);
  }

  cairo_destroy(cr);
  dial->static_cache_valid = 1;
}

static void dial_snapshot(GtkWidget *widget, GtkSnapshot *snapshot) {
  GtkDial *dial = GTK_DIAL(widget);

  if (update_dial_properties(dial)) {
    dial->static_cache_valid = 0;
    update_dial_values(dial);
    update_dial_level_values(dial);
  }

  if (!dial->static_cache_valid)
    dial_draw_static(dial);

  cairo_t *cr = gtk_snapshot_append_cairo(
    snapshot,
    &GRAPHENE_RECT_INIT(0, 0, dial->w, dial->h)
  );

  // paint cached static layer
  cairo_set_source_surface(cr, dial->static_cache, 0, 0);
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_paint(cr);

  // 7. peak hold indicator on outer arc (level-only dials)
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);

  if (dial->peak_tracker.hold_ms && dial->show_level && !dial->show_value)
    draw_peak(dial, cr, dial->slider_radius);

  // 8. level arc on outer ring (level-only dials)
  if (dial->show_level && !dial->show_value)
    draw_level_indicator(
      dial, cr,
      dial->slider_radius, dial->background_radius
    );

  // 9. level arc inside knob (dual-purpose dials)
  if (dial->show_level && dial->show_value) {
    if (dial->peak_tracker.hold_ms)
      draw_peak(dial, cr, dial->knob_radius);

    draw_level_indicator(
      dial, cr, dial->knob_radius, dial->knob_radius
    );
  }

  // 10. peak value text
  if (dial->peak_tracker.hold_ms && dial->show_level)
    show_peak_value(dial, cr);

  cairo_destroy(cr);
}

GtkWidget *gtk_dial_new(GtkAdjustment *adjustment) {
  g_return_val_if_fail(
    adjustment == NULL || GTK_IS_ADJUSTMENT(adjustment),
    NULL
  );

  return g_object_new(
    GTK_TYPE_DIAL,
    "adjustment", adjustment,
    NULL
  );
}

GtkWidget *gtk_dial_new_with_range(
  double min,
  double max,
  double step,
  double page
) {
  GtkAdjustment *adj;
  int digits;

  g_return_val_if_fail(min < max, NULL);

  adj = gtk_adjustment_new(min, min, max, step, page, 0);

  if (step == 0.0) {
    digits = -1;
  } else if (fabs(step) >= 1.0) {
    digits = 0;
  } else {
    digits = abs((int)floor(log10(fabs(step))));
    if (digits > 5)
      digits = 5;
  }

  return g_object_new(
    GTK_TYPE_DIAL,
    "adjustment",   adj,
    "round_digits", digits,
    NULL
  );
}

static void gtk_dial_set_property(
  GObject      *object,
  guint         prop_id,
  const GValue *value,
  GParamSpec   *pspec
) {
  GtkDial *dial = GTK_DIAL(object);

  switch (prop_id) {
    case PROP_ADJUSTMENT:
      gtk_dial_set_adjustment(dial, g_value_get_object(value));
      break;
    case PROP_ROUND_DIGITS:
      gtk_dial_set_round_digits(dial, g_value_get_int(value));
      break;
    case PROP_ZERO_DB:
      gtk_dial_set_zero_db(dial, g_value_get_double(value));
      break;
    case PROP_OFF_DB:
      gtk_dial_set_off_db(dial, g_value_get_double(value));
      break;
    case PROP_IS_LINEAR:
      gtk_dial_set_is_linear(dial, g_value_get_boolean(value));
      break;
    case PROP_TAPER:
      gtk_dial_set_taper(dial, g_value_get_int(value));
      break;
    case PROP_CAN_CONTROL:
      gtk_dial_set_can_control(dial, g_value_get_boolean(value));
      break;
    case PROP_PEAK_HOLD:
      gtk_dial_set_peak_hold(dial, g_value_get_int(value));
      break;
    case PROP_LEVEL:
      gtk_dial_set_level(dial, g_value_get_double(value));
      break;
    case PROP_SHOW_LEVEL:
      gtk_dial_set_show_level(dial, g_value_get_boolean(value));
      break;
    case PROP_SHOW_VALUE:
      gtk_dial_set_show_value(dial, g_value_get_boolean(value));
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
      break;
  }
}

static void gtk_dial_get_property(
  GObject    *object,
  guint       prop_id,
  GValue     *value,
  GParamSpec *pspec
) {
  GtkDial *dial = GTK_DIAL(object);

  switch (prop_id) {
    case PROP_ADJUSTMENT:
      g_value_set_object(value, dial->adj);
      break;
    case PROP_ROUND_DIGITS:
      g_value_set_int(value, dial->round_digits);
      break;
    case PROP_ZERO_DB:
      g_value_set_double(value, dial->zero_db);
      break;
    case PROP_OFF_DB:
      g_value_set_double(value, dial->off_db);
      break;
    case PROP_IS_LINEAR:
      g_value_set_boolean(value, dial->is_linear);
      break;
    case PROP_TAPER:
      g_value_set_int(value, dial->taper);
      break;
    case PROP_CAN_CONTROL:
      g_value_set_boolean(value, dial->can_control);
      break;
    case PROP_PEAK_HOLD:
      g_value_set_int(value, dial->peak_tracker.hold_ms);
      break;
    case PROP_LEVEL:
      g_value_set_double(value, dial->level);
      break;
    case PROP_SHOW_LEVEL:
      g_value_set_boolean(value, dial->show_level);
      break;
    case PROP_SHOW_VALUE:
      g_value_set_boolean(value, dial->show_value);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
      break;
  }
}

double gtk_dial_get_value(GtkDial *dial) {
  return gtk_adjustment_get_value(dial->adj);
}

void gtk_dial_set_value(GtkDial *dial, double value) {
  if (set_value(dial, value))
    gtk_widget_queue_draw(GTK_WIDGET(dial));
}

void gtk_dial_set_round_digits(GtkDial *dial, int round_digits) {
  dial->round_digits = round_digits;
  gtk_dial_set_value(dial, gtk_dial_get_value(dial));
}

int gtk_dial_get_round_digits(GtkDial *dial) {
  return dial->round_digits;
}

void gtk_dial_set_zero_db(GtkDial *dial, double zero_db) {
  dial->zero_db = zero_db;
  dial->properties_updated = 1;
  dial->static_cache_valid = 0;

  // the zero dB tick moves, and with it the size asked for
  gtk_widget_queue_resize(GTK_WIDGET(dial));
}

double gtk_dial_get_zero_db(GtkDial *dial) {
  return dial->zero_db;
}

void gtk_dial_set_off_db(GtkDial *dial, double off_db) {
  dial->off_db = off_db;
  dial->properties_updated = 1;
  dial->static_cache_valid = 0;
}

double gtk_dial_get_off_db(GtkDial *dial) {
  return dial->off_db;
}

void gtk_dial_set_is_linear(GtkDial *dial, gboolean is_linear) {
  dial->is_linear = is_linear;
  dial->properties_updated = 1;
  dial->static_cache_valid = 0;

  // the zero dB tick moves, and with it the size asked for
  gtk_widget_queue_resize(GTK_WIDGET(dial));
}

gboolean gtk_dial_get_is_linear(GtkDial *dial) {
  return dial->is_linear;
}

void gtk_dial_set_taper(GtkDial *dial, int taper) {
  dial->taper = taper;
  dial->properties_updated = 1;
  dial->static_cache_valid = 0;

  // the zero dB tick moves, and with it the size asked for
  gtk_widget_queue_resize(GTK_WIDGET(dial));
}

int gtk_dial_get_taper(GtkDial *dial) {
  return dial->taper;
}

void gtk_dial_set_taper_linear_breakpoints(
  GtkDial      *dial,
  const double *breakpoints,
  const double *outputs,
  int           count
) {
  dial->properties_updated = 1;
  dial->static_cache_valid = 0;

  free(dial->taper_breakpoints);
  free(dial->taper_outputs);
  dial->taper_breakpoints = NULL;
  dial->taper_outputs = NULL;
  dial->taper_breakpoints_count = 0;

  if (count < 1)
    return;

  int total_count = count + 2;

  dial->taper_breakpoints = malloc(total_count * sizeof(double));
  dial->taper_outputs = malloc(total_count * sizeof(double));

  dial->taper_breakpoints[0] = 0;
  dial->taper_outputs[0] = 0;

  for (int i = 0; i < count; i++) {
    dial->taper_breakpoints[i + 1] = breakpoints[i];
    dial->taper_outputs[i + 1] = outputs[i];
  }

  dial->taper_breakpoints[total_count - 1] = 1;
  dial->taper_outputs[total_count - 1] = 1;

  dial->taper_breakpoints_count = total_count;
}

void gtk_dial_set_can_control(GtkDial *dial, gboolean can_control) {
  dial->can_control = can_control;
  dial->properties_updated = 1;
  dial->static_cache_valid = 0;
}

gboolean gtk_dial_get_can_control(GtkDial *dial) {
  return dial->can_control;
}

void gtk_dial_set_level_meter_colours(
  GtkDial      *dial,
  const int    *breakpoints,
  const double *colours,
  int           count
) {
  dial->level_breakpoints = breakpoints;
  dial->level_colours = colours;
  dial->level_breakpoints_count = count;
  dial->properties_updated = 1;
  dial->static_cache_valid = 0;
}

void gtk_dial_set_peak_hold(GtkDial *dial, int peak_hold) {
  dial->peak_tracker.hold_ms = peak_hold;
}

int gtk_dial_get_peak_hold(GtkDial *dial) {
  return dial->peak_tracker.hold_ms;
}

void gtk_dial_set_level(GtkDial *dial, double level) {
  if (set_level(dial, level))
    gtk_widget_queue_draw(GTK_WIDGET(dial));
}

double gtk_dial_get_level(GtkDial *dial) {
  return dial->level;
}

void gtk_dial_set_show_level(GtkDial *dial, gboolean show_level) {
  dial->show_level = show_level;
  dial->properties_updated = 1;
  dial->static_cache_valid = 0;

  // the reach, and so the size asked for, depends on this
  gtk_widget_queue_resize(GTK_WIDGET(dial));
}

gboolean gtk_dial_get_show_level(GtkDial *dial) {
  return dial->show_level;
}

void gtk_dial_set_show_value(GtkDial *dial, gboolean show_value) {
  dial->show_value = show_value;
  dial->properties_updated = 1;
  dial->static_cache_valid = 0;

  // the reach, and so the size asked for, depends on this
  gtk_widget_queue_resize(GTK_WIDGET(dial));
}

gboolean gtk_dial_get_show_value(GtkDial *dial) {
  return dial->show_value;
}

void gtk_dial_set_adjustment(GtkDial *dial, GtkAdjustment *adj) {
  if (!(adj == NULL || GTK_IS_ADJUSTMENT(adj)))
    return;
  if (dial->adj)
    g_object_unref(dial->adj);
  dial->adj = adj;
  g_object_ref_sink(dial->adj);
  g_signal_emit(dial, signals[VALUE_CHANGED], 0);
  dial->static_cache_valid = 0;
  gtk_widget_queue_draw(GTK_WIDGET(dial));
}

GtkAdjustment *gtk_dial_get_adjustment(GtkDial *dial) {
  return dial->adj;
}

// Index of the valid value nearest to val
static int valid_value_nearest(GtkDial *dial, double val) {
  int best = 0;

  for (int i = 1; i < dial->valid_values_count; i++)
    if (fabs(dial->valid_values[i] - val) <
        fabs(dial->valid_values[best] - val))
      best = i;

  return best;
}

static int set_value(GtkDial *dial, double newval) {
  if (dial->valid_values_count)
    newval = dial->valid_values[valid_value_nearest(dial, newval)];

  if (dial->round_digits >= 0) {
    double power;
    int i;

    i = dial->round_digits;
    power = 1;
    while (i--)
      power *= 10;

    newval = floor((newval * power) + 0.5) / power;
  }

  if (newval < gtk_adjustment_get_lower(dial->adj))
    newval = gtk_adjustment_get_lower(dial->adj);
  else if (newval > gtk_adjustment_get_upper(dial->adj))
    newval = gtk_adjustment_get_upper(dial->adj);

  double oldval = gtk_adjustment_get_value(dial->adj);

  if (oldval == newval)
    return 0;

  gtk_adjustment_set_value(dial->adj, newval);
  g_signal_emit(dial, signals[VALUE_CHANGED], 0);

  double old_valp = dial->valp;
  update_dial_values(dial);

  if (old_valp != dial->valp) {
    dial->static_cache_valid = 0;
    return 1;
  }

  return 0;
}

// set the level value for metering (this tracks peaks)
// level is always in dB, using level_adj range
static int set_level(GtkDial *dial, double newlevel) {
  double old_level = dial->level;
  double old_peak = dial->peak_tracker.peak;

  // track peaks from level
  peak_tracker_add(&dial->peak_tracker, newlevel);

  dial->level = newlevel;

  if (old_level == newlevel && old_peak == dial->peak_tracker.peak)
    return 0;

  // update level display values using level_adj (dB range)
  dial->level_valp = calc_taper_adj(dial, dial->level_adj, newlevel, FALSE);
  dial->level_angle = calc_val(dial->level_valp, ANGLE_START, ANGLE_END);

  // update peak angle
  double peak_valp = calc_taper_adj(
    dial, dial->level_adj, dial->peak_tracker.peak, FALSE
  );
  dial->peak_angle = calc_val(peak_valp, ANGLE_START, ANGLE_END);

  return 1;
}

static double do_step(GtkDial *dial, double step_amount) {
  double mn = gtk_adjustment_get_lower(dial->adj);
  double mx = gtk_adjustment_get_upper(dial->adj);
  double newval = gtk_adjustment_get_value(dial->adj);
  double step = gtk_adjustment_get_step_increment(dial->adj);

  // Valid-values dial: apply the step then move to the nearest valid
  // value, going at least one entry so steps smaller than the local
  // spacing still move the dial
  if (dial->valid_values_count) {
    int idx = valid_value_nearest(dial, newval);
    int new_idx = valid_value_nearest(dial, newval + step_amount);

    if (new_idx == idx)
      new_idx += step_amount > 0 ? 1 : -1;

    new_idx = CLAMP(new_idx, 0, dial->valid_values_count - 1);
    return dial->valid_values[new_idx];
  }

  if (gtk_dial_get_is_linear(dial)) {
    double db_val = linear_value_to_cdb(newval, mn, mx, -8000, 1200) / 100.0;
    db_val = round(db_val / step) * step + step_amount;

    newval = cdb_to_linear_value(db_val * 100.0, mn, mx, -8000, 1200);
    if (newval == gtk_adjustment_get_value(dial->adj)) {
      newval = CLAMP(newval + (step_amount > 0 ? 1 : -1), mn, mx);
    }
  } else {
    newval += step_amount;
  }

  return newval;
}

static void step_back(GtkDial *dial) {
  set_value(dial, do_step(dial, -gtk_adjustment_get_step_increment(dial->adj)));
}

static void step_forward(GtkDial *dial) {
  set_value(dial, do_step(dial, gtk_adjustment_get_step_increment(dial->adj)));
}

static void page_back(GtkDial *dial) {
  set_value(dial, do_step(dial, -gtk_adjustment_get_page_increment(dial->adj)));
}

static void page_forward(GtkDial *dial) {
  set_value(dial, do_step(dial, gtk_adjustment_get_page_increment(dial->adj)));
}

static void scroll_begin(GtkDial *dial) {
  double newval = gtk_adjustment_get_lower(dial->adj);

  set_value(dial, newval);
}

static void scroll_end(GtkDial *dial) {
  double newval = gtk_adjustment_get_upper(dial->adj) - gtk_adjustment_get_page_size(dial->adj);

  set_value(dial, newval);
}

static gboolean should_invert_move(GtkDial *dial, GtkOrientation o) {
  return FALSE;
}

static void gtk_dial_move_slider(GtkDial *dial, GtkScrollType scroll) {
  switch (scroll) {
    case GTK_SCROLL_STEP_LEFT:
      if (should_invert_move(dial, GTK_ORIENTATION_HORIZONTAL))
        step_forward(dial);
      else
        step_back(dial);
      break;

    case GTK_SCROLL_STEP_UP:
      if (should_invert_move(dial, GTK_ORIENTATION_VERTICAL))
        step_forward(dial);
      else
        step_back(dial);
      break;

    case GTK_SCROLL_STEP_RIGHT:
      if (should_invert_move(dial, GTK_ORIENTATION_HORIZONTAL))
        step_back(dial);
      else
        step_forward(dial);
      break;

    case GTK_SCROLL_STEP_DOWN:
      if (should_invert_move(dial, GTK_ORIENTATION_VERTICAL))
        step_back(dial);
      else
        step_forward(dial);
      break;

    case GTK_SCROLL_STEP_BACKWARD:
      step_back(dial);
      break;

    case GTK_SCROLL_STEP_FORWARD:
      step_forward(dial);
      break;

    case GTK_SCROLL_PAGE_LEFT:
      if (should_invert_move(dial, GTK_ORIENTATION_HORIZONTAL))
        page_forward(dial);
      else
        page_back(dial);
      break;

    case GTK_SCROLL_PAGE_UP:
      if (should_invert_move(dial, GTK_ORIENTATION_VERTICAL))
        page_forward(dial);
      else
        page_back(dial);
      break;

    case GTK_SCROLL_PAGE_RIGHT:
      if (should_invert_move(dial, GTK_ORIENTATION_HORIZONTAL))
        page_back(dial);
      else
        page_forward(dial);
      break;

    case GTK_SCROLL_PAGE_DOWN:
      if (should_invert_move(dial, GTK_ORIENTATION_VERTICAL))
        page_back(dial);
      else
        page_forward(dial);
      break;

    case GTK_SCROLL_PAGE_BACKWARD:
      page_back(dial);
      break;

    case GTK_SCROLL_PAGE_FORWARD:
      page_forward(dial);
      break;

    case GTK_SCROLL_START:
      scroll_begin(dial);
      break;

    case GTK_SCROLL_END:
      scroll_end(dial);
      break;

    case GTK_SCROLL_JUMP:
    case GTK_SCROLL_NONE:
    default:
      break;
  }

  gtk_widget_queue_draw(GTK_WIDGET(dial));
}

static void gtk_dial_drag_gesture_begin(
  GtkGestureDrag *gesture,
  double          offset_x,
  double          offset_y,
  GtkDial        *dial
) {
  dial->dvalp = calc_valp(
    gtk_dial_get_value(dial),
    gtk_adjustment_get_lower(dial->adj),
    gtk_adjustment_get_upper(dial->adj)
  );
  gtk_gesture_set_state(dial->drag_gesture, GTK_EVENT_SEQUENCE_CLAIMED);
}

static void gtk_dial_drag_gesture_update(
  GtkGestureDrag *gesture,
  double          offset_x,
  double          offset_y,
  GtkDial        *dial
) {
  double mn = gtk_adjustment_get_lower(dial->adj);
  double mx = gtk_adjustment_get_upper(dial->adj);
  gboolean is_linear = gtk_dial_get_is_linear(dial);

  double valp;

  // add a 1px deadband to prevent double-click with zero mouse
  // movement from changing the value from the toggled -inf/0dB value
  // (sometimes we see an offset_y value that rounds to +/- 1 which
  // causes the value to change after the double-click has set the
  // value)
  if (offset_y < -1) {
    offset_y += 1;
  } else if (offset_y < 1) {
    offset_y = 0;
  } else {
    offset_y -= 1;
  }

  if (is_linear) {
    double step = gtk_adjustment_get_step_increment(dial->adj);

    // Convert initial value from linear to dB space
    double db_val = linear_value_to_cdb(
      calc_val(dial->dvalp, mn, mx),
      mn, mx,
      -8000, 1200
    ) / 100.0;

    // Adjust in dB space
    db_val -= 30.0 * DRAG_FACTOR * (offset_y / dial->h);

    // Round
    db_val = round(db_val / step) * step;

    // Convert back to linear space and normalise
    double val = cdb_to_linear_value(
      db_val * 100.0,
      mn, mx,
      -8000, 1200
    );

    valp = calc_valp(val, mn, mx);
  } else {
    valp = dial->dvalp - DRAG_FACTOR * (offset_y / dial->h);
    valp = CLAMP(valp, 0.0, 1.0);
  }

  set_value(dial, calc_val(valp, mn, mx));

  gtk_widget_queue_draw(GTK_WIDGET(dial));
}

static void gtk_dial_drag_gesture_end(
  GtkGestureDrag *gesture,
  double          offset_x,
  double          offset_y,
  GtkDial        *dial
) {
  dial->grab = GRAB_NONE;
  gtk_widget_queue_draw(GTK_WIDGET(dial));
}

static void gtk_dial_click_gesture_pressed(
  GtkGestureClick *gesture,
  int              n_press,
  double           x,
  double           y,
  GtkDial         *dial
) {

  // on double (or more) click, toggle between lower and zero_db value
  if (n_press >= 2) {
    double lower = gtk_adjustment_get_lower(dial->adj);

    if (gtk_dial_get_value(dial) != lower)
      set_value(dial, lower);
    else
      set_value(dial, dial->zero_db);

    return;
  }

  if (gtk_widget_get_focus_on_click(GTK_WIDGET(dial)) &&
      !gtk_widget_has_focus(GTK_WIDGET(dial)))
    gtk_widget_grab_focus(GTK_WIDGET(dial));

  if (circle_contains_point(
    dial->slider_cx, dial->slider_cy, dial->radius, x, y
  ))
    dial->grab = GRAB_SLIDER;
  else
    dial->grab = GRAB_NONE;

  gtk_widget_queue_draw(GTK_WIDGET(dial));
  gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

static gboolean gtk_dial_scroll_controller_scroll(
  GtkEventControllerScroll *scroll,
  double                    dx,
  double                    dy,
  GtkDial                  *dial
) {
  double delta = dx ? dx : dy;
  double absolute_delta = fabs(delta);

  if (absolute_delta > 1)
    delta *= absolute_delta;

  double step = -gtk_adjustment_get_step_increment(dial->adj) * delta;

  set_value(dial, do_step(dial, step));
  gtk_widget_queue_draw(GTK_WIDGET(dial));

  return GDK_EVENT_STOP;
}

void gtk_dial_set_valid_values(
  GtkDial   *dial,
  const int *values,
  int        count
) {
  free(dial->valid_values);
  dial->valid_values = NULL;
  dial->valid_values_count = 0;

  if (!values || count <= 0)
    return;

  dial->valid_values = malloc(count * sizeof(double));
  for (int i = 0; i < count; i++)
    dial->valid_values[i] = values[i];
  dial->valid_values_count = count;

  // move the current value onto the table
  set_value(dial, gtk_dial_get_value(dial));
}

void gtk_dial_dispose(GObject *o) {
  GtkDial *dial = GTK_DIAL(o);

  free(dial->valid_values);
  dial->valid_values = NULL;
  dial->valid_values_count = 0;

  free(dial->taper_breakpoints);
  dial->taper_breakpoints = NULL;
  free(dial->taper_outputs);
  dial->taper_outputs = NULL;
  dial->taper_breakpoints_count = 0;
  free(dial->level_breakpoint_angles);
  dial->level_breakpoint_angles = NULL;

  if (dial->static_cache)
    cairo_surface_destroy(dial->static_cache);
  dial->static_cache = NULL;

  if (dial->peak_layout)
    g_object_unref(dial->peak_layout);
  if (dial->peak_font_desc)
    pango_font_description_free(dial->peak_font_desc);

  g_object_unref(dial->adj);
  dial->adj = NULL;
  g_object_unref(dial->level_adj);
  dial->level_adj = NULL;
  G_OBJECT_CLASS(gtk_dial_parent_class)->dispose(o);
}
