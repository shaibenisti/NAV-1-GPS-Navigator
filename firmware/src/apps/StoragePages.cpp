#include "StoragePages.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <algorithm>
#include "../services/Storage.h"
#include "../shell/Shell.h"
#include "../ui/Ui.h"
#include "App.h"

void settingsAppBack(lv_event_t *);                    // SettingsApp.cpp

namespace {

enum Page : uint8_t { STORAGE, FILES, FILE_INFO };
Page s_page = STORAGE;
lv_obj_t *s_content = nullptr;
void rebuildPage() { if (s_content) StoragePages::build(s_content); }

// ---- storage: sizes per category ----
enum Cat { C_SYSTEM, C_LOGS, C_TRIPS, C_COUNT };
const char *const CAT_NAME[C_COUNT] = { "Maps and system", "Old GPS logs", "Your trips" };
const uint32_t CAT_COLOR[C_COUNT] = { Ui::BLUE, Ui::AMBER, Ui::LIME };
const char *const PATHS[] = { "/data/trips", "/GPSLOG" };
constexpr int KEEP_SESSIONS = 20, BAR_W = 404;
struct Parts { lv_obj_t *title, *seg[C_COUNT], *size[C_COUNT], *clean, *fileText, *del; };
Parts s_ui = {};
bool s_measuring = false, s_cleaning = false;

// ---- files ----
constexpr int MAX_ENTRIES = 600, ROWS = 6;
constexpr size_t VIEW_BYTES = 3072;
Storage::Entry *s_ents = nullptr;                     // PSRAM, kept for the next time
int s_count = 0, s_total = 0, s_first = 0, s_file = -1;
String s_cwd = "/";
bool s_loaded = false, s_deleting = false;

String humanSize(uint64_t b) {
  char s[24];
  if (b < 1024) snprintf(s, sizeof(s), "%u B", (unsigned)b);
  else if (b < 1024 * 1024) snprintf(s, sizeof(s), "%.0f KB", b / 1024.0);
  else if (b < 1024ULL * 1024 * 1024) snprintf(s, sizeof(s), "%.0f MB", b / 1048576.0);
  else snprintf(s, sizeof(s), "%.1f GB", b / 1073741824.0);
  return s;
}

String dateText(const Storage::Entry &e) {
  const int year = 1980 + (e.fdate >> 9);
  if (year < 2020) return "Unknown";                  // written before the clock was set
  char s[20];
  snprintf(s, sizeof(s), "%02u.%02u.%04d", e.fdate & 31, (e.fdate >> 5) & 15, year);
  return s;
}

String childPath(const char *name) { return (s_cwd == "/" ? String("/") : s_cwd + "/") + name; }

bool newerFirst(const Storage::Entry &a, const Storage::Entry &b) {   // a before b?
  if (a.dir != b.dir) return a.dir;
  if (a.dir) return strcasecmp(a.name, b.name) < 0;
  const uint32_t ta = ((uint32_t)a.fdate << 16) | a.ftime, tb = ((uint32_t)b.fdate << 16) | b.ftime;
  return ta != tb ? ta > tb : strcasecmp(a.name, b.name) > 0;
}

void load(const String &dir) {
  if (!s_ents) s_ents = (Storage::Entry *)heap_caps_malloc(sizeof(Storage::Entry) * MAX_ENTRIES, MALLOC_CAP_SPIRAM);
  s_cwd = dir;
  s_first = 0;
  s_total = 0;
  s_count = s_ents ? max(0, Storage::list(dir.c_str(), s_ents, MAX_ENTRIES, &s_total)) : 0;
  std::sort(s_ents, s_ents + s_count, newerFirst);
  s_loaded = true;
  Serial.printf("[FILES] %s: %d entries\n", dir.c_str(), s_total);
}

// ---- storage page ---------------------------------------------------------------------------------
void showSizes() {
  uint64_t total = 0, freeB = 0;
  const bool card = Storage::usage(total, freeB);
  const uint64_t trips = Storage::stat(0).bytes, logs = Storage::stat(1).bytes, used = card ? total - freeB : 0;
  const uint64_t bytes[C_COUNT] = { used > trips + logs ? used - trips - logs : 0, logs, trips };
  Apps::setText(s_ui.title, card ? (humanSize(freeB) + " free of " + humanSize(total)).c_str() : "No SD card");
  int x = 0;
  for (int i = 0; i < C_COUNT; i++) {
    int w = total ? (int)((double)bytes[i] / total * BAR_W) : 0;
    if (bytes[i] && w < 8) w = 8;                       // every category that has something can be seen
    w = min(w, BAR_W - x);
    lv_obj_set_hidden(s_ui.seg[i], w <= 0 || (s_measuring && i));
    lv_obj_set_pos(s_ui.seg[i], x, 0);
    lv_obj_set_width(s_ui.seg[i], max(w, 1));
    x += w;
    Apps::setText(s_ui.size[i], s_measuring ? "..." : humanSize(bytes[i]).c_str());
  }
}

void onFiles(lv_event_t *) { s_page = FILES; s_loaded = false; Ui::later(rebuildPage); }

void onClean(lv_event_t *e) {
  if (s_cleaning) return;
  Ui::ask(lv_event_get_target_obj(e), "Delete old GPS logs?", "The newest 20 stay. Your trips and places are never touched.", "Delete", Ui::DANGER, "Keep them", [](bool yes) {
    if (!yes || !s_ui.clean) return;
    if (!Storage::removeOldLogsStart(KEEP_SESSIONS)) { Shell::toast("The card is busy, try again", Ui::AMBER); return; }
    s_cleaning = true;
    Ui::setButton(s_ui.clean, "Deleting", Ui::PLAIN);
  });
}

void buildStorage() {
  lv_obj_t *c = Ui::box(s_content, Ui::X, 140, Ui::CW, 246, Ui::PANEL, 26);
  s_ui.title = Ui::label(c, "", &nav_28, Ui::TEXT, 22, 20);
  lv_obj_t *bar = Ui::box(c, 22, 74, BAR_W, 24, Ui::RAISED, 6);
  for (int i = 0; i < C_COUNT; i++) {
    s_ui.seg[i] = Ui::box(bar, 0, 0, 1, 24, CAT_COLOR[i], 6);
    s_ui.size[i] = Ui::legend(c, 22, 122 + i * 38, BAR_W, CAT_COLOR[i], CAT_NAME[i], "");
  }
  Ui::row(s_content, Ui::X, 398, Ui::CW, 84, IC_FOLDER, "Browse files", "Everything on the card", onFiles);
  s_cleaning = Storage::removing();
  s_ui.clean = Ui::button(s_content, Ui::X, 494, Ui::CW, 72, s_cleaning ? "Deleting" : "Delete old GPS logs", Ui::PLAIN, onClean, nullptr, IC_TRASH);
  Ui::wrapped(s_content, "GPS logs are raw data for fault finding. The newest 20 stay. Your trips and places are never touched.", &nav_18, Ui::DIM, 24, 584, 430);
  s_measuring = !s_cleaning && Storage::statStart(PATHS, 2);
  showSizes();
}

// ---- files ----------------------------------------------------------------------------------------
void onEntry(lv_event_t *e) {
  const int i = (int)(intptr_t)lv_event_get_user_data(e);
  if (i >= s_count) return;
  if (s_ents[i].dir) load(childPath(s_ents[i].name));
  else { s_file = i; s_page = FILE_INFO; }
  Ui::later(rebuildPage);
}
void onPager(lv_event_t *e) { s_first += (int)(intptr_t)lv_event_get_user_data(e) * ROWS; Ui::later(rebuildPage); }

void buildFiles() {
  if (!s_loaded) load(s_cwd);
  if (!s_count) Ui::centred(s_content, Storage::cardPresent() ? "This folder is empty" : "No SD card", &nav_20, Ui::DIM, 30, 380, 420);
  for (int r = 0; r < ROWS && s_first + r < s_count; r++) {
    const Storage::Entry &e = s_ents[s_first + r];
    const char *what = !e.dir ? nullptr : s_cwd != "/" ? "Folder" : !strcmp(e.name, "data") ? "Trips and places" : !strcmp(e.name, "GPSLOG") ? "GPS logs"
                       : !strcmp(e.name, "maps") ? "Offline maps" : !strcmp(e.name, "system") ? "Settings" : !strcmp(e.name, "www") ? "Phone page" : "Folder";
    Ui::row(s_content, Ui::X, 140 + r * 96, Ui::CW, 86, e.dir ? IC_FOLDER : IC_FILE, e.name, what ? what : (humanSize(e.size) + ", " + dateText(e)).c_str(),
            onEntry, (void *)(intptr_t)(s_first + r));
  }
  Ui::pager(s_content, 728, s_first / ROWS, (s_count + ROWS - 1) / ROWS, onPager);
}

void onDelete(lv_event_t *e) {
  if (s_deleting || s_file < 0) return;
  Ui::ask(lv_event_get_target_obj(e), "Delete this file?", (String(s_ents[s_file].name) + ". This cannot be undone.").c_str(), "Delete", Ui::DANGER, "Keep it", [](bool yes) {
    if (!yes || !s_ui.del) return;
    if (!Storage::removeStart(childPath(s_ents[s_file].name).c_str())) { Shell::toast("The file is in use", Ui::AMBER); return; }
    s_deleting = true;
    Ui::setButton(s_ui.del, "Deleting", Ui::PLAIN);
  });
}

void buildFile() {
  const Storage::Entry &e = s_ents[s_file];
  lv_obj_t *c = Ui::box(s_content, Ui::X, 140, Ui::CW, 100, Ui::PANEL, 26);
  Ui::stat(c, 22, 18, humanSize(e.size).c_str(), "Size", &nav_23);
  Ui::stat(c, 230, 18, dateText(e).c_str(), "Changed", &nav_23);
  c = Ui::box(s_content, Ui::X, 252, Ui::CW, 440, Ui::PANEL, 26);
  lv_obj_t *box = Ui::group(c, 20, 18, 408, 404);
  lv_obj_set_scrollable(box, true);
  lv_obj_set_scroll_dir(box, LV_DIR_VER);
  char *buf = (char *)heap_caps_malloc(VIEW_BYTES + 1, MALLOC_CAP_SPIRAM);
  if (buf) {
    const int n = max(0, Storage::read(childPath(e.name).c_str(), 0, (uint8_t *)buf, VIEW_BYTES));
    int odd = 0;
    for (int i = 0; i < n; i++)                         // keep the label printable
      if (buf[i] != '\n' && (buf[i] < 32 || buf[i] > 126)) { if (buf[i] != '\r' && buf[i] != '\t') odd++; buf[i] = ' '; }
    buf[n] = 0;
    Ui::wrapped(box, !n ? "This file is empty." : odd > n / 10 ? "This file is not text." : buf, &nav_18, Ui::DIM, 0, 0, 400);
    heap_caps_free(buf);
  }
  s_ui.del = Ui::button(s_content, Ui::X, 706, Ui::CW, 72, s_deleting ? "Deleting" : "Delete file", Ui::PLAIN, onDelete, nullptr, IC_TRASH);
  for (uint32_t i = 0; i < lv_obj_get_child_count(s_ui.del); i++) lv_obj_set_style_text_color(lv_obj_get_child(s_ui.del, i), lv_color_hex(Ui::RED), 0);
}

}  // namespace

void StoragePages::showStorage() { s_page = STORAGE; }
void StoragePages::showFiles() { s_page = FILES; s_loaded = false; }

bool StoragePages::back() {
  if (s_page == STORAGE) return false;
  if (s_page == FILE_INFO) s_page = FILES;
  else if (s_cwd == "/") s_page = STORAGE;
  else { const int slash = s_cwd.lastIndexOf('/'); load(slash <= 0 ? String("/") : s_cwd.substring(0, slash)); }
  return true;
}

void StoragePages::build(lv_obj_t *content) {
  s_content = content;
  s_ui = {};
  lv_obj_clean(content);
  const int slash = s_cwd.lastIndexOf('/');
  Ui::header(content, s_page == STORAGE ? "Storage" : s_page == FILE_INFO ? s_ents[s_file].name : s_cwd == "/" ? "Files" : s_cwd.substring(slash + 1).c_str(), settingsAppBack);
  if (s_page == STORAGE) buildStorage(); else if (s_page == FILES) buildFiles(); else buildFile();
}

void StoragePages::update() {
  if (s_page == STORAGE) {
    if (s_cleaning && !Storage::removing()) {
      s_cleaning = false;
      Shell::toast(Storage::removeFailed() ? "Not everything could be deleted" : "Old GPS logs deleted", Ui::LIME);
      Ui::setButton(s_ui.clean, "Delete old GPS logs", Ui::PLAIN);
      s_measuring = Storage::statStart(PATHS, 2);
      showSizes();
    } else if (s_measuring && !Storage::statBusy()) { s_measuring = false; showSizes(); }
  } else if (s_deleting && !Storage::removing()) {
    s_deleting = false;
    if (Storage::removeFailed()) Shell::toast("The file could not be deleted", Ui::RED);
    s_page = FILES;
    load(s_cwd);
    Ui::later(rebuildPage);
  }
}

void StoragePages::close() { s_content = nullptr; s_ui = {}; }

// Console / tests: the folder the app opens next ("files /GPSLOG").
void filesAppSetFolder(const char *path) { s_cwd = path && path[0] == '/' ? path : "/"; s_page = FILES; s_loaded = false; }
