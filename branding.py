# SPDX-License-Identifier: AGPL-3.0-or-later
"""Replace the DISC's 360x360 boot bitmap, never the MIPS decompressor or Linux code."""
from hashlib import sha256
from io import BytesIO
from pathlib import Path
import struct
import subprocess
import zlib

from cairosvg import svg2png
from PIL import Image

from kernel_nand import DEST, unpack
from ota import STOCK_KERNEL, verified_inputs

KERNEL = Path('recovery/recovery-kernel.bin')
PREVIEW = Path('.build/recovery/splash.png')
SIDE = 360
FRAME = SIDE * SIDE * 4
# Identify the original upside-down 'Updating about 2 mins' frame, not
# a particular OTA, kernel address or arbitrary region of opaque pixels.
FACTORY_FRAME = 'af3013c87de6f163791a46a8b3a099092f1d84afc030bd2c4f4750bc0ab20a93'


def artwork():
    canvas = Image.new('RGBA', (SIDE, SIDE), '#050912')
    for name, width, y in (('icon', 184, 46), ('logo', 224, 215)):
        data = (Path('assets') / (name + '.svg')).read_bytes()
        layer = Image.open(BytesIO(svg2png(bytestring=data, output_width=width))).convert('RGBA')
        canvas.alpha_composite(layer, ((SIDE - width) // 2, y))
    return canvas


def pixels(canvas):
    return canvas.transpose(Image.Transpose.ROTATE_180).tobytes('raw', 'BGRA')


def bitmap(body):
    alpha = body[3::4]
    opaque = b'\xff' * (SIDE * SIDE)
    pos = alpha.find(opaque)
    if pos < 0 or alpha.find(opaque, pos + 1) >= 0:
        raise ValueError('Missing or ambiguous 360x360 framebuffer')
    start = pos * 4
    bounds = struct.pack('<II', DEST + start, DEST + start + FRAME)
    if body.count(bounds) != 1 or sha256(memoryview(body)[start:start+FRAME]).hexdigest() != FACTORY_FRAME:
        raise ValueError('Unrecognized Recovery logo or boundaries')
    return start


def patch(stock, canvas):
    start, end, body = unpack(stock)
    pos = bitmap(body)
    new = bytearray(body)
    new[pos:pos+FRAME] = pixels(canvas)
    packed = subprocess.check_output(['gzip', '-n', '-9', '-c'], input=new)
    if len(packed) > end - start:
        raise ValueError('Branded gzip exceeds the original decompressor input window')
    image = bytearray(stock)
    image[start:end] = packed.ljust(end - start, b'\0')
    struct.pack_into('>I', image, 24, zlib.crc32(memoryview(image)[64:]))
    struct.pack_into('>I', image, 4, 0)
    struct.pack_into('>I', image, 4, zlib.crc32(image[:64]))
    return image


def verify(stock, image, canvas):
    start, end, body = unpack(stock)
    other_start, other_end, branded = unpack(image)
    if (start, end) != (other_start, other_end) or any(stock[a:b] != image[a:b] for a, b in
                                                       ((0, 4), (8, 24), (28, start), (end, None))):
        raise ValueError('Changed boot stub or uImage metadata')
    pos = bitmap(body)
    before, after = memoryview(body), memoryview(branded)
    if (before[:pos] != after[:pos] or before[pos+FRAME:] != after[pos+FRAME:] or
            after[pos:pos+FRAME] != pixels(canvas)):
        raise ValueError('The kernel change is not limited to the SDCR artwork')
    return pos


if __name__ == '__main__':
    verified_inputs()
    original = STOCK_KERNEL.read_bytes()
    splash = artwork()
    result = patch(original, splash)
    offset = verify(original, result, splash)
    splash.save(PREVIEW)
    KERNEL.write_bytes(result)
    print(f'SDCR: replaced only the {SIDE}x{SIDE} logo at Linux offset {offset:#x}; uImage CRCs verified')
