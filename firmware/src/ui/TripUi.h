// =============================================================================
//  TripUi  -  how a finished trip is shown: small drawing of its route, date and duration in words.
//  The routes are read from the card one after the other in the background and kept (PSRAM).
// =============================================================================
#pragma once

#include <lvgl.h>
#include <stddef.h>
#include <stdint.h>

namespace TripUi {
  lv_obj_t *thumb(lv_obj_t *parent, int x, int y, int size, uint32_t bg);
  void setThumb(lv_obj_t *thumb, const char *base);            // TripRecorder base path, "" = empty
  void update();                                               // Shell, a few times a second: reads the next missing route
  bool remove(const char *base);                               // deletes the trip's files in the background; the list follows by itself
  bool removeFailed();                                         // true once after a delete that did not work
  // "28.09.2026 21:45" -> "Today, 21:45", "Yesterday, ..", "Friday, ..", "28 Sep 2026, .."; other titles unchanged
  void date(const char *title, char *out, size_t n);
  void duration(uint32_t s, char *out, size_t n);              // "45 s", "22 min", "1 h 05 min"
  void distance(float km, char *out, size_t n);                // "860 m", "1.86 km", "24.2 km"
}
