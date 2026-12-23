"""Check that the native kernel contains and calls the real BootLog writer."""

from pathlib import Path
import sys


def check_linkage(image, scan):
    symbols = {name: pc for pc, names in image.symbols().items() for name in names}
    required = ("_boot_log_tick", "_native_source_storage_start",
                "_kernel_thread_start_priority", "_boot_log_started",
                "_boot_log_state", "_boot_log_rounds", "_native_ufs_log_open")
    absent = [name for name in required if name not in symbols]
    if absent:
        raise ValueError("Missing BootLog implementation symbols: " + ", ".join(absent))
    starts = sorted(image.function_starts())

    def branches(name):
        start = symbols[name]
        following = next((pc for pc in starts if pc > start), None)
        if following is None or following <= start + 4:
            raise ValueError(f"{name} is empty or only a placeholder")
        code = image.read(start, following - start)
        if code[:4] == bytes.fromhex("c0035fd6"):
            raise ValueError(f"{name} immediately returns without running diagnostics")
        return [(pc, target) for pc, target, link in scan(code, start)[0] if link]

    tick_calls = branches("_boot_log_tick")
    if not any(target == symbols["_kernel_thread_start_priority"] for _, target in tick_calls):
        raise ValueError("boot_log_tick does not call the writer thread creation routine")
    startup_calls = branches("_native_source_storage_start")
    calls = [pc for pc, target in startup_calls if target == symbols["_boot_log_tick"]]
    if not calls:
        raise ValueError("SourceStorage does not call the linked BootLog implementation")
    return {"boot_log_tick": hex(symbols["_boot_log_tick"]),
            "storage_call": hex(calls[0])}


def main():
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "kits/XnuPrelink"))
    from fileset_match import Image, scan
    kernel = Path(sys.argv[1])
    result = check_linkage(Image(kernel.read_bytes()), scan)
    print(f"PASS: linked BootLog {result['boot_log_tick']} called at {result['storage_call']}")


if __name__ == "__main__":
    main()
