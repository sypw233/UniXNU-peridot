"""Verify import resolution against previously observed 24A446 APFS call sites."""
from pathlib import Path
import runpy


def main():
    root = Path(__file__).resolve().parents[2]
    report = runpy.run_path(str(root / 'scripts/peridot-storage-report.py'))
    raw = (root / 'out/ipsw/24A446/kernelcache.decompressed').read_bytes()
    original = report['Image'](raw)
    resolve = report['storage_sites']
    sites = resolve(raw, original)
    expected = {
        0xfffffff00a37ee18: '0xfffffff00a0a9794',
        0xfffffff00a3abd98: '0xfffffff00a0aa914',
        0xfffffff00a3abf44: '0xfffffff00a0ac688',
        0xfffffff00a71be64: '0xfffffff009fb91dc',
        0xfffffff00a71bfdc: '0xfffffff009f8fc98',
        0xfffffff00a90e6c8: '0xfffffff009fd6bb8',
        0xfffffff00a9b82c8: '0xfffffff009fe4008',
        0xfffffff00a3a443c: '0xfffffff009fb19e0',
        0xfffffff00a3ab004: '0xfffffff009fb1bb0',
        0xfffffff00a4013f0: '0xfffffff009fb1ac0',
        0xfffffff00a3a4da4: '0xfffffff009fb1a2c',
    }
    for target, pc in expected.items():
        if pc not in sites[target]:
            raise ValueError(f'Missing branch {pc} to {target:#x}')
    local = resolve(raw, original, 0xfffffff00a0aa918)
    if not {0xfffffff00a37ee18, 0xfffffff00a3abd98, 0xfffffff00a3fab88} <= local.keys():
        raise ValueError('Missing imports in the APFS caller')
    if 0xfffffff00a3abf44 in local:
        raise ValueError('Unregister call from a different function included')
    adjacent = resolve(raw, original, 0xfffffff00a0af510, adjacent=True)
    if not {'0xfffffff00a0af50c', '0xfffffff00a0af52c'} <= set(adjacent[0xfffffff00a276e98]):
        raise ValueError('Expected both zfree calls')
    if '0xfffffff00a0d032c' not in adjacent[0xfffffff00a24991c]:
        raise ValueError('Missing task write accounting in a caller')
    try:
        resolve(raw, original, 0xfffffff00a0af511)
    except ValueError:
        pass
    else:
        raise ValueError('Accepted unaligned return PC')
    print(f'PASS: {len(sites)} direct storage targets, {len(expected)} APFS branches and caller bounds')


if __name__ == '__main__':
    main()
