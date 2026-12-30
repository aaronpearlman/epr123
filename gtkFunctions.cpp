// gtkFunctions.cpp
//
// GTK-based graphical interface for epr123
//
// Every graphical mode opens two separate windows:
//   - a parameters window (on the left) listing the experiment settings
//     and live values (page, signal range, marker readings, ...);
//   - a graph window (on the right) with the data plotted on labelled
//     axes (magnetic field in G vs. signal in V) and movable markers.
//
// Modes:
//   tune    live single spectrum, repeated until closed
//   show    recorded imaging projections, one per page
//   series  acquisition of up to MAX_SPECTRA spectra, one per page;
//           pages can be browsed while the acquisition is running
//
// Closing the graph window (or pressing Esc in either window) leaves the
// mode. Closing only the parameters window keeps the graph running.
//

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include <algorithm>		// std::minmax_element, std::min, std::max
#include <array>
#include <string>

#include <cairo.h>
#include <gtk/gtk.h>

#include "fieldSweep.h"
#include "supplement.h"
#include "gtkFunctions.h"

typedef enum {mTune, mShow, mSeries} gMode_t;

typedef enum {acqNone,		// browsing only
	      acqRunning,
	      acqDone,
	      acqStopped,
	      acqFailed
} acqState_t;

eprInstrument *eprInstrPtr;
std::vector<float> *rawDataPtr;
EPR::settings *setsPtr;
std::atomic<EPR::status_t> *statusPtr;

static gMode_t _mode;
static const std::vector<double> *pagesPtr;	// show: prj0, series: ser.spc
static const std::vector<double> *xyzPtr;	// gradients (show mode only)
static EPR::series *serPtr;			// series mode only
static size_t _nRequested;			// series: spectra requested

static std::vector<double> _page;	// data currently on the graph

static acqState_t _acqState;
static guint _acqSource;
static guint _statusSource;
static gint64 _acqT0;
static bool _follow;		// series: keep showing the newest spectrum

GtkWidget *win;		// graph window
GtkWidget *drArea;

static GtkWidget *parWin;	// parameters window
static GtkWidget *parLabel;

static GtkWidget *navSpin;	// page navigation bar (show and series)
static GtkWidget *navOf;
static GtkWidget *navStop;
static bool _navUpdating;

long int _prIndex;		// tune: scan counter; show/series: page index
unsigned int _isc;

// fixed set of scales for Y-axis, volts
constexpr std::array<double, 14> _yScale = {11.2, 8.0, 5.6, 4.0, 2.8, 2.0, 1.4,
				1.0, 0.7, 0.5, 0.35, 0.25, 0.175, 0.125};

double _x1 = 1.0 / 8.0;	// vertical markers, fraction of plot width
double _x2 = 7.0 / 8.0;
int _xActive = 0;

double _y1 = 1.0 / 8.0;	// horizontal markers, fraction of plot height
double _y2 = 7.0 / 8.0;
int _yActive = 0;

// plot area inside the drawing area (pixels), updated on every redraw
static struct {
  double x, y, w, h;
} _pa = {0.0, 0.0, 1.0, 1.0};

constexpr double MARGIN_L = 78.0;
constexpr double MARGIN_R = 24.0;
constexpr double MARGIN_T = 40.0;
constexpr double MARGIN_B = 58.0;

static gboolean checkEPRStatus(gpointer ignored);

static gboolean acquire(gpointer ignored);

static gboolean plotSpc(GtkWidget *widget, cairo_t *cr, gpointer ignored);

static gboolean keyPress(GtkWidget *widget, GdkEventKey *event,
			 gpointer ignored);

static gboolean mouseButton(GtkWidget *widget, GdkEventButton *event,
			    gpointer ignored);

static void createWindows(const char *title, bool withNav);

static void onWindowDestroy(GtkWidget *widget, gpointer ignored);

static void closeWindows(void);

static void refresh(void);

static void updateParameters(void);

static void updateNav(void);

static size_t availablePages(void);

static void gotoPage(long idx);

static void runMainLoop(void);

//==============================================================================

static void tuningSettings(EPR::settings &tnSets)
{
  tnSets.k3 = 1;				// single spectrum scan
  tnSets.nCycles = tnSets.nScans / 2 + 1;	// integer division OK
  tnSets.nTrigs = tnSets.nCycles * 2;
}

//------------------------------------------------------------------------------

static void armSingleSpectrum(eprInstrument &epr, EPR::settings &tnSets,
			      std::atomic<EPR::status_t> &eprStatus)
{
  std::vector<double> swDataGauss;
  std::vector<float> syncSignal;

  generateFieldSweep(swDataGauss, syncSignal, tnSets);

  epr.updateConfiguration(tnSets, eprStatus);
  epr.setCenterField(tnSets.cfGauss, eprStatus);
  epr.prepAcquisition(tnSets, eprStatus);
  epr.primeFieldSweep(swDataGauss, syncSignal, tnSets, eprStatus);
}

//==============================================================================

void gTuningMode(eprInstrument &epr,
		 const EPR::settings &sets,
		 std::atomic<EPR::status_t> &eprStatus)
{
  EPR::settings tnSets = sets;		// modified setting for tuning mode
  tuningSettings(tnSets);

  armSingleSpectrum(epr, tnSets, eprStatus);

  if (!(eprStatus.load(std::memory_order_relaxed) & EPR::idle)) {
    return;
  }

  std::vector<float> rawData;

  eprInstrPtr = &epr;
  rawDataPtr = &rawData;
  setsPtr = &tnSets;
  statusPtr = &eprStatus;
  pagesPtr = nullptr;
  xyzPtr = nullptr;
  serPtr = nullptr;

  _mode = mTune;
  _acqState = acqNone;
  _prIndex = -1;
  _page.clear();

  gtk_init(0, NULL);
  createWindows("EPR tuning", false);

  _acqSource = g_idle_add(acquire, NULL);

  runMainLoop();
}

//==============================================================================

void gShowData(std::vector<double> &prj0, EPR::settings &sets,
	       std::atomic<EPR::status_t> &eprStatus,
	       const std::vector<double> *xyzGauss1cm)
{
  if (sets.n == 0 || prj0.size() != sets.n * sets.k3) {
    return;
  }

  setsPtr = &sets;
  statusPtr = &eprStatus;
  pagesPtr = &prj0;
  serPtr = nullptr;

  xyzPtr = (xyzGauss1cm && xyzGauss1cm->size() == sets.k3 * 3)
    ? xyzGauss1cm : nullptr;

  _mode = mShow;
  _acqState = acqNone;
  _prIndex = 0;
  gotoPage(0);

  gtk_init(0, NULL);
  createWindows("EPR projections", true);

  _statusSource = g_timeout_add(100, checkEPRStatus, NULL);

  runMainLoop();
}

//==============================================================================

void gSeriesMode(eprInstrument &epr,
		 const EPR::settings &sets,
		 size_t nSpectra,
		 EPR::series &ser,
		 std::atomic<EPR::status_t> &eprStatus)
{
  if (nSpectra == 0 || nSpectra > MAX_SPECTRA) {
    return;
  }

  EPR::settings tnSets = sets;
  tuningSettings(tnSets);

  armSingleSpectrum(epr, tnSets, eprStatus);

  if (!(eprStatus.load(std::memory_order_relaxed) & EPR::idle)) {
    printf("\t\e[1;35mWarning:\e[0m EPR instrument is not ready\n");
    return;
  }

  ser = EPR::series();
  ser.sets = tnSets;
  ser.spc.reserve(nSpectra * tnSets.n);
  ser.t.reserve(nSpectra);
  ser.start = ser.end = time(NULL);

  std::vector<float> rawData;

  eprInstrPtr = &epr;
  rawDataPtr = &rawData;
  setsPtr = &ser.sets;
  statusPtr = &eprStatus;
  pagesPtr = &ser.spc;
  xyzPtr = nullptr;
  serPtr = &ser;

  _mode = mSeries;
  _nRequested = nSpectra;
  _acqState = acqRunning;
  _follow = true;
  _prIndex = 0;
  _page.clear();

  gtk_init(0, NULL);
  createWindows("EPR spectra series", true);

  _acqT0 = g_get_monotonic_time();
  _acqSource = g_idle_add(acquire, NULL);
  _statusSource = g_timeout_add(100, checkEPRStatus, NULL);

  runMainLoop();

  if (_acqState == acqRunning) {	// windows closed before the end
    _acqState = acqStopped;
  }

  printf("\tSpectra series: %zu of %zu spectra acquired%s\n",
	 ser.t.size(), nSpectra,
	 _acqState == acqFailed ? " (acquisition error)" : "");
}

//==============================================================================

void gShowSeries(EPR::series &ser, std::atomic<EPR::status_t> &eprStatus)
{
  if (ser.t.empty() || ser.sets.n == 0
      || ser.spc.size() != ser.sets.n * ser.t.size()) {
    printf("\t\e[1;35mWarning:\e[0m no spectra series to show\n");
    return;
  }

  setsPtr = &ser.sets;
  statusPtr = &eprStatus;
  pagesPtr = &ser.spc;
  xyzPtr = nullptr;
  serPtr = &ser;

  _mode = mSeries;
  _nRequested = ser.t.size();
  _acqState = acqNone;
  gotoPage(0);

  gtk_init(0, NULL);
  createWindows("EPR spectra series", true);

  _statusSource = g_timeout_add(100, checkEPRStatus, NULL);

  runMainLoop();
}

//==============================================================================

static void runMainLoop(void)
{
  gtk_main();

  // sources that are still attached (finished ones zero their own id)
  if (_acqSource) {
    g_source_remove(_acqSource);
    _acqSource = 0;
  }

  if (_statusSource) {
    g_source_remove(_statusSource);
    _statusSource = 0;
  }
}

//==============================================================================
//	Window management

static GtkWidget *navButton(const char *label, const char *tip, int code);
static void onNavButton(GtkButton *button, gpointer code);
static void onSpinChanged(GtkSpinButton *spin, gpointer ignored);
static void onSpinActivate(GtkEntry *entry, gpointer ignored);
static void onStop(GtkButton *button, gpointer ignored);

static void createWindows(const char *title, bool withNav)
{
  char str[MAX_LENGTH];

  navSpin = navOf = navStop = NULL;

  // graph window -------------------------------------------------------------
  win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  gtk_window_set_default_size(GTK_WINDOW(win), WIDTH, HEIGHT);
  gtk_window_set_title(GTK_WINDOW(win), title);

  GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

  drArea = gtk_drawing_area_new();
  gtk_widget_set_can_focus(drArea, TRUE);
  gtk_widget_add_events(drArea, GDK_BUTTON_PRESS_MASK);
  gtk_box_pack_start(GTK_BOX(vbox), drArea, TRUE, TRUE, 0);

  if (withNav) {
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_start(bar, 8);
    gtk_widget_set_margin_end(bar, 8);
    gtk_widget_set_margin_top(bar, 6);
    gtk_widget_set_margin_bottom(bar, 6);

    gtk_box_pack_start(GTK_BOX(bar),
		       navButton("First", "First page (Home)", 0),
		       FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar),
		       navButton("< Prev", "Previous page (Left, PgUp)", 1),
		       FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(bar), gtk_label_new(
		       _mode == mSeries ? "Spectrum" : "Projection"),
		       FALSE, FALSE, 4);

    navSpin = gtk_spin_button_new_with_range(1, 1, 1);
    gtk_spin_button_set_numeric(GTK_SPIN_BUTTON(navSpin), TRUE);
    gtk_entry_set_width_chars(GTK_ENTRY(navSpin), 6);
    gtk_widget_set_tooltip_text(navSpin, "Type a page number and press Enter");
    g_signal_connect(G_OBJECT(navSpin), "value-changed",
		     G_CALLBACK(onSpinChanged), NULL);
    g_signal_connect(G_OBJECT(navSpin), "activate",
		     G_CALLBACK(onSpinActivate), NULL);
    gtk_box_pack_start(GTK_BOX(bar), navSpin, FALSE, FALSE, 0);

    navOf = gtk_label_new("");
    gtk_box_pack_start(GTK_BOX(bar), navOf, FALSE, FALSE, 4);

    gtk_box_pack_start(GTK_BOX(bar),
		       navButton("Next >", "Next page (Right, PgDn)", 2),
		       FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar),
		       navButton("Last", "Last page (End)", 3),
		       FALSE, FALSE, 0);

    if (_mode == mSeries && _acqState == acqRunning) {
      navStop = gtk_button_new_with_label("Stop acquisition");
      gtk_widget_set_can_focus(navStop, FALSE);
      gtk_widget_set_tooltip_text(navStop,
				  "Stop recording; keep the spectra acquired so far");
      g_signal_connect(G_OBJECT(navStop), "clicked", G_CALLBACK(onStop), NULL);
      gtk_box_pack_end(GTK_BOX(bar), navStop, FALSE, FALSE, 0);
    }

    gtk_box_pack_start(GTK_BOX(vbox), bar, FALSE, FALSE, 0);
  }

  gtk_container_add(GTK_CONTAINER(win), vbox);

  g_signal_connect(G_OBJECT(win), "destroy",
		   G_CALLBACK(onWindowDestroy), NULL);
  g_signal_connect(G_OBJECT(win), "key_press_event",
		   G_CALLBACK(keyPress), NULL);

  g_signal_connect(G_OBJECT(drArea), "draw", G_CALLBACK(plotSpc), NULL);
  g_signal_connect(G_OBJECT(drArea), "button_press_event",
		   G_CALLBACK(mouseButton), NULL);

  // parameters window --------------------------------------------------------
  parWin = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  gtk_window_set_default_size(GTK_WINDOW(parWin), PAR_WIDTH, PAR_HEIGHT);
  snprintf(str, sizeof(str), "%s: parameters", title);
  gtk_window_set_title(GTK_WINDOW(parWin), str);

  GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
				 GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);

  parLabel = gtk_label_new("");
  gtk_label_set_xalign(GTK_LABEL(parLabel), 0.0);
  gtk_label_set_yalign(GTK_LABEL(parLabel), 0.0);
  gtk_label_set_selectable(GTK_LABEL(parLabel), TRUE);	// allow copying
  gtk_widget_set_can_focus(parLabel, FALSE);	// keep keys for the window
  gtk_widget_set_margin_start(parLabel, 14);
  gtk_widget_set_margin_end(parLabel, 14);
  gtk_widget_set_margin_top(parLabel, 12);
  gtk_widget_set_margin_bottom(parLabel, 12);

  PangoAttrList *attrs = pango_attr_list_new();
  pango_attr_list_insert(attrs, pango_attr_family_new("Monospace"));
  pango_attr_list_insert(attrs, pango_attr_size_new(PAR_FONT_SZ * PANGO_SCALE));
  gtk_label_set_attributes(GTK_LABEL(parLabel), attrs);
  pango_attr_list_unref(attrs);

  gtk_container_add(GTK_CONTAINER(scroll), parLabel);
  gtk_container_add(GTK_CONTAINER(parWin), scroll);

  g_signal_connect(G_OBJECT(parWin), "destroy",
		   G_CALLBACK(onWindowDestroy), NULL);
  g_signal_connect(G_OBJECT(parWin), "key_press_event",
		   G_CALLBACK(keyPress), NULL);

  // parameters on the left, graph on the right -------------------------------
  gtk_window_move(GTK_WINDOW(parWin), WIN_X, WIN_Y);
  gtk_window_move(GTK_WINDOW(win), WIN_X + PAR_WIDTH + WIN_GAP, WIN_Y);

  refresh();

  gtk_widget_show_all(parWin);
  gtk_widget_show_all(win);

  gtk_widget_grab_focus(drArea);
}

//------------------------------------------------------------------------------

static void onWindowDestroy(GtkWidget *widget, gpointer)
{
  if (widget == parWin) {	// parameters window alone: keep graph
    parWin = NULL;
    parLabel = NULL;
    return;
  }

  if (widget == win) {		// graph window: leave the mode
    win = NULL;
    drArea = NULL;
    navSpin = navOf = navStop = NULL;

    if (parWin) {
      gtk_widget_destroy(parWin);	// re-enters with widget == parWin
    }

    gtk_main_quit();
  }
}

//------------------------------------------------------------------------------

static void closeWindows(void)
{
  if (win) {
    gtk_widget_destroy(win);	// also destroys the parameters window
  }
}

//------------------------------------------------------------------------------

static void refresh(void)
{
  if (drArea) {
    gtk_widget_queue_draw(drArea);
  }

  updateParameters();
  updateNav();
}

//==============================================================================
//	Pages

static size_t availablePages(void)
{
  if (_mode == mTune || !pagesPtr || setsPtr->n == 0) {
    return 0;
  }

  return pagesPtr->size() / setsPtr->n;
}

//------------------------------------------------------------------------------

static void loadPage(void)
{
  size_t n = setsPtr->n;
  size_t avail = availablePages();

  if (avail == 0) {
    _prIndex = 0;
    _page.clear();
    return;
  }

  if (_prIndex < 0) {
    _prIndex = 0;
  }
  else if (static_cast<size_t>(_prIndex) >= avail) {
    _prIndex = avail - 1;
  }

  _page.assign(pagesPtr->begin() + n * _prIndex,
	       pagesPtr->begin() + n * (_prIndex + 1));
}

//------------------------------------------------------------------------------

static void gotoPage(long idx)
{
  _prIndex = idx;
  loadPage();

  // follow new spectra only while the newest page is being viewed
  size_t avail = availablePages();
  _follow = (avail == 0) || (static_cast<size_t>(_prIndex) == avail - 1);

  if (win) {
    refresh();
  }
}

//------------------------------------------------------------------------------

static GtkWidget *navButton(const char *label, const char *tip, int code)
{
  GtkWidget *b = gtk_button_new_with_label(label);

  gtk_widget_set_can_focus(b, FALSE);	// arrow keys stay with the window
  gtk_widget_set_tooltip_text(b, tip);
  g_signal_connect(G_OBJECT(b), "clicked", G_CALLBACK(onNavButton),
		   GINT_TO_POINTER(code));

  return b;
}

static void onNavButton(GtkButton *, gpointer code)
{
  switch (GPOINTER_TO_INT(code)) {
  case 0: gotoPage(0); break;
  case 1: gotoPage(_prIndex - 1); break;
  case 2: gotoPage(_prIndex + 1); break;
  case 3: gotoPage(static_cast<long>(availablePages()) - 1); break;
  }
}

static void onSpinChanged(GtkSpinButton *spin, gpointer)
{
  if (_navUpdating) {
    return;
  }

  gotoPage(gtk_spin_button_get_value_as_int(spin) - 1);
}

static void onSpinActivate(GtkEntry *, gpointer)
{
  if (drArea) {
    gtk_widget_grab_focus(drArea);	// give the keys back to the graph
  }
}

static void onStop(GtkButton *, gpointer)
{
  if (_acqState == acqRunning) {
    _acqState = acqStopped;
  }

  refresh();
}

//------------------------------------------------------------------------------

static void updateNav(void)
{
  char str[MAX_LENGTH];

  if (!navSpin || !navOf) {
    return;
  }

  size_t avail = availablePages();

  _navUpdating = true;

  gtk_spin_button_set_range(GTK_SPIN_BUTTON(navSpin), 1,
			    static_cast<double>(std::max<size_t>(avail, 1)));

  if (!gtk_widget_has_focus(navSpin)) {	// do not disturb typing
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(navSpin),
			      avail ? _prIndex + 1 : 1);
  }

  _navUpdating = false;

  if (_mode == mSeries && _acqState == acqRunning) {
    snprintf(str, sizeof(str), "of %zu  (recording %zu of %zu)",
	     avail, std::min(avail + 1, _nRequested), _nRequested);
  }
  else {
    snprintf(str, sizeof(str), "of %zu", avail);
  }

  gtk_label_set_text(GTK_LABEL(navOf), str);

  if (navStop) {
    gtk_widget_set_sensitive(navStop, _acqState == acqRunning);
  }
}

//==============================================================================

static gboolean checkEPRStatus(gpointer)
{
  if (statusPtr->load(std::memory_order_relaxed) & EPR::interrupt) {
    closeWindows();
  }

  return TRUE;				// TRUE to be called repeatedly
}

//==============================================================================
//	Acquisition (tune and series modes), runs whenever GTK is idle

static gboolean acquire(gpointer)
{
  if (!win) {
    return TRUE;		// windows are gone, gtk_main is about to return
  }

  if (_mode == mSeries && _acqState != acqRunning) {	// stopped by user
    _acqSource = 0;
    refresh();
    return FALSE;		// FALSE removes this source
  }

  eprInstrPtr->retriggerableScan(*rawDataPtr, *setsPtr, *statusPtr);

  EPR::status_t st = statusPtr->load(std::memory_order_relaxed);

  if (st & (EPR::rlperror | EPR::interrupt)) {
    if (_mode == mSeries) {
      _acqState = (st & EPR::rlperror) ? acqFailed : acqStopped;
    }

    closeWindows();
    return TRUE;	// source is removed in runMainLoop after gtk_main
  }

  if (_mode == mTune) {
    mergeProjections(_page, *rawDataPtr, *setsPtr);
    _prIndex++;

    refresh();
    return TRUE;			// TRUE to be called repeatedly
  }

  // series: append the new spectrum as the next page
  std::vector<double> spc;
  mergeProjections(spc, *rawDataPtr, *setsPtr);

  serPtr->spc.insert(serPtr->spc.end(), spc.begin(), spc.end());
  serPtr->t.push_back((g_get_monotonic_time() - _acqT0) / 1.0e6);
  serPtr->end = time(NULL);

  if (_follow) {
    _prIndex = static_cast<long>(availablePages()) - 1;
    loadPage();
  }

  if (availablePages() >= _nRequested) {
    _acqState = acqDone;
    _acqSource = 0;
    refresh();
    return FALSE;			// series complete
  }

  refresh();
  return TRUE;
}

//==============================================================================
//	Parameters window

static void appendf(std::string &s, const char *fmt, ...)
  __attribute__((format(printf, 2, 3)));

static void appendf(std::string &s, const char *fmt, ...)
{
  char line[MAX_LENGTH];
  va_list ap;

  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);

  s += line;
}

static inline double markerField(double fx)
{
  return setsPtr->cfGauss - setsPtr->swGauss / 2.0 + fx * setsPtr->swGauss;
}

static inline double markerVolt(double fy)
{
  return (0.5 - fy) * 2.0 * _yScale[_isc];
}

static void appendDuration(std::string &txt, const char *name, double sec)
{
  long s = static_cast<long>(std::lround(sec));

  if (s >= 3600) {
    appendf(txt, "  %-23s%ld:%02ld:%02ld\n", name,
	    s / 3600, (s / 60) % 60, s % 60);
  }
  else {
    appendf(txt, "  %-23s%ld:%02ld\n", name, s / 60, s % 60);
  }
}

static void updateParameters(void)
{
  if (!parLabel || !setsPtr) {
    return;
  }

  const EPR::settings &s = *setsPtr;
  std::string txt;

  const char *distr = "";
  const char *order = "";

  switch (s.grDistr) {
  case EPR::gm3d:   distr = "gm3d sphere"; break;
  case EPR::hcp:    distr = "hcp volume";  break;
  case EPR::spi:    distr = "spi cubic";   break;
  case EPR::custom: distr = "custom";      break;
  }

  switch (s.grOrder) {
  case EPR::ascend:  order = "ascend";  break;
  case EPR::descend: order = "descend"; break;
  case EPR::spiral:  order = "spiral";  break;
  case EPR::random:  order = "random";  break;
  case EPR::snake:   order = "snake";   break;
  }

  // settings ------------------------------------------------------------------
  appendf(txt, "SETTINGS\n");
  appendf(txt, "  Mode                   %s\n",
	  _mode == mTune ? "tuning (live)" :
	  _mode == mShow ? "recorded projections" : "spectra series");

  if (s.cfAuto) {
    appendf(txt, "  Center field           %.3f G  (auto %c %.3f G)\n",
	    s.cfGauss, s.cfShift < 0.0 ? '-' : '+', fabs(s.cfShift));
  }
  else {
    appendf(txt, "  Center field           %.3f G\n", s.cfGauss);
  }

  appendf(txt, "  Sweep width            %.3f G\n", s.swGauss);
  appendf(txt, "  Field range            %.3f ... %.3f G\n",
	  s.cfGauss - s.swGauss / 2.0, s.cfGauss + s.swGauss / 2.0);
  appendf(txt, "  Sweep time             %.3e s\n", s.swTime);
  appendf(txt, "  Number of points       %zu (+ %zu)\n", s.n, s.trigPulse);

  if (_mode == mShow) {
    int sec = static_cast<int>(std::ceil(s.swTime * (s.nTrigs + 0.5)));

    appendf(txt, "  Number of projections  %zu x %zu\n", s.k3, s.nScans);
    appendf(txt, "  Acquisition time       %d:%02d\n", sec / 60, sec % 60);

    if (s.grDistr == EPR::custom) {
      appendf(txt, "  Gradients file         %s\n", s.grFile);
    }
    else {
      appendf(txt, "  Gradients              %s (%s)\n", distr, order);
      appendf(txt, "  Maximum gradient       %.3f G/cm\n", s.maxGr);
      appendf(txt, "  Gradient dithering     %.3f\n", s.dither);
    }
  }
  else {
    appendf(txt, "  Scans per spectrum     %zu\n", s.nScans);
  }

  // series --------------------------------------------------------------------
  if (_mode == mSeries && serPtr) {
    const EPR::series &ser = *serPtr;
    size_t m = ser.t.size();
    char tbuf[64];

    appendf(txt, "\nSERIES\n");
    appendf(txt, "  Spectra                %zu / %zu\n", m, _nRequested);
    appendf(txt, "  Status                 %s\n",
	    _acqState == acqRunning ? "acquiring..." :
	    _acqState == acqDone    ? "complete" :
	    _acqState == acqStopped ? "stopped" :
	    _acqState == acqFailed  ? "acquisition error" : "recorded");

    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", localtime(&ser.start));
    appendf(txt, "  Started                %s\n", tbuf);

    if (m > 0) {
      double perSpc = ser.t.back() / m;

      appendDuration(txt, "Elapsed", ser.t.back());
      appendf(txt, "  Time per spectrum      %.3f s\n", perSpc);

      if (_acqState == acqRunning && _nRequested > m) {
	appendDuration(txt, "Remaining (approx.)", perSpc * (_nRequested - m));
      }
    }
  }

  // current data --------------------------------------------------------------
  appendf(txt, "\nCURRENT DATA\n");

  if (_mode == mTune) {
    appendf(txt, "  Scan #                 %ld\n", _prIndex + 1);
  }
  else if (_mode == mShow) {
    appendf(txt, "  Projection #           %ld / %zu\n", _prIndex + 1, s.k3);

    if (xyzPtr && _prIndex >= 0
	&& static_cast<size_t>(_prIndex) < s.k3) {

      const std::vector<double> &xyz = *xyzPtr;
      double gx = xyz[_prIndex];
      double gy = xyz[s.k3 + _prIndex];
      double gz = xyz[s.k3 * 2 + _prIndex];

      appendf(txt, "  Gradient X, Y, Z       %.3f, %.3f, %.3f G/cm\n",
	      gx, gy, gz);
      appendf(txt, "  Gradient |G|           %.3f G/cm\n",
	      std::sqrt(gx * gx + gy * gy + gz * gz));
    }
  }
  else if (availablePages() > 0) {
    appendf(txt, "  Spectrum #             %ld / %zu%s\n",
	    _prIndex + 1, availablePages(),
	    (_acqState == acqRunning && _follow) ? "  (following newest)" : "");

    if (serPtr && static_cast<size_t>(_prIndex) < serPtr->t.size()) {
      appendf(txt, "  Recorded at            %.3f s after start\n",
	      serPtr->t[_prIndex]);
    }
  }

  appendf(txt, "  Y scale                \u00b1%.3f V\n", _yScale[_isc]);

  if (!_page.empty()) {
    auto mm = std::minmax_element(_page.begin(), _page.end());
    size_t iMax = mm.second - _page.begin();
    size_t n = _page.size();
    double fMax = (n > 1) ? markerField(static_cast<double>(iMax) / (n - 1))
      : s.cfGauss;

    appendf(txt, "  Signal min / max       %.4f / %.4f V\n",
	    *mm.first, *mm.second);
    appendf(txt, "  Peak-to-peak           %.4f V\n", *mm.second - *mm.first);
    appendf(txt, "  Field at maximum       %.3f G\n", fMax);
  }
  else {
    appendf(txt, "  Signal                 (waiting for data)\n");
  }

  // markers -------------------------------------------------------------------
  appendf(txt, "\nMARKERS\n");
  appendf(txt, "  X1 / X2                %.3f / %.3f G\n",
	  markerField(_x1), markerField(_x2));
  appendf(txt, "  dX                     %.3f G\n",
	  fabs(_x1 - _x2) * s.swGauss);
  appendf(txt, "  Y1 / Y2                %.4f / %.4f V\n",
	  markerVolt(_y1), markerVolt(_y2));
  appendf(txt, "  dY                     %.4f V\n",
	  fabs(_y1 - _y2) * _yScale[_isc] * 2.0);
  appendf(txt, "  Active                 %s, %s\n",
	  _xActive ? "X2" : "X1", _yActive ? "Y2" : "Y1");

  // keys ----------------------------------------------------------------------
  appendf(txt, "\nKEYS\n");
  appendf(txt, "  Up / Down              change Y scale\n");
  if (_mode != mTune) {
    appendf(txt, "  Left/Right, PgUp/PgDn  previous / next page\n");
    appendf(txt, "  Shift / Ctrl + arrow   page -/+ 10 / 100\n");
    appendf(txt, "  Home / End             first / last page\n");
  }
  appendf(txt, "  Click / Ctrl+Click     set X / Y marker\n");
  appendf(txt, "  Tab / Ctrl+Tab         switch X / Y marker\n");
  appendf(txt, "  Esc                    close\n");

  gtk_label_set_text(GTK_LABEL(parLabel), txt.c_str());
}

//==============================================================================
//	Graph window

static double niceStep(double raw)
{
  if (!(raw > 0.0) || !std::isfinite(raw)) {
    return 1.0;
  }

  double p = std::pow(10.0, std::floor(std::log10(raw)));
  double f = raw / p;
  double nf = (f < 1.5) ? 1.0 : (f < 3.0) ? 2.0 : (f < 7.0) ? 5.0 : 10.0;

  return nf * p;
}

static int stepDecimals(double step)
{
  int d = static_cast<int>(-std::floor(std::log10(step) + 1e-9));
  return d < 0 ? 0 : d;
}

static gboolean plotSpc(GtkWidget *widget, cairo_t *cr, gpointer)
{
  size_t i, n;
  double v, px, py;
  char str[MAX_LENGTH];
  cairo_text_extents_t ext;

  const std::vector<double> &spc = _page;
  n = spc.size();

  const double cw = gtk_widget_get_allocated_width(widget);
  const double ch = gtk_widget_get_allocated_height(widget);

  _pa.x = MARGIN_L;
  _pa.y = MARGIN_T;
  _pa.w = std::max(cw - MARGIN_L - MARGIN_R, 1.0);
  _pa.h = std::max(ch - MARGIN_T - MARGIN_B, 1.0);

  const double ys = _yScale[_isc];
  const double fLo = setsPtr->cfGauss - setsPtr->swGauss / 2.0;
  const double fHi = setsPtr->cfGauss + setsPtr->swGauss / 2.0;

  // background
  cairo_set_source_rgb(cr, 0.0, 0.0, 0.0);
  cairo_paint(cr);

  cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL,
			 CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(cr, FONT_SZ * 0.8);

  // X grid & tick labels (magnetic field, G)
  if (fHi > fLo) {
    double step = niceStep((fHi - fLo) / 8.0);
    int dec = stepDecimals(step);

    for (v = std::ceil(fLo / step) * step; v <= fHi + step * 1e-6; v += step) {
      px = _pa.x + (v - fLo) / (fHi - fLo) * _pa.w;

      cairo_set_source_rgb(cr, 0.18, 0.18, 0.18);
      cairo_move_to(cr, px, _pa.y);
      cairo_line_to(cr, px, _pa.y + _pa.h);
      cairo_set_line_width(cr, 1.0);
      cairo_stroke(cr);

      snprintf(str, sizeof(str), "%.*f", dec, v);
      cairo_text_extents(cr, str, &ext);
      cairo_set_source_rgb(cr, 0.8, 0.8, 0.8);
      cairo_move_to(cr, px - ext.width / 2.0 - ext.x_bearing,
		    _pa.y + _pa.h + FONT_SZ * 1.2);
      cairo_show_text(cr, str);
    }
  }

  // Y grid & tick labels (signal, V)
  {
    double step = niceStep(2.0 * ys / 8.0);
    int dec = stepDecimals(step);

    for (v = std::ceil(-ys / step) * step; v <= ys + step * 1e-6; v += step) {
      py = _pa.y + _pa.h / 2.0 - v / ys * _pa.h / 2.0;

      cairo_set_source_rgb(cr, 0.18, 0.18, 0.18);
      cairo_move_to(cr, _pa.x, py);
      cairo_line_to(cr, _pa.x + _pa.w, py);
      cairo_set_line_width(cr, 1.0);
      cairo_stroke(cr);

      snprintf(str, sizeof(str), "%.*f", dec,
	       std::fabs(v) < step * 1e-6 ? 0.0 : v);
      cairo_text_extents(cr, str, &ext);
      cairo_set_source_rgb(cr, 0.8, 0.8, 0.8);
      cairo_move_to(cr, _pa.x - ext.width - ext.x_bearing - 8.0,
		    py - ext.height / 2.0 - ext.y_bearing);
      cairo_show_text(cr, str);
    }
  }

  // centre lines (centre field and zero signal)
  cairo_set_source_rgb(cr, 0.4, 0.4, 0.4);
  cairo_move_to(cr, _pa.x, _pa.y + _pa.h / 2.0);
  cairo_line_to(cr, _pa.x + _pa.w, _pa.y + _pa.h / 2.0);
  cairo_move_to(cr, _pa.x + _pa.w / 2.0, _pa.y);
  cairo_line_to(cr, _pa.x + _pa.w / 2.0, _pa.y + _pa.h);
  cairo_set_line_width(cr, 1.5);
  cairo_stroke(cr);

  // plot frame
  cairo_set_source_rgb(cr, 0.7, 0.7, 0.7);
  cairo_rectangle(cr, _pa.x, _pa.y, _pa.w, _pa.h);
  cairo_set_line_width(cr, 1.0);
  cairo_stroke(cr);

  // axis titles
  cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
  cairo_set_font_size(cr, FONT_SZ * 0.9);

  snprintf(str, sizeof(str), "Magnetic field, G");
  cairo_text_extents(cr, str, &ext);
  cairo_move_to(cr, _pa.x + _pa.w / 2.0 - ext.width / 2.0,
		ch - FONT_SZ * 0.6);
  cairo_show_text(cr, str);

  snprintf(str, sizeof(str), "Signal, V");
  cairo_text_extents(cr, str, &ext);
  cairo_save(cr);
  cairo_move_to(cr, FONT_SZ * 1.2, _pa.y + _pa.h / 2.0 + ext.width / 2.0);
  cairo_rotate(cr, -M_PI / 2.0);
  cairo_show_text(cr, str);
  cairo_restore(cr);

  // graph title
  cairo_set_font_size(cr, FONT_SZ);

  if (_mode == mTune) {
    snprintf(str, sizeof(str), "Tuning, scan #%ld   %.2f \u00b1 %.2f G",
	     _prIndex + 1, setsPtr->cfGauss, setsPtr->swGauss / 2.0);
  }
  else if (_mode == mShow) {
    snprintf(str, sizeof(str), "Projection #%ld of %zu   %.2f \u00b1 %.2f G",
	     _prIndex + 1, setsPtr->k3,
	     setsPtr->cfGauss, setsPtr->swGauss / 2.0);
  }
  else if (n == 0) {
    snprintf(str, sizeof(str), "Waiting for spectrum #1 of %zu", _nRequested);
  }
  else if (serPtr && static_cast<size_t>(_prIndex) < serPtr->t.size()) {
    snprintf(str, sizeof(str), "Spectrum #%ld of %zu   t = %.2f s   "
	     "%.2f \u00b1 %.2f G", _prIndex + 1, _nRequested,
	     serPtr->t[_prIndex], setsPtr->cfGauss, setsPtr->swGauss / 2.0);
  }
  else {
    snprintf(str, sizeof(str), "Spectrum #%ld of %zu",
	     _prIndex + 1, _nRequested);
  }

  cairo_move_to(cr, _pa.x, MARGIN_T - FONT_SZ * 0.8);
  cairo_show_text(cr, str);

  // data trace, clipped to the plot area
  cairo_save(cr);
  cairo_rectangle(cr, _pa.x, _pa.y, _pa.w, _pa.h);
  cairo_clip(cr);

  if (n >= 2) {
    cairo_set_source_rgb(cr, 0.25, 1.0, 0.25);
    cairo_new_path(cr);

    for (i = 0; i < n; ++i) {
      px = _pa.x + static_cast<double>(i) / (n - 1) * _pa.w;
      py = _pa.y + _pa.h / 2.0 - spc[i] / ys * _pa.h / 2.0;
      cairo_line_to(cr, px, py);
    }

    cairo_set_line_width(cr, 1.5);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_stroke(cr);
  }

  // markers
  cairo_set_source_rgb(cr, 1.0, 0.0, 0.0);
  cairo_move_to(cr, _pa.x + _pa.w * _x1, _pa.y);
  cairo_line_to(cr, _pa.x + _pa.w * _x1, _pa.y + _pa.h);
  cairo_set_line_width(cr, _xActive ? 1.0 : 2.0);
  cairo_stroke(cr);

  cairo_move_to(cr, _pa.x + _pa.w * _x2, _pa.y);
  cairo_line_to(cr, _pa.x + _pa.w * _x2, _pa.y + _pa.h);
  cairo_set_line_width(cr, _xActive ? 2.0 : 1.0);
  cairo_stroke(cr);

  cairo_set_source_rgb(cr, 0.0, 0.25, 1.0);
  cairo_move_to(cr, _pa.x, _pa.y + _pa.h * _y1);
  cairo_line_to(cr, _pa.x + _pa.w, _pa.y + _pa.h * _y1);
  cairo_set_line_width(cr, _yActive ? 1.0 : 2.0);
  cairo_stroke(cr);

  cairo_move_to(cr, _pa.x, _pa.y + _pa.h * _y2);
  cairo_line_to(cr, _pa.x + _pa.w, _pa.y + _pa.h * _y2);
  cairo_set_line_width(cr, _yActive ? 2.0 : 1.0);
  cairo_stroke(cr);

  cairo_restore(cr);

  return TRUE;		// TRUE to stop other handlers from being envoked
}

//==============================================================================
//	Keyboard (both windows) and mouse (graph)

static gboolean keyPress(GtkWidget *widget, GdkEventKey *event, gpointer)
{
  const guint key = event->keyval;
  const bool ctrl = event->state & GDK_CONTROL_MASK;
  const bool shift = event->state & GDK_SHIFT_MASK;
  const bool paged = (_mode != mTune);
  const long step = ctrl ? 100 : shift ? 10 : 1;

  if (key == GDK_KEY_Escape) {
    closeWindows();
    return TRUE;
  }

  // let the page number box receive typing
  if (navSpin && gtk_widget_has_focus(navSpin)) {
    return FALSE;
  }

  switch (key) {
  case GDK_KEY_Up:
    if (_isc < _yScale.size() - 1) {
      _isc++;
    }
    break;

  case GDK_KEY_Down:
    if (_isc > 0) {
      _isc--;
    }
    break;

  case GDK_KEY_Tab:
    if (ctrl) {
      _yActive = !(_yActive);
    }
    else {
      _xActive = !(_xActive);
    }
    break;

  case GDK_KEY_Left:
  case GDK_KEY_Page_Up:
    if (!paged) return FALSE;
    gotoPage(_prIndex - step);
    return TRUE;

  case GDK_KEY_Right:
  case GDK_KEY_Page_Down:
    if (!paged) return FALSE;
    gotoPage(_prIndex + step);
    return TRUE;

  case GDK_KEY_Home:
    if (!paged) return FALSE;
    gotoPage(0);
    return TRUE;

  case GDK_KEY_End:
    if (!paged) return FALSE;
    gotoPage(static_cast<long>(availablePages()) - 1);
    return TRUE;

  default:
    return FALSE;	// not ours, let GTK handle it
  }

  refresh();

  return TRUE;		// TRUE to stop other handlers from being envoked
}

//------------------------------------------------------------------------------

static gboolean mouseButton(GtkWidget *widget,
			    GdkEventButton *event, gpointer ignored)
{
  if (event->button != 1) {
    return TRUE;
  }

  gtk_widget_grab_focus(widget);	// keys back to the graph

  // position relative to the plot area, clamped to [0, 1]
  double fx = std::min(std::max((event->x - _pa.x) / _pa.w, 0.0), 1.0);
  double fy = std::min(std::max((event->y - _pa.y) / _pa.h, 0.0), 1.0);

  if (event->state & GDK_CONTROL_MASK) {
    if (_yActive) {
      _y2 = fy;
    }
    else {
      _y1 = fy;
    }
  }
  else {
    if (_xActive) {
      _x2 = fx;
    }
    else {
      _x1 = fx;
    }
  }

  refresh();

  return TRUE;		// TRUE to stop other handlers from being envoked
}
