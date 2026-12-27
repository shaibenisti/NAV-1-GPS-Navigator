// =============================================================================
//  Ui  -  the look of NAV-1 in one place: colours, fonts and the parts every screen is made of.
// -----------------------------------------------------------------------------
//  Flat, dark, large: opaque fills only (a full frame takes ~0.2 s, transparency makes it slower).
//  Screens are 480 x 800, the status bar covers the top STATUS_H pixels. An app builds its screen
//  into `content`; to show another of its pages it calls Ui::later(build): the page is cleared and
//  built outside the event of the button that asked for it.
// =============================================================================
#pragma once

#include <lvgl.h>
#include <stdint.h>
#include <stddef.h>
#include "Icons.h"

extern "C" {
extern const lv_font_t nav_18, nav_20, nav_23, nav_28, nav_34, nav_48;          // Montserrat, Hebrew as fallback
extern const lv_font_t nav_digits_72, nav_digits_92, nav_digits_220;            // digits, '-', ':' and space only
extern const lv_font_t nav_icons_20, nav_icons_28, nav_icons_42, nav_icons_120; // Icons.h (20: the status bar's only)
}

namespace Ui {
  constexpr uint32_t BG = 0x10161C, PANEL = 0x1C252E, RAISED = 0x2A3641, TEXT = 0xFFFFFF, DIM = 0xA9B4BF, MUTED = 0x5B6874,
                     LIME = 0xB8F34A, ON_LIME = 0x14200A, RED = 0xFF6A5E, ON_RED = 0x2B0805, AMBER = 0xFFB84D, BLUE = 0x4DA3FF,
                     BORDER = 0x435261, EDGE = 0x35424F, POSITION = 0x1677FF;
  constexpr int W = 480, H = 800, STATUS_H = 44, X = 16, CW = 448;               // content column: X .. X + CW
  constexpr int TOP = 140, TOP_TABS = 206;                                      // where content starts below a header / tabs

  enum Kind : uint8_t { PRIMARY, DANGER, PLAIN, SOFT, SOFT_RED };               // button looks (PLAIN on BG, SOFT on a panel)

  lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color, int radius);
  lv_obj_t *group(lv_obj_t *parent, int x, int y, int w, int h);                // invisible container
  lv_obj_t *label(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color, int x, int y);
  // The text in a box of width w: centred, or cut with dots (one line) when `dots`
  lv_obj_t *centred(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color, int x, int y, int w);
  lv_obj_t *cut(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color, int x, int y, int w);
  lv_obj_t *wrapped(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color, int x, int y, int w);
  void tappable(lv_obj_t *o, uint32_t pressedColor, lv_event_cb_t cb, void *user = nullptr);

  lv_obj_t *button(lv_obj_t *parent, int x, int y, int w, int h, const char *text, Kind kind, lv_event_cb_t cb, void *user = nullptr,
                   const char *icon = nullptr, const lv_font_t *font = &nav_23);
  void setButton(lv_obj_t *button, const char *text, Kind kind);                // new text / look
  lv_obj_t *roundButton(lv_obj_t *parent, int x, int y, const char *icon, lv_event_cb_t cb, void *user = nullptr, uint32_t color = TEXT);

  // Header: round back button + title. `back` = nullptr: Home.
  void header(lv_obj_t *content, const char *title, lv_event_cb_t back = nullptr);
  void tabs(lv_obj_t *content, const char *const *names, int n, int current, lv_event_cb_t cb);   // user data = index

  // A list row: icon in a circle, title, optional second line; a chevron when it opens something
  struct Row { lv_obj_t *obj = nullptr, *title = nullptr, *sub = nullptr, *icon = nullptr, *toggle = nullptr; };
  Row row(lv_obj_t *parent, int x, int y, int w, int h, const char *icon, const char *title, const char *sub, lv_event_cb_t cb, void *user = nullptr,
          uint32_t iconColor = TEXT, bool chevron = true);
  Row toggleRow(lv_obj_t *parent, int x, int y, int w, int h, const char *icon, const char *title, const char *sub, bool on, lv_event_cb_t cb);
  lv_obj_t *toggle(lv_obj_t *parent, int x, int y, bool on);                    // drawn only; the owner handles the tap
  void setToggle(lv_obj_t *toggle, bool on);

  // "1.86 km" over "Distance"; returns the value label
  lv_obj_t *stat(lv_obj_t *parent, int x, int y, const char *value, const char *name, const lv_font_t *font = &nav_28);
  // Coloured dot, name on the left, value on the right; returns the value label (`dot` for its colour)
  lv_obj_t *legend(lv_obj_t *parent, int x, int y, int w, uint32_t color, const char *name, const char *value, lv_obj_t **dot = nullptr);

  // Panel at the bottom of a map screen; inner coordinates start at its padding (16)
  constexpr int PANEL_X = 12, PANEL_W = 456, PANEL_IN = PANEL_W - 32;
  lv_obj_t *panel(lv_obj_t *parent, int y, bool fullWidth = false);

  // Question over the dimmed screen: one or two buttons. The dialog closes itself, then cb(true/false) runs.
  void ask(lv_obj_t *anyChild, const char *title, const char *text, const char *yes, Kind yesKind, const char *no, void (*cb)(bool yes));
  bool asking();
  void closeAsk();                                                              // drop it without an answer (its screen goes away)

  // "< 1 / 3 >" at the bottom of a list; nothing for a single page. user data of cb = -1 / +1
  void pager(lv_obj_t *parent, int y, int page, int pages, lv_event_cb_t cb);

  // Compass rose: the bearing `rotation` is up; an arrow at `arrow` degrees when >= 0
  lv_obj_t *dial(lv_obj_t *parent, int x, int y, int size);
  void setDial(lv_obj_t *dial, float rotation, float arrow, bool live);
  lv_obj_t *arrow(lv_obj_t *parent, int x, int y, int size, uint32_t color);    // turned by setArrow
  void setArrow(lv_obj_t *arrow, float angle, uint32_t color);
  lv_obj_t *needle(lv_obj_t *parent, int x, int y, int size);                   // red/white compass needle (setArrow)
  lv_obj_t *position(lv_obj_t *parent);                                         // where you are: white disc, blue arrow (setArrow); 60 x 60
  lv_obj_t *pin(lv_obj_t *parent, uint32_t color);                              // 44 x 56, the tip is at (22, 53)

  // One pending page build of the open app (the Shell cancels it when the app closes)
  void later(void (*build)());
  void cancelLater();
}
