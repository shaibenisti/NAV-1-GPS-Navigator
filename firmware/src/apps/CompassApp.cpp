// =============================================================================
//  Compass app, two tabs:
//    Compass      heading while moving. The device has no magnetic sensor, so the heading is the GPS course
//                 over ground: valid only while the device moves (NavUi::heading). Standing still the rose
//                 keeps the last heading, greyed, and says so. The direction of travel is always up.
//    Satellites   how many are in use, a bar per satellite (signal), accuracy and position
//  Product UI only.
// =============================================================================
#include "App.h"

#include <Arduino.h>
#include <algorithm>
#include <math.h>
#include "../services/Geo.h"
#include "../services/Location.h"
#include "../services/Navigator.h"
#include "../ui/NavUi.h"
#include "../ui/Ui.h"
#include "../ui/UiText.h"

namespace {

constexpr int BARS = 18, BAR_H = 206;
lv_obj_t *s_content = nullptr;
int s_tab = 0;
struct Parts {
  lv_obj_t *heading, *dial, *speed, *hint;
  lv_obj_t *count, *words, *bar[BARS], *accuracy, *altitude, *lat, *lon;
};
Parts s_ui = {};
float s_heading = 0;        // shown heading, degrees (smoothed)
bool s_seen = false;        // a heading was ever shown

void build();
void onTab(lv_event_t *e) { s_tab = (int)(intptr_t)lv_event_get_user_data(e); Ui::later(build); }

void buildCompass() {
  s_ui.heading = Ui::centred(s_content, "--", &nav_48, Ui::TEXT, 0, 206, Ui::W);
  s_ui.dial = Ui::dial(s_content, 35, 292, 410);
  Ui::arrow(s_content, 223, 259, 34, Ui::LIME);
  s_ui.speed = Ui::centred(s_content, "0", &nav_digits_92, Ui::TEXT, 140, 446, 200);
  Ui::centred(s_content, "km/h", &nav_23, Ui::DIM, 140, 526, 200);
  s_ui.hint = Ui::centred(s_content, "", &nav_20, Ui::DIM, 20, 736, 440);
}

void updateCompass() {
  const GpsData d = Location::snapshot();
  const bool fix = Location::quality(d) == Location::Quality::Fix;
  float h;
  const bool moving = NavUi::heading(h);
  if (moving) {
    float diff = h - s_heading;
    while (diff > 180) diff -= 360;
    while (diff < -180) diff += 360;
    s_heading = s_seen ? fmodf(s_heading + diff * 0.6f + 360, 360) : h;
    s_seen = true;
  }
  char b[96];
  if (s_seen) snprintf(b, sizeof(b), "%s %.0f\xc2\xb0", Geo::cardinal(s_heading), s_heading); else strcpy(b, "--");
  Apps::setText(s_ui.heading, b);
  Ui::setDial(s_ui.dial, s_heading, -1, moving);
  snprintf(b, sizeof(b), "%.0f", fix && d.speedValid ? d.speedKmh : 0.0);
  Apps::setText(s_ui.speed, b);
  if (!fix) Apps::setText(s_ui.hint, "Waiting for GPS");
  else if (Navigator::active() && Navigator::status().distM >= 0) {
    const Navigator::Status st = Navigator::status();
    char m[16];
    Geo::formatDistance(st.distM, m, sizeof(m));
    char name[56];
    UiText::visual(st.name, name, sizeof(name));
    snprintf(b, sizeof(b), "%s: %s", name, m);
    Apps::setText(s_ui.hint, b);
  } else Apps::setText(s_ui.hint, moving ? "The way you are going is up" : "Works while you are moving");
}

void buildSatellites() {
  s_ui.count = Ui::label(s_content, "0", &nav_digits_72, Ui::TEXT, 24, 214);
  s_ui.words = Ui::label(s_content, "", &nav_20, Ui::DIM, 90, 244);
  lv_obj_t *c = Ui::box(s_content, Ui::X, 292, Ui::CW, 250, Ui::PANEL, 28);
  const int w = (Ui::CW - 40 - (BARS - 1) * 7) / BARS;
  for (int i = 0; i < BARS; i++) s_ui.bar[i] = Ui::box(c, 20 + i * (w + 7), 228, w, 6, Ui::RAISED, 6);
  c = Ui::box(s_content, Ui::X, 558, Ui::CW, 196, Ui::PANEL, 28);
  s_ui.accuracy = Ui::stat(c, 24, 20, "--", "Accuracy");
  s_ui.altitude = Ui::stat(c, 236, 20, "--", "Altitude");
  s_ui.lat = Ui::stat(c, 24, 108, "--", "Latitude");
  s_ui.lon = Ui::stat(c, 236, 108, "--", "Longitude");
}

void updateSatellites() {
  const GpsData d = Location::snapshot();
  const bool fix = Location::quality(d) == Location::Quality::Fix;
  static GpsSat sats[64];
  int n = Location::satellites(sats, 64);
  std::sort(sats, sats + n, [](const GpsSat &a, const GpsSat &b) { return a.snr > b.snr; });
  while (n > 0 && sats[n - 1].snr <= 0) n--;                     // not received
  const unsigned count = fix ? d.satsUsed : (unsigned)n;
  char b[64];
  snprintf(b, sizeof(b), "%u", count);
  if (strcmp(lv_label_get_text(s_ui.count), b)) { lv_label_set_text(s_ui.count, b); lv_obj_update_layout(s_ui.count); lv_obj_set_x(s_ui.words, 24 + lv_obj_get_width(s_ui.count) + 14); }
  int best = 0;
  for (int i = 0; i < n && i < 4; i++) best += sats[i].snr;
  const char *signal = best >= 4 * 35 ? "strong signal" : best >= 4 * 25 ? "fair signal" : "weak signal";
  if (!d.linkUp) strcpy(b, "no answer from the GPS");
  else snprintf(b, sizeof(b), n ? "%s, %s" : "%s", fix ? "satellites in use" : n ? "heard, still searching" : "satellites. Go outdoors.", signal);
  Apps::setText(s_ui.words, b);
  for (int i = 0; i < BARS; i++) {
    const int h = i < n ? constrain(sats[i].snr * BAR_H / 50, 10, BAR_H) : 6;
    if (lv_obj_get_style_height(s_ui.bar[i], LV_PART_MAIN) != h) { lv_obj_set_height(s_ui.bar[i], h); lv_obj_set_y(s_ui.bar[i], 228 - h); }
    const lv_color_t c = lv_color_hex(i >= n ? Ui::RAISED : sats[i].used ? Ui::LIME : Ui::MUTED);
    if (!lv_color_eq(lv_obj_get_style_bg_color(s_ui.bar[i], LV_PART_MAIN), c)) lv_obj_set_style_bg_color(s_ui.bar[i], c, 0);
  }
  if (fix && d.hdopValid) { strlcpy(b, Location::hdopWord(d.hdop), sizeof(b)); b[0] = (char)toupper(b[0]); } else strcpy(b, "--");
  Apps::setText(s_ui.accuracy, b);
  if (fix && d.altValid) snprintf(b, sizeof(b), "%.0f m", d.altM); else strcpy(b, "--");
  Apps::setText(s_ui.altitude, b);
  if (fix && d.locValid) snprintf(b, sizeof(b), "%.5f", d.lat); else strcpy(b, "--");
  Apps::setText(s_ui.lat, b);
  if (fix && d.locValid) snprintf(b, sizeof(b), "%.5f", d.lng); else strcpy(b, "--");
  Apps::setText(s_ui.lon, b);
}

void update() {
  if (s_tab) updateSatellites(); else updateCompass();
}

void build() {
  if (!s_content) return;
  lv_obj_clean(s_content);
  s_ui = {};
  Ui::header(s_content, "Compass");
  static const char *const TABS[] = { "Compass", "Satellites" };
  Ui::tabs(s_content, TABS, 2, s_tab, onTab);
  if (s_tab) buildSatellites(); else buildCompass();
  update();
}

void create(lv_obj_t *content) { s_content = content; build(); }
void destroy() { s_content = nullptr; s_ui = {}; }

}  // namespace

void compassAppSetPage(int page) { s_tab = constrain(page, 0, 1); }

extern const AppImpl COMPASS_APP = { "Compass", create, update, destroy };
