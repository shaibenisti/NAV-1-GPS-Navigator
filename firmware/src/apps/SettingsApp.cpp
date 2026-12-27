// =============================================================================
//  Settings app: one list (brightness, dimming, time zone, storage, this device); the rest are pages behind
//  its rows. Storage and files: StoragePages.cpp. Everything goes through the services.
//  Product UI only.
// =============================================================================
#include "App.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include "../../version.h"
#include "../diag/Diag.h"
#include "../services/Backlight.h"
#include "../services/Ota.h"
#include "../services/Storage.h"
#include "../services/TimeService.h"
#include "../services/WebService.h"
#include "../shell/Shell.h"
#include "../ui/Ui.h"
#include "StoragePages.h"

void settingsAppBack(lv_event_t *);

namespace {

enum Page : uint8_t { MAIN, TIME_ZONE, STORAGE, FILES, DEVICE, TOUCH, PAGES };
Page s_page = MAIN;
lv_obj_t *s_content = nullptr;
constexpr int HEALTH = 12;                          // Diag::healthRows() gives 9 today
struct Parts {
  lv_obj_t *bright, *chip[4], *clock, *clockSub;
  lv_obj_t *dot[HEALTH], *value[HEALTH], *state;
  Ui::Row update;
  lv_obj_t *draw;
};
Parts s_ui = {};
Diag::HealthRow *s_rows = nullptr;                  // PSRAM
constexpr int INK = 500;
lv_point_t *s_ink = nullptr;                        // touch test: the drawn line (x = -1: pen up)
int s_inkN = 0;

void build();
void onPage(lv_event_t *e) {
  s_page = (Page)(intptr_t)lv_event_get_user_data(e);
  if (s_page == STORAGE) StoragePages::showStorage();
  Ui::later(build);
}

// ---- main -----------------------------------------------------------------------------------------
const uint32_t DIM_S[] = { 0, 30, 60, 300 };
const char *const DIM_TEXT[] = { "Never", "30 s", "1 min", "5 min" };

void onBrightness(lv_event_t *e) {                  // live while dragging, saved on release
  lv_obj_t *s = lv_event_get_target_obj(e);
  Backlight::setBrightness(lv_slider_get_value(s), lv_event_get_code(e) == LV_EVENT_RELEASED);
  char b[8];
  snprintf(b, sizeof(b), "%d%%", Backlight::brightness());
  Apps::setText(s_ui.bright, b);
}

void showDim() {
  for (int i = 0; i < 4; i++) {
    const bool on = DIM_S[i] == Backlight::dimAfter();
    lv_obj_set_style_bg_color(s_ui.chip[i], lv_color_hex(on ? Ui::LIME : Ui::RAISED), 0);
    lv_obj_set_style_text_color(lv_obj_get_child(s_ui.chip[i], 0), lv_color_hex(on ? Ui::ON_LIME : Ui::TEXT), 0);
  }
}
void onDim(lv_event_t *e) { Backlight::setDimAfter(DIM_S[(intptr_t)lv_event_get_user_data(e)]); showDim(); }

const char *healthWord() {                          // the worst of all parts
  if (!s_rows) s_rows = (Diag::HealthRow *)heap_caps_malloc(sizeof(Diag::HealthRow) * HEALTH, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  const int n = s_rows ? Diag::healthRows(s_rows, HEALTH) : 0;
  const char *bad = nullptr;
  for (int i = 0; i < n; i++) if (s_rows[i].level == Diag::PROBLEM) bad = s_rows[i].name;
  static char b[48];
  if (!bad) return "Everything works";
  snprintf(b, sizeof(b), "Look at: %s", bad);
  return b;
}

void buildMain() {
  char b[48];
  lv_obj_t *c = Ui::box(s_content, Ui::X, 140, Ui::CW, 136, Ui::PANEL, 24);
  lv_obj_t *i = Ui::box(c, 16, 14, 52, 52, Ui::RAISED, LV_RADIUS_CIRCLE);
  lv_obj_center(Ui::label(i, IC_SUN, &nav_icons_28, Ui::TEXT, 0, 0));
  Ui::label(c, "Brightness", &nav_23, Ui::TEXT, 84, 26);
  snprintf(b, sizeof(b), "%d%%", Backlight::brightness());
  s_ui.bright = Ui::label(c, b, &nav_20, Ui::DIM, 370, 28);
  lv_obj_t *s = lv_slider_create(c);
  lv_slider_set_range(s, 10, 100);
  lv_slider_set_value(s, Backlight::brightness(), LV_ANIM_OFF);
  lv_obj_set_size(s, 392, 14);
  lv_obj_set_pos(s, 28, 96);
  lv_obj_set_ext_click_area(s, 22);
  lv_obj_set_style_bg_color(s, lv_color_hex(Ui::RAISED), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s, lv_color_hex(Ui::LIME), LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(s, lv_color_hex(Ui::LIME), LV_PART_KNOB);
  lv_obj_set_style_pad_all(s, 10, LV_PART_KNOB);
  lv_obj_add_event_cb(s, onBrightness, LV_EVENT_VALUE_CHANGED, nullptr);
  lv_obj_add_event_cb(s, onBrightness, LV_EVENT_RELEASED, nullptr);

  c = Ui::box(s_content, Ui::X, 286, Ui::CW, 130, Ui::PANEL, 24);
  Ui::label(c, "Dim when not touched", &nav_20, Ui::TEXT, 20, 16);
  for (int k = 0; k < 4; k++) {
    s_ui.chip[k] = Ui::box(c, 18 + k * 105, 58, 97, 54, Ui::RAISED, 18);
    Ui::tappable(s_ui.chip[k], Ui::BORDER, onDim, (void *)(intptr_t)k);
    lv_obj_center(Ui::label(s_ui.chip[k], DIM_TEXT[k], &nav_18, Ui::TEXT, 0, 0));
  }
  showDim();
  Ui::row(s_content, Ui::X, 426, Ui::CW, 84, IC_CLOCK, "Time zone", TimeService::zoneName(TimeService::zone()), onPage, (void *)TIME_ZONE);
  uint64_t total = 0, freeB = 0;
  if (Storage::usage(total, freeB)) snprintf(b, sizeof(b), "%.1f GB free of %.0f", freeB / 1073741824.0, total / 1073741824.0);
  else strcpy(b, "No SD card");
  Ui::row(s_content, Ui::X, 520, Ui::CW, 84, IC_CARD, "Storage", b, onPage, (void *)STORAGE);
  const char *h = healthWord();
  Ui::row(s_content, Ui::X, 614, Ui::CW, 84, IC_HEART, "This device", h, onPage, (void *)DEVICE, strcmp(h, "Everything works") ? Ui::AMBER : Ui::LIME);
}

// ---- time zone ------------------------------------------------------------------------------------
void onZone(lv_event_t *e) { TimeService::setZone((int)(intptr_t)lv_event_get_user_data(e)); Ui::later(build); }

void updateClock() {
  struct tm t;
  char b[16];
  if (TimeService::local(t)) snprintf(b, sizeof(b), "%02d:%02d", t.tm_hour, t.tm_min); else strcpy(b, "--:--");
  Apps::setText(s_ui.clock, b);
  Apps::setText(s_ui.clockSub, !strcmp(TimeService::source(), "GPS") ? "Set by GPS, always exact" : !strcmp(TimeService::source(), "NTP") ? "Set from the internet" : "Waiting for GPS or Wi-Fi");
}

void buildZone() {
  lv_obj_t *c = Ui::box(s_content, Ui::X, 140, Ui::CW, 144, Ui::PANEL, 26);
  s_ui.clock = Ui::centred(c, "", &nav_digits_72, Ui::TEXT, 0, 24, Ui::CW);
  s_ui.clockSub = Ui::centred(c, "", &nav_18, Ui::DIM, 0, 98, Ui::CW);
  updateClock();
  for (int i = 0; i < TimeService::zoneCount(); i++) {
    const bool on = i == TimeService::zone();
    lv_obj_t *b = Ui::box(s_content, Ui::X + (i & 1) * 229, 300 + i / 2 * 78, 219, 68, on ? Ui::LIME : Ui::PANEL, 22);
    Ui::tappable(b, on ? 0x93C63A : Ui::RAISED, onZone, (void *)(intptr_t)i);
    lv_obj_center(Ui::label(b, TimeService::zoneName(i), &nav_20, on ? Ui::ON_LIME : Ui::TEXT, 0, 0));
  }
}

// ---- this device ----------------------------------------------------------------------------------
void updateDevice() {
  Apps::setText(s_ui.state, healthWord());
  if (!s_rows) return;
  const int n = Diag::healthRows(s_rows, HEALTH);
  static const uint32_t COLOR[] = { Ui::LIME, Ui::AMBER, Ui::RED, Ui::MUTED };
  for (int i = 0; i < n && i < HEALTH && s_ui.value[i]; i++) {
    if (char *cut = strstr(s_rows[i].text, "  -  ")) *cut = 0;       // the first thing it says is enough here
    Apps::setText(s_ui.value[i], s_rows[i].text);
    lv_obj_set_style_bg_color(s_ui.dot[i], lv_color_hex(COLOR[s_rows[i].level]), 0);
  }
  const Ota::State st = Ota::state();
  Apps::setText(s_ui.update.sub, st == Ota::State::Armed ? "Waiting for the PC. Tap to stop." : st == Ota::State::Failed ? Ota::lastError().c_str() : "From the PC, over Wi-Fi");
}

void onUpdate(lv_event_t *e) {
  if (Ota::state() == Ota::State::Armed) { Ota::disarm(); updateDevice(); return; }
  Ui::ask(lv_event_get_target_obj(e), "Allow an update?", "For 10 minutes the PC can send a new version. If it does not run well, NAV-1 goes back to this one.",
          "Allow", Ui::PRIMARY, "Not now", [](bool yes) {
            if (!yes) return;
            if (!WebService::url().length()) { Shell::toast("Connect NAV-1 to Wi-Fi first", Ui::AMBER); return; }
            Ota::arm();
          });
}

void buildDevice() {
  lv_obj_t *c = Ui::box(s_content, Ui::X, 136, Ui::CW, 100, Ui::PANEL, 26);
  lv_obj_t *logo = Ui::box(c, 20, 16, 68, 68, Ui::LIME, LV_RADIUS_CIRCLE);
  Ui::setArrow(Ui::arrow(logo, 9, 9, 50, Ui::BG), 35, Ui::BG);
  Ui::label(c, "NAV-1", &nav_28, Ui::TEXT, 106, 14);
  Ui::label(c, "Version " FW_VERSION, &nav_18, Ui::DIM, 106, 54);
  s_ui.state = Ui::cut(c, healthWord(), &nav_18, Ui::DIM, 236, 54, 200);
  c = Ui::box(s_content, Ui::X, 246, Ui::CW, 336, Ui::PANEL, 26);
  const int n = s_rows ? min(9, Diag::healthRows(s_rows, HEALTH)) : 0;
  for (int i = 0; i < n; i++) s_ui.value[i] = Ui::legend(c, 22, 18 + i * 34, 404, Ui::MUTED, s_rows[i].name, "", &s_ui.dot[i]);
  s_ui.update = Ui::row(s_content, Ui::X, 592, Ui::CW, 84, IC_UP, "Update", " ", onUpdate);
  Ui::row(s_content, Ui::X, 686, Ui::CW, 84, IC_TOUCH, "Touch test", "Draw on the screen", onPage, (void *)TOUCH);
  updateDevice();
}

// ---- touch test -----------------------------------------------------------------------------------
void onInkDraw(lv_event_t *e) {
  lv_layer_t *layer = lv_event_get_layer(e);
  lv_draw_line_dsc_t l;
  lv_draw_line_dsc_init(&l);
  l.color = lv_color_hex(Ui::RAISED);
  l.width = 2;
  auto line = [&](int x0, int y0, int x1, int y1) { l.p1.x = x0; l.p1.y = y0; l.p2.x = x1; l.p2.y = y1; lv_draw_line(layer, &l); };
  for (int x = 60; x < 480; x += 60) line(x, 140, x, 690);
  for (int y = 140; y <= 690; y += 55) line(0, y, 480, y);
  l.color = lv_color_hex(Ui::LIME);
  l.width = 12;
  l.round_start = l.round_end = 1;
  for (int i = 1; i < s_inkN; i++) if (s_ink[i].x >= 0 && s_ink[i - 1].x >= 0) line(s_ink[i - 1].x, s_ink[i - 1].y, s_ink[i].x, s_ink[i].y);
}

void onInk(lv_event_t *e) {
  lv_point_t p;
  lv_indev_get_point(lv_indev_active(), &p);
  if (!s_ink) return;
  if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
    if (s_inkN > INK - 60) { s_inkN = 0; lv_obj_invalidate(s_ui.draw); }          // full: a clean sheet
    if (s_inkN) s_ink[s_inkN++] = { -1, -1 };
  }
  if (s_inkN >= INK) return;
  const lv_point_t from = s_inkN && s_ink[s_inkN - 1].x >= 0 ? s_ink[s_inkN - 1] : p;
  if (s_inkN && from.x == p.x && from.y == p.y && lv_event_get_code(e) != LV_EVENT_PRESSED) return;
  s_ink[s_inkN++] = p;
  const lv_area_t a = { min(from.x, p.x) - 8, min(from.y, p.y) - 8, max(from.x, p.x) + 8, max(from.y, p.y) + 8 };
  lv_obj_invalidate_area(s_ui.draw, &a);
}

void buildTouch() {
  if (!s_ink) s_ink = (lv_point_t *)heap_caps_malloc(sizeof(lv_point_t) * (INK + 2), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_inkN = 0;
  s_ui.draw = Ui::group(s_content, 0, 132, Ui::W, 560);
  lv_obj_set_clickable(s_ui.draw, true);
  lv_obj_add_event_cb(s_ui.draw, onInkDraw, LV_EVENT_DRAW_MAIN, nullptr);
  lv_obj_add_event_cb(s_ui.draw, onInk, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(s_ui.draw, onInk, LV_EVENT_PRESSING, nullptr);
  Ui::centred(s_content, "Draw with your finger", &nav_23, Ui::TEXT, 0, 706, Ui::W);
  Ui::centred(s_content, "The line should follow it", &nav_18, Ui::DIM, 0, 742, Ui::W);
}

// ---------------------------------------------------------------------------------------------------
void build() {
  if (!s_content) return;
  StoragePages::close();
  s_ui = {};
  if (s_page == STORAGE || s_page == FILES) { StoragePages::build(s_content); return; }
  lv_obj_clean(s_content);
  static const char *const TITLE[PAGES] = { "Settings", "Time zone", "", "", "This device", "Touch test" };
  Ui::header(s_content, TITLE[s_page], s_page == MAIN ? nullptr : settingsAppBack);
  switch (s_page) {
    case TIME_ZONE: buildZone(); break;
    case DEVICE: buildDevice(); break;
    case TOUCH: buildTouch(); break;
    default: buildMain(); break;
  }
}

void create(lv_obj_t *content) { s_content = content; build(); }

void update() {
  static uint32_t last = 0;
  if (Ui::asking()) return;
  if (s_page == STORAGE || s_page == FILES) { StoragePages::update(); return; }
  if (millis() - last < 2000) return;
  last = millis();
  if (s_page == TIME_ZONE) updateClock();
  else if (s_page == DEVICE) updateDevice();
}

void destroy() {
  StoragePages::close();
  s_content = nullptr;
  s_ui = {};
  s_page = MAIN;
}

}  // namespace

void settingsAppBack(lv_event_t *) {
  if (s_page == STORAGE || s_page == FILES) { if (!StoragePages::back()) s_page = MAIN; }
  else s_page = s_page == TOUCH ? DEVICE : MAIN;
  Ui::later(build);
}

void settingsAppSetPage(int page) {
  s_page = (Page)constrain(page, 0, PAGES - 1);
  if (s_page == STORAGE) StoragePages::showStorage();
  else if (s_page == FILES) StoragePages::showFiles();
}

extern const AppImpl SETTINGS_APP = { "Settings", create, update, destroy };
