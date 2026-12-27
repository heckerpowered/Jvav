"""Rasterize the type used by the kernel desktop, without shipping font files."""
from pathlib import Path
import struct

from PIL import ImageFont


# Whole captions preserve punctuation and kerning. Sizes are for 1920 x 1080.
# Keys 32..126 below are individual glyphs for live labels and hardware values.
TITLES = [
    ("Jvav OS", 51), ("Jvav Media Player", 28), ("About this computer", 28),
    ("This PC", 25), ("Projects", 25), ("Trash", 25), ("Jvav", 31),
    ("您恐怕", 94), ("离不开", 94), ("这个", 94), ("作用域了。", 94),
    ("我关网页了啊。", 80), ("不好意思，", 92), ("刚析构完。", 92),
    ("你析构谁呢？", 100), ("您。", 162), ("那我怎么还能说话？", 94),
    ("您还记得《论语》里那句话吗？", 82), ("Undefined Behavior.", 131),
    ("This presentation was", 88), ("an operating system.", 104),
    ("{", 620), ("}", 620), ("Media Player", 25), ("About", 25),
]


def masks(chinese, face, latin):
    for text, size in TITLES:
        cjk = not text.isascii()
        font = ImageFont.truetype(chinese if cjk else latin, size, index=face if cjk else 0)
        mask = font.getmask(text, 'L')
        yield mask.size[0], mask.size[1], bytes(mask)
    for _ in range(len(TITLES), 32):
        yield 0, 0, b''
    font = ImageFont.truetype(latin, 25)
    for code in range(32, 127):
        char = chr(code)
        width = round(font.getlength(char))
        mask, (x, y) = font.getmask2(char, mode='L')
        pixels = bytearray(width * 32)
        raw = bytes(mask)
        for row in range(mask.size[1]):
            for col in range(mask.size[0]):
                if 0 <= col + x < width and 0 <= row + y < 32:
                    pixels[(row + y) * width + col + x] = raw[row * mask.size[0] + col]
        yield width, 32, pixels


def desktop_font(chinese, face, latin):
    if not chinese:
        chinese = next(Path('/System/Library/AssetsV2').glob('com_apple_MobileAsset_Font*/*/AssetData/PingFang.ttc'), None)
        if not chinese:
            raise ValueError('Pass --chinese-font with a Simplified Chinese font path')
        face = 11
    data = bytearray()
    for width, height, pixels in masks(str(chinese), face, str(latin)):
        data.extend(struct.pack('<HH', width, height))
        data.extend(pixels)
        if len(data) % 2:
            data.append(0)
    return data
