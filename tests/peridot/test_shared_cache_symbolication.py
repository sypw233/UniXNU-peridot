import importlib.util
from pathlib import Path
import struct
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


shared_cache = load_module(
    "peridot_shared_cache_test_module",
    ROOT / "scripts" / "peridot_shared_cache.py",
)
trace_report = load_module(
    "peridot_trace_report_test_module",
    ROOT / "scripts" / "peridot-trace-report.py",
)


SHARED_REGION_START = 0x180000000
IMAGE_ONE_BASE = SHARED_REGION_START + 0x100000
IMAGE_TWO_BASE = SHARED_REGION_START + 0x300000
IMAGE_ONE_SIZE = 0x200000
IMAGE_TWO_SIZE = 0x100000
TEST_SLIDE = 0x288C000


def write_synthetic_cache(
    directory: Path,
    *,
    include_symbols: bool = True,
) -> tuple[Path, Path]:
    main = directory / "dyld_shared_cache_arm64e"
    image_table_offset = 0x1000
    image_one_path = b"/usr/lib/libtest.dylib\0"
    image_two_path = b"/usr/lib/libnosym.dylib\0"
    image_one_path_offset = 0x1800
    image_two_path_offset = image_one_path_offset + len(image_one_path)
    main_bytes = bytearray(0x2000)
    main_bytes[:16] = b"dyld_v1  arm64e\0"
    struct.pack_into("<Q", main_bytes, 72, 0)
    struct.pack_into("<Q", main_bytes, 80, 0)
    struct.pack_into("<Q", main_bytes, 136, image_table_offset)
    struct.pack_into("<Q", main_bytes, 144, 2)
    struct.pack_into("<I", main_bytes, 216, 2)
    struct.pack_into("<I", main_bytes, 220, 0x1000)
    struct.pack_into("<Q", main_bytes, 224, SHARED_REGION_START)
    struct.pack_into("<Q", main_bytes, 232, 0x1000000)
    struct.pack_into("<Q", main_bytes, 240, 0x20000000)
    struct.pack_into("<Q", main_bytes, 312, 0x100000270)
    struct.pack_into("<Q", main_bytes, 320, 0)
    struct.pack_into(
        "<16sQ2I",
        main_bytes,
        image_table_offset,
        bytes(range(16)),
        IMAGE_ONE_BASE,
        IMAGE_ONE_SIZE,
        image_one_path_offset,
    )
    struct.pack_into(
        "<16sQ2I",
        main_bytes,
        image_table_offset + 32,
        bytes(range(16, 32)),
        IMAGE_TWO_BASE,
        IMAGE_TWO_SIZE,
        image_two_path_offset,
    )
    main_bytes[image_one_path_offset : image_one_path_offset + len(image_one_path)] = (
        image_one_path
    )
    main_bytes[image_two_path_offset : image_two_path_offset + len(image_two_path)] = (
        image_two_path
    )
    main.write_bytes(main_bytes)

    symbols = Path(f"{main}.symbols")
    if include_symbols:
        local_offset = 0x4000
        nlist_offset = 0x1000
        strings_offset = 0x2000
        entries_offset = 0x100
        nlist_count = 4
        strings = (
            b"_test_start\0"
            b"_local_alias\0"
            b"_test_next\0"
            b"$x_stab_should_be_ignored\0"
        )
        names = [
            (0, 0x0F, 1, IMAGE_ONE_BASE + 0x100),
            (12, 0x0E, 1, IMAGE_ONE_BASE + 0x100),
            (25, 0x0F, 1, IMAGE_ONE_BASE + 0x300),
            (36, 0x24, 1, IMAGE_ONE_BASE + 0x300),
        ]
        symbols_bytes = bytearray(0x8000)
        symbols_bytes[:16] = b"dyld_v1  arm64e\0"
        struct.pack_into("<Q", symbols_bytes, 72, local_offset)
        struct.pack_into("<Q", symbols_bytes, 80, len(symbols_bytes) - local_offset)
        struct.pack_into(
            "<6I",
            symbols_bytes,
            local_offset,
            nlist_offset,
            nlist_count,
            strings_offset,
            len(strings),
            entries_offset,
            1,
        )
        struct.pack_into(
            "<Q2I",
            symbols_bytes,
            local_offset + entries_offset,
            IMAGE_ONE_BASE - SHARED_REGION_START,
            0,
            nlist_count,
        )
        for index, (strx, n_type, n_sect, value) in enumerate(names):
            struct.pack_into(
                "<IBBHQ",
                symbols_bytes,
                local_offset + nlist_offset + index * 16,
                strx,
                n_type,
                n_sect,
                0,
                value,
            )
        strings_start = local_offset + strings_offset
        symbols_bytes[strings_start : strings_start + len(strings)] = strings
        symbols.write_bytes(symbols_bytes)
    return main, symbols


class SharedCacheSymbolicationTest(unittest.TestCase):
    def test_synthetic_cache_pac_slide_and_symbol_selection(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            write_synthetic_cache(root)
            self.assertEqual(
                shared_cache.find_cache_root(root),
                root.resolve(),
            )
            with shared_cache.SharedCacheResolver.from_root(root) as resolver:
                info = resolver.cache_info()
                self.assertTrue(info["symbols_available"])
                self.assertEqual(info["images"], 2)
                self.assertEqual(info["mapping_with_slide_offset"], "0x100000270")
                self.assertEqual(info["mapping_with_slide_count"], 0)

                runtime = IMAGE_ONE_BASE + 0x140 + TEST_SLIDE
                # 0xffff is a valid PAC value, not evidence that the pointer
                # belongs to the kernel.
                pac_address = (0xFFFF << 48) | runtime
                result = resolver.resolve(pac_address, slide=TEST_SLIDE)
                self.assertEqual(result["status"], "ok")
                self.assertTrue(result["pac_stripped"])
                self.assertEqual(result["normalized"], hex(runtime))
                self.assertEqual(result["image"], "/usr/lib/libtest.dylib")
                self.assertEqual(result["symbol"], "_test_start")
                self.assertEqual(result["symbol_offset"], 0x40)
                self.assertEqual(result["unslid"], hex(IMAGE_ONE_BASE + 0x140))

                image_only = resolver.resolve(
                    IMAGE_TWO_BASE + 0x80 + TEST_SLIDE,
                    slide=TEST_SLIDE,
                )
                self.assertEqual(image_only["status"], "image_only")
                self.assertEqual(image_only["image"], "/usr/lib/libnosym.dylib")
                self.assertEqual(image_only["image_offset"], 0x80)
                self.assertIn("no local-symbol entry", image_only["reason"])

                outside = resolver.resolve(0x100123000, slide=TEST_SLIDE)
                self.assertEqual(outside["status"], "not_in_cache")
                self.assertIsNone(outside["image"])

                skipped = resolver.resolve(0, slide=TEST_SLIDE)
                self.assertEqual(skipped["status"], "skipped")

                kernel = resolver.resolve(0xFFFFFFF009FB245C, slide=TEST_SLIDE)
                self.assertEqual(kernel["status"], "not_in_cache")
                self.assertIn("kernel address", kernel["reason"])

    def test_raw_unslid_address_fallback(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            write_synthetic_cache(root)
            with shared_cache.SharedCacheResolver.from_root(root) as resolver:
                result = resolver.resolve(
                    IMAGE_ONE_BASE + 0x320,
                    slide=TEST_SLIDE,
                )
                self.assertEqual(result["status"], "ok")
                self.assertFalse(result["slide_applied"])
                self.assertEqual(result["symbol"], "_test_next")
                self.assertEqual(result["symbol_offset"], 0x20)

    def test_v57ap_kernel_boundary_preserves_kernel_pointers(self):
        address = 0xFFFFFE000A174F30
        self.assertEqual(
            shared_cache.strip_user_pac(address, 0xFFFFFE0000000000),
            (address, False),
        )
        self.assertNotEqual(
            shared_cache.strip_user_pac(address, 0xFFFFFFF000000000),
            (address, False),
        )
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            write_synthetic_cache(root)
            with shared_cache.SharedCacheResolver.from_root(
                root, kernel_address_min=0xFFFFFE0000000000
            ) as resolver:
                result = resolver.resolve(address)
            self.assertEqual(result["unslid"], hex(address))
            self.assertFalse(result["slide_applied"])
            self.assertIn("kernel address", result["reason"])

    def test_missing_symbols_file_keeps_library_resolution(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            write_synthetic_cache(root, include_symbols=False)
            with shared_cache.SharedCacheResolver.from_root(root) as resolver:
                info = resolver.cache_info()
                self.assertFalse(info["symbols_available"])
                self.assertIn("symbol file is not available", info["symbol_error"])
                result = resolver.resolve(
                    IMAGE_ONE_BASE + 0x140 + TEST_SLIDE,
                    slide=TEST_SLIDE,
                )
                self.assertEqual(result["status"], "image_only")
                self.assertEqual(result["image"], "/usr/lib/libtest.dylib")
                self.assertIn("symbol file is not available", result["reason"])

    def test_trace_annotations_and_text_report(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            write_synthetic_cache(root)
            text = f"""\
STKL p1 cache+{TEST_SLIDE:x} image=1005a4000 \
pc={IMAGE_ONE_BASE + 0x140 + TEST_SLIDE:x} \
lr={IMAGE_TWO_BASE + 0x80 + TEST_SLIDE:x} fperr=0 peer=-1/e1
STKL 01 100123000 {IMAGE_ONE_BASE + 0x340 + TEST_SLIDE:x} 0 0 0 0 0
STKL#2 x2 p-1() {IMAGE_ONE_BASE + 0x320 + TEST_SLIDE:x} \
{IMAGE_TWO_BASE + 0x90 + TEST_SLIDE:x} 0 0 0 0
STKU p3 cache+{TEST_SLIDE:x} image=100700000 \
pc={IMAGE_ONE_BASE + 0x150 + TEST_SLIDE:x} \
lr={IMAGE_TWO_BASE + 0x70 + TEST_SLIDE:x} fperr=0 peer=-1/e1
"""
            entry = {
                "trace_roles": [
                    "launchd",
                    "backboardd",
                    "SpringBoard",
                    "launchd_cache_loader",
                    "prng_seedctl",
                ]
            }
            report = trace_report.parse_trace_text(text, entry)
            with shared_cache.SharedCacheResolver.from_root(root) as resolver:
                annotated = shared_cache.annotate_report(report, resolver)

            launchd = annotated["roles"]["L"]["symbolication"]
            self.assertEqual(launchd["pc"]["symbol"], "_test_start")
            self.assertEqual(launchd["pc"]["symbol_offset"], 0x40)
            self.assertEqual(launchd["lr"]["status"], "image_only")
            self.assertEqual(launchd["frames"][0]["status"], "not_in_cache")
            self.assertEqual(launchd["frames"][1]["symbol"], "_test_next")
            group = launchd["thread_groups"][0]
            self.assertEqual(group["pc"]["symbol"], "_test_next")
            self.assertEqual(group["lr"]["status"], "image_only")

            summary = shared_cache.format_symbolication_lines(annotated)
            joined = "\n".join(summary)
            self.assertIn("shared cache:", joined)
            self.assertIn("_test_start+64", joined)
            self.assertIn("image only:", joined)
            self.assertIn("outside shared cache", joined)
            self.assertIn("[U] prng_seedctl symbols:", joined)
            self.assertNotIn("[B] backboardd symbols:", joined)
            self.assertEqual(annotated["symbolication"]["summary"]["ok"], 4)
            self.assertEqual(
                annotated["symbolication"]["summary"]["image_only"],
                3,
            )
            self.assertEqual(
                annotated["symbolication"]["summary"]["not_in_cache"],
                1,
            )

            formatted = trace_report.format_report(annotated)
            self.assertIn("[L] launchd symbols:", formatted)
            self.assertIn("_test_start+64", formatted)

    def test_unavailable_symbolication_is_explicit(self):
        report = {"roles": {}, "processes": [], "warnings": []}
        annotated = shared_cache.annotate_unavailable(
            report,
            "cache mount is offline",
        )
        lines = shared_cache.format_symbolication_lines(annotated)
        self.assertEqual(
            lines,
            ["symbolication unavailable: cache mount is offline"],
        )


if __name__ == "__main__":
    unittest.main()
