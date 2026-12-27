// =============================================================================
//  HomeMap  -  the small map on the first Home page: a still picture around the last position, rendered by
//  MapRender in the background and kept (PSRAM). Renewed after moving a good distance. The renderer is
//  started only for the picture, so Home costs nothing afterwards.
// =============================================================================
#pragma once

#include <lvgl.h>

namespace HomeMap {
  constexpr int W = 448, H = 340, RADIUS = 28;

  void create(lv_obj_t *card);       // builds the picture and the position marker into the card (W x H)
  void update(bool visible);         // a few times a second; `visible`: Home is on the screen with this page
  void handOver();                   // the Map app opens: it goes on with the running renderer
}
