"""Smooth the cut-out edges of docs/public/logo.webp and give the mark a thin outline.

The committed logo was cut out of a dark plate with a hard threshold, which left
stair-stepped, chopped fur along the otter and the paws.  This re-derives a clean
contour from the alpha (blur + smoothstep at 2x), bleeds colour into the newly covered
edge pixels, and draws a thin deep-purple outline under the mark so it reads on both
light and dark pages.  One-off dev tool; needs Pillow, NumPy and SciPy:

    python docs/scripts/smooth-logo-edges.py            # rewrites docs/public/logo.webp
"""
from pathlib import Path

import numpy as np
from PIL import Image
from scipy.ndimage import gaussian_filter

LOGO = Path(__file__).resolve().parents[1] / "public" / "logo.webp"
OUTLINE = np.array([0x1F, 0x16, 0x38]) / 255.0
SCALE = 2          # work at 2x so the smoothed contour stays anti-aliased
OUT_WIDTH = 640    # 2x of the largest place it is shown (README: 260 px, site hero: ~320 px)


def smoothstep(x, lo, hi):
    t = np.clip((x - lo) / (hi - lo), 0, 1)
    return t * t * (3 - 2 * t)


src = Image.open(LOGO).convert("RGBA")
big = src.resize((src.width * SCALE, src.height * SCALE), Image.LANCZOS)
px = np.asarray(big).astype(np.float32) / 255.0
rgb, alpha = px[..., :3], px[..., 3]

# 1. Clean contour; solid interior pixels are never eaten.
clean = smoothstep(gaussian_filter(alpha, 1.1 * SCALE), 0.30, 0.62)
clean = np.maximum(clean, (alpha > 0.98).astype(np.float32))

# 2. Colour for pixels the clean contour newly covers: alpha-weighted neighbourhood average.
weight = gaussian_filter(alpha, 3 * SCALE)[..., None] + 1e-6
fill = np.stack([gaussian_filter(rgb[..., c] * alpha, 3 * SCALE) for c in range(3)], -1) / weight
rgb = rgb * alpha[..., None] + fill * (1 - alpha[..., None])

# 3. Outline under the mark.
ring = smoothstep(gaussian_filter(clean, 3 * SCALE), 0.04, 0.12)
out_a = np.maximum(ring, clean)
out_rgb = (rgb * clean[..., None] + OUTLINE * (ring * (1 - clean))[..., None]) / np.maximum(out_a, 1e-6)[..., None]

img = Image.fromarray((np.clip(np.dstack([out_rgb, out_a]), 0, 1) * 255 + 0.5).astype(np.uint8), "RGBA")
box = img.getchannel("A").point(lambda v: 255 if v > 8 else 0).getbbox()
pad = 12 * SCALE
img = img.crop((box[0] - pad, box[1] - pad, box[2] + pad, box[3] + pad))
img = img.resize((OUT_WIDTH, round(img.height * OUT_WIDTH / img.width)), Image.LANCZOS)
img.save(LOGO, "WEBP", quality=92, alpha_quality=100, method=6)
print(LOGO.name, img.size, LOGO.stat().st_size, "bytes")
