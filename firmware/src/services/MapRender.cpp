#include "MapRender.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/idf_additions.h>
#include <math.h>
#include <new>
#include <stdlib.h>
#include <string.h>
#include "MapFont.h"
#include "MapTiles.h"
#include "../RgbPanel.h"

namespace {

using MapRender::W;
using MapRender::H;

constexpr uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) { return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)); }

// Dark theme: quiet greys, so the trip (lime), the way to go (blue) and the pins stand out
constexpr uint16_t C_BG = rgb(18, 24, 30), C_LAND = rgb(18, 24, 30), C_PARK = rgb(24, 48, 36), C_FOREST = rgb(22, 52, 36),
                   C_FARM = rgb(22, 34, 34), C_IND = rgb(22, 29, 36), C_WATER = rgb(24, 58, 88), C_BUILD = rgb(27, 35, 43),
                   C_CASE = rgb(14, 18, 23);

enum Road : uint8_t { R_OTHER, R_PATH, R_MINOR, R_MEDIUM, R_MAJOR, R_HIGHWAY, R_RAIL, R_COUNT };
constexpr uint16_t ROAD_COL[R_COUNT] = { rgb(48, 59, 70), rgb(44, 58, 62), rgb(56, 68, 80), rgb(74, 89, 104),
                                         rgb(96, 113, 130), rgb(120, 138, 156), rgb(48, 56, 66) };
constexpr float ROAD_W[R_COUNT] = { 1.9f, 1.4f, 3.0f, 4.3f, 6.0f, 7.7f, 1.3f };
constexpr uint8_t ROAD_ORDER[R_COUNT] = { R_OTHER, R_RAIL, R_PATH, R_MINOR, R_MEDIUM, R_MAJOR, R_HIGHWAY };

enum Land : uint8_t { L_NONE, L_PARK, L_FOREST, L_FARM, L_IND };
constexpr uint16_t LAND_COL[] = { 0, C_PARK, C_FOREST, C_FARM, C_IND };

constexpr int MAX_TILES = 32;
constexpr int MAX_PTS = 24000;             // points of one feature
constexpr int MAX_RINGS = 2048;
constexpr int MAX_EDGES = 16000;
constexpr int MAX_TMP = 30000;             // features / values of one layer
constexpr int TZ_MAX = 15;                 // the file's maximum zoom
constexpr float ZMIN = 10.0f, ZMAX = 17.5f;
inline int tzFor(float zoom) { return zoom >= TZ_MAX ? TZ_MAX : (int)floorf(zoom); }   // tile zoom for a view zoom
bool s_wantBuildings = true;               // below zoom 15 buildings are not drawn (nor indexed)

struct Feat { uint32_t geom, glen, tagOff; uint16_t tagLen; uint8_t type, kind; };
struct LayerIdx {
  Feat *f = nullptr;
  uint32_t n = 0;
  uint32_t *vals = nullptr;                 // (offset, length) of every value message: names are looked up when labels are drawn
  uint32_t nVals = 0;
  int keyHe = -1, keyName = -1, keyEn = -1;
};
struct Tile {
  MapTiles::Buf buf;
  int tx = 0, ty = 0;
  uint32_t extent = 4096;
  LayerIdx earth, landuse, landcover, water, buildings, roads, places, contours, trails, spots;   // the last three: outdoor map only
  uint32_t relief = 0;                      // hill shading: offset of reliefN x reliefN bytes in buf, 128 = flat (0 = none)
  int reliefN = 0;
};
struct Edge { float y0, y1, x, k; };

// ---- state ------------------------------------------------------------------------------------------
uint16_t *s_img[2] = {};
int s_back = 0, s_readyIdx = -1;
MapRender::Req s_readyReq;
MapRender::Req s_want;
volatile bool s_haveWant = false, s_busy = false, s_run = false, s_taskDone = true, s_mapOk = false;
const char *s_err = "";
uint32_t s_lastMisses = 0;
uint32_t s_lastMs = 0, s_lastTiles = 0, s_frames = 0, s_seq = 0, s_labelMs = 0, s_labels = 0, s_tilesMs = 0, s_clearMs = 0;
portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
TaskHandle_t s_task = nullptr;
char s_path[48] = "";

// Tile cache (PSRAM): tiles stay read, inflated and indexed between frames - a pan or a zoom step at the same tile
// zoom (15 .. 17.5 all use zoom-15 tiles) draws without touching the card. Least recently used tiles go first
// once the cache holds more than CACHE_BYTES; the tiles of the frame being drawn are never evicted.
constexpr int CACHE_N = 48;
constexpr size_t CACHE_BYTES = 1536u * 1024, PSRAM_KEEP = 768u * 1024;
struct Slot { Tile t; int z = -1; uint32_t used = 0; size_t bytes = 0; bool valid = false, empty = false, inUse = false; };
Slot *s_cache = nullptr;
uint32_t s_clock = 0, s_hits = 0, s_misses = 0;
Tile *s_use[MAX_TILES] = {};                // the tiles of the frame being drawn
float *s_sx = nullptr, *s_sy = nullptr;
int *s_ring = nullptr;
Edge *s_edges = nullptr;
int *s_act = nullptr;
float *s_xs = nullptr;
uint32_t *s_tmpFeat = nullptr, *s_tmpVal = nullptr;   // (offset, length) pairs
constexpr int MAX_TRACK = 600;
float *s_trkLat = nullptr, *s_trkLon = nullptr;       // PSRAM (begin)
int s_trkN = 0;
float *s_trkCopy = nullptr;
float *s_rtLat = nullptr, *s_rtLon = nullptr, *s_rtCopy = nullptr;   // route being followed (same layout)
int s_rtN = 0;
MapRender::Pin *s_pins = nullptr, *s_pinCopy = nullptr; // PSRAM (begin)
int s_pinN = 0;

// Feature loops (indexing, decoding off-screen geometry) read lots of PSRAM without drawing: sleep a tick every s_featN.
int s_ticks = 0, s_featN = 768;
uint32_t s_sleeps = 0;                     // one-tick sleeps in the last render (throttle + featTick)
bool s_yield = true;
// The screen's strip refill (~0.2 ms, every 0.4 ms) reads PSRAM too: let it have the bus alone.
inline void yieldBus() { if (s_yield) while (RgbPanel::refilling()) {} }
inline void featTick() { yieldBus(); if (s_featN && ++s_ticks >= s_featN) { s_ticks = 0; s_sleeps++; vTaskDelay(1); } }

void *ps(size_t n) { return heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
// Big scratch arrays are not zeroed: a 1 MB memset of PSRAM in one go delays the screen refill
void *psRaw(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }

inline bool aborted() { return s_haveWant || !s_run; }   // superseded by a newer request, or the app closes

// ---- protobuf bits ---------------------------------------------------------------------------------
inline uint64_t rdVar(const uint8_t *b, size_t &i, size_t end) {
  uint64_t r = 0;
  int s = 0;
  while (i < end) {
    const uint8_t c = b[i++];
    r |= (uint64_t)(c & 0x7F) << s;
    if (c < 0x80) break;
    s += 7;
  }
  return r;
}
inline int32_t zz(uint32_t n) { return (int32_t)(n >> 1) ^ -(int32_t)(n & 1); }

bool skipField(const uint8_t *b, size_t &i, size_t end, int wire) {
  switch (wire) {
    case 0: rdVar(b, i, end); return true;
    case 1: i += 8; return i <= end;
    case 2: { const size_t l = rdVar(b, i, end); i += l; return i <= end; }
    case 5: i += 4; return i <= end;
  }
  return false;
}

// ---- outdoor map -----------------------------------------------------------------------------------
constexpr const char *OUTDOOR_FILE = "/maps/outdoor.pmtiles";
volatile bool s_outWant = false, s_outErr = false;
bool s_outdoor = false;                    // the overlay file is open (render task)
uint32_t s_reliefMs = 0, s_contourMs = 0, s_trailMs = 0;
constexpr uint16_t C_CONTOUR = rgb(86, 75, 56), C_CONTOUR_IDX = rgb(140, 114, 74), C_CONTOUR_LBL = rgb(240, 208, 150), C_STREAM = rgb(47, 110, 165),
                   C_TRACK = rgb(100, 104, 98), C_MARK = rgb(240, 244, 247);
enum Spot : uint8_t { S_NONE, S_SPRING, S_VIEW, S_CAVE, S_RUINS, S_PEAK, S_FALL, S_TAP, S_CAMP, S_COUNT };
constexpr uint16_t SPOT_COL[S_COUNT] = { 0, rgb(77, 163, 255), rgb(255, 184, 77), rgb(190, 170, 150), rgb(200, 170, 130), rgb(230, 230, 230),
                                         rgb(77, 163, 255), rgb(77, 163, 255), rgb(184, 243, 74) };
// trail markings: white - colour - white, as painted on the rocks
constexpr uint16_t TRAIL_COL[] = { 0, rgb(229, 72, 61), rgb(58, 120, 235), rgb(47, 168, 79), rgb(28, 34, 40), rgb(255, 150, 50), rgb(160, 90, 220), rgb(240, 210, 60) };

bool strEq(const uint8_t *s, size_t n, const char *lit) { return strlen(lit) == n && memcmp(s, lit, n) == 0; }

// ---- kind tables -----------------------------------------------------------------------------------
uint8_t roadKind(const uint8_t *s, size_t n) {
  if (strEq(s, n, "highway")) return R_HIGHWAY;
  if (strEq(s, n, "major_road")) return R_MAJOR;
  if (strEq(s, n, "medium_road")) return R_MEDIUM;
  if (strEq(s, n, "minor_road")) return R_MINOR;
  if (strEq(s, n, "path")) return R_PATH;
  if (strEq(s, n, "rail")) return R_RAIL;
  return R_OTHER;
}
uint8_t landKind(const uint8_t *s, size_t n) {
  static const char *const park[] = { "park", "garden", "grass", "meadow", "nature_reserve", "cemetery", "pitch", "playground",
                                      "golf_course", "recreation_ground", "village_green", "allotments", "zoo", "grassland", "scrub" };
  for (const char *p : park) if (strEq(s, n, p)) return L_PARK;
  if (strEq(s, n, "forest") || strEq(s, n, "wood")) return L_FOREST;
  if (strEq(s, n, "farmland") || strEq(s, n, "farmyard") || strEq(s, n, "orchard")) return L_FARM;
  if (strEq(s, n, "industrial") || strEq(s, n, "commercial") || strEq(s, n, "military") || strEq(s, n, "quarry")) return L_IND;
  return L_NONE;
}
uint8_t waterKind(const uint8_t *s, size_t n) { return strEq(s, n, "swimming_pool") ? 1 : 0; }
uint8_t placeKind(const uint8_t *s, size_t n) {
  if (strEq(s, n, "locality")) return 1;
  if (strEq(s, n, "neighbourhood") || strEq(s, n, "suburb") || strEq(s, n, "quarter")) return 2;
  return 0;
}

uint8_t contourKind(const uint8_t *s, size_t n) { return strEq(s, n, "index") ? 2 : 1; }
uint8_t oneOf(const uint8_t *s, size_t n, const char *const *names, int count) {     // 1 .. count, 0 = none of them
  for (int i = 0; i < count; i++) if (strEq(s, n, names[i])) return (uint8_t)(i + 1);
  return 0;
}
uint8_t trailKind(const uint8_t *s, size_t n) {
  static const char *const names[] = { "red", "blue", "green", "black", "orange", "purple", "yellow" };
  return oneOf(s, n, names, 7);
}
uint8_t spotKind(const uint8_t *s, size_t n) {
  static const char *const names[] = { "spring", "view", "cave", "ruins", "peak", "fall", "tap", "camp" };
  return oneOf(s, n, names, 8);
}

// ---- tile indexing ---------------------------------------------------------------------------------
// One layer message -> Feat array; `kindFn` turns the feature's "kind" string into Feat::kind.
void indexLayer(const uint8_t *b, size_t start, size_t end, LayerIdx &out, uint8_t (*kindFn)(const uint8_t *, size_t), bool names = false) {
  size_t i = start;
  int nKeys = 0, kindKey = -1, heKey = -1, nameKey = -1, enKey = -1;
  uint32_t nFeat = 0, nVal = 0;
  while (i < end) {                                   // pass 1: keys, value + feature offsets
    const uint64_t k = rdVar(b, i, end);
    const int f = (int)(k >> 3), w = (int)(k & 7);
    if (w != 2) { if (!skipField(b, i, end, w)) return; continue; }
    const size_t l = rdVar(b, i, end);
    if (i + l > end) return;
    if (f == 3) {
      if (strEq(b + i, l, "kind")) kindKey = nKeys;
      else if (names && strEq(b + i, l, "name:he")) heKey = nKeys;
      else if (names && strEq(b + i, l, "name")) nameKey = nKeys;
      else if (names && strEq(b + i, l, "name:en")) enKey = nKeys;
      nKeys++;
    }
    else if (f == 4) { if (nVal < (uint32_t)MAX_TMP) { s_tmpVal[2 * nVal] = (uint32_t)i; s_tmpVal[2 * nVal + 1] = (uint32_t)l; nVal++; } }
    else if (f == 2) { if (nFeat < (uint32_t)MAX_TMP) { s_tmpFeat[2 * nFeat] = (uint32_t)i; s_tmpFeat[2 * nFeat + 1] = (uint32_t)l; nFeat++; } }
    i += l;
  }
  if (!nFeat) return;
  out.f = (Feat *)ps(sizeof(Feat) * nFeat);
  if (!out.f) return;
  if (names && nVal) {
    out.vals = (uint32_t *)psRaw(sizeof(uint32_t) * 2 * nVal);
    if (out.vals) { memcpy(out.vals, s_tmpVal, sizeof(uint32_t) * 2 * nVal); out.nVals = nVal; out.keyHe = heKey; out.keyName = nameKey; out.keyEn = enKey; }
  }
  for (uint32_t q = 0; q < nFeat; q++) {              // pass 2: geometry + kind of each feature
    featTick();
    size_t j = s_tmpFeat[2 * q];
    const size_t fe = j + s_tmpFeat[2 * q + 1];
    Feat ft = {};
    size_t tagOff = 0, tagLen = 0;
    while (j < fe) {
      const uint64_t k = rdVar(b, j, fe);
      const int f = (int)(k >> 3), w = (int)(k & 7);
      if (w == 0) { const uint64_t v = rdVar(b, j, fe); if (f == 3) ft.type = (uint8_t)v; }
      else if (w == 2) {
        const size_t l = rdVar(b, j, fe);
        if (f == 4) { ft.geom = (uint32_t)j; ft.glen = (uint32_t)l; }
        else if (f == 2) { tagOff = j; tagLen = l; }
        j += l;
      } else if (!skipField(b, j, fe, w)) break;
    }
    if (kindFn && kindKey >= 0) {
      size_t t = tagOff;
      const size_t te = tagOff + tagLen;
      while (t < te) {
        const uint64_t kk = rdVar(b, t, te), vv = rdVar(b, t, te);
        if ((int)kk != kindKey || vv >= nVal) continue;
        size_t p = s_tmpVal[2 * vv];
        const size_t pe = p + s_tmpVal[2 * vv + 1];
        while (p < pe) {                              // Value.string_value = field 1
          const uint64_t vk = rdVar(b, p, pe);
          if ((vk >> 3) == 1 && (vk & 7) == 2) { const size_t sl = rdVar(b, p, pe); ft.kind = kindFn(b + p, sl); break; }
          if (!skipField(b, p, pe, (int)(vk & 7))) break;
        }
        break;
      }
    }
    ft.tagOff = (uint32_t)tagOff;
    ft.tagLen = (uint16_t)tagLen;
    if (ft.glen) out.f[out.n++] = ft;
  }
}

void freeTile(Tile &t) {
  for (LayerIdx *l : { &t.earth, &t.landuse, &t.landcover, &t.water, &t.buildings, &t.roads, &t.places, &t.contours, &t.trails, &t.spots }) {
    if (l->f) heap_caps_free(l->f);
    if (l->vals) heap_caps_free(l->vals);
    *l = LayerIdx();
  }
  MapTiles::release(t.buf);
}

bool indexTile(Tile &t);

size_t tileBytes(const Tile &t) {
  size_t n = t.buf.cap;
  for (const LayerIdx *l : { &t.earth, &t.landuse, &t.landcover, &t.water, &t.buildings, &t.roads, &t.places, &t.contours, &t.trails, &t.spots })
    n += l->n * sizeof(Feat) + l->nVals * 2 * sizeof(uint32_t);
  return n;
}

void dropSlot(Slot &s) {
  freeTile(s.t);
  s.t = Tile();
  s.valid = s.empty = s.inUse = false;
  s.z = -1;
  s.bytes = 0;
}

size_t cacheBytes() {
  size_t n = 0;
  for (int i = 0; i < CACHE_N; i++) n += s_cache[i].bytes;
  return n;
}

// Least recently used slot not in the current frame (nullptr: all in use)
Slot *lruSlot(bool validOnly) {
  Slot *best = nullptr;
  for (int i = 0; i < CACHE_N; i++) {
    Slot &s = s_cache[i];
    if (s.inUse || (validOnly && !s.valid)) continue;
    if (!s.valid) return &s;
    if (!best || s.used < best->used) best = &s;
  }
  return best;
}

// Also leaves PSRAM_KEEP for everybody else (web page, track lists): a dense city needs far bigger tiles than the country
void trimCache(size_t limit) {
  while (cacheBytes() > limit || heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < PSRAM_KEEP) {
    Slot *s = lruSlot(true);
    if (!s) break;
    dropSlot(*s);
  }
}

// The tile (read + indexed), from the cache or the card. nullptr: no tile there (sea, outside the map) or an error (s_err).
Tile *cachedTile(int z, int x, int y) {
  for (int i = 0; i < CACHE_N; i++) {
    Slot &s = s_cache[i];
    if (s.valid && s.z == z && s.t.tx == x && s.t.ty == y) {
      s.used = ++s_clock;
      s.inUse = true;
      s_hits++;
      return s.empty ? nullptr : &s.t;
    }
  }
  s_misses++;
  trimCache(CACHE_BYTES);
  Slot *s = lruSlot(false);
  if (!s) { s_err = "tile cache full"; return nullptr; }
  if (s->valid) dropSlot(*s);
  s->t.tx = x; s->t.ty = y;
  bool got = MapTiles::get(z, x, y, s->t.buf);
  if (!got) { trimCache(0); got = MapTiles::get(z, x, y, s->t.buf); }          // short of memory: without the tiles of older frames
  if (!got) { s_err = MapTiles::lastError(); dropSlot(*s); return nullptr; }
  if (s->t.buf.len && !indexTile(s->t)) { s_err = "bad tile"; dropSlot(*s); return nullptr; }
  s->z = z;
  s->valid = true;
  s->inUse = true;
  s->used = ++s_clock;
  s->empty = s->t.buf.len == 0;
  if (s->empty) MapTiles::release(s->t.buf);
  s->bytes = tileBytes(s->t);
  return s->empty ? nullptr : &s->t;
}

void endFrame() {
  for (int i = 0; i < CACHE_N; i++) s_cache[i].inUse = false;
  trimCache(CACHE_BYTES);
}

bool indexTile(Tile &t) {
  const uint8_t *b = t.buf.p;
  const size_t n = t.buf.len;
  size_t i = 0;
  while (i < n) {
    const uint64_t k = rdVar(b, i, n);
    const int f = (int)(k >> 3), w = (int)(k & 7);
    if ((f != 3 && f != 15) || w != 2) { if (!skipField(b, i, n, w)) return false; continue; }
    const size_t l = rdVar(b, i, n);
    if (i + l > n) return false;
    if (f == 15) {                                     // hill shading: size, then the samples
      const int side = l ? b[i] : 0;
      if (side >= 2 && l == (size_t)side * side + 1) { t.relief = (uint32_t)i + 1; t.reliefN = side; }
      i += l;
      continue;
    }
    // layer name = field 1
    size_t p = i;
    const size_t le = i + l;
    const uint8_t *name = nullptr;
    size_t nameLen = 0;
    while (p < le) {
      const uint64_t lk = rdVar(b, p, le);
      if ((lk >> 3) == 1 && (lk & 7) == 2) { nameLen = rdVar(b, p, le); name = b + p; break; }
      if (!skipField(b, p, le, (int)(lk & 7))) break;
    }
    if (name) {
      if (strEq(name, nameLen, "earth")) indexLayer(b, i, le, t.earth, nullptr);
      else if (strEq(name, nameLen, "landuse")) indexLayer(b, i, le, t.landuse, landKind);
      else if (strEq(name, nameLen, "landcover")) indexLayer(b, i, le, t.landcover, landKind);
      else if (strEq(name, nameLen, "water")) indexLayer(b, i, le, t.water, waterKind);
      else if (s_wantBuildings && strEq(name, nameLen, "buildings")) indexLayer(b, i, le, t.buildings, nullptr);
      else if (strEq(name, nameLen, "roads")) indexLayer(b, i, le, t.roads, roadKind, true);
      else if (strEq(name, nameLen, "places")) indexLayer(b, i, le, t.places, placeKind, true);
      else if (strEq(name, nameLen, "contours")) indexLayer(b, i, le, t.contours, contourKind, true);
      else if (strEq(name, nameLen, "trails")) indexLayer(b, i, le, t.trails, trailKind);
      else if (strEq(name, nameLen, "spots")) indexLayer(b, i, le, t.spots, spotKind, true);
    }
    i = le;
  }
  return true;
}

// ---- geometry -> screen points -----------------------------------------------------------------------
struct View {
  float ax, ay;                        // pixel of the tile's (0,0)
  float m00, m01, m10, m11;            // tile unit -> pixel: x = ax + gx*m00 + gy*m01, y = ay + gx*m10 + gy*m11 (scale + rotation)
};

// Decodes a feature's geometry into s_sx/s_sy (screen) + s_ring (ring/line start indices). Returns the point count
// (0 = too big / empty); nRings via reference. Also gives the bounding box.
int decodeGeom(const Tile &t, const Feat &f, const View &v, int &nRings, float &x0, float &y0, float &x1, float &y1) {
  const uint8_t *b = t.buf.p;
  size_t i = f.geom;
  const size_t e = f.geom + f.glen;
  int32_t cx = 0, cy = 0;
  int np = 0;
  nRings = 0;
  x0 = y0 = 1e9f; x1 = y1 = -1e9f;
  while (i < e) {
    const uint32_t ci = (uint32_t)rdVar(b, i, e);
    const int cmd = ci & 7;
    uint32_t cnt = ci >> 3;
    if (cmd == 7) {                                    // ClosePath: back to the ring's first point
      if (nRings && np < MAX_PTS) {
        const int s = s_ring[nRings - 1];
        s_sx[np] = s_sx[s]; s_sy[np] = s_sy[s];
        np++;
      }
      continue;
    }
    while (cnt--) {
      cx += zz((uint32_t)rdVar(b, i, e));
      cy += zz((uint32_t)rdVar(b, i, e));
      if (np >= MAX_PTS) return 0;
      if (cmd == 1) {
        if (nRings >= MAX_RINGS) return 0;
        s_ring[nRings++] = np;
      }
      const float x = v.ax + cx * v.m00 + cy * v.m01, y = v.ay + cx * v.m10 + cy * v.m11;
      s_sx[np] = x; s_sy[np] = y; np++;
      if (x < x0) x0 = x;
      if (x > x1) x1 = x;
      if (y < y0) y0 = y;
      if (y > y1) y1 = y;
    }
  }
  if (nRings < MAX_RINGS) s_ring[nRings] = np;
  return np;
}

// ---- rasteriser ----------------------------------------------------------------------------------------
uint16_t *s_cv = nullptr;                              // canvas being drawn

// Long runs of PSRAM writes from this core delay the screen refill (late refills = a one-frame smear):
// every WORK_SLICE pixels the task sleeps one tick.
// Measured 2026-10-08, the same 12 renders twice each (zoom 13-17, pans): 1500 px / 96 features (before) - a pan at zoom 16
// 1.77 s, refills >= 0.6 ms late in 1 of 4828 frames (worst +0.85 ms); 6000 / 192 - 0.93 s, 3 of 3415 frames (worst
// +1.75 ms); no sleeps at all - a refill 1.8 ms late within 4 renders. A late refill is a one-frame smear at the left
// edge. "map tune <pixels> <features>" changes both at run time (0 = no sleeps).
// Since 2026-12-23 every strip refill is checked (RgbPanel) and the renderer waits while one runs (yieldBus): 0 strips with
// old rows in 100000, with and without many sleeps; without the wait and with few sleeps 281 of 16510. Hence 24000 / 768.
int s_slice = 24000;
int s_work = 0;
inline void throttle(int px) {
  yieldBus();
  s_work += px;
  if (s_slice && s_work >= s_slice) { s_work = 0; s_sleeps++; vTaskDelay(1); }
}

inline void span(int y, int xa, int xb, uint16_t c) {
  if (y < 0 || y >= H) return;
  if (xa < 0) xa = 0;
  if (xb > W - 1) xb = W - 1;
  uint16_t *p = s_cv + y * W + xa;
  const int n = xb - xa + 1;
  if (n <= 0) return;
  for (int k = n; k > 0; k--) *p++ = c;
  throttle(n + 8);
}

int cmpEdge(const void *a, const void *b) {
  const float ya = ((const Edge *)a)->y0, yb = ((const Edge *)b)->y0;
  return ya < yb ? -1 : ya > yb;
}

// Even-odd fill of all rings of a feature (rings are closed: last point = first)
void fillPoly(int nRings, int np, uint16_t c) {
  int ne = 0;
  for (int r = 0; r < nRings; r++) {
    const int a = s_ring[r], z = (r + 1 < nRings ? s_ring[r + 1] : np) - 1;
    for (int i = a; i < z; i++) {
      float xa = s_sx[i], ya = s_sy[i], xb = s_sx[i + 1], yb = s_sy[i + 1];
      if (ya == yb) continue;
      if (ya > yb) { const float tx = xa, ty = ya; xa = xb; ya = yb; xb = tx; yb = ty; }
      if (yb < 0 || ya >= H) continue;
      if (ne >= MAX_EDGES) return;
      s_edges[ne++] = { ya, yb, xa, (xb - xa) / (yb - ya) };
    }
  }
  if (ne < 2) return;
  qsort(s_edges, ne, sizeof(Edge), cmpEdge);
  int nAct = 0, next = 0;
  int y = (int)floorf(s_edges[0].y0 - 0.5f);
  if (y < 0) y = 0;
  const float lastY = s_edges[0].y1;
  (void)lastY;
  for (;; y++) {
    if (y >= H) break;
    const float yc = y + 0.5f;
    while (next < ne && s_edges[next].y0 <= yc) s_act[nAct++] = next++;
    if (nAct == 0 && next >= ne) break;
    int m = 0;
    for (int a = 0; a < nAct; a++) {                    // drop finished edges, compute crossings
      const Edge &e = s_edges[s_act[a]];
      if (e.y1 <= yc) continue;
      s_act[m] = s_act[a];
      s_xs[m] = e.x + (yc - e.y0) * e.k;
      m++;
    }
    nAct = m;
    for (int a = 1; a < nAct; a++) {                    // insertion sort of the crossings
      const float xv = s_xs[a];
      int b = a - 1;
      while (b >= 0 && s_xs[b] > xv) { s_xs[b + 1] = s_xs[b]; b--; }
      s_xs[b + 1] = xv;
    }
    for (int a = 0; a + 1 < nAct; a += 2) span(y, (int)lroundf(s_xs[a]), (int)lroundf(s_xs[a + 1]) - 1, c);
  }
}

void fillConvex(const float *px, const float *py, int n, uint16_t c) {
  float ymin = 1e9f, ymax = -1e9f;
  for (int i = 0; i < n; i++) { if (py[i] < ymin) ymin = py[i]; if (py[i] > ymax) ymax = py[i]; }
  int y0 = (int)floorf(ymin - 0.5f) , y1 = (int)ceilf(ymax - 0.5f);
  if (y0 < 0) y0 = 0;
  if (y1 > H - 1) y1 = H - 1;
  for (int y = y0; y <= y1; y++) {
    const float yc = y + 0.5f;
    float lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < n; i++) {
      const int j = (i + 1) % n;
      float ya = py[i], yb = py[j];
      if ((ya <= yc && yc < yb) || (yb <= yc && yc < ya)) {
        const float x = px[i] + (yc - ya) * (px[j] - px[i]) / (yb - ya);
        if (x < lo) lo = x;
        if (x > hi) hi = x;
      }
    }
    if (hi >= lo) span(y, (int)lroundf(lo), (int)lroundf(hi) - 1, c);
  }
}

void disc(float cx, float cy, float r, uint16_t c) {
  const int y0 = (int)floorf(cy - r), y1 = (int)ceilf(cy + r);
  for (int y = y0; y <= y1; y++) {
    const float dy = y + 0.5f - cy;
    const float d2 = r * r - dy * dy;
    if (d2 <= 0) continue;
    const float dx = sqrtf(d2);
    span(y, (int)lroundf(cx - dx), (int)lroundf(cx + dx) - 1, c);
  }
}

// Thick polyline: one quad per segment, round joints for wide lines
void thickLine(int a, int z, float wd, uint16_t c) {
  const float h = wd * 0.5f;
  for (int i = a; i < z - 1; i++) {
    const float x0 = s_sx[i], y0 = s_sy[i], x1 = s_sx[i + 1], y1 = s_sy[i + 1];
    if ((x0 < -h && x1 < -h) || (x0 > W + h && x1 > W + h) || (y0 < -h && y1 < -h) || (y0 > H + h && y1 > H + h)) continue;
    const float dx = x1 - x0, dy = y1 - y0, l = sqrtf(dx * dx + dy * dy);
    if (l < 0.01f) continue;
    const float nx = -dy / l * h, ny = dx / l * h;
    const float qx[4] = { x0 + nx, x1 + nx, x1 - nx, x0 - nx }, qy[4] = { y0 + ny, y1 + ny, y1 - ny, y0 - ny };
    fillConvex(qx, qy, 4, c);
  }
  if (wd >= 3.0f)
    for (int i = a; i < z; i++) {
      if (s_sx[i] < -h || s_sx[i] > W + h || s_sy[i] < -h || s_sy[i] > H + h) continue;
      disc(s_sx[i], s_sy[i], h, c);
    }
}

// ---- one frame -----------------------------------------------------------------------------------------
void lonlatToTile(double lon, double lat, int z, double &x, double &y) {
  const double n = (double)(1 << z);
  x = (lon + 180.0) / 360.0 * n;
  const double s = sin(lat * M_PI / 180.0);
  y = (0.5 - log((1 + s) / (1 - s)) / (4 * M_PI)) * n;
}

inline bool visible(float x0, float y0, float x1, float y1, float m) { return x1 >= -m && x0 <= W + m && y1 >= -m && y0 <= H + m; }

void drawPolys(const Tile &t, const LayerIdx &L, const View &v, int pass) {
  for (uint32_t q = 0; q < L.n && !aborted(); q++) {
    featTick();
    const Feat &f = L.f[q];
    if (f.type != 3) continue;
    uint16_t c;
    if (pass == 0) c = C_LAND;                                          // earth
    else if (pass == 1) { if (!f.kind) continue; c = LAND_COL[f.kind]; }  // landuse / landcover
    else if (pass == 2) c = C_WATER;                                    // water
    else c = C_BUILD;                                                   // buildings
    int nR;
    float x0, y0, x1, y1;
    const int np = decodeGeom(t, f, v, nR, x0, y0, x1, y1);
    if (np < 3 || !visible(x0, y0, x1, y1, 0)) continue;
    fillPoly(nR, np, c);
  }
}

void drawWaterLines(const Tile &t, const View &v, float sc, uint16_t c) {
  for (uint32_t q = 0; q < t.water.n; q++) {
    const Feat &f = t.water.f[q];
    if (f.type != 2) continue;
    int nR;
    float x0, y0, x1, y1;
    const int np = decodeGeom(t, f, v, nR, x0, y0, x1, y1);
    if (np < 2 || !visible(x0, y0, x1, y1, 4)) continue;
    for (int r = 0; r < nR; r++) thickLine(s_ring[r], r + 1 < nR ? s_ring[r + 1] : np, 2.0f * sc, c);
  }
}

void drawRoads(const Tile &t, const View &v, int kind, bool casing, float sc) {
  float wd = ROAD_W[kind] * sc;
  if (casing) wd += 2.5f;
  const uint16_t c = casing ? C_CASE : (s_outdoor && kind == R_PATH) ? C_TRACK : ROAD_COL[kind];
  for (uint32_t q = 0; q < t.roads.n && !aborted(); q++) {
    featTick();
    const Feat &f = t.roads.f[q];
    if (f.type != 2 || f.kind != kind) continue;
    int nR;
    float x0, y0, x1, y1;
    const int np = decodeGeom(t, f, v, nR, x0, y0, x1, y1);
    if (np < 2 || !visible(x0, y0, x1, y1, wd)) continue;
    for (int r = 0; r < nR; r++) thickLine(s_ring[r], r + 1 < nR ? s_ring[r + 1] : np, wd, c);
  }
}

// ---- labels: street and place names ---------------------------------------------------------------------
// Names come from the tiles ("name:he", else "name", else "name:en"), are laid out with MapText (Hebrew right to
// left, Latin / digits left to right) and drawn on top of everything with a dark halo. Road names follow the road
// (straight stretches only), place names are horizontal. Boxes of the labels already placed keep new ones off them.
constexpr int MAX_BOX = 140;
float (*s_box)[4] = nullptr;                 // PSRAM (begin): only while the map is open
int s_nBox = 0;
uint32_t *s_nameHash = nullptr;
float (*s_namePos)[2] = nullptr;
int s_nName = 0;

constexpr uint16_t LBL_TEXT = rgb(200, 210, 220), LBL_HALO = C_CASE;
uint16_t s_lblCol = LBL_TEXT;                // colour of the labels being drawn

uint32_t hashBytes(const uint8_t *s, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; i++) h = (h ^ s[i]) * 16777619u;
  return h;
}

inline uint16_t mix565(uint16_t d, uint16_t c, int a) {                 // a: 0..256
  if (a <= 0) return d;
  if (a >= 256) return c;
  const int dr = (d >> 11) & 31, dg = (d >> 5) & 63, db = d & 31;
  const int cr = (c >> 11) & 31, cg = (c >> 5) & 63, cb = c & 31;
  const int r = dr + (((cr - dr) * a) >> 8), g = dg + (((cg - dg) * a) >> 8), b = db + (((cb - db) * a) >> 8);
  return (uint16_t)((r << 11) | (g << 5) | b);
}

// One glyph, rotated: pen = baseline origin, t = unit vector along the text; gain 256 = the glyph's own alpha
void blitGlyph(const MapFont &f, const MapGlyph &g, float penX, float penY, float tx, float ty, uint16_t color, int gain) {
  if (!g.w || !g.h) return;
  const float nx = -ty, ny = tx;
  const float lx0 = g.bx, ly0 = -(float)g.by, lx1 = lx0 + g.w, ly1 = ly0 + g.h;
  float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
  for (int c = 0; c < 4; c++) {
    const float lx = (c & 1) ? lx1 : lx0, ly = (c & 2) ? ly1 : ly0;
    const float x = penX + lx * tx + ly * nx, y = penY + lx * ty + ly * ny;
    minx = fminf(minx, x); maxx = fmaxf(maxx, x); miny = fminf(miny, y); maxy = fmaxf(maxy, y);
  }
  const int x0 = max(0, (int)floorf(minx) - 1), x1 = min(W - 1, (int)ceilf(maxx) + 1);
  const int y0 = max(0, (int)floorf(miny) - 1), y1 = min(H - 1, (int)ceilf(maxy) + 1);
  const uint8_t *bits = f.bits + g.off;
  const int stride = (g.w + 1) / 2;
  auto px = [&](int i, int j) -> int {
    if (i < 0 || j < 0 || i >= g.w || j >= g.h) return 0;
    const uint8_t v = bits[j * stride + (i >> 1)];
    return (i & 1) ? (v & 15) : (v >> 4);
  };
  for (int y = y0; y <= y1; y++) {
    uint16_t *row = s_cv + y * W;
    for (int x = x0; x <= x1; x++) {
      const float dx = x + 0.5f - penX, dy = y + 0.5f - penY;
      const float u = dx * tx + dy * ty - lx0 - 0.5f, v = dx * nx + dy * ny - ly0 - 0.5f;
      if (u < -1 || v < -1 || u > g.w || v > g.h) continue;
      const int iu = (int)floorf(u), iv = (int)floorf(v);
      const float fu = u - iu, fv = v - iv;
      const float a = (px(iu, iv) * (1 - fu) + px(iu + 1, iv) * fu) * (1 - fv) + (px(iu, iv + 1) * (1 - fu) + px(iu + 1, iv + 1) * fu) * fv;
      const int a256 = (int)(a * 256.0f / 15.0f) * gain >> 8;
      if (a256 > 3) row[x] = mix565(row[x], color, a256);
    }
  }
  throttle((x1 - x0 + 1) * (y1 - y0 + 1) / 2);
}

void drawRun(const MapFont &f, const MapText::Run &run, float cx, float cy, float tx, float ty) {
  const float nx = -ty, ny = tx;
  const float ox = cx - tx * run.width * 0.5f + nx * f.size * 0.30f, oy = cy - ty * run.width * 0.5f + ny * f.size * 0.30f;
  static const int HX[8] = { -1, 1, 0, 0, -1, 1, -1, 1 }, HY[8] = { 0, 0, -1, 1, -1, 1, 1, -1 };
  const int nh = f.size >= 16 ? 8 : 4;
  float pen = 0;
  for (int i = 0; i < run.n; i++) {                                  // halo of every glyph, then the text
    const MapGlyph &g = *run.g[i];
    for (int h = 0; h < nh; h++) blitGlyph(f, g, ox + tx * pen + HX[h], oy + ty * pen + HY[h], tx, ty, LBL_HALO, 512);
    pen += g.adv;
  }
  pen = 0;
  for (int i = 0; i < run.n; i++) {
    blitGlyph(f, *run.g[i], ox + tx * pen, oy + ty * pen, tx, ty, s_lblCol, 256);
    pen += run.g[i]->adv;
  }
}

// Box of a label (axis-aligned, around the rotated text) and the test against the labels already placed
void labelBox(const MapFont &f, int width, float cx, float cy, float tx, float ty, float *b) {
  const float hw = width * 0.5f + 3, hh = f.size * 0.62f + 2;
  const float ex = fabsf(tx) * hw + fabsf(ty) * hh, ey = fabsf(ty) * hw + fabsf(tx) * hh;
  b[0] = cx - ex; b[1] = cy - ey; b[2] = cx + ex; b[3] = cy + ey;
}

bool boxFree(const float *b) {
  if (b[0] < 2 || b[1] < 2 || b[2] > W - 2 || b[3] > H - 2) return false;
  for (int i = 0; i < s_nBox; i++)
    if (b[0] < s_box[i][2] && b[2] > s_box[i][0] && b[1] < s_box[i][3] && b[3] > s_box[i][1]) return false;
  return true;
}

bool nameNear(uint32_t h, float x, float y, float dist) {
  for (int i = 0; i < s_nName; i++)
    if (s_nameHash[i] == h && fabsf(s_namePos[i][0] - x) < dist && fabsf(s_namePos[i][1] - y) < dist) return true;
  return false;
}

void remember(const float *b, uint32_t h, float x, float y) {
  if (s_nBox < MAX_BOX) { memcpy(s_box[s_nBox], b, sizeof(float) * 4); s_nBox++; }
  if (s_nName < MAX_BOX) { s_nameHash[s_nName] = h; s_namePos[s_nName][0] = x; s_namePos[s_nName][1] = y; s_nName++; }
}

bool valueString(const uint8_t *b, uint32_t off, uint32_t len, const uint8_t **s, size_t *n) {
  size_t p = off;
  const size_t pe = (size_t)off + len;
  while (p < pe) {
    const uint64_t vk = rdVar(b, p, pe);
    if ((vk >> 3) == 1 && (vk & 7) == 2) { *n = rdVar(b, p, pe); *s = b + p; return p + *n <= pe; }
    if (!skipField(b, p, pe, (int)(vk & 7))) return false;
  }
  return false;
}

// The feature's name in the order Hebrew, local, English; the first one the font can show wins.
bool featureText(const Tile &t, const LayerIdx &L, const Feat &f, const MapFont &font, MapText::Run &run, uint32_t &hash) {
  if (!L.vals || !f.tagLen) return false;
  const uint8_t *b = t.buf.p;
  uint32_t vi[3] = { UINT32_MAX, UINT32_MAX, UINT32_MAX };
  size_t p = f.tagOff;
  const size_t pe = (size_t)f.tagOff + f.tagLen;
  while (p < pe) {
    const uint32_t kk = (uint32_t)rdVar(b, p, pe), vv = (uint32_t)rdVar(b, p, pe);
    if ((int)kk == L.keyHe) vi[0] = vv;
    else if ((int)kk == L.keyName) vi[1] = vv;
    else if ((int)kk == L.keyEn) vi[2] = vv;
  }
  for (int c = 0; c < 3; c++) {
    if (vi[c] >= L.nVals) continue;
    const uint8_t *s;
    size_t n;
    if (!valueString(b, L.vals[2 * vi[c]], L.vals[2 * vi[c] + 1], &s, &n)) continue;
    if (MapText::layout(font, s, (int)n, run)) { hash = hashBytes(s, n); return true; }
  }
  return false;
}

// A label along a polyline (s_sx / s_sy, points a .. z): the straightest stretch near the middle that fits the text
bool labelOnLine(const MapFont &font, const MapText::Run &run, uint32_t hash, int a, int z) {
  const int np = z - a;
  if (np < 2 || np > MAX_EDGES) return false;
  float *cum = s_xs;                                    // distances along the line (scratch)
  cum[0] = 0;
  for (int i = 1; i < np; i++) cum[i] = cum[i - 1] + hypotf(s_sx[a + i] - s_sx[a + i - 1], s_sy[a + i] - s_sy[a + i - 1]);
  const float total = cum[np - 1], w = (float)run.width;
  if (total < w + 14) return false;
  auto at = [&](float d, float &x, float &y) {
    int lo = 0, hi = np - 1;
    while (hi - lo > 1) { const int m = (lo + hi) / 2; if (cum[m] <= d) lo = m; else hi = m; }
    const float seg = cum[hi] - cum[lo], u = seg > 0 ? (d - cum[lo]) / seg : 0;
    x = s_sx[a + lo] + (s_sx[a + hi] - s_sx[a + lo]) * u;
    y = s_sy[a + lo] + (s_sy[a + hi] - s_sy[a + lo]) * u;
  };
  const float mid = (total - w) * 0.5f, step = 9.0f;
  for (int k = 0; k <= (int)((total - w) / step) + 1; k++) {
    for (int sgn = (k == 0 ? 1 : -1); sgn <= 1; sgn += 2) {
      const float s = mid + sgn * k * step;
      if (s < 0 || s + w > total) continue;
      float x0, y0, x1, y1;
      at(s, x0, y0);
      at(s + w, x1, y1);
      const float dx = x1 - x0, dy = y1 - y0, len = hypotf(dx, dy);
      if (len < w * 0.6f) continue;                      // curled up
      const float ux = dx / len, uy = dy / len;
      bool straight = true;
      for (int i = 1; i < np - 1 && straight; i++)
        if (cum[i] > s && cum[i] < s + w && fabsf((s_sx[a + i] - x0) * uy - (s_sy[a + i] - y0) * ux) > 2.2f) straight = false;
      if (!straight) continue;
      float tx = ux, ty = uy;
      if (tx < 0) { tx = -tx; ty = -ty; }                // never upside down
      const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
      float box[4];
      labelBox(font, run.width, cx, cy, tx, ty, box);
      if (!boxFree(box) || nameNear(hash, cx, cy, 230)) continue;
      drawRun(font, run, cx, cy, tx, ty);
      remember(box, hash, cx, cy);
      return true;
    }
  }
  return false;
}

// A pin: a drop with a dark hole, its tip on the position; its name above it (if there is room)
void drawPin(float x, float y, const MapRender::Pin &p) {
  if (x < -20 || x > W + 20 || y < -40 || y > H + 20) return;
  const bool dest = p.kind == MapRender::PIN_DEST;
  const uint16_t col = dest ? rgb(255, 106, 94) : rgb(184, 243, 74);
  const float r = dest ? 16.0f : 11.0f, hy = y - r * 1.75f;
  for (int k = 0; k < 2; k++)                                         // dark outline, then the drop: discs growing from the tip
    for (int i = 0; i <= 10; i++) {
      const float u = i / 10.0f;
      disc(x, y - (y - hy) * u, 1.0f + (r - 1.0f) * u + (k ? 0.0f : 2.5f), k ? col : C_CASE);
    }
  disc(x, hy, r * 0.38f, C_CASE);
  const float pinBox[4] = { x - r - 2, hy - r - 2, x + r + 2, y + 1 };
  MapText::Run run;                                                   // the name first: the pin's own box must not block it
  if (p.name[0] && MapText::layout(MAPFONT_SMALL, (const uint8_t *)p.name, strlen(p.name), run)) {
    float box[4];
    const float ly = hy - r - 13;
    labelBox(MAPFONT_SMALL, run.width, x, ly, 1, 0, box);
    if (boxFree(box)) {
      drawRun(MAPFONT_SMALL, run, x, ly, 1, 0);
      if (s_nBox < MAX_BOX) { memcpy(s_box[s_nBox], box, sizeof(box)); s_nBox++; }
    }
  }
  if (s_nBox < MAX_BOX) { memcpy(s_box[s_nBox], pinBox, sizeof(pinBox)); s_nBox++; }
}

// Springs, view points, caves, ruins, peaks: a coloured dot (a peak: a triangle) with the name above it
void drawSpots(const Tile &t, const View &v, float zoom) {
  MapText::Run run;
  uint32_t hash;
  const float r = zoom >= 15.0f ? 9.0f : 7.5f;
  for (uint32_t q = 0; q < t.spots.n && s_nBox < MAX_BOX && !aborted(); q++) {
    featTick();
    const Feat &f = t.spots.f[q];
    if (f.type != 1 || !f.kind) continue;
    int nR;
    float x0, y0, x1, y1;
    if (decodeGeom(t, f, v, nR, x0, y0, x1, y1) < 1) continue;
    const float x = s_sx[0], y = s_sy[0];
    const float dot[4] = { x - r - 2, y - r - 2, x + r + 2, y + r + 2 };
    if (!boxFree(dot)) continue;
    if (f.kind == S_PEAK) {
      const float ox[3] = { x, x + r + 4, x - r - 4 }, oy[3] = { y - r - 4, y + r + 1, y + r + 1 };
      const float px[3] = { x, x + r, x - r }, py[3] = { y - r, y + r - 1, y + r - 1 };
      fillConvex(ox, oy, 3, C_CASE);
      fillConvex(px, py, 3, SPOT_COL[f.kind]);
    } else {
      disc(x, y, r + 2.5f, C_CASE);
      disc(x, y, r, SPOT_COL[f.kind]);
      disc(x, y, r * 0.35f, C_CASE);
    }
    memcpy(s_box[s_nBox++], dot, sizeof(dot));
    if (!featureText(t, t.spots, f, MAPFONT_SMALL, run, hash)) continue;
    float box[4];
    const float ly = y - r - 12;
    labelBox(MAPFONT_SMALL, run.width, x, ly, 1, 0, box);
    box[3] = fminf(box[3], dot[1]);
    if (!boxFree(box) || nameNear(hash, x, ly, 300)) continue;
    drawRun(MAPFONT_SMALL, run, x, ly, 1, 0);
    remember(box, hash, x, ly);
  }
}

// Heights along the index contour lines, last: they take the room that is left
void drawHeights(const View *views, int nt) {
  MapText::Run run;
  uint32_t hash;
  s_lblCol = C_CONTOUR_LBL;
  for (int i = 0; i < nt; i++) {
    const Tile &t = *s_use[i];
    for (uint32_t q = 0; q < t.contours.n && s_nBox < MAX_BOX && !aborted(); q++) {
      featTick();
      const Feat &f = t.contours.f[q];
      if (f.type != 2 || f.kind != 2 || !featureText(t, t.contours, f, MAPFONT_SMALL, run, hash)) continue;
      int nR;
      float x0, y0, x1, y1;
      const int np = decodeGeom(t, f, views[i], nR, x0, y0, x1, y1);
      if (np < 2 || !visible(x0, y0, x1, y1, 0)) continue;
      for (int r = 0; r < nR; r++) if (labelOnLine(MAPFONT_SMALL, run, hash, s_ring[r], r + 1 < nR ? s_ring[r + 1] : np)) break;
    }
  }
  s_lblCol = LBL_TEXT;
}

void drawLabels(float zoom, const View *views, int nt) {
  MapText::Run run;
  uint32_t hash;
  // place names first: they have priority over street names
  for (int i = 0; i < nt; i++) {
    const Tile &t = *s_use[i];
    for (uint32_t q = 0; q < t.places.n && s_nBox < MAX_BOX && !aborted(); q++) {
      featTick();
      const Feat &f = t.places.f[q];
      if (f.type != 1 || f.kind == 0) continue;
      if (f.kind == 2 && (zoom < 15.0f || zoom > 17.0f)) continue;              // neighbourhoods
      if (f.kind == 1 && zoom > 17.1f) continue;                                // towns and cities
      const MapFont &font = f.kind == 1 ? MAPFONT_LARGE : MAPFONT_SMALL;
      int nR;
      float x0, y0, x1, y1;
      const int np = decodeGeom(t, f, views[i], nR, x0, y0, x1, y1);
      if (np < 1 || !featureText(t, t.places, f, font, run, hash)) continue;
      float box[4];
      labelBox(font, run.width, s_sx[0], s_sy[0], 1, 0, box);
      if (!boxFree(box) || nameNear(hash, s_sx[0], s_sy[0], 400)) continue;
      drawRun(font, run, s_sx[0], s_sy[0], 1, 0);
      remember(box, hash, s_sx[0], s_sy[0]);
    }
  }
  if (s_outdoor && zoom >= 13.0f)                                                  // springs, view points ...: before the streets
    for (int i = 0; i < nt; i++) drawSpots(*s_use[i], views[i], zoom);
  const int minKind = zoom < 14.5f ? R_MAJOR : (zoom < 15.5f ? R_MEDIUM : R_MINOR);
  for (int pass = 0; pass < 2; pass++) {                                          // bigger roads first
    for (int i = 0; i < nt; i++) {
      const Tile &t = *s_use[i];
      for (uint32_t q = 0; q < t.roads.n && s_nBox < MAX_BOX && !aborted(); q++) {
        featTick();
        const Feat &f = t.roads.f[q];
        if (f.type != 2 || f.kind < minKind || f.kind == R_RAIL) continue;
        if ((pass == 0) != (f.kind >= R_MEDIUM)) continue;
        int nR;
        float x0, y0, x1, y1;
        const int np = decodeGeom(t, f, views[i], nR, x0, y0, x1, y1);
        if (np < 2 || x1 < 0 || x0 > W || y1 < 0 || y0 > H) continue;
        if (!featureText(t, t.roads, f, MAPFONT_SMALL, run, hash)) continue;
        for (int r = 0; r < nR; r++)
          if (labelOnLine(MAPFONT_SMALL, run, hash, s_ring[r], r + 1 < nR ? s_ring[r + 1] : np)) break;
      }
    }
  }
}

// Hill shading: brightens / darkens what is drawn so far, with the samples of the tile interpolated. The colours are
// dark, where RGB565 has only a few steps: an ordered 4 x 4 dither hides them.
void drawRelief(const Tile &t, const View &v) {
  if (!t.relief) return;
  static const uint8_t BAYER[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };
  const uint8_t *g = t.buf.p + t.relief;
  const int n = t.reliefN;
  const float N = (float)(n - 1), det = v.m00 * v.m11 - v.m01 * v.m10, k = N / 4096.0f / det;
  const float ux = v.m11 * k, uy = -v.m01 * k, vx = -v.m10 * k, vy = v.m00 * k;      // pixel -> sample
  float y0 = 1e9f, y1 = -1e9f;
  for (int c = 0; c < 4; c++) {
    const float y = v.ay + (c & 1 ? 4096 * v.m10 : 0) + (c & 2 ? 4096 * v.m11 : 0);
    y0 = fminf(y0, y); y1 = fmaxf(y1, y);
  }
  for (int y = max(0, (int)floorf(y0)); y <= min(H - 1, (int)ceilf(y1)) && !aborted(); y++) {
    const float dy = y + 0.5f - v.ay, u0 = (0.5f - v.ax) * ux + dy * uy, w0 = (0.5f - v.ax) * vx + dy * vy;   // at x = 0
    float lo = 0, hi = (float)W;                                                       // pixels with 0 <= u, w < N
    auto clip = [&](float a, float d) {
      if (fabsf(d) < 1e-9f) { if (a < 0 || a >= N) hi = -1; return; }
      const float p = -a / d, q = (N - a) / d;
      lo = fmaxf(lo, fminf(p, q)); hi = fminf(hi, fmaxf(p, q));
    };
    clip(u0, ux);
    clip(w0, vx);
    const int xa = (int)ceilf(lo), xb = min(W, (int)ceilf(hi));
    if (xb <= xa) continue;
    int32_t u = (int32_t)((u0 + xa * ux) * 65536.0f), w = (int32_t)((w0 + xa * vx) * 65536.0f);
    const int32_t du = (int32_t)(ux * 65536.0f), dw = (int32_t)(vx * 65536.0f), top = (n - 1) * 65536 - 1;
    uint16_t *p = s_cv + y * W + xa;
    const uint8_t *by = BAYER[y & 3];
    for (int x = xa; x < xb; x++, p++, u += du, w += dw) {
      const int32_t uu = u < 0 ? 0 : u > top ? top : u, ww = w < 0 ? 0 : w > top ? top : w;
      const int fu = (uu >> 8) & 255, fw = (ww >> 8) & 255;
      const uint8_t *s = g + (ww >> 16) * n + (uu >> 16);
      const int a = s[0] * (256 - fu) + s[1] * fu, b = s[n] * (256 - fu) + s[n + 1] * fu;
      const int l = ((a * (256 - fw) + b * fw) >> 14) - 512;                          // light, in quarters: 0 = flat
      if (l == 0) continue;
      const int d = l > 0 ? (l * 36) >> 8 : (l * 18) >> 8, dt = by[x & 3];             // sunny side stronger than the shadow
      const int c = *p;
      int r = ((c >> 11) << 3) + d + (dt >> 1), gr = (((c >> 5) & 63) << 2) + d + (dt >> 2), bl = ((c & 31) << 3) + d + (dt >> 1);
      r = r < 0 ? 0 : r > 255 ? 255 : r; gr = gr < 0 ? 0 : gr > 255 ? 255 : gr; bl = bl < 0 ? 0 : bl > 255 ? 255 : bl;
      *p = (uint16_t)(((r & 0xF8) << 8) | ((gr & 0xFC) << 3) | (bl >> 3));
    }
    throttle(xb - xa);
  }
}

// Thin smooth line (contours): per column / row the part of each pixel the line covers
void thinLine(int a, int z, float wd, uint16_t c) {
  for (int i = a; i < z - 1; i++) {
    float x0 = s_sx[i], y0 = s_sy[i], x1 = s_sx[i + 1], y1 = s_sy[i + 1];
    if ((x0 < -2 && x1 < -2) || (x0 > W + 2 && x1 > W + 2) || (y0 < -2 && y1 < -2) || (y0 > H + 2 && y1 > H + 2)) continue;
    const bool steep = fabsf(y1 - y0) > fabsf(x1 - x0);
    if (steep) { float s = x0; x0 = y0; y0 = s; s = x1; x1 = y1; y1 = s; }
    if (x0 > x1) { float s = x0; x0 = x1; x1 = s; s = y0; y0 = y1; y1 = s; }
    if (x1 - x0 < 1e-4f) continue;
    const float m = (y1 - y0) / (x1 - x0), hw = wd * 0.5f * sqrtf(1 + m * m);
    const int LA = steep ? H : W, LB = steep ? W : H;
    const int pa = max(0, (int)ceilf(x0 - 0.5f)), pb = min(LA, (int)ceilf(x1 - 0.5f));
    float yc = y0 + (pa + 0.5f - x0) * m;
    for (int q = pa; q < pb; q++, yc += m) {
      const float lo = yc - hw, hi = yc + hw;
      for (int j = max(0, (int)floorf(lo)); j < min(LB, (int)ceilf(hi)); j++) {
        const float cov = fminf(hi, j + 1.0f) - fmaxf(lo, (float)j);
        uint16_t *p = steep ? s_cv + q * W + j : s_cv + j * W + q;
        *p = mix565(*p, c, (int)(cov * 256.0f));
      }
    }
    if (pb > pa) throttle((pb - pa) * 3);
  }
}

void drawContours(const Tile &t, const View &v) {
  for (uint32_t q = 0; q < t.contours.n && !aborted(); q++) {
    featTick();
    const Feat &f = t.contours.f[q];
    if (f.type != 2) continue;
    int nR;
    float x0, y0, x1, y1;
    const int np = decodeGeom(t, f, v, nR, x0, y0, x1, y1);
    if (np < 2 || !visible(x0, y0, x1, y1, 2)) continue;
    for (int r = 0; r < nR; r++) thinLine(s_ring[r], r + 1 < nR ? s_ring[r + 1] : np, f.kind == 2 ? 1.9f : 1.1f, f.kind == 2 ? C_CONTOUR_IDX : C_CONTOUR);
  }
}

void drawTrails(const Tile &t, const View &v, int pass, float sc) {                    // pass 0: dark edge, 1: white, 2: the colour
  static const float WIDTH[3] = { 8.5f, 6.2f, 3.0f };
  const float wd = WIDTH[pass] * fmaxf(sc, 0.75f);
  for (uint32_t q = 0; q < t.trails.n && !aborted(); q++) {
    featTick();
    const Feat &f = t.trails.f[q];
    if (f.type != 2 || !f.kind) continue;
    int nR;
    float x0, y0, x1, y1;
    const int np = decodeGeom(t, f, v, nR, x0, y0, x1, y1);
    if (np < 2 || !visible(x0, y0, x1, y1, wd)) continue;
    for (int r = 0; r < nR; r++) thickLine(s_ring[r], r + 1 < nR ? s_ring[r + 1] : np, wd, pass == 0 ? C_CASE : pass == 1 ? C_MARK : TRAIL_COL[f.kind]);
  }
}

// Opens / closes the outdoor file when that was asked for (render task, between frames): the cached tiles are of the other map
void applyOutdoor() {
  if (s_outWant == s_outdoor || (s_outWant && s_outErr)) return;
  for (int i = 0; i < CACHE_N; i++) dropSlot(s_cache[i]);
  s_outdoor = s_outWant && MapTiles::openOverlay(OUTDOOR_FILE);
  if (s_outWant && !s_outdoor) s_outErr = true;
  if (!s_outWant) MapTiles::openOverlay(nullptr);
}

bool renderFrame(const MapRender::Req &rq) {
  applyOutdoor();
  const float zoom = constrain(rq.zoom, ZMIN, ZMAX);
  const int tz = tzFor(zoom);
  const float scale = 256.0f * powf(2.0f, zoom - tz);               // pixels per tile
  const float pw = W / 2.0f, ph = rq.headingUp ? H / 2.0f + MapRender::AHEAD_Y : H / 2.0f;   // where the requested position is drawn
  const float phi = rq.headingUp ? -rq.heading * (float)M_PI / 180.0f : 0.0f;   // map rotation (heading up)
  const float cs = cosf(phi), sn = sinf(phi);
  double fx, fy;
  lonlatToTile(rq.lon, rq.lat, tz, fx, fy);
  // tiles under the (possibly rotated) picture: bounding box of the 4 corners in tile space
  float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
  for (int c = 0; c < 4; c++) {
    const float dX = (c & 1 ? W : 0) - pw, dY = (c & 2 ? H : 0) - ph;
    const float wx = dX * cs + dY * sn, wy = -dX * sn + dY * cs;    // inverse rotation
    minX = fminf(minX, wx); maxX = fmaxf(maxX, wx); minY = fminf(minY, wy); maxY = fmaxf(maxY, wy);
  }
  const int tx0 = (int)floor(fx + minX / scale), tx1 = (int)floor(fx + maxX / scale);
  const int ty0 = (int)floor(fy + minY / scale), ty1 = (int)floor(fy + maxY / scale);
  // Heading up the box around the turned picture has corners the picture never touches (up to 36 tiles, ~20 needed)
  auto touches = [&](int tx, int ty) {
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (int c = 0; c < 4; c++) {
      const float wx = (float)((tx + (c & 1) - fx) * scale), wy = (float)((ty + (c >> 1) - fy) * scale);
      const float x = pw + wx * cs - wy * sn, y = ph + wx * sn + wy * cs;
      x0 = fminf(x0, x); x1 = fmaxf(x1, x); y0 = fminf(y0, y); y1 = fmaxf(y1, y);
    }
    return x1 >= 0 && x0 <= W && y1 >= 0 && y0 <= H;
  };
  s_wantBuildings = zoom >= 15.0f;

  s_cv = s_img[s_back];
  s_sleeps = 0;
  const uint32_t tc = millis();
  for (int y = 0; y < H; y++) { uint16_t *row = s_cv + y * W; for (int x = 0; x < W; x++) row[x] = C_BG; throttle(W); }
  s_clearMs = millis() - tc;
  const uint32_t tt = millis();
  int nt = 0;
  const uint32_t miss0 = s_misses;
  for (int ty = ty0; ty <= ty1; ty++)
    for (int tx = tx0; tx <= tx1; tx++) {
      if (nt >= MAX_TILES || !touches(tx, ty)) continue;
      const uint32_t m0 = s_misses;
      if (Tile *t = cachedTile(tz, tx, ty)) s_use[nt++] = t;
      if (aborted()) { endFrame(); return false; }   // superseded / closing (the tiles read so far stay cached)
      if (s_misses != m0) vTaskDelay(1);
    }
  s_lastMisses = s_misses - miss0;
  s_tilesMs = millis() - tt;
  const float sc = fmaxf(0.6f, powf(2.0f, zoom - 15.5f));
  auto view = [&](const Tile &t) {
    const float k = scale / 4096.0f;
    const float wx0 = (float)((t.tx - fx) * scale), wy0 = (float)((t.ty - fy) * scale);
    View v;
    v.ax = pw + wx0 * cs - wy0 * sn;
    v.ay = ph + wx0 * sn + wy0 * cs;
    v.m00 = k * cs; v.m01 = -k * sn; v.m10 = k * sn; v.m11 = k * cs;
    return v;
  };

  for (int i = 0; i < nt; i++) drawPolys((*s_use[i]), (*s_use[i]).earth, view((*s_use[i])), 0);
  for (int i = 0; i < nt; i++) { drawPolys((*s_use[i]), (*s_use[i]).landcover, view((*s_use[i])), 1); drawPolys((*s_use[i]), (*s_use[i]).landuse, view((*s_use[i])), 1); }
  for (int i = 0; i < nt; i++) { drawPolys((*s_use[i]), (*s_use[i]).water, view((*s_use[i])), 2); if (!s_outdoor) drawWaterLines((*s_use[i]), view((*s_use[i])), sc, C_WATER); }
  s_reliefMs = s_contourMs = s_trailMs = 0;
  if (s_outdoor) {
    const uint32_t t0 = millis();
    for (int i = 0; i < nt; i++) { drawRelief(*s_use[i], view(*s_use[i])); if (aborted()) { endFrame(); return false; } }
    for (int i = 0; i < nt; i++) drawWaterLines(*s_use[i], view(*s_use[i]), sc, C_STREAM);
    s_reliefMs = millis() - t0;
  }
  vTaskDelay(1);
  if (aborted()) { endFrame(); return false; }
  if (zoom >= 15.0f) for (int i = 0; i < nt; i++) drawPolys((*s_use[i]), (*s_use[i]).buildings, view((*s_use[i])), 3);
  vTaskDelay(1);
  if (s_outdoor) {
    const uint32_t t0 = millis();
    for (int i = 0; i < nt; i++) drawContours(*s_use[i], view(*s_use[i]));
    s_contourMs = millis() - t0;
    vTaskDelay(1);
  }
  for (int ki = 0; ki < R_COUNT; ki++) {
    const int kind = ROAD_ORDER[ki];
    for (int casing = 1; casing >= 0; casing--)
      for (int i = 0; i < nt; i++) drawRoads((*s_use[i]), view((*s_use[i])), kind, casing, sc);
    vTaskDelay(1);
    if (aborted()) { endFrame(); return false; }
  }
  if (s_outdoor) {
    const uint32_t t0 = millis();
    for (int pass = 0; pass < 3; pass++) for (int i = 0; i < nt; i++) drawTrails(*s_use[i], view(*s_use[i]), pass, sc);
    s_trailMs = millis() - t0;
    vTaskDelay(1);
    if (aborted()) { endFrame(); return false; }
  }
  // overlays: the route being followed (blue), then the trip (lime) on top
  auto overlay = [&](const float *srcLat, const float *srcLon, const int &srcN, float *copy, float wd, uint16_t col) {
    int n;
    portENTER_CRITICAL(&s_mux);
    n = srcN;
    if (n >= 2) { memcpy(copy, srcLat, sizeof(float) * n); memcpy(copy + MAX_TRACK, srcLon, sizeof(float) * n); }
    portEXIT_CRITICAL(&s_mux);
    if (n < 2) return;
    for (int i = 0; i < n; i++) {
      double px, py;
      lonlatToTile(copy[MAX_TRACK + i], copy[i], tz, px, py);
      const float wx = (float)((px - fx) * scale), wy = (float)((py - fy) * scale);
      s_sx[i] = pw + wx * cs - wy * sn;
      s_sy[i] = ph + wx * sn + wy * cs;
    }
    thickLine(0, n, (wd + 6.0f) * sc, C_BG);
    thickLine(0, n, wd * sc, col);
  };
  overlay(s_rtLat, s_rtLon, s_rtN, s_rtCopy, 7.0f, rgb(77, 163, 255));
  overlay(s_trkLat, s_trkLon, s_trkN, s_trkCopy, 9.0f, rgb(184, 243, 74));
  if (aborted()) { endFrame(); return false; }
  {
    View views[MAX_TILES];
    for (int i = 0; i < nt; i++) views[i] = view((*s_use[i]));
    const uint32_t tl = millis();
    s_nBox = s_nName = 0;
    // pins (saved places, the destination) first: their names have priority over the map's
    int np;
    portENTER_CRITICAL(&s_mux);
    np = s_pinN;
    if (np) memcpy(s_pinCopy, s_pins, sizeof(MapRender::Pin) * np);
    portEXIT_CRITICAL(&s_mux);
    for (int pass = 0; pass < 2; pass++)                             // the destination last = on top
      for (int i = 0; i < np; i++) {
        const MapRender::Pin &p = s_pinCopy[i];
        if ((p.kind == MapRender::PIN_DEST) != (pass == 1)) continue;
        double px, py;
        lonlatToTile(p.lon, p.lat, tz, px, py);
        const float wx = (float)((px - fx) * scale), wy = (float)((py - fy) * scale);
        drawPin(pw + wx * cs - wy * sn, ph + wx * sn + wy * cs, p);
      }
    drawLabels(zoom, views, nt);
    if (s_outdoor) drawHeights(views, nt);
    s_labelMs = millis() - tl;
    s_labels = s_nBox;
  }
  s_lastTiles = nt;
  endFrame();
  return !aborted();                       // never hand out half a picture
}

void task(void *) {
  s_outdoor = false;
  // MapTiles::open() and the inflate in MapTiles::get() need a big stack (the ROM decompressor keeps ~11 KB on it)
  s_mapOk = MapTiles::open(s_path);
  if (!s_mapOk) s_err = MapTiles::lastError();
  while (s_run && s_mapOk) {
    if (!s_haveWant) { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50)); continue; }
    if (s_readyIdx >= 0) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }   // not taken yet: the free buffer is still on the screen
    MapRender::Req rq;
    portENTER_CRITICAL(&s_mux);
    rq = s_want;
    s_haveWant = false;
    portEXIT_CRITICAL(&s_mux);
    s_busy = true;
    s_err = "";
    const uint32_t t0 = millis();
    if (renderFrame(rq)) {
      s_lastMs = millis() - t0;
      portENTER_CRITICAL(&s_mux);
      s_readyIdx = s_back;
      s_readyReq = rq;
      s_back ^= 1;
      s_frames++;
      portEXIT_CRITICAL(&s_mux);
    }
    s_busy = false;
  }
  s_taskDone = true;
  for (;;) vTaskDelay(pdMS_TO_TICKS(1000));          // end() deletes this task (its stack is PSRAM: vTaskDeleteWithCaps)
}

}  // namespace

bool MapRender::begin(const char *path) {
  if (s_run || !s_taskDone) return true;
  strlcpy(s_path, path, sizeof(s_path));
  s_err = "";
  s_mapOk = false;
  s_img[0] = (uint16_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_img[1] = (uint16_t *)heap_caps_malloc(W * H * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s_cache = (Slot *)heap_caps_malloc(sizeof(Slot) * CACHE_N, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (s_cache) for (int i = 0; i < CACHE_N; i++) new (&s_cache[i]) Slot();
  s_hits = s_misses = 0;
  s_sx = (float *)psRaw(sizeof(float) * MAX_PTS); s_sy = (float *)psRaw(sizeof(float) * MAX_PTS);
  s_ring = (int *)ps(sizeof(int) * (MAX_RINGS + 1));
  s_edges = (Edge *)psRaw(sizeof(Edge) * MAX_EDGES);
  s_act = (int *)psRaw(sizeof(int) * MAX_EDGES);
  s_xs = (float *)psRaw(sizeof(float) * MAX_EDGES);
  s_tmpFeat = (uint32_t *)psRaw(sizeof(uint32_t) * 2 * MAX_TMP);
  s_tmpVal = (uint32_t *)psRaw(sizeof(uint32_t) * 2 * MAX_TMP);
  s_trkLat = (float *)ps(sizeof(float) * MAX_TRACK * 4);
  s_trkLon = s_trkLat + MAX_TRACK;
  s_trkCopy = s_trkLat + 2 * MAX_TRACK;
  s_trkN = 0;
  s_rtLat = (float *)ps(sizeof(float) * MAX_TRACK * 4);
  s_rtLon = s_rtLat ? s_rtLat + MAX_TRACK : nullptr;
  s_rtCopy = s_rtLat ? s_rtLat + 2 * MAX_TRACK : nullptr;
  s_rtN = 0;
  s_pins = (MapRender::Pin *)ps(sizeof(MapRender::Pin) * MAX_PINS * 2);
  s_box = (float (*)[4])ps(sizeof(float) * 4 * MAX_BOX);
  s_namePos = (float (*)[2])ps(sizeof(float) * 2 * MAX_BOX);
  s_nameHash = (uint32_t *)ps(sizeof(uint32_t) * MAX_BOX);
  s_pinCopy = s_pins ? s_pins + MAX_PINS : nullptr;
  s_pinN = 0;
  if (!s_rtLat || !s_pins || !s_box || !s_namePos || !s_nameHash || !s_img[0] || !s_img[1] || !s_cache || !s_sx || !s_sy || !s_ring || !s_edges || !s_act || !s_xs || !s_tmpFeat || !s_tmpVal || !s_trkLat) {
    s_err = "out of memory";
    end();
    return false;
  }
  s_back = 0; s_readyIdx = -1; s_haveWant = false; s_frames = 0;
  s_run = true;
  s_taskDone = false;
  if (xTaskCreatePinnedToCoreWithCaps(task, "map", 32768, nullptr, 1, &s_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
    s_run = false; s_taskDone = true;
    s_err = "no task";
    end();
    return false;
  }
  return true;
}

void MapRender::end() {
  s_run = false;
  for (int i = 0; i < 200 && !s_taskDone; i++) vTaskDelay(pdMS_TO_TICKS(50));   // up to 10 s: a frame may be running
  if (s_task) { vTaskDeleteWithCaps(s_task); s_task = nullptr; }
  if (s_cache) { for (int i = 0; i < CACHE_N; i++) dropSlot(s_cache[i]); heap_caps_free(s_cache); s_cache = nullptr; }
  void **all[] = { (void **)&s_img[0], (void **)&s_img[1], (void **)&s_sx, (void **)&s_sy, (void **)&s_ring,
                   (void **)&s_edges, (void **)&s_act, (void **)&s_xs, (void **)&s_tmpFeat, (void **)&s_tmpVal, (void **)&s_trkLat,
                   (void **)&s_rtLat, (void **)&s_pins, (void **)&s_box, (void **)&s_namePos, (void **)&s_nameHash };
  for (void **p : all) { if (*p) heap_caps_free(*p); *p = nullptr; }
  s_trkN = s_rtN = s_pinN = 0;
  s_trkLon = s_trkCopy = s_rtLon = s_rtCopy = nullptr;
  s_pinCopy = nullptr;
  MapTiles::close();
  s_mapOk = false;
  s_readyIdx = -1;
}

bool MapRender::running() { return s_run && !s_taskDone; }

void MapRender::request(const Req &r) {
  portENTER_CRITICAL(&s_mux);
  s_want = r;
  s_want.seq = ++s_seq;
  s_haveWant = true;
  portEXIT_CRITICAL(&s_mux);
  if (s_task) xTaskNotifyGive(s_task);
}

bool MapRender::poll(const uint16_t **frame, Req *rendered) {
  bool got = false;
  portENTER_CRITICAL(&s_mux);
  if (s_readyIdx >= 0) {
    *frame = s_img[s_readyIdx];
    *rendered = s_readyReq;
    s_readyIdx = -1;
    got = true;
  }
  portEXIT_CRITICAL(&s_mux);
  return got;
}

MapRender::Status MapRender::status() {
  return { s_busy || s_haveWant, s_mapOk, s_err, s_lastMs, s_lastTiles, s_frames,
           s_task ? (uint32_t)uxTaskGetStackHighWaterMark(s_task) : 0, s_labelMs, s_labels, s_tilesMs, s_clearMs, s_sleeps,
           s_cache ? (uint32_t)(cacheBytes() >> 10) : 0, s_hits, s_misses, s_lastMisses, s_reliefMs, s_contourMs, s_trailMs };
}

void MapRender::setOutdoor(bool on) { s_outErr = false; s_outWant = on; }
bool MapRender::outdoorError() { return s_outWant && s_outErr; }

void MapRender::setYield(bool on) { s_yield = on; }

void MapRender::tune(int slicePx, int featN) {
  if (slicePx >= 0) s_slice = slicePx;
  if (featN >= 0) s_featN = featN;
  Serial.printf("[MAP] tune: sleep a tick every %d pixels drawn, every %d features\n", s_slice, s_featN);
}

void MapRender::setTrack(const float *lat, const float *lon, int n) {
  n = constrain(n, 0, MAX_TRACK);
  if (!s_trkLat) return;
  portENTER_CRITICAL(&s_mux);
  if (n) { memcpy(s_trkLat, lat, sizeof(float) * n); memcpy(s_trkLon, lon, sizeof(float) * n); }
  s_trkN = n;
  portEXIT_CRITICAL(&s_mux);
}

void MapRender::setRoute(const float *lat, const float *lon, int n) {
  n = constrain(n, 0, MAX_TRACK);
  if (!s_rtLat) return;
  portENTER_CRITICAL(&s_mux);
  if (n) { memcpy(s_rtLat, lat, sizeof(float) * n); memcpy(s_rtLon, lon, sizeof(float) * n); }
  s_rtN = n;
  portEXIT_CRITICAL(&s_mux);
}

void MapRender::setPins(const Pin *pins, int n) {
  n = constrain(n, 0, MAX_PINS);
  if (!s_pins) return;
  portENTER_CRITICAL(&s_mux);
  if (n) memcpy(s_pins, pins, sizeof(Pin) * n);
  s_pinN = n;
  portEXIT_CRITICAL(&s_mux);
}

void MapRender::positionOfPixel(const Req &c, int x, int y, double &lon, double &lat) {
  const float zoom = constrain(c.zoom, ZMIN, ZMAX);
  const int tz = tzFor(zoom);
  const double scale = 256.0 * pow(2.0, zoom - tz);
  double cx, cy;
  lonlatToTile(c.lon, c.lat, tz, cx, cy);
  const double pw = W / 2.0, ph = c.headingUp ? H / 2.0 + AHEAD_Y : H / 2.0;
  const double phi = c.headingUp ? -c.heading * M_PI / 180.0 : 0.0;
  const double dX = x - pw, dY = y - ph;
  const double wx = dX * cos(phi) + dY * sin(phi), wy = -dX * sin(phi) + dY * cos(phi);   // inverse rotation
  const double n = (double)(1 << tz), tx = cx + wx / scale, ty = cy + wy / scale;
  lon = tx / n * 360.0 - 180.0;
  lat = atan(sinh(M_PI * (1.0 - 2.0 * ty / n))) * 180.0 / M_PI;
}

void MapRender::positionAt(const Req &c, int dx, int dy, double &lon, double &lat) {   // north-up pictures: dx, dy from the picture centre
  const float zoom = constrain(c.zoom, ZMIN, ZMAX);
  const int tz = tzFor(zoom);
  const double scale = 256.0 * pow(2.0, zoom - tz);
  double cx, cy;
  lonlatToTile(c.lon, c.lat, tz, cx, cy);
  const double n = (double)(1 << tz), x = cx + dx / scale, y = cy + dy / scale;
  lon = x / n * 360.0 - 180.0;
  lat = atan(sinh(M_PI * (1.0 - 2.0 * y / n))) * 180.0 / M_PI;
}

double MapRender::metersPerPixel(double lat, float zoom) {
  return 156543.03392 * cos(lat * M_PI / 180.0) / pow(2.0, (double)zoom);
}

void MapRender::pixelOf(const Req &c, double lon, double lat, int &x, int &y) {
  const float zoom = constrain(c.zoom, ZMIN, ZMAX);
  const int tz = tzFor(zoom);
  const double scale = 256.0 * pow(2.0, zoom - tz);
  double cx, cy, px, py;
  lonlatToTile(c.lon, c.lat, tz, cx, cy);
  lonlatToTile(lon, lat, tz, px, py);
  const float pw = W / 2.0f, ph = c.headingUp ? H / 2.0f + AHEAD_Y : H / 2.0f;
  const float phi = c.headingUp ? -c.heading * (float)M_PI / 180.0f : 0.0f;
  const double wx = (px - cx) * scale, wy = (py - cy) * scale;
  x = (int)lround(pw + wx * cos(phi) - wy * sin(phi));
  y = (int)lround(ph + wx * sin(phi) + wy * cos(phi));
}
