#!/usr/bin/env python3
"""Resolve peridot user trace addresses through an Apple dyld shared cache.

The resolver uses the cache header's ``imagesText`` table for library ranges and
the adjacent ``.symbols`` file for local symbols.  It deliberately does not
load the multi-gigabyte cache or symbol table into Python objects up front.
Only the symbol range belonging to a library that is actually referenced by a
trace is indexed.
"""

from __future__ import annotations

from bisect import bisect_right
from copy import deepcopy
from dataclasses import dataclass
import mmap
import os
from pathlib import Path
import struct
from typing import Any, Iterable


HEADER_IMAGES_TEXT_OFFSET = 136
HEADER_IMAGES_TEXT_COUNT = 144
HEADER_LOCAL_SYMBOLS_OFFSET = 72
HEADER_PLATFORM = 216
HEADER_FORMAT_VERSION = 220
HEADER_SHARED_REGION_START = 224
HEADER_SHARED_REGION_SIZE = 232
HEADER_MAX_SLIDE = 240
HEADER_MAPPING_WITH_SLIDE_OFFSET = 312
HEADER_MAPPING_WITH_SLIDE_COUNT = 320
MIN_HEADER_BYTES = HEADER_MAPPING_WITH_SLIDE_COUNT + 8

USER_CODE_POINTER_MASK = (1 << 48) - 1
# arm64 kernel addresses occupy the top canonical region (the current XNU
# image uses 0xfffffff0...).  A user pointer can legitimately receive 0xffff
# in its PAC field, so checking only the top 16 bits would misclassify it.
KERNEL_ADDRESS_MIN = 0xFFFFFFF000000000
LOCAL_SYMBOLS_HEADER = struct.Struct("<6I")
IMAGE_TEXT_ENTRY = struct.Struct("<16sQ2I")
LOCAL_SYMBOLS_ENTRY_64 = struct.Struct("<Q2I")
NLIST_64 = struct.Struct("<IBBHQ")

N_STAB = 0xE0
N_PEXT = 0x10
N_TYPE = 0x0E
N_EXT = 0x01
N_SECT = 0x0E


class SharedCacheError(RuntimeError):
    """Raised when a shared-cache file is missing or structurally invalid."""


@dataclass(frozen=True)
class CacheImage:
    uuid: str
    vmaddr: int
    size: int
    path: str
    dylib_offset: int

    @property
    def end(self) -> int:
        return self.vmaddr + self.size


@dataclass(frozen=True)
class _SymbolCandidate:
    value: int
    strx: int
    n_type: int
    n_sect: int


@dataclass(frozen=True)
class _SymbolIndex:
    addresses: tuple[int, ...]
    candidates: tuple[_SymbolCandidate, ...]


def parse_address(value: int | str) -> int:
    """Parse an integer or hexadecimal/decimal address string."""
    if isinstance(value, bool):
        raise ValueError("boolean is not an address")
    if isinstance(value, int):
        return value
    return int(value.strip(), 0)


def strip_user_pac(address: int, kernel_address_min: int = KERNEL_ADDRESS_MIN) -> tuple[int, bool]:
    """Apply the arm64e user-code equivalent of clearing PAC/tag bits.

    ``xpaci`` removes bits 48..63 from a user instruction pointer.  Kernel
    pointers are left untouched so they cannot accidentally alias a low user
    address.  ``kernel_address_min`` selects the kernel half of the address
    space (D17AP: 0xfffffff000000000, V57AP: 0xfffffe0000000000).
    """
    if address >= kernel_address_min:
        return address, False
    normalized = address & USER_CODE_POINTER_MASK
    return normalized, normalized != address


def _default_kernel_address_min() -> int:
    raw = os.environ.get('PERIDOT_KERNEL_ADDRESS_MIN')
    return parse_address(raw) if raw else KERNEL_ADDRESS_MIN


def _as_hex(value: int | None) -> str | None:
    return None if value is None else hex(value)


def _int_field(value: Any) -> int:
    if isinstance(value, int):
        return value
    return parse_address(value)


def _cstring_from_mapping(
    mapping: mmap.mmap,
    offset: int,
    limit: int | None = None,
) -> str:
    if offset < 0 or offset >= len(mapping):
        raise SharedCacheError(
            f"string offset 0x{offset:x} is outside cache file "
            f"(size 0x{len(mapping):x})"
        )
    end_limit = len(mapping) if limit is None else min(len(mapping), limit)
    end = mapping.find(b"\0", offset, end_limit)
    if end < 0:
        raise SharedCacheError(
            f"unterminated string at cache offset 0x{offset:x}"
        )
    return bytes(mapping[offset:end]).decode("utf-8", errors="replace")


def _valid_symbol(n_type: int, n_sect: int) -> bool:
    return (
        (n_type & N_STAB) == 0
        and (n_type & N_TYPE) == N_SECT
        and n_sect != 0
    )


def _symbol_rank(n_type: int) -> int:
    if n_type & N_EXT:
        return 0
    if n_type & N_PEXT:
        return 1
    return 2


class SharedCacheResolver:
    """Resolve runtime or unslid user addresses against one shared cache."""

    def __init__(
        self,
        *,
        arch: str,
        main_path: Path,
        symbols_path: Path | None,
        images: list[CacheImage],
        shared_region_start: int,
        shared_region_size: int,
        max_slide: int,
        platform: int,
        format_version: int,
        mapping_with_slide_offset: int,
        mapping_with_slide_count: int,
        symbols_mmap: mmap.mmap | None,
        symbols_handle: Any | None,
        local_symbols: dict[str, int] | None,
        symbol_error: str | None,
        kernel_address_min: int = KERNEL_ADDRESS_MIN,
    ) -> None:
        self.kernel_address_min = kernel_address_min
        self.arch = arch
        self.main_path = main_path
        self.symbols_path = symbols_path
        self.images = tuple(sorted(images, key=lambda item: item.vmaddr))
        self._image_starts = tuple(item.vmaddr for item in self.images)
        self.shared_region_start = shared_region_start
        self.shared_region_size = shared_region_size
        self.max_slide = max_slide
        self.platform = platform
        self.format_version = format_version
        self.mapping_with_slide_offset = mapping_with_slide_offset
        self.mapping_with_slide_count = mapping_with_slide_count
        self._symbols_mmap = symbols_mmap
        self._symbols_handle = symbols_handle
        self._local_symbols = local_symbols
        self.symbol_error = symbol_error
        self._entry_by_offset: dict[int, tuple[int, int]] = {}
        self._symbol_indexes: dict[int, _SymbolIndex | Exception] = {}
        if self._symbols_mmap is not None and local_symbols is not None:
            self._load_local_symbol_entries()

    @classmethod
    def from_root(
        cls,
        root: Path | str,
        *,
        arch: str = "arm64e",
        cache_file: Path | str | None = None,
        symbols_file: Path | str | None = None,
        kernel_address_min: int | None = None,
    ) -> "SharedCacheResolver":
        root_path = Path(root).expanduser()
        main_path = (
            Path(cache_file).expanduser()
            if cache_file is not None
            else root_path / f"dyld_shared_cache_{arch}"
        )
        if not main_path.is_file():
            raise SharedCacheError(f"dyld shared cache not found: {main_path}")

        explicit_symbols = symbols_file is not None
        symbols_path = (
            Path(symbols_file).expanduser()
            if explicit_symbols
            else Path(f"{main_path}.symbols")
        )
        if not symbols_path.is_file():
            if explicit_symbols:
                raise SharedCacheError(
                    f"shared-cache symbol file not found: {symbols_path}"
                )
            symbols_path = None

        with main_path.open("rb") as handle:
            if os.fstat(handle.fileno()).st_size < MIN_HEADER_BYTES:
                raise SharedCacheError(
                    f"shared-cache header is truncated: {main_path}"
                )
            mapping = mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ)
            try:
                magic = bytes(mapping[:16])
                if not magic.startswith(b"dyld_v1"):
                    raise SharedCacheError(
                        f"unexpected shared-cache magic {magic!r}: {main_path}"
                    )
                images_offset = struct.unpack_from(
                    "<Q", mapping, HEADER_IMAGES_TEXT_OFFSET
                )[0]
                images_count = struct.unpack_from(
                    "<Q", mapping, HEADER_IMAGES_TEXT_COUNT
                )[0]
                if images_count == 0 or images_count > 1_000_000:
                    raise SharedCacheError(
                        f"unsupported imagesText count {images_count}: {main_path}"
                    )
                table_end = images_offset + images_count * IMAGE_TEXT_ENTRY.size
                if images_offset >= len(mapping) or table_end > len(mapping):
                    raise SharedCacheError(
                        "imagesText table lies outside the cache header file: "
                        f"offset=0x{images_offset:x} count={images_count}"
                    )
                shared_region_start = struct.unpack_from(
                    "<Q", mapping, HEADER_SHARED_REGION_START
                )[0]
                shared_region_size = struct.unpack_from(
                    "<Q", mapping, HEADER_SHARED_REGION_SIZE
                )[0]
                max_slide = struct.unpack_from(
                    "<Q", mapping, HEADER_MAX_SLIDE
                )[0]
                platform = struct.unpack_from(
                    "<I", mapping, HEADER_PLATFORM
                )[0]
                format_version = struct.unpack_from(
                    "<I", mapping, HEADER_FORMAT_VERSION
                )[0]
                mapping_offset = struct.unpack_from(
                    "<Q", mapping, HEADER_MAPPING_WITH_SLIDE_OFFSET
                )[0]
                mapping_count = struct.unpack_from(
                    "<Q", mapping, HEADER_MAPPING_WITH_SLIDE_COUNT
                )[0]

                images: list[CacheImage] = []
                for index in range(images_count):
                    entry_offset = images_offset + index * IMAGE_TEXT_ENTRY.size
                    uuid, vmaddr, size, path_offset = (
                        IMAGE_TEXT_ENTRY.unpack_from(mapping, entry_offset)
                    )
                    if size == 0 or vmaddr < shared_region_start:
                        continue
                    path = _cstring_from_mapping(mapping, path_offset)
                    images.append(
                        CacheImage(
                            uuid=uuid.hex(),
                            vmaddr=vmaddr,
                            size=size,
                            path=path,
                            dylib_offset=vmaddr - shared_region_start,
                        )
                    )
                if not images:
                    raise SharedCacheError(
                        f"imagesText contains no usable images: {main_path}"
                    )
            finally:
                mapping.close()

        symbols_mmap: mmap.mmap | None = None
        symbols_handle: Any | None = None
        local_symbols: dict[str, int] | None = None
        symbol_error: str | None = None
        if symbols_path is None:
            symbol_error = f"symbol file is not available: {main_path}.symbols"
        else:
            try:
                symbols_handle = symbols_path.open("rb")
                if os.fstat(symbols_handle.fileno()).st_size < 88:
                    raise SharedCacheError(
                        f"shared-cache symbol header is truncated: {symbols_path}"
                    )
                symbols_mmap = mmap.mmap(
                    symbols_handle.fileno(), 0, access=mmap.ACCESS_READ
                )
                local_offset = struct.unpack_from(
                    "<Q", symbols_mmap, HEADER_LOCAL_SYMBOLS_OFFSET
                )[0]
                if local_offset == 0:
                    raise SharedCacheError(
                        f"symbol file has no local-symbol directory: {symbols_path}"
                    )
                if local_offset + LOCAL_SYMBOLS_HEADER.size > len(symbols_mmap):
                    raise SharedCacheError(
                        f"local-symbol header lies outside {symbols_path}"
                    )
                (
                    nlist_offset,
                    nlist_count,
                    strings_offset,
                    strings_size,
                    entries_offset,
                    entries_count,
                ) = LOCAL_SYMBOLS_HEADER.unpack_from(symbols_mmap, local_offset)
                nlist_end = local_offset + nlist_offset + nlist_count * NLIST_64.size
                strings_end = local_offset + strings_offset + strings_size
                entries_end = (
                    local_offset
                    + entries_offset
                    + entries_count * LOCAL_SYMBOLS_ENTRY_64.size
                )
                if (
                    nlist_end > len(symbols_mmap)
                    or strings_end > len(symbols_mmap)
                    or entries_end > len(symbols_mmap)
                ):
                    raise SharedCacheError(
                        "local-symbol tables extend past the end of "
                        f"{symbols_path}"
                    )
                local_symbols = {
                    "offset": local_offset,
                    "nlist_offset": nlist_offset,
                    "nlist_count": nlist_count,
                    "strings_offset": strings_offset,
                    "strings_size": strings_size,
                    "entries_offset": entries_offset,
                    "entries_count": entries_count,
                }
            except (OSError, SharedCacheError, struct.error) as error:
                symbol_error = str(error)
                if symbols_mmap is not None:
                    symbols_mmap.close()
                    symbols_mmap = None
                if symbols_handle is not None:
                    symbols_handle.close()
                    symbols_handle = None
                local_symbols = None

        return cls(
            arch=arch,
            main_path=main_path.resolve(),
            symbols_path=symbols_path.resolve() if symbols_path is not None else None,
            images=images,
            shared_region_start=shared_region_start,
            shared_region_size=shared_region_size,
            max_slide=max_slide,
            platform=platform,
            format_version=format_version,
            mapping_with_slide_offset=mapping_offset,
            mapping_with_slide_count=mapping_count,
            symbols_mmap=symbols_mmap,
            symbols_handle=symbols_handle,
            local_symbols=local_symbols,
            symbol_error=symbol_error,
            kernel_address_min=(_default_kernel_address_min()
                                if kernel_address_min is None else kernel_address_min),
        )

    def close(self) -> None:
        if self._symbols_mmap is not None:
            self._symbols_mmap.close()
            self._symbols_mmap = None
        if self._symbols_handle is not None:
            self._symbols_handle.close()
            self._symbols_handle = None
        self._symbol_indexes.clear()

    def __enter__(self) -> "SharedCacheResolver":
        return self

    def __exit__(self, exc_type: Any, exc: Any, traceback: Any) -> None:
        self.close()

    def _load_local_symbol_entries(self) -> None:
        assert self._symbols_mmap is not None
        assert self._local_symbols is not None
        base = self._local_symbols["offset"] + self._local_symbols["entries_offset"]
        count = self._local_symbols["entries_count"]
        for index in range(count):
            offset, start, nlist_count = LOCAL_SYMBOLS_ENTRY_64.unpack_from(
                self._symbols_mmap,
                base + index * LOCAL_SYMBOLS_ENTRY_64.size,
            )
            if (
                start + nlist_count <= self._local_symbols["nlist_count"]
                and offset not in self._entry_by_offset
            ):
                self._entry_by_offset[offset] = (start, nlist_count)

    def cache_info(self) -> dict[str, Any]:
        return {
            "arch": self.arch,
            "main_file": str(self.main_path),
            "symbols_file": (
                str(self.symbols_path) if self.symbols_path is not None else None
            ),
            "images": len(self.images),
            "shared_region_start": _as_hex(self.shared_region_start),
            "shared_region_size": _as_hex(self.shared_region_size),
            "max_slide": _as_hex(self.max_slide),
            "platform": self.platform,
            "format_version": _as_hex(self.format_version),
            "kernel_address_min": _as_hex(self.kernel_address_min),
            "mapping_with_slide_offset": _as_hex(
                self.mapping_with_slide_offset
            ),
            "mapping_with_slide_count": self.mapping_with_slide_count,
            "symbols_available": self._symbols_mmap is not None,
            "local_symbols": (
                dict(self._local_symbols) if self._local_symbols is not None else None
            ),
            "symbol_error": self.symbol_error,
        }

    def _image_for_address(self, unslid_address: int) -> CacheImage | None:
        index = bisect_right(self._image_starts, unslid_address) - 1
        if index < 0:
            return None
        image = self.images[index]
        if image.vmaddr <= unslid_address < image.end:
            return image
        return None

    def _symbol_index(self, image: CacheImage) -> _SymbolIndex | Exception:
        cached = self._symbol_indexes.get(image.dylib_offset)
        if cached is not None:
            return cached
        if self._symbols_mmap is None or self._local_symbols is None:
            error = SharedCacheError(
                self.symbol_error or "local symbols are unavailable"
            )
            self._symbol_indexes[image.dylib_offset] = error
            return error
        entry = self._entry_by_offset.get(image.dylib_offset)
        if entry is None:
            error = SharedCacheError(
                f"no local-symbol entry for {image.path} "
                f"(dylibOffset=0x{image.dylib_offset:x})"
            )
            self._symbol_indexes[image.dylib_offset] = error
            return error
        start, count = entry
        nlist_base = (
            self._local_symbols["offset"]
            + self._local_symbols["nlist_offset"]
            + start * NLIST_64.size
        )
        by_address: dict[int, tuple[tuple[int, int], _SymbolCandidate]] = {}
        for index in range(count):
            strx, n_type, n_sect, _desc, value = NLIST_64.unpack_from(
                self._symbols_mmap,
                nlist_base + index * NLIST_64.size,
            )
            if not _valid_symbol(n_type, n_sect):
                continue
            if not image.vmaddr <= value <= image.end:
                continue
            candidate = _SymbolCandidate(
                value=value,
                strx=strx,
                n_type=n_type,
                n_sect=n_sect,
            )
            preference = (_symbol_rank(n_type), strx)
            current = by_address.get(value)
            if current is None or preference < current[0]:
                by_address[value] = (preference, candidate)
        addresses = tuple(sorted(by_address))
        index_result = _SymbolIndex(
            addresses=addresses,
            candidates=tuple(by_address[value][1] for value in addresses),
        )
        self._symbol_indexes[image.dylib_offset] = index_result
        return index_result

    def _symbol_name(self, strx: int) -> str | None:
        if self._symbols_mmap is None or self._local_symbols is None:
            return None
        if strx >= self._local_symbols["strings_size"]:
            return None
        start = (
            self._local_symbols["offset"]
            + self._local_symbols["strings_offset"]
            + strx
        )
        limit = (
            self._local_symbols["offset"]
            + self._local_symbols["strings_offset"]
            + self._local_symbols["strings_size"]
        )
        try:
            return _cstring_from_mapping(self._symbols_mmap, start, limit)
        except SharedCacheError:
            return None

    def _resolve_symbol(
        self,
        image: CacheImage,
        unslid_address: int,
    ) -> tuple[_SymbolCandidate | None, str | None]:
        try:
            index = self._symbol_index(image)
        except Exception as error:  # mmap/struct errors become trace metadata.
            return None, str(error)
        if isinstance(index, Exception):
            return None, str(index)
        position = bisect_right(index.addresses, unslid_address) - 1
        if position < 0:
            return None, "no preceding symbol"
        candidate = index.candidates[position]
        if self._symbol_name(candidate.strx) is None:
            return None, "symbol name is outside the string table"
        return candidate, None

    def resolve(
        self,
        address: int | str,
        *,
        slide: int | str = 0,
    ) -> dict[str, Any]:
        """Resolve one address and return JSON-friendly metadata."""
        raw_address = parse_address(address)
        cache_slide = parse_address(slide)
        normalized, pac_stripped = strip_user_pac(raw_address, self.kernel_address_min)
        is_kernel_address = raw_address >= self.kernel_address_min
        result: dict[str, Any] = {
            "input": _as_hex(raw_address),
            "normalized": _as_hex(normalized),
            "pac_stripped": pac_stripped,
            "slide": _as_hex(cache_slide),
            "slide_applied": None,
            "unslid": None,
            "status": "not_in_cache",
            "image": None,
            "image_base": None,
            "image_offset": None,
            "symbol": None,
            "symbol_address": None,
            "symbol_offset": None,
            "reason": None,
        }
        if raw_address == 0:
            result.update(status="skipped", reason="null address")
            return result
        if is_kernel_address:
            result.update(
                unslid=_as_hex(normalized),
                slide_applied=False,
                reason="kernel address is outside the user shared cache",
            )
            return result

        unslid = normalized - cache_slide
        image = self._image_for_address(unslid)
        slide_applied = cache_slide != 0
        if image is None and cache_slide != 0:
            raw_image = self._image_for_address(normalized)
            if raw_image is not None:
                image = raw_image
                unslid = normalized
                slide_applied = False
        result["unslid"] = _as_hex(unslid)
        result["slide_applied"] = slide_applied
        if image is None:
            return result

        result.update(
            image=image.path,
            image_base=_as_hex(image.vmaddr),
            image_offset=unslid - image.vmaddr,
        )
        candidate, error = self._resolve_symbol(image, unslid)
        if candidate is None:
            result.update(status="image_only", reason=error)
            return result
        symbol = self._symbol_name(candidate.strx)
        if symbol is None:
            result.update(status="image_only", reason=error or "missing symbol name")
            return result
        result.update(
            status="ok",
            symbol=symbol,
            symbol_address=_as_hex(candidate.value),
            symbol_offset=unslid - candidate.value,
        )
        return result


def _cache_root_candidates(
    explicit: Path | None,
    arch: str,
    home: Path | None = None,
) -> list[Path]:
    filename = f"dyld_shared_cache_{arch}"
    if explicit is not None:
        root = explicit.expanduser()
        if root.is_file():
            return [root.parent]
        return [
            root,
            root / "System" / "Library" / "Caches" / "com.apple.dyld",
            root
            / "root"
            / "System"
            / "Library"
            / "Caches"
            / "com.apple.dyld",
            root / "dyld",
        ]
    home_path = Path.home() if home is None else home
    return [
        home_path
        / ".cache"
        / "peridot27"
        / "fsapfs"
        / "mnt-cryptex"
        / "root"
        / "System"
        / "Library"
        / "Caches"
        / "com.apple.dyld",
        home_path
        / ".cache"
        / "peridot27"
        / "fsapfs"
        / "mnt-os"
        / "root"
        / "System"
        / "Library"
        / "Caches"
        / "com.apple.dyld",
        home_path
        / ".cache"
        / "peridot27"
        / "fsapfs"
        / "mnt-os"
        / "root"
        / "System"
        / "Library"
        / "dyld",
    ]


def find_cache_root(
    explicit: Path | str | None = None,
    *,
    arch: str = "arm64e",
    home: Path | None = None,
) -> Path | None:
    """Return a directory containing ``dyld_shared_cache_<arch>``."""
    explicit_path = Path(explicit) if explicit is not None else None
    filename = f"dyld_shared_cache_{arch}"
    candidates = _cache_root_candidates(explicit_path, arch, home=home)
    for candidate in candidates:
        if (candidate / filename).is_file():
            return candidate.resolve()
    if explicit_path is not None:
        searched = ", ".join(str(item) for item in candidates)
        raise SharedCacheError(
            f"cannot find {filename} under explicit cache root "
            f"{explicit_path}; searched: {searched}"
        )
    return None


def _skipped_result(address: int | str) -> dict[str, Any]:
    value = parse_address(address)
    return {
        "input": _as_hex(value),
        "normalized": _as_hex(value),
        "pac_stripped": False,
        "slide": None,
        "slide_applied": False,
        "unslid": None,
        "status": "skipped",
        "image": None,
        "image_base": None,
        "image_offset": None,
        "symbol": None,
        "symbol_address": None,
        "symbol_offset": None,
        "reason": "null address",
    }


def _resolve_or_skip(
    resolver: SharedCacheResolver,
    address: int | str | None,
    slide: int,
) -> dict[str, Any] | None:
    if address is None:
        return None
    value = parse_address(address)
    if value == 0:
        return _skipped_result(value)
    return resolver.resolve(value, slide=slide)


def annotate_report(
    report: dict[str, Any],
    resolver: SharedCacheResolver,
) -> dict[str, Any]:
    """Return a copy of a trace report with shared-cache annotations."""
    annotated = deepcopy(report)
    annotated["symbolication"] = {
        "schema": "peridot-trace-symbolication/v1",
        "cache": resolver.cache_info(),
        "summary": {},
    }

    for process in annotated.get("processes", []):
        if not isinstance(process, dict) or process.get("user_pc") is None:
            continue
        slide = _int_field(process.get("cache_slide") or 0)
        process["symbolication"] = {
            "user_pc": _resolve_or_skip(
                resolver, process.get("user_pc"), slide
            )
        }

    for role in annotated.get("roles", {}).values():
        if not isinstance(role, dict):
            continue
        slide = _int_field(role.get("cache_slide") or 0)
        role_symbols: dict[str, Any] = {}
        if role.get("pc") is not None:
            role_symbols["pc"] = _resolve_or_skip(resolver, role["pc"], slide)
        if role.get("lr") is not None:
            role_symbols["lr"] = _resolve_or_skip(resolver, role["lr"], slide)
        role_symbols["frames"] = [
            _resolve_or_skip(resolver, frame, slide)
            for frame in role.get("frames", [])
        ]
        groups: list[dict[str, Any]] = []
        for group in role.get("thread_groups", []):
            if not isinstance(group, dict):
                continue
            groups.append(
                {
                    "index": group.get("index"),
                    "pc": _resolve_or_skip(resolver, group.get("pc"), slide),
                    "lr": _resolve_or_skip(resolver, group.get("lr"), slide),
                    "frames": [
                        _resolve_or_skip(resolver, frame, slide)
                        for frame in group.get("frames", [])
                    ],
                }
            )
        role_symbols["thread_groups"] = groups
        role["symbolication"] = role_symbols

        for row in role.get("hot_rows", []):
            if not isinstance(row, dict):
                continue
            row_symbols: dict[str, Any] = {}
            if row.get("pc") is not None:
                row_symbols["pc"] = _resolve_or_skip(resolver, row["pc"], slide)
            if row.get("lr") is not None:
                row_symbols["lr"] = _resolve_or_skip(resolver, row["lr"], slide)
            if row.get("frames"):
                row_symbols["frames"] = [
                    _resolve_or_skip(resolver, frame, slide)
                    for frame in row["frames"]
                ]
            if row_symbols:
                row["symbolication"] = row_symbols

    counts: dict[str, int] = {}
    for result in _walk_results(annotated):
        status = str(result.get("status", "unknown"))
        counts[status] = counts.get(status, 0) + 1
    annotated["symbolication"]["summary"] = counts
    return annotated


def annotate_unavailable(
    report: dict[str, Any],
    reason: str,
) -> dict[str, Any]:
    """Attach a clear unavailable marker without changing trace rows."""
    annotated = deepcopy(report)
    annotated["symbolication"] = {
        "schema": "peridot-trace-symbolication/v1",
        "cache": None,
        "available": False,
        "reason": reason,
        "summary": {},
    }
    return annotated


def _walk_results(node: Any) -> Iterable[dict[str, Any]]:
    if isinstance(node, dict):
        if "input" in node and "status" in node:
            yield node
            return
        for value in node.values():
            yield from _walk_results(value)
    elif isinstance(node, list):
        for value in node:
            yield from _walk_results(value)


def _format_result(result: dict[str, Any] | None) -> str | None:
    if not result or result.get("status") == "skipped":
        return None
    address = result.get("input")
    status = result.get("status")
    if status == "ok":
        return (
            f"{address} -> {result.get('image')} "
            f"{result.get('symbol')}+{result.get('symbol_offset')}"
        )
    if status == "image_only":
        reason = result.get("reason") or "no local symbol"
        return (
            f"{address} -> {result.get('image')} "
            f"+0x{int(result.get('image_offset', 0)):x} "
            f"(image only: {reason})"
        )
    if status == "not_in_cache":
        reason = result.get("reason")
        suffix = f" ({reason})" if reason else ""
        return f"{address} -> outside shared cache{suffix}"
    return f"{address} -> {status}: {result.get('reason') or ''}".rstrip()


def format_symbolication_lines(report: dict[str, Any]) -> list[str]:
    """Format symbol annotations as compact deterministic text lines."""
    metadata = report.get("symbolication")
    if not isinstance(metadata, dict):
        return []
    lines: list[str] = []
    if metadata.get("available") is False:
        lines.append(
            f"symbolication unavailable: {metadata.get('reason', 'unknown error')}"
        )
        return lines
    cache = metadata.get("cache")
    if isinstance(cache, dict):
        local_symbols = cache.get("local_symbols")
        if cache.get("symbols_available") and isinstance(local_symbols, dict):
            symbols = (
                "local symbols available, "
                f"{local_symbols.get('entries_count')} library entries, "
                f"{local_symbols.get('nlist_count')} nlist records"
            )
        elif cache.get("symbols_available"):
            symbols = "local symbols available"
        else:
            symbols = f"symbols unavailable: {cache.get('symbol_error')}"
        lines.append(
            f"shared cache: {cache.get('main_file')} "
            f"({cache.get('images')} images, {symbols})"
        )
    summary = metadata.get("summary") or {}
    if summary:
        lines.append(
            "symbolication: "
            + " ".join(f"{key}={summary[key]}" for key in sorted(summary))
        )

    for process in report.get("processes", []):
        symbolication = process.get("symbolication") if isinstance(process, dict) else None
        if not isinstance(symbolication, dict):
            continue
        rendered = _format_result(symbolication.get("user_pc"))
        if rendered:
            lines.append(
                f"  PROC{process.get('slot')} {process.get('name', '')} user_pc: "
                f"{rendered}"
            )

    for char, role in report.get("roles", {}).items():
        if not isinstance(role, dict) or not isinstance(role.get("symbolication"), dict):
            continue
        symbols = role["symbolication"]
        role_lines: list[str] = []
        for label in ("pc", "lr"):
            rendered = _format_result(symbols.get(label))
            if rendered:
                role_lines.append(f"  {label}: {rendered}")
        for index, frame in enumerate(symbols.get("frames", []), 1):
            rendered = _format_result(frame)
            if rendered:
                role_lines.append(f"  frame {index:02d}: {rendered}")
        for group in symbols.get("thread_groups", []):
            prefix = f"  group #{group.get('index')}"
            rendered_parts: list[str] = []
            for label in ("pc", "lr"):
                rendered = _format_result(group.get(label))
                if rendered:
                    rendered_parts.append(f"{label} {rendered}")
            if rendered_parts:
                role_lines.append(f"{prefix} {'; '.join(rendered_parts)}")
            for index, frame in enumerate(group.get("frames", []), 1):
                rendered = _format_result(frame)
                if rendered:
                    role_lines.append(f"{prefix} frame {index:02d}: {rendered}")
        for row in role.get("hot_rows", []):
            row_symbols = row.get("symbolication") if isinstance(row, dict) else None
            if not isinstance(row_symbols, dict):
                continue
            rendered_parts = []
            for label in ("pc", "lr"):
                rendered = _format_result(row_symbols.get(label))
                if rendered:
                    rendered_parts.append(f"{label} {rendered}")
            for index, frame in enumerate(row_symbols.get("frames", []), 1):
                rendered = _format_result(frame)
                if rendered:
                    rendered_parts.append(f"frame {index:02d} {rendered}")
            if rendered_parts:
                role_lines.append(
                    f"  {row.get('kind', 'HOT')} symbols: "
                    + "; ".join(rendered_parts)
                )
        if role_lines:
            lines.append(f"[{char}] {role.get('name')} symbols:")
            lines.extend(role_lines)
    return lines
