#include "TripUi.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <math.h>
#include "../services/Geo.h"
#include "../services/Storage.h"
#include "../services/TimeService.h"
#include "../services/TripRecorder.h"
#include "Ui.h"

namespace {

constexpr int PTS = 40, KEEP = 24, SHOWN = 8;
struct Shape { char base[64]; uint8_t n; uint8_t x[PTS], y[PTS]; uint32_t used; };   // 0..100
Shape *s_shapes = nullptr;                            // PSRAM
uint32_t s_useNo = 0;
struct Thumb { lv_obj_t *obj; char base[64]; };
Thumb s_thumbs[SHOWN] = {};

Shape *find(const char *base) {
  if (!s_shapes || !base[0]) return nullptr;
  for (int i = 0; i < KEEP; i++) if (!strcmp(s_shapes[i].base, base)) { s_shapes[i].used = ++s_useNo; return &s_shapes[i]; }
  return nullptr;
}

Thumb *thumbOf(lv_obj_t *o) {
  for (Thumb &t : s_thumbs) if (t.obj == o) return &t;
  return nullptr;
}

void onDraw(lv_event_t *e) {
  lv_obj_t *o = lv_event_get_target_obj(e);
  const Thumb *t = thumbOf(o);
  const Shape *s = t ? find(t->base) : nullptr;
  if (!s || s->n < 2) return;
  lv_area_t a;
  lv_obj_get_coords(o, &a);
  const float k = (a.x2 - a.x1 - 20) / 100.0f;
  lv_draw_line_dsc_t ln;
  lv_draw_line_dsc_init(&ln);
  ln.color = lv_color_hex(Ui::LIME);
  ln.width = 5;
  ln.round_start = ln.round_end = 1;
  for (int i = 1; i < s->n; i++) {
    ln.p1.x = (lv_value_precise_t)(a.x1 + 10 + s->x[i - 1] * k); ln.p1.y = (lv_value_precise_t)(a.y1 + 10 + s->y[i - 1] * k);
    ln.p2.x = (lv_value_precise_t)(a.x1 + 10 + s->x[i] * k); ln.p2.y = (lv_value_precise_t)(a.y1 + 10 + s->y[i] * k);
    lv_draw_line(lv_event_get_layer(e), &ln);
  }
}

void onDelete(lv_event_t *e) {
  if (Thumb *t = thumbOf(lv_event_get_target_obj(e))) t->obj = nullptr;
}

void store(const char *base, const float *lat, const float *lon, int n) {
  int at = 0;
  for (int i = 1; i < KEEP; i++) if (s_shapes[i].used < s_shapes[at].used) at = i;
  Shape &s = s_shapes[at];
  strlcpy(s.base, base, sizeof(s.base));
  s.used = ++s_useNo;
  s.n = 0;
  if (n < 2) return;
  float la0 = lat[0], la1 = la0, lo0 = lon[0], lo1 = lo0;
  for (int i = 1; i < n; i++) { la0 = fminf(la0, lat[i]); la1 = fmaxf(la1, lat[i]); lo0 = fminf(lo0, lon[i]); lo1 = fmaxf(lo1, lon[i]); }
  const float kx = cosf(la0 * (float)Geo::DEG), w = (lo1 - lo0) * kx, h = la1 - la0, span = fmaxf(fmaxf(w, h), 1e-6f);
  s.n = (uint8_t)min(n, PTS);
  for (int i = 0; i < s.n; i++) {
    const int q = s.n == n ? i : (int)((long)i * (n - 1) / (s.n - 1));
    s.x[i] = (uint8_t)lroundf(50 + ((lon[q] - lo0) * kx - w / 2) / span * 100);
    s.y[i] = (uint8_t)lroundf(50 - ((lat[q] - la0) - h / 2) / span * 100);
  }
}

}  // namespace

lv_obj_t *TripUi::thumb(lv_obj_t *parent, int x, int y, int size, uint32_t bg) {
  lv_obj_t *o = Ui::box(parent, x, y, size, size, bg, 18);
  if (Thumb *t = thumbOf(nullptr)) { t->obj = o; t->base[0] = 0; }
  lv_obj_add_event_cb(o, onDraw, LV_EVENT_DRAW_MAIN_END, nullptr);
  lv_obj_add_event_cb(o, onDelete, LV_EVENT_DELETE, nullptr);
  return o;
}

void TripUi::setThumb(lv_obj_t *o, const char *base) {
  Thumb *t = o ? thumbOf(o) : nullptr;
  if (!t || !strcmp(t->base, base)) return;
  strlcpy(t->base, base, sizeof(t->base));
  lv_obj_invalidate(o);
}

// The three files one after the other, .json last: a trip that could not be deleted completely stays in the list
static String s_delBase;
static int s_delStep = -1;                                   // file being deleted, -1 = nothing to do
static bool s_delFailed = false;

static bool nextDelete() {
  static const char *const EXT[3] = { ".gpx", ".csv", ".json" };
  for (; s_delStep < 3; s_delStep++) {
    const String path = s_delBase + EXT[s_delStep];
    if (!Storage::exists(path.c_str())) continue;
    if (Storage::removeStart(path.c_str())) return true;
    s_delFailed = true;
    break;
  }
  s_delStep = -1;
  return false;
}

bool TripUi::remove(const char *base) {
  if (s_delStep >= 0 || Storage::removing()) return false;
  s_delBase = base;
  s_delStep = 0;
  s_delFailed = false;
  nextDelete();
  return !s_delFailed;
}

bool TripUi::removeFailed() { const bool f = s_delFailed && s_delStep < 0; if (f) s_delFailed = false; return f; }

void TripUi::update() {
  if (s_delStep >= 0 && !Storage::removing()) {
    if (Storage::removeFailed()) { s_delFailed = true; s_delStep = -1; }
    else { s_delStep++; nextDelete(); }
  }
  for (Thumb &t : s_thumbs) {
    if (!t.obj || !t.base[0] || lv_obj_get_screen(t.obj) != lv_screen_active()) continue;   // (the map reads tracks too: not behind it)
    if (find(t.base)) continue;
    if (!s_shapes) s_shapes = (Shape *)heap_caps_calloc(KEEP, sizeof(Shape), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_shapes) return;
    const float *lat, *lon;
    const int n = TripRecorder::trackAsync(t.base, &lat, &lon);
    if (n < 0) return;                                          // being read: next time
    store(t.base, lat, lon, n);
    lv_obj_invalidate(t.obj);
    return;
  }
}

void TripUi::date(const char *title, char *out, size_t n) {
  int d, m, y, hh, mm;
  struct tm now;
  if (sscanf(title, "%d.%d.%d %d:%d", &d, &m, &y, &hh, &mm) != 5 || m < 1 || m > 12) { strlcpy(out, title, n); return; }
  static const char *const DAY[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
  static const char *const MON[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
  struct tm t = {};
  t.tm_year = y - 1900; t.tm_mon = m - 1; t.tm_mday = d; t.tm_hour = 12; t.tm_isdst = -1;
  int ago = -1;
  if (TimeService::local(now)) {
    now.tm_hour = 12; now.tm_min = now.tm_sec = 0; now.tm_isdst = -1;
    ago = (int)lround(difftime(mktime(&now), mktime(&t)) / 86400.0);
  } else mktime(&t);
  if (ago == 0) snprintf(out, n, "Today, %02d:%02d", hh, mm);
  else if (ago == 1) snprintf(out, n, "Yesterday, %02d:%02d", hh, mm);
  else if (ago > 1 && ago < 7) snprintf(out, n, "%s, %02d:%02d", DAY[t.tm_wday], hh, mm);
  else snprintf(out, n, "%d %s %d, %02d:%02d", d, MON[m - 1], y, hh, mm);
}

void TripUi::duration(uint32_t s, char *out, size_t n) {
  if (s < 60) snprintf(out, n, "%lu s", (unsigned long)s);
  else if (s < 3600) snprintf(out, n, "%lu min", (unsigned long)(s / 60));
  else snprintf(out, n, "%lu h %02lu min", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60));
}

void TripUi::distance(float km, char *out, size_t n) {
  if (km < 1) snprintf(out, n, "%.0f m", km * 1000);
  else if (km < 10) snprintf(out, n, "%.2f km", km);
  else snprintf(out, n, km < 100 ? "%.1f km" : "%.0f km", km);
}
