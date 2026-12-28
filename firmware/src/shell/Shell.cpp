#include <Preferences.h>
#include "Shell.h"

#include <esp_heap_caps.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include "../../config.h"
#include "../LvglPort.h"
#include "../Display.h"
#include "../services/MapRender.h"
#include "../services/MapTiles.h"
#include "../SdLog.h"
#include "../GpsCsv.h"
#include "../ui/Transitions.h"
#include "../RgbPanel.h"
#include "../TouchPort.h"
#include "../services/Settings.h"
#include "../services/WifiService.h"
#include "../services/BleService.h"
#include "../diag/Diag.h"
#include "../diag/Health.h"
#include "../diag/GpsReplay.h"
#include "../services/TripRecorder.h"
#include "../services/WebService.h"
#include "../services/Location.h"
#include "../services/GpsAssist.h"
#include "../services/GpsConfig.h"
#include "../services/Storage.h"
#include "../services/Assets.h"
#include "../services/Ota.h"
#include "../services/Backlight.h"
#include "../services/TimeService.h"
#include "../services/Places.h"
#include "../services/Navigator.h"
#include "../services/Odometer.h"
#include "../services/Geo.h"
#include "../ui/NavUi.h"
#include "../ui/TripUi.h"
#include "../ui/Ui.h"
#include "../ui/UiText.h"
#include "../apps/App.h"
#include "HomeMap.h"

namespace {

// ---- services --------------------------------------------------------------------
GpsLink *s_link = nullptr;
GpsParser *s_parser = nullptr;
SdLog s_sd;
uint32_t s_lastLogMs = 0;

// ---- UI objects -------------------------------------------------------------------
lv_obj_t *s_home = nullptr;
lv_obj_t *s_dots[2] = {};
lv_obj_t *s_sbTime = nullptr, *s_sbGps = nullptr;

const Apps::Entry &app(int i) { return Apps::entry(i); }   // launcher registry (apps/Apps.cpp)

// ---- measurement ------------------------------------------------------------------
struct PhaseStats {
  uint32_t animFrames = 0;
  uint64_t animIntervalUsSum = 0;     // between consecutive animation frames
  uint32_t animIntervalUsMax = 0;
  uint64_t animRenderUsSum = 0;
  uint32_t animRenderUsMax = 0;
  uint32_t loopUsMax = 0;
};
PhaseStats s_phase;
uint32_t s_prevAnimFrameEnd = 0;

// ---- flicker probe (console "flash") -----------------------------------------------
bool s_probe = false;
uint32_t s_probeT0 = 0, s_flashBackAt = 0;
int s_probeFrame = 0;
uint32_t s_drawBottom = 0, s_drawHome = 0, s_drawApp = 0, s_drawTiles = 0;

void countDraw(lv_event_t *e) { (*(uint32_t *)lv_event_get_user_data(e))++; }

// % of pure-white pixels on a 40 x 24 grid of the live framebuffer (CPU view).
float whitePct() {
  const uint16_t *fb = LvglPort::shownFramebuffer();
  int white = 0, n = 0;
  for (int y = 10; y < Display::HEIGHT; y += 20)
    for (int x = 10; x < Display::WIDTH; x += 20, n++)
      if (fb[y * Display::WIDTH + x] == 0xFFFF) white++;
  return 100.0f * white / n;
}

void probeFrame() {
  Serial.printf("[FL] +%4ums frame %2d stale=%u white=%5.1f%% draws: bottom=%u home=%u app=%u tiles=%u anims=%u\n",
                (unsigned)(millis() - s_probeT0), ++s_probeFrame, (unsigned)LvglPort::lastStalePixels(), whitePct(),
                (unsigned)s_drawBottom, (unsigned)s_drawHome, (unsigned)s_drawApp, (unsigned)s_drawTiles,
                (unsigned)lv_anim_count_running());
  s_drawBottom = s_drawHome = s_drawApp = s_drawTiles = 0;
  if (millis() - s_probeT0 > 1800) { s_probe = false; LvglPort::setStaleCheck(false); Serial.println("[FL] probe end"); }
}

void onInvalidate(lv_event_t *e) {
  if (!s_probe) return;
  const lv_area_t *a = (const lv_area_t *)lv_event_get_param(e);
  if (a) Serial.printf("[FL]   invalidate x%d..%d y%d..%d\n", (int)a->x1, (int)a->x2, (int)a->y1, (int)a->y2);
}

// Navigation timing (validate.ps1 / stress.ps1 parse "[UI] visible <name> <ms> ms"): from the
// request (tap, console) to the end of the first frame rendered with the new screen active.
uint32_t s_navT0 = 0;
const char *s_navTarget = nullptr;
lv_obj_t *s_navScreen = nullptr;

void onFrame(uint32_t startUs, uint32_t endUs) {
  if (s_navTarget && s_navScreen && lv_screen_active() == s_navScreen) {
    Serial.printf("[UI] visible %s %u ms\n", s_navTarget, (unsigned)(millis() - s_navT0));
    s_navTarget = nullptr;
  }
  if (s_probe) probeFrame();
  if (lv_anim_count_running() == 0) { s_prevAnimFrameEnd = 0; return; }
  s_phase.animFrames++;
  const uint32_t render = endUs - startUs;
  s_phase.animRenderUsSum += render;
  if (render > s_phase.animRenderUsMax) s_phase.animRenderUsMax = render;
  if (s_prevAnimFrameEnd) {
    const uint32_t iv = endUs - s_prevAnimFrameEnd;
    s_phase.animIntervalUsSum += iv;
    if (iv > s_phase.animIntervalUsMax) s_phase.animIntervalUsMax = iv;
  }
  s_prevAnimFrameEnd = endUs;
}

void printMem(const char *tag) {
  Serial.printf("[SHELL] %s mem: internal free=%u min=%u largest=%u | psram free=%u min=%u\n", tag,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
}

void printPhase(const char *name) {
  const PhaseStats &p = s_phase;
  const uint32_t intervals = p.animFrames > 1 ? p.animFrames - 1 : 0;
  const float fpsAvg = (intervals && p.animIntervalUsSum) ? intervals * 1e6f / (float)p.animIntervalUsSum : 0;
  const float fpsWorst = p.animIntervalUsMax ? 1e6f / p.animIntervalUsMax : 0;
  Serial.printf("[SHELL] RESULT %-10s mode=%s wifi=%s | anim frames=%u fps avg=%.1f worst=%.1f | "
                "render avg=%.1fms max=%.1fms | loop max=%.1fms | gps overflow=%u bad_crc=%u\n",
                name, LvglPort::modeName(), WifiService::stateName(WifiService::state()),
                (unsigned)p.animFrames, fpsAvg, fpsWorst,
                p.animFrames ? p.animRenderUsSum / 1000.0f / p.animFrames : 0.0f,
                p.animRenderUsMax / 1000.0f, p.loopUsMax / 1000.0f,
                (unsigned)s_link->stats().overflows, (unsigned)s_link->stats().badChecksum);
  const LvglPort::FrameStats f = LvglPort::takeFrameStats();
  Serial.printf("[SHELL]   all frames=%u: render avg=%.1fms, of which flush avg=%.1fms (rotate %.1fms, %u flush calls)\n",
                (unsigned)f.frames, f.frames ? f.renderUsSum / 1000.0f / f.frames : 0.0f,
                f.frames ? f.flushUsSum / 1000.0f / f.frames : 0.0f,
                f.frames ? f.rotateUsSum / 1000.0f / f.frames : 0.0f, (unsigned)f.flushCalls);
  printMem(name);
  s_phase = PhaseStats();
}

// ---- UI: home ------------------------------------------------------------------------------
//  Page 1: the map, Start trip, Saved. Page 2: Compass, Connect, Settings. The clock is on both.
//  - swipe left/right anywhere on Home, the dots or the chevrons -> instant page switch (never counts as a tap)
//  - tap a card -> it zooms (Transitions::zoomOpen), then the app screen appears
//  - Home button of an app -> instant Home + pulse on the card the app came from
constexpr int PAGES = 2;
lv_obj_t *s_pages[PAGES] = {};
lv_obj_t *s_tileBtn[Apps::COUNT] = {}, *s_tileIcon[Apps::COUNT] = {};
lv_obj_t *s_clock = nullptr, *s_weekday = nullptr, *s_date = nullptr, *s_start = nullptr;
lv_obj_t *s_savedThumb = nullptr, *s_savedCount = nullptr, *s_savedLast = nullptr;
lv_obj_t *s_miniDial = nullptr, *s_miniHeading = nullptr, *s_miniSats = nullptr;
int s_page = 0;
int s_openedApp = -1;
bool s_pulseOn = true;                 // console "pulse 0/1": A/B the Back highlight

void updateHome();
void openApp(int index);

void setPageDots(int page) {
  for (int i = 0; i < PAGES; i++) {
    lv_obj_set_size(s_dots[i], i == page ? 34 : 12, 12);
    lv_obj_set_pos(s_dots[i], 210 + i * 52 - (i == page ? 17 : 6), 764);
    lv_obj_set_style_bg_color(s_dots[i], lv_color_hex(i == page ? Ui::LIME : Ui::MUTED), 0);
  }
}

void showPage(int page) {
  page = LV_CLAMP(0, page, PAGES - 1);
  if (page == s_page) return;
  for (int p = 0; p < PAGES; p++) lv_obj_set_hidden(s_pages[p], p != page);
  s_page = page;
  setPageDots(page);
  updateHome();
}

void onHomeGesture(lv_event_t *) {
  if (Transitions::zoomRunning() || Ui::asking()) return;
  lv_indev_t *indev = lv_indev_active();
  const lv_dir_t dir = lv_indev_get_gesture_dir(indev);
  if (dir == LV_DIR_LEFT) showPage(s_page + 1);
  else if (dir == LV_DIR_RIGHT) showPage(s_page - 1);
  else return;
  lv_indev_wait_release(indev);        // LVGL would otherwise send CLICKED to the card on release
}

void onAppClicked(lv_event_t *e) {
  if (Transitions::zoomRunning()) return;
  openApp((int)(intptr_t)lv_event_get_user_data(e));
}

void onStartTrip(lv_event_t *) {
  if (Transitions::zoomRunning()) return;
  if (Shell::startTrip()) openApp(Apps::indexOf("Map"));
}

lv_obj_t *appCard(const char *name, int x, int y, int w, int h) {
  const int i = Apps::indexOf(name);
  lv_obj_t *c = Ui::box(s_pages[app(i).page], x, y, w, h, Ui::PANEL, 28);
  Ui::tappable(c, Ui::RAISED, onAppClicked, (void *)(intptr_t)i);
  s_tileBtn[i] = c;
  return c;
}

void appTile(const char *name, const char *icon, const char *sub, int x) {
  lv_obj_t *c = appCard(name, x, 434, 218, 290);
  s_tileIcon[Apps::indexOf(name)] = Ui::label(c, icon, &nav_icons_42, Ui::LIME, 22, 24);
  Ui::label(c, name, &nav_28, Ui::TEXT, 22, 206);
  Ui::label(c, sub, &nav_18, Ui::DIM, 22, 246);
}

void buildHome() {
  s_home = lv_obj_create(nullptr);
  lv_obj_set_scrollable(s_home, false);            // no scroll engine: gestures only
  lv_obj_set_style_bg_color(s_home, lv_color_hex(Ui::BG), 0);
  lv_obj_add_event_cb(s_home, onHomeGesture, LV_EVENT_GESTURE, nullptr);

  s_clock = Ui::label(s_home, "--:--", &nav_digits_72, Ui::TEXT, 22, 66);
  for (lv_obj_t **l : { &s_weekday, &s_date }) {
    *l = Ui::label(s_home, "", l == &s_weekday ? &nav_23 : &nav_18, l == &s_weekday ? Ui::TEXT : Ui::DIM, 258, l == &s_weekday ? 70 : 102);
    lv_obj_set_width(*l, 200);
    lv_obj_set_style_text_align(*l, LV_TEXT_ALIGN_RIGHT, 0);
  }
  for (int p = 0; p < PAGES; p++) {
    s_pages[p] = Ui::group(s_home, 0, 0, Ui::W, Ui::H);
    lv_obj_set_hidden(s_pages[p], p != 0);
    // chevron to the other page
    lv_obj_t *c = Ui::group(s_pages[p], p ? 0 : 400, 740, 80, 60);
    lv_obj_set_clickable(c, true);
    lv_obj_add_event_cb(c, [](lv_event_t *) { showPage(1 - s_page); }, LV_EVENT_CLICKED, nullptr);
    Ui::label(c, p ? IC_BACK : IC_NEXT, &nav_icons_28, Ui::DIM, 26, 16);
  }
  for (int i = 0; i < PAGES; i++) s_dots[i] = Ui::box(s_home, 0, 0, 12, 12, Ui::MUTED, 6);
  setPageDots(0);

  // page 1
  lv_obj_t *m = appCard("Map", Ui::X, 150, HomeMap::W, HomeMap::H);
  HomeMap::create(m);
  lv_obj_t *edge = Ui::group(m, 0, 0, HomeMap::W, HomeMap::H);
  lv_obj_set_style_radius(edge, 28, 0);
  lv_obj_set_style_border_width(edge, 2, 0);
  lv_obj_set_style_border_color(edge, lv_color_hex(Ui::EDGE), 0);
  lv_obj_t *pill = Ui::box(m, 14, 276, 120, 50, Ui::PANEL, 25);
  Ui::label(pill, IC_MAP, &nav_icons_28, Ui::LIME, 18, 11);
  Ui::label(pill, "Map", &nav_23, Ui::TEXT, 54, 11);
  s_start = Ui::button(s_pages[0], Ui::X, 506, Ui::CW, 84, "Start trip", Ui::PRIMARY, onStartTrip, nullptr, nullptr, &nav_28);
  lv_obj_t *s = appCard("Saved", Ui::X, 604, Ui::CW, 120);
  s_savedThumb = TripUi::thumb(s, 14, 14, 92, Ui::BG);
  Ui::label(s, "Saved", &nav_28, Ui::TEXT, 124, 12);
  s_savedCount = Ui::label(s, "", &nav_18, Ui::DIM, 124, 50);
  s_savedLast = Ui::label(s, "", &nav_18, Ui::DIM, 124, 78);
  Ui::label(s, IC_NEXT, &nav_icons_28, Ui::DIM, 402, 46);

  // page 2
  lv_obj_t *c = appCard("Compass", Ui::X, 150, Ui::CW, 270);
  s_miniDial = Ui::dial(c, 20, 60, 150);
  Ui::label(c, "Compass", &nav_28, Ui::TEXT, 192, 66);
  s_miniHeading = Ui::label(c, "--", &nav_48, Ui::TEXT, 192, 104);
  s_miniSats = Ui::label(c, "", &nav_18, Ui::DIM, 192, 170);
  appTile("Connect", IC_PHONE, "iPhone, Wi-Fi", Ui::X);
  appTile("Settings", IC_GEAR, "Screen, storage", Ui::X + 230);
}

// Values on Home: twice a second while it is shown, and right before it is
void updateHome() {
  char b[64], t[24];
  struct tm lt;
  const bool clock = TimeService::local(lt);
  if (clock) snprintf(b, sizeof(b), "%02d:%02d", lt.tm_hour, lt.tm_min); else strcpy(b, "--:--");
  Apps::setText(s_clock, b);
  static const char *const DAY[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
  static const char *const MONTH[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
  if (clock) snprintf(b, sizeof(b), "%d %s", lt.tm_mday, MONTH[lt.tm_mon % 12]); else b[0] = 0;
  Apps::setText(s_weekday, clock ? DAY[lt.tm_wday % 7] : "");
  Apps::setText(s_date, b);

  if (s_page == 0) {
    const bool rec = TripRecorder::recording();
    Ui::setButton(s_start, rec ? "Back to your trip" : "Start trip", rec ? Ui::PLAIN : Ui::PRIMARY);
    const int trips = TripRecorder::count(), places = Places::count();
    if (TripRecorder::loading()) strcpy(b, "Reading your trips");
    else snprintf(b, sizeof(b), "%d %s, %d %s", trips, trips == 1 ? "trip" : "trips", places, places == 1 ? "place" : "places");
    Apps::setText(s_savedCount, b);
    static uint32_t rev = UINT32_MAX;
    static bool loading = true;
    if (rev != TripRecorder::revision() || loading != TripRecorder::loading()) {
      rev = TripRecorder::revision();
      loading = TripRecorder::loading();
      static TripRecorder::Summary last;
      if (!loading && TripRecorder::list(&last, 1) == 1) {
        TripUi::distance(last.distanceKm, t, sizeof(t));
        snprintf(b, sizeof(b), "Last trip %s", t);
        TripUi::setThumb(s_savedThumb, last.base);
      } else {
        strcpy(b, loading ? "" : "Your trips and places");
        TripUi::setThumb(s_savedThumb, "");
      }
      Apps::setText(s_savedLast, b);
    }
  } else {
    const GpsData d = s_parser->snapshot(s_link->linkUp(GPS_LINK_TIMEOUT_MS));
    static float shown = 0;
    static bool seen = false;
    float h;
    const bool moving = NavUi::heading(h);
    if (moving) { shown = h; seen = true; }
    Ui::setDial(s_miniDial, 0, seen ? shown : 0, moving);
    if (seen) snprintf(b, sizeof(b), "%s %.0f\xc2\xb0", Geo::cardinal(shown), shown); else strcpy(b, "--");
    Apps::setText(s_miniHeading, b);
    const unsigned n = d.fix ? d.satsUsed : d.satsInView();
    snprintf(b, sizeof(b), "%u %s", n, n == 1 ? "satellite" : "satellites");
    Apps::setText(s_miniSats, b);
  }
}

// Optional SD images (Assets): an icon replaces the one of the Connect / Settings tile, a wallpaper is drawn
// over the background colour. Without files nothing changes.
void applyAssets() {
  const char *names[Apps::COUNT];
  for (int i = 0; i < Apps::COUNT; i++) names[i] = app(i).name;
  Assets::begin(s_sd, names, Apps::COUNT);
  for (int i = 0; i < Apps::COUNT; i++) {
    const lv_image_dsc_t *img = Assets::icon(i);
    if (!img || !s_tileIcon[i]) continue;
    lv_obj_set_hidden(s_tileIcon[i], true);
    lv_obj_t *im = lv_image_create(s_tileBtn[i]);
    lv_image_set_src(im, img);
    lv_obj_set_pos(im, 22, 24);
  }
  if (const lv_image_dsc_t *w = Assets::wallpaper()) lv_obj_set_style_bg_image_src(s_home, w, 0);
}

// No SD card at the start: say it once, Home stays usable behind it
lv_obj_t *s_noCard = nullptr;

void showNoCard() {
  s_noCard = Ui::box(s_home, 0, 0, Ui::W, Ui::H, Ui::BG, 0);
  lv_obj_set_clickable(s_noCard, true);
  lv_obj_align(Ui::label(s_noCard, IC_CARD, &nav_icons_120, Ui::AMBER, 0, 0), LV_ALIGN_TOP_MID, 0, 200);
  Ui::centred(s_noCard, "Put in the SD card", &nav_34, Ui::TEXT, 20, 358, 440);
  Ui::centred(s_noCard, "The map and your trips are saved on it. Speed and compass work without it.", &nav_20, Ui::DIM, 40, 416, 400);
  Ui::button(s_noCard, Ui::X, 612, Ui::CW, 72, "Try again", Ui::PRIMARY, [](lv_event_t *) { ESP.restart(); });
  Ui::button(s_noCard, Ui::X, 696, Ui::CW, 72, "Continue without it", Ui::PLAIN, [](lv_event_t *) { lv_obj_delete_async(s_noCard); s_noCard = nullptr; });
}

// Guidance was on when NAV-1 was switched off: go on with it?
void askResume(const String &name) {
  char n[64], q[96];
  UiText::visual(name.c_str(), n, sizeof(n));
  if (Navigator::mode() == Navigator::Mode::Route) strcpy(q, "Keep following the route?");
  else snprintf(q, sizeof(q), "Keep going to %s?", n);
  Ui::ask(s_home, q, "You were on the way when NAV-1 was switched off.", "Continue", Ui::PRIMARY, "No, just the map", [](bool yes) {
    if (!yes) Navigator::stop();
    openApp(Apps::indexOf("Map"));
  });
}

// ---- UI: status bar (system layer, stays above every screen) -----------------------------
//  Left: time, recording. Right: SD card, Bluetooth, hotspot, Wi-Fi (each only while it is on), GPS.
lv_obj_t *s_sbRec = nullptr, *s_sbRecDot = nullptr, *s_sbGpsDot = nullptr;
lv_obj_t *s_sbCard = nullptr, *s_sbBt = nullptr, *s_sbHotspot = nullptr, *s_sbWifi = nullptr;

void buildStatusBar() {
  lv_obj_t *bar = Ui::box(lv_layer_top(), 0, 0, Ui::W, Ui::STATUS_H, Ui::BG, 0);
  s_sbTime = Ui::label(bar, "NAV-1", &nav_18, Ui::TEXT, 22, 12);
  s_sbRecDot = Ui::box(bar, 94, 16, 12, 12, Ui::RED, 6);
  s_sbRec = Ui::label(bar, "", &nav_18, Ui::TEXT, 112, 12);
  lv_obj_set_hidden(s_sbRecDot, true);
  lv_obj_t *r = Ui::group(bar, 210, 0, 250, Ui::STATUS_H);      // right-aligned row; hidden icons take no room
  lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(r, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(r, 8, 0);
  s_sbCard = Ui::label(r, IC_CARD, &nav_icons_20, Ui::TEXT, 0, 0);
  s_sbBt = Ui::label(r, IC_BT, &nav_icons_20, Ui::TEXT, 0, 0);
  s_sbHotspot = Ui::label(r, IC_HOTSPOT, &nav_icons_20, Ui::TEXT, 0, 0);
  s_sbWifi = Ui::label(r, IC_WIFI, &nav_icons_20, Ui::TEXT, 0, 0);
  for (lv_obj_t *i : { s_sbBt, s_sbHotspot, s_sbWifi }) lv_obj_set_hidden(i, true);
  s_sbGpsDot = Ui::box(r, 0, 0, 12, 12, Ui::AMBER, 6);
  s_sbGps = Ui::label(r, "", &nav_18, Ui::TEXT, 0, 0);
}

// Firmware update in progress (Ota): full-screen system overlay above every screen.
lv_obj_t *s_otaOverlay = nullptr, *s_otaBar = nullptr, *s_otaLabel = nullptr;

void updateOtaOverlay() {
  const Ota::State st = Ota::state();
  const bool show = st == Ota::State::Receiving || st == Ota::State::Done;
  if (!show) {
    if (s_otaOverlay) {                                      // update failed / aborted: normal brightness again
      lv_obj_delete(s_otaOverlay);
      s_otaOverlay = s_otaBar = s_otaLabel = nullptr;
      Backlight::forceOff(false);
    }
    return;
  }
  if (!s_otaOverlay) {
    // While flash is written the CPU cache is blocked and the display's refill interrupt with it: the
    // panel shows garbage. Ota shows this message for 1.5 s, then switches
    // the backlight off until the writes are over (Backlight::forceOff).
    s_otaOverlay = Ui::box(lv_layer_top(), 0, 0, Ui::W, Ui::H, Ui::BG, 0);
    lv_obj_set_clickable(s_otaOverlay, true);               // no touch input while installing
    s_otaLabel = Ui::centred(s_otaOverlay, "", &nav_28, Ui::TEXT, 30, 290, 420);
    s_otaBar = lv_bar_create(s_otaOverlay);
    lv_obj_set_size(s_otaBar, 420, 16);
    lv_obj_set_pos(s_otaBar, 30, 440);
    lv_obj_set_style_bg_color(s_otaBar, lv_color_hex(Ui::RAISED), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_otaBar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_otaBar, lv_color_hex(Ui::LIME), LV_PART_INDICATOR);
  }
  Apps::setText(s_otaLabel, st == Ota::State::Done ? "Updated. NAV-1 restarts now." : "Installing the update.\nThe screen goes dark until NAV-1 restarts.");
  lv_bar_set_value(s_otaBar, Ota::progress(), LV_ANIM_OFF);
}

// Short message above every screen, gone after TOAST_MS
constexpr uint32_t TOAST_MS = 4000;
lv_obj_t *s_toast = nullptr, *s_toastText = nullptr, *s_toastDot = nullptr;
uint32_t s_toastMs = 0;

bool mapOpen();

void updateToast() {
  char t[96];
  const Navigator::Event ev = Navigator::takeEvent();
  if (ev != Navigator::Event::None && !mapOpen()) {         // the Map app shows these itself
    const Navigator::Status st = Navigator::status();
    if (ev == Navigator::Event::Arrived) { snprintf(t, sizeof(t), "You made it: %s", st.name); Shell::toast(t, Ui::LIME); }
    else if (ev == Navigator::Event::OffRoute) Shell::toast("You left the route", Ui::AMBER);
    else if (ev == Navigator::Event::BackOnRoute) Shell::toast("Back on the route", Ui::LIME);
  }
  static bool tripBad = false;
  if (TripRecorder::writeProblem() != tripBad) {
    tripBad = !tripBad;
    if (tripBad) Shell::toast("The trip is not being saved. Check the SD card.", Ui::RED);
    else if (TripRecorder::recording()) Shell::toast("The trip is being saved again", Ui::LIME);
  }
  if (s_toast && !lv_obj_is_hidden(s_toast) && millis() - s_toastMs > TOAST_MS) lv_obj_set_hidden(s_toast, true);
}

void showIcon(lv_obj_t *icon, bool on, uint32_t color) {
  if (lv_obj_is_hidden(icon) == on) lv_obj_set_hidden(icon, !on);
  const lv_color_t c = lv_color_hex(color);
  if (on && !lv_color_eq(lv_obj_get_style_text_color(icon, LV_PART_MAIN), c)) lv_obj_set_style_text_color(icon, c, 0);
}

void updateStatusBar() {
  updateOtaOverlay();
  updateToast();
  char buf[40];
  const GpsData d = s_parser->snapshot(s_link->linkUp(GPS_LINK_TIMEOUT_MS));

  struct tm lt;
  if (lv_screen_active() == s_home) strcpy(buf, "NAV-1");    // Home has the big clock
  else if (TimeService::local(lt)) snprintf(buf, sizeof(buf), "%02d:%02d", lt.tm_hour, lt.tm_min);
  else strcpy(buf, "--:--");
  Apps::setText(s_sbTime, buf);

  const bool rec = TripRecorder::recording();
  if (rec) snprintf(buf, sizeof(buf), "REC %u:%02u", (unsigned)(TripRecorder::durationS() / 3600), (unsigned)(TripRecorder::durationS() / 60 % 60));
  else buf[0] = 0;
  Apps::setText(s_sbRec, buf);
  lv_obj_set_hidden(s_sbRecDot, !rec);

  // White = connected / working, grey = on but nobody there yet, amber = needs attention
  const WifiService::State ws = WifiService::state();
  showIcon(s_sbWifi, ws == WifiService::State::Connected || ws == WifiService::State::Connecting, ws == WifiService::State::Connected ? Ui::TEXT : Ui::MUTED);
  showIcon(s_sbHotspot, WifiService::hotspotOn(), WifiService::hotspotClients() ? Ui::TEXT : Ui::MUTED);
  showIcon(s_sbBt, BleService::connectedCount() || BleService::advertising(), BleService::connectedCount() ? Ui::TEXT : Ui::MUTED);
  showIcon(s_sbCard, true, s_sd.logging() ? Ui::TEXT : Ui::AMBER);

  const char *gps = !d.linkUp ? "No GPS" : d.fix ? "GPS" : "Searching";
  if (strcmp(lv_label_get_text(s_sbGps), gps)) {
    lv_label_set_text(s_sbGps, gps);
    lv_obj_set_style_bg_color(s_sbGpsDot, lv_color_hex(!d.linkUp ? Ui::RED : d.fix ? Ui::LIME : Ui::AMBER), 0);
  }
  if (lv_screen_active() == s_home) updateHome();
}

// ---- UI: app host -------------------------------------------------------------------------
const AppImpl *s_activeApp = nullptr;      // the open app

bool mapOpen() { return s_activeApp && !strcmp(s_activeApp->name, "Map"); }

void closeApp() {
  Ui::cancelLater();
  Ui::closeAsk();
  if (s_activeApp) { s_activeApp->destroy(); s_activeApp = nullptr; }
}

void goHome() {
  lv_obj_t *app = lv_screen_active();
  if (app == s_home) return;
  if (Diag::busy()) return;                 // a self-test is using the app screen
  closeApp();
  // Instant. The app screen is deleted after this event has finished: goHome() runs inside
  // the click handler of that screen's own Home button.
  s_navT0 = millis();
  s_navTarget = "Home";
  s_navScreen = s_home;
  updateHome();
  lv_screen_load(s_home);
  lv_obj_delete_async(app);
  if (s_openedApp >= 0 && s_pulseOn) Transitions::pulse(s_tileBtn[s_openedApp], lv_color_hex(Ui::LIME), 350);
}

void showAppScreen(void *user) {
  const int index = (int)(intptr_t)user;
  lv_obj_t *scr = lv_obj_create(nullptr);
  lv_obj_set_scrollable(scr, false);
  lv_obj_set_style_bg_color(scr, lv_color_hex(Ui::BG), 0);  // same colour as the zoom card
  if (!strcmp(app(index).name, "Map")) HomeMap::handOver();
  s_activeApp = app(index).impl;
  lv_obj_t *content = Ui::group(scr, 0, 0, Ui::W, Ui::H);
  s_activeApp->create(content);
  s_activeApp->update();
  lv_obj_add_event_cb(scr, countDraw, LV_EVENT_DRAW_MAIN_BEGIN, &s_drawApp);
  s_openedApp = index;
  s_navScreen = scr;
  lv_screen_load(scr);                                        // instant: the card already fills the screen
}

void openApp(int index) {
  if (index < 0 || lv_screen_active() != s_home || Transitions::zoomRunning()) return;
  Ui::closeAsk();
  s_navT0 = millis();
  s_navTarget = app(index).name;
  s_navScreen = nullptr;                                    // set when the app screen exists
  showPage(app(index).page);                                // benchmark/console may open off-page apps
  lv_area_t from;
  lv_obj_get_coords(s_tileBtn[index], &from);
  Transitions::zoomOpen(s_home, from, lv_color_hex(Ui::BG), 150, showAppScreen, (void *)(intptr_t)index);
}
int s_switchTo = -1;

void doSwitch(void *) {
  const int index = s_switchTo;
  s_switchTo = -1;
  lv_obj_t *old = lv_screen_active();
  if (index < 0) return;
  if (old == s_home) { openApp(index); return; }
  closeApp();
  showAppScreen((void *)(intptr_t)index);
  lv_obj_delete_async(old);
}

// ---- automatic benchmark (console "bench"; runs in the current Wi-Fi/BLE state) ---------------
enum Phase { SETTLE, SWIPE, APP_OPEN, MANUAL };
Phase s_phaseId = MANUAL;
uint32_t s_phaseT0 = 0, s_nextActionMs = 0;
int s_actions = 0;

void enterPhase(Phase p) {
  s_phaseId = p;
  s_phaseT0 = millis();
  s_nextActionMs = millis() + 500;
  s_actions = 0;
  s_phase = PhaseStats();
  LvglPort::takeFrameStats();
}

void runBenchmark() {
  const uint32_t now = millis();
  switch (s_phaseId) {
    case SETTLE:
      if (now - s_phaseT0 > 3000) { Serial.println("[SHELL] benchmark: swipe x10"); enterPhase(SWIPE); }
      break;
    case SWIPE:
      if (now >= s_nextActionMs) {
        if (s_actions == 10) {
          printPhase("swipe");
          Serial.println("[SHELL] benchmark: app open/close x3");
          enterPhase(APP_OPEN);
          break;
        }
        showPage((s_actions + 1) % 2);
        s_actions++;
        s_nextActionMs = now + 900;
      }
      break;
    case APP_OPEN:
      if (now >= s_nextActionMs) {
        if (s_actions == 6) {
          printPhase("app-anim");
          Serial.println("[SHELL] benchmark done");
          enterPhase(MANUAL);
          break;
        }
        if (s_actions % 2 == 0) openApp(0);
        else goHome();
        s_actions++;
        s_nextActionMs = now + 900;
      }
      break;
    case MANUAL:
      break;
  }
}

// ---- periodic report ("report on") + console ---------------------------------------------------
void reportPeriodic() {
  const uint32_t lat = LvglPort::takeTouchLatencyUs();
  if (!Diag::reportsOn()) return;
  if (lat) Serial.printf("[SHELL] touch: press -> first frame %.1f ms\n", lat / 1000.0f);
  static uint32_t last = 0;
  if (millis() - last < 5000) return;
  last = millis();
  Diag::print(Serial, "display");
  Diag::print(Serial, "touch");
  Diag::print(Serial, "mem");
}

void handleLine(const char *cmd) {
  if (Diag::command(cmd, Serial)) return;
  if (strcmp(cmd, "flash") == 0) {
    Serial.printf("[FL] probe start, white now=%.1f%%: open app, Home after 800 ms\n", whitePct());
    s_probe = true; s_probeT0 = millis(); s_probeFrame = 0; LvglPort::setStaleCheck(true);
    openApp(0);
    s_flashBackAt = millis() + 800;
  } else if (strcmp(cmd, "swipe") == 0) {
    Serial.printf("[FL] probe start: page switch to %d\n", 1 - s_page);
    s_probe = true; s_probeT0 = millis(); s_probeFrame = 0; LvglPort::setStaleCheck(true);
    showPage(1 - s_page);
  } else if (strncmp(cmd, "map ", 4) == 0 && strncmp(cmd + 4, "trip ", 5) == 0) {       // map trip <base>: Trips > Show on map
    if (lv_screen_active() != s_home) goHome();        // closing an app forgets what it shows: set it afterwards
    mapAppShowTrip(cmd + 9);
    openApp(Apps::indexOf("Map"));
  } else if (strncmp(cmd, "map place ", 10) == 0) {   // map place <lat> <lon>: as if this point was held on the map
    double lat = 0, lon = 0;
    if (sscanf(cmd + 10, "%lf %lf", &lat, &lon) != 2) { Serial.println("[UI] usage: map place <lat> <lon>"); return; }
    if (lv_screen_active() != s_home) goHome();
    mapAppShowPoint(lat, lon);
    openApp(Apps::indexOf("Map"));
  } else if (strncmp(cmd, "sdnext ", 7) == 0) {     // sdnext <n>: the session number the next boot claims (tests)
    Preferences nvs;
    if (nvs.begin("sdlog", false)) { nvs.putUInt("next", (uint32_t)atoi(cmd + 7)); nvs.end(); }
    Serial.printf("[SD] next session number %d (after a reset)\n", atoi(cmd + 7));
  } else if (strncmp(cmd, "map tune ", 9) == 0) {   // map tune <pixels> <features>: render throttle (measurements)
    int px = -1, fe = -1;
    sscanf(cmd + 9, "%d %d", &px, &fe);
    MapRender::tune(px, fe);
  } else if (strncmp(cmd, "map ", 4) == 0) {
    mapAppCommand(cmd + 4);
  } else if (strcmp(cmd, "map") == 0) {
    const MapRender::Status m = MapRender::status();
    const MapTiles::Stats t = MapTiles::stats();
    Serial.printf("[MAP] %s, last render %u ms (%u tiles, labels %u ms for %u), frames %u, task stack unused %u B, error '%s'; tiles read %u (avg %u ms), dir reads %u, %u KB from the card\n",
                  m.mapOk ? (m.busy ? "rendering" : "idle") : "closed", (unsigned)m.lastMs, (unsigned)m.lastTiles, (unsigned)m.labelMs, (unsigned)m.labels, (unsigned)m.frames,
                  (unsigned)m.stackFree, m.error, (unsigned)t.tiles, t.tiles ? (unsigned)(t.tileMsSum / t.tiles) : 0, (unsigned)t.dirReads,
                  (unsigned)(t.bytesRead >> 10));
    Serial.printf("[MAP] last render: clear %u ms, get + index %u tiles (%u from the card) %u ms, draw %u ms, labels %u ms, %u one-tick sleeps | since open: card read %u ms, inflate %u ms, directories %u ms; tile cache %u KB, %u hits, %u misses\n",
                  (unsigned)m.clearMs, (unsigned)m.lastTiles, (unsigned)m.lastMisses, (unsigned)m.tilesMs,
                  (unsigned)(m.lastMs > m.clearMs + m.tilesMs + m.labelMs ? m.lastMs - m.clearMs - m.tilesMs - m.labelMs : 0), (unsigned)m.labelMs, (unsigned)m.sleeps,
                  (unsigned)(t.readUsSum / 1000), (unsigned)(t.inflateUsSum / 1000), (unsigned)(t.dirUsSum / 1000),
                  (unsigned)m.cacheKB, (unsigned)m.cacheHits, (unsigned)m.cacheMisses);
    if (m.reliefMs || m.contourMs || m.trailMs) Serial.printf("[MAP] outdoor: relief %u ms, contours %u ms, trails %u ms\n", (unsigned)m.reliefMs, (unsigned)m.contourMs, (unsigned)m.trailMs);
  } else if (strcmp(cmd, "races") == 0) {
    Serial.printf("[FL] vsync races since boot: %u (handled)\n", (unsigned)Health::totals().vsyncRaces);
  } else if (strncmp(cmd, "pulse ", 6) == 0) {
    s_pulseOn = cmd[6] == '1';
    Serial.printf("[FL] Back pulse %s\n", s_pulseOn ? "ON" : "OFF");
  } else if (strncmp(cmd, "open ", 5) == 0) {
    const int i = Apps::indexOf(cmd + 5);
    if (i < 0) { Serial.printf("[UI] no app '%s'\n", cmd + 5); return; }
    if (lv_screen_active() != s_home) goHome();
    openApp(i);
    Serial.printf("[UI] opened %s\n", app(i).name);
  } else if (strncmp(cmd, "page ", 5) == 0) {        // "page <App> <n>": open an app on a menu page
    char name[16] = "";
    int page = 0;
    sscanf(cmd + 5, "%15s %d", name, &page);
    void (*setPage)(int) = !strcasecmp(name, "Settings") ? settingsAppSetPage : !strcasecmp(name, "Saved") ? savedAppSetPage
                         : !strcasecmp(name, "Compass") ? compassAppSetPage : !strcasecmp(name, "Connect") ? connectAppSetPage
                         : !strcasecmp(name, "Map") ? mapAppShowPlace : nullptr;       // Map: saved place n
    const int i = Apps::indexOf(name);
    if (!setPage || i < 0) { Serial.printf("[UI] no paged app '%s'\n", name); return; }
    if (lv_screen_active() != s_home) goHome();
    setPage(page);
    openApp(i);
    Serial.printf("[UI] opened %s page %d\n", app(i).name, page);
  } else if (strncmp(cmd, "tap ", 4) == 0) {         // tap <x> <y>: clicks what is there (tests)
    lv_point_t p = {};
    int x = 0, y = 0;
    if (sscanf(cmd + 4, "%d %d", &x, &y) != 2) return;
    p.x = x; p.y = y;
    lv_obj_t *o = lv_indev_search_obj(lv_screen_active(), &p);
    Serial.printf("[UI] tap %d %d: %s\n", x, y, o ? "object" : "nothing");
    if (o) lv_obj_send_event(o, LV_EVENT_CLICKED, nullptr);
  } else if (strncmp(cmd, "homepage ", 9) == 0) {    // homepage <0/1>
    goHome();
    showPage(atoi(cmd + 9));
  } else if (strncmp(cmd, "files ", 6) == 0) {       // Settings > Storage > Files, in a folder
    if (lv_screen_active() != s_home) goHome();
    filesAppSetFolder(cmd + 6);
    settingsAppSetPage(3);
    openApp(Apps::indexOf("Settings"));
    Serial.printf("[UI] opened Files at %s\n", cmd + 6);
  } else if (strcmp(cmd, "home") == 0) {
    goHome();
    Serial.println("[UI] home");
  } else if (strcmp(cmd, "bench") == 0) {
    lv_screen_load(s_home);
    Serial.println("[SHELL] benchmark restarting");
    enterPhase(SETTLE);
  } else if (cmd[0]) {
    Serial.printf("[CONSOLE] unknown command '%s' (try: help)\n", cmd);
  }
}

void handleConsole() {
  static char cmd[128];
  static size_t len = 0;
  while (Serial.available()) {
    const char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c != '\n') { if (len < sizeof(cmd) - 1) cmd[len++] = c; continue; }
    cmd[len] = '\0';
    len = 0;
    handleLine(cmd);
  }
}

// Services that must keep running whenever the loop is busy (also used by Diag while a
// self-test waits).
// Times one part of the non-LVGL loop for Health (the slowest part names a loop stall).
#define TIMED(name, call) do { const uint32_t t_ = micros(); call; Health::notePart(name, micros() - t_); } while (0)

void updateServices() {
  if (millis() - s_lastLogMs >= GPS_LOG_MS && s_sd.logging()) {
    s_lastLogMs = millis();
    char row[256];
    const GpsData d = s_parser->snapshot(s_link->linkUp(GPS_LINK_TIMEOUT_MS));
    s_sd.line(GpsCsv::row(row, sizeof(row), millis(), d, s_link->stats()));
  }
  TIMED("sd", s_sd.update(SD_FLUSH_MS));
  TIMED("settings", Settings::update());
  TIMED("gpscfg", GpsConfig::update());
  TIMED("gpsaid", GpsAssist::update());
  TIMED("wifi", WifiService::update());
  TIMED("time", TimeService::update());
  TIMED("replay", GpsReplay::update());
  TIMED("trip", TripRecorder::update());
  TIMED("places", Places::update());
  TIMED("nav", Navigator::update());
  TIMED("odometer", Odometer::update());
  TIMED("web", WebService::update());
  TIMED("ota", Ota::update());
  TIMED("ble", BleService::update());
  TIMED("backlight", Backlight::update());
}

volatile bool s_loopAlive = true, s_loopExempt = false;   // UI loop watchdog (loopWatch)

void diagPump() {
  s_loopAlive = true;
  s_link->update();
  LvglPort::update();
  updateServices();
}

}  // namespace

// ---- public ---------------------------------------------------------------------------------------

extern uint32_t g_setupStartMs;                    // NAV1.ino: millis() when setup() started

static void heapCheck(const char *where) {
  const bool ok = heap_caps_check_integrity(MALLOC_CAP_INTERNAL, true);
  Serial.printf("[SHELL] heap integrity after %-12s: %s (internal free %u KB)\n", where, ok ? "OK" : "CORRUPT",
                (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >> 10));
}

void Shell::begin(GpsLink &link, GpsParser &parser, bool parserSelfTestOk) {
  s_link = &link;
  s_parser = &parser;
  uint32_t ph[7];                          // boot phase ends (ms), printed before the ready line
  ph[0] = millis();
  printMem("boot");
  heapCheck("boot");

  if (!LvglPort::begin(LVGL_RENDER_MODE)) {
    Serial.println("[SHELL] LvglPort::begin FAILED");
    return;
  }
  Serial.printf("[SHELL] LVGL %d.%d.%d, render %s, GT911 %s\n", lv_version_major(), lv_version_minor(),
                lv_version_patch(), LvglPort::modeName(),
                LvglPort::touchPresent() ? "found at 0x5D" : "NOT FOUND");
  LvglPort::setFrameListener(onFrame);
  heapCheck("lvglport");
  ph[1] = millis();

  lv_theme_default_init(LvglPort::display(), lv_color_hex(0x1E88E5), lv_color_hex(0xFB8C00), true,
                        &lv_font_montserrat_20);
  heapCheck("theme");
  buildHome();
  lv_obj_add_event_cb(s_home, countDraw, LV_EVENT_DRAW_MAIN_BEGIN, &s_drawHome);
  lv_obj_add_event_cb(s_pages[0], countDraw, LV_EVENT_DRAW_MAIN_BEGIN, &s_drawTiles);
  lv_obj_add_event_cb(lv_layer_bottom(), countDraw, LV_EVENT_DRAW_MAIN_BEGIN, &s_drawBottom);
  heapCheck("home");
  buildStatusBar();
  lv_screen_load(s_home);
  lv_display_add_event_cb(LvglPort::display(), onInvalidate, LV_EVENT_INVALIDATE_AREA, nullptr);
  heapCheck("statusbar");
  ph[2] = millis();

  const SdLog::Pins pins = { SD_CS_PIN, SD_MOSI_PIN, SD_SCK_PIN, SD_MISO_PIN };
  uint32_t sdT[4] = { millis(), 0, 0, 0 };    // SD phase: mount, session files, writer task, then images
  const bool sdMounted = s_sd.begin(pins, SD_SPI_HZ);
  sdT[1] = millis();
  const bool sdSession = sdMounted && s_sd.openSession(SD_LOG_DIR);
  sdT[2] = millis();
  if (sdSession) {
    const bool writer = s_sd.startWriter(SD_FLUSH_MS, SD_WRITER_CORE, SD_WRITER_PRIO);   // card I/O off the UI loop
    if (!writer) s_sd.openNow();                                     // session files from NVS's number: create them here
    link.setRawEcho(&s_sd.nmeaSink());
    s_sd.line("# NAV-1 " FW_VERSION " session (" FW_GIT_DESCRIBE ")");
    s_sd.line(GpsCsv::header());
    Serial.printf("[SHELL] SD logging to %s/%s (mount attempts %d, wake-up %s, R1=0x%02X), writer task %s\n", SD_LOG_DIR,
                  s_sd.sessionName(), s_sd.mountAttempts(), s_sd.wakeUpUsed() ? "used" : "no", s_sd.wakeUpR1(),
                  writer ? "ON" : "FAILED (writes in loop)");
  } else {
    Serial.printf("[SHELL] SD NOT logging: mounted=%d attempts=%d wake_up=%s (last CMD0 R1=0x%02X) errors=%u\n", s_sd.mounted(),
                  s_sd.mountAttempts(), s_sd.wakeUpUsed() ? "used" : "no", s_sd.wakeUpR1(), (unsigned)s_sd.writeErrors());
  }
  sdT[3] = millis();
  applyAssets();
  heapCheck("sd");
  ph[3] = millis();
  Serial.printf("[SHELL] SD phase (ms): mount %u, session files %u (number from %s), writer %u, images %u\n", (unsigned)(sdT[1] - sdT[0]),
                (unsigned)(sdT[2] - sdT[1]), s_sd.sessionScanned() ? "a directory pass" : "NVS", (unsigned)(sdT[3] - sdT[2]),
                (unsigned)(ph[3] - sdT[3]));

  Location::begin(link, parser);
  Storage::begin(s_sd);
  Settings::begin();
  Settings::attachSd(s_sd);               // /system/settings.json edited on a PC wins
  GpsAssist::begin(link, s_sd);           // orbits saved on the card -> faster first fix (after GpsConfig is done)
  GpsConfig::begin(link);                 // GPS module profile (checked ~3 s after start, then after module reboots)
  Backlight::begin();                     // brightness + dim-when-idle from Settings
  LvglPort::setTouchGate(Backlight::touchGate);
  TimeService::begin();
  printMem("before-radio");
  WifiService::begin();
  printMem("after-wifi");
  ph[4] = millis();
  BleService::begin(link, parser);
  printMem("after-ble");
  heapCheck("radio");
  ph[5] = millis();
  Diag::begin(link, parser, s_sd, parserSelfTestOk, diagPump);
  GpsReplay::begin(s_sd, link, parser);
  TripRecorder::begin(s_sd);              // resumes a trip interrupted by a reset
  Places::begin(s_sd);                    // saved places (/data/places.json)
  Navigator::begin();                     // resumes the guidance active before a reset
  WebService::begin(s_sd);                // starts serving once Wi-Fi is connected
  Ota::begin();                           // new firmware from an update: verify, else rollback
  ph[6] = millis();
  Serial.printf("[SHELL] boot phases (ms): start-up %u, setup %u, LVGL+touch %u, UI %u, SD %u, Wi-Fi %u, BLE %u, recorders %u\n",
                (unsigned)g_setupStartMs, (unsigned)(ph[0] - g_setupStartMs), (unsigned)(ph[1] - ph[0]), (unsigned)(ph[2] - ph[1]), (unsigned)(ph[3] - ph[2]),
                (unsigned)(ph[4] - ph[3]), (unsigned)(ph[5] - ph[4]), (unsigned)(ph[6] - ph[5]));
  Diag::setBootMs(millis());
  s_sd.bootDone();                        // the SD writer creates this session's files now (UI already up)
  Serial.printf("[SHELL] ready in %u ms: Wi-Fi %s%s, BLE %s '%s'. Serial: help\n", (unsigned)millis(),
                WifiService::stateName(WifiService::state()),
                WifiService::hasSavedNetwork() ? (" -> '" + WifiService::ssid() + "'").c_str() : "",
                BleService::enabled() ? "advertising as" : "off", BleService::name().c_str());
  updateStatusBar();
  if (!sdMounted) showNoCard();
  if (Navigator::resumedName().length()) askResume(Navigator::resumedName());
}

void Shell::home() { goHome(); }

bool Shell::startTrip() {
  if (TripRecorder::recording()) return true;
  String err;
  if (!TripRecorder::start(&err)) {
    toast(err == "no SD card" ? "Put in the SD card to save your trip" : ("The trip did not start: " + err).c_str(), Ui::RED);
    return false;
  }
  if (TripRecorder::waitingForFix()) toast("The route starts when the GPS finds you", Ui::AMBER);
  return true;
}

void Shell::toast(const char *text, uint32_t color) {
  if (!s_toast) {
    s_toast = Ui::box(lv_layer_top(), 12, Ui::STATUS_H + 6, 456, 72, Ui::RAISED, 24);
    lv_obj_set_style_border_width(s_toast, 2, 0);
    lv_obj_set_style_border_color(s_toast, lv_color_hex(Ui::BORDER), 0);
    s_toastDot = Ui::box(s_toast, 20, 26, 16, 16, color, 8);
    s_toastText = Ui::wrapped(s_toast, "", &nav_20, Ui::TEXT, 52, 0, 380);
  }
  lv_obj_set_style_bg_color(s_toastDot, lv_color_hex(color), 0);
  UiText::setName(s_toastText, text);
  lv_obj_align(s_toastText, LV_ALIGN_LEFT_MID, 52, 0);
  lv_obj_set_hidden(s_toast, false);
  s_toastMs = millis();
  Serial.printf("[UI] toast: %s\n", text);
}

void Shell::switchApp(const char *name) {
  const int i = Apps::indexOf(name);
  if (i < 0) return;
  s_switchTo = i;
  lv_async_call(doSwitch, nullptr);
}

// Watchdog of the UI loop: stuck for LOOP_STUCK_S -> restart (a running trip resumes; the core dump says where it was).
// Console commands may take long (sending a file to the PC) and do not count.
constexpr int LOOP_STUCK_S = 20;

static void loopWatch(void *) {
  static int stuck = 0;
  stuck = s_loopAlive || s_loopExempt ? 0 : stuck + 1;
  s_loopAlive = false;
  if (stuck >= LOOP_STUCK_S) { esp_rom_printf("[SHELL] UI loop stuck for %d s: restart\n", LOOP_STUCK_S); abort(); }
}

static void startLoopWatch() {
  esp_timer_handle_t t;
  esp_timer_create_args_t a = {};
  a.callback = loopWatch;
  a.name = "loopwatch";
  if (esp_timer_create(&a, &t) == ESP_OK) esp_timer_start_periodic(t, 1000000);
}

void Shell::update() {
  static bool watching = false;
  if (!watching) { watching = true; startLoopWatch(); }
  s_loopAlive = true;
  const uint32_t t0 = micros();
  LvglPort::update();
  const uint32_t tLvgl = micros();

  static uint32_t lastSb = 0, lastApp = 0;
  if (millis() - lastSb >= 500) { lastSb = millis(); TIMED("status bar", updateStatusBar()); }
  if (s_activeApp && s_activeApp->update && millis() - lastApp >= Apps::UPDATE_MS) {
    lastApp = millis();
    TIMED(s_activeApp->name, s_activeApp->update());
  }
  static uint32_t lastBg = 0;
  if (millis() - lastBg >= 200) {
    lastBg = millis();
    TIMED("home map", HomeMap::update(lv_screen_active() == s_home && s_page == 0 && !s_noCard));
    TIMED("trip pictures", TripUi::update());
  }
  updateServices();
  runBenchmark();
  TIMED("report", reportPeriodic());
  s_loopExempt = true;
  TIMED("console", handleConsole());
  s_loopExempt = false;
  if (s_flashBackAt && millis() >= s_flashBackAt) {
    s_flashBackAt = 0;
    Serial.printf("[FL] +%ums -> Home\n", (unsigned)(millis() - s_probeT0));
    goHome();
  }

  const uint32_t now = micros();
  Health::noteLoop(tLvgl - t0, now - tLvgl);
  Health::tick();
  if (now - t0 > s_phase.loopUsMax) s_phase.loopUsMax = now - t0;
}
