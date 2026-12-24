import os

import numpy as np
from PIL import Image

# Rasterizes assets/shersploitt_logo.png into the texture the About panel and the
# title bar draw. The artwork is already a solid shape (alpha is the silhouette), so
# the alpha is used as-is: no hole filling, no morphology, no blur, which keeps the
# razor-thin star tips of the original. The mark is cropped tight to the artwork
# (the UI derives the draw aspect from MARK_W / MARK_H) and downscaled in linear
# light with a mild coverage boost so the thin tips survive at 16-40 px.
# Colour is pure white; the UI tints it. Run from anywhere:
#   python tools/generate_orion_mark.py
MARK_W = 96

here = os.path.dirname(os.path.abspath(__file__))
src = os.path.join(here, "..", "assets", "shersploitt_logo.png")
out = os.path.join(here, "..", "src", "renderer", "ui", "orion_mark.hpp")

alpha = np.array(Image.open(src).convert("RGBA"))[..., 3]
ys, xs = np.where(alpha > 8)
if xs.size == 0:
    raise SystemExit(f"{src} has no visible pixels")
pad = 2
alpha = alpha[max(ys.min() - pad, 0):ys.max() + pad + 1, max(xs.min() - pad, 0):xs.max() + pad + 1]
h, w = alpha.shape
MARK_H = max(1, round(MARK_W * h / w))

# Supersample 4x with Lanczos, then box-reduce for clean coverage values.
big = Image.fromarray(alpha).resize((MARK_W * 4, MARK_H * 4), Image.LANCZOS)
cov = np.asarray(big, dtype=np.float32).reshape(MARK_H, 4, MARK_W, 4).mean(axis=(1, 3)) / 255.0
cov = np.clip(cov, 0.0, 1.0) ** 0.75
a8 = np.rint(cov * 255.0).astype(np.uint8)
rgba = np.zeros((MARK_H, MARK_W, 4), dtype=np.uint8)
rgba[..., :3] = 255
rgba[..., 3] = a8
data = rgba.tobytes()

lines = [
    "#pragma once",
    "",
    "// SherSploitt mark (assets/shersploitt_logo.png), cropped to the artwork, for the About panel and title bar.",
    "// Regenerate with tools/generate_orion_mark.py. Do not edit by hand.",
    "namespace module::core::graphics::ui",
    "{",
    f"inline constexpr int orion_mark_width = {MARK_W};",
    f"inline constexpr int orion_mark_height = {MARK_H};",
    "",
    "inline const unsigned char orion_mark_rgba[] = {",
]
for i in range(0, len(data), 24):
    lines.append("    " + " ".join(f"0x{b:02X}," for b in data[i:i + 24]))
lines.append("};")
lines.append("} // namespace module::core::graphics::ui")
with open(out, "w", encoding="utf-8", newline="\n") as f:
    f.write("\n".join(lines) + "\n")
print("wrote", out, MARK_W, "x", MARK_H)

# Preview on the UI's dark surface, 1x and 8x, for eyeballing.
prev = Image.new("RGBA", (MARK_W, MARK_H), (24, 24, 28, 255))
prev.alpha_composite(Image.fromarray(rgba, "RGBA"))
prev.resize((MARK_W * 6, MARK_H * 6), Image.NEAREST).save("/tmp/mark_preview.png")
