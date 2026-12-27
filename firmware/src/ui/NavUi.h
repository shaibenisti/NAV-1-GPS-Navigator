// =============================================================================
//  NavUi  -  pieces the navigation screens share (Map, Compass, Saved).
//    heading()      direction of travel from the GPS course, with the Compass app's hysteresis
//    relative()     where the arrow points: towards the guide point, relative to the direction of
//                   travel while moving, north up while standing still
//    formatEta()    "12 min", "1 h 05"
//    where()        "430 m, north-east" from the last known position
//    keyboard()     a full-screen text dialog (name of a place, Wi-Fi password), Latin or Hebrew
// =============================================================================
#pragma once

#include <lvgl.h>
#include <stdint.h>
#include <stddef.h>

namespace NavUi {
  bool heading(float &deg);              // true = moving (deg valid)
  // Arrow angle for a bearing (true north): returns true when relative to the direction of travel
  bool relative(float bearingDeg, float &angleDeg);
  void formatEta(uint32_t s, char *out, size_t n);

  // The position to measure from: GPS, else the last one known (false = none at all)
  bool here(double &lat, double &lon);
  const char *directionWord(float bearingDeg);                 // "north-east"
  void where(double lat, double lon, char *out, size_t n);     // "" without any position

  // Text dialog over the whole screen: header with a back button (= cancel), one line of text, a button, and a
  // Latin / Hebrew keyboard. TEXT_NAME offers three quick names. maxBytes: UTF-8 bytes (a Hebrew letter is 2).
  // done(text) is called with the text on OK, nullptr on cancel; the dialog closes itself.
  enum TextKind : uint8_t { TEXT_NAME, TEXT_PASSWORD };
  void keyboard(lv_obj_t *anyChild, const char *title, const char *initial, int maxBytes, void (*done)(const char *text), TextKind kind = TEXT_NAME);
  bool keyboardOpen();
  void keyboardClose();                  // app destroy(): drop it without a callback
}
