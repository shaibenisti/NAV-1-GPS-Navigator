#include "Ui.h"

#include <Arduino.h>
#include <math.h>
#include "../shell/Shell.h"

namespace {

uint32_t kindBg(Ui::Kind k) {
  switch (k) {
    case Ui::PRIMARY: return Ui::LIME;
    case Ui::DANGER: return Ui::RED;
    case Ui::PLAIN: return Ui::PANEL;
    default: return Ui::RAISED;
  }
}
uint32_t kindText(Ui::Kind k) {
  switch (k) {
    case Ui::PRIMARY: return Ui::ON_LIME;
    case Ui::DANGER: return Ui::ON_RED;
    case Ui::SOFT_RED: return Ui::RED;
    default: return Ui::TEXT;
  }
}
uint32_t kindPressed(Ui::Kind k) { return k == Ui::PRIMARY ? 0x93C63A : k == Ui::DANGER ? 0xD1544A : Ui::BORDER; }

void onHome(lv_event_t *) { Shell::home(); }

// ---- drawn objects: what the draw callback needs, freed with the object ----
enum Shape : uint8_t { S_ARROW, S_NEEDLE, S_POSITION, S_DIAL };
struct Drawn { Shape shape; bool live; uint32_t color; float angle, rotation; };

Drawn *drawn(lv_obj_t *o) { return o ? (Drawn *)lv_obj_get_user_data(o) : nullptr; }

struct Pen {                                    // rotated drawing around a centre
  lv_layer_t *layer;
  float cx, cy, cs, sn, k;
  void at(float x, float y, lv_point_precise_t &p) const {
    p.x = (lv_value_precise_t)lroundf(cx + (x * cs - y * sn) * k);
    p.y = (lv_value_precise_t)lroundf(cy + (x * sn + y * cs) * k);
  }
  void triangle(const float (*v)[2], uint32_t color) const {
    lv_draw_triangle_dsc_t d;
    lv_draw_triangle_dsc_init(&d);
    d.color = lv_color_hex(color);
    d.opa = LV_OPA_COVER;
    for (int i = 0; i < 3; i++) at(v[i][0], v[i][1], d.p[i]);
    lv_draw_triangle(layer, &d);
  }
  // Arrow head with a notch: two halves that overlap a little, so no seam shows between them
  void arrow(float tip, float wing, float back, float notch, uint32_t color) const {
    const float a[3][2] = { { 0, -tip }, { wing, back }, { -wing * 0.06f, notch } }, b[3][2] = { { 0, -tip }, { wing * 0.06f, notch }, { -wing, back } };
    triangle(a, color);
    triangle(b, color);
  }
};

Pen pen(lv_layer_t *layer, const lv_area_t &a, float angle, float k) {
  const float th = angle * (float)M_PI / 180.0f;
  return { layer, (a.x1 + a.x2) / 2.0f, (a.y1 + a.y2) / 2.0f, cosf(th), sinf(th), k };
}

void drawDial(lv_layer_t *layer, const lv_area_t &a, const Drawn &d) {
  const float size = a.x2 - a.x1 + 1, k = size / 400.0f, cx = (a.x1 + a.x2) / 2.0f, cy = (a.y1 + a.y2) / 2.0f, q = size / 2 - 3;
  const bool small = size < 250;
  lv_draw_line_dsc_t ln;
  lv_draw_line_dsc_init(&ln);
  for (int deg = 0; deg < 360; deg += small ? 30 : 10) {
    const float th = (deg - d.rotation) * (float)M_PI / 180.0f, sn = sinf(th), cs = -cosf(th);
    const float len = (deg % 90 == 0 ? 24 : deg % 30 == 0 ? 14 : 8) * k;
    ln.color = lv_color_hex(!d.live ? Ui::MUTED : deg == 0 ? Ui::RED : deg % 30 == 0 ? Ui::TEXT : Ui::MUTED);
    ln.width = small ? (deg % 90 == 0 ? 3 : 2) : (deg % 90 == 0 ? 5 : 3);
    ln.p1.x = (lv_value_precise_t)lroundf(cx + q * sn); ln.p1.y = (lv_value_precise_t)lroundf(cy + q * cs);
    ln.p2.x = (lv_value_precise_t)lroundf(cx + (q - len) * sn); ln.p2.y = (lv_value_precise_t)lroundf(cy + (q - len) * cs);
    lv_draw_line(layer, &ln);
  }
  static const char *const N[] = { "N", "E", "S", "W" };
  const lv_font_t *font = small ? &lv_font_montserrat_14 : &nav_34;
  const int fh = lv_font_get_line_height(font);
  for (int i = 0; i < 4; i++) {
    const float th = (i * 90 - d.rotation) * (float)M_PI / 180.0f, r = q - 52 * k;
    const int x = (int)lroundf(cx + r * sinf(th)), y = (int)lroundf(cy - r * cosf(th));
    lv_draw_label_dsc_t t;
    lv_draw_label_dsc_init(&t);
    t.font = font;
    t.text = N[i];
    t.align = LV_TEXT_ALIGN_CENTER;
    t.color = lv_color_hex(!d.live ? Ui::DIM : i == 0 ? Ui::RED : Ui::TEXT);
    const lv_area_t box = { x - 24, y - fh / 2, x + 24, y + fh / 2 + 2 };
    lv_draw_label(layer, &t, &box);
  }
  if (d.angle >= 0) pen(layer, a, d.angle, k).arrow(104, 74, 78, 38, d.live ? d.color : Ui::MUTED);
}

void onDraw(lv_event_t *e) {
  lv_obj_t *o = lv_event_get_target_obj(e);
  const Drawn *d = drawn(o);
  if (!d) return;
  lv_layer_t *layer = lv_event_get_layer(e);
  lv_area_t a;
  lv_obj_get_coords(o, &a);
  const float size = a.x2 - a.x1 + 1;
  switch (d->shape) {
    case S_DIAL: drawDial(layer, a, *d); break;
    case S_ARROW: pen(layer, a, d->angle, size / 76.0f).arrow(32, 24, 26, 13, d->color); break;
    case S_NEEDLE: {
      const Pen p = pen(layer, a, d->angle, size / 48.0f);
      const float up[3][2] = { { 0, -20 }, { 10, 0 }, { -10, 0 } }, down[3][2] = { { 0, 20 }, { 10, 0 }, { -10, 0 } };
      p.triangle(up, Ui::RED);
      p.triangle(down, Ui::TEXT);
      break;
    }
    case S_POSITION: {
      lv_draw_rect_dsc_t r;
      lv_draw_rect_dsc_init(&r);
      r.radius = LV_RADIUS_CIRCLE;
      r.bg_color = lv_color_hex(d->live ? Ui::TEXT : Ui::DIM);
      r.bg_opa = LV_OPA_COVER;
      r.border_color = lv_color_hex(Ui::BG);
      r.border_width = 2;
      lv_draw_rect(layer, &r, &a);
      pen(layer, a, d->angle, size / 60.0f).arrow(19, 15, 15, 7, d->live ? Ui::POSITION : Ui::MUTED);
      break;
    }
  }
}

void onDeleted(lv_event_t *e) {
  lv_obj_t *o = lv_event_get_target_obj(e);
  free(lv_obj_get_user_data(o));
  lv_obj_set_user_data(o, nullptr);
}

lv_obj_t *drawnObj(lv_obj_t *parent, int x, int y, int w, int h, Shape shape, uint32_t color) {
  lv_obj_t *o = Ui::group(parent, x, y, w, h);
  Drawn *d = (Drawn *)malloc(sizeof(Drawn));
  if (d) *d = { shape, true, color, shape == S_DIAL ? -1.0f : 0.0f, 0.0f };
  lv_obj_set_user_data(o, d);
  lv_obj_add_event_cb(o, onDraw, LV_EVENT_DRAW_MAIN, nullptr);
  lv_obj_add_event_cb(o, onDeleted, LV_EVENT_DELETE, nullptr);
  return o;
}

float norm(float a) { a = fmodf(a, 360.0f); return a < 0 ? a + 360.0f : a; }
bool differs(float a, float b, float by) { float d = fabsf(a - b); if (d > 180) d = 360 - d; return d >= by; }

// ---- question ----
lv_obj_t *s_ask = nullptr;
void (*s_askCb)(bool) = nullptr;

void onAsk(lv_event_t *e) {
  if (!s_ask) return;
  const bool yes = lv_event_get_user_data(e) != nullptr;
  void (*cb)(bool) = s_askCb;
  lv_obj_t *o = s_ask;
  s_ask = nullptr;
  s_askCb = nullptr;
  lv_obj_delete_async(o);
  if (cb) cb(yes);
}

void (*s_later)() = nullptr;
void runLater(void *) {
  void (*f)() = s_later;
  s_later = nullptr;
  if (f) f();
}

}  // namespace

// ---- basics ---------------------------------------------------------------------------------------
lv_obj_t *Ui::group(lv_obj_t *parent, int x, int y, int w, int h) {
  lv_obj_t *o = lv_obj_create(parent);
  lv_obj_remove_style_all(o);
  lv_obj_set_pos(o, x, y);
  lv_obj_set_size(o, w, h);
  lv_obj_set_scrollable(o, false);
  lv_obj_set_clickable(o, false);
  return o;
}

lv_obj_t *Ui::box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color, int radius) {
  lv_obj_t *o = group(parent, x, y, w, h);
  lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(o, radius, 0);
  return o;
}

lv_obj_t *Ui::label(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color, int x, int y) {
  lv_obj_t *l = lv_label_create(parent);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
  lv_label_set_text(l, text ? text : "");
  lv_obj_set_pos(l, x, y);
  return l;
}

lv_obj_t *Ui::wrapped(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color, int x, int y, int w) {
  lv_obj_t *l = label(parent, text, font, color, x, y);
  lv_obj_set_width(l, w);
  lv_obj_set_style_text_line_space(l, 4, 0);
  return l;
}

lv_obj_t *Ui::centred(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color, int x, int y, int w) {
  lv_obj_t *l = wrapped(parent, text, font, color, x, y, w);
  lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
  return l;
}

lv_obj_t *Ui::cut(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color, int x, int y, int w) {
  lv_obj_t *l = label(parent, text, font, color, x, y);
  lv_obj_set_size(l, w, lv_font_get_line_height(font));
  lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
  return l;
}

void Ui::tappable(lv_obj_t *o, uint32_t pressedColor, lv_event_cb_t cb, void *user) {
  lv_obj_set_clickable(o, true);
  lv_obj_set_style_bg_color(o, lv_color_hex(pressedColor), LV_STATE_PRESSED);
  if (cb) lv_obj_add_event_cb(o, cb, LV_EVENT_CLICKED, user);
}

// ---- buttons --------------------------------------------------------------------------------------
lv_obj_t *Ui::button(lv_obj_t *parent, int x, int y, int w, int h, const char *text, Kind kind, lv_event_cb_t cb, void *user,
                     const char *icon, const lv_font_t *font) {
  lv_obj_t *b = box(parent, x, y, w, h, kindBg(kind), 22);
  tappable(b, kindPressed(kind), cb, user);
  lv_obj_set_flex_flow(b, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(b, 10, 0);
  lv_obj_t *t = label(b, text, font, kindText(kind), 0, 0);                    // child 0 = the text, child 1 = the icon (drawn first)
  if (icon) {
    lv_obj_t *i = label(b, icon, &nav_icons_28, kindText(kind), 0, 0);
    lv_obj_move_to_index(i, 0);
  }
  lv_obj_set_user_data(b, t);
  return b;
}

void Ui::setButton(lv_obj_t *b, const char *text, Kind kind) {
  lv_obj_t *t = b ? (lv_obj_t *)lv_obj_get_user_data(b) : nullptr;
  if (!t || !strcmp(lv_label_get_text(t), text)) return;
  lv_label_set_text(t, text);
  lv_obj_set_style_bg_color(b, lv_color_hex(kindBg(kind)), 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(kindPressed(kind)), LV_STATE_PRESSED);
  for (uint32_t i = 0; i < lv_obj_get_child_count(b); i++) lv_obj_set_style_text_color(lv_obj_get_child(b, i), lv_color_hex(kindText(kind)), 0);
}

lv_obj_t *Ui::roundButton(lv_obj_t *parent, int x, int y, const char *icon, lv_event_cb_t cb, void *user, uint32_t color) {
  lv_obj_t *b = box(parent, x, y, 64, 64, PANEL, LV_RADIUS_CIRCLE);
  lv_obj_set_style_border_width(b, 2, 0);
  lv_obj_set_style_border_color(b, lv_color_hex(BORDER), 0);
  tappable(b, BORDER, cb, user);
  if (icon) lv_obj_center(label(b, icon, &nav_icons_28, color, 0, 0));
  return b;
}

void Ui::header(lv_obj_t *content, const char *title, lv_event_cb_t back) {
  lv_obj_t *b = box(content, X, 56, 64, 64, PANEL, LV_RADIUS_CIRCLE);
  tappable(b, BORDER, back ? back : onHome);
  lv_obj_center(label(b, IC_BACK, &nav_icons_28, TEXT, 0, 0));
  cut(content, title, &nav_34, TEXT, 96, 68, 368);
}

void Ui::tabs(lv_obj_t *content, const char *const *names, int n, int current, lv_event_cb_t cb) {
  lv_obj_t *bar = box(content, X, 132, CW, 62, PANEL, 31);
  const int w = (CW - 10 - 4 * (n - 1)) / n;
  for (int i = 0; i < n; i++) {
    lv_obj_t *t = box(bar, 5 + i * (w + 4), 5, w, 52, i == current ? LIME : PANEL, 26);
    if (i != current) tappable(t, RAISED, cb, (void *)(intptr_t)i);
    lv_obj_center(label(t, names[i], &nav_20, i == current ? ON_LIME : TEXT, 0, 0));
  }
}

// ---- rows -----------------------------------------------------------------------------------------
Ui::Row Ui::row(lv_obj_t *parent, int x, int y, int w, int h, const char *icon, const char *title, const char *sub, lv_event_cb_t cb, void *user,
                uint32_t iconColor, bool chevron) {
  Row r;
  r.obj = box(parent, x, y, w, h, PANEL, 24);
  if (cb) tappable(r.obj, RAISED, cb, user);
  lv_obj_t *c = box(r.obj, 16, (h - 52) / 2, 52, 52, RAISED, LV_RADIUS_CIRCLE);
  r.icon = label(c, icon, &nav_icons_28, iconColor, 0, 0);
  lv_obj_center(r.icon);
  const int tw = w - 84 - (chevron ? 54 : 18);
  r.title = cut(r.obj, title, &nav_23, TEXT, 84, sub ? h / 2 - 27 : (h - lv_font_get_line_height(&nav_23)) / 2, tw);
  if (sub) r.sub = cut(r.obj, sub, &nav_18, DIM, 84, h / 2 + 4, tw);
  if (chevron) label(r.obj, IC_NEXT, &nav_icons_28, DIM, w - 44, (h - 28) / 2);
  return r;
}

lv_obj_t *Ui::toggle(lv_obj_t *parent, int x, int y, bool on) {
  lv_obj_t *t = box(parent, x, y, 68, 40, on ? LIME : RAISED, 20);
  box(t, on ? 32 : 4, 4, 32, 32, on ? BG : DIM, 16);
  return t;
}

void Ui::setToggle(lv_obj_t *t, bool on) {
  lv_obj_t *k = lv_obj_get_child(t, 0);
  lv_obj_set_style_bg_color(t, lv_color_hex(on ? LIME : RAISED), 0);
  lv_obj_set_style_bg_color(k, lv_color_hex(on ? BG : DIM), 0);
  lv_obj_set_x(k, on ? 32 : 4);
}

Ui::Row Ui::toggleRow(lv_obj_t *parent, int x, int y, int w, int h, const char *icon, const char *title, const char *sub, bool on, lv_event_cb_t cb) {
  Row r = row(parent, x, y, w, h, icon, title, sub, cb, nullptr, on ? LIME : TEXT, false);
  lv_obj_set_width(r.title, w - 84 - 100);
  if (r.sub) lv_obj_set_width(r.sub, w - 84 - 100);
  r.toggle = toggle(r.obj, w - 86, (h - 40) / 2, on);
  return r;
}

lv_obj_t *Ui::stat(lv_obj_t *parent, int x, int y, const char *value, const char *name, const lv_font_t *font) {
  lv_obj_t *v = label(parent, value, font, TEXT, x, y);
  label(parent, name, &nav_18, DIM, x, y + lv_font_get_line_height(font) + 2);
  return v;
}

lv_obj_t *Ui::legend(lv_obj_t *parent, int x, int y, int w, uint32_t color, const char *name, const char *value, lv_obj_t **dot) {
  lv_obj_t *d = box(parent, x, y + 5, 16, 16, color, 8);
  if (dot) *dot = d;
  label(parent, name, &nav_20, TEXT, x + 30, y);
  lv_obj_t *v = cut(parent, value, &nav_20, DIM, x + 170, y, w - 170);
  lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
  return v;
}

lv_obj_t *Ui::panel(lv_obj_t *parent, int y, bool fullWidth) {
  lv_obj_t *p = fullWidth ? box(parent, 0, y, W, H - y + 30, PANEL, 30) : box(parent, PANEL_X, y, PANEL_W, 788 - y, PANEL, 30);
  lv_obj_set_style_border_width(p, 2, 0);
  lv_obj_set_style_border_color(p, lv_color_hex(EDGE), 0);
  lv_obj_set_style_pad_all(p, fullWidth ? 26 : 14, 0);                          // + 2 px border
  lv_obj_set_clickable(p, true);                                                // the map does not get these touches
  return p;
}

// ---- question, pager ------------------------------------------------------------------------------
void Ui::ask(lv_obj_t *anyChild, const char *title, const char *text, const char *yes, Kind yesKind, const char *no, void (*cb)(bool)) {
  if (s_ask) return;
  s_ask = box(lv_obj_get_screen(anyChild), 0, 0, W, H, BG, 0);
  lv_obj_set_style_bg_opa(s_ask, 184, 0);
  lv_obj_set_clickable(s_ask, true);                                            // swallows taps
  lv_obj_add_event_cb(s_ask, [](lv_event_t *e) { if (lv_event_get_target_obj(e) == s_ask) { s_ask = nullptr; s_askCb = nullptr; } }, LV_EVENT_DELETE, nullptr);
  s_askCb = cb;
  const int bh = no ? 156 : 72;
  lv_point_t sz;
  lv_text_get_size(&sz, text, &nav_20, 0, 4, PANEL_IN - 12, LV_TEXT_FLAG_NONE);
  const int h = 16 + 4 + 34 + 12 + sz.y + 24 + bh + 16;
  lv_obj_t *p = panel(s_ask, 788 - h);
  cut(p, title, &nav_28, TEXT, 6, 4, PANEL_IN - 12);
  wrapped(p, text, &nav_20, DIM, 6, 50, PANEL_IN - 12);
  button(p, 0, h - 32 - bh, PANEL_IN, 72, yes, yesKind, onAsk, (void *)1);
  if (no) button(p, 0, h - 32 - 72, PANEL_IN, 72, no, SOFT, onAsk, nullptr);
}

bool Ui::asking() { return s_ask != nullptr; }

void Ui::closeAsk() {
  if (!s_ask) return;
  lv_obj_t *o = s_ask;
  s_ask = nullptr;
  s_askCb = nullptr;
  lv_obj_delete_async(o);
}

void Ui::pager(lv_obj_t *parent, int y, int page, int pages, lv_event_cb_t cb) {
  if (pages < 2) return;
  for (int i = 0; i < 2; i++) {
    const bool on = i ? page + 1 < pages : page > 0;
    lv_obj_t *b = box(parent, i ? X + CW - 130 : X, y, 130, 52, PANEL, 26);
    lv_obj_center(label(b, i ? IC_NEXT : IC_BACK, &nav_icons_28, on ? TEXT : MUTED, 0, 0));
    if (on) tappable(b, RAISED, cb, (void *)(intptr_t)(i ? 1 : -1));
  }
  char t[32];
  snprintf(t, sizeof(t), "%d of %d", page + 1, pages);
  centred(parent, t, &nav_18, DIM, X + 130, y + 15, CW - 260);
}

// ---- drawn objects --------------------------------------------------------------------------------
lv_obj_t *Ui::dial(lv_obj_t *parent, int x, int y, int size) { return drawnObj(parent, x, y, size, size, S_DIAL, LIME); }

void Ui::setDial(lv_obj_t *o, float rotation, float arrow, bool live) {
  Drawn *d = drawn(o);
  if (!d) return;
  rotation = norm(rotation);
  if (arrow >= 0) arrow = norm(arrow);
  if (d->live == live && (d->angle < 0) == (arrow < 0) && !differs(d->rotation, rotation, 1.5f) && (arrow < 0 || !differs(d->angle, arrow, 1.5f))) return;
  d->rotation = rotation;
  d->angle = arrow;
  d->live = live;
  lv_obj_invalidate(o);
}

lv_obj_t *Ui::arrow(lv_obj_t *parent, int x, int y, int size, uint32_t color) { return drawnObj(parent, x, y, size, size, S_ARROW, color); }
lv_obj_t *Ui::needle(lv_obj_t *parent, int x, int y, int size) { return drawnObj(parent, x, y, size, size, S_NEEDLE, RED); }
lv_obj_t *Ui::position(lv_obj_t *parent) { return drawnObj(parent, 0, 0, 60, 60, S_POSITION, POSITION); }

void Ui::setArrow(lv_obj_t *o, float angle, uint32_t color) {
  Drawn *d = drawn(o);
  if (!d) return;
  angle = norm(angle);
  const bool live = color != MUTED;
  if (!differs(d->angle, angle, 2.0f) && d->color == color && d->live == live) return;
  d->angle = angle;
  d->color = color;
  d->live = live;
  lv_obj_invalidate(o);
}

lv_obj_t *Ui::pin(lv_obj_t *parent, uint32_t color) {
  lv_obj_t *o = group(parent, 0, 0, 44, 56);
  lv_obj_add_event_cb(o, [](lv_event_t *e) {
    lv_area_t a;
    lv_obj_get_coords(lv_event_get_target_obj(e), &a);
    const uint32_t col = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_draw_triangle_dsc_t t;
    lv_draw_triangle_dsc_init(&t);
    t.color = lv_color_hex(col);
    t.p[0].x = a.x1 + 5; t.p[0].y = a.y1 + 28;
    t.p[1].x = a.x1 + 39; t.p[1].y = a.y1 + 28;
    t.p[2].x = a.x1 + 22; t.p[2].y = a.y1 + 54;
    lv_draw_triangle(layer, &t);
    lv_draw_rect_dsc_t r;
    lv_draw_rect_dsc_init(&r);
    r.radius = LV_RADIUS_CIRCLE;
    r.bg_opa = LV_OPA_COVER;
    r.bg_color = lv_color_hex(col);
    const lv_area_t head = { a.x1 + 2, a.y1 + 1, a.x1 + 42, a.y1 + 41 }, hole = { a.x1 + 15, a.y1 + 14, a.x1 + 29, a.y1 + 28 };
    lv_draw_rect(layer, &r, &head);
    r.bg_color = lv_color_hex(BG);
    lv_draw_rect(layer, &r, &hole);
  }, LV_EVENT_DRAW_MAIN, (void *)(uintptr_t)color);
  return o;
}

void Ui::later(void (*build)()) {
  if (!s_later) lv_async_call(runLater, nullptr);
  s_later = build;
}

void Ui::cancelLater() {
  if (s_later) lv_async_call_cancel(runLater, nullptr);
  s_later = nullptr;
}
