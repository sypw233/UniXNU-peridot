#!/usr/bin/env python3
"""Validate fileset candidates before payload and boot image packaging."""
import argparse
import hashlib
import json
import os
import re
import tempfile
from pathlib import Path


SHA256_RE = re.compile(r'^[0-9a-f]{64}$')
TARGET_RE = re.compile(r'^0x[0-9a-fA-F]+$')


class BuildGateError(ValueError):
    """A fileset candidate report is stale, inconsistent or unqualified."""


def sha256_file(path):
    digest = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


def _require_bool(report, key):
    value = report.get(key)
    if not isinstance(value, bool):
        raise BuildGateError(f'fileset report field {key!r} must be boolean')
    return value


def _target_counts(report, key):
    groups = report.get(key)
    if not isinstance(groups, dict):
        raise BuildGateError(f'fileset report field {key!r} must be an object')
    modules = targets = references = 0
    for owner, entries in groups.items():
        if not isinstance(owner, str) or not owner:
            raise BuildGateError(f'fileset report {key!r} has an invalid module name')
        if not isinstance(entries, dict):
            raise BuildGateError(f'fileset report {key!r} module {owner!r} must be an object')
        for target, count in entries.items():
            if not isinstance(target, str) or not TARGET_RE.fullmatch(target):
                raise BuildGateError(
                    f'fileset report {key!r} module {owner!r} has an invalid target'
                )
            if isinstance(count, bool) or not isinstance(count, int) or count <= 0:
                raise BuildGateError(
                    f'fileset report {key!r} module {owner!r} target {target} '
                    'must have a positive integer count'
                )
            targets += 1
            references += count
        if entries:
            modules += 1
    return modules, targets, references


def validate_fileset_candidate(image, report, allow_unqualified=False):
    """Validate a candidate and return its truthful qualification state.

    ``allow_unqualified`` only selects the explicit temporary-diagnostics path.
    It never changes the recorded loadable/runtime-qualified values.
    """
    if not isinstance(allow_unqualified, bool):
        raise BuildGateError('allow_unqualified must be boolean')
    if not isinstance(report, dict):
        raise BuildGateError('fileset report must be a JSON object')
    image = Path(image)
    if not image.is_file():
        raise BuildGateError(f'fileset candidate not found: {image}')

    candidate_written = _require_bool(report, 'candidate_written')
    if not candidate_written:
        raise BuildGateError('fileset report says candidate_written=false')
    expected_sha256 = report.get('candidate_sha256')
    if not isinstance(expected_sha256, str) or not SHA256_RE.fullmatch(expected_sha256):
        raise BuildGateError('fileset report has an invalid candidate_sha256')
    actual_sha256 = sha256_file(image)
    if actual_sha256 != expected_sha256:
        raise BuildGateError(
            f'fileset candidate SHA-256 mismatch: report {expected_sha256}, '
            f'file {actual_sha256}'
        )
    expected_bytes = report.get('candidate_bytes')
    if isinstance(expected_bytes, bool) or not isinstance(expected_bytes, int) or expected_bytes <= 0:
        raise BuildGateError('fileset report has an invalid candidate_bytes')
    actual_bytes = image.stat().st_size
    if actual_bytes != expected_bytes:
        raise BuildGateError(
            f'fileset candidate size mismatch: report {expected_bytes}, file {actual_bytes}'
        )

    mapping_complete = _require_bool(report, 'mapping_complete')
    loadable = _require_bool(report, 'loadable')
    runtime_qualified = _require_bool(report, 'runtime_qualified')
    allow_missing = _require_bool(report, 'allow_missing')
    missing_modules, missing_targets, missing_references = _target_counts(report, 'missing')
    stubbed_modules, stubbed_targets, stubbed_references = _target_counts(report, 'stubbed')

    if mapping_complete != (missing_references == 0):
        raise BuildGateError(
            f'fileset mapping_complete={mapping_complete} disagrees with '
            f'{missing_references} missing reference(s)'
        )
    statistics = report.get('statistics')
    if isinstance(statistics, dict) and 'closure_pointers_unmapped' in statistics:
        recorded = statistics['closure_pointers_unmapped']
        if isinstance(recorded, bool) or not isinstance(recorded, int) or recorded != missing_references:
            raise BuildGateError(
                f'fileset statistics closure_pointers_unmapped={recorded!r} '
                f'disagrees with {missing_references} missing reference(s)'
            )
    if missing_references and not allow_missing:
        raise BuildGateError(
            f'fileset candidate records {missing_references} missing reference(s) '
            'but allow_missing=false'
        )
    if loadable and not mapping_complete:
        raise BuildGateError('fileset report cannot claim loadable=true with incomplete mappings')
    if runtime_qualified and not (loadable and mapping_complete):
        raise BuildGateError(
            'fileset report cannot claim runtime_qualified=true without a complete loadable candidate'
        )
    if runtime_qualified and stubbed_references:
        raise BuildGateError(
            f'fileset report cannot claim runtime_qualified=true with '
            f'{stubbed_references} stubbed reference(s)'
        )

    qualified = (
        loadable
        and runtime_qualified
        and mapping_complete
        and stubbed_references == 0
        and not allow_missing
    )
    reasons = []
    if not loadable:
        reasons.append('loadable=false')
    if not runtime_qualified:
        reasons.append('runtime_qualified=false')
    if not mapping_complete:
        reasons.append(f'mapping incomplete ({missing_references} references)')
    if stubbed_references:
        reasons.append(f'{stubbed_references} stubbed references')
    if allow_missing:
        reasons.append('allow_missing=true')
    if not allow_unqualified and not qualified:
        detail = ', '.join(reasons) or 'candidate is not qualified'
        raise BuildGateError(
            f'refusing unqualified fileset candidate ({detail}); pass the explicit '
            'diagnostic opt-in (--allow-unqualified for this gate, '
            '--allow-unqualified-fileset for build-peridot-entry.py) only for a '
            'temporary diagnostic image'
        )

    return {
        'candidate': str(image.resolve()),
        'candidate_sha256': actual_sha256,
        'candidate_bytes': actual_bytes,
        'candidate_written': candidate_written,
        'mapping_complete': mapping_complete,
        'loadable': loadable,
        'runtime_qualified': runtime_qualified,
        'allow_missing': allow_missing,
        'missing_modules': missing_modules,
        'missing_targets': missing_targets,
        'missing_references': missing_references,
        'stubbed_modules': stubbed_modules,
        'stubbed_targets': stubbed_targets,
        'stubbed_references': stubbed_references,
        'qualified': qualified,
        'experimental_unqualified': not qualified,
        'unqualified_override': bool(allow_unqualified and not qualified),
        'gate_mode': 'qualified' if qualified else 'experimental-diagnostic',
    }


def load_fileset_report(path):
    try:
        report = json.loads(Path(path).read_text())
    except (OSError, json.JSONDecodeError) as error:
        raise BuildGateError(f'cannot read fileset report {path}: {error}') from error
    if not isinstance(report, dict):
        raise BuildGateError(f'fileset report {path} must be a JSON object')
    return report


def validate_fileset_files(image, report_path, allow_unqualified=False):
    return validate_fileset_candidate(
        image,
        load_fileset_report(report_path),
        allow_unqualified=allow_unqualified,
    )


def atomic_write(path, contents):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(
            dir=path.parent, prefix='.' + path.name + '.', delete=False
        ) as stream:
            temporary = stream.name
            stream.write(contents)
        os.replace(temporary, path)
    finally:
        if temporary and os.path.exists(temporary):
            os.unlink(temporary)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('candidate', type=Path)
    parser.add_argument('report', type=Path)
    parser.add_argument(
        '--allow-unqualified',
        action='store_true',
        help='allow an explicitly experimental candidate in a temporary diagnostic build',
    )
    parser.add_argument('--output', type=Path, help='write the validation status JSON here')
    args = parser.parse_args(argv)
    try:
        status = validate_fileset_files(
            args.candidate,
            args.report,
            allow_unqualified=args.allow_unqualified,
        )
    except BuildGateError as error:
        parser.exit(2, f'error: {error}\n')
    if args.output:
        atomic_write(args.output, (json.dumps(status, indent=2) + '\n').encode())
    else:
        print(json.dumps(status, indent=2))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
