#include "NavUi.h"

#include <Arduino.h>
#include <math.h>
#include "../Display.h"
#include "../services/Geo.h"
#include "../services/Location.h"
#include "../services/Settings.h"
#include "Ui.h"
#include "UiText.h"

namespace {

constexpr float START_KMH = 3.0f, HOLD_KMH = 1.5f;      // as the Compass app
bool s_moving = false;
float s_heading = 0;

// ---- keyboard dialog ----
// Latin (LVGL's own maps) or Hebrew (the map below, standard Israeli layout). The text area only holds the
// text in typed (logical) order; what is shown is a label above it in visual order (UiText), so Hebrew reads
// right to left while it is typed. The length limit is in bytes (a Hebrew letter is 2).
lv_obj_t *s_kbOverlay = nullptr, *s_kbTa = nullptr, *s_kbShow = nullptr, *s_kbKb = nullptr, *s_kbLangLbl = nullptr;
void (*s_kbDone)(const char *) = nullptr;
int s_kbMaxBytes = 0;
bool s_kbHebrew = true, s_kbPrefer = true;   // shown now / chosen last

const char *const KB_HE[] = {
  "\xd7\xa7", "\xd7\xa8", "\xd7\x90", "\xd7\x98", "\xd7\x95", "\xd7\x9f", "\xd7\x9d", "\xd7\xa4", LV_SYMBOL_BACKSPACE, "\n",   // ק ר א ט ו ן ם פ
  "\xd7\xa9", "\xd7\x93", "\xd7\x92", "\xd7\x9b", "\xd7\xa2", "\xd7\x99", "\xd7\x97", "\xd7\x9c", "\xd7\x9a", "\xd7\xa3", "\n",   // ש ד ג כ ע י ח ל ך ף
  "\xd7\x96", "\xd7\xa1", "\xd7\x91", "\xd7\x94", "\xd7\xa0", "\xd7\x9e", "\xd7\xa6", "\xd7\xaa", "\xd7\xa5", "-", "\n",        // ז ס ב ה נ מ צ ת ץ
  LV_SYMBOL_KEYBOARD, "1#", "'", " ", ".", LV_SYMBOL_OK, "" };
constexpr lv_buttonmatrix_ctrl_t C(int v) { return (lv_buttonmatrix_ctrl_t)v; }   // (a C enum in C++)
constexpr int KB_BTN = LV_BUTTONMATRIX_CTRL_POPOVER | 4;
constexpr int KB_FN = LV_BUTTONMATRIX_CTRL_NO_REPEAT | LV_BUTTONMATRIX_CTRL_CLICK_TRIG | LV_BUTTONMATRIX_CTRL_CHECKED;
const lv_buttonmatrix_ctrl_t KB_HE_CTRL[] = {
  C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(LV_BUTTONMATRIX_CTRL_CHECKED | 7),
  C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN),
  C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN), C(KB_BTN),
  C(KB_FN | 3), C(KB_FN | 3), C(2), C(9), C(2), C(KB_FN | 3) };

void kbShowText() {
  if (!s_kbShow || !s_kbTa) return;
  const char *t = lv_textarea_get_text(s_kbTa);
  char v[160];
  UiText::visual(t, v, sizeof(v) - 4);
  bool rtl = false;                                      // the cursor sits where the next letter appears
  for (const unsigned char *p = (const unsigned char *)t; *p; p++) {
    if (*p == 0xD7) { rtl = true; break; }               // Hebrew letters are 0xD7 0x90..0xAA in UTF-8
    if (isalnum(*p)) break;
  }
  char s[168];
  snprintf(s, sizeof(s), rtl ? "|%s" : "%s|", v);
  lv_label_set_text(s_kbShow, s);
  lv_obj_set_style_text_align(s_kbShow, rtl ? LV_TEXT_ALIGN_RIGHT : LV_TEXT_ALIGN_LEFT, 0);   // Hebrew: from the right
}

void kbSetHebrew(bool he) {
  s_kbHebrew = he;
  if (he) {
    lv_keyboard_set_map(s_kbKb, LV_KEYBOARD_MODE_USER_1, KB_HE, KB_HE_CTRL);
    lv_keyboard_set_mode(s_kbKb, LV_KEYBOARD_MODE_USER_1);
  } else {
    lv_keyboard_set_mode(s_kbKb, LV_KEYBOARD_MODE_TEXT_LOWER);
  }
  lv_label_set_text(s_kbLangLbl, he ? "ABC" : "\xd7\xa2\xd7\x91");   // the language a tap switches to: "עב"
}

void onKbLang(lv_event_t *) { kbSetHebrew(!s_kbHebrew); s_kbPrefer = s_kbHebrew; }

void onKbText(lv_event_t *) {                             // typed: byte limit, then the visual copy
  const char *t = lv_textarea_get_text(s_kbTa);
  while (s_kbMaxBytes > 0 && (int)strlen(t) > s_kbMaxBytes) { lv_textarea_delete_char(s_kbTa); t = lv_textarea_get_text(s_kbTa); }
  kbShowText();
}

void kbFinish(bool ok) {
  void (*done)(const char *) = s_kbDone;
  char text[72];
  strlcpy(text, s_kbTa ? lv_textarea_get_text(s_kbTa) : "", sizeof(text));
  NavUi::keyboardClose();
  if (done) done(ok ? text : nullptr);
}

void onKb(lv_event_t *e) {
  const lv_event_code_t code = lv_event_get_code(e);
  if (code == LV_EVENT_READY || code == LV_EVENT_CANCEL) kbFinish(code == LV_EVENT_READY);
}

}  // namespace

bool NavUi::heading(float &deg) {
  const GpsData d = Location::snapshot();
  const bool fix = Location::quality(d) == Location::Quality::Fix;
  const float kmh = d.speedValid && fix ? (float)d.speedKmh : -1.0f;
  s_moving = fix && d.courseValid && kmh >= (s_moving ? HOLD_KMH : START_KMH);
  if (s_moving) s_heading = (float)d.courseDeg;
  deg = s_heading;
  return s_moving;
}

bool NavUi::relative(float bearingDeg, float &angleDeg) {
  float h;
  const bool moving = heading(h);
  angleDeg = moving ? bearingDeg - h : bearingDeg;
  return moving;
}

void NavUi::formatEta(uint32_t s, char *out, size_t n) {
  if (!s) { snprintf(out, n, "--"); return; }
  const uint32_t m = (s + 30) / 60;
  if (m < 60) snprintf(out, n, "%lu min", (unsigned long)max<uint32_t>(1, m));
  else snprintf(out, n, "%lu h %02lu", (unsigned long)(m / 60), (unsigned long)(m % 60));
}

bool NavUi::here(double &lat, double &lon) {
  const GpsData d = Location::snapshot();
  if (d.fix && d.locValid) { lat = d.lat; lon = d.lng; return true; }
  return Settings::lastPos(lat, lon);
}

const char *NavUi::directionWord(float deg) {
  static const char *const N[] = { "north", "north-east", "east", "south-east", "south", "south-west", "west", "north-west" };
  return N[(int)((deg + 22.5f) / 45.0f) & 7];
}

void NavUi::where(double lat, double lon, char *out, size_t n) {
  double la, lo;
  out[0] = 0;
  if (!here(la, lo)) return;
  char d[16];
  Geo::formatDistance(Geo::distanceM(la, lo, lat, lon), d, sizeof(d));
  snprintf(out, n, "%s, %s", d, directionWord((float)Geo::bearingDeg(la, lo, lat, lon)));
}

void NavUi::keyboard(lv_obj_t *anyChild, const char *title, const char *initial, int maxBytes, void (*done)(const char *), TextKind kind) {
  keyboardClose();
  const bool name = kind == TEXT_NAME;
  lv_obj_t *ov = Ui::box(lv_obj_get_screen(anyChild), 0, 0, Ui::W, Ui::H, Ui::BG, 0);
  lv_obj_set_clickable(ov, true);                      // swallows taps
  Ui::header(ov, title, [](lv_event_t *) { kbFinish(false); });
  UiText::setName(lv_obj_get_child(ov, 1), title);
  Ui::label(ov, name ? "Name" : "Password", &nav_18, Ui::DIM, 22, 140);
  lv_obj_t *ta = lv_textarea_create(ov);               // holds the text; its own drawing is hidden (logical order)
  lv_textarea_set_one_line(ta, true);
  lv_obj_set_size(ta, Ui::CW - 94, 72);
  lv_obj_set_pos(ta, Ui::X, 168);
  lv_obj_set_style_bg_color(ta, lv_color_hex(Ui::PANEL), 0);
  lv_obj_set_style_radius(ta, 24, 0);
  lv_obj_set_style_border_width(ta, 3, 0);
  lv_obj_set_style_border_color(ta, lv_color_hex(Ui::LIME), 0);
  lv_obj_set_style_text_opa(ta, LV_OPA_TRANSP, 0);
  lv_obj_set_style_opa(ta, LV_OPA_TRANSP, LV_PART_CURSOR);
  lv_textarea_set_text(ta, initial ? initial : "");
  s_kbShow = Ui::cut(ta, "", &nav_28, Ui::TEXT, 0, 0, Ui::CW - 94 - 36);   // the text as it reads (Hebrew right to left)
  lv_obj_set_style_text_opa(s_kbShow, LV_OPA_COVER, 0);   // (the text area's transparent text is inherited)
  lv_label_set_long_mode(s_kbShow, LV_LABEL_LONG_CLIP);
  lv_obj_align(s_kbShow, LV_ALIGN_LEFT_MID, 0, 0);
  lv_obj_t *lang = Ui::button(ov, Ui::X + Ui::CW - 84, 168, 84, 72, "", Ui::PLAIN, onKbLang);   // Latin <-> Hebrew
  s_kbLangLbl = (lv_obj_t *)lv_obj_get_user_data(lang);
  if (name) {                                          // quick names: car, home, lookout
    static const char *const QUICK[] = { "\xd7\xa8\xd7\x9b\xd7\x91", "\xd7\x91\xd7\x99\xd7\xaa", "\xd7\xaa\xd7\xa6\xd7\xa4\xd7\x99\xd7\xaa" };
    for (int i = 0; i < 3; i++) {
      lv_obj_t *b = Ui::button(ov, Ui::X + i * 153, 254, 142, 56, "", Ui::PLAIN, [](lv_event_t *e) {
        lv_textarea_set_text(s_kbTa, (const char *)lv_event_get_user_data(e));
        kbShowText();
      }, (void *)QUICK[i], nullptr, &nav_he_20);
      UiText::setName((lv_obj_t *)lv_obj_get_user_data(b), QUICK[i]);
    }
  }
  Ui::button(ov, Ui::X, name ? 324 : 260, Ui::CW, 72, name ? "Save" : "Connect", Ui::PRIMARY, [](lv_event_t *) { kbFinish(true); });
  if (!name) Ui::label(ov, "NAV-1 remembers this network.", &nav_18, Ui::DIM, 22, 350);
  lv_obj_t *kb = lv_keyboard_create(ov);
  lv_obj_set_size(kb, Ui::W, 320);
  lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_bg_color(kb, lv_color_hex(Ui::PANEL), 0);
  lv_obj_set_style_pad_all(kb, 6, 0);
  lv_obj_set_style_pad_gap(kb, 6, 0);
  lv_obj_set_style_text_font(kb, &nav_he_20, LV_PART_ITEMS);
  lv_obj_set_style_text_color(kb, lv_color_white(), LV_PART_ITEMS);
  lv_obj_set_style_radius(kb, 12, LV_PART_ITEMS);
  lv_obj_set_style_shadow_width(kb, 0, LV_PART_ITEMS);
  lv_obj_set_style_bg_color(kb, lv_color_hex(Ui::RAISED), LV_PART_ITEMS);
  lv_obj_set_style_bg_color(kb, lv_color_hex(Ui::BORDER), (lv_style_selector_t)LV_PART_ITEMS | (lv_style_selector_t)LV_STATE_CHECKED);
  lv_obj_set_style_bg_color(kb, lv_color_hex(Ui::MUTED), (lv_style_selector_t)LV_PART_ITEMS | (lv_style_selector_t)LV_STATE_PRESSED);
  lv_keyboard_set_textarea(kb, ta);
  lv_obj_add_event_cb(kb, onKb, LV_EVENT_READY, nullptr);
  lv_obj_add_event_cb(kb, onKb, LV_EVENT_CANCEL, nullptr);
  lv_obj_add_event_cb(ta, onKbText, LV_EVENT_VALUE_CHANGED, nullptr);
  s_kbOverlay = ov;
  s_kbTa = ta;
  s_kbKb = kb;
  s_kbDone = done;
  s_kbMaxBytes = maxBytes;
  bool he = name && s_kbPrefer;                        // the language used last, else the one of the name being edited
  if (initial && initial[0]) { he = false; for (const unsigned char *p = (const unsigned char *)initial; *p; p++) if (*p == 0xD7) { he = true; break; } }
  kbSetHebrew(he);
  kbShowText();
}

bool NavUi::keyboardOpen() { return s_kbOverlay != nullptr; }

void NavUi::keyboardClose() {
  if (s_kbOverlay) lv_obj_delete_async(s_kbOverlay);
  s_kbOverlay = s_kbTa = s_kbShow = s_kbKb = s_kbLangLbl = nullptr;
  s_kbDone = nullptr;
}
