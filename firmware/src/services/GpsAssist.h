// =============================================================================
//  GpsAssist  -  a faster first fix: gives the GPS module back what it knew.
// -----------------------------------------------------------------------------
//  The module has no backup supply: after every power loss it starts from nothing and must
//  download the orbits from the sky again. NAV-1 keeps them on the card (u-blox M8 protocol 18,
//  UBX-13003221, "Preserving information during power-off: database dump"):
//    save     when the module knows the time: UBX-MGA-DBD poll -> /system/gps-orbits.bin
//             (15 s after the fix, every 45 s in its first 3 min, then every 5 min; before the fix every minute)
//    restore  after each module start, once GpsConfig is done: time (if the clock is set),
//             last position, then the saved database
//  AssistNow Autonomous is switched on (CFG-NAVX5, RAM only): the module extends the orbits it
//  received by about three days and the dump contains them. It needs the time to use them.
//  Only with the galileo profile (factory = NAV-1 sends nothing). Never draws. Non-blocking,
//  except single UBX messages (<= ~75 ms); the database is streamed through the UART TX buffer.
//  Satellite sentences (GSV) pause during a save, so that position and time keep coming at 9600 baud.
// =============================================================================
#pragma once

#include <Arduino.h>

class GpsLink;
class SdLog;

namespace GpsAssist {
  void begin(GpsLink &link, SdLog &sd);
  void update();                         // call every loop
  void status(Print &o);                 // console "gps aid"

  // from GpsConfig's UBX handler
  void onAck(uint8_t cls, uint8_t id, bool ok);
  void onMga(uint8_t id, const uint8_t *p, uint16_t len);

  // Console, for measuring: save now; forget everything in the module (as after a power loss) and
  // time the next fix, with or without the saved data. Tests stop the automatic saves until a restart.
  bool saveNow();
  bool test(bool aided);
}
