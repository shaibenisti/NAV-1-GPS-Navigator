// =============================================================================
//  App  -  the interface of an app and the list of apps.
// -----------------------------------------------------------------------------
//  The Shell creates the screen and hands the app an empty `content` of the whole screen (480 x 800; the
//  status bar covers the top Ui::STATUS_H pixels). The app draws its own header (Ui::header). Lifecycle:
//    create(content) -> update() every UPDATE_MS while open -> destroy()
//  destroy() runs before the screen is deleted; the app must drop every pointer
//  to its LVGL objects there. Apps read service state and call service
//  functions; they never touch hardware.
// =============================================================================
#pragma once

#include <lvgl.h>

struct AppImpl {
  const char *name;                      // = the registry name
  void (*create)(lv_obj_t *content);
  void (*update)();
  void (*destroy)();
};

namespace Apps {
  constexpr uint32_t UPDATE_MS = 250;

  // App registry (Apps.cpp). `page` = the home page its tile is on.
  constexpr int COUNT = 5;
  struct Entry { const char *name; int page; const AppImpl *impl; };
  const Entry &entry(int i);
  int indexOf(const char *name);         // case-insensitive, -1 = none

  void setText(lv_obj_t *label, const char *text);   // only redraws when the text changed
}

// Apps with pages: the page they open on next (console "page <App> <n>", screenshots, other apps).
void savedAppSetPage(int page);          // 0 Trips, 1 Places
void compassAppSetPage(int page);        // 0 Compass, 1 Satellites
void connectAppSetPage(int page);        // 0 iPhone, 1 Wi-Fi
void settingsAppSetPage(int page);       // 0 Settings, 1 Time zone, 2 Storage, 3 Files, 4 This device, 5 Touch test
void filesAppSetFolder(const char *path);   // Files: the folder it opens next (console "files <folder>", tests)

// Map app: what it shows the next time it opens (without a call: you, on the map).
void mapAppShowTrip(const char *base);   // a finished trip (TripRecorder::Summary::base)
void mapAppShowPlace(int i);             // saved place i
void mapAppShowPoint(double lat, double lon);   // any point, as if it was held on the map
// Map app, console tests: "up" / "north", "zoom <0..7>", "view <lat> <lon>", "pan <dx> <dy>", "speed", "arrow", "map", "finish".
void mapAppCommand(const char *arg);
