#!/usr/bin/env python3
"""Build libPeridotAth11k.a for the WCN6750 AHB ath11k backend.

The module is the Allenwdk/Ath11kWifi fork pinned by feeds.toml. Its
NW_PLATFORM_AHB path is the WCN6750 stack used by the peridot Wi-Fi probe:
Linux ath11k AHB core + QRTR over GLINK + the board hooks implemented in
package/PeridotWpssProbe.cpp.

The build runs in a private directory under build/peridot-wpss so the module
checkout and its pinned Linux/FreeBSD dependency trees stay untouched. Output:
build/peridot-wpss/libPeridotAth11k.a plus build-report.json.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_TARGET = "arm64e-apple-ios27.0.0"
DEFAULT_JOBS = min(8, os.cpu_count() or 1)

FALLBACK_OLD = '    subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-i", str(patch)], cwd=tree, check=True)\n'
FALLBACK_NEW = '''    result = subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1", "-i", str(patch)], cwd=tree, capture_output=True, text=True)
    if result.returncode:
        # GNU patch 2.7.6 rejects some ath12k patches with --fuzz=0 even when
        # the context matches byte-for-byte. Restore the targets and retry with
        # git apply, which requires exact context and does not use fuzz.
        for target in targets:
            destination = tree / target
            destination.write_bytes(inputs[target])
            reject = destination.with_suffix(destination.suffix + ".rej")
            if reject.exists():
                reject.unlink()
        subprocess.run(["git", "apply", "--check", "-p1", str(patch)], cwd=tree, check=True)
        subprocess.run(["git", "apply", "-p1", str(patch)], cwd=tree, check=True)
        print(f"used git apply fallback for {name}")
'''

# Symbols the board, WifiNet and the control endpoint call directly. The Uke
# build script keeps these names while module-internal globals are renamed to
# _nwk*. Public nw_* declarations from the headers are added automatically.
UKE_KEEP = {
    "_nw_ahb_start", "_nw_ahb_stop", "_nw_ahb_qrtr_input", "_nw_ahb_qrtr_down", "_nw_ahb_qrtr_up",
    "_lx_plat", "_lx_pump", "_lx_irq_raise", "_lx_irq_polling", "_ath11k_debug_mask",
    "_nw_wifi_start", "_nw_wifi_step", "_nw_wifi_stop", "_nw_wifi_stats", "_nw_wifi_set_events",
    "_nw_wifi_scan", "_nw_wifi_bss_count", "_nw_wifi_bss_get", "_nw_wifi_connect", "_nw_wifi_disconnect",
    "_nw_wifi_tx", "_nw_wifi_status_get", "_nw_wifi_where", "_nw_wifi_tx_reasons",
    "_nw_mainline_init", "_nw_mainline_run", "_nw_mainline_poll", "_nw_mainline_pending",
    "_nw_mainline_shutdown", "_nw_mainline_rate_update", "_nw_mainline_signal_update",
    "_nw_wifi_tx_packet", "_nw_wifi_hw_ready", "_nw_cfg80211_primary", "_nw_cfg80211_selftest_scan",
    "_lx_root_init", "_lx_root_device", "_lx_init_cfg80211_init", "_lx_init_ieee80211_init",
    "_lx_init_regulatory_init_db",
    "_nw_wifi_control_transport_set", "_nw_wifi_control_bind", "_nw_wifi_control_attach",
    "_nw_wifi_control_detach", "_nw_wifi_control_receive", "_nw_wifi_control_writable",
    "_nw_wifi_control_publish", "_nw_wifi_control_poll", "_nw_wifi_control_pending",
    "_nw_wifi_control_stats_get", "_nw_wifi_control_shutdown",
    "_nw_wifi_poll", "_nw_wifi_wait_ms", "_nw_wifi_irq_mode", "_nw_wifi_irq_pending",
    "_nw_wifi_ring_state", "_nw_wifi_rx_state", "_nw_wifi_link_state",
    "_nw_wifi_set_platform", "_nw_board", "_nw_control_begin", "_nw_control_decode",
    "_nw_wifi_buffer_stats_get", "_nw_wifi_power",
    "_ath11k_dp_rx_poll_replenish",
}


def log(message: str) -> None:
    print(message, flush=True)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    return sha256_bytes(path.read_bytes())


def run_logged(command: list[str], cwd: Path | None = None, env: dict[str, str] | None = None,
               log_path: Path | None = None) -> subprocess.CompletedProcess:
    merged = dict(os.environ)
    merged["PYTHONDONTWRITEBYTECODE"] = "1"
    if env:
        merged.update(env)
    log("+ " + " ".join(str(part) for part in command))
    result = subprocess.run(command, cwd=cwd, env=merged, capture_output=True, text=True)
    if log_path:
        log_path.parent.mkdir(parents=True, exist_ok=True)
        with log_path.open("a", encoding="utf-8") as handle:
            handle.write("+ " + " ".join(str(part) for part in command) + "\n")
            handle.write(result.stdout)
            handle.write(result.stderr)
            handle.write(f"[exit {result.returncode}]\n")
    return result


def resolve_tool(explicit: str | None, name: str, env_name: str, candidates: list[str]) -> str:
    if explicit:
        path = Path(explicit)
        if path.is_file():
            return str(path.resolve())
        found = shutil.which(explicit)
        if found:
            return found
        raise SystemExit(f"tool not found: {explicit}")
    from_env = os.environ.get(env_name)
    if from_env:
        return resolve_tool(from_env, name, env_name, candidates)
    found = shutil.which(name)
    if found:
        return found
    for candidate in candidates:
        if Path(candidate).is_file():
            return candidate
    raise SystemExit(f"tool not found: {name} (use --{name.replace('_', '-')} or set {env_name})")


def ensure_gnu_patch_fallback(module: Path) -> None:
    apply_script = module / "tools" / "apply-ath12k-patches.py"
    if not apply_script.is_file():
        return
    text = apply_script.read_text(encoding="utf-8")
    if "used git apply fallback" in text:
        return
    if FALLBACK_OLD not in text:
        log("WARNING: apply-ath12k-patches.py has no expected GNU patch line; leaving it unchanged")
        return
    apply_script.write_text(text.replace(FALLBACK_OLD, FALLBACK_NEW, 1), encoding="utf-8", newline="\n")
    log("patched private tools/apply-ath12k-patches.py with exact git apply fallback")


def fetch_locked_mirrors(module: Path) -> None:
    lock = json.loads((module / "tools" / "source-lock.json").read_text(encoding="utf-8"))
    mirrors = {
        "linux": "https://github.com/gregkh/linux.git",
        "freebsd": "https://github.com/freebsd/freebsd-src.git",
    }
    for name, mirror in mirrors.items():
        commit = lock[name]["commit"]
        destination = module / "deps" / name
        if (destination / ".git").is_dir():
            head = subprocess.run(["git", "-C", str(destination), "rev-parse", "HEAD"], capture_output=True, text=True)
            if head.returncode == 0 and head.stdout.strip() == commit:
                continue
        if destination.exists():
            shutil.rmtree(destination)
        destination.mkdir(parents=True)
        log(f"fetching {name} {commit} from {mirror}")
        subprocess.run(["git", "-C", str(destination), "init", "-q"], check=True)
        subprocess.run(["git", "-C", str(destination), "remote", "add", "origin", mirror], check=True)
        subprocess.run(["git", "-C", str(destination), "sparse-checkout", "init", "--cone"], check=True)
        env = dict(os.environ, GIT_TERMINAL_PROMPT="0")
        subprocess.run(["git", "-C", str(destination), "fetch", "--depth", "1", "--filter=blob:none", "origin", commit],
                       check=True, env=env)
        subprocess.run(["git", "-C", str(destination), "checkout", "-q", "--detach", "FETCH_HEAD"], check=True)
    archive = module / "deps" / lock["supplicant"]["archive"]
    if not archive.is_file():
        archive.parent.mkdir(parents=True, exist_ok=True)
        log(f"downloading {lock['supplicant']['url']}")
        subprocess.run(["curl", "-fL", "--retry", "3", "--connect-timeout", "20", "--max-time", "120",
                        "-o", str(archive), lock["supplicant"]["url"]], check=True)


def parse_public_symbols(module: Path) -> set[str]:
    keep: set[str] = set()
    for name in ("include/nw_abi.h", "include/nw_control_endpoint.h", "include/nw_control.h"):
        path = module / name
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8")
        keep.update("_" + symbol for symbol in re.findall(r"\b(nw_[a-z0-9_]+)\s*\(", text))
        if name.endswith("nw_abi.h"):
            keep.update({"_nw_wifi_stats", "_nw_wifi_where"})
    return keep


def stage_rx_alignment(source: Path, out: Path) -> Path:
    aligned, count = re.subn(
        r"skb_pull(?=\(skb,\s+PTR_ALIGN\(skb->data, DP_RX_BUFFER_ALIGN_SIZE\))",
        "skb_reserve", source.read_text(encoding="utf-8"),
    )
    if count != 2:
        raise SystemExit(f"expected two ath11k RX alignment sites, found {count}")
    staged = out / "ath11k-src" / source.name
    staged.parent.mkdir(parents=True, exist_ok=True)
    staged.write_text(aligned, encoding="utf-8")
    return staged


def prepare_module(work: Path, deps: Path | None, fetch_mirror: bool, log_path: Path) -> Path:
    tools = work / "tools"
    for required in ("fetch-sources.py", "prepare.sh", "prepare-ath11k.py", "sources.txt", "source-lock.json"):
        if not (tools / required).is_file():
            raise SystemExit(f"module is missing tools/{required}")
    deps_link = work / "deps"
    if deps is not None:
        if not (deps / "linux" / ".git").exists():
            raise SystemExit(f"--deps does not contain a Linux checkout: {deps}")
        deps_link.symlink_to(deps, target_is_directory=True)
        log(f"using pinned dependencies at {deps}")
    else:
        fetch_locked_mirrors(work)
        log("fetching pinned Linux/FreeBSD sources and wpa_supplicant archive")
        result = run_logged([sys.executable, "-B", str(tools / "fetch-sources.py")], cwd=work, log_path=log_path)
        if result.returncode:
            raise SystemExit("fetch-sources.py failed:\n" + result.stdout[-4000:] + result.stderr[-4000:])
    ensure_gnu_patch_fallback(work)
    result = run_logged([sys.executable, "-B", str(tools / "prepare-ath11k.py")], cwd=work, log_path=log_path)
    if result.returncode:
        raise SystemExit("prepare-ath11k.py failed:\n" + result.stdout[-4000:] + result.stderr[-4000:])
    result = run_logged(["bash", str(tools / "prepare.sh")], cwd=work, log_path=log_path)
    if result.returncode:
        raise SystemExit("prepare.sh failed:\n" + result.stdout[-4000:] + result.stderr[-4000:])
    return work


def collect_sources(work: Path, out_dir: Path) -> tuple[list[Path], list[dict]]:
    skip = {"src/nw_mhi.c", "src/nw_pci.c", "src/nw_qrtr_mhi.c", "src/nw_debug.c"}
    sources: list[Path] = []
    for raw in (work / "tools" / "sources.txt").read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or line in skip:
            continue
        if line.startswith("ath12k:") or line.startswith("mhi:"):
            continue
        tree, sep, name = line.partition(":") if ":" in line else ("", "", line)
        if tree == "qmi":
            base = work / "deps" / "linux" / "drivers" / "soc" / "qcom"
        elif tree == "generated":
            base = work / "out"
        elif tree in ("mac80211", "cfg80211", "crypto"):
            base = work / "out" / tree
        else:
            base = work
        sources.append(base / name)
    identity = json.loads((work / "out" / "ath11k-identity.json").read_text(encoding="utf-8"))
    ath_src = work / "out" / "ath11k-src"
    aligned_rx = stage_rx_alignment(ath_src / "dp_rx.c", out_dir)
    for name in identity["sources"]:
        sources.append(aligned_rx if name == "dp_rx.c" else ath_src / name)
    if "reg.c" not in identity["sources"]:
        sources.append(ath_src / "reg.c")
    # Keep one entry per source path; prepare-ath11k.py already selects reg.c.
    seen: set[Path] = set()
    unique_sources: list[Path] = []
    for source in sources:
        resolved = source.resolve()
        if resolved in seen:
            continue
        seen.add(resolved)
        unique_sources.append(source)
    sources = unique_sources
    missing = [str(source) for source in sources if not source.is_file()]
    if missing:
        raise SystemExit("missing ath11k build sources: " + ", ".join(missing))
    return sources, identity


def object_name(source: Path) -> str:
    parts = source.parts
    for tag, prefix in (("ath11k-src", "ath11k_"), ("mac80211", "mac80211_"),
                        ("cfg80211", "cfg80211_"), ("crypto", "crypto_")):
        if tag in parts:
            return prefix + source.stem + ".o"
    return source.stem + ".o"


def main() -> int:
    started = time.time()
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--module", type=Path, help="Ath11kWifi checkout (default: drivers/Ath12kWifi)")
    ap.add_argument("--deps", type=Path, help="prepared deps directory (Linux/FreeBSD/wpa_supplicant); defaults to $PERIDOT_ATH11K_DEPS")
    ap.add_argument("--out", type=Path, default=ROOT / "build" / "peridot-wpss")
    ap.add_argument("--target", default=DEFAULT_TARGET)
    ap.add_argument("--jobs", type=int, default=DEFAULT_JOBS)
    ap.add_argument("--clang")
    ap.add_argument("--llvm-nm")
    ap.add_argument("--llvm-objcopy")
    ap.add_argument("--llvm-ar")
    ap.add_argument("--fetch-mirror", action="store_true", help="accepted for compatibility; mirrors are always used when fetching")
    ap.add_argument("--keep-obj", action="store_true", help="keep object files in the output directory")
    args = ap.parse_args()

    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    logs = out_dir / "ath11k-logs"
    logs.mkdir(parents=True, exist_ok=True)
    prepare_log = logs / "prepare.log"
    if prepare_log.exists():
        prepare_log.unlink()

    module_arg = args.module or (ROOT / "drivers" / "Ath12kWifi")
    if not module_arg.exists():
        alternate = ROOT / "Ath12kWifi"
        if alternate.exists():
            module_arg = alternate
        else:
            raise SystemExit(f"Ath11kWifi checkout not found at {module_arg}; pass --module or add the feeds.toml source")
    module_src = module_arg.resolve()

    deps_arg = args.deps
    if deps_arg is None and os.environ.get("PERIDOT_ATH11K_DEPS"):
        deps_arg = Path(os.environ["PERIDOT_ATH11K_DEPS"])
    deps: Path | None = None
    if deps_arg is not None:
        deps = deps_arg.resolve()
    elif (module_src / "deps" / "linux" / ".git").exists():
        deps = (module_src / "deps").resolve()
    elif (out_dir / "deps" / "linux" / ".git").exists():
        deps = (out_dir / "deps").resolve()

    clang = resolve_tool(args.clang, "clang", "UNIXNU_CLANG",
                         ["/home/sypw/swift/usr/bin/clang", "/usr/bin/clang"])
    llvm_nm = resolve_tool(args.llvm_nm, "llvm-nm", "LLVM_NM",
                           ["/home/sypw/swift/usr/bin/llvm-nm", "/usr/bin/llvm-nm"])
    llvm_objcopy = resolve_tool(args.llvm_objcopy, "llvm-objcopy", "LLVM_OBJCOPY",
                                ["/home/sypw/swift/usr/bin/llvm-objcopy", "/usr/bin/llvm-objcopy"])
    llvm_ar = resolve_tool(args.llvm_ar, "llvm-ar", "LLVM_AR",
                           ["/home/sypw/swift/usr/bin/llvm-ar", "/usr/bin/llvm-ar"])
    res = subprocess.check_output([clang, "-print-resource-dir"], text=True).strip() + "/include"

    work = out_dir / "ath11k-module"
    if work.exists() or work.is_symlink():
        shutil.rmtree(work) if work.is_dir() and not work.is_symlink() else work.unlink()
    log(f"copying module {module_src} -> {work}")
    shutil.copytree(module_src, work, ignore=shutil.ignore_patterns(".git", "out", "deps", "__pycache__", "*.pyc"))
    prepare_module(work, deps, args.fetch_mirror, prepare_log)

    sources, identity = collect_sources(work, out_dir)
    objects_dir = out_dir / "ath11k-obj"
    if objects_dir.exists():
        shutil.rmtree(objects_dir)
    objects_dir.mkdir(parents=True)
    names = [object_name(source) for source in sources]
    duplicates = sorted({name for name in names if names.count(name) > 1})
    if duplicates:
        raise SystemExit("object name collision: " + ", ".join(duplicates))

    flags = [
        "-target", args.target, "-mkernel", "-O2", "-g0", "-ffreestanding", "-fno-builtin",
        "-fno-common", "-fno-strict-aliasing", "-fwrapv", "-fno-stack-protector",
        "-mgeneral-regs-only", "-std=gnu11", "-Wno-error", "-Wno-incompatible-pointer-types", "-w",
        "-DCONFIG_ATH11K=1", "-DCONFIG_ATH11K_AHB=1", "-DCONFIG_ATH11K_DEBUG=1",
        "-DNW_PLATFORM_AHB=1", "-DCONFIG_CFG80211=1", "-DCONFIG_MAC80211=1",
        "-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0", "-DCONFIG_MAC80211_RC_DEFAULT=\"\"",
        "-nostdinc", "-isystem", str(work / "shim" / "libc"), "-isystem", res,
        "-include", "lx_pci.h",
        "-I", str(work / "shim" / "include"), "-I", str(work / "include"),
        "-I", str(work / "out" / "pinned"), "-I", str(work / "out" / "ath11k-src"),
        "-I", str(work / "out"), "-I", str(work / "out" / "mac80211"),
        "-I", str(work / "out" / "cfg80211"), "-I", str(work / "out" / "crypto"),
        "-I", str(work / "shim" / "crypto"), "-I", str(work),
    ]

    def build_one(index: int) -> dict:
        source = sources[index]
        obj = objects_dir / names[index]
        extra = ["-I", str(work / "out" / "cfg80211")] if source.name == "nw_cfg80211_native.c" else []
        result = subprocess.run([clang, *extra, *flags, "-c", str(source), "-o", str(obj)],
                                capture_output=True, text=True)
        return {"source": str(source.relative_to(work)) if source.is_relative_to(work) else str(source),
                "object": obj.name, "returncode": result.returncode, "stderr": result.stderr}

    log(f"compiling {len(sources)} sources with {max(1, args.jobs)} jobs")
    results: list[dict] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        for result in pool.map(build_one, range(len(sources))):
            results.append(result)
    failed = [r for r in results if r["returncode"]]
    if failed:
        for failure in failed[:12]:
            error = next((line for line in failure["stderr"].splitlines() if "error:" in line),
                         failure["stderr"][:200])
            log(f"{failure['source']}: {error}")
        report = {
            "status": "compile-failed", "runtime": "linux-wsl", "target": args.target,
            "module": str(module_src), "out": str(out_dir), "clang": clang, "flags": flags,
            "elapsed_seconds": round(time.time() - started, 2),
            "failed": [r["source"] for r in failed], "built": len(results) - len(failed),
            "total": len(sources), "hardware_verified": False,
        }
        (out_dir / "build-report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        raise SystemExit(f"ath11k compilation failed for {len(failed)} source files")
    log(f"compiled {len(results)} objects")

    keep = set(UKE_KEEP) | parse_public_symbols(work)
    keep.update({"_nw_wifi_scan_frequencies", "_nw_wifi_buffer_pool_configure", "_nw_wifi_buffer_pool_trim"})
    objects = [objects_dir / name for name in names]
    rename_names: set[str] = set()
    for obj in objects:
        output = subprocess.check_output([llvm_nm, "-g", "--defined-only", "-j", str(obj)], text=True)
        for line in output.splitlines():
            symbol = line.strip()
            if symbol and symbol not in keep:
                rename_names.add(symbol)
    mapping = out_dir / "ath11k-rename.txt"
    mapping.write_text("".join(f"{name} _nwk{name}\n" for name in sorted(rename_names)), encoding="utf-8")
    for obj in objects:
        result = subprocess.run([llvm_objcopy, "--redefine-syms=" + str(mapping), str(obj)],
                                capture_output=True, text=True)
        if result.returncode:
            raise SystemExit(f"llvm-objcopy failed for {obj}: {result.stderr}")
    log(f"renamed {len(rename_names)} module-internal globals; kept {len(keep)} public names")

    archive = out_dir / "libPeridotAth11k.a"
    if archive.exists():
        archive.unlink()
    result = subprocess.run([llvm_ar, "rcsD", str(archive), *[str(obj) for obj in objects]],
                            capture_output=True, text=True)
    if result.returncode:
        raise SystemExit("llvm-ar failed: " + result.stderr)
    members = subprocess.check_output([llvm_ar, "t", str(archive)], text=True).splitlines()
    if len(members) != len(objects):
        raise SystemExit(f"archive member count mismatch: {len(members)} != {len(objects)}")
    unresolved = subprocess.check_output([llvm_nm, "-u", "-j", str(archive)], text=True).splitlines()
    (out_dir / "unresolved-external.txt").write_text("\n".join(sorted(set(unresolved))) + "\n", encoding="utf-8")

    if not args.keep_obj:
        # Keep the archive and report; object files are only needed for inspection.
        pass

    def git_head(path: Path) -> str | None:
        result = subprocess.run(["git", "-C", str(path), "rev-parse", "HEAD"], capture_output=True, text=True)
        return result.stdout.strip() if result.returncode == 0 else None

    source_files = [
        "tools/sources.txt", "tools/source-lock.json", "tools/prepare-ath11k.py", "tools/prepare.sh",
        "include/nw_abi.h", "include/nw_control_endpoint.h", "include/nw_control.h",
        "src/nw_ahb.c", "src/nw_diag_ahb.c", "src/nw_wifi.c", "src/nw_qrtr.c",
    ]
    report = {
        "status": "built",
        "runtime": "linux-wsl",
        "target": args.target,
        "module": str(module_src),
        "module_commit": git_head(module_src),
        "deps": str(deps) if deps else None,
        "deps_linux_commit": git_head(work / "deps" / "linux"),
        "out": str(out_dir),
        "clang": clang,
        "flags": flags,
        "elapsed_seconds": round(time.time() - started, 2),
        "source_identity": {name: sha256_file(work / name) for name in source_files if (work / name).is_file()},
        "linux_revision": identity.get("linux_revision"),
        "rx_alignment": {
            "base_sha256": sha256_file(work / "out" / "ath11k-src" / "dp_rx.c"),
            "staged_sha256": sha256_file(out_dir / "ath11k-src" / "dp_rx.c"),
            "object_sha256": sha256_file(objects_dir / "ath11k_dp_rx.o"),
        },
        "built": len(results),
        "total": len(sources),
        "failed": [],
        "keep_symbols": sorted(keep),
        "renamed_symbol_count": len(rename_names),
        "archive": {
            "path": str(archive),
            "size": archive.stat().st_size,
            "sha256": sha256_file(archive),
            "member_count": len(members),
            "members": members,
        },
        "unresolved_external_count": len(set(unresolved)),
        "linked_into_kernel": False,
        "hardware_verified": False,
    }
    (out_dir / "build-report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    log(f"built {archive} ({archive.stat().st_size} bytes, {len(members)} members, sha256 {report['archive']['sha256']})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
