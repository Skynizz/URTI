"""Turns the G-buffer snapshots of a URTI probe (shader_bank=1) into images.

Usage: python gbuffer_snap.py <folder containing shader_bank>

The probe copies every target of the set of render targets the game draws into the most (the G-buffer of a
deferred engine) each time a pass finishes writing it, to
shader_bank/gbuffer/snapN_tK_sCOPY_(rt|uav)_fFORMAT_WxH_pPITCH.raw. This writes, next to shader_bank, a
gbuffer_png folder with one image per target (RGB, plus alpha when the format has one) and prints each channel's
range, which is what tells base colour (sRGB, 0 to 1, colourful), normals (around 0.5) and roughness or masks
(one value per channel) apart.
"""
import os
import re
import sys

import numpy as np
from PIL import Image

# DXGI format -> (bytes per pixel, decoder name)
FORMATS = {
    2: (16, 'f32x4'), 9: (8, 'f16x4'), 10: (8, 'f16x4'), 11: (8, 'u16x4'),
    16: (8, 'f32x2'), 23: (4, 'rgb10a2'), 24: (4, 'rgb10a2'), 26: (4, 'r11g11b10'),
    27: (4, 'u8x4'), 28: (4, 'u8x4'), 29: (4, 'u8x4'), 33: (4, 'f16x2'), 34: (4, 'f16x2'), 35: (4, 'u16x2'),
    39: (4, 'f32x1'), 41: (4, 'f32x1'), 48: (2, 'u8x2'), 49: (2, 'u8x2'), 53: (2, 'f16x1'), 54: (2, 'f16x1'),
    56: (2, 'u16x1'), 60: (1, 'u8x1'), 61: (1, 'u8x1'), 87: (4, 'bgra8'), 90: (4, 'bgra8'), 91: (4, 'bgra8'),
}


def small_float(bits, mantissa_bits):
    """Unsigned 11 or 10 bit float (5 bit exponent) to float32."""
    e = (bits >> mantissa_bits) & 31
    m = bits & ((1 << mantissa_bits) - 1)
    normal = np.ldexp(1.0 + m / (1 << mantissa_bits), e.astype(np.int32) - 15)
    sub = np.ldexp(m / (1 << mantissa_bits), -14)
    return np.where(e == 0, sub, normal).astype(np.float32)


def decode(raw, kind, w, h, pitch, bpp):
    rows = np.frombuffer(raw, np.uint8)[:pitch * h].reshape(h, pitch)[:, :w * bpp]
    px = np.ascontiguousarray(rows)
    if kind == 'u8x4':
        return px.reshape(h, w, 4).astype(np.float32) / 255
    if kind == 'bgra8':
        return px.reshape(h, w, 4)[..., [2, 1, 0, 3]].astype(np.float32) / 255
    if kind == 'u8x2':
        return px.reshape(h, w, 2).astype(np.float32) / 255
    if kind == 'u8x1':
        return px.reshape(h, w, 1).astype(np.float32) / 255
    if kind.startswith('f16'):
        return px.view(np.float16).reshape(h, w, -1).astype(np.float32)
    if kind.startswith('f32'):
        return px.view(np.float32).reshape(h, w, -1)
    if kind.startswith('u16'):
        return px.view(np.uint16).reshape(h, w, -1).astype(np.float32) / 65535
    v = px.view(np.uint32).reshape(h, w)
    if kind == 'rgb10a2':
        return np.stack([(v & 1023) / 1023, ((v >> 10) & 1023) / 1023, ((v >> 20) & 1023) / 1023, (v >> 30) / 3], -1).astype(np.float32)
    if kind == 'r11g11b10':
        return np.stack([small_float(v & 2047, 6), small_float((v >> 11) & 2047, 6), small_float(v >> 22, 5)], -1)
    raise ValueError(kind)


def to_image(channels):
    """Float channels to 8 bits: unit range kept as is, anything wider scaled by its 99th percentile."""
    c = np.nan_to_num(channels)
    lo, hi = float(c.min()), float(np.percentile(c, 99))
    if lo >= 0 and hi <= 1.0001:
        out = c
    else:
        out = (c - min(lo, 0)) / max(hi - min(lo, 0), 1e-6)
    return (np.clip(out, 0, 1) * 255 + 0.5).astype(np.uint8)


def main():
    root = sys.argv[1]
    src = os.path.join(root, 'shader_bank', 'gbuffer')
    dst = os.path.join(root, 'gbuffer_png')
    os.makedirs(dst, exist_ok=True)
    pattern = re.compile(r'snap(\d+)_t(\d+)_s(\d+)_(rt|uav)_f(\d+)_(\d+)x(\d+)_p(\d+)\.raw')
    for name in sorted(os.listdir(src)):
        m = pattern.fullmatch(name)
        if not m:
            continue
        snap, target, seq, state, fmt, w, h, pitch = m.groups()
        snap, target, seq, fmt, w, h, pitch = map(int, (snap, target, seq, fmt, w, h, pitch))
        if fmt not in FORMATS:
            print(f'{name}: format {fmt} not decoded')
            continue
        bpp, kind = FORMATS[fmt]
        img = decode(open(os.path.join(src, name), 'rb').read(), kind, w, h, pitch, bpp)
        stats = ', '.join(f'{"RGBA"[i]} {img[..., i].min():.3g}..{img[..., i].mean():.3g}..{img[..., i].max():.3g}' for i in range(img.shape[-1]))
        print(f'snapshot {snap} target {target} copy {seq} (after {state} writes): format {fmt} ({kind}) {w}x{h}: {stats}')
        base = os.path.join(dst, f'snap{snap}_t{target}_s{seq}_{state}_f{fmt}')
        rgb = img[..., :3] if img.shape[-1] >= 3 else np.concatenate([img, np.zeros((h, w, 3 - img.shape[-1]), np.float32)], -1)
        Image.fromarray(to_image(rgb)).save(base + '_rgb.png')
        if img.shape[-1] == 4:
            Image.fromarray(to_image(img[..., 3])).save(base + '_a.png')


if __name__ == '__main__':
    main()
