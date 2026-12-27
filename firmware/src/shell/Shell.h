// =============================================================================
//  Shell  -  the NAV-1 system shell.
// -----------------------------------------------------------------------------
//  Owns the UI loop: Home (two pages), status bar, messages, app host
//  (apps/App.h: create/update/destroy), the service ticks (SD logging, Wi-Fi,
//  BLE, time) and the serial console (diag/Diag.h + UI commands).
//  Developer probes: "bench", "flash", "swipe", "pulse".
// =============================================================================
#pragma once

#include <stdint.h>
#include "../GpsLink.h"
#include "../GpsParser.h"

namespace Shell {
  void begin(GpsLink &link, GpsParser &parser, bool parserSelfTestOk);
  void update();
  void home();                                           // leave the open app
  void switchApp(const char *name);                      // open another app (no tile animation)
  void toast(const char *text, uint32_t color);          // short message below the status bar; color = its dot
  bool startTrip();                                      // starts recording, or says why not; true = recording
}
