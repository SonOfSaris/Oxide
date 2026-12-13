# SPDX-License-Identifier: GPL-2.0-or-later
#
# The draft drawings of each theme console's controller port: the dashed outline
# Oxide draws for an empty slot, plus the inner details (pins, tongues, bezels,
# lettering) that were drawn for the drafts and left out of the app.
#
#   python drafts.py            writes drafts.html beside this file: every theme
#                               twice, with details and outline only
#   python drafts.py ov ID LEFT TOP WIDTH [x] [y] [fixed]
#                               prints JavaScript that lays theme ID's drawing over
#                               a photo open in a browser, for checking its shape
#
# drafts.png is drafts.html rendered by Edge:
#   msedge --headless=new --force-device-scale-factor=1.5 --window-size=956,2510
#          --screenshot=drafts.png drafts.html
#
# Each shape is in its own units: millimetres where a connector drawing gave them,
# otherwise pixels of the photo it was measured on. docs/controller-ports.md has
# the sources. tools/gipui/gipui.cpp (PortOutline) draws the outlines from the
# same numbers.
import json, math, sys

def f(v): return ('%.2f' % v).rstrip('0').rstrip('.')

class P:
    def __init__(s): s.c = []
    def M(s, x, y): s.c.append(('M', x, y)); return s
    def L(s, x, y): s.c.append(('L', x, y)); return s
    def Q(s, cx, cy, x, y): s.c.append(('Q', cx, cy, x, y)); return s
    def A(s, rx, ry, large, sweep, x, y): s.c.append(('A', rx, ry, large, sweep, x, y)); return s
    def Z(s): s.c.append(('Z',)); return s
    def d(s, k=1, ox=0, oy=0):
        out = []
        for c in s.c:
            if c[0] in 'ML': out.append('%s%s %s' % (c[0], f(c[1]*k+ox), f(c[2]*k+oy)))
            elif c[0] == 'Q': out.append('Q%s %s %s %s' % (f(c[1]*k+ox), f(c[2]*k+oy), f(c[3]*k+ox), f(c[4]*k+oy)))
            elif c[0] == 'A': out.append('A%s %s 0 %d %d %s %s' % (f(c[1]*k), f(c[2]*k), c[3], c[4], f(c[5]*k+ox), f(c[6]*k+oy)))
            else: out.append('Z')
        return ''.join(out)

def rrect(x, y, w, h, r):
    r = min(r, w/2, h/2)
    p = P().M(x+r, y).L(x+w-r, y)
    if r: p.A(r, r, 0, 1, x+w, y+r)
    p.L(x+w, y+h-r)
    if r: p.A(r, r, 0, 1, x+w-r, y+h)
    p.L(x+r, y+h)
    if r: p.A(r, r, 0, 1, x, y+h-r)
    p.L(x, y+r)
    if r: p.A(r, r, 0, 1, x+r, y)
    return p.Z()

def round_poly(pts, r):
    # a closed polygon with each corner eased by a curve; r is one radius or one per corner
    n = len(pts); rs = r if isinstance(r, (list, tuple)) else [r]*n
    p = P(); first = True
    for i in range(n):
        a, v, b = pts[i-1], pts[i], pts[(i+1) % n]
        def toward(q, dist):
            dx, dy = q[0]-v[0], q[1]-v[1]; ln = math.hypot(dx, dy)
            t = min(dist, ln/2)/ln
            return (v[0]+dx*t, v[1]+dy*t)
        i0, o0 = toward(a, rs[i]), toward(b, rs[i])
        if first: p.M(*i0); first = False
        else: p.L(*i0)
        if rs[i]: p.Q(v[0], v[1], o0[0], o0[1])
    return p.Z()

# element kinds: ('o', P) dashed outline, ('d', P) thin detail line, ('c', cx, cy, r) thin circle,
# ('dot', cx, cy, r) filled dot, ('oc', cx, cy, r) dashed circle
def usb_a(ox=0):
    return [('o', rrect(ox, 0, 12.5, 5.12, 0.4)), ('d', rrect(ox+1.0, 0.8, 10.5, 1.85, 0.2))]

def xbox_one():
    return dict(e=usb_a(), box=(0, 0, 12.5, 5.12), width=96, ref=('usb_a', 12.5, 5.12))

def xbox_series():
    e = usb_a() + [('oc', 18.75, 2.56, 3.1)]
    return dict(e=e, box=(0, -0.54, 21.85, 5.66), width=140)

def xbox_360():
    e = usb_a(0) + usb_a(18.75) + [('d', rrect(-5, -3.4, 41.25, 11.92, 5.96))]
    return dict(e=e, box=(-5, -3.4, 36.25, 8.52), width=166)

def xbox_og():
    # The console's socket on a straight-on photo is 403 x 200 and its plug 403 x 191;
    # the outline is drawn between the two, 2.06 : 1.
    W, H = 412, 200
    e = [('o', rrect(0, 0, W, H, 100)), ('d', rrect(31.5, 22, 350, 155, 77.5)), ('d', rrect(81.5, 90, 255, 57, 8))]
    for x in (113.5, 164.5, 202.5, 240.5, 289.5):
        e.append(('d', rrect(x - 11, 77, 22, 13, 2)))
    return dict(e=e, box=(0, 0, W, H), width=96, ref=('xbox', W, H))

def ps_port():
    p = P().M(8, 0).L(437, 0).A(8, 8, 0, 1, 445, 8).L(445, 43).A(42, 48, 0, 1, 403, 91).L(42, 91).A(42, 48, 0, 1, 0, 43).L(0, 8).A(8, 8, 0, 1, 8, 0).Z()
    e = [('o', p)]
    for x0, x1 in ((24, 152), (162, 284), (295, 422)):
        e.append(('d', rrect(x0, 23, x1-x0, 45, 9)))
    for x in (47, 90, 133, 180, 222, 266, 312, 355, 400):
        e.append(('dot', x, 46, 6.5))
    return e

def playstation():
    e = ps_port() + [('d', rrect(-41, -139, 523, 274, 36)), ('d', rrect(-13, -117, 472, 88, 7)),
                     ('d', P().M(29, -105).L(29, -41)), ('d', P().M(416, -105).L(416, -41)), ('t', 223, -62, 'MEMORY CARD')]
    return dict(e=e, box=(-41, -139, 482, 135), width=164, ref=('ps_port', 445, 91))

def playstation2():
    e = ps_port() + [('d', P().M(204, -62).L(222.5, -34).L(241, -62))]
    return dict(e=e, box=(0, -62, 445, 91), width=140)

def ps5():
    return dict(e=[('o', rrect(0, 0, 8.34, 2.56, 1.28)), ('d', rrect(0.83, 0.93, 6.69, 0.7, 0.2))], box=(0, 0, 8.34, 2.56), width=104, ref=('usb_c', 8.34, 2.56))

def nes_shape(x, y, w, h, r, cutx, cuty):
    return round_poly([(x, y), (x+w-cutx, y), (x+w, y+cuty), (x+w, y+h), (x, y+h)], [r, r*0.6, r*0.6, r, r])

def nes():
    W, H = 63, 101.7
    e = [('o', nes_shape(0, 0, W, H, 9, 30, 35.8)),
         ('d', nes_shape(10, 10.6, 44.4, 81.9, 8, 28.6, 26.6)),
         ('d', rrect(-8.6, -7.7, 79.3, 117.4, 9))]
    for row, yy in enumerate((22.9, 41.5, 60.7, 78.8)):
        e.append(('c', 22.05, yy, 7.2))
        if row: e.append(('c', 40.95, yy, 7.2))
    return dict(e=e, box=(-8.6, -7.7, 70.7, 109.7), height=100, ref=('nes', W, H))

def snes():
    W, H, R = 35.8, 9.9, 4.95
    p = P().M(R, 0).L(W-1, 0).A(1, 1, 0, 1, W, 1).L(W, H-1).A(1, 1, 0, 1, W-1, H).L(R, H).A(R, R, 0, 1, R, 0).Z()
    i3 = P().M(5.0, 2.35).L(14.9, 2.35).A(0.5, 0.5, 0, 1, 15.4, 2.85).L(15.4, 7.05).A(0.5, 0.5, 0, 1, 14.9, 7.55).L(5.0, 7.55).A(2.6, 2.6, 0, 1, 5.0, 2.35).Z()
    e = [('o', p), ('d', i3), ('d', rrect(16.85, 2.35, 17.1, 5.2, 0.5))]
    for x in (4.9, 8.9, 12.9, 19.4, 23.4, 27.4, 31.4):
        e.append(('dot', x, 4.95, 1.15))
    return dict(e=e, box=(0, 0, W, H), width=136, ref=('snes', W, H))

def n64():
    def arch(x, y, w, h, rc):
        r = w/2
        return P().M(x, y+r).A(r, r, 0, 1, x+w, y+r).L(x+w, y+h-rc).A(rc, rc, 0, 1, x+w-rc, y+h).L(x+rc, y+h).A(rc, rc, 0, 1, x, y+h-rc).Z()
    e = [('o', arch(13, 15, 74, 56, 8)), ('d', arch(21, 24, 58, 40, 5)), ('c', 50, 50, 50)]
    for x in (32, 50, 68): e.append(('c', x, 52.8, 6.6))
    return dict(e=e, box=(0, 0, 100, 100), width=96, ref=('n64', 74, 56, 13, 15), dots=('below', 50, 84, 7, 2.6))

def gamecube():
    R, cut = 50, 0.70
    hc = math.sqrt(R*R - (cut*R)**2); top = R - cut*R
    side, bend, fil = math.asin(cut), 0.16, 7.7   # the same corner Oxide's DrawPort makes
    cr = (R + R*math.cos(-side+bend), R + R*math.sin(-side+bend)); cl = (2*R - cr[0], cr[1])
    p = P().M(R-hc+fil, top).L(R+hc-fil, top).Q(R+hc, top, cr[0], cr[1]).A(R, R, 1, 1, cl[0], cl[1]).Q(R-hc, top, R-hc+fil, top).Z()
    e = [('o', p), ('d', rrect(15.5, 39, 69, 22, 4))]
    return dict(e=e, box=(0, top, 100, 100), width=77.8, ref=('gamecube', 100, 100 - top, 0, top), dots=('above', 50, 0, 8, 2.8))

def wii():
    W, H, r = 270, 155, 22
    pts = [(0, 0), (95, 0), (105, 25), (165, 25), (175, 0), (W, 0), (W, H), (0, H)]
    e = [('o', round_poly(pts, [r, 6, 6, 6, 6, r, r, r])), ('d', rrect(83, 63, 110, 44, 5)),
         ('d', rrect(-52, 62, 26, 26, 3)), ('d', rrect(W+26, 62, 26, 26, 3))]
    return dict(e=e, box=(-52, 0, W+52, H), width=132, ref=('wii', W, H))

def switch():
    L, H = 573, 60
    e = [('o', rrect(0, 0, L, H, 9)), ('d', rrect(117, 16, 57, 28, 9)), ('d', rrect(389, 16, 58, 28, 9)),
         ('c', 345, 30, 13), ('dot', 345, 30, 6)]
    for x in (223, 250, 277, 302): e.append(('d', rrect(x-5.5, 24.5, 11, 11, 1)))
    e.append(('d', rrect(467, 7, 100, 46, 3)))
    for x in (490, 517, 544): e.append(('d', P().M(x-9, 18).L(x+5, 30).L(x-9, 42)))
    return dict(e=e, box=(0, 0, L, H), width=172, ref=('switch', L, H))

def gameboy():
    W, H = 100, 50
    e = [('o', round_poly([(0, 0), (W, 0), (W, 36.5), (W-14, H), (14, H), (0, 36.5)], [3, 3, 2, 2, 2, 2])),
         ('d', rrect(19, 15.5, 60, 12.5, 1.5)), ('d', rrect(-23, -38.5, 152, 26.5, 8)), ('t', 53, -21, 'EXT. CONNECTOR')]
    return dict(e=e, box=(-23, -38.5, 129, H), width=137, ref=('gameboy', W, H))

def de9(r):
    W, H, inset = 16.92, 8.36, 1.475
    e = [('o', round_poly([(0, 0), (W, 0), (W-inset, H), (inset, H)], r))]
    for i in range(5): e.append(('dot', 8.46 + (i-2)*2.76, 2.76, 0.62))
    for i in range(4): e.append(('dot', 8.46 + (i-1.5)*2.76, 5.60, 0.62))
    return e, W, H

def genesis():
    e, W, H = de9(2.0)
    e.append(('d', rrect(-3.2, -2.4, W+6.4, H+4.8, 2.6)))
    return dict(e=e, box=(-3.2, -2.4, W+3.2, H+2.4), width=132, ref=('de9', W, H))

def atari():
    e, W, H = de9(0.9)
    e.append(('d', P().M(-2.6, H+2.6).L(-2.6, -2.6).L(W+2.6, -2.6).L(W+2.6, H+2.6)))
    return dict(e=e, box=(-2.6, -2.6, W+2.6, H+2.6), width=126)

def dreamcast():
    W, H = 180, 152
    p = P().M(18, 0).L(162, 0).A(18, 18, 0, 1, 180, 18).L(180, 87).A(90, 65, 0, 1, 90, 152).A(90, 65, 0, 1, 0, 87).L(0, 18).A(18, 18, 0, 1, 18, 0).Z()
    rec = P().M(-18, -28).L(198, -28).A(30, 30, 0, 1, 228, 2).L(228, 100).A(138, 102, 0, 1, 90, 202).A(138, 102, 0, 1, -48, 100).L(-48, 2).A(30, 30, 0, 1, -18, -28).Z()
    e = [('o', p), ('d', rrect(45, 62, 90, 40, 5)), ('d', rec)]
    return dict(e=e, box=(-48, -28, 228, 202), width=108, ref=('dreamcast', W, H))

THEMES = [
 # id, name, card, border, text, muted, bg, rounding, shape, note
 ('xboxone', 'Xbox One', 0x1C1F26, 0x3B404D, 0xE6EBF0, 0x8A929E, 0x171A1F, 4, xbox_one, 'USB-A'),
 ('xboxseries', 'Xbox Series X|S', 0x1A1B1D, 0x2E3033, 0xF0F0F0, 0x8E9196, 0x0C0C0D, 6, xbox_series, 'USB-A and the Pair button'),
 ('xbox360', 'Xbox 360', 0xFFFFFF, 0xC3C8CE, 0x22262A, 0x646C76, 0xE4E7EA, 6, xbox_360, 'Two USB-A behind the door'),
 ('ps1', 'PlayStation', 0xE9EAEB, 0xA2A4A9, 0x1E1F22, 0x52555B, 0xCDCED1, 3, playstation, 'Port under the memory card slot'),
 ('ps2', 'PlayStation 2', 0x171A21, 0x2A2F3B, 0xE7E9EF, 0x878D9A, 0x0A0B0F, 2, playstation2, 'Same port, chevron above'),
 ('ps5', 'PlayStation 5', 0x16203D, 0x2A365E, 0xF2F4FA, 0x8E98B8, 0x0B1020, 10, ps5, 'USB-C'),
 ('nes', 'NES', 0x313132, 0x4C4C4E, 0xE9E8E4, 0xA09F9A, 0x1E1E1F, 0, nes, '7-pin socket'),
 ('snes', 'Super Nintendo', 0xE9E9EE, 0xA4A3B3, 0x211F2D, 0x58566A, 0xD0D0D7, 5, snes, '7-pin socket (port 1)'),
 ('n64', 'Nintendo 64', 0x2B2D34, 0x41444D, 0xEDEDED, 0x9A9EA8, 0x1D1E23, 6, n64, '3-pin socket in its ring'),
 ('gamecube', 'GameCube', 0x282144, 0x40376A, 0xEFEBF9, 0xA59DC4, 0x1A152C, 8, gamecube, 'As now, plus the tongue'),
 ('wii', 'Wii', 0xFFFFFF, 0xCBD3DC, 0x283039, 0x66717D, 0xECEFF3, 12, wii, 'Wii Remote extension connector'),
 ('switch', 'Nintendo Switch', 0x2A2A2D, 0x3D3D41, 0xF1F1F1, 0x9C9CA1, 0x1B1B1D, 12, switch, 'Joy-Con rail edge'),
 ('gameboy', 'Game Boy', 0x9BBC0F, 0x306230, 0x0F380F, 0x306230, 0x9BBC0F, 0, gameboy, 'Link port (EXT. CONNECTOR)'),
 ('genesis', 'Genesis', 0x1A1A1A, 0x343434, 0xEDEDED, 0x939393, 0x0B0B0B, 3, genesis, '9-pin D on its panel'),
 ('dreamcast', 'Dreamcast', 0xFFFFFF, 0xCDCDC5, 0x25272A, 0x676A6F, 0xEBEBE6, 8, dreamcast, 'Socket in its scooped recess'),
 ('atari2600', 'Atari 2600', 0x281D13, 0x4B3726, 0xF2E7D7, 0xA9957C, 0x16100B, 0, atari, '9-pin D in its notch'),
 # added after the first sixteen
 ('ps3', 'PlayStation 3', 0x17171B, 0x35363D, 0xEDEEF2, 0x8C8E97, 0x08080A, 6, xbox_one, 'USB-A'),
 ('xbox', 'Xbox', 0x0F190D, 0x2B4A20, 0xE2F4C8, 0x84A070, 0x050805, 3, xbox_og, 'Its controller port'),
]

def hexc(c): return '#%06X' % c
def mix(a, b, t):
    out = 0
    for sh in (16, 8, 0):
        x, y = (a >> sh) & 255, (b >> sh) & 255
        out |= int(x + (y - x) * t + 0.5) << sh
    return out

AW, AH = 190, 134

def art(shape, slot):
    x0, y0, x1, y1 = shape['box']
    k = shape['width'] / (x1 - x0) if 'width' in shape else shape['height'] / (y1 - y0)
    ox = AW/2 - (x0 + x1)/2 * k; oy = AH/2 - (y0 + y1)/2 * k
    out = []
    for el in shape['e']:
        if el[0] == 'o': out.append('<path class="o" d="%s"/>' % el[1].d(k, ox, oy))
        elif el[0] == 'd': out.append('<path class="d" d="%s"/>' % el[1].d(k, ox, oy))
        elif el[0] == 'c': out.append('<circle class="d" cx="%s" cy="%s" r="%s"/>' % (f(el[1]*k+ox), f(el[2]*k+oy), f(el[3]*k)))
        elif el[0] == 'oc': out.append('<circle class="o" cx="%s" cy="%s" r="%s"/>' % (f(el[1]*k+ox), f(el[2]*k+oy), f(el[3]*k)))
        elif el[0] == 't': out.append('<text x="%s" y="%s">%s</text>' % (f(el[1]*k+ox), f(el[2]*k+oy), el[3]))
        elif el[0] == 'dot': out.append('<circle class="t" cx="%s" cy="%s" r="%s"/>' % (f(el[1]*k+ox), f(el[2]*k+oy), f(max(el[3]*k, 1.3))))
    if 'dots' in shape:
        where, cx, cy, gap, r = shape['dots']
        if where == 'above': cy = y0 - 9 / k
        for i in range(slot):
            out.append('<circle class="t" cx="%s" cy="%s" r="%s"/>' % (f((cx + (i - (slot-1)/2) * gap) * k + ox), f(cy*k+oy), f(r)))
    return ''.join(out)

def refs():
    out = {}
    for t in THEMES:
        s = t[8]()
        if 'ref' in s:
            r = s['ref']; ox = -(r[3] if len(r) > 3 else 0); oy = -(r[4] if len(r) > 4 else 0)
            out[t[0]] = dict(w=r[1], h=r[2], d=[el[1].d(1, ox, oy) for el in s['e'] if el[0] in 'od'])
    return out

def overlay_js(tid, left, top, width, flipx=False, flipy=False, fixed=False):
    r = refs()[tid]; w, h = r['w'], r['h']; k = width / w
    tr = 'translate(%s,%s) scale(%s,%s)' % (w if flipx else 0, h if flipy else 0, -1 if flipx else 1, -1 if flipy else 1)
    paths = ''.join('<path d="%s"/>' % d for d in r['d'])
    return ("(function(){document.querySelectorAll('.ovl').forEach(e=>e.remove());const s=document.createElementNS('http://www.w3.org/2000/svg','svg');s.setAttribute('class','ovl');"
            "s.setAttribute('style','position:%s;left:%spx;top:%spx;overflow:visible;pointer-events:none;z-index:9');s.setAttribute('width','%s');s.setAttribute('height','%s');"
            "s.setAttribute('viewBox','0 0 %s %s');s.innerHTML='<g transform=\"%s\" fill=\"none\" stroke=\"#ff2bd6\" stroke-width=\"%s\">%s</g>';document.body.appendChild(s);return 'ok'})()"
            % ('fixed' if fixed else 'absolute', f(left), f(top), f(width), f(h*k), f(w), f(h), tr, f(2.2/k), paths))

def card(t, i, plain):
    tid, name, card_, border, text, muted, bg, rnd, fn, note = t
    slot = i % 4 + 1; ink = hexc(mix(card_, muted, 0.5))
    return ('<div class="%s"><p class="h">%s</p><p class="n">%s</p>'
            '<div style="background:%s;padding:8px;border-radius:12px"><div style="background:%s;border:1px solid %s;border-radius:%dpx;padding:7px 8px 9px">'
            '<div style="display:flex;justify-content:space-between;font-size:12px"><span style="color:%s">Slot %d</span><span style="color:%s">Empty</span></div>'
            '<svg viewBox="0 0 %d %d" style="stroke:%s;fill:%s">%s</svg>'
            '<p class="c" style="color:%s">No virtual pad</p><p class="c" style="color:%s;margin-top:2px">Drop a controller here</p></div></div></div>'
            % ('nd' if plain else '', '&nbsp;' if plain else name, 'Outline only' if plain else note, hexc(bg), hexc(card_), hexc(border), rnd,
               hexc(text), slot, hexc(muted), AW, AH, ink, ink, art(fn(), slot), hexc(muted), hexc(muted)))

def page():
    css = ('body{margin:18px;width:920px;font-family:Segoe UI,sans-serif;background:#fff;color:#111}p{margin:0}'
           '.g{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:16px 10px}svg{display:block;width:100%;height:auto}'
           '.o{fill:none;stroke-width:4.8;stroke-dasharray:9 6;stroke-linejoin:round}.d{fill:none;stroke-width:1.5}'
           '.nd .d,.nd .t,.nd text{display:none}text{stroke:none;font-size:11px;text-anchor:middle}'
           '.h{font-size:14px;font-weight:600}.n{font-size:12px;color:#555;margin:0 0 6px}.c{font-size:12px;text-align:center}')
    cells = ''.join(card(t, i, False) + card(t, i, True) for i, t in enumerate(THEMES))
    return '<!doctype html><meta charset="utf-8"><style>%s</style><body><div class="g">%s</div>' % (css, cells)

if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == 'ov':
        a = sys.argv[2:]
        print(overlay_js(a[0], float(a[1]), float(a[2]), float(a[3]), 'x' in a[4:], 'y' in a[4:], 'fixed' in a[4:]))
    else:
        import os
        out = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'drafts.html')
        open(out, 'w', encoding='utf-8', newline='\n').write(page())
        print('wrote', out)
