"""Unreal Engine study: finds the camera in the constant buffers saved by urti.ini ue_dump=1.

Usage: python ue_dump.py <folder containing ue_dump> [burst]

Each file ue_dump/burstB_<graphics|compute>_l<layout>_p<parameter>.bin holds records [present u32][size u32][bytes] of
one root constant buffer. Unreal Engine stores matrices row by row for row vectors (clip = position * matrix). Its
projection (ViewToClip), reverse-Z and infinite, reads
    (p00 0 0 0) (0 p11 0 0) (jx jy 0 1) (0 0 near 0)
with jx, jy the temporal anti-aliasing jitter. Next to it the View uniform buffer holds the view rotation matrices
(TranslatedWorldToView, ViewToTranslatedWorld: orthonormal 3x3, no translation since the translated world is centred on
the camera) and the camera's world position (float3 fields that move as the player walks). This tool prints, per
buffer: where the projection is, the orthonormal matrices, and the float3 fields whose values change between
presents in a way that a walking camera would (Unreal units are centimetres).
"""
import collections
import glob
import os
import struct
import sys

import numpy as np


def records(path):
    data = open(path, 'rb').read()
    i = 0
    while i + 8 <= len(data):
        present, size = struct.unpack_from('<II', data, i)
        i += 8
        yield present, data[i:i + size]
        i += size


def find_projection(f):
    """Offsets (in floats) of matrices shaped like Unreal's reverse-Z infinite projection."""
    hits = []
    for i in range(0, len(f) - 16, 4):
        m = f[i:i + 16]
        p00, p11 = m[0], m[5]
        if not (0.3 < p00 < 8 and 0.3 < p11 < 8 and 0.4 < p11 / p00 < 3.8):
            continue
        zeros = [m[1], m[2], m[3], m[4], m[6], m[7], m[12], m[13], m[15]]
        if max(abs(z) for z in zeros) > 1e-5:
            continue
        if abs(m[11] - 1) > 1e-6 or not (0 < m[14] < 1000) or abs(m[10]) > 1e-3:
            continue
        if abs(m[8]) > 0.05 or abs(m[9]) > 0.05:
            continue
        hits.append(i)
    return hits


def find_rotations(f):
    """Offsets of 4x4 matrices whose 3x3 is orthonormal (not the identity) with (0 0 0 1) as last column."""
    hits = []
    for i in range(0, len(f) - 16, 4):
        m = np.array(f[i:i + 16], dtype=np.float64).reshape(4, 4)
        r = m[:3, :3]
        if abs(m[0, 3]) > 1e-5 or abs(m[1, 3]) > 1e-5 or abs(m[2, 3]) > 1e-5 or abs(m[3, 3] - 1) > 1e-5:
            continue
        if np.abs(r @ r.T - np.eye(3)).max() > 2e-3 or np.abs(r - np.eye(3)).max() < 1e-3:
            continue
        hits.append((i, np.linalg.norm(m[3, :3])))
    return hits


def main():
    root = os.path.join(sys.argv[1], 'ue_dump')
    burst = sys.argv[2] if len(sys.argv) > 2 else None
    files = sorted(glob.glob(os.path.join(root, f'burst{burst or "*"}_*.bin')))
    summary = []
    for path in files:
        recs = list(records(path))
        if not recs:
            continue
        sizes = collections.Counter(len(b) for _, b in recs)
        size = sizes.most_common(1)[0][0]
        first = recs[len(recs) // 2][1]
        f = struct.unpack_from(f'<{len(first) // 4}f', first)
        proj = find_projection(f)
        if not proj:
            continue
        rots = find_rotations(f)
        summary.append((os.path.basename(path), len(recs), size, proj, rots))
        print(f'{os.path.basename(path)}: {len(recs)} records, {size} bytes')
        for i in proj:
            m = f[i:i + 16]
            print(f'  projection at +{i * 4}: p00 {m[0]:.4f} p11 {m[5]:.4f} jitter ({m[8]:.6f}, {m[9]:.6f}) near {m[14]:.3f}')
        for i, t in rots[:12]:
            print(f'  rotation at +{i * 4}: translation length {t:.3f}')
        # float3 fields (16-byte aligned) that change over the burst: candidate world positions
        arr = np.array([struct.unpack_from(f'<{size // 4}f', b) for _, b in recs if len(b) == size], dtype=np.float64)
        if len(arr) >= 10:
            span = arr.max(axis=0) - arr.min(axis=0)
            mags = np.abs(arr).max(axis=0)
            cands = []
            for k in range(0, size // 4 - 3, 4):
                v = arr[:, k:k + 3]
                if np.isfinite(v).all() and span[k:k + 3].max() > 1 and mags[k:k + 3].max() > 100:
                    steps = np.linalg.norm(np.diff(v, axis=0), axis=1)
                    cands.append((k * 4, mags[k:k + 3].max(), span[k:k + 3].max(), np.median(steps)))
            for off, mag, sp, st in cands[:16]:
                print(f'  moving float3 at +{off}: magnitude up to {mag:.1f}, span {sp:.1f}, median step {st:.2f}')
    print(f'{len(summary)} buffers with an Unreal projection')


if __name__ == '__main__':
    main()
