"""Keep the last native symbols for old captures and stage the exact fileset input."""
import hashlib
import json
from pathlib import Path
import shutil


def stage(out, source, digest):
    if hashlib.sha256(source.read_bytes()).hexdigest() != digest:
        raise ValueError('Native symbols do not match the fileset report')
    current = out / 'current-native.macho'
    if current.exists():
        old = hashlib.sha256(current.read_bytes()).hexdigest()
        if old == digest:
            return
        archive = out / 'symbols' / f'{old}.macho'
        archive.parent.mkdir(exist_ok=True)
        if not archive.exists():
            shutil.copyfile(current, archive)
        if hashlib.sha256(archive.read_bytes()).hexdigest() != old:
            raise ValueError('Native symbol archive corrupted')
    temp = current.with_suffix('.macho.tmp')
    shutil.copyfile(source, temp)
    if hashlib.sha256(temp.read_bytes()).hexdigest() != digest:
        raise ValueError('Native symbols changed during copy')
    temp.replace(current)
    print('Staged native symbols', digest)


if __name__ == '__main__':
    out = Path(__file__).resolve().parents[1] / 'out'
    report = json.loads((out / 'artifacts/driver-fileset/kernel/peridot-ios27-kernel.json').read_bytes())
    stage(out, Path(report['native']), report['inputs']['native_sha256'])
