import os

import numpy as np
from PIL import Image, ImageFilter
from scipy import ndimage as ndi

# Rasterizes assets/shersploitt_logo.png into the hi-res header the About panel draws.
# The source is an outline on a transparent background, so the closed outline is
# filled and drawn as a solid light shape (the UI is dark).
# The 24px Solar atlas cell looked blurry at header size, so the mark gets its
# own texture. Run from anywhere: python tools/generate_orion_mark.py
WIDTH, HEIGHT = 128, 80
FIT_W, FIT_H = 120, 72

here = os.path.dirname(os.path.abspath(__file__))
src = os.path.join(here, "..", "assets", "shersploitt_logo.png")
out = os.path.join(here, "..", "src", "renderer", "ui", "orion_mark.hpp")

source = Image.open(src).convert("RGBA")
outline = np.array(source)[..., 3] > 16
st = ndi.generate_binary_structure(2, 2)
solid = ndi.binary_erosion(ndi.binary_fill_holes(ndi.binary_dilation(outline, st, iterations=6)), st, iterations=6)
solid |= outline
soft = Image.fromarray((solid * 255).astype("uint8")).filter(ImageFilter.GaussianBlur(1.6))
mark = Image.new("RGBA", source.size, (236, 237, 243, 0))
mark.putalpha(soft)
# Threshold: near-transparent noise past the artwork offsets the visible mark.
bbox = mark.getchannel("A").point(lambda v: 255 if v > 32 else 0).getbbox()
if bbox is None:
    raise SystemExit(f"{src} has no visible pixels")
mark = mark.crop(bbox)
scale = min(FIT_W / mark.width, FIT_H / mark.height)
mark = mark.resize((max(1, round(mark.width * scale)), max(1, round(mark.height * scale))), Image.LANCZOS)
canvas = Image.new("RGBA", (WIDTH, HEIGHT), (0, 0, 0, 0))
canvas.alpha_composite(mark, ((WIDTH - mark.width) // 2, (HEIGHT - mark.height) // 2))
rgba = canvas.tobytes()

lines = [
    "#pragma once",
    "",
    "// SherSploitt mark (assets/shersploitt_logo.png) at header resolution for the About panel.",
    "// Regenerate with tools/generate_orion_mark.py. Do not edit by hand.",
    "namespace module::core::graphics::ui",
    "{",
    f"inline constexpr int orion_mark_width = {WIDTH};",
    f"inline constexpr int orion_mark_height = {HEIGHT};",
    "",
    "inline const unsigned char orion_mark_rgba[] = {",
]
for i in range(0, len(rgba), 24):
    lines.append("    " + " ".join(f"0x{b:02X}," for b in rgba[i:i + 24]))
lines.append("};")
lines.append("} // namespace module::core::graphics::ui")
with open(out, "w", encoding="utf-8", newline="\n") as f:
    f.write("\n".join(lines) + "\n")
print("wrote", out, WIDTH, "x", HEIGHT)
