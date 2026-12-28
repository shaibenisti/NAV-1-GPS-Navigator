// =============================================================================
//  Map app: the main screen of NAV-1. The offline street map (/maps/israel.pmtiles on the SD card) fills the
//  screen; what you can do now is in a panel at the bottom. The same map shows every step of a trip:
//    idle          Start trip, Trips / Places / Home        (no GPS yet: a card on top says so)
//    recording     speed, distance, altitude, Finish trip    -> Speed page (big digits)
//    guiding       chip on top with arrow and distance       -> Arrow page (compass rose)
//    off the route, arrived, point held on the map (go there / save it)
//    trip finished, a saved trip, a saved place              (from the Saved app)
//  View (which of these) is derived from the services' state every update; changing it rebuilds the overlay
//  only, the map below stays. Rendering happens in the MapRender task; the picture is larger than the screen
//  (MapRender::MARGIN): the view slides over it with the position or the finger, and a new one is rendered
//  before its edge is reached or when the zoom changes. Product UI only.
// =============================================================================
#include "App.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <math.h>
#include "../services/Backlight.h"
#include "../services/Geo.h"
#include "../services/Location.h"
#include "../services/MapRender.h"
#include "../services/Navigator.h"
#include "../services/Places.h"
#include "../services/Settings.h"
#include "../services/TripRecorder.h"
#include "../shell/Shell.h"
#include "../ui/NavUi.h"
#include "../ui/TripUi.h"
#include "../ui/Ui.h"
#include "../ui/UiText.h"

namespace {

constexpr const char *MAP_FILE = "/maps/israel.pmtiles";
constexpr float ZOOMS[] = { 11.0f, 12.0f, 13.0f, 14.0f, 15.0f, 15.5f, 16.0f, 16.5f, 17.0f, 17.5f };
constexpr int N_ZOOM = sizeof(ZOOMS) / sizeof(ZOOMS[0]);
constexpr int CONSOLE_ZOOM = 2;                               // "map zoom 0" = ZOOMS[2]
constexpr float ZOOM_START = 15.5f;
constexpr int SLIDE_MAX = MapRender::MARGIN;                  // how far the view can slide over the picture
constexpr int RENDER_AT = SLIDE_MAX / 2;                      // slid this far: render the next one
constexpr int SLIDE_MIN = 2;                                  // following: smaller steps are not worth a redraw
constexpr uint32_t FRAME_POLL_MS = 40;
constexpr int MARK = 60;                                      // position marker size (Ui::position)
constexpr int DRAG_MIN = 12;                                  // px before a touch counts as a drag
constexpr uint32_t DRAG_UPDATE_MS = 120;                      // the picture follows the finger at most this often (full redraw ~0.2 s)
constexpr uint32_t TRACK_REFRESH_MS = 15000;
constexpr uint32_t NO_FIX_CARD_MS = 4000;                     // a short gap is not worth a card

enum View : uint8_t { V_NONE, V_IDLE, V_REC, V_GUIDE, V_OFF, V_ARRIVED, V_PICK, V_SPEED, V_ARROW, V_DONE, V_TRIP, V_PLACE };
enum Page : uint8_t { P_MAP, P_SPEED, P_ARROW, P_DONE, P_TRIP, P_PLACE };

struct Parts {                                                // objects of the open app; the overlay's are renewed with every View
  lv_obj_t *content, *img, *line, *marker, *startDot, *endDot, *pin, *status, *over;
  lv_obj_t *recenter, *needle;
  lv_obj_t *noGps, *noGpsTitle, *noGpsText, *noGpsBar, *start;
  lv_obj_t *speed, *kmh, *dist, *alt;
  lv_obj_t *chipArrow, *chipDist, *chipSub, *dial;
  lv_obj_t *stat[6], *title, *sub;
};
Parts s_ui = {};
View s_view = V_NONE;
bool s_viewRec = false, s_viewNoFix = false;                  // what else the overlay was built for
Page s_page = P_MAP;
lv_point_precise_t s_linePts[2];
uint32_t s_pinRev = 0, s_navRev = 0;     // Places / Navigator revisions the pins and the route were set for
double s_pickLat = 0, s_pickLon = 0;     // point held on the map
bool s_pick = false;
bool s_offSeen = false;                  // "Continue" on the off-route message: not again until back on the route
lv_image_dsc_t s_dsc;
bool s_outdoorSaid = false;              // the missing file was reported
MapRender::Req s_shown;                  // what the displayed picture was rendered for
bool s_haveShown = false, s_started = false;
float s_zoom = ZOOM_START;
double s_lon = 0, s_lat = 0;             // latest GPS position
bool s_havePos = false, s_fix = false;
uint32_t s_fixMs = 0;
bool s_follow = true;
bool s_headingUp = false;                // picture turned so the direction of travel is up
double s_vLon = 0, s_vLat = 0;           // view centre when not following (or without GPS)
bool s_haveView = false;
float s_heading = 0;
float s_speedKmh = 0;
uint32_t s_lastReqMs = 0, s_lastTrackMs = 0, s_lastSaveMs = 0;
// drag
bool s_pressed = false, s_dragging = false;
int s_startX = 0, s_startY = 0, s_dragX = 0, s_dragY = 0;
int s_imgX = 0, s_imgY = 0;              // where the picture lies on the screen
lv_timer_t *s_timer = nullptr;           // takes finished pictures
uint32_t s_dragMs = 0;
// a shown trip: just finished (P_DONE) or a saved one (P_TRIP)
TripRecorder::Summary s_trip = {};
bool s_tripPending = false;              // its track is being read
bool s_backPending = false;              // "Take me back" waits for the trip's files
double s_ends[4] = {};                   // start lat, lon, end lat, lon
bool s_haveEnds = false;
int s_place = -1;                        // P_PLACE

bool tripPage() { return s_page == P_DONE || s_page == P_TRIP; }
int centreY() { return s_page == P_MAP || s_page == P_SPEED || s_page == P_ARROW ? 330 : 300; }   // middle of the map that is not covered

void refreshView();

// ---- overlays drawn into the picture --------------------------------------------------------------
void refreshTrack() {                                         // the recording trip
  s_lastTrackMs = millis();
  if (tripPage()) return;                                     // a finished trip is already set
  if (!TripRecorder::recording()) { MapRender::setTrack(nullptr, nullptr, 0); return; }
  constexpr int N = TripRecorder::TRACK_MAX;
  float *lat = (float *)heap_caps_malloc(sizeof(float) * N * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);   // not static: internal RAM is tight
  if (!lat) return;
  float *lon = lat + N;
  const int n = TripRecorder::liveTrack(lat, lon);
  MapRender::setTrack(lat, lon, n > 1 ? n : 0);
  heap_caps_free(lat);
}

// Saved places and the destination as pins; the route being followed
void refreshNavOverlays() {
  s_pinRev = Places::revision();
  s_navRev = Navigator::revision();
  if (tripPage()) { MapRender::setPins(nullptr, 0); MapRender::setRoute(nullptr, nullptr, 0); return; }   // only the trip
  MapRender::Pin *pins = (MapRender::Pin *)heap_caps_malloc(sizeof(MapRender::Pin) * MapRender::MAX_PINS, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!pins) return;
  int n = 0;
  const Navigator::Status st = Navigator::status();
  const bool dest = Navigator::mode() == Navigator::Mode::Place;
  for (int i = 0; i < Places::count() && n < MapRender::MAX_PINS - 1; i++) {
    Places::Place p;
    Places::get(i, p);
    if (dest && fabs(p.lat - st.destLat) < 1e-6 && fabs(p.lon - st.destLon) < 1e-6) continue;   // drawn as the destination
    pins[n].lat = (float)p.lat; pins[n].lon = (float)p.lon;
    pins[n].kind = s_page == P_PLACE && i == s_place ? MapRender::PIN_DEST : MapRender::PIN_PLACE;
    strlcpy(pins[n].name, p.name, sizeof(pins[n].name));
    n++;
  }
  if (Navigator::active() && (st.destLat != 0 || st.destLon != 0)) {   // the destination (a route: its end)
    pins[n].lat = (float)st.destLat; pins[n].lon = (float)st.destLon; pins[n].kind = MapRender::PIN_DEST;
    strlcpy(pins[n].name, dest ? st.name : "", sizeof(pins[n].name));
    n++;
  }
  MapRender::setPins(pins, n);
  heap_caps_free(pins);
  const float *lat, *lon;
  const int rn = Navigator::route(&lat, &lon);
  MapRender::setRoute(lat, lon, rn);
}

// ---- view -----------------------------------------------------------------------------------------
// Position the next picture is centred on. Following in a car: a little ahead of the position (the direction of
// travel), so the picture lasts longer before it has to be rendered again.
void viewCentre(double &lon, double &lat) {
  if (!(s_follow && s_havePos)) { lon = s_vLon; lat = s_vLat; return; }
  lon = s_lon; lat = s_lat;
  if (s_headingUp || s_speedKmh < 8) return;
  const double mpp = MapRender::metersPerPixel(s_lat, s_zoom);
  const double ahead = fmin(60.0, s_speedKmh / 3.6 * 10.0 / mpp) * mpp;           // up to 60 px, ~10 s of travel
  const double th = s_heading * M_PI / 180.0;
  lat += ahead * cos(th) / 110540.0;
  lon += ahead * sin(th) / (111320.0 * cos(s_lat * M_PI / 180.0));
}

int baseY() { return -SLIDE_MAX; }                             // the same margin above and below the screen

// Slides the picture so that the view is where it should be. Returns how far that is from the picture's middle (px;
// beyond SLIDE_MAX the picture does not reach: it stays at its edge until the next one is there).
int slideView() {
  if (!s_haveShown) return 0;
  int px, py, tx = Ui::W / 2, ty = centreY();
  if (s_shown.headingUp && s_follow && s_havePos) {
    MapRender::pixelOf(s_shown, s_lon, s_lat, px, py);
    ty = Ui::H / 2 + MapRender::AHEAD_Y;
  } else {
    double lon, lat;
    viewCentre(lon, lat);
    MapRender::pixelOf(s_shown, lon, lat, px, py);
  }
  const int x = tx - px, y = ty - py, by = baseY();
  const int far = max(abs(x + SLIDE_MAX), abs(y - by));
  const bool edge = s_follow && s_havePos;                     // a dragged view stays where the finger left it
  const int cx = edge ? constrain(x, -2 * SLIDE_MAX, 0) : x, cy = edge ? constrain(y, by - SLIDE_MAX, by + SLIDE_MAX) : y;
  if (abs(cx - s_imgX) >= SLIDE_MIN || abs(cy - s_imgY) >= SLIDE_MIN) {
    s_imgX = cx; s_imgY = cy;
    lv_obj_set_pos(s_ui.img, cx, cy);
  }
  return far;
}

// Where a position is on the screen now (false = no picture)
bool screenOf(double lat, double lon, int &x, int &y) {
  if (!s_haveShown) return false;
  MapRender::pixelOf(s_shown, lon, lat, x, y);
  x += s_imgX + (s_dragging ? s_dragX : 0);
  y += s_imgY + (s_dragging ? s_dragY : 0);
  return true;
}

void putAt(lv_obj_t *o, bool show, double lat, double lon, int ax, int ay) {   // (ax, ay) = the object's point that lies on the position
  int x, y;
  const int m = 80;
  const bool in = show && screenOf(lat, lon, x, y) && x > -m && x < Ui::W + m && y > -m && y < Ui::H + m;
  lv_obj_set_hidden(o, !in);
  if (in && (lv_obj_get_style_x(o, LV_PART_MAIN) != x - ax || lv_obj_get_style_y(o, LV_PART_MAIN) != y - ay)) lv_obj_set_pos(o, x - ax, y - ay);
}

void placeMarkers() {
  double lat = s_lat, lon = s_lon;
  const bool have = s_havePos || Settings::lastPos(lat, lon);
  putAt(s_ui.marker, have && s_page != P_TRIP, lat, lon, MARK / 2, MARK / 2);
  Ui::setArrow(s_ui.marker, s_heading - (s_shown.headingUp ? s_shown.heading : 0.0f), s_fix ? Ui::POSITION : Ui::MUTED);
  putAt(s_ui.startDot, tripPage() && s_haveEnds, s_ends[0], s_ends[1], 13, 13);
  putAt(s_ui.endDot, tripPage() && s_haveEnds, s_ends[2], s_ends[3], 13, 13);
  putAt(s_ui.pin, s_pick, s_pickLat, s_pickLon, 22, 53);
}

void requestRender() {
  if (!s_haveView || !MapRender::running() || s_tripPending) return;
  refreshTrack();
  MapRender::Req r;
  viewCentre(r.lon, r.lat);
  r.zoom = s_zoom;
  r.headingUp = s_headingUp && s_follow && s_havePos;
  r.heading = s_heading;
  if (r.headingUp) { r.lon = s_lon; r.lat = s_lat; }
  else r.lat -= (Ui::H / 2 - centreY()) * MapRender::metersPerPixel(r.lat, r.zoom) / 110540.0;   // the view's middle is above the screen's
  MapRender::request(r);
  s_lastReqMs = millis();
}

void goLive() {                                               // back to "you on the map"
  s_page = P_MAP;
  s_pick = false;
  s_follow = true;
  s_haveEnds = false;
  s_tripPending = false;
  s_zoom = ZOOM_START;
  if (s_havePos) { s_vLat = s_lat; s_vLon = s_lon; }
  else if (Settings::lastPos(s_vLat, s_vLon)) s_haveView = true;
  refreshNavOverlays();
  requestRender();
  refreshView();
}

// Shows a trip: its track is drawn and the view is fitted to it
void fitTrack(const float *lat, const float *lon, int n) {
  s_haveEnds = n >= 1;
  if (n < 1) return;
  float la0 = lat[0], la1 = lat[0], lo0 = lon[0], lo1 = lon[0];
  for (int i = 1; i < n; i++) { la0 = fminf(la0, lat[i]); la1 = fmaxf(la1, lat[i]); lo0 = fminf(lo0, lon[i]); lo1 = fmaxf(lo1, lon[i]); }
  s_ends[0] = lat[0]; s_ends[1] = lon[0]; s_ends[2] = lat[n - 1]; s_ends[3] = lon[n - 1];
  s_vLat = (la0 + la1) / 2; s_vLon = (lo0 + lo1) / 2; s_haveView = true;
  const double wM = (lo1 - lo0) * 111320.0 * cos(s_vLat * M_PI / 180.0), hM = (la1 - la0) * 110540.0;
  const double mpp = fmax(fmax(wM / 390.0, hM / 370.0), 0.01);  // the closest zoom at which the whole trip fits above the panel
  s_zoom = constrain((float)log2(MapRender::metersPerPixel(s_vLat, 0) / mpp), 10.0f, 16.5f);
  s_follow = false;
  MapRender::setTrack(lat, lon, n > 1 ? n : 0);
}

void loadTrip() {                                             // read from the card in the background: called by update() until it is there
  const float *lat, *lon;
  const int n = TripRecorder::trackAsync(s_trip.base, &lat, &lon);
  if (n < 0) return;
  s_tripPending = false;
  fitTrack(lat, lon, n);
  refreshNavOverlays();
  requestRender();
}

// ---- actions --------------------------------------------------------------------------------------
void onStart(lv_event_t *) {
  if (!Shell::startTrip()) return;
  if (s_page != P_MAP || !s_follow) goLive();
  refreshView();
}

void onFinish(lv_event_t *) {
  if (!TripRecorder::recording()) return;
  constexpr int N = TripRecorder::TRACK_MAX;
  float *lat = (float *)heap_caps_malloc(sizeof(float) * N * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  const int n = lat ? TripRecorder::liveTrack(lat, lat + N) : 0;
  s_trip.durationS = TripRecorder::durationS();
  s_trip.distanceKm = TripRecorder::distanceKm();
  s_trip.maxKmh = TripRecorder::maxKmh();
  TripRecorder::stop();
  strlcpy(s_trip.base, TripRecorder::base().c_str(), sizeof(s_trip.base));
  s_page = P_DONE;
  s_pick = false;
  s_tripPending = false;
  s_headingUp = false;
  fitTrack(lat, lat + N, n);
  if (n < 1 && s_havePos) { s_vLat = s_lat; s_vLon = s_lon; s_follow = false; }
  heap_caps_free(lat);
  refreshNavOverlays();
  requestRender();
  refreshView();
}

void followTrip(bool back) {
  if (!Navigator::follow(s_trip.base, back ? "Way back" : "Your trip", back, false)) { Shell::toast("This trip has no route to follow", Ui::AMBER); return; }
  goLive();
}
void onTakeBack(lv_event_t *) {
  if (TripRecorder::saving()) { s_backPending = true; Apps::setText(s_ui.title, "One moment..."); return; }   // its files are still being written
  followTrip(true);
}
void onAgain(lv_event_t *) { followTrip(false); }

void onLive(lv_event_t *) { goLive(); }
void onStopGuide(lv_event_t *) { Navigator::stop(); s_offSeen = false; goLive(); }
void onContinue(lv_event_t *) { s_offSeen = true; refreshView(); }
void onPage(lv_event_t *e) { s_page = (Page)(intptr_t)lv_event_get_user_data(e); refreshView(); }
void onOpen(lv_event_t *e) {                                   // Trips / Places: a page of the Saved app
  savedAppSetPage((int)(intptr_t)lv_event_get_user_data(e));
  Shell::switchApp("Saved");
}
void onHome(lv_event_t *) { Shell::home(); }

void onZoom(lv_event_t *e) {
  const bool in = lv_event_get_user_data(e) != nullptr;
  float z = s_zoom;
  if (in) { for (int i = 0; i < N_ZOOM; i++) if (ZOOMS[i] > s_zoom + 0.01f) { z = ZOOMS[i]; break; } }
  else for (int i = N_ZOOM - 1; i >= 0; i--) if (ZOOMS[i] < s_zoom - 0.01f) { z = ZOOMS[i]; break; }
  if (z == s_zoom) return;
  s_zoom = z;
  requestRender();
}

void onRecenter(lv_event_t *) {
  if (!s_havePos) return;
  s_follow = true;
  requestRender();
}

void onNeedle(lv_event_t *) {                                  // north up <-> the direction of travel up
  s_headingUp = !s_headingUp;
  if (s_headingUp && s_havePos) s_follow = true;
  Shell::toast(s_headingUp ? "The map turns with you" : "North is up", Ui::LIME);
  requestRender();
}

void setOutdoor(bool on) {
  Settings::setMapOutdoor(on);
  MapRender::setOutdoor(on);
  s_outdoorSaid = false;
  refreshView();                                                // the button's colour
  requestRender();
}

void onOutdoor(lv_event_t *) {                                  // streets <-> trails and contour lines
  setOutdoor(!Settings::mapOutdoor());
  Shell::toast(Settings::mapOutdoor() ? "Trails and heights" : "Street map", Ui::LIME);
}

void savePlace(const char *text) {
  if (!text) return;
  String name = text;
  name.trim();
  if (!name.length()) name = Places::defaultName();
  if (Places::add(name.c_str(), s_pickLat, s_pickLon) < 0) { Shell::toast("Could not save the place", Ui::RED); return; }
  s_pick = false;
  Shell::toast("Place saved", Ui::LIME);
  refreshView();
}
void onPickSave(lv_event_t *) {
  if (Places::count() >= Places::CAPACITY) { Shell::toast("The list of places is full", Ui::AMBER); return; }
  NavUi::keyboard(s_ui.content, "Save place", "", Places::NAME_BYTES, savePlace);
}
void onPickGo(lv_event_t *) { Navigator::goTo("Point on the map", s_pickLat, s_pickLon); s_offSeen = false; goLive(); }
void onPickCancel(lv_event_t *) { s_pick = false; refreshView(); }

void onPlaceGo(lv_event_t *) {
  Places::Place p;
  if (Places::get(s_place, p) && Navigator::goTo(p.name, p.lat, p.lon)) goLive();
}
void onPlaceRename(lv_event_t *) {
  Places::Place p;
  if (!Places::get(s_place, p)) return;
  NavUi::keyboard(s_ui.content, "Rename", p.name, Places::NAME_BYTES, [](const char *t) {
    String n = t ? t : "";
    n.trim();
    if (!n.length()) return;
    if (Places::rename(s_place, n.c_str())) UiText::setName(s_ui.title, n.c_str());
    else Shell::toast("This name cannot be used", Ui::AMBER);
  });
}
void backToSaved(int page) { savedAppSetPage(page); Shell::switchApp("Saved"); }
void onPlaceDelete(lv_event_t *) {
  Places::Place p;
  if (!Places::get(s_place, p)) return;
  char q[96];
  UiText::visual(p.name, q, sizeof(q) - 24);
  Ui::ask(s_ui.content, "Delete this place?", (String(q) + ". This cannot be undone.").c_str(), "Delete", Ui::DANGER, "Keep it",
          [](bool yes) { if (yes) { Places::remove(s_place); backToSaved(1); } });
}
void onTripDelete(lv_event_t *) {
  char d[48], km[16];
  TripUi::date(s_trip.title, d, sizeof(d));
  TripUi::distance(s_trip.distanceKm, km, sizeof(km));
  Ui::ask(s_ui.content, "Delete this trip?", (String(d) + ", " + km + ". This cannot be undone.").c_str(), "Delete", Ui::DANGER, "Keep it", [](bool yes) {
    if (!yes) return;
    if (TripUi::remove(s_trip.base)) backToSaved(0);
    else Shell::toast("Could not delete now, try again", Ui::RED);
  });
}

// ---- overlay --------------------------------------------------------------------------------------
View currentView() {
  if (s_page == P_SPEED && !TripRecorder::recording()) s_page = P_MAP;
  if (s_page == P_ARROW && !Navigator::active()) s_page = P_MAP;
  switch (s_page) {
    case P_SPEED: return V_SPEED;
    case P_DONE: return V_DONE;
    case P_TRIP: return V_TRIP;
    case P_PLACE: return V_PLACE;
    default: break;
  }
  if (Navigator::active()) {
    const Navigator::Status st = Navigator::status();
    if (st.arrived) return V_ARRIVED;
    if (!st.offRoute) s_offSeen = false;
    if (s_page == P_ARROW) return V_ARROW;
    if (s_pick) return V_PICK;
    return st.offRoute && !s_offSeen ? V_OFF : V_GUIDE;
  }
  if (s_pick) return V_PICK;
  return TripRecorder::recording() ? V_REC : V_IDLE;
}

bool noFix() { return !s_fix && millis() - s_fixMs > NO_FIX_CARD_MS; }

void buildTools(lv_obj_t *o, int top) {                        // round buttons over the map
  lv_obj_t *n = Ui::roundButton(o, 400, top, nullptr, onNeedle);
  s_ui.needle = Ui::needle(n, 6, 6, 48);
  Ui::roundButton(o, 400, top + 76, IC_PEAK, onOutdoor, nullptr, Settings::mapOutdoor() ? Ui::LIME : Ui::TEXT);
  Ui::roundButton(o, 400, 364, IC_PLUS, onZoom, (void *)1);
  Ui::roundButton(o, 400, 440, IC_MINUS, onZoom, nullptr);
  s_ui.recenter = Ui::roundButton(o, 16, 440, IC_SPOT, onRecenter);
}

void buildNoGps(lv_obj_t *o) {
  s_ui.noGps = Ui::box(o, 12, 56, 456, 118, Ui::PANEL, 26);
  s_ui.noGpsTitle = Ui::label(s_ui.noGps, "Finding you", &nav_23, Ui::TEXT, 20, 14);
  s_ui.noGpsText = Ui::label(s_ui.noGps, "", &nav_18, Ui::DIM, 20, 48);
  Ui::box(s_ui.noGps, 20, 88, 416, 10, Ui::RAISED, 5);
  s_ui.noGpsBar = Ui::box(s_ui.noGps, 20, 88, 10, 10, Ui::AMBER, 5);
}

void buildChip(lv_obj_t *o, bool off) {                        // guidance: arrow, distance, destination
  lv_obj_t *c = Ui::box(o, 12, 56, 456, 112, Ui::PANEL, 30);
  lv_obj_set_style_border_width(c, off ? 3 : 2, 0);
  lv_obj_set_style_border_color(c, lv_color_hex(off ? Ui::AMBER : Ui::EDGE), 0);
  Ui::tappable(c, Ui::RAISED, onPage, (void *)(intptr_t)P_ARROW);
  s_ui.chipArrow = Ui::arrow(c, 14, 15, 76, off ? Ui::AMBER : Ui::LIME);
  s_ui.chipDist = Ui::label(c, off ? "You left the route" : "", off ? &nav_28 : &nav_34, Ui::TEXT, 104, off ? 20 : 14);
  s_ui.chipSub = Ui::cut(c, "", &nav_18, Ui::DIM, 104, 64, 300);
  Ui::label(c, IC_NEXT, &nav_icons_28, Ui::DIM, 410, 39);
}

void buildRec(lv_obj_t *o) {
  lv_obj_t *p = Ui::panel(o, 562);
  lv_obj_t *t = Ui::box(p, 0, 0, Ui::PANEL_IN, 108, Ui::PANEL, 20);
  Ui::tappable(t, Ui::RAISED, onPage, (void *)(intptr_t)P_SPEED);
  s_ui.speed = Ui::label(t, "0", &nav_digits_92, Ui::TEXT, 8, 18);
  s_ui.kmh = Ui::label(t, "km/h", &nav_20, Ui::DIM, 80, 60);
  s_ui.dist = Ui::label(t, "", &nav_34, Ui::TEXT, 0, 0);
  s_ui.alt = Ui::label(t, "", &nav_18, Ui::DIM, 0, 0);
  Ui::button(p, 0, 122, Ui::PANEL_IN, 72, "Finish trip", Ui::DANGER, onFinish);
}

void buildIdle(lv_obj_t *o) {
  lv_obj_t *p = Ui::panel(o, 572);
  s_ui.start = Ui::button(p, 0, 0, Ui::PANEL_IN, 84, "Start trip", Ui::PRIMARY, onStart, nullptr, nullptr, &nav_28);
  static const struct { const char *icon, *text; } T[] = { { IC_ROUTE, "Trips" }, { IC_PIN, "Places" }, { IC_HOME, "Home" } };
  for (int i = 0; i < 3; i++) {
    lv_obj_t *b = Ui::box(p, i * 144, 98, 136, 86, Ui::PANEL, 20);
    Ui::tappable(b, Ui::RAISED, i < 2 ? onOpen : onHome, (void *)(intptr_t)i);
    lv_obj_align(Ui::label(b, T[i].icon, &nav_icons_28, Ui::TEXT, 0, 0), LV_ALIGN_TOP_MID, 0, 14);
    lv_obj_align(Ui::label(b, T[i].text, &nav_18, Ui::TEXT, 0, 0), LV_ALIGN_TOP_MID, 0, 50);
  }
}

void two(lv_obj_t *p, int y, const char *a, Ui::Kind ka, lv_event_cb_t ca, const char *b, Ui::Kind kb, lv_event_cb_t cb, int wa = 206, const char *ia = nullptr, const char *ib = nullptr) {
  Ui::button(p, 0, y, wa, 72, a, ka, ca, nullptr, ia, &nav_20);
  Ui::button(p, wa + 12, y, Ui::PANEL_IN - wa - 12, 72, b, kb, cb, nullptr, ib, &nav_20);
}

void buildSpeed(lv_obj_t *o) {
  lv_obj_t *bg = Ui::box(o, 0, 0, Ui::W, Ui::H, Ui::BG, 0);
  lv_obj_set_clickable(bg, true);
  lv_obj_add_event_cb(bg, onPage, LV_EVENT_CLICKED, (void *)(intptr_t)P_MAP);
  s_ui.speed = Ui::centred(bg, "0", &nav_digits_220, Ui::TEXT, 0, 104, Ui::W);
  lv_obj_set_style_text_letter_space(s_ui.speed, -8, 0);
  Ui::centred(bg, "km/h", &nav_34, Ui::DIM, 0, 316, Ui::W);
  lv_obj_t *c = Ui::box(bg, Ui::X, 408, Ui::CW, 268, Ui::PANEL, 30);
  static const char *const N[] = { "Distance", "Time", "Average", "Top speed", "Heading", "Altitude" };
  for (int i = 0; i < 6; i++) s_ui.stat[i] = Ui::stat(c, 26 + (i & 1) * 212, 20 + i / 2 * 80, "--", N[i]);
  Ui::button(bg, Ui::X, 700, 218, 72, "Map", Ui::PLAIN, onPage, (void *)(intptr_t)P_MAP, IC_MAP);
  Ui::button(bg, Ui::X + 230, 700, 218, 72, "Finish", Ui::DANGER, onFinish);
}

void buildArrow(lv_obj_t *o) {
  lv_obj_t *bg = Ui::box(o, 0, 0, Ui::W, Ui::H, Ui::BG, 0);
  lv_obj_set_clickable(bg, true);
  Ui::header(bg, "", onLive);
  UiText::setName(lv_obj_get_child(bg, 1), Navigator::status().name);
  s_ui.dial = Ui::dial(bg, 40, 140, 400);
  s_ui.chipDist = Ui::centred(bg, "", &nav_48, Ui::TEXT, 0, 560, Ui::W);
  s_ui.chipSub = Ui::centred(bg, "", &nav_20, Ui::DIM, 0, 630, Ui::W);
  Ui::button(bg, Ui::X, 700, 218, 72, "Map", Ui::PLAIN, onPage, (void *)(intptr_t)P_MAP, IC_MAP);
  Ui::button(bg, Ui::X + 230, 700, 218, 72, "Stop", Ui::PLAIN, onStopGuide);
}

void buildTrip(lv_obj_t *o, bool done) {
  char km[16], dur[24], avg[16], top[16], date[48];
  TripUi::distance(s_trip.distanceKm, km, sizeof(km));
  TripUi::duration(s_trip.durationS, dur, sizeof(dur));
  snprintf(avg, sizeof(avg), "%.0f km/h", s_trip.avgKmh);
  snprintf(top, sizeof(top), "%.0f km/h", s_trip.maxKmh);
  lv_obj_t *p = Ui::panel(o, 554, true);
  if (done) strcpy(date, "Nice trip!"); else TripUi::date(s_trip.title, date, sizeof(date));
  s_ui.title = Ui::cut(p, date, &nav_28, Ui::TEXT, 0, -8, Ui::PANEL_IN);
  if (done) {
    Ui::stat(p, 0, 44, km, "Distance");
    Ui::stat(p, 148, 44, dur, "Time");
    Ui::stat(p, 296, 44, top, "Top speed");
    two(p, 132, "Take me back", Ui::PRIMARY, onTakeBack, "Done", Ui::SOFT, onLive, 240);
    return;
  }
  Ui::stat(p, 0, 44, km, "Distance", &nav_20);
  Ui::stat(p, 108, 44, dur, "Time", &nav_20);
  Ui::stat(p, 218, 44, avg, "Average", &nav_20);
  Ui::stat(p, 322, 44, top, "Top speed", &nav_20);
  two(p, 132, "Walk it again", Ui::PRIMARY, onAgain, "Take me back", Ui::SOFT, onTakeBack);
  Ui::roundButton(o, 16, 56, IC_BACK, [](lv_event_t *) { backToSaved(0); });
  Ui::roundButton(o, 400, 56, IC_TRASH, onTripDelete, nullptr, Ui::RED);
}

void buildPoint(lv_obj_t *o, bool place) {                     // a held point or a saved place: what to do with it
  lv_obj_t *p = Ui::panel(o, 524);
  double lat = s_pickLat, lon = s_pickLon;
  char w[48];
  Places::Place pl = {};
  if (place) { Places::get(s_place, pl); lat = pl.lat; lon = pl.lon; }
  s_ui.title = Ui::cut(p, "Point on the map", &nav_28, Ui::TEXT, 6, 0, Ui::PANEL_IN - 12);
  if (place) UiText::setName(s_ui.title, pl.name);
  NavUi::where(lat, lon, w, sizeof(w));
  Ui::label(p, w, &nav_18, Ui::DIM, 6, 38);
  Ui::button(p, 0, 74, Ui::PANEL_IN, 72, "Take me there", Ui::PRIMARY, place ? onPlaceGo : onPickGo, nullptr, IC_ROUTE);
  if (place) {
    two(p, 158, "Rename", Ui::SOFT, onPlaceRename, "Delete", Ui::SOFT_RED, onPlaceDelete, 206, IC_EDIT, IC_TRASH);
    Ui::roundButton(o, 16, 56, IC_BACK, [](lv_event_t *) { backToSaved(1); });
  } else {
    two(p, 158, "Save place", Ui::SOFT, onPickSave, "Cancel", Ui::SOFT, onPickCancel);
  }
}

void buildArrived(lv_obj_t *o) {
  lv_obj_t *p = Ui::panel(o, 548);
  char n[64];
  UiText::visual(Navigator::status().name, n, sizeof(n));
  Ui::centred(p, "You made it!", &nav_34, Ui::TEXT, 0, 14, Ui::PANEL_IN);
  Ui::centred(p, (String(n) + " is right here").c_str(), &nav_20, Ui::DIM, 0, 64, Ui::PANEL_IN);
  Ui::button(p, 0, 136, Ui::PANEL_IN, 72, "Done", Ui::PRIMARY, onStopGuide);
}

void updateParts();

void buildView() {
  if (!s_ui.content) return;
  const View v = currentView();
  s_view = v;
  s_viewRec = TripRecorder::recording();
  s_viewNoFix = noFix();
  Parts keep = {};                                              // the map's own objects stay, the overlay's are renewed
  keep.content = s_ui.content; keep.img = s_ui.img; keep.line = s_ui.line; keep.marker = s_ui.marker;
  keep.startDot = s_ui.startDot; keep.endDot = s_ui.endDot; keep.pin = s_ui.pin; keep.status = s_ui.status; keep.over = s_ui.over;
  s_ui = keep;
  lv_obj_t *o = s_ui.over;
  lv_obj_clean(o);
  const bool card = s_viewNoFix && (v == V_IDLE || v == V_REC);
  const bool chip = v == V_GUIDE || v == V_OFF;
  const int top = card ? 190 : chip ? 184 : 60;
  if (v == V_IDLE || v == V_REC || v == V_PICK || v == V_ARRIVED || chip) buildTools(o, top);
  if (v == V_REC || chip) Ui::roundButton(o, 16, top, IC_HOME, onHome);
  if (card) buildNoGps(o);
  if (chip) buildChip(o, v == V_OFF);
  switch (v) {
    case V_IDLE: buildIdle(o); break;
    case V_REC: buildRec(o); break;
    case V_GUIDE:
      if (s_viewRec) buildRec(o);
      else two(Ui::panel(o, 668), 8, "Start trip", Ui::PRIMARY, onStart, "Stop", Ui::SOFT, onStopGuide);
      break;
    case V_OFF: two(Ui::panel(o, 668), 8, "Continue", Ui::PRIMARY, onContinue, "Stop", Ui::SOFT, onStopGuide); break;
    case V_ARRIVED: buildArrived(o); break;
    case V_PICK: buildPoint(o, false); break;
    case V_PLACE: buildPoint(o, true); break;
    case V_SPEED: buildSpeed(o); break;
    case V_ARROW: buildArrow(o); break;
    case V_DONE: buildTrip(o, true); break;
    case V_TRIP: buildTrip(o, false); break;
    default: break;
  }
  const lv_opa_t dim = card && v == V_IDLE && !Settings::mapOutdoor() ? 115 : LV_OPA_COVER;   // no position yet: the street map steps back; the outdoor map is also for planning at home
  if (lv_obj_get_style_image_opa(s_ui.img, LV_PART_MAIN) != dim) lv_obj_set_style_image_opa(s_ui.img, dim, 0);
  Backlight::keepAwake(s_viewRec || Navigator::active());       // read at a glance on the way
  updateParts();
  placeMarkers();
}

void refreshView() { Ui::later(buildView); }

void etaText(const Navigator::Status &st, char *out, size_t n) {
  if (!st.etaS) { out[0] = 0; return; }
  char e[16];
  NavUi::formatEta(st.etaS, e, sizeof(e));
  snprintf(out, n, "about %s", e);
}

// Numbers of the shown overlay
void updateParts() {
  char b[96], t[48];
  const GpsData d = Location::snapshot();
  if (s_ui.recenter) lv_obj_set_hidden(s_ui.recenter, s_follow || !s_havePos);
  if (s_ui.needle) Ui::setArrow(s_ui.needle, s_haveShown && s_shown.headingUp ? -s_shown.heading : 0, Ui::RED);
  if (s_ui.start) Ui::setButton(s_ui.start, s_fix ? "Start trip" : "Start when GPS is ready", s_fix ? Ui::PRIMARY : Ui::SOFT);
  if (s_ui.noGps) {
    const int n = d.satsInView();
    Apps::setText(s_ui.noGpsTitle, !d.linkUp ? "No answer from the GPS" : s_havePos ? "Signal lost" : "Finding you");
    if (n >= 4) snprintf(b, sizeof(b), "%d satellites found. Almost there.", n);
    else snprintf(b, sizeof(b), "%d of 4 satellites. Keep the sky in view.", n);
    Apps::setText(s_ui.noGpsText, b);
    const int w = 416 * constrain(n, 0, 4) / 4;
    lv_obj_set_width(s_ui.noGpsBar, max(10, n >= 4 ? 380 : w));
  }
  if (s_ui.speed) {
    snprintf(b, sizeof(b), "%.0f", s_fix && d.speedValid ? d.speedKmh : 0.0);
    if (strcmp(lv_label_get_text(s_ui.speed), b)) {
      lv_label_set_text(s_ui.speed, b);
      if (s_ui.kmh) { lv_obj_update_layout(s_ui.speed); lv_obj_set_x(s_ui.kmh, 8 + lv_obj_get_width(s_ui.speed) + 10); }
    }
  }
  if (s_ui.dist) {
    TripUi::distance(TripRecorder::distanceKm(), t, sizeof(t));
    if (strcmp(lv_label_get_text(s_ui.dist), t)) { lv_label_set_text(s_ui.dist, t); lv_obj_align(s_ui.dist, LV_ALIGN_TOP_RIGHT, -8, 18); }
    if (!s_fix) strcpy(b, "Waiting for GPS");
    else if (d.altValid) snprintf(b, sizeof(b), "%.0f m altitude", d.altM);
    else b[0] = 0;
    if (strcmp(lv_label_get_text(s_ui.alt), b)) { lv_label_set_text(s_ui.alt, b); lv_obj_align(s_ui.alt, LV_ALIGN_TOP_RIGHT, -8, 64); }
  }
  if (s_view == V_SPEED) {
    TripUi::distance(TripRecorder::distanceKm(), b, sizeof(b)); Apps::setText(s_ui.stat[0], b);
    TripUi::duration(TripRecorder::durationS(), b, sizeof(b)); Apps::setText(s_ui.stat[1], b);
    const uint32_t mv = TripRecorder::movingS();
    if (mv > 5) snprintf(b, sizeof(b), "%.0f km/h", TripRecorder::distanceKm() * 3600.0f / mv); else strcpy(b, "--");
    Apps::setText(s_ui.stat[2], b);
    snprintf(b, sizeof(b), "%.0f km/h", TripRecorder::maxKmh()); Apps::setText(s_ui.stat[3], b);
    float h;
    if (NavUi::heading(h)) snprintf(b, sizeof(b), "%s %.0f\xc2\xb0", Geo::cardinal(h), h); else strcpy(b, "--");
    Apps::setText(s_ui.stat[4], b);
    if (s_fix && d.altValid) snprintf(b, sizeof(b), "%.0f m", d.altM); else strcpy(b, "--");
    Apps::setText(s_ui.stat[5], b);
  }
  if (s_ui.chipSub && Navigator::active()) {
    const Navigator::Status st = Navigator::status();
    const bool known = st.distM >= 0;
    char dist[16], eta[32], off[16];
    Geo::formatDistance(st.distM, dist, sizeof(dist));
    etaText(st, eta, sizeof(eta));
    if (s_view == V_OFF) {
      Geo::formatDistance(st.offM, off, sizeof(off));
      snprintf(b, sizeof(b), "It is %s to your %s", off, NavUi::directionWord(st.bearingDeg));
      Apps::setText(s_ui.chipSub, b);
    } else {
      Apps::setText(s_ui.chipDist, known ? dist : "Finding you");
      if (s_view == V_ARROW) {
        const bool route = st.mode == Navigator::Mode::Route;
        if (!st.fix) strcpy(b, "Waiting for GPS");
        else snprintf(b, sizeof(b), "%s%s%s", route ? "Along the route" : "Straight line", eta[0] ? ", " : "", eta);
        Apps::setText(s_ui.chipSub, b);
      } else {
        char name[56];
        UiText::visual(st.name, name, sizeof(name));             // only the name: the rest reads left to right
        snprintf(b, sizeof(b), "%s%s%s", name, eta[0] ? ", " : "", eta);
        Apps::setText(s_ui.chipSub, b);
      }
    }
    const bool live = st.fix && known;
    if (s_ui.chipArrow) {                                         // as on the map below it
      const float a = st.bearingDeg - (s_haveShown && s_shown.headingUp ? s_shown.heading : 0.0f);
      Ui::setArrow(s_ui.chipArrow, a, !live ? Ui::MUTED : s_view == V_OFF ? Ui::AMBER : Ui::LIME);
    }
    if (s_ui.dial) {
      float a, h = 0;
      const bool moving = NavUi::relative(st.bearingDeg, a);
      if (moving) NavUi::heading(h);
      if (a < 0) a += 360;
      Ui::setDial(s_ui.dial, h, known ? a : -1, live);
    }
  }
}

// ---- touch on the map -----------------------------------------------------------------------------
void onImg(lv_event_t *e) {
  const lv_event_code_t code = lv_event_get_code(e);
  lv_indev_t *in = lv_indev_active();
  if (!in) return;
  lv_point_t p;
  lv_indev_get_point(in, &p);
  if (code == LV_EVENT_LONG_PRESSED) {                         // a point on the map: go there / save it
    if (s_dragging || !s_haveShown || s_page != P_MAP) return;
    MapRender::positionOfPixel(s_shown, p.x - s_imgX, p.y - s_imgY, s_pickLon, s_pickLat);
    s_pressed = false;                                         // no drag from this touch
    s_pick = true;
    refreshView();
    return;
  }
  if (code == LV_EVENT_PRESSED) {
    s_pressed = true; s_dragging = false;
    s_startX = p.x; s_startY = p.y; s_dragX = s_dragY = 0;
  } else if (code == LV_EVENT_PRESSING && s_pressed && s_haveShown && !(s_headingUp && s_follow)) {
    const int dx = p.x - s_startX, dy = p.y - s_startY;
    if (!s_dragging && abs(dx) + abs(dy) < DRAG_MIN) return;
    s_dragging = true;
    s_dragX = dx; s_dragY = dy;
    if (millis() - s_dragMs >= DRAG_UPDATE_MS) {              // move the picture (a full redraw: not on every touch sample)
      s_dragMs = millis();
      lv_obj_set_pos(s_ui.img, s_imgX + dx, s_imgY + dy);
      placeMarkers();
    }
  } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
    if (s_pressed && s_dragging && s_haveShown) {
      s_dragging = false;
      s_imgX += s_dragX; s_imgY += s_dragY;                    // stays where the finger left it, also past the edge
      lv_obj_set_pos(s_ui.img, s_imgX, s_imgY);
      MapRender::positionOfPixel(s_shown, Ui::W / 2 - s_imgX, centreY() - s_imgY, s_vLon, s_vLat);
      s_haveView = true;
      s_follow = false;
      placeMarkers();
      if (max(abs(s_imgX + SLIDE_MAX), abs(s_imgY - baseY())) > RENDER_AT) requestRender();
    }
    s_pressed = false; s_dragging = false;
  }
}

// A finished picture? Taken at once, except under a finger that is dragging the old one.
void takeFrame(lv_timer_t *) {
  const uint16_t *frame = nullptr;
  MapRender::Req rq;
  if (!s_started || s_dragging || !MapRender::poll(&frame, &rq)) return;
  s_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
  s_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
  s_dsc.header.flags = 0;
  s_dsc.header.w = MapRender::W;
  s_dsc.header.h = MapRender::H;
  s_dsc.header.stride = MapRender::W * 2;
  s_dsc.data_size = MapRender::W * MapRender::H * 2;
  s_dsc.data = (const uint8_t *)frame;
  lv_image_set_src(s_ui.img, &s_dsc);
  lv_obj_invalidate(s_ui.img);
  s_shown = rq;
  s_haveShown = true;
  slideView();
  placeMarkers();
}

// ---- lifecycle ------------------------------------------------------------------------------------
lv_obj_t *endDot(lv_obj_t *content, uint32_t color) {
  lv_obj_t *d = Ui::box(content, 0, 0, 26, 26, color, 13);
  lv_obj_set_style_border_width(d, 4, 0);
  lv_obj_set_style_border_color(d, lv_color_hex(Ui::BG), 0);
  lv_obj_set_hidden(d, true);
  return d;
}

void create(lv_obj_t *content) {
  s_ui = {};
  s_ui.content = content;
  s_view = V_NONE;
  s_haveShown = false;
  s_started = false;
  s_pressed = s_dragging = false;
  s_backPending = false;
  s_haveEnds = false;
  if (s_page == P_SPEED || s_page == P_ARROW || s_page == P_DONE) s_page = P_MAP;
  s_headingUp = false;
  s_zoom = ZOOM_START;
  s_fixMs = millis() - NO_FIX_CARD_MS;                          // opened without a fix: say so at once
  s_ui.img = lv_image_create(content);
  s_imgX = -SLIDE_MAX; s_imgY = baseY();
  lv_obj_set_pos(s_ui.img, s_imgX, s_imgY);
  lv_obj_set_size(s_ui.img, MapRender::W, MapRender::H);
  lv_obj_set_clickable(s_ui.img, true);
  lv_obj_set_scrollable(s_ui.img, false);
  lv_obj_add_event_cb(s_ui.img, onImg, LV_EVENT_ALL, nullptr);

  s_ui.line = lv_line_create(content);                          // position -> destination, straight
  lv_obj_set_style_line_width(s_ui.line, 6, 0);
  lv_obj_set_style_line_color(s_ui.line, lv_color_hex(Ui::BLUE), 0);
  lv_obj_set_style_line_rounded(s_ui.line, true, 0);
  lv_obj_set_clickable(s_ui.line, false);
  lv_obj_set_hidden(s_ui.line, true);
  s_ui.startDot = endDot(content, Ui::TEXT);
  s_ui.endDot = endDot(content, Ui::RED);
  s_ui.marker = Ui::position(content);
  lv_obj_set_hidden(s_ui.marker, true);
  s_ui.pin = Ui::pin(content, Ui::RED);
  lv_obj_set_hidden(s_ui.pin, true);
  s_ui.status = Ui::centred(content, "Loading the map", &nav_20, Ui::DIM, 40, 300, 400);
  s_ui.over = Ui::group(content, 0, 0, Ui::W, Ui::H);

  // the view starts at the GPS position, else at the last known one
  const GpsData d = Location::snapshot();
  s_havePos = s_fix = Location::quality(d) == Location::Quality::Fix && d.locValid;
  if (s_havePos) { s_lat = d.lat; s_lon = d.lng; }
  s_follow = true;
  s_haveView = Settings::lastPos(s_vLat, s_vLon);
  if (s_havePos) { s_vLat = s_lat; s_vLon = s_lon; s_haveView = true; }
  MapRender::setOutdoor(Settings::mapOutdoor());
  s_started = MapRender::begin(MAP_FILE);
  if (!s_started) lv_label_set_text(s_ui.status, "Not enough memory for the map");
  Places::Place p;
  if (s_page == P_PLACE && !Places::get(s_place, p)) s_page = P_MAP;
  if (s_page == P_PLACE) { s_vLat = p.lat; s_vLon = p.lon; s_haveView = true; s_follow = false; s_zoom = 16; }
  if (s_page == P_MAP && s_pick) { s_vLat = s_pickLat; s_vLon = s_pickLon; s_haveView = true; s_follow = false; }
  s_tripPending = s_page == P_TRIP;
  if (s_started) { refreshNavOverlays(); if (s_tripPending) loadTrip(); }
  s_timer = lv_timer_create(takeFrame, FRAME_POLL_MS, nullptr);
  s_lastSaveMs = millis();
  buildView();
}

// Segment (x0,y0)-(x1,y1) clipped to the box around the screen (Liang-Barsky): false = outside
bool clipLine(double &x0, double &y0, double &x1, double &y1) {
  const double m = 40, xmin = -m, ymin = -m, xmax = Ui::W + m, ymax = Ui::H + m;
  double t0 = 0, t1 = 1;
  const double dx = x1 - x0, dy = y1 - y0;
  const double P[4] = { -dx, dx, -dy, dy }, Q[4] = { x0 - xmin, xmax - x0, y0 - ymin, ymax - y0 };
  for (int i = 0; i < 4; i++) {
    if (P[i] == 0) { if (Q[i] < 0) return false; continue; }
    const double r = Q[i] / P[i];
    if (P[i] < 0) { if (r > t1) return false; if (r > t0) t0 = r; }
    else { if (r < t0) return false; if (r < t1) t1 = r; }
  }
  const double ax = x0 + t0 * dx, ay = y0 + t0 * dy, bx = x0 + t1 * dx, by = y0 + t1 * dy;
  x0 = ax; y0 = ay; x1 = bx; y1 = by;
  return true;
}

void updateLine() {                                             // straight line to a place (a route is part of the picture)
  bool show = false;
  if (Navigator::mode() == Navigator::Mode::Place && s_havePos && s_haveShown && s_page == P_MAP) {
    const Navigator::Status st = Navigator::status();
    int ax, ay, bx, by;
    if (!st.arrived && screenOf(s_lat, s_lon, ax, ay) && screenOf(st.destLat, st.destLon, bx, by)) {
      double x0 = ax, y0 = ay, x1 = bx, y1 = by;
      if (clipLine(x0, y0, x1, y1)) {
        const lv_point_precise_t a = { (lv_value_precise_t)x0, (lv_value_precise_t)y0 }, b = { (lv_value_precise_t)x1, (lv_value_precise_t)y1 };
        if (a.x != s_linePts[0].x || a.y != s_linePts[0].y || b.x != s_linePts[1].x || b.y != s_linePts[1].y) {
          s_linePts[0] = a; s_linePts[1] = b;
          lv_line_set_points(s_ui.line, s_linePts, 2);
        }
        show = true;
      }
    }
  }
  lv_obj_set_hidden(s_ui.line, !show);
}

void update() {
  if (!s_ui.content) return;
  const GpsData d = Location::snapshot();
  s_fix = Location::quality(d) == Location::Quality::Fix && d.locValid;
  if (s_fix) {
    s_fixMs = millis();
    s_lon = d.lng; s_lat = d.lat; s_havePos = true;
    if (!s_haveView) { s_vLon = d.lng; s_vLat = d.lat; s_haveView = true; }
    if (d.courseValid && d.speedValid && d.speedKmh >= 2) s_heading = (float)d.courseDeg;
    s_speedKmh = d.speedValid ? (float)d.speedKmh : 0.0f;
    if (millis() - s_lastSaveMs > 30000) {                      // remember where we were: the view without a fix next time
      s_lastSaveMs = millis();
      double pl, po;
      if (!Settings::lastPos(pl, po) || fabs(pl - d.lat) > 0.002 || fabs(po - d.lng) > 0.002) Settings::setLastPos(d.lat, d.lng);
    }
  }
  if (s_backPending && !TripRecorder::saving()) { s_backPending = false; followTrip(true); }
  if (NavUi::keyboardOpen() || Ui::asking()) return;            // nothing behind a dialog needs updating

  if (currentView() != s_view || TripRecorder::recording() != s_viewRec || noFix() != s_viewNoFix) refreshView();
  updateParts();
  if (!s_started) return;
  if (s_tripPending) loadTrip();
  const int slid = s_dragging ? 0 : slideView();
  if (Places::revision() != s_pinRev || Navigator::revision() != s_navRev) {   // pins / route changed
    refreshNavOverlays();
    if (s_haveShown) requestRender();
  }

  if (MapRender::outdoorError() && !s_outdoorSaid) { s_outdoorSaid = true; Shell::toast("No outdoor map on the SD card", Ui::AMBER); }
  const MapRender::Status st = MapRender::status();
  // when to render again (not behind a page that covers the map)
  if (s_haveView && st.mapOk && !st.busy && !s_dragging && s_page != P_SPEED && s_page != P_ARROW && millis() - s_lastReqMs > 600) {
    bool need = !s_haveShown;
    if (s_haveShown) {
      if (s_shown.zoom != s_zoom) need = true;
      else if (slid > RENDER_AT) need = true;
      else if (s_follow && s_havePos && s_shown.headingUp) {
        float dh = fabsf(s_heading - s_shown.heading);
        if (dh > 180) dh = 360 - dh;
        need = dh > 12 && millis() - s_lastReqMs > 2500;
      }
      if (!need && TripRecorder::recording() && s_follow && s_page == P_MAP && millis() - s_lastTrackMs > TRACK_REFRESH_MS) need = true;   // the trace grows
    }
    if (need) requestRender();
  }
  placeMarkers();
  updateLine();

  const char *msg = "";
  if (!st.mapOk) msg = st.error[0] ? "The map is not on the SD card" : "Loading the map";
  else if (!s_haveView) msg = "The map opens where you are,\nas soon as the GPS finds you";
  else if (!s_haveShown) msg = "Loading the map";
  Apps::setText(s_ui.status, msg);
}

void destroy() {
  NavUi::keyboardClose();
  Backlight::keepAwake(false);
  if (s_timer) { lv_timer_delete(s_timer); s_timer = nullptr; }
  if (s_started) MapRender::end();                              // frees the picture buffers and tile caches (~2.5 MB PSRAM)
  s_started = false;
  s_pick = false;
  s_page = P_MAP;
  s_ui = {};
}

}  // namespace

void mapAppShowTrip(const char *base) {
  s_page = P_TRIP;
  s_trip = {};
  strlcpy(s_trip.base, base, sizeof(s_trip.base));
  TripRecorder::Summary *l = (TripRecorder::Summary *)heap_caps_malloc(sizeof(TripRecorder::Summary) * 8, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!l) return;
  bool found = false;
  for (int skip = 0, n; !found && (n = TripRecorder::list(l, 8, skip)) > 0; skip += n)
    for (int i = 0; i < n && !found; i++) if (!strcmp(l[i].base, base)) { s_trip = l[i]; found = true; }
  heap_caps_free(l);
}

void mapAppShowPlace(int i) { s_page = P_PLACE; s_place = i; }
void mapAppShowPoint(double lat, double lon) { s_page = P_MAP; s_pick = true; s_pickLat = lat; s_pickLon = lon; }

void mapAppCommand(const char *arg) {
  if (!s_started) return;
  if (!strcmp(arg, "up")) { s_headingUp = true; s_follow = true; }
  else if (!strcmp(arg, "north")) s_headingUp = false;
  else if (!strcmp(arg, "outdoor on") || !strcmp(arg, "outdoor off")) { setOutdoor(arg[9] == 'n'); return; }
  else if (!strcmp(arg, "speed")) { s_page = P_SPEED; refreshView(); return; }
  else if (!strcmp(arg, "arrow")) { s_page = P_ARROW; refreshView(); return; }
  else if (!strcmp(arg, "map")) { goLive(); return; }
  else if (!strcmp(arg, "finish")) { onFinish(nullptr); return; }
  else if (!strncmp(arg, "zoom ", 5)) s_zoom = ZOOMS[constrain(atoi(arg + 5) + CONSOLE_ZOOM, 0, N_ZOOM - 1)];
  else if (!strncmp(arg, "view ", 5)) {                         // "map view <lat> <lon>": centre there (north up, not following)
    double lat, lon;
    if (sscanf(arg + 5, "%lf %lf", &lat, &lon) != 2) return;
    s_vLat = lat; s_vLon = lon; s_haveView = true; s_follow = false; s_headingUp = false;
  } else if (!strncmp(arg, "pan ", 4)) {                        // "map pan <dx> <dy>": what a drag by (dx, dy) pixels does
    int dx, dy;
    if (sscanf(arg + 4, "%d %d", &dx, &dy) != 2 || !s_haveShown || s_shown.headingUp) return;
    double lon, lat;
    MapRender::positionOfPixel(s_shown, Ui::W / 2 - s_imgX - dx, centreY() - s_imgY - dy, lon, lat);
    s_vLon = lon; s_vLat = lat; s_haveView = true; s_follow = false;
  }
  requestRender();
}

extern const AppImpl MAP_APP = { "Map", create, update, destroy };
