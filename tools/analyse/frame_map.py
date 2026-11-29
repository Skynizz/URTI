"""Reads a frame map written by urti.ini frame_map=1 and prints the part of the frame around the temporal upscaler.

Usage: python frame_map.py frameN.txt [lines before] [lines after]

The upscaler (TSR, DLSS, FSR, XeSS) is the first pass that writes a display-sized texture (unordered access or render target)
while render-sized textures are read (shader resource): the pass where URTI must add its light, just before. Each barrier
is printed with the textures' sizes and formats instead of their numbers.
"""
import re
import sys

USAGE = {0x0: 'undef', 0x4: 'RT', 0x8: 'UAV', 0x10: 'DSw', 0x20: 'DSr', 0x30: 'DS', 0x40: 'SRVc', 0x80: 'SRVp', 0xc0: 'SRV', 0x400: 'CPYd',
         0x800: 'CPYs', 0x80000000: 'gen', 0x1000: 'RSLd', 0x2000: 'RSLs', 0x200: 'IND', 0xe0: 'DSr+SRV', 0x60: 'DSr+SRVc', 0x8e0: 'DSr+SRV+CPYs'}


def usage(v):
    return USAGE.get(v, hex(v))


def main():
    path = sys.argv[1]
    before = int(sys.argv[2]) if len(sys.argv) > 2 else 60
    after = int(sys.argv[3]) if len(sys.argv) > 3 else 40
    lines = open(path).read().splitlines()
    res = {}
    for line in lines[lines.index('== resources') + 1:]:
        m = re.match(r"(\d+) (\d+)x(\d+) format (\d+).*name '(.*)'", line)
        if m:
            res[int(m[1])] = (int(m[2]), int(m[3]), int(m[4]), m[5])
    # display size: the swap chain's (Streamline's clone of it, or the biggest 16:9 texture up to 4K); render size: the depth's
    wide = [(w, h) for w, h, _, _ in res.values() if abs(w / h - 16 / 9) < 0.02 and w <= 3840]
    disp = next(((w, h) for w, h, f, n in res.values() if 'swapchain' in n or 'HUDLess' in n), max(wide, key=lambda s: s[0] * s[1]))
    render = next(((w, h) for w, h, f, n in res.values() if 'kBufferTypeDepth' in n), None)
    display = disp[0] * disp[1]
    def name(k):
        w, h, f, n = res.get(k, (0, 0, 0, ''))
        return f'#{k}[{w}x{h} f{f}{" " + n[:40] if n else ""}]'

    def pretty(line):
        if line.startswith('B '):
            parts = []
            for item in line[2:].split():
                k, st = item.split(':')
                a, b = st.split('>')
                parts.append(f'{name(int(k))} {usage(int(a, 16))}>{usage(int(b, 16))}')
            return 'B ' + ', '.join(parts)
        if line.startswith('T') or line.startswith('C') or line.startswith('L'):
            return re.sub(r'\b(\d+)\b', lambda m: name(int(m[1])) if int(m[1]) in res else m[1], line)
        return line

    # first barrier that makes a display-sized texture writable after render-sized ones were made readable
    hit = None
    for i, line in enumerate(lines):
        if not line.startswith('B '):
            continue
        for item in line[2:].split():
            k, st = item.split(':')
            a, b = st.split('>')
            w, h, f, n = res.get(int(k), (0, 0, 0, ''))
            if (w, h) == disp and int(b, 16) == 0x8 and 'nv.sl' not in n:
                hit = i
                break
        if hit is not None:
            break
    print(f'display {disp}, render {render}; first display-sized write at line {hit + 1 if hit is not None else None}')
    if hit is None:
        return
    for line in lines[max(0, hit - before):hit + after]:
        print(pretty(line))


if __name__ == '__main__':
    main()
