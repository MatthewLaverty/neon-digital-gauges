"""Export round-gauge art for the firmware, for either round screen (replaces export_tach_demo_art.py, 2026-11-30).

    python3 tools/alt-faces/export_round_art.py tach 2.8c     -> firmware/tach-demo/tach_demo/tach_art_480.h
    python3 tools/alt-faces/export_round_art.py tach 4c       -> firmware/tach-demo/tach_demo/tach_art_720.h
    python3 tools/alt-faces/export_round_art.py speedo 2.8c   -> firmware/speedo/speedo_main/speedo_art_480.h
    python3 tools/alt-faces/export_round_art.py speedo 4c     -> firmware/speedo/speedo_main/speedo_art_720.h

Everything is rendered straight from the 10 px/mm masters (art/faces/cluster_master_10pxmm.png,
art/needles/needle_master_10pxmm.png) at the final screen scale, so the 720 px art is not upsampled 480 px art.
Scale rule (owner 2026-10-26, "maximize display size"): the outermost printed pixel sits OUTER_MARGIN_MM inside the
opening. Openings: overlay v4 tach r 34.31 mm (2.8C at the tach position), overlay v4 speedo O100.0 (4C at the
speedo position; the tach may move there, owner 2026-11-30). The speedo on the 2.8C is a bench layout test only, so
its "opening" is the screen edge less 0.1 mm.
Angle convention: 0 = straight up, positive = clockwise. Tach rpm angle = -115.6 + rpm*0.02885. Speedo: ticks measured
on speedo_480.png at -115.4 (0 mph) and +116.0 (150 mph), 15.427 deg per 10 mph (PLAN: 231.4 deg sweep).
Geometry that was laid out on the 480 px tach face (boost dial, RPMX1000 label, ODO readout) is mapped about the pivot
by G = (screen px per stock mm) / (480 px per stock mm)."""
import sys, json, numpy as np, cv2
from PIL import Image, ImageFont
for p in ('tools/night', 'tools/odo', 'tools/alt-faces'): sys.path.insert(0, p)
import night_preview as npv, seg7, boost_face as bf, speedo_data_face as sdf

GAUGE, BOARD = sys.argv[1], sys.argv[2]
BOARDS = {'2.8c': dict(px=480, mm=70.13), '4c': dict(px=720, mm=101.52)}   # screen px and visible diameter (Waveshare)
OPEN_R_MM = {('tach', '2.8c'): 34.31, ('tach', '4c'): 50.0, ('speedo', '4c'): 50.0, ('speedo', '2.8c'): 70.13 / 2 - 0.1}
OUT = {'tach': 'firmware/tach-demo/tach_demo/tach_art_%d.h', 'speedo': 'firmware/speedo/speedo_main/speedo_art_%d.h'}
OUTER_MARGIN_MM = 0.1
PV = {'speedo': (2048, 700), 'tach': (3126, 736)}            # needle pivots, master face px (tools/face-extract/export.py)
SH = {'speedo': (-0.43, 0.14), 'tach': (-8.08, -6.41)}       # face px = hole-frame px + SH (same file)
W = BOARDS[BOARD]['px']; SPX = W / BOARDS[BOARD]['mm']; OPEN_R = OPEN_R_MM[(GAUGE, BOARD)]; C0 = W / 2
F = json.load(open('art/faces/faces.json'))['gauges'][GAUGE]; NJ = json.load(open('art/needles/needles.json'))
N = NJ['gauges'][GAUGE]; NT = NJ['gauges']['tach']
PPM480 = F['px_per_mm']

# ---- scale: outermost print of the 480 px face (radius in stock mm) lands OUTER_MARGIN_MM inside the opening
f480 = np.asarray(Image.open(f'art/faces/{GAUGE}_480.png').convert('RGB')).astype(float)
yy, xx = np.mgrid[:480, :480]; R480 = np.hypot(xx + .5 - 240, yy + .5 - 240)
lit_mm = R480[f480.max(-1) > 60].max() / PPM480
P = (OPEN_R - OUTER_MARGIN_MM) * SPX / lit_mm               # screen px per stock mm
G = P / PPM480                                               # 480-px tach-face geometry -> this screen
ART_SCALE = P / SPX                                          # fraction of stock size on the screen
print(f'{GAUGE} on {BOARD}: {P:.3f} px per stock mm, art {ART_SCALE:.3f} of stock, outer print r {OPEN_R - OUTER_MARGIN_MM:.2f} mm')

def rgb565(a): a = a.astype(np.uint16); return ((a[..., 0] >> 3) << 11) | ((a[..., 1] >> 2) << 5) | (a[..., 2] >> 3)
def rle(v):
    v = v.ravel(); out = []; i = 0
    while i < len(v):
        j = i
        while j < len(v) and v[j] == v[i] and j - i < 65535: j += 1
        out += [j - i, int(v[i])]; i = j
    return out
def m480(x, y): return C0 + G * (x - 240), C0 + G * (y - 240)   # 480 tach-face px -> screen px

# ---- face from the master, with the stock hole mask (as export.py) and the round opening
master = np.asarray(Image.open('art/faces/cluster_master_10pxmm.png').convert('RGB'))
s = P / 10.0; px, py = PV[GAUGE]; t = SH[GAUGE]
M = np.array([[s, 0, C0 - s * px], [0, s, C0 - s * py]], np.float32)
src = cv2.GaussianBlur(master, (0, 0), 0.45 / s) if s < 1 else master
face = cv2.warpAffine(src, M, (W, W), flags=cv2.INTER_AREA if s < 1 else cv2.INTER_CUBIC, borderValue=(0, 0, 0)).astype(float)
S_ = json.load(open('tools/face-extract/overlay_mm.json'))['shapes'][GAUGE]
hp = np.c_[(np.asarray(S_)[:, 0] + 205) * 10, (68 - np.asarray(S_)[:, 1]) * 10] + np.array(t)   # hole outline, face px
hh = np.c_[hp, np.ones(len(hp))] @ M.T; hm = np.zeros((W, W), np.uint8); cv2.fillPoly(hm, [np.round(hh).astype(np.int32)], 255)
hm = cv2.GaussianBlur(cv2.dilate(hm, cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (int(6 * s * 10) | 1,) * 2)), (0, 0), 2 * W / 480) / 255.0
YY, XX = np.mgrid[:W, :W]; RR = np.hypot(XX + .5 - C0, YY + .5 - C0)
face = face * hm[..., None] * (RR <= OPEN_R * SPX + 1)[..., None]
HALO_R = F['hub_radius_mm'] * P
def night_of(img):
    n = npv.night_face(np.clip(img, 0, 255).astype(np.uint8)); h = npv.halo(n.shape, (C0, C0), HALO_R)
    return n * (1 - h[..., None]) + npv.C[npv.H['color']] * h[..., None]
faces = [('day', face), ('night', night_of(face))]
if GAUGE == 'tach':   # boost face (2026-11-29): RPMX1000 label removed, boost sub-dial at half the tach tick radius
    bface = face.copy(); x0, y0 = m480(170, 149); x1, y1 = m480(310, 174)
    bface[int(y0):int(np.ceil(y1)), int(x0):int(np.ceil(x1))] = 0
    BOOST_RO = 214.0 / 2 * G; dial = bf.build(BOOST_RO); Sd = dial.shape[0]; b0 = int(round(C0 - Sd / 2))
    bface[b0:b0 + Sd, b0:b0 + Sd] = np.maximum(bface[b0:b0 + Sd, b0:b0 + Sd], dial[..., None] * 255)
    faces += [('boost_day', bface), ('boost_night', night_of(bface))]

L = [f'// Generated by tools/alt-faces/export_round_art.py {GAUGE} {BOARD} -- do not edit.',
     f'// {W}x{W}: {P:.3f} px per stock mm, art {ART_SCALE:.3f} of stock; outer print at r {OPEN_R - OUTER_MARGIN_MM:.2f} mm, opening r {OPEN_R:.2f} mm.',
     '#pragma once', '#include <stdint.h>', f'#define ART_W {W}', f'#define FACE_PIVOT_X {C0:.1f}f', f'#define FACE_PIVOT_Y {C0:.1f}f',
     f'#define OPENING_R_PX {OPEN_R * SPX:.1f}f']
for nm, im in faces:
    r = rle(rgb565(np.clip(im, 0, 255).astype(np.uint8))); L.append(f'static const uint16_t face_{nm}_rle[{len(r)}] = {{' + ','.join(map(str, r)) + '};')
    print(nm, 'rle words', len(r)); Image.fromarray(np.clip(im, 0, 255).astype(np.uint8)).save(f'/tmp/{GAUGE}_{W}_{nm}.png')

# ---- needle from the master (points up, pivot at master pivot_px); speedo stretches the length only (needle_art.py)
nm_img = Image.open('art/needles/needle_master_10pxmm.png').convert('RGBA'); na = np.asarray(nm_img).astype(np.float32)
mpx, mpy = NJ['master']['pivot_px']
def needle(sx, sy, minw=1):
    h, w = na.shape[:2]; Wn = max(minw, int(np.ceil(w * sx)) | 1); Hn = int(np.ceil(h * sy)) + 2
    Mn = np.array([[sx, 0, (Wn - 1) / 2 - sx * mpx], [0, sy, (Hn - 2) - sy * mpy]], np.float32)
    a = cv2.warpAffine(cv2.GaussianBlur(na[..., 3], (0, 0), 0.45 / min(sx, sy)), Mn, (Wn, Hn), flags=cv2.INTER_LINEAR)
    rgba = np.zeros((Hn, Wn, 4), np.uint8); rgba[..., :3] = na[mpy - 20, mpx, :3]; rgba[..., 3] = np.clip(a, 0, 255)
    return rgba, ((Wn - 1) / 2, Hn - 2)
def colour(rgba, night):
    Image.fromarray(rgba, 'RGBA').save('/tmp/_needle.png'); return np.asarray(npv.needle_img('/tmp/_needle.png', night))
def emit_needle(pre, rgba, pv):
    for nm, nt in (('day', False), ('night', True)):
        c = colour(rgba, nt)
        L.append(f'static const uint16_t {pre}_{nm}_rgb[{c.shape[0] * c.shape[1]}] = {{' + ','.join(map(str, rgb565(c[..., :3]).ravel())) + '};')
        L.append(f'static const uint8_t {pre}_{nm}_a[{c.shape[0] * c.shape[1]}] = {{' + ','.join(map(str, c[..., 3].ravel())) + '};')
    P_ = pre.upper(); L.extend([f'#define {P_}_W {rgba.shape[1]}', f'#define {P_}_H {rgba.shape[0]}', f'#define {P_}_PIVOT_X {pv[0]:.1f}f', f'#define {P_}_PIVOT_Y {pv[1]:.1f}f'])
sx = P / 10.0; sy = sx * (N['length_mm'] / NJ['master']['length_mm']) if GAUGE == 'speedo' else sx
emit_needle('needle', *needle(sx, sy))
if GAUGE == 'tach':
    kb = bf.GEOM['needle_len'] * (214.0 / 2) / NT['pivot_px'][1]     # boost needle length / tach needle length (480 px design)
    emit_needle('bneedle', *needle(sx * kb, sx * kb, 3))
    L += [f"#define BOOST_A0 {bf.GEOM['a0']:.2f}f   // deg at -0.10 MPa, clockwise from up", f"#define BOOST_DEG_PER_MPA {bf.GEOM['step'] / 0.01:.1f}f",
          '#define BOOST_MPA_MIN -0.10f', '#define BOOST_MPA_MAX 0.15f']
# ---- hub cap (needle_art.py recipe at this scale)
r = F['hub_radius_mm'] * P; D = int(np.ceil(2 * r)) + 4; SS = 8
yv, xv = np.mgrid[0:D * SS, 0:D * SS] / SS; d = np.hypot(xv - D / 2, yv - D / 2)
al = cv2.resize((d <= r).astype(np.float32), (D, D), interpolation=cv2.INTER_AREA)
rim = cv2.resize(((d <= r) & (d > r - max(1.2, 0.06 * r))).astype(np.float32), (D, D), interpolation=cv2.INTER_AREA)
hub = np.zeros((D, D, 4), np.uint8); hub[..., :3] = (np.array([20, 20, 20]) + rim[..., None] * np.array([28, 28, 28])).astype(np.uint8); hub[..., 3] = (al * 255).astype(np.uint8)
L += [f'#define HUB_R_PX {r:.1f}f   // hub radius; night halo fades out by 1.65x', f'#define HUB_W {D}', f'#define HUB_H {D}',
      f'static const uint16_t hub_rgb[{D * D}] = {{' + ','.join(map(str, rgb565(hub[..., :3]).ravel())) + '};',
      f'static const uint8_t hub_a[{D * D}] = {{' + ','.join(map(str, hub[..., 3].ravel())) + '};']

if GAUGE == 'tach':   # ---- live ODO/TRIP readout (tools/odo/seg7.py), laid out on the 480 px face
    FX, FY = m480(seg7.FIELD['xc'], seg7.FIELD['yc']); FH = int(round(seg7.FIELD['h'] * G)); Gm = seg7.GEOM
    L += [f'#define RO_XC {FX:.1f}f', f'#define RO_YC {FY:.1f}f', f'#define RO_H {FH}', f'#define RO_PITCH {Gm["pitch"] * FH:.3f}f',
          f'#define RO_CELL_W {Gm["w"] * FH:.3f}f', f'#define RO_DP {Gm["dp"] * FH:.2f}f', 'static const uint8_t RO_RGB[3] = {%d,%d,%d};' % tuple(seg7.ODO_RGB),
          'static const uint8_t RO_LEGEND_RGB[3] = {%d,%d,%d};' % tuple(int(c) for c in seg7.LEGEND['rgb'])]
    for ch in '0123456789':
        m = (seg7.render_text(ch, FH) * 255).astype(np.uint8); dw = m.shape[1]
        L.append(f'static const uint8_t ro_digit_{ch}[{m.size}] = {{' + ','.join(map(str, m.ravel())) + '};')
    L += [f'#define RO_DIGIT_W {dw}', 'static const uint8_t *const RO_DIGITS[10] = {' + ','.join(f'ro_digit_{c}' for c in '0123456789') + '};']
    cap = int(round(seg7.LEGEND['cap_px'] * G)); gap = int(round(seg7.LEGEND['gap_px'] * G)); top = FY - FH / 2
    for nm, wd in (('odo', 'ODO'), ('trip', 'TRIP')):
        m = (seg7.render_legend(wd, cap) * 255).astype(np.uint8); lh = m.shape[0]
        L += [f'#define LEG_{nm.upper()}_W {m.shape[1]}', f'#define LEG_{nm.upper()}_H {m.shape[0]}',
              f'static const uint8_t leg_{nm}[{m.size}] = {{' + ','.join(map(str, m.ravel())) + '};']
    L += [f'#define LEG_GAP {gap}']
    wmax = ((seg7.FIELD['cells'] - 1) * Gm['pitch'] + Gm['w']) * FH + 4
    L += [f'#define RO_BOX_X0 {int(FX - wmax / 2) - 2}', f'#define RO_BOX_Y0 {int(top - gap - lh) - 2}',
          f'#define RO_BOX_X1 {int(np.ceil(FX + wmax / 2)) + 2}', f'#define RO_BOX_Y1 {int(np.ceil(FY + FH / 2)) + 2}']

if GAUGE == 'speedo':   # ---- data face (speedo_data_face.py layout, re-targeted to this window)
    YB = int(round(W * 660 / 800))                # same flat cut as the approved 800 px design (a full circle shrinks the text ~40 %)
    sdf.configure(W, YB); lay = sdf.layout(); B = sdf.bands()
    L += [f'#define DF_YB {YB}', f'#define DF_SEP {sdf.SEP}', f'#define DF_SEP_Y {int(round(B[0][1] - sdf.SEP / 2))}', f'#define DF_RING {sdf.RING}',
          f'#define DF_TITLE_X {sdf.TITLE_X:.1f}f', f'#define DF_VALUE_XC {sdf.VALUE_XC:.1f}f',
          'static const int16_t DF_BASE[4] = {%s};' % ','.join(map(str, lay['baselines'])),
          'static const uint8_t DF_NIGHT_RGB[3] = {%d,%d,%d};' % tuple(int(c) for c in sdf.P['printing_orange'])]
    def glyph(fontpath, cap, ch):
        ft = sdf.font(fontpath, cap); l, tp, rr, bb = ft.getbbox(ch, anchor='ls'); w, h = max(1, rr - l), max(1, bb - tp)
        im = Image.new('L', (w, h), 0); from PIL import ImageDraw; ImageDraw.Draw(im).text((-l, -tp), ch, font=ft, fill=255, anchor='ls')
        return np.asarray(im), l, tp, ft.getlength(ch)
    CH = '0123456789.-'
    for si, cap in enumerate(sorted(set(lay['value_cap']), reverse=True)):   # 0 = top row (double height), 1 = other rows
        meta = []
        for i, ch in enumerate(CH):
            m, l, tp, adv = glyph(sdf.FONT_V, cap, ch)
            L.append(f'static const uint8_t df{si}_g{i}[{m.size}] = {{' + ','.join(map(str, m.ravel())) + '};')
            meta.append(f'{{df{si}_g{i},{m.shape[1]},{m.shape[0]},{l},{tp},{adv:.2f}f}}')
        L.append(f'static const DfGlyph DF_FONT{si}[{len(CH)}] = {{' + ','.join(meta) + '};')
    for it in sdf.ITEMS:   # titles are one size; right edge at DF_TITLE_X, on the row's baseline
        ft = sdf.font(sdf.FONT_T, lay['title_cap']); l, tp, rr, bb = ft.getbbox(it['title'], anchor='rs')
        im = Image.new('L', (rr - l, bb - tp), 0); from PIL import ImageDraw; ImageDraw.Draw(im).text((-l, -tp), it['title'], font=ft, fill=255, anchor='rs')
        m = np.asarray(im)
        L.append(f'static const uint8_t df_t_{it["key"]}[{m.size}] = {{' + ','.join(map(str, m.ravel())) + '};')
        L.append(f'static const DfGlyph DF_TITLE_{it["key"].upper()} = {{df_t_{it["key"]},{m.shape[1]},{m.shape[0]},{l},{tp},0}};')
    L.insert(4, 'struct DfGlyph { const uint8_t *m; int16_t w, h, dx, dy; float adv; };   // dx/dy: mask top-left from the pen at the baseline')
    print('data face layout', lay)
open(OUT[GAUGE] % W, 'w').write('\n'.join(L) + '\n'); print('wrote', OUT[GAUGE] % W)
