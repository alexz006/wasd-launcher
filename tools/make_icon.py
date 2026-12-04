# Draws icon.ico (16..256 px) from the start page logo: an amber rounded square with a "W" stroke.
# Each size is drawn 8x larger and scaled down. Small sizes get a thicker stroke.
# Usage: python tools/make_icon.py
import io
import struct
from pathlib import Path
from PIL import Image, ImageDraw

BG = (242, 166, 90, 255)     # --accent (dark theme)
FG = (27, 18, 6, 255)        # --accent-fg
# Logo path on a 32x32 grid: M7 11 l3.2 11 L13.4 14 l2.6 8 2.6-8 3.2 8 L25 11
POINTS = [(7, 11), (10.2, 22), (13.4, 14), (16, 22), (18.6, 14), (21.8, 22), (25, 11)]
SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]


def draw(size):
    ss = 8
    big = size * ss
    k = big / 32
    img = Image.new("RGBA", (big, big), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([0, 0, big - 1, big - 1], radius=8 * k, fill=BG)
    stroke = 2.4 if size >= 48 else 2.9 if size >= 24 else 3.3
    w = stroke * k
    pts = [(x * k, y * k) for x, y in POINTS]
    d.line(pts, fill=FG, width=round(w), joint="curve")
    r = w / 2
    for x, y in (pts[0], pts[-1]):
        d.ellipse([x - r, y - r, x + r, y + r], fill=FG)
    return img.resize((size, size), Image.LANCZOS)


def write_ico(path, images):
    blobs = []
    for im in images:
        buf = io.BytesIO()
        im.save(buf, format="PNG")
        blobs.append(buf.getvalue())
    out = struct.pack("<HHH", 0, 1, len(images))
    offset = 6 + 16 * len(images)
    for im, blob in zip(images, blobs):
        w, h = im.size
        out += struct.pack("<BBBBHHII", w % 256, h % 256, 0, 0, 1, 32, len(blob), offset)
        offset += len(blob)
    Path(path).write_bytes(out + b"".join(blobs))


root = Path(__file__).resolve().parent.parent
images = [draw(s) for s in SIZES]
write_ico(root / "icon.ico", images)
images[-1].save(root / "icon.png")
print("icon.ico", (root / "icon.ico").stat().st_size, "bytes")
