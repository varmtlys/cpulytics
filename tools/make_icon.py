"""Draws the icon of every platform from one piece of code: res/cpulytics.ico for
windows, res/cpulytics.png for the linux tray and windows, res/cpulytics.icns for
the macos bundle.

The image is a green leaf. Everything is rasterised here so
the icon can be regenerated instead of being an opaque binary in the repository.

    python tools/make_icon.py
"""

import functools
import os
import struct
import zlib

SS = 4  # supersampling per axis

LEAF = (0x2F, 0xB8, 0x62)  # mid green, readable on a light and on a dark taskbar
VEIN = (0x12, 0x5C, 0x33)  # dark green

# The leaf on a 32 unit grid: two cubic curves, tip at the top right.
CURVES = (((9.5, 22.5), (8, 13.5), (13.5, 9), (23, 9)),
          ((23, 9), (23, 18.5), (18.5, 23.5), (11.5, 21.5)))
STEM = ((8.3, 24.2), (12, 20.3))
RIB = ((11.6, 20.7), (18, 14))
LINE_R = 0.85
CENTER, SPAN = (15.3, 16.9), 17.0  # the part of the grid that fills the icon

# Sizes stored in the file. The two large ones are PNG compressed, which is what
# every icon since vista does: a 256 px bitmap entry alone would be 256 KB.
SIZES = [16, 24, 32, 48, 64, 128, 256]
PNG_FROM = 128


def bezier(p, t):
    u = 1 - t
    k = (u * u * u, 3 * u * u * t, 3 * u * t * t, t * t * t)
    return tuple(sum(w * q[i] for w, q in zip(k, p)) for i in (0, 1))


OUTLINE = [bezier(c, i / 48) for c in CURVES for i in range(49)]


@functools.lru_cache(maxsize=None)
def crossings(y):
    """Where the outline crosses a scanline; every sample of a row shares it."""
    return [x0 + (y - y0) * (x1 - x0) / (y1 - y0)
            for (x0, y0), (x1, y1) in zip(OUTLINE, OUTLINE[1:] + OUTLINE[:1]) if (y0 > y) != (y1 > y)]


def on_line(line, x, y):
    (x0, y0), (x1, y1) = line
    dx, dy = x1 - x0, y1 - y0
    t = min(max(((x - x0) * dx + (y - y0) * dy) / (dx * dx + dy * dy), 0), 1)
    return (x - x0 - t * dx) ** 2 + (y - y0 - t * dy) ** 2 <= LINE_R ** 2


def sample(x, y):
    """Colour at normalised coordinates, alpha 0 outside the icon."""
    x, y = CENTER[0] + (x - 0.5) * SPAN, CENTER[1] + (y - 0.5) * SPAN
    if on_line(RIB, x, y):
        return VEIN + (255,)
    if on_line(STEM, x, y) or sum(c > x for c in crossings(y)) % 2:
        return LEAF + (255,)
    return (0, 0, 0, 0)


def render(n):
    rows = []
    for py in range(n):
        row = []
        for px in range(n):
            acc = [0, 0, 0, 0]
            for sy in range(SS):
                for sx in range(SS):
                    r, g, b, a = sample((px + (sx + 0.5) / SS) / n, (py + (sy + 0.5) / SS) / n)
                    acc[0] += r * a
                    acc[1] += g * a
                    acc[2] += b * a
                    acc[3] += a
            alpha = acc[3] / (SS * SS)
            if alpha < 0.5:
                row.append((0, 0, 0, 0))
            else:
                row.append((int(acc[0] / acc[3]), int(acc[1] / acc[3]), int(acc[2] / acc[3]), int(round(alpha))))
        rows.append(row)
    return rows


def bitmap_entry(rows, n):
    """BITMAPINFOHEADER, bottom up BGRA pixels, then the (unused) AND mask."""
    header = struct.pack('<IiiHHIIiiII', 40, n, n * 2, 1, 32, 0, n * n * 4, 0, 0, 0, 0)
    data = bytearray()
    for py in range(n - 1, -1, -1):
        for px in range(n):
            r, g, b, a = rows[py][px]
            data += bytes((b, g, r, a))
    mask = bytes(((n + 31) // 32) * 4 * n)
    return header + bytes(data) + mask


def png_entry(rows, n):
    raw = b''.join(b'\x00' + b''.join(bytes(rows[y][x]) for x in range(n)) for y in range(n))

    def chunk(tag, payload):
        return (struct.pack('>I', len(payload)) + tag + payload +
                struct.pack('>I', zlib.crc32(tag + payload) & 0xFFFFFFFF))

    return (b'\x89PNG\r\n\x1a\n' +
            chunk(b'IHDR', struct.pack('>IIBBBBB', n, n, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(raw, 9)) +
            chunk(b'IEND', b''))


# macos icon types that hold a PNG, by pixel size.
ICNS_TYPES = [(16, b'icp4'), (32, b'icp5'), (64, b'icp6'), (128, b'ic07'), (256, b'ic08'), (512, b'ic09')]


def write(name, data):
    path = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'res', name)
    with open(path, 'wb') as f:
        f.write(data)
    print('%s: %d bytes' % (path, len(data)))


def main():
    rendered = {n: render(n) for n in sorted(set(SIZES) | {n for n, _ in ICNS_TYPES})}

    images = []
    for n in SIZES:
        rows = rendered[n]
        images.append((n, png_entry(rows, n) if n >= PNG_FROM else bitmap_entry(rows, n)))

    out = bytearray(struct.pack('<HHH', 0, 1, len(images)))  # ICONDIR, type 1 = icon
    offset = 6 + 16 * len(images)
    for n, blob in images:
        out += struct.pack('<BBBBHHII', n if n < 256 else 0, n if n < 256 else 0, 0, 0, 1, 32, len(blob), offset)
        offset += len(blob)
    for _, blob in images:
        out += blob

    write('cpulytics.ico', bytes(out))
    write('cpulytics.png', png_entry(rendered[256], 256))

    # icns: a header, then one (type, length, png) record per size.
    body = b''.join(t + struct.pack('>I', 8 + len(png)) + png
                    for t, png in ((t, png_entry(rendered[n], n)) for n, t in ICNS_TYPES))
    write('cpulytics.icns', b'icns' + struct.pack('>I', 8 + len(body)) + body)


if __name__ == '__main__':
    main()
