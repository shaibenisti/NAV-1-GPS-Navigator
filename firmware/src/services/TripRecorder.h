// =============================================================================
//  TripRecorder  -  records trips to the SD card.
// -----------------------------------------------------------------------------
//  One trip = /data/trips/<YYYY>/<YYYY-MM-DD_HHMMSS>.{gpx,csv,json}
//  (clock not set yet: /data/trips/undated/TRIP-Nnnnn.*)
//    .gpx   standard GPX 1.1 track, one <trkpt> per recorded point (closed on stop)
//    .csv   t_s,utc,lat,lon,ele_m,speed_kmh,course_deg,sats,hdop
//    .json  summary written on stop (the Trips list reads it)
//  Points: only with a GPS fix; a new point when moved >= 3 m or every 10 s.
//  A recording survives a reset: resumed from NVS (saved every 5 min), brought up to date from its own .csv.
//  Writes go through the SdLog writer task. Never draws.
//  Finished trips: their summaries are kept in PSRAM (read once after the start by a background task, then only what
//  changed), so lists open without touching the card, whatever their number. Tracks are read in the background too.
// =============================================================================
#pragma once

#include <Arduino.h>

class SdLog;

namespace TripRecorder {

  struct Summary {                       // one finished trip (from its .json)
    char name[32];                       // file base name, e.g. 2026-09-28_214500
    char title[32];                      // "28.09.2026 21:45" (local time) or the name
    char base[64];                       // path without extension, e.g. /data/trips/2026/2026-09-28_214500
    uint32_t durationS, movingS, points;
    float distanceKm, maxKmh, avgKmh;
  };

  void begin(SdLog &sd);                 // resumes a trip interrupted by a reset
  void update();                         // call every loop; samples once per second

  bool start(String *error = nullptr);
  void stop();
  bool recording();
  bool saving();                         // files of the last trip still being written (summary not yet on the card)
  bool waitingForFix();                  // recording, but no fix yet / fix lost

  uint32_t durationS();
  uint32_t movingS();
  float distanceKm();
  float maxKmh();
  float currentKmh();
  uint32_t points();
  String name();
  String base();                         // the running / last trip: its path without extension

  bool writeProblem();                   // recording, but the card does not take the data (retried every few seconds)

  struct Totals { int trips; uint32_t durationS, movingS; float distanceKm, longestKm, maxKmh; };
  int count();                           // finished trips known so far
  bool loading();                        // the list is still being read from the card
  uint32_t revision();                   // changes with every change of the list
  int list(Summary *out, int max, int skip = 0);   // newest first; any task
  Totals totals();
  void rescan();                         // look at the card again (background)

  constexpr int TRACK_MAX = 600;         // points of a track, evenly thinned; the last point is always the real end
  // The running trip's track (from RAM, at most TRACK_MAX points).
  int liveTrack(float *lat, float *lon);
  // A finished trip's track, read in the background: -1 = being read (call again), 0 = none, else the number of
  // points; the arrays stay valid until another track is asked for. UI loop only.
  int trackAsync(const char *base, const float **lat, const float **lon);
  // The same, waiting for the card (blocks up to seconds for a very long trip).
  int track(const String &base, float *lat, float *lon, int max);
}
