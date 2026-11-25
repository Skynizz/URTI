"""Census of a URTI shader bank (urti.ini shader_bank=1).

Usage: python shader_bank.py <folder containing shader_bank>

Reads shader_bank/manifest.txt and the saved shaders, and prints what decides the capture method:
bytecode format (DXBC or DXIL, and the shader model), stages used, which pipelines the current replay
can capture, and how many distinct vertex shaders and root signatures there are.
"""
import collections
import os
import struct
import sys


def shader_model(path):
    """Shader model and format from a DXBC container: ('dxil', '6.0') or ('dxbc', '5.1')."""
    data = open(path, 'rb').read()
    if data[:4] != b'DXBC':
        return '?', '?'
    count = struct.unpack_from('<I', data, 28)[0]
    for i in range(count):
        off = struct.unpack_from('<I', data, 32 + 4 * i)[0]
        tag = data[off:off + 4]
        if tag == b'DXIL':
            # program header: version (minor in the low nibble, major in the next one)
            ver = struct.unpack_from('<I', data, off + 8)[0]
            return 'dxil', f'{(ver >> 4) & 0xf}.{ver & 0xf}'
        if tag in (b'SHEX', b'SHDR'):
            ver = struct.unpack_from('<I', data, off + 8)[0]
            return 'dxbc', f'{(ver >> 4) & 0xf}.{ver & 0xf}'
    return '?', '?'


def main():
    bank = os.path.join(sys.argv[1], 'shader_bank')
    rows = []
    for line in open(os.path.join(bank, 'manifest.txt'), encoding='utf-8'):
        fields = dict(f.split('=', 1) for f in line.split() if '=' in f)
        rows.append(fields)
    print(f'pipelines: {len(rows)}')

    vs = {r['vs'] for r in rows if r['vs'] != '-'}
    rs = {r['rs'] for r in rows if r['rs'] != '-'}
    print(f'distinct vertex shaders: {len(vs)}, distinct root signatures: {len(rs)}, pipelines without a known root signature: '
          f'{sum(r["rs"] == "-" for r in rows)}')

    models = collections.Counter()
    for h in vs:
        models[shader_model(os.path.join(bank, f'vs_{h}.cso'))] += 1
    print('vertex shader formats:', ', '.join(f'{f} {m}: {n}' for (f, m), n in models.most_common()))

    kinds = collections.Counter()
    for r in rows:
        if r['gs_or_mesh'] == '1':
            kinds['geometry or mesh stage'] += 1
        elif r['hs'] != '-':
            kinds['tessellation (captured)' if r['tess_usable'] == '1' else 'tessellation (not captured)'] += 1
        elif r['usable'] == '1':
            kinds['vertex shader, writes depth (captured)'] += 1
        elif r['writes_depth'] == '0' and r['depth_tested'] == '1':
            kinds['depth tested, no depth write (transparent, decal)'] += 1
        elif r['depth_tested'] == '0':
            kinds['no depth test (full screen, UI)'] += 1
        else:
            kinds['other'] += 1
    print('pipelines by kind:')
    for k, n in kinds.most_common():
        print(f'  {n:6d}  {k}')


if __name__ == '__main__':
    main()
