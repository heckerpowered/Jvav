"""Convert the silent Jvav website film into a boot-volume animation."""
import argparse
import struct
import zlib
from pathlib import Path

import cv2
import numpy as np


WIDTH, HEIGHT = 1920, 1080
FPS = 30


def indexed(frame):
    # The site's typography uses two ramps, from paper to either ink or blue.
    b, g, r = cv2.split(cv2.resize(frame, (WIDTH, HEIGHT), interpolation=cv2.INTER_AREA))
    ink = np.clip((248 - g.astype(np.int16) + 7) // 15, 0, 15)
    blue = np.clip((248 - r.astype(np.int16) + 7) // 15, 0, 15)
    return np.where(b.astype(np.int16) - r > 12, 16 + blue, ink).ravel()


def encode(pixels, previous):
    # Each word skips up to 32767 unchanged pixels or paints up to 1023
    # consecutive pixels of one color. A zero word ends the frame.
    delta = np.where(pixels == previous, -1, pixels)
    starts = np.r_[0, np.flatnonzero(delta[1:] != delta[:-1]) + 1]
    colors = delta[starts]
    lengths = np.diff(starts, append=pixels.size)
    limits = np.where(colors < 0, 32767, 1023)
    repeats = (lengths + limits - 1) // limits
    counts = np.repeat(limits, repeats)
    counts[np.cumsum(repeats) - 1] = (lengths - 1) % limits + 1
    codes = np.repeat(np.where(colors < 0, 0, 0x8000 | (colors.astype(np.int32) << 10)), repeats)
    return (codes | counts).astype('<u2').tobytes() + b'\0\0'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('--desktop', action='store_true', help='use the live mini-OS ending for optical-zh.mp4')
    parser.add_argument('--chinese-font', type=Path)
    parser.add_argument('--face', type=int, default=0, help='Chinese font collection index')
    parser.add_argument('--latin-font', type=Path, default=Path('/System/Library/Fonts/Supplemental/Arial Bold.ttf'))
    args = parser.parse_args()
    if args.desktop:
        from desktop_font import desktop_font
        font = desktop_font(args.chinese_font, args.face, args.latin_font)
    movie = cv2.VideoCapture(str(args.source))
    rate = movie.get(cv2.CAP_PROP_FPS)
    if not movie.isOpened() or rate < FPS:
        parser.error('Expected a readable video of at least 30 fps')
    previous = np.full(WIDTH * HEIGHT, -1, dtype=np.int16)
    body = bytearray()
    frames = 0
    index = 0
    while movie.grab():
        if index == round(frames * rate / FPS):
            ok, frame = movie.retrieve()
            if not ok:
                parser.error(f'Could not decode frame {index}')
            pixels = indexed(frame)
            body.extend(encode(pixels, previous))
            previous = pixels
            frames += 1
        index += 1
        # The kernel takes over as the pointer leaves the blue selection.
        if args.desktop and frames == 1645:
            break
    expected = int(movie.get(cv2.CAP_PROP_FRAME_COUNT))
    movie.release()
    if args.desktop and (frames != 1645 or rate != 60 or expected != 4462):
        parser.error('The desktop cues require the 4,462-frame, 60 fps optical-zh.mp4')
    if not frames or (not args.desktop and expected and index != expected):
        parser.error(f'Incomplete video ({index} of {expected} frames)')
    data = struct.pack('<4sHHHH', b'JVF2' if args.desktop else b'JVF1', WIDTH, HEIGHT, FPS, frames)
    if args.desktop:
        data += font
    data += body
    if len(data) > 32 * 1024 * 1024:
        parser.error("Decoded film exceeds the kernel buffer")
    data = zlib.compress(data, 9)
    print(f'{frames} frames, {len(data):,} bytes')
    if len(data) > 8_000_000:
        parser.error('Film exceeds boot volume budget')
    target = Path(__file__).with_name('BOOT.JVF')
    staged = target.with_suffix('.tmp')
    staged.write_bytes(data)
    staged.replace(target)


if __name__ == '__main__':
    main()
