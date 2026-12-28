"""Builds the UI fonts and icons in firmware/src/ui (FontText.c, FontDigits.c, FontIcons.c).
usage: uiassets.py <Montserrat-VariableFont.ttf>        needs Pillow

  nav_18 .. nav_48        Montserrat, printable ASCII + degree sign; Hebrew falls back to nav_he_20 / nav_he_28
  nav_digits_72/92/220    clock and speeds: digits, '-', ':' only
  nav_icons_20/28/42/120  line icons (24 x 24 grid, 2 units wide), one private-use character each: ui/Icons.h

Montserrat is licensed under the SIL OFL 1.1; the variable font comes with LVGL (tests/src/test_files/fonts)."""
import math, os, re, sys
from PIL import Image, ImageDraw, ImageFont

TTF = sys.argv[1]
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'firmware', 'src', 'ui')
ASCII = [chr(c) for c in range(32, 127)] + ['\u00b0']
DIGITS = list(' -0123456789:')

# name -> (svg path on a 24 x 24 grid)
ICONS = {
    'BACK': 'M15 5l-7 7 7 7', 'NEXT': 'M9 5l7 7-7 7',
    'ROUTE': 'M6 19a2 2 0 1 0 0-4 2 2 0 0 0 0 4zM18 9a2 2 0 1 0 0-4 2 2 0 0 0 0 4zM8 17h7a3.5 3.5 0 0 0 0-7H9a3 3 0 0 1 0-6h5',
    'PIN': 'M12 21s7-6.2 7-11.5A7 7 0 0 0 5 9.5C5 14.8 12 21 12 21zM12 12a2.5 2.5 0 1 0 0-5 2.5 2.5 0 0 0 0 5z',
    'HOME': 'M4 11l8-7 8 7v9h-5v-6H9v6H4z', 'LOCK': 'M6 11h12v9H6zM8 11V8a4 4 0 0 1 8 0v3',
    'FILE': 'M6 3h8l4 4v14H6zM14 3v4h4',
    'PHONE': 'M8 3h8a1.5 1.5 0 0 1 1.5 1.5v15A1.5 1.5 0 0 1 16 21H8a1.5 1.5 0 0 1-1.5-1.5v-15A1.5 1.5 0 0 1 8 3zM11 18h2',
    'GEAR': 'M4 7h9M17.500 7h2.500M4 17h2.500M11 17h9M15 9.5a2.5 2.5 0 1 0 0-5 2.5 2.5 0 0 0 0 5zM9 19.5a2.5 2.5 0 1 0 0-5 2.5 2.5 0 0 0 0 5z',
    'WIFI': 'M3 9.5a13 13 0 0 1 18 0M6 13a8.5 8.5 0 0 1 12 0M9 16.3a4.3 4.3 0 0 1 6 0M12 19.5v.01',
    'SUN': 'M12 16a4 4 0 1 0 0-8 4 4 0 0 0 0 8zM12 2v3M12 19v3M2 12h3M19 12h3M5 5l2 2M17 17l2 2M19 5l-2 2M7 17l-2 2',
    'CLOCK': 'M12 21a9 9 0 1 0 0-18 9 9 0 0 0 0 18zM12 7v5l3.5 2', 'BT': 'M7 7.5l10 9-5 4.5V3l5 4.5-10 9',
    'FOLDER': 'M3 6.5h6l2 2.5h10v10H3z', 'CARD': 'M7 3h8l3 3v15H6V4zM10 6v3M13 6v3', 'HEART': 'M3 12h4l2.5-6 4 12 2.5-6h5',
    'UP': 'M12 16V4M7 9l5-5 5 5M4 20h16',
    'TOUCH': 'M12 13V5M12 5a2 2 0 0 1 2 2v5l4 1.5V17l-2 4h-6l-4-6 2-1 2 2V7a2 2 0 0 1 2-2z',
    'TRASH': 'M5 7h14M10 7V4h4v3M7 7l1 13h8l1-13', 'PLUS': 'M12 5v14M5 12h14', 'MINUS': 'M5 12h14',
    'EDIT': 'M4 20l1-4L16 5l3 3L8 19z', 'MAP': 'M3 6l6-2 6 2 6-2v14l-6 2-6-2-6 2zM9 4v14M15 6v14',
    'PEAK': 'M2.5 19.5l7-12.5 4.500 8 2.500-4 5 8.500zM7.300 11l2.200 2 2.200-2',
    'SPOT': 'M12 18a6 6 0 1 0 0-12 6 6 0 0 0 0 12zM12 2v4M12 18v4M2 12h4M18 12h4',
    'HOTSPOT': 'M12 12v.01M12 12v9M8.500 15.500a5 5 0 0 1 0-7M15.500 8.500a5 5 0 0 1 0 7M5.500 18.500a9.200 9.200 0 0 1 0-13M18.500 5.500a9.200 9.200 0 0 1 0 13',
}
BIG = ['CARD']                                   # the only one in the 120 px font
SMALL = ['WIFI', 'BT', 'CARD', 'HOTSPOT']        # status bar, 20 px


def arc(x0, y0, rx, ry, large, sweep, x1, y1):   # SVG arc (no rotation) -> points
    dx, dy = (x0 - x1) / 2, (y0 - y1) / 2
    lam = dx * dx / (rx * rx) + dy * dy / (ry * ry)
    if lam > 1: rx *= math.sqrt(lam); ry *= math.sqrt(lam)
    q = max(0, (rx * rx * ry * ry - rx * rx * dy * dy - ry * ry * dx * dx) / (rx * rx * dy * dy + ry * ry * dx * dx))
    k = math.sqrt(q) * (-1 if large == sweep else 1)
    cxp, cyp = k * rx * dy / ry, -k * ry * dx / rx
    cx, cy = cxp + (x0 + x1) / 2, cyp + (y0 + y1) / 2
    a0 = math.atan2((dy - cyp) / ry, (dx - cxp) / rx)
    a1 = math.atan2((-dy - cyp) / ry, (-dx - cxp) / rx)
    d = a1 - a0
    if sweep and d < 0: d += 2 * math.pi
    if not sweep and d > 0: d -= 2 * math.pi
    return [(cx + rx * math.cos(a0 + d * i / 24), cy + ry * math.sin(a0 + d * i / 24)) for i in range(1, 25)]


def flatten(path):                               # -> list of polylines
    tok = re.findall(r'[A-Za-z]|-?(?:\d+\.\d+|\.\d+|\d+)', path)
    i, x, y, cmd, out, cur, cx, cy = 0, 0.0, 0.0, '', [], [], 0.0, 0.0
    def num():
        nonlocal i
        i += 1
        return float(tok[i - 1])
    while i < len(tok):
        if tok[i].isalpha(): cmd = tok[i]; i += 1
        rel, c = cmd.islower(), cmd.upper()
        ox, oy = (x, y) if rel else (0, 0)
        if c == 'M':
            x, y = ox + num(), oy + num()
            cur = [(x, y)]; out.append(cur); cmd = 'l' if rel else 'L'
        elif c == 'L': x, y = ox + num(), oy + num(); cur.append((x, y))
        elif c == 'H': x = ox + num(); cur.append((x, y))
        elif c == 'V': y = oy + num(); cur.append((x, y))
        elif c == 'Z': x, y = cur[0]; cur.append((x, y)); cur = [(x, y)]; out.append(cur)
        elif c == 'A':
            rx, ry, _, la, sw = num(), num(), num(), num(), num()
            nx, ny = ox + num(), oy + num()
            cur += arc(x, y, rx, ry, la, sw, nx, ny); x, y = nx, ny
        elif c in 'CS':
            p = [(x, y)]
            if c == 'S': p.append((x, y))
            p += [(ox + num(), oy + num()) for _ in range(2 if c == 'S' else 3)]
            for s in range(1, 17):
                u = s / 16; v = 1 - u
                cur.append(tuple(v**3 * p[0][a] + 3 * v * v * u * p[1][a] + 3 * v * u * u * p[2][a] + u**3 * p[3][a] for a in (0, 1)))
            x, y = p[3]
        else: raise ValueError(cmd)
    return [p for p in out if len(p) > 1]


def icon_image(path, size, width=2.0):
    k = 8
    im = Image.new('L', (size * k, size * k))
    d = ImageDraw.Draw(im)
    s, r = size * k / 24, width * size * k / 48
    for line in flatten(path):
        pts = [(px * s, py * s) for px, py in line]
        d.line(pts, fill=255, width=round(2 * r))
        for px, py in pts: d.ellipse((px - r, py - r, px + r, py + r), fill=255)
    return im.resize((size, size), Image.BOX)


def pack4(im):
    o, hi = [], None
    for v in im.tobytes():
        q = (v * 15 + 127) // 255
        if hi is None: hi = q
        else: o.append(hi << 4 | q); hi = None
    if hi is not None: o.append(hi << 4)
    return o


def emit(name, glyphs, line, base, fallback=None):
    """glyphs: (codepoint, image or None, x offset, y offset of the bottom from the baseline, advance), sorted"""
    data, dsc = [], ['{.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0}']
    for cp, im, ox, oy, adv in glyphs:
        w, h = im.size if im else (0, 0)
        assert w < 256 and h < 256 and adv < 256
        dsc.append('{.bitmap_index = %d, .adv_w = %d, .box_w = %d, .box_h = %d, .ofs_x = %d, .ofs_y = %d}' % (len(data), round(adv * 16), w, h, ox, oy))
        if im: data += pack4(im)
    runs, start = [], 0                          # one tiny cmap per run of consecutive code points
    for i in range(1, len(glyphs) + 1):
        if i == len(glyphs) or glyphs[i][0] != glyphs[i - 1][0] + 1: runs.append((glyphs[start][0], i - start, start + 1)); start = i
    b = 'static LV_ATTRIBUTE_LARGE_CONST const uint8_t %s_bitmap[] = {\n' % name
    for i in range(0, len(data), 24): b += '  ' + ','.join('0x%x' % v for v in data[i:i + 24]) + ',\n'
    b += '};\nstatic const lv_font_fmt_txt_glyph_dsc_t %s_glyphs[] = {\n  %s\n};\n' % (name, ',\n  '.join(dsc))
    b += 'static const lv_font_fmt_txt_cmap_t %s_cmaps[] = {\n' % name
    for cp, n, gid in runs:
        b += '  {.range_start = %d, .range_length = %d, .glyph_id_start = %d, .type = LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY},\n' % (cp, n, gid)
    b += '};\nstatic const lv_font_fmt_txt_dsc_t %s_dsc = {\n  .glyph_bitmap = %s_bitmap, .glyph_dsc = %s_glyphs, .cmaps = %s_cmaps, .cmap_num = %d, .bpp = 4,\n};\n' % (name, name, name, name, len(runs))
    b += ('const lv_font_t %s = {\n  .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt, .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,\n'
          '  .line_height = %d, .base_line = %d, .subpx = LV_FONT_SUBPX_NONE, .dsc = &%s_dsc,%s\n};\n\n') % (name, line, base, name, ' .fallback = &%s,' % fallback if fallback else '')
    print('%-16s %3d glyphs %6d bytes' % (name, len(glyphs), len(data)))
    return b


def text_font(name, size, weight, chars, fallback=None):
    f = ImageFont.truetype(TTF, size, layout_engine=ImageFont.Layout.BASIC)
    f.set_variation_by_axes([weight])
    g = []
    for ch in sorted(chars):
        x0, y0, x1, y1 = f.getbbox(ch, anchor='ls')
        im = None
        if x1 > x0 and y1 > y0 and ch != ' ':
            im = Image.new('L', (x1 - x0, y1 - y0))
            ImageDraw.Draw(im).text((-x0, -y0), ch, font=f, fill=255, anchor='ls')
        g.append((ord(ch), im, x0 if im else 0, -y1 if im else 0, f.getlength(ch)))
    digits_only = '0' in chars and 'a' not in chars
    up = -f.getbbox('0', anchor='ls')[1] + 2 if digits_only else round(size * 0.93)
    down = 2 if digits_only else round(size * 0.25)
    return emit(name, g, up + down, down, fallback)


def icon_font(name, size, names, width=2.0):
    g = [(0xE000 + list(ICONS).index(n), icon_image(ICONS[n], size, width), 0, 0, size) for n in sorted(names, key=list(ICONS).index)]
    return emit(name, g, size, 0)


HEAD = '// Generated by tools/scripts/uiassets.py - do not edit.\n#include <lvgl.h>\n\n'


def write(file, body):
    open(os.path.join(OUT, file), 'w', encoding='utf-8', newline='\n').write(body)


write('FontText.c', HEAD + 'extern const lv_font_t nav_he_20;\nextern const lv_font_t nav_he_28;\n\n' +
      text_font('nav_18', 18, 500, ASCII, 'nav_he_20') + text_font('nav_20', 20, 600, ASCII, 'nav_he_20') +
      text_font('nav_23', 23, 600, ASCII, 'nav_he_20') + text_font('nav_28', 28, 600, ASCII, 'nav_he_28') +
      text_font('nav_34', 34, 600, ASCII, 'nav_he_28') + text_font('nav_48', 48, 600, ASCII, 'nav_he_28'))
write('FontDigits.c', HEAD + ''.join(text_font('nav_digits_%d' % s, s, 600, DIGITS) for s in (72, 92, 220)))
write('FontIcons.c', HEAD + icon_font('nav_icons_20', 20, SMALL, 2.3) + icon_font('nav_icons_28', 28, ICONS) + icon_font('nav_icons_42', 42, ICONS) + icon_font('nav_icons_120', 120, BIG))
h = '// Generated by tools/scripts/uiassets.py - do not edit.\n// Line icons: characters of the fonts nav_icons_28 and nav_icons_42; nav_icons_120: IC_CARD, nav_icons_20: status bar icons only.\n#pragma once\n\n'
for i, n in enumerate(ICONS): h += '#define IC_%-7s "%s"\n' % (n, ''.join('\\x%02X' % c for c in chr(0xE000 + i).encode()))
write('Icons.h', h)
