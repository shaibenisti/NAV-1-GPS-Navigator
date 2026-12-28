#include "HomeMap.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <math.h>
#include "../services/Geo.h"
#include "../services/Location.h"
#include "../services/MapRender.h"
#include "../services/Settings.h"
#include "../services/Storage.h"
#include "../apps/App.h"
#include "../ui/NavUi.h"
#include "../ui/Ui.h"

namespace {

constexpr float ZOOM = 15.5f;
constexpr uint32_t FIRST_MS = 3000, AGAIN_MS = 60000, GIVE_UP_MS = 30000;
constexpr double MOVED_M = 70;

lv_obj_t *s_img = nullptr, *s_marker = nullptr, *s_text = nullptr;
uint16_t *s_pic = nullptr;
lv_image_dsc_t s_dsc;
MapRender::Req s_shown;
bool s_have = false, s_running = false, s_failed = false;
uint32_t s_t0 = 0;

// The middle of the rendered picture, with the card's round corners (the card itself does not clip)
void copy(const uint16_t *src) {
  const int x0 = (MapRender::W - HomeMap::W) / 2, y0 = (MapRender::H - HomeMap::H) / 2, r = HomeMap::RADIUS;
  const uint16_t bg = lv_color_to_u16(lv_color_hex(Ui::BG));
  for (int y = 0; y < HomeMap::H; y++) {
    uint16_t *d = s_pic + y * HomeMap::W;
    memcpy(d, src + (y + y0) * MapRender::W + x0, HomeMap::W * 2);
    const int dy = y < r ? r - y : y >= HomeMap::H - r ? y - (HomeMap::H - r - 1) : 0;
    if (!dy) continue;
    const int cut = r - (int)sqrtf((float)(r * r - dy * dy));
    for (int x = 0; x < cut; x++) d[x] = d[HomeMap::W - 1 - x] = bg;
  }
}

void stop() {
  if (!s_running) return;
  s_running = false;
  MapRender::end();
}

}  // namespace

void HomeMap::create(lv_obj_t *card) {
  s_text = Ui::centred(card, "Your map", &nav_20, Ui::DIM, 40, 130, W - 80);
  s_img = lv_image_create(card);
  lv_obj_set_pos(s_img, 0, 0);
  lv_obj_set_clickable(s_img, false);
  lv_obj_set_hidden(s_img, true);
  s_marker = Ui::position(card);
  lv_obj_set_hidden(s_marker, true);
}

void HomeMap::update(bool visible) {
  double lat, lon;
  const bool pos = NavUi::here(lat, lon);
  if (s_running) {
    const uint16_t *frame = nullptr;
    MapRender::Req rq;
    if (MapRender::poll(&frame, &rq)) {
      if (!s_pic) s_pic = (uint16_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (s_pic) {
        copy(frame);
        s_dsc = {};
        s_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        s_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        s_dsc.header.w = W;
        s_dsc.header.h = H;
        s_dsc.header.stride = W * 2;
        s_dsc.data_size = W * H * 2;
        s_dsc.data = (const uint8_t *)s_pic;
        lv_image_set_src(s_img, &s_dsc);
        lv_obj_set_hidden(s_img, false);
        lv_obj_set_hidden(s_text, true);
        lv_obj_invalidate(s_img);
        s_shown = rq;
        s_have = true;
      }
      stop();
      s_t0 = millis();
    } else if (MapRender::status().error[0] || millis() - s_t0 > GIVE_UP_MS) {
      s_failed = true;                                      // no map file: the card stays plain
      stop();
      s_t0 = millis();
    }
  }
  if (!visible) return;
  if (!s_have) Apps::setText(s_text, s_failed ? "The map is not on the SD card" : pos ? "Loading the map" : "The map opens where you are,\nas soon as the GPS finds you");
  if (s_have && pos) {
    int x, y;
    MapRender::pixelOf(s_shown, lon, lat, x, y);
    x = constrain(x - (MapRender::W - W) / 2, 40, W - 40) - 30;
    y = constrain(y - (MapRender::H - H) / 2, 40, H - 40) - 30;
    if (lv_obj_get_style_x(s_marker, LV_PART_MAIN) != x || lv_obj_get_style_y(s_marker, LV_PART_MAIN) != y) lv_obj_set_pos(s_marker, x, y);
    static float last = 0;
    float h;
    if (NavUi::heading(h)) last = h;
    const bool fix = Location::quality(Location::snapshot()) == Location::Quality::Fix;
    Ui::setArrow(s_marker, last, fix ? Ui::POSITION : Ui::MUTED);
  }
  lv_obj_set_hidden(s_marker, !(s_have && pos));
  if (s_running || s_failed || !pos || !Storage::cardPresent() || MapRender::running()) return;
  const bool due = !s_have ? millis() > FIRST_MS + s_t0 : millis() - s_t0 > AGAIN_MS && Geo::distanceM(lat, lon, s_shown.lat, s_shown.lon) > MOVED_M;
  if (!due) return;
  s_t0 = millis();
  MapRender::setOutdoor(Settings::mapOutdoor());
  if (!MapRender::begin("/maps/israel.pmtiles")) { s_failed = true; return; }
  s_running = true;
  MapRender::Req r;
  r.lat = lat; r.lon = lon; r.zoom = ZOOM;
  MapRender::request(r);
}

void HomeMap::handOver() { s_running = false; }
