// =============================================================================
//  Saved app: what you have collected. Two tabs:
//    Trips    totals, then a card per trip (its route drawn small, date, distance, time), newest first
//    Places   save where you are; the places, nearest first
//  A trip or a place opens on the map (Map app), where it can be walked again, renamed or deleted.
//  Product UI only.
// =============================================================================
#include "App.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <algorithm>
#include "../services/Geo.h"
#include "../services/Location.h"
#include "../services/Places.h"
#include "../services/TripRecorder.h"
#include "../shell/Shell.h"
#include "../ui/NavUi.h"
#include "../ui/TripUi.h"
#include "../ui/Ui.h"
#include "../ui/UiText.h"

namespace {

constexpr int TRIPS_PER_PAGE = 4, PLACES_PER_PAGE = 5;
lv_obj_t *s_content = nullptr;
int s_tab = 0, s_page[2] = {};
TripRecorder::Summary s_trips[TRIPS_PER_PAGE];     // the cards shown
int s_nTrips = 0;
uint8_t s_order[Places::CAPACITY];                 // places, nearest first
uint32_t s_rev = 0;
bool s_loading = false;
double s_saveLat = 0, s_saveLon = 0;

void build();

void onTab(lv_event_t *e) { s_tab = (int)(intptr_t)lv_event_get_user_data(e); Ui::later(build); }
void onPager(lv_event_t *e) { s_page[s_tab] += (int)(intptr_t)lv_event_get_user_data(e); Ui::later(build); }
void onSwipe(lv_event_t *) {
  const lv_dir_t d = lv_indev_get_gesture_dir(lv_indev_active());
  if (d != LV_DIR_LEFT && d != LV_DIR_RIGHT) return;
  s_tab = d == LV_DIR_LEFT ? 1 : 0;
  lv_indev_wait_release(lv_indev_active());        // not also a tap on the card under the finger
  Ui::later(build);
}

// ---- trips ----------------------------------------------------------------------------------------
void onTrip(lv_event_t *e) {
  const int i = (int)(intptr_t)lv_event_get_user_data(e);
  if (i >= s_nTrips) return;
  mapAppShowTrip(s_trips[i].base);
  Shell::switchApp("Map");
}
void onStart(lv_event_t *) { if (Shell::startTrip()) Shell::switchApp("Map"); }

void buildNoTrips() {
  lv_obj_t *road = Ui::group(s_content, 110, 260, 260, 200);
  lv_obj_add_event_cb(road, [](lv_event_t *e) {     // a dotted way to a pin
    static const int16_t P[][2] = { { 36, 170 }, { 64, 166 }, { 84, 150 }, { 90, 128 }, { 106, 108 }, { 132, 100 }, { 156, 90 }, { 176, 70 }, { 200, 56 } };
    lv_area_t a;
    lv_obj_get_coords(lv_event_get_target_obj(e), &a);
    lv_draw_rect_dsc_t r;
    lv_draw_rect_dsc_init(&r);
    r.radius = LV_RADIUS_CIRCLE;
    r.bg_opa = LV_OPA_COVER;
    for (int i = 0; i < 9; i++) {
      const int q = i ? 5 : 12;
      r.bg_color = lv_color_hex(i ? Ui::MUTED : Ui::TEXT);
      const lv_area_t c = { a.x1 + P[i][0] - q, a.y1 + P[i][1] - q, a.x1 + P[i][0] + q, a.y1 + P[i][1] + q };
      lv_draw_rect(lv_event_get_layer(e), &r, &c);
    }
  }, LV_EVENT_DRAW_MAIN, nullptr);
  lv_obj_set_pos(Ui::pin(road, Ui::LIME), 200, 0);
  Ui::centred(s_content, "Your first trip starts here", &nav_28, Ui::TEXT, 30, 484, 420);
  Ui::centred(s_content, "Go for a walk or a drive. The route will be saved here.", &nav_20, Ui::DIM, 50, 534, 380);
  Ui::button(s_content, Ui::X, 692, Ui::CW, 84, "Start trip", Ui::PRIMARY, onStart, nullptr, nullptr, &nav_28);
}

void buildTrips() {
  const int n = TripRecorder::count();
  s_loading = TripRecorder::loading();
  if (s_loading) { Ui::centred(s_content, "Reading your trips", &nav_20, Ui::DIM, 40, 380, 400); return; }
  if (!n) { buildNoTrips(); return; }
  const int pages = (n + TRIPS_PER_PAGE - 1) / TRIPS_PER_PAGE;
  s_page[0] = constrain(s_page[0], 0, pages - 1);
  const TripRecorder::Totals t = TripRecorder::totals();
  char b[48], c[48];
  TripUi::distance(t.distanceKm, b, sizeof(b));
  Ui::stat(s_content, 24, 206, b, "Total", &nav_23);
  TripUi::duration(t.durationS, b, sizeof(b));
  Ui::stat(s_content, 164, 206, b, "Time", &nav_23);
  snprintf(b, sizeof(b), "%.0f km/h", t.maxKmh);
  Ui::stat(s_content, 330, 206, b, "Top speed", &nav_23);
  s_nTrips = TripRecorder::list(s_trips, TRIPS_PER_PAGE, s_page[0] * TRIPS_PER_PAGE);
  for (int i = 0; i < s_nTrips; i++) {
    const TripRecorder::Summary &s = s_trips[i];
    lv_obj_t *card = Ui::box(s_content, Ui::X, 268 + i * 117, Ui::CW, 108, Ui::PANEL, 26);
    Ui::tappable(card, Ui::RAISED, onTrip, (void *)(intptr_t)i);
    TripUi::setThumb(TripUi::thumb(card, 8, 8, 92, Ui::BG), s.base);
    TripUi::date(s.title, b, sizeof(b));
    Ui::cut(card, b, &nav_20, Ui::TEXT, 118, 14, 270);
    TripUi::distance(s.distanceKm, b, sizeof(b));
    TripUi::duration(s.durationS, c, sizeof(c));
    lv_obj_t *km = Ui::label(card, b, &nav_34, Ui::LIME, 118, 46);
    lv_obj_update_layout(km);
    Ui::label(card, c, &nav_18, Ui::DIM, 118 + lv_obj_get_width(km) + 14, 62);
    Ui::label(card, IC_NEXT, &nav_icons_28, Ui::DIM, 404, 40);
  }
  Ui::pager(s_content, 740, s_page[0], pages, onPager);
}

// ---- places ---------------------------------------------------------------------------------------
void onPlace(lv_event_t *e) {
  mapAppShowPlace((int)(intptr_t)lv_event_get_user_data(e));
  Shell::switchApp("Map");
}

void onSaveHere(lv_event_t *) {
  if (Places::count() >= Places::CAPACITY) { Shell::toast("The list of places is full", Ui::AMBER); return; }
  const GpsData d = Location::snapshot();
  if (Location::quality(d) != Location::Quality::Fix || !d.locValid) { Shell::toast("The GPS does not know yet where you are", Ui::AMBER); return; }
  s_saveLat = d.lat; s_saveLon = d.lng;              // where the button was pressed
  NavUi::keyboard(s_content, "Save place", "", Places::NAME_BYTES, [](const char *text) {
    if (!text) return;
    String n = text;
    n.trim();
    if (!n.length()) n = Places::defaultName();
    Shell::toast(Places::add(n.c_str(), s_saveLat, s_saveLon) >= 0 ? "Place saved" : "Could not save the place", Ui::LIME);
  });
}

void buildPlaces() {
  Ui::button(s_content, Ui::X, 206, Ui::CW, 72, "Save where I am", Ui::PRIMARY, onSaveHere, nullptr, IC_PLUS);
  const int n = Places::count();
  if (!n) {
    lv_obj_set_pos(Ui::pin(s_content, Ui::MUTED), 218, 390);
    Ui::centred(s_content, "No places yet", &nav_28, Ui::TEXT, 30, 470, 420);
    Ui::centred(s_content, "Save the car, a spring or a view, and NAV-1 takes you back there. You can also hold a point on the map.", &nav_20, Ui::DIM, 40, 518, 400);
    return;
  }
  double lat, lon;
  static float dist[Places::CAPACITY];
  const bool pos = NavUi::here(lat, lon);
  for (int i = 0; i < n; i++) {
    Places::Place p;
    Places::get(i, p);
    s_order[i] = (uint8_t)i;
    dist[i] = pos ? (float)Geo::distanceM(lat, lon, p.lat, p.lon) : i;
  }
  std::sort(s_order, s_order + n, [](uint8_t a, uint8_t b) { return dist[a] < dist[b]; });
  const int pages = (n + PLACES_PER_PAGE - 1) / PLACES_PER_PAGE;
  s_page[1] = constrain(s_page[1], 0, pages - 1);
  for (int r = 0; r < PLACES_PER_PAGE; r++) {
    const int k = s_page[1] * PLACES_PER_PAGE + r;
    if (k >= n) break;
    Places::Place p;
    char w[48];
    Places::get(s_order[k], p);
    NavUi::where(p.lat, p.lon, w, sizeof(w));
    const Ui::Row row = Ui::row(s_content, Ui::X, 290 + r * 88, Ui::CW, 80, IC_PIN, "", w, onPlace, (void *)(intptr_t)s_order[k], Ui::LIME);
    UiText::setName(row.title, p.name);
  }
  Ui::pager(s_content, 740, s_page[1], pages, onPager);
}

// ---------------------------------------------------------------------------------------------------
uint32_t revision() { return s_tab ? Places::revision() : TripRecorder::revision(); }

void build() {
  if (!s_content) return;
  lv_obj_clean(s_content);
  Ui::header(s_content, "Saved");
  static const char *const TABS[] = { "Trips", "Places" };
  Ui::tabs(s_content, TABS, 2, s_tab, onTab);
  s_rev = revision();
  s_nTrips = 0;
  s_loading = false;
  if (s_tab) buildPlaces(); else buildTrips();
}

void create(lv_obj_t *content) {
  s_content = content;
  lv_obj_add_event_cb(lv_obj_get_screen(content), onSwipe, LV_EVENT_GESTURE, nullptr);
  build();
}

void update() {
  if (NavUi::keyboardOpen()) return;
  if (TripUi::removeFailed()) Shell::toast("The trip could not be deleted", Ui::RED);
  if (revision() != s_rev || (!s_tab && s_loading != TripRecorder::loading())) Ui::later(build);
}

void destroy() {
  NavUi::keyboardClose();
  s_content = nullptr;
}

}  // namespace

void savedAppSetPage(int page) { s_tab = constrain(page, 0, 1); s_page[s_tab] = 0; }

extern const AppImpl SAVED_APP = { "Saved", create, update, destroy };
