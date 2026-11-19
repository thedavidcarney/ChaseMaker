"""Load every light part of a multipart EXR, box-downsample to ~640 wide, cache as .npz."""
import sys, time, numpy as np, OpenEXR

src, out = sys.argv[1], sys.argv[2]
SKIP = ("image", "alpha", "world", "hdri", "ambient")
t0 = time.time()
f = OpenEXR.File(src, separate_channels=True)
names, imgs = [], []
F = 8  # 5840x1600 -> 730x200
for p in f.parts:
    n = p.name()
    if "crypto" in n.lower() or n.lower() in SKIP or n.lower().split(".")[0] in SKIP:
        continue
    ch = p.channels
    keys = {k.split(".")[-1]: k for k in ch}
    if not all(c in keys for c in "RGB"):
        continue
    rgb = np.stack([ch[keys[c]].pixels.astype(np.float32) for c in "RGB"], -1)
    h, w = rgb.shape[:2]
    rgb = rgb[: h // F * F, : w // F * F].reshape(h // F, F, w // F, F, 3).mean((1, 3))
    names.append(n); imgs.append(np.maximum(rgb, 0))
np.savez_compressed(out, names=np.array(names), imgs=np.stack(imgs))
print(len(names), imgs[0].shape, names[:5], round(time.time() - t0, 1), "s")
