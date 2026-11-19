"""Approximate ChaseMaker's chase look: Hit 30 envelope (opacity 0->1->0,
gamma 0.25->1->0.25, attack 5 f, 30 f long), lights Lighten-composited
over black. Writes a labelled 640x360 grid JPEG."""
import sys, numpy as np
from PIL import Image, ImageDraw, ImageFont

d = np.load(sys.argv[1]); out = sys.argv[2]
names, imgs = list(d["names"]), d["imgs"]           # (N,H,W,3)
N, H, W, _ = imgs.shape
L = imgs @ np.array([0.2126, 0.7152, 0.0722], np.float32)
ys, xs = np.mgrid[0:H, 0:W]
tot = L.sum((1, 2)) + 1e-9
cx = (L * xs).sum((1, 2)) / tot / W
cy = (L * ys).sum((1, 2)) / tot / H
# Hotspot centroid (pixels >= 50% of the layer's peak), like ChaseMaker's Hotspot sort.
Lh = np.where(L >= 0.5 * L.max((1, 2), keepdims=True), L, 0)
cx = (Lh * xs).sum((1, 2)) / (Lh.sum((1, 2)) + 1e-9) / W

def env(t, dur=15.0, att=4.0):
    t = np.asarray(t, float)
    up = np.clip(t / att, 0, 1); dn = np.clip(1 - (t - att) / (dur - att), 0, 1)
    e = np.where(t < att, up, dn); e = np.where((t < 0) | (t > dur), 0, e)
    return 0.5 - 0.5 * np.cos(np.pi * e)          # eased peak

# Normalise once for the whole wall (shared normalisation, like the preview).
peak = np.percentile(imgs.max(0), 99.7)

def frame(stage_of, t, step):
    acc = np.zeros((H, W, 3), np.float32)
    for i in range(N):
        e = float(env(t - stage_of[i] * step))
        if e <= 0: continue
        g = 0.25 + 0.75 * e
        lit = np.clip(imgs[i] / peak, 0, 1) ** (1.0 / g) * e
        acc = np.maximum(acc, lit)
    srgb = np.where(acc <= 0.0031308, acc * 12.92, 1.055 * np.power(acc, 1 / 2.4) - 0.055)
    return Image.fromarray((np.clip(srgb, 0, 1) * 255 + 0.5).astype(np.uint8))

order_lr = np.argsort(np.argsort(cx))                      # stage = rank by X
dist = np.abs(cx - 0.5)
ranks = np.argsort(np.argsort(dist)); order_co = ranks // 2  # mirrored pairs
rng = np.random.default_rng(7)
order_rand = rng.permutation(N)

tiles = [
    ("Left to Right", frame(order_lr, 0.35 * N * 2.0 + 4, 2.0)),
    ("Center Out",    frame(order_co, 0.55 * (N / 2) * 3.0 + 4, 3.0)),
    ("Random",        frame(order_rand, 0.5 * N * 0.5 + 4, 0.5)),
]
TW = 640; TH = round(TW * H / W); GAP = 3
sheet = Image.new("RGB", (TW, len(tiles) * TH + (len(tiles) - 1) * GAP), "black")
try: font = ImageFont.truetype("arialbd.ttf", 12)
except OSError: font = ImageFont.load_default()
dr = ImageDraw.Draw(sheet)
for k, (label, im) in enumerate(tiles):
    y = k * (TH + GAP)
    sheet.paste(im.resize((TW, TH), Image.LANCZOS), (0, y))
    tw = dr.textlength(label, font=font)
    dr.rectangle([4, y + 4, 4 + tw + 8, y + 4 + 16], fill="black")
    dr.text((8, y + 5), label, fill="white", font=font)
sheet.save(out, quality=82)
print("cx range", cx.min().round(3), cx.max().round(3), "cy", cy.min().round(3), cy.max().round(3))
