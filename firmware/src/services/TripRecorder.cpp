#include "TripRecorder.h"

#include <math.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <algorithm>
#include "../SdLog.h"
#include "Location.h"
#include "Settings.h"
#include "TimeService.h"
#include "../../config.h"

namespace {

constexpr float MOVING_KMH = 1.5f;       // below: standing (GPS speed noise)
constexpr double MIN_STEP_M = 3.0;       // new point when moved this far ...
constexpr uint32_t MAX_GAP_S = 10;       // ... or after this long
constexpr uint32_t SAVE_MS = 300000;     // state to NVS (a flash write disturbs the display); the .csv has the rest
constexpr uint32_t REOPEN_MS = 5000;     // the card refused the trip files: next try

SdLog *s_sd = nullptr;
bool s_rec = false;
String s_base, s_name, s_title, s_startUtc;
int s_fGpx = -1, s_fCsv = -1;
bool s_problem = false;                  // the trip files could not be opened / written
uint32_t s_reopenMs = 0;
time_t s_startEpoch = 0;                 // real start time, 0 = the clock was not set yet
uint32_t s_segStartMs = 0, s_offsetS = 0, s_lastTickMs = 0, s_lastSaveMs = 0, s_lastPointS = 0;
uint32_t s_movingS = 0, s_points = 0;
double s_distM = 0, s_lastLat = 0, s_lastLon = 0;
bool s_havePoint = false;
float s_maxKmh = 0, s_curKmh = 0;
bool s_noFix = true;

uint32_t elapsedS() { return s_offsetS + (millis() - s_segStartMs) / 1000; }

double distM(double la1, double lo1, double la2, double lo2) {
  const double R = 6371000.0, k = M_PI / 180.0;
  const double dLa = (la2 - la1) * k, dLo = (lo2 - lo1) * k;
  const double a = sin(dLa / 2) * sin(dLa / 2) + cos(la1 * k) * cos(la2 * k) * sin(dLo / 2) * sin(dLo / 2);
  return 2 * R * atan2(sqrt(a), sqrt(1 - a));
}

String gpsUtc(const GpsData &d) {        // point time from the GPS itself (also right during a replay)
  if (!d.dateValid || !d.timeValid) return "";
  char b[32];
  snprintf(b, sizeof(b), "%04u-%02u-%02uT%02u:%02u:%02uZ", d.year, d.month, d.day, d.hour, d.minute, d.second);
  return b;
}

// ---- a track thinned while it grows: full -> every second point goes and only every 2nd, 4th, ... is taken from then on
struct Thin {
  float *lat = nullptr, *lon = nullptr;
  int n = 0;
  uint32_t step = 1, seen = 0;
  float endLat = 0, endLon = 0;
  bool alloc() {
    if (!lat) {
      lat = (float *)heap_caps_malloc(sizeof(float) * TripRecorder::TRACK_MAX * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      lon = lat ? lat + TripRecorder::TRACK_MAX : nullptr;
    }
    return lat;
  }
  void clear() { n = 0; step = 1; seen = 0; }
  void add(float la, float lo) {
    if (!lat) return;
    endLat = la; endLon = lo;
    if (seen++ % step) return;
    if (n == TripRecorder::TRACK_MAX) {
      for (int i = 0; i < n / 2; i++) { lat[i] = lat[2 * i]; lon[i] = lon[2 * i]; }
      n /= 2;
      step *= 2;
      if ((seen - 1) % step) return;
    }
    lat[n] = la; lon[n++] = lo;
  }
  int copy(float *la, float *lo, int max) const {              // thinned further to `max`; ends at the real end
    if (n < 1 || max < 2) return 0;
    const int k = (n + max - 1) / max;
    int m = 0;
    for (int i = 0; i < n && m < max; i += k) { la[m] = lat[i]; lo[m++] = lon[i]; }
    if (la[m - 1] != endLat || lo[m - 1] != endLon) {
      if (m < max) m++;
      la[m - 1] = endLat; lo[m - 1] = endLon;
    }
    return m;
  }
};
Thin s_live;                             // the running trip
Thin s_trk;                              // the last finished trip asked for (trackAsync)

// ---- background task: resume, tracks, trip list. Runs only while there is work --------------------------------
constexpr int CAP_STEP = 64;
SemaphoreHandle_t s_lock = nullptr;      // the trip list: background task <-> UI loop, web task
TripRecorder::Summary *s_list = nullptr; // PSRAM, newest first
int s_count = 0;
volatile uint32_t s_rev = 1;
volatile bool s_loaded = false, s_resumeRead = false;
volatile bool s_jobScan = false, s_jobTrack = false, s_jobResume = false, s_taskBusy = false;
bool s_scanWhenSaved = false;            // a trip was stopped: list it once its files are written
uint32_t s_rmRuns = 0;
char s_trkBase[64] = "";                 // what s_trk holds / is being read
volatile bool s_trkDone = false;
struct Csv { uint32_t lastT, points, movingS; double distM; float maxKmh; } s_csv = {};   // what the .csv says (resume)

void saveStats() {
  char b[96];
  snprintf(b, sizeof(b), "%lu,%lu,%.1f,%.1f,%lu,%lld", (unsigned long)elapsedS(), (unsigned long)s_movingS, s_distM, s_maxKmh,
           (unsigned long)s_points, (long long)s_startEpoch);
  Settings::setTripStats(b);
}

bool openFiles(bool fresh) {
  s_fGpx = s_sd->auxOpen((s_base + ".gpx").c_str());
  s_fCsv = s_sd->auxOpen((s_base + ".csv").c_str());
  if (s_fGpx < 0 || s_fCsv < 0) {
    s_sd->auxClose(s_fGpx);
    s_sd->auxClose(s_fCsv);
    s_fGpx = s_fCsv = -1;
    return false;
  }
  if (fresh) {
    s_sd->auxLine(s_fGpx, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>");
    s_sd->auxLine(s_fGpx, (String("<gpx version=\"1.1\" creator=\"") + APP_NAME + " " + FW_VERSION +
                           "\" xmlns=\"http://www.topografix.com/GPX/1/1\">").c_str());
    s_sd->auxLine(s_fGpx, (String("<trk><name>") + s_title + "</name><trkseg>").c_str());
    s_sd->auxLine(s_fCsv, "t_s,utc,lat,lon,ele_m,speed_kmh,course_deg,sats,hdop");
  }
  return true;
}

// The card refused a write (full, pulled, error): say so and open the files again until it works
void checkFiles() {
  const bool bad = s_fGpx < 0 || s_fCsv < 0 || s_sd->auxFailed(s_fGpx) || s_sd->auxFailed(s_fCsv);
  if (!bad) { if (s_problem && millis() - s_reopenMs > 2000) { s_problem = false; Serial.println("[TRIP] writing again"); } return; }
  if (s_problem && millis() - s_reopenMs < REOPEN_MS) return;
  if (!s_problem) Serial.printf("[TRIP] cannot write %s\n", s_base.c_str());
  s_problem = true;
  s_reopenMs = millis();
  s_sd->auxClose(s_fGpx);
  s_sd->auxClose(s_fCsv);
  openFiles(false);
}

void addPoint(const GpsData &d, uint32_t t) {
  const String utc = gpsUtc(d);
  // GPX 1.1 wptType element order: ele, time, ..., sat, hdop
  String gpx = "<trkpt lat=\"" + String(d.lat, 7) + "\" lon=\"" + String(d.lng, 7) + "\">";
  if (d.altValid) gpx += "<ele>" + String(d.altM, 1) + "</ele>";
  if (utc.length()) gpx += "<time>" + utc + "</time>";
  gpx += "<sat>" + String(d.satsUsed) + "</sat>";
  if (d.hdopValid && d.hdop < 50) gpx += "<hdop>" + String(d.hdop, 1) + "</hdop>";
  gpx += "</trkpt>";
  s_sd->auxLine(s_fGpx, gpx.c_str());
  char line[200];
  snprintf(line, sizeof(line), "%lu,%s,%.7f,%.7f,%s,%s,%s,%u,%s", (unsigned long)t, utc.c_str(), d.lat, d.lng,
           d.altValid ? String(d.altM, 1).c_str() : "", d.speedValid ? String(d.speedKmh, 1).c_str() : "",
           d.courseValid ? String(d.courseDeg, 0).c_str() : "", (unsigned)d.satsUsed,
           d.hdopValid && d.hdop < 50 ? String(d.hdop, 1).c_str() : "");
  s_sd->auxLine(s_fCsv, line);
  s_live.add((float)d.lat, (float)d.lng);
  s_points++;
  s_lastPointS = t;
}

void tick() {
  const uint32_t t = elapsedS();
  const GpsData d = Location::snapshot();
  const bool fix = Location::quality(d) == Location::Quality::Fix;
  s_noFix = !fix;
  s_curKmh = fix && d.speedValid ? (float)d.speedKmh : 0;
  if (!fix) { s_havePoint = false; return; }
  if (s_curKmh >= MOVING_KMH) s_movingS++;
  if (s_curKmh > s_maxKmh) s_maxKmh = s_curKmh;
  const double step = s_havePoint ? distM(s_lastLat, s_lastLon, d.lat, d.lng) : 0;   // from the last track point
  if (!s_havePoint || step >= MIN_STEP_M || t - s_lastPointS >= MAX_GAP_S) {
    // Distance = the recorded track (same as the GPX). Counting the growing step on every
    // epoch between points added the same metres repeatedly: 1.09 km for a 0.58 km walk (2026-09-29).
    if (s_havePoint && (s_curKmh >= MOVING_KMH || step > 15)) s_distM += step;     // ignore standing-still jitter
    addPoint(d, t);
    s_lastLat = d.lat;
    s_lastLon = d.lng;
  }
  s_havePoint = true;
}

String jsonValue(const String &json, const char *key) {
  const int k = json.indexOf(String('"') + key + '"');
  if (k < 0) return "";
  int v = json.indexOf(':', k) + 1;
  while (v > 0 && (json[v] == ' ' || json[v] == '"')) v++;
  int e = v;
  while (e < (int)json.length() && json[e] != ',' && json[e] != '"' && json[e] != '}') e++;
  return json.substring(v, e);
}

// "2026-10-08_163514" -> "08.10.2026 16:35" (any other name stays as it is)
String titleOf(const String &name) {
  int y, mo, d, h, mi, s;
  if (sscanf(name.c_str(), "%4d-%2d-%2d_%2d%2d%2d", &y, &mo, &d, &h, &mi, &s) != 6) return name;
  char t[64];
  snprintf(t, sizeof(t), "%02d.%02d.%04d %02d:%02d", d, mo, y, h, mi);
  return t;
}

String isoUtc(time_t t) {
  struct tm ut;
  gmtime_r(&t, &ut);
  char u[72];
  snprintf(u, sizeof(u), "%04d-%02d-%02dT%02d:%02d:%02dZ", ut.tm_year + 1900, ut.tm_mon + 1, ut.tm_mday, ut.tm_hour, ut.tm_min, ut.tm_sec);
  return u;
}

// Reads a trip's .csv (t_s,utc,lat,lon,ele_m,speed_kmh,...) piece by piece: any length, 8 KB of memory
bool readCsv(const char *base, Thin &out, Csv *sum) {
  constexpr size_t CHUNK = 8192;
  char path[80];
  snprintf(path, sizeof(path), "%s.csv", base);
  out.clear();
  if (sum) *sum = {};
  char *buf = (char *)heap_caps_malloc(CHUNK + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf || !out.alloc()) { heap_caps_free(buf); return false; }
  uint32_t off = 0, prevT = 0;
  size_t keep = 0;
  double pLat = 0, pLon = 0;
  bool have = false, ok = false;
  for (;;) {
    const int r = s_sd->readAt(path, off, (uint8_t *)buf + keep, CHUNK - keep, nullptr, 2);
    if (r < 0) break;
    ok = true;
    off += r;
    const size_t len = keep + r;
    buf[len] = 0;
    char *p = buf;
    for (char *nl; (nl = (char *)memchr(p, '\n', buf + len - p)); p = nl + 1) {
      *nl = 0;
      const char *f[6] = { p };
      int nf = 1;
      for (char *q = p; *q && nf < 6; q++) if (*q == ',') f[nf++] = q + 1;
      if (nf < 6 || !isdigit((unsigned char)*p)) continue;                    // header, damaged line
      const double la = atof(f[2]), lo = atof(f[3]);
      if ((la == 0 && lo == 0) || fabs(la) > 90 || fabs(lo) > 180) continue;
      out.add((float)la, (float)lo);
      if (!sum) continue;
      const uint32_t t = strtoul(p, nullptr, 10);
      const float v = *f[5] == ',' ? 0 : (float)atof(f[5]);
      const double step = have ? distM(pLat, pLon, la, lo) : 0;
      if (have && t - prevT <= MAX_GAP_S + 1) {                               // the rules of tick()
        if (v >= MOVING_KMH || step > 15) sum->distM += step;
        if (v >= MOVING_KMH) sum->movingS += t - prevT;
      }
      if (v > sum->maxKmh) sum->maxKmh = v;
      sum->points++;
      sum->lastT = prevT = t;
      pLat = la; pLon = lo; have = true;
    }
    keep = buf + len - p;
    if (keep >= CHUNK) keep = 0;                                              // no line is that long
    memmove(buf, p, keep);
    if (r == 0) break;
    vTaskDelay(1);
  }
  s_sd->readerClose(2);
  heap_caps_free(buf);
  return ok;
}

void serveTrack() {
  if (!s_jobTrack) return;
  s_jobTrack = false;
  if (!readCsv(s_trkBase, s_trk, nullptr)) s_trk.clear();
  s_trkDone = true;
}

// The trip list from the card: every folder under /data/trips, one directory pass each; only summaries not known yet are read.
void scanTrips() {
  const uint32_t t0 = millis();
  constexpr int MAX_DIRS = 64;
  auto *dirs = (SdLog::DirEntry *)heap_caps_malloc(sizeof(SdLog::DirEntry) * MAX_DIRS, MALLOC_CAP_SPIRAM);
  TripRecorder::Summary *out = nullptr;
  int n = 0, cap = 0, read = 0;
  bool ok = dirs;
  const int nd = dirs ? s_sd->listDir("/data/trips", dirs, MAX_DIRS) : 0;
  for (int di = 0; di < nd && ok; di++) {
    if (!dirs[di].dir) continue;
    char dir[96];
    snprintf(dir, sizeof(dir), "/data/trips/%s", dirs[di].name);
    int total = 0;
    s_sd->listDir(dir, nullptr, 0, &total);
    if (!total) continue;
    auto *files = (SdLog::DirEntry *)heap_caps_malloc(sizeof(SdLog::DirEntry) * total, MALLOC_CAP_SPIRAM);
    if (!files) { ok = false; break; }
    const int nf = s_sd->listDir(dir, files, total);
    for (int i = 0; i < nf && ok; i++) {
      char *ext = strrchr(files[i].name, '.');
      if (files[i].dir || !ext || strcasecmp(ext, ".json")) continue;
      *ext = 0;
      TripRecorder::Summary s = {};
      if (snprintf(s.base, sizeof(s.base), "%s/%s", dir, files[i].name) >= (int)sizeof(s.base)) continue;
      bool known = false;
      xSemaphoreTake(s_lock, portMAX_DELAY);
      for (int k = 0; k < s_count && !known; k++) if (!strcmp(s_list[k].base, s.base)) { s = s_list[k]; known = true; }
      xSemaphoreGive(s_lock);
      if (!known) {
        String json;
        if (!s_sd->readFile((String(s.base) + ".json").c_str(), json, 600)) continue;
        read++;
        serveTrack();                                                         // someone waits for a track: first
        strlcpy(s.name, files[i].name, sizeof(s.name));
        String title = jsonValue(json, "title");
        if (!title.length() || title == s.name) title = titleOf(s.name);      // also trips resumed by older versions
        strlcpy(s.title, title.c_str(), sizeof(s.title));
        s.durationS = jsonValue(json, "duration_s").toInt();
        s.movingS = jsonValue(json, "moving_s").toInt();
        s.points = jsonValue(json, "points").toInt();
        s.distanceKm = jsonValue(json, "distance_km").toFloat();
        s.maxKmh = jsonValue(json, "max_kmh").toFloat();
        s.avgKmh = jsonValue(json, "avg_kmh").toFloat();
        if (!(read % 8)) vTaskDelay(1);
      }
      if (n == cap) {
        cap += CAP_STEP;
        auto *g = (TripRecorder::Summary *)heap_caps_realloc(out, sizeof(TripRecorder::Summary) * cap, MALLOC_CAP_SPIRAM);
        if (!g) { ok = false; break; }
        out = g;
      }
      out[n++] = s;
    }
    heap_caps_free(files);
  }
  heap_caps_free(dirs);
  if (!ok) { heap_caps_free(out); s_loaded = true; Serial.println("[TRIP] list: out of memory"); return; }   // the old list stays
  std::sort(out, out + n, [](const TripRecorder::Summary &a, const TripRecorder::Summary &b) { return strcmp(a.base, b.base) > 0; });
  xSemaphoreTake(s_lock, portMAX_DELAY);
  std::swap(s_list, out);
  s_count = n;
  xSemaphoreGive(s_lock);
  heap_caps_free(out);
  s_loaded = true;
  s_rev = s_rev + 1;
  Serial.printf("[TRIP] list: %d trips, %d read, %u ms\n", n, read, (unsigned)(millis() - t0));
}

void bgTask(void *) {
  for (;;) {
    if (s_jobResume) { readCsv(s_base.c_str(), s_live, &s_csv); s_jobResume = false; s_resumeRead = true; }
    else if (s_jobTrack) serveTrack();
    else if (s_jobScan) { s_jobScan = false; scanTrips(); }
    else break;
  }
  s_taskBusy = false;                     // a job set right now is picked up by the next update()
  vTaskDelete(nullptr);
}

void runJobs() {
  if (s_taskBusy || !(s_jobScan || s_jobTrack || s_jobResume)) return;
  s_taskBusy = true;
  if (xTaskCreatePinnedToCore(bgTask, "trips", 6144, nullptr, 1, nullptr, 0) != pdPASS) s_taskBusy = false;   // next loop again
}

bool s_resuming = false;

void finishResume() {
  s_resuming = false;
  const uint32_t e = elapsedS();
  if (s_csv.lastT > e) s_offsetS += s_csv.lastT - e;                          // the .csv is newer than the state in NVS
  s_points = max(s_points, s_csv.points);
  s_movingS = max(s_movingS, s_csv.movingS);
  s_distM = max(s_distM, s_csv.distM);
  s_maxKmh = max(s_maxKmh, s_csv.maxKmh);
  s_lastPointS = elapsedS();
  s_lastTickMs = millis();
  saveStats();
  Serial.printf("[TRIP] resumed %s after a reset: %lu s, %.3f km, %lu points\n", s_name.c_str(), (unsigned long)elapsedS(),
                s_distM / 1000, (unsigned long)s_points);
}

}  // namespace

void TripRecorder::begin(SdLog &sd) {
  s_sd = &sd;
  s_lock = xSemaphoreCreateMutex();
  s_live.alloc();
  s_jobScan = sd.mounted();
  s_rmRuns = sd.removeRuns();
  const String base = Settings::tripPath();
  if (!base.length() || !sd.mounted() || !sd.writerRunning()) return;
  s_base = base;
  s_name = base.substring(base.lastIndexOf('/') + 1);
  s_title = titleOf(s_name);
  const bool fresh = sd.fileSize((base + ".gpx").c_str()) <= 0;     // the reset came before anything was written
  if (!openFiles(fresh)) { s_problem = true; s_reopenMs = millis(); }
  else if (!fresh) sd.auxLine(s_fGpx, "</trkseg><trkseg>");          // no straight line across the gap
  unsigned long dur = 0, mov = 0, pts = 0;
  long long epoch = 0;
  float dist = 0, mx = 0;
  sscanf(Settings::tripStats().c_str(), "%lu,%lu,%f,%f,%lu,%lld", &dur, &mov, &dist, &mx, &pts, &epoch);
  s_startEpoch = (time_t)epoch;
  s_startUtc = epoch ? isoUtc(s_startEpoch) : String();
  s_offsetS = dur + millis() / 1000;
  s_movingS = mov;
  s_distM = dist;
  s_maxKmh = mx;
  s_points = pts;
  s_segStartMs = s_lastTickMs = s_lastSaveMs = millis();
  s_havePoint = false;
  s_rec = true;
  s_resuming = true;                                                 // no new points until the old ones are read (< 1 s)
  s_jobResume = true;
}

void TripRecorder::update() {
  if (!s_sd) return;
  if (s_scanWhenSaved && !s_sd->auxPending()) { s_scanWhenSaved = false; s_jobScan = true; }
  if (s_sd->removeRuns() != s_rmRuns) { s_rmRuns = s_sd->removeRuns(); s_jobScan = true; }   // something was deleted
  runJobs();
  if (!s_rec) return;
  if (s_resuming) { if (!s_resumeRead) return; finishResume(); }
  const uint32_t now = millis();
  if (now - s_lastTickMs < 1000) return;
  s_lastTickMs += 1000;
  if (now - s_lastTickMs > 3000) s_lastTickMs = now;
  checkFiles();
  tick();
  if (now - s_lastSaveMs >= SAVE_MS) { s_lastSaveMs = now; saveStats(); }
}

bool TripRecorder::start(String *error) {
  if (s_rec) return true;
  if (!s_sd || !s_sd->mounted() || !s_sd->writerRunning()) { if (error) *error = "no SD card"; return false; }
  struct tm lt, ut;
  String dir;
  if (TimeService::local(lt) && TimeService::utc(ut)) {
    char n[48], t[48], u[48];
    snprintf(n, sizeof(n), "%04d-%02d-%02d_%02d%02d%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec);
    snprintf(t, sizeof(t), "%02d.%02d.%04d %02d:%02d", lt.tm_mday, lt.tm_mon + 1, lt.tm_year + 1900, lt.tm_hour, lt.tm_min);
    snprintf(u, sizeof(u), "%04d-%02d-%02dT%02d:%02d:%02dZ", ut.tm_year + 1900, ut.tm_mon + 1, ut.tm_mday, ut.tm_hour, ut.tm_min, ut.tm_sec);
    dir = "/data/trips/" + String(lt.tm_year + 1900);
    s_name = n;
    s_title = t;
    s_startUtc = u;
    s_startEpoch = time(nullptr);
  } else {
    s_startEpoch = 0;
    dir = "/data/trips/undated";
    for (int i = 1; i < 10000; i++) {
      char n[16];
      snprintf(n, sizeof(n), "TRIP-N%04d", i);
      if (!s_sd->exists((dir + "/" + n + ".gpx").c_str())) { s_name = n; break; }
    }
    s_title = s_name;
    s_startUtc = "";
  }
  const uint32_t t0 = millis();
  if (!s_sd->mkdirs(dir.c_str())) { if (error) *error = "cannot create " + dir; return false; }
  const uint32_t t1 = millis();
  s_base = dir + "/" + s_name;
  if (!openFiles(true)) { if (error) *error = "cannot create the trip files"; return false; }
  const uint32_t t2 = millis();
  s_offsetS = s_movingS = s_points = s_lastPointS = 0;
  s_distM = 0;
  s_maxKmh = s_curKmh = 0;
  s_havePoint = false;
  s_problem = s_resuming = false;
  s_live.clear();
  s_segStartMs = s_lastTickMs = s_lastSaveMs = millis();
  Settings::setTripPath(s_base);
  saveStats();
  s_rec = true;
  Serial.printf("[TRIP] recording %s (start %lu ms: folder %lu, files %lu, settings %lu)\n", s_base.c_str(),
                (unsigned long)(millis() - t0), (unsigned long)(t1 - t0), (unsigned long)(t2 - t1), (unsigned long)(millis() - t2));
  return true;
}

void TripRecorder::stop() {
  if (!s_rec) return;
  s_rec = false;
  s_resuming = s_problem = false;
  s_sd->auxLine(s_fGpx, "</trkseg></trk></gpx>");
  s_sd->auxClose(s_fGpx);
  s_sd->auxClose(s_fCsv);
  s_fGpx = s_fCsv = -1;
  const uint32_t dur = elapsedS();
  // Started before the clock was set (undated/TRIP-Nnnnn)? File it under its real start time.
  struct tm lt, ut;
  if (s_name.startsWith("TRIP-N") && TimeService::valid()) {
    const time_t start = time(nullptr) - dur;
    localtime_r(&start, &lt);
    gmtime_r(&start, &ut);
    char n[48], t[48], u[48];
    snprintf(n, sizeof(n), "%04d-%02d-%02d_%02d%02d%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec);
    snprintf(t, sizeof(t), "%02d.%02d.%04d %02d:%02d", lt.tm_mday, lt.tm_mon + 1, lt.tm_year + 1900, lt.tm_hour, lt.tm_min);
    snprintf(u, sizeof(u), "%04d-%02d-%02dT%02d:%02d:%02dZ", ut.tm_year + 1900, ut.tm_mon + 1, ut.tm_mday, ut.tm_hour, ut.tm_min, ut.tm_sec);
    const String dir = "/data/trips/" + String(lt.tm_year + 1900), base = dir + "/" + n;
    s_sd->auxFlushWait();                                  // closed by the writer task: finish before the rename
    if (s_sd->mkdirs(dir.c_str()) && s_sd->rename((s_base + ".gpx").c_str(), (base + ".gpx").c_str()) &&
        s_sd->rename((s_base + ".csv").c_str(), (base + ".csv").c_str())) {
      Serial.printf("[TRIP] %s filed as %s (clock set during the trip)\n", s_name.c_str(), base.c_str());
      s_base = base;
      s_name = n;
      s_title = t;
      s_startUtc = u;
    }
  }
  const float km = s_distM / 1000.0;
  const float avg = s_movingS >= 30 ? km / (s_movingS / 3600.0f) : 0;          // meaningless below 30 s of movement
  const int f = s_sd->auxOpen((s_base + ".json").c_str());
  if (f >= 0) {
    char b[300];
    snprintf(b, sizeof(b),
             "{\"name\":\"%s\",\"title\":\"%s\",\"start_utc\":\"%s\",\"duration_s\":%lu,\"moving_s\":%lu,\"distance_km\":%.3f,"
             "\"max_kmh\":%.1f,\"avg_kmh\":%.1f,\"points\":%lu,\"firmware\":\"%s %s\"}",
             s_name.c_str(), s_title.c_str(), s_startUtc.c_str(), (unsigned long)dur, (unsigned long)s_movingS, km, s_maxKmh,
             avg, (unsigned long)s_points, APP_NAME, FW_VERSION);
    s_sd->auxLine(f, b);
    s_sd->auxClose(f);
  }
  Settings::setTripPath("");
  s_scanWhenSaved = true;
  Serial.printf("[TRIP] saved %s: %lu s, %.3f km, %lu points\n", s_base.c_str(), (unsigned long)dur, km, (unsigned long)s_points);
}

bool TripRecorder::recording() { return s_rec; }
bool TripRecorder::saving() { return s_sd && (s_sd->auxPending() || s_scanWhenSaved || s_jobScan || s_taskBusy); }
bool TripRecorder::writeProblem() { return s_rec && s_problem; }
bool TripRecorder::waitingForFix() { return s_rec && s_noFix; }
uint32_t TripRecorder::durationS() { return s_rec ? elapsedS() : 0; }
uint32_t TripRecorder::movingS() { return s_movingS; }
float TripRecorder::distanceKm() { return s_distM / 1000.0; }
float TripRecorder::maxKmh() { return s_maxKmh; }
float TripRecorder::currentKmh() { return s_curKmh; }
uint32_t TripRecorder::points() { return s_points; }
String TripRecorder::name() { return s_name; }
String TripRecorder::base() { return s_base; }

int TripRecorder::count() { return s_count; }
bool TripRecorder::loading() { return s_sd && s_sd->mounted() && !s_loaded; }
uint32_t TripRecorder::revision() { return s_rev; }
void TripRecorder::rescan() { s_jobScan = true; }

int TripRecorder::list(Summary *out, int max, int skip) {
  if (!s_lock) return 0;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  const int n = std::max(0, std::min(max, s_count - skip));
  if (n) memcpy(out, s_list + skip, sizeof(Summary) * n);
  xSemaphoreGive(s_lock);
  return n;
}

TripRecorder::Totals TripRecorder::totals() {
  Totals t = {};
  if (!s_lock) return t;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  t.trips = s_count;
  for (int i = 0; i < s_count; i++) {
    const Summary &s = s_list[i];
    t.durationS += s.durationS;
    t.movingS += s.movingS;
    t.distanceKm += s.distanceKm;
    t.longestKm = std::max(t.longestKm, s.distanceKm);
    t.maxKmh = std::max(t.maxKmh, s.maxKmh);
  }
  xSemaphoreGive(s_lock);
  return t;
}

int TripRecorder::liveTrack(float *lat, float *lon) { return s_rec && !s_resuming ? s_live.copy(lat, lon, TRACK_MAX) : 0; }

int TripRecorder::trackAsync(const char *base, const float **lat, const float **lon) {
  if (!s_sd || !s_sd->mounted() || !base || strlen(base) >= sizeof(s_trkBase)) return 0;
  if (strcmp(s_trkBase, base)) {
    if (s_trkBase[0] && !s_trkDone) return -1;                       // another one is still being read
    s_trkDone = false;
    strlcpy(s_trkBase, base, sizeof(s_trkBase));
    s_jobTrack = true;
    runJobs();
  }
  if (!s_trkDone) return -1;
  if (s_trk.n < 1) { s_trkBase[0] = 0; return 0; }                    // nothing there; the next call looks again
  if (s_trk.lat[s_trk.n - 1] != s_trk.endLat || s_trk.lon[s_trk.n - 1] != s_trk.endLon) {   // the real end of the trip
    if (s_trk.n < TRACK_MAX) s_trk.n++;
    s_trk.lat[s_trk.n - 1] = s_trk.endLat;
    s_trk.lon[s_trk.n - 1] = s_trk.endLon;
  }
  *lat = s_trk.lat;
  *lon = s_trk.lon;
  return s_trk.n;
}

int TripRecorder::track(const String &base, float *lat, float *lon, int maxPts) {
  if (s_rec && base == s_base) return s_resuming ? 0 : s_live.copy(lat, lon, maxPts);
  const float *la, *lo;
  int n;
  for (int i = 0; (n = trackAsync(base.c_str(), &la, &lo)) < 0 && i < 3000; i++) { runJobs(); delay(10); }
  return n > 0 ? s_trk.copy(lat, lon, maxPts) : 0;
}
