"""Census of a URTI shader bank (urti.ini shader_bank=1).

Usage: python shader_bank.py <folder containing shader_bank>

Reads shader_bank/manifest.txt and the saved shaders, and prints what decides the capture method:
bytecode format (DXBC or DXIL, and the shader model), stages used, which pipelines the current replay
can capture, and how many distinct vertex shaders and root signatures there are.
"""
import collections
import os
import re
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
    ms = {r['ms'] for r in rows if r.get('ms', '-') != '-'}
    if ms:
        mmodels = collections.Counter(shader_model(os.path.join(bank, f'ms_{h}.cso')) for h in ms)
        print('mesh shader formats:', ', '.join(f'{f} {m}: {n}' for (f, m), n in mmodels.most_common()))

    # current capture method (stream output replay), tried on every capturable pipeline when the bank was written
    tried = [r for r in rows if r.get('so_ok', '-1') != '-1']
    if tried:
        ok = sum(r['so_ok'] == '1' for r in tried)
        print(f'capture pipeline (stream output) created: {ok} of {len(tried)} capturable pipelines ({100 * ok / len(tried):.1f} %)')

    kinds = collections.Counter()
    for r in rows:
        if r.get('mesh') == '1':
            kinds['mesh shader (not capturable by stream output)'] += 1
        elif r['gs_or_mesh'] == '1':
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

    # render target layouts of the pipelines that write depth with three targets or more: a deferred engine's
    # base pass (its G-buffer layout, the same in every game of an engine version)
    if any('rt' in r for r in rows):
        ps = {r['ps'] for r in rows if r.get('ps', '-') != '-'}
        print(f'distinct pixel shaders: {len(ps)}')
        layouts = collections.Counter(r['rt'] for r in rows if r.get('rt', '-') != '-' and r['writes_depth'] == '1' and r['rt'].count(',') >= 2)
        if layouts:
            print('render target formats (DXGI) of pipelines writing depth into 3 targets or more:')
            for k, n in layouts.most_common(5):
                print(f'  {n:6d}  {k}')

    # what the game submitted (probe lines of the add-on's log, one per 300 presents)
    log = os.path.join(sys.argv[1], 'urti_log.txt')
    if os.path.exists(log):
        probes = [l.split('per present: ', 1)[1].strip() for l in open(log, encoding='utf-8', errors='replace') if 'URTI probe: per present:' in l]
        if probes:
            print(f'submitted work, last {min(3, len(probes))} of {len(probes)} windows of 300 presents:')
            for p in probes[-3:]:
                print('  ' + p)
            # in game: windows with at least 100 draws of any kind (menus and loading screens draw a handful)
            names = ['draws', 'indexed', 'indirect draws', 'dispatches', 'mesh dispatches', 'ray dispatches',
                     'BLAS builds', 'BLAS geometries', 'BLAS triangles', 'TLAS builds', 'TLAS instances']
            values = [[float(x) for x in re.findall(r'[\d.]+', p)[:len(names)]] for p in probes]
            game = [v for v in values if v[0] + v[1] + v[2] >= 100]
            if game:
                print(f'in game ({len(game)} windows with at least 100 draws), min / median / max per present:')
                for i, n in enumerate(names):
                    s = sorted(v[i] for v in game)
                    print(f'  {n:16s} {s[0]:>10.1f} {s[len(s) // 2]:>10.1f} {s[-1]:>10.1f}')


if __name__ == '__main__':
    main()
