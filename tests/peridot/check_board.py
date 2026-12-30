#!/usr/bin/env python3
"""Check the resolved D17AP board and decode the actual ADT. No device access."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
from unixnu.devicetree import generate
from unixnu.bootimg import sync_initrd


def decode(blob):
    """Read the packed ADT back so we check what the kernel would see."""
    def parse(pos):
        nprops, children = struct.unpack_from("<II", blob, pos)
        pos += 8
        props = {}
        for _ in range(nprops):
            key, size = struct.unpack_from("<32sI", blob, pos)
            pos += 36
            props[key.rstrip(b"\0").decode()] = blob[pos:pos+size]
            pos += (size + 3) & ~3
        for _ in range(children):
            child, pos = parse(pos)
            props[child["name"].rstrip(b"\0").decode()] = child
        return props, pos
    tree, end = parse(0)
    if end != len(blob):
        raise ValueError("ADT length mismatch")
    return tree


def check(ok, message):
    if not ok:
        raise ValueError(message)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("status", type=Path, help="unixnu status --json output")
    parser.add_argument("--ipsw-cache", type=Path)
    opts = parser.parse_args()
    state = json.loads(opts.status.read_text())
    board = state["board"]
    ipsw, payload = board["ipsw"], board["payload"]
    pin = board["kernel"]["prelink"]["kernelcache_sha256"]
    check(state["configured"] and board["arch"]["name"] == "arm64e", "need arm64e defconfig")
    donors = {
        "d17ap": ("iPhone14,5", "24A446", 0x8110, b"D17AP", "scripts/legacy-display-d17ap-24A446.json"),
        "v57ap": ("iPhone18,3", "24A446", 0x8150, b"V57AP", "scripts/legacy-display-24A446-v57ap.json"),
    }
    dc = ipsw.get("device_class")
    check(dc in donors, f"unexpected IPSW device_class: {dc}")
    exp_product, exp_build, exp_chip_id, exp_compat, disp_abi_rel = donors[dc]
    check((ipsw["product"], ipsw["build"], ipsw["device_class"]) ==
          (exp_product, exp_build, dc), "unexpected IPSW")
    abi = json.loads((ROOT / disp_abi_rel).read_text())
    check(abi["kernelcache_sha256"] == pin, "display and kernel pins differ")
    if opts.ipsw_cache:
        pins = {**ipsw["sha256"], "kernelcache.decompressed": pin}
        for name, digest in pins.items():
            check(hashlib.sha256((opts.ipsw_cache / name).read_bytes()).hexdigest() == digest, name)
        print("PASS: IPSW component hashes", len(pins))
    with tempfile.TemporaryDirectory() as tmp:
        dtb = Path(tmp) / "hardware.dtb"
        dts_include = ROOT.parent / "UniXNU-sm8635-common" / "dts"
        dtc_cmd = ["dtc", "-I", "dts", "-O", "dtb", "-i", ROOT / "dts"]
        if dts_include.is_dir():
            dtc_cmd += ["-i", dts_include]
        dtc_cmd += ["-o", dtb, ROOT / "dts/peridot.dts"]
        subprocess.run(dtc_cmd, check=True)
        # Throwaway test seed. No identity or ADT is saved.
        tree = decode(generate(dtb, board, unique_chip_id="1"))
        chosen = tree["chosen"]
        check(chosen.get('kernel-ctrr-to-be-enabled') == bytes(4), 'SM8635 CTRR status')
        check(tree["compatible"].split(b"\0")[0] == exp_compat, f"missing {exp_compat.decode()} identity")
        check(int.from_bytes(chosen["chip-id"], "little") == ipsw["chip_id"] == exp_chip_id, "chip-id")
        root = bool(payload.get("root_policies"))
        check(("root-matching" in chosen) == root, "root selection mismatch")
        check(("native-source-storage=1" in payload["kernel_args"]) == root, "root storage argument mismatch")
        check(("native-ufs-root=1" in payload["kernel_args"]) == root, "root UFS argument mismatch")
        check(("sheng-pmgr=2" in payload["kernel_args"]) == root, "root PMGR argument mismatch")
        for i in range(8):
            cpu = tree["cpus"][f"cpu{i}"]
            check(int.from_bytes(cpu["reg"], "little") == i << 8, f"MPIDR {i}")
            check(int.from_bytes(cpu["cluster-type"], "little") == ord("EEEPPPPP"[i]), f"cluster {i}")
        check(tree["arm-io"]["ufshc"]["compatible"].startswith(b"qcom,sm8635-ufshc\0"), "UFS")
        controller = tree['arm-io']['intc']
        check(controller['AAPL,phandle'] == controller['phandle'] == tree['arm-io']['ufshc']['interrupt-parent'],
              'IOKit cannot resolve the UFS interrupt parent')
        print(f"PASS: {exp_compat.decode()}, arm64e, eight CPU affinities, E/P, Cliffs UFS")
        image = board["bootimg"]["image"]
        check(image["pagesize"] == 4096 and board["bootimg"]["sync_initrd"], "boot layout")
        size = payload["size_mib"] << 20
        blob = sync_initrd(dtb.read_bytes(), image, size, Path(tmp))
        def get_names():
            return subprocess.check_output(["fdtget", "-p", Path(tmp) / "initrd.dtb", "/chosen"],
                                           text=True).splitlines()
        check("linux,initrd-end" in get_names(), "missing initrd")
        sync_initrd(blob, image, 0, Path(tmp))
        check(not any(p.startswith("linux,initrd-") for p in get_names()), "stale initrd")
        print("PASS: initrd round trip and empty firmware image")


if __name__ == "__main__":
    main()
