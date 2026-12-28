#!/usr/bin/env python3
"""Symbolicate a peridot persistent trace with an Apple dyld shared cache."""

from __future__ import annotations

import argparse
import importlib.util
import json
from pathlib import Path
import sys
from typing import Any


SCRIPT_DIR = Path(__file__).resolve().parent


def _load_module(name: str, path: Path) -> Any:
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        raise ImportError(f"cannot load {path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


trace_report = _load_module(
    "peridot_trace_report",
    SCRIPT_DIR / "peridot-trace-report.py",
)
shared_cache = _load_module(
    "peridot_shared_cache",
    SCRIPT_DIR / "peridot_shared_cache.py",
)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "path",
        type=Path,
        help="kernel.rings.txt, slots.txt, diag directory, or capture directory",
    )
    parser.add_argument(
        "--entry",
        type=Path,
        help="entry.json with trace_roles metadata (auto-discovered by default)",
    )
    parser.add_argument(
        "--cache-root",
        type=Path,
        help=(
            "directory containing dyld_shared_cache_<arch>; defaults to the "
            "known peridot APFS-FUSE cryptex and OS mount locations"
        ),
    )
    parser.add_argument(
        "--arch",
        default="arm64e",
        help="shared-cache architecture suffix (default: arm64e)",
    )
    parser.add_argument(
        "--cache-file",
        type=Path,
        help="explicit dyld_shared_cache_<arch> path",
    )
    parser.add_argument(
        "--symbols-file",
        type=Path,
        help="explicit .symbols file path",
    )
    parser.add_argument(
        "--kernel-address-min",
        type=lambda value: int(value, 0),
        help=(
            "lowest address treated as kernel (default: 0xfffffff000000000; "
            "pass 0xfffffe0000000000 for V57AP traces, or set PERIDOT_KERNEL_ADDRESS_MIN)"
        ),
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="print the symbolicated report as JSON",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        report = trace_report.parse_report(args.path, args.entry)
    except (FileNotFoundError, OSError, json.JSONDecodeError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2

    try:
        if args.cache_file is not None:
            cache_file = args.cache_file.expanduser()
            root = cache_file.parent
        else:
            root = shared_cache.find_cache_root(args.cache_root, arch=args.arch)
        if root is None:
            raise shared_cache.SharedCacheError(
                f"dyld_shared_cache_{args.arch} was not found in the known "
                "APFS-FUSE mount locations; pass --cache-root"
            )
        with shared_cache.SharedCacheResolver.from_root(
            root,
            arch=args.arch,
            cache_file=args.cache_file,
            symbols_file=args.symbols_file,
            kernel_address_min=args.kernel_address_min,
        ) as resolver:
            report = shared_cache.annotate_report(report, resolver)
    except (OSError, shared_cache.SharedCacheError) as error:
        report = shared_cache.annotate_unavailable(report, str(error))
        if args.json:
            print(json.dumps(report, indent=2, sort_keys=False))
        else:
            print(trace_report.format_report(report))
        print(f"error: {error}", file=sys.stderr)
        return 2

    if args.json:
        print(json.dumps(report, indent=2, sort_keys=False))
    else:
        print(trace_report.format_report(report))
    return 0


if __name__ == "__main__":
    sys.exit(main())
