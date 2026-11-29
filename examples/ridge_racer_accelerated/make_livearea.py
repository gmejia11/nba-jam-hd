#!/usr/bin/env python3
"""Build the LiveArea images (icon0, bg0, startup, pic0) from YOUR copy of the game.

    python3 -I tools/make_livearea.py <Ridge.app folder> [output folder]

The output (default: extras/livearea_local/) is game artwork taken from your own IPA, so it is meant
for your personal VPK only and is not part of the repository. CMakeLists.txt uses that folder when it
exists and falls back to the generic extras/livearea/ images otherwise.
"""
import os
import struct
import sys
import zlib

from PIL import Image, ImageDraw, ImageFilter, ImageFont


def load_png(path):
    """Opens a PNG, including Apple's 'crushed' CgBI variant (raw deflate, BGRA, premultiplied)."""
    data = open(path, 'rb').read()
    if data[12:16] != b'CgBI':
        return Image.open(path).convert('RGBA')
    pos, idat, width, height = 8, b'', 0, 0
    while pos < len(data):
        length = struct.unpack('>I', data[pos:pos + 4])[0]
        ctype, body = data[pos + 4:pos + 8], data[pos + 8:pos + 8 + length]
        if ctype == b'IHDR':
            width, height = struct.unpack('>II', body[:8])
        elif ctype == b'IDAT':
            idat += body
        pos += 12 + length
    raw = zlib.decompress(idat, -15)
    stride, out, prev = width * 4, bytearray(), bytearray(width * 4)
    for y in range(height):
        f, row = raw[y * (stride + 1)], bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):  # PNG unfiltering
            a = row[i - 4] if i >= 4 else 0
            b = prev[i]
            c = prev[i - 4] if i >= 4 else 0
            if f == 1:
                row[i] = (row[i] + a) & 0xFF
            elif f == 2:
                row[i] = (row[i] + b) & 0xFF
            elif f == 3:
                row[i] = (row[i] + (a + b) // 2) & 0xFF
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                row[i] = (row[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 0xFF
        out += row
        prev = row
    for i in range(0, len(out), 4):  # BGRA premultiplied -> RGBA
        b, g, r, a = out[i:i + 4]
        if a:
            r, g, b = (min(255, v * 255 // a) for v in (r, g, b))
        out[i:i + 4] = bytes((r, g, b, a))
    return Image.frombytes('RGBA', (width, height), bytes(out))


def font(size, bold=True):
    for p in ('/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf' if bold else
              '/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf',
              '/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf'):
        if os.path.exists(p):
            return ImageFont.truetype(p, size)
    return ImageFont.load_default()


def backdrop(w, h, icon):
    """Dark gradient tinted with the icon's dominant colour, plus a blurred, enlarged icon."""
    avg = icon.convert('RGB').resize((1, 1), Image.LANCZOS).getpixel((0, 0))
    img = Image.new('RGB', (w, h))
    px = img.load()
    for y in range(h):
        for x in range(w):
            t = 0.25 + 0.55 * (x / w) * (1 - y / h * 0.5)
            px[x, y] = tuple(int(c * t * 0.6) for c in avg)
    side = max(w, h)
    glow = icon.convert('RGB').resize((side, side), Image.LANCZOS).filter(ImageFilter.GaussianBlur(side // 25))
    glow = glow.crop(((side - w) // 2, (side - h) // 2, (side - w) // 2 + w, (side - h) // 2 + h))
    img = Image.blend(img, glow, 0.35)
    shade = Image.new('L', (w, h))  # darker on the left, where the icon and the title sit
    shade.putdata([int(200 * (1 - x / w) ** 1.5) for y in range(h) for x in range(w)])
    img.paste((0, 0, 0), (0, 0, w, h), shade)
    return img


def compose(icon, w, h, title_size, icon_size):
    img = backdrop(w, h, icon)
    big = icon.resize((icon_size, icon_size), Image.LANCZOS)
    img.paste(big, (h // 10, (h - icon_size) // 2), big)
    d = ImageDraw.Draw(img)
    x = h // 10 + icon_size + h // 12
    d.text((x, h // 2 - title_size), 'RIDGE RACER', font=font(title_size), fill=(255, 255, 255))
    d.text((x, h // 2 + title_size // 6), 'ACCELERATED', font=font(int(title_size * 0.62)), fill=(240, 80, 70))
    return img


def load_title_screen(app):
    """The title screen (480x320) from <lang>.lproj/title.dat: texture TITLE_00 is a 512x512 RGBA atlas
    (record = u32 size + [u16 type=17, u16, u16 w, u16 h] + pixels) with the title art at (0,190)-(480,510)."""
    for lang in ('English.lproj', 'Japanese.lproj', 'French.lproj', 'German.lproj', 'Spanish.lproj', ''):
        path = os.path.join(app, lang, 'title.dat')
        if not os.path.exists(path):
            continue
        d = open(path, 'rb').read()
        pos = 0
        while pos + 4 <= len(d):
            size = struct.unpack('>I', d[pos:pos + 4])[0]
            body = d[pos + 4:pos + 4 + size]
            if len(body) >= 8:
                kind, _, w, h = struct.unpack('>HHHH', body[:8])
                if kind == 17 and w == 512 and h == 512 and len(body) >= 8 + w * h * 4:
                    atlas = Image.frombytes('RGBA', (w, h), body[8:8 + w * h * 4]).convert('RGB')
                    return atlas.crop((0, 190, 480, 510))
            pos += 4 + size
    return None


def fit_with_blur(art, w, h):
    """Art scaled to the canvas height and centred; the sides show a blurred, darkened copy."""
    bg = art.resize((w, int(art.height * w / art.width)), Image.LANCZOS)
    bg = bg.crop((0, (bg.height - h) // 2, w, (bg.height - h) // 2 + h)).filter(ImageFilter.GaussianBlur(18))
    bg = Image.blend(bg, Image.new('RGB', (w, h)), 0.7)
    fg = art.resize((int(art.width * h / art.height), h), Image.LANCZOS)
    bg.paste(fg, ((w - fg.width) // 2, 0))
    return bg


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    app = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(__file__), '..', 'extras',
                                                                'livearea_local')
    os.makedirs(out, exist_ok=True)
    src = next((os.path.join(app, n) for n in ('Icon@2x.png', 'Icon-72.png', 'Icon.png')
                if os.path.exists(os.path.join(app, n))), None)
    if not src:
        sys.exit('No Icon@2x.png / Icon-72.png / Icon.png found in ' + app)
    icon = load_png(src)
    # icon0: 128x128, keep the iOS icon's rounded look with a soft mask
    mask = Image.new('L', (128, 128), 0)
    ImageDraw.Draw(mask).rounded_rectangle((0, 0, 127, 127), radius=22, fill=255)
    icon0 = Image.new('RGBA', (128, 128), (0, 0, 0, 0))
    icon0.paste(icon.resize((128, 128), Image.LANCZOS), (0, 0), mask)
    # LiveArea images must be 8-bit palette PNGs on the Vita (bg0/startup/pic0)
    icon0.quantize(256, method=Image.Quantize.FASTOCTREE).save(os.path.join(out, 'icon0.png'))
    title = load_title_screen(app)
    if title:
        print('[*] Using the game\'s title screen')
        fit_with_blur(title, 840, 500).quantize(256).save(os.path.join(out, 'bg0.png'))
        fit_with_blur(title, 960, 544).quantize(256).save(os.path.join(out, 'pic0.png'))
        crop_h = int(title.width * 158 / 280)  # 280x158 gate: keep the logo at the top
        title.crop((0, 12, title.width, 12 + crop_h)).resize((280, 158), Image.LANCZOS).quantize(256).save(
            os.path.join(out, 'startup.png'))
    else:
        compose(icon, 840, 500, 64, 240).quantize(256).save(os.path.join(out, 'bg0.png'))
        compose(icon, 280, 158, 22, 96).quantize(256).save(os.path.join(out, 'startup.png'))
        compose(icon, 960, 544, 72, 260).quantize(256).save(os.path.join(out, 'pic0.png'))
    with open(os.path.join(out, 'template.xml'), 'w') as f:
        f.write(open(os.path.join(os.path.dirname(__file__), '..', 'extras', 'livearea', 'template.xml')).read())
    print('LiveArea images written to', os.path.abspath(out))


if __name__ == '__main__':
    main()
