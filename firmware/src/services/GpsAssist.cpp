#include "GpsAssist.h"

#include <esp_heap_caps.h>
#include <esp_rom_crc.h>
#include <sys/time.h>

#include "../../config.h"
#include "../GpsLink.h"
#include "../SdLog.h"
#include "GpsConfig.h"
#include "Location.h"
#include "Settings.h"
#include "TimeService.h"
#include "WifiService.h"

namespace {

constexpr const char *FILE_PATH = "/system/gps-orbits.bin";
constexpr uint32_t MAGIC = 0x3142444E;                    // "NDB1"
constexpr size_t MAX_BYTES = 48 * 1024;                   // [length u8][payload] per database entry
constexpr uint16_t MAX_ENTRY = 164;                       // manual: largest MGA-DBD payload
constexpr uint32_t REPLY_MS = 1200, DUMP_SILENCE_MS = 5000, CLOCK_WAIT_MS = 6000, ACK_WAIT_MS = 1500;
constexpr uint32_t SAVE_FIRST_MS = 15000, SAVE_EARLY_MS = 45000, SAVE_EVERY_MS = 300000, SAVE_NOFIX_MS = 60000;   // a save takes ~2 s
constexpr uint32_t EARLY_MS = 180000;                     // the first minutes of a fix bring most of the orbits
constexpr uint32_t POS_ACC_CM = 100UL * 1000 * 100;       // the device may have travelled: 100 km
constexpr int MAX_OUTSTANDING = 3;                        // entries sent but not acknowledged yet

constexpr uint8_t CLS_CFG = 0x06, CFG_MSG = 0x01, CFG_RST = 0x04, CFG_NAVX5 = 0x23;
constexpr uint8_t CLS_MGA = 0x13, MGA_INI = 0x40, MGA_ACK = 0x60, MGA_DBD = 0x80;

struct Header { uint32_t magic, bytes, entries, crc; int64_t savedAt; double lat, lon; float alt; uint32_t reserved; };

enum class St : uint8_t { WaitConfig, Setup, GsvRepair, WaitClock, Sending, Ready, SaveGsvOff, SaveDump, SaveGsvOn };
const char *const ST_NAMES[] = { "waiting for the module settings", "switching on", "switching on", "waiting for the clock", "sending",
                                 "ready", "saving", "saving", "saving" };

GpsLink *s_link = nullptr;
SdLog *s_sd = nullptr;
St s_st = St::WaitConfig;
uint32_t s_stMs = 0;                                      // when the state was entered
uint32_t s_banners = 0;

// one CFG message waiting for its ACK
struct { uint8_t cls, id; bool sent, done, ok; uint32_t ms; int tries; } s_cfg = {};

uint8_t *s_buf = nullptr;                                 // PSRAM, only while saving / sending
size_t s_len = 0, s_pos = 0;
uint32_t s_entries = 0;                                   // in s_buf
Header s_hdr = {};
int s_sent = 0, s_accepted = 0, s_refused = 0, s_iniOk = 0;
uint8_t s_refusal = 0;                                    // infoCode of the last refusal
uint32_t s_lastSendMs = 0, s_lastRxMs = 0;
bool s_dumpDone = false, s_timeSent = false, s_resend = false, s_overflow = false;
uint32_t s_dumpCount = 0;

uint32_t s_nextSave = 0;                                  // millis(), 0 = not planned
int s_saves = 0, s_dumpFails = 0;
bool s_writing = false, s_testMode = false, s_testRun = false, s_testAided = false, s_testLost = false, s_haveFile = false, s_firstFixSeen = false, s_replaySeen = false;
uint32_t s_testMs = 0, s_fixSince = 0;                    // s_fixSince: millis(), 0 = no fix
String s_last = "nothing sent yet", s_lastSave = "not saved yet";

void enter(St st) { s_st = st; s_stMs = millis(); s_cfg = {}; }

void dropBuffer() { if (s_buf) { heap_caps_free(s_buf); s_buf = nullptr; } s_len = s_pos = 0; s_entries = 0; }

bool needBuffer() {
  dropBuffer();
  s_buf = (uint8_t *)heap_caps_malloc(MAX_BYTES, MALLOC_CAP_SPIRAM);
  return s_buf;
}

// Sends one CFG message and waits for its ACK. 0 = pending, 1 = acknowledged, -1 = refused / no answer.
int runCfg(uint8_t id, const uint8_t *d, uint16_t len) {
  if (s_cfg.done) return s_cfg.ok ? 1 : -1;
  if (s_cfg.sent && millis() - s_cfg.ms < REPLY_MS) return 0;
  if (s_cfg.tries++ >= 2) return -1;
  s_cfg.cls = CLS_CFG; s_cfg.id = id; s_cfg.ms = millis(); s_cfg.sent = true;
  return *s_link->sendUbxOnce(GPS_TX_TEST_PIN, CLS_CFG, id, d, len) ? -1 : 0;
}

int runNavx5() {                                          // AssistNow Autonomous on, assistance messages acknowledged
  uint8_t d[40] = {};
  d[0] = 2;                                               // message version (protocol 18)
  d[3] = 0x44;                                            // mask1: ackAid (bit 10), aop (bit 14) - nothing else changes
  d[17] = 1;                                              // ackAiding
  d[27] = 1;                                              // aopCfg: useAOP
  return runCfg(CFG_NAVX5, d, sizeof(d));
}

int runGsv(bool on) { const uint8_t d[3] = { 0xF0, 0x03, (uint8_t)on }; return runCfg(CFG_MSG, d, sizeof(d)); }

void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = v >> (8 * i); }

bool loadFile() {
  s_sd->recoverFile(FILE_PATH);
  if (s_sd->readChunk(FILE_PATH, 0, (uint8_t *)&s_hdr, sizeof(s_hdr)) != (int)sizeof(s_hdr)) return false;
  if (s_hdr.magic != MAGIC || !s_hdr.bytes || s_hdr.bytes > MAX_BYTES || !needBuffer()) return false;
  if (s_sd->readChunk(FILE_PATH, sizeof(s_hdr), s_buf, s_hdr.bytes) != (int)s_hdr.bytes ||
      esp_rom_crc32_le(0, s_buf, s_hdr.bytes) != s_hdr.crc) { dropBuffer(); return false; }
  s_len = s_hdr.bytes;
  s_entries = s_hdr.entries;
  return true;
}

void sendTime() {
  timeval tv;
  gettimeofday(&tv, nullptr);
  struct tm t;
  gmtime_r(&tv.tv_sec, &t);
  uint8_t d[24] = {};
  d[0] = 0x10;
  d[3] = 0x80;                                            // leap seconds: unknown
  d[4] = (t.tm_year + 1900) & 0xFF; d[5] = (t.tm_year + 1900) >> 8;
  d[6] = t.tm_mon + 1; d[7] = t.tm_mday; d[8] = t.tm_hour; d[9] = t.tm_min; d[10] = min(t.tm_sec, 59);
  put32(d + 12, tv.tv_usec * 1000UL);
  d[16] = 3;                                              // accuracy 3 s (the clock follows GPS / NTP within 2 s)
  s_link->txQueue(CLS_MGA, MGA_INI, d, sizeof(d));
}

void sendPosition() {
  uint8_t d[20] = {};
  d[0] = 0x01;
  put32(d + 4, (uint32_t)(int32_t)lround(s_hdr.lat * 1e7));
  put32(d + 8, (uint32_t)(int32_t)lround(s_hdr.lon * 1e7));
  put32(d + 12, (uint32_t)(int32_t)lround(s_hdr.alt * 100.0));
  put32(d + 16, POS_ACC_CM);
  s_link->txQueue(CLS_MGA, MGA_INI, d, sizeof(d));
}

void toReady() { dropBuffer(); enter(St::Ready); }

void beginSending() {
  s_resend = false;
  if (Location::snapshot().fix && !s_testRun) { s_last = "not needed: the module kept its fix"; toReady(); return; }
  s_haveFile = loadFile();
  if (!s_haveFile) {                                      // nothing saved yet: time and last position help a little
    s_hdr = {};
    Settings::lastPos(s_hdr.lat, s_hdr.lon);
  }
  const char *err = s_link->txBegin(GPS_TX_TEST_PIN);
  if (*err) { s_last = String("not sent: ") + err; toReady(); return; }
  s_sent = s_accepted = s_refused = s_iniOk = 0;
  s_refusal = 0;
  const GpsData d = Location::snapshot();
  s_timeSent = TimeService::valid() && (s_testRun || !(d.timeValid && d.dateValid && d.year >= 2024));
  if (s_timeSent) sendTime();
  if (s_hdr.lat || s_hdr.lon) sendPosition();
  s_lastSendMs = millis();
  enter(St::Sending);
}

void endSending() {
  s_link->txEnd();
  char age[24] = "age unknown", b[200];
  if (TimeService::valid() && s_hdr.savedAt > 0) snprintf(age, sizeof(age), "%.1f h old", (time(nullptr) - s_hdr.savedAt) / 3600.0);
  snprintf(b, sizeof(b), "%d of %u saved entries sent (%s, %s) in %u ms, accepted %d, refused %d (reason %u), time/position accepted %d", s_sent,
           (unsigned)s_entries, s_haveFile ? age : "no file", s_timeSent ? "with the time" : "without the time", (unsigned)(millis() - s_stMs), s_accepted, s_refused, (unsigned)s_refusal, s_iniOk);
  s_last = b;
  Serial.printf("[GPSAID] %s\n", b);
  s_sd->line((String("# GPS start data: ") + b).c_str());
  s_resend = s_refused && s_refusal == 1 && !TimeService::valid();   // the module did not know the time yet: again once the clock is set
  toReady();
}

void updateSending() {
  const uint32_t now = millis();
  const int open = s_sent - s_accepted - s_refused;
  if (s_pos < s_len) {
    if (open >= MAX_OUTSTANDING && now - s_lastSendMs < ACK_WAIT_MS) return;
    const uint8_t n = s_buf[s_pos];
    if (s_pos + 1 + n > s_len) { s_pos = s_len; return; }
    if (!s_link->txQueue(CLS_MGA, MGA_DBD, s_buf + s_pos + 1, n)) return;   // TX buffer full
    s_pos += 1 + n;
    s_sent++;
    s_lastSendMs = now;
    return;
  }
  if (!s_link->txDone()) return;
  if ((s_len && open <= 0) || now - s_lastSendMs > ACK_WAIT_MS) endSending();
}

void finishDump() {
  const bool ok = s_dumpDone && !s_overflow && s_entries && s_entries == s_dumpCount;
  char b[120];
  const GpsData d = Location::snapshot();
  if (ok && !Location::replaying()) {
    Header h = {};
    h.magic = MAGIC; h.bytes = s_len; h.entries = s_entries; h.crc = esp_rom_crc32_le(0, s_buf, s_len);
    h.savedAt = TimeService::valid() ? time(nullptr) : 0;
    if (d.fix) { h.lat = d.lat; h.lon = d.lng; h.alt = d.altValid ? d.altM : 0; }
    else { h.lat = s_hdr.lat; h.lon = s_hdr.lon; h.alt = s_hdr.alt; }   // no fix yet: the position saved before
    s_hdr = h;
    String f;
    const bool built = f.reserve(sizeof(h) + s_len) && f.concat((const uint8_t *)&h, sizeof(h)) && f.concat(s_buf, s_len);
    s_writing = built && s_sd->writeFileAsync(FILE_PATH, f);
    snprintf(b, sizeof(b), "%u entries, %u bytes in %u ms%s", (unsigned)s_entries, (unsigned)s_len, (unsigned)(millis() - s_stMs),
             s_writing ? "" : " - the card was busy");
    if (s_writing) { s_saves++; s_dumpFails = 0; }
  } else {
    snprintf(b, sizeof(b), "incomplete: %u of %u entries%s", (unsigned)s_entries, (unsigned)s_dumpCount, s_dumpDone ? "" : ", no end mark");
    s_writing = false;
  }
  s_lastSave = b;
  Serial.printf("[GPSAID] save: %s\n", b);
  s_sd->line((String("# GPS save: ") + b).c_str());
  if (!s_writing) s_dumpFails++;
  s_nextSave = (millis() + (s_writing ? (!d.fix ? SAVE_NOFIX_MS : millis() - s_fixSince < EARLY_MS ? SAVE_EARLY_MS : SAVE_EVERY_MS) : s_dumpFails < 3 ? 60000 : SAVE_EVERY_MS)) | 1;
  dropBuffer();
  enter(St::SaveGsvOn);
}

bool moduleReady() { return GpsConfig::settled() && GpsConfig::state() == GpsConfig::State::Applied && s_link->linkUp(GPS_LINK_TIMEOUT_MS); }

// Only when the saved data is in the module already (else a poorer database would replace it) and the time is known.
bool canSaveWithoutFix(const GpsData &d) {
  return d.timeValid && d.dateValid && d.year >= 2024 && (s_accepted > 0 || !s_haveFile);
}

void trackFix(const GpsData &d) {
  if (Location::replaying()) { s_replaySeen = true; s_fixSince = 0; return; }
  if (!d.fix) {
    s_fixSince = 0;
    s_testLost = true;
    // Weak signals: what the module has collected so far is worth keeping even without a fix.
    if (!s_testMode && !s_nextSave && canSaveWithoutFix(d)) s_nextSave = (millis() + SAVE_NOFIX_MS) | 1;
    return;
  }
  if (!s_fixSince) {
    s_fixSince = millis() | 1;
    const uint32_t at = (s_fixSince + SAVE_FIRST_MS) | 1;
    if (!s_testMode && (!s_nextSave || (int32_t)(s_nextSave - at) > 0)) s_nextSave = at;
  }
  char b[300];
  if (!s_firstFixSeen && !s_replaySeen) {
    s_firstFixSeen = true;
    snprintf(b, sizeof(b), "first fix %.1f s after the start; start data: %s", d.ttffMs / 1000.0, s_last.c_str());
    Serial.printf("[GPSAID] %s\n", b);
    s_sd->line((String("# GPS ") + b).c_str());
  }
  if (s_testRun && s_testLost && millis() - s_testMs > 1500) {
    s_testRun = false;
    snprintf(b, sizeof(b), "test (%s): fix after %.1f s, %u satellites, HDOP %.1f", s_testAided ? "with start data" : "from nothing",
             (millis() - s_testMs) / 1000.0, (unsigned)d.satsUsed, d.hdop);
    Serial.printf("[GPSAID] %s\n", b);
    s_sd->line((String("# GPS ") + b).c_str());
  }
}

}  // namespace

void GpsAssist::begin(GpsLink &link, SdLog &sd) {
  s_link = &link;
  s_sd = &sd;
  s_banners = link.stats().banners;
}

void GpsAssist::onAck(uint8_t cls, uint8_t id, bool ok) {
  if (s_cfg.sent && !s_cfg.done && cls == s_cfg.cls && id == s_cfg.id) { s_cfg.done = true; s_cfg.ok = ok; }
}

void GpsAssist::onMga(uint8_t id, const uint8_t *p, uint16_t len) {
  if (id == MGA_DBD && s_st == St::SaveDump) {
    s_lastRxMs = millis();
    if (!s_buf || len > MAX_ENTRY || s_len + 1 + len > MAX_BYTES) { s_overflow = true; return; }
    s_buf[s_len] = len;
    memcpy(s_buf + s_len + 1, p, len);
    s_len += 1 + len;
    s_entries++;
  } else if (id == MGA_ACK && len >= 8 && p[3] == MGA_INI) {
    if (p[0] == 1) s_iniOk++;
    else Serial.printf("[GPSAID] time/position refused (type %02X, reason %u)\n", p[4], (unsigned)p[2]);
  } else if (id == MGA_ACK && len >= 8 && p[3] == MGA_DBD) {
    if (s_st == St::SaveDump) {                           // end of the dump: how many entries were sent
      s_dumpCount = p[4] | (p[5] << 8) | ((uint32_t)p[6] << 16) | ((uint32_t)p[7] << 24);
      s_dumpDone = true;
    } else if (s_st == St::Sending) {
      if (p[0] == 1) s_accepted++;
      else { s_refused++; s_refusal = p[2]; }
    }
  }
}

void GpsAssist::update() {
  if (!s_link || !s_sd) return;
  const uint32_t now = millis();
  const GpsData d = Location::snapshot();
  trackFix(d);
  if (s_writing && !s_sd->writingAsync()) {
    s_writing = false;
    if (s_sd->asyncWriteFailed()) { s_lastSave += " - writing to the card failed"; Serial.println("[GPSAID] save: writing to the card failed"); }
  }

  // The module restarted, or GpsConfig talks to it: start over once it is done.
  if (s_link->stats().banners != s_banners || (s_st != St::WaitConfig && !moduleReady())) {
    s_banners = s_link->stats().banners;
    if (s_st == St::Sending) s_link->txEnd();
    dropBuffer();
    enter(St::WaitConfig);
    return;
  }

  switch (s_st) {
    case St::WaitConfig:
      if (moduleReady()) enter(St::Setup);
      break;
    case St::Setup: {
      const int r = runNavx5();
      if (r < 0) Serial.println("[GPSAID] the module did not accept CFG-NAVX5: orbits are not extended");
      if (r) enter(St::GsvRepair);
      break;
    }
    case St::GsvRepair:                                   // NAV-1 may have restarted in the middle of a save
      if (runGsv(true)) enter(St::WaitClock);
      break;
    case St::WaitClock: {                                 // worth a few seconds only if Wi-Fi can bring the time
      const bool hope = WifiService::hasSavedNetwork() && WifiService::state() != WifiService::State::Off;
      if (s_testRun && !s_testAided) toReady();
      else if (TimeService::valid() || !hope || now - s_stMs > CLOCK_WAIT_MS) beginSending();
      break;
    }
    case St::Sending:
      updateSending();
      break;
    case St::Ready:
      if (s_resend && TimeService::valid()) {
        if (d.fix) s_resend = false; else beginSending();
        break;
      }
      if (s_nextSave && (int32_t)(now - s_nextSave) >= 0 && (d.fix || canSaveWithoutFix(d)) && !Location::replaying() && !s_testRun && s_sd->mounted() && !s_sd->writingAsync()) {
        s_nextSave = 0;
        if (needBuffer()) enter(St::SaveGsvOff);
      }
      break;
    case St::SaveGsvOff: {
      const int r = runGsv(false);
      if (!r) break;
      enter(St::SaveDump);
      s_dumpDone = s_overflow = false;
      s_dumpCount = 0;
      s_lastRxMs = now;
      const char *err = s_link->sendUbxOnce(GPS_TX_TEST_PIN, CLS_MGA, MGA_DBD, nullptr, 0);
      if (*err) finishDump();
      break;
    }
    case St::SaveDump:
      if (s_dumpDone || now - s_lastRxMs > DUMP_SILENCE_MS) finishDump();
      break;
    case St::SaveGsvOn:
      if (runGsv(true)) enter(St::Ready);
      break;
  }
}

bool GpsAssist::saveNow() {
  if (s_st != St::Ready || Location::replaying() || !needBuffer()) return false;   // also without a fix
  s_nextSave = 0;
  enter(St::SaveGsvOff);
  return true;
}

bool GpsAssist::test(bool aided) {
  if (s_st != St::Ready || Location::replaying()) return false;
  const uint8_t rst[4] = { 0xFF, 0xFF, 0x02, 0 };         // CFG-RST: cold start, GNSS part only (the settings stay)
  if (*s_link->sendUbxOnce(GPS_TX_TEST_PIN, CLS_CFG, CFG_RST, rst, sizeof(rst))) return false;
  s_testMode = s_testRun = true;
  s_testAided = aided;
  s_testLost = false;
  s_testMs = millis();
  s_nextSave = 0;
  enter(St::Setup);
  return true;
}

void GpsAssist::status(Print &o) {
  o.printf("[GPSAID] %s; start data: %s\n", ST_NAMES[(int)s_st], s_last.c_str());
  o.printf("[GPSAID] last save: %s (%d since the start), file %d bytes", s_lastSave.c_str(), s_saves, (int)s_sd->fileSize(FILE_PATH));
  if (s_nextSave) o.printf(", next in %d s", (int)(s_nextSave - millis()) / 1000);
  if (s_testMode) o.print(", automatic saves off (test)");
  o.println();
}
