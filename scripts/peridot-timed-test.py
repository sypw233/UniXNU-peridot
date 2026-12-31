"""One timed peridot UFS-root/RAM-Data probe from Android or bootloader fastboot."""
import argparse
import hashlib
import json
import pathlib
import re
import struct
import subprocess
import sys
import tempfile
import time
import tomllib

import peridot_fastboot
from peridot_evidence import finish_evidence, persistent_report
from peridot_recovery import recovery_timing

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--serial", required=True)
parser.add_argument("--usb-session", action="store_true", help=argparse.SUPPRESS)
parser.add_argument("--boot", required=True, metavar="SHA256")
parser.add_argument(
    "--artifact-dir",
    type=pathlib.Path,
    default=pathlib.Path("out/artifacts/driver-fileset/unmappedPanic-3s-timer-trust-ufs-root-data"),
    help="Directory containing the image and its matching entry.json",
)
parser.add_argument(
    "--source-kernel",
    type=pathlib.Path,
    help="Matching pre-probe fileset kernel, for replaying an archived image",
)
parser.add_argument(
    "--archive-only",
    action="store_true",
    help="Verify and preserve the local boot inputs without contacting the device",
)
parser.add_argument(
    "--camera",
    type=pathlib.Path,
    help="Local calibrated camera capture script accepting an output directory",
)
parser.add_argument(
    "--leave-fastboot",
    action="store_true",
    help="After evidence collection, leave the device in bootloader fastboot",
)
parser.add_argument(
    "--persistent-report",
    action=argparse.BooleanOptionalAction,
    default=True,
    help="After recovery or direct autoreset return, pull and summarize the persistent BootLog evidence",
)
parser.add_argument(
    "--host-deadline-seconds",
    type=int,
    default=None,
    help="Override the host wait deadline for a short diagnostic boot",
)
args = parser.parse_args()
serial = args.serial
if not re.fullmatch("[a-zA-Z0-9_-]+", serial) or (
    args.camera and not args.camera.is_file()
):
    parser.error("Invalid serial or camera path")


_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)


def adb_listed():
    try:
        adb_devices = subprocess.run(
            ["adb", "devices"],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=5,
            check=False,
            creationflags=_NO_WINDOW,
        ).stdout
    except (OSError, subprocess.SubprocessError):
        adb_devices = ""
    return any(
        line.split()[:2] == [serial, "device"]
        for line in adb_devices.splitlines()
    )


def wait_for_fastboot_enumeration():
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        if peridot_fastboot.enumerated_devices():
            return
        time.sleep(0.5)
    raise RuntimeError("No 18d1:d00d USB enumeration")


def adb(*args):
    return subprocess.check_output(
        ["adb", "-s", serial, *args],
        timeout=25,
        text=True,
        stderr=subprocess.DEVNULL,
        creationflags=_NO_WINDOW,
    ).strip()


def pull_bootlog(destination, pull_log, *, attempts=1):
    script = pathlib.Path(__file__).with_name("pull-peridot-log.py")
    command = [
        sys.executable,
        str(script),
        "--serial",
        serial,
        "--out",
        str(destination),
    ]
    last_output = ""
    for attempt in range(attempts):
        try:
            pull = subprocess.run(
                command,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                check=False,
                timeout=180,
                creationflags=_NO_WINDOW,
            )
            last_output = pull.stdout
            pull_log.write_text(last_output, encoding="utf-8")
            print(last_output.strip())
            if pull.returncode == 0:
                return
            error = RuntimeError(f"persistent log pull failed ({pull.returncode})")
        except subprocess.TimeoutExpired as exc:
            last_output = (exc.output or "") if isinstance(exc.output, str) else ""
            pull_log.write_text(last_output + "persistent log pull timed out\n", encoding="utf-8")
            error = RuntimeError("persistent log pull timed out")
        if attempt + 1 < attempts:
            time.sleep(2)
            continue
        raise error


def archive_input(path, data):
    """Keep an independent copy of verified bytes before starting a test."""
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        with path.open("rb") as saved:
            if hashlib.file_digest(saved, "sha256").digest() != hashlib.sha256(data).digest():
                raise ValueError(f"Archived boot input has different bytes: {path}")
        return

    stage = tempfile.NamedTemporaryFile(dir=path.parent, delete=False)
    temporary = pathlib.Path(stage.name)
    try:
        with stage:
            stage.write(data)
        temporary.replace(path)
    finally:
        temporary.unlink(missing_ok=True)


def collect_persistent_report(folder):
    """Keep the raw capture and only attribute fresh BootLog to this test."""
    if not j.get("persistent_diagnostics"):
        return {"status": "disabled", "reason": "Image has no persistent diagnostics"}
    persistent = folder / "persistent"
    pull_bootlog(persistent, folder / "persistent-pull.log")
    return persistent_report(folder)


p = args.artifact_dir
entry_bytes = (p / "entry.json").read_bytes()
j = json.loads(entry_bytes)
recovery = recovery_timing(j)
watchdog_idle = recovery["idle"]
watchdog_max = recovery["maximum"]
watchdog_grace = recovery["grace"]
autoreset = recovery["autoreset"]
adaptive = recovery["adaptive"]
host_deadline_seconds = recovery["host_deadline_seconds"]
if args.host_deadline_seconds is not None:
    host_deadline_seconds = args.host_deadline_seconds
img = p / "peridot-xnu-entry-ram-only.img"
image = img.read_bytes()
diag_full = j.get("sheng_diag_full")
log_sync = j.get("sheng_log_sync")
diag_export = j.get("sheng_diag_export_seconds")
trace_sysctl = j.get("trace_sysctl", False)
legacy_display_scale = j.get("legacy_display_scale")
if not isinstance(diag_full, bool) or not isinstance(log_sync, bool):
    raise ValueError("Missing diagnostic mode or log sync metadata")
if not isinstance(diag_export, int) or not 1 <= diag_export <= 900:
    raise ValueError("Invalid persistent diagnostic export time")
if not isinstance(trace_sysctl, bool):
    raise ValueError("Invalid sysctl tracing mode")
if legacy_display_scale is not None and (
    not isinstance(legacy_display_scale, int)
    or isinstance(legacy_display_scale, bool)
    or legacy_display_scale not in (1, 2, 3)
):
    raise ValueError("Invalid legacy display scale")
diag_mode = "full-vfs" if diag_full else "ring-only"
trace_roles = j.get("trace_roles")
if not (
    isinstance(trace_roles, list)
    and len(trace_roles) == 5
    and trace_roles[:3] == ["launchd", "backboardd", "SpringBoard"]
    and all(isinstance(role, str) for role in trace_roles)
):
    raise ValueError("Invalid focused process roles")
actual_kernel_args = j["kernel_args"].split()
expected_kernel_args = []
for opt in ("-v", "serial=3"):
    if opt in actual_kernel_args:
        expected_kernel_args.append(opt)
expected_kernel_args += [
    "use_contiguous_hint=0", "debug=0x14e", "kt_fixed_zones=120",
]
if legacy_display_scale is None:
    scales = [a for a in actual_kernel_args if a.startswith("offline-legacy-unit-scale=")]
    if len(scales) != 1 or scales[0] not in ("offline-legacy-unit-scale=2", "offline-legacy-unit-scale=3"):
        raise ValueError("Invalid or missing legacy display unit scale")
    expected_kernel_args += [
        "offline-legacy-register=1", "offline-legacy-gop=1",
        scales[0], "offline-legacy-pm=1",
        "offline-legacy-validate=1", "offline-legacy-transfer=1",
    ]
    if "offline-legacy-retire=1" in actual_kernel_args:
        expected_kernel_args.append("offline-legacy-retire=1")
    expected_kernel_args.append("offline-legacy-cpu-present=1")
    for opt in ("vsync=5", "vsync=10", "vsync=15", "vsync=30", "vsync=60", "vsync=120"):
        if opt in actual_kernel_args:
            expected_kernel_args.append(opt)
for opt in ("offline-hid-home=1", "offline-hid-input=1", "peridot-touch=4", "touch-hid=1"):
    if opt in actual_kernel_args:
        expected_kernel_args.append(opt)
if legacy_display_scale is None:
    expected_kernel_args.append("offline-legacy-phase=4")
if "offline-mobile-graphics-client=1" in actual_kernel_args:
    expected_kernel_args.append("offline-mobile-graphics-client=1")
expected_kernel_args += [
    "offline-mobile-graphics-load=1",
    "offline-apfs-load=1",
]
if "boot-progress=2" in actual_kernel_args:
    expected_kernel_args.append("boot-progress=2")
if diag_full:
    expected_kernel_args.append("sheng-diag-full=1")
if legacy_display_scale is None:
    expected_kernel_args.append("log-display=1")
expected_kernel_args.append("log-gpu=1")
if "log-input=1" in actual_kernel_args:
    expected_kernel_args.append("log-input=1")
for opt in ("smp=1", "smp-gic=1", "smp-mask=0x81", "smp-mask=0x05", "smp-mask=0xfd", "cpumask=0x81", "cpumask=0xfd", "cpumask=0x05", "armcpu-spi-ipi=1", "armcpu-self-ipi=1", "armcpu-edge=1", "fb-flush=0", "fb-flush=1", "fb-flush=2", "peridot-cpufreq=0", "peridot-cpufreq=1", "peridot-cpufreq=2"):
    if opt in actual_kernel_args:
        expected_kernel_args.append(opt)
addon_arg = "gpu-addon=1" if "gpu-addon=1" in actual_kernel_args else "sheng-gpu-addon=1"
expected_kernel_args += [
    "sheng-gpu-power=9", "sheng-gpu-owned-coherent=1", "sheng-gpu-metal=2",
    addon_arg, "sheng-gpu-dcvs=1",
]
for opt in ("fb-gpu=1", "fb-bgra=1", "sheng-fb-bgra=1", "sheng-backlight=1", "sheng-dpu-scanout=2", "dpu-scanout=2", "gpu-pool=1", "ca-triple-buffer=0", "ca-free-wakeup=0"):
    if opt in actual_kernel_args:
        expected_kernel_args.append(opt)
expected_kernel_args.append("-apfs_shared_datavolume")
if "owner-dataprotect=1" in actual_kernel_args:
    expected_kernel_args.append("owner-dataprotect=1")
expected_kernel_args.append("offline-key-events=1")
for opt in ("staged-apps=1", "aks=1", "aks-sls=3", "sheng-disable-watchdogd=1", "sheng-lite=1"):
    if opt in actual_kernel_args:
        expected_kernel_args.append(opt)
expected_kernel_args += [
    "native-source-storage=1", "native-ufs-root=1", "sheng-pmgr=2",
    "sheng-log=1",
]
if f"sheng-log-sync={int(log_sync)}" in actual_kernel_args:
    expected_kernel_args.append(f"sheng-log-sync={int(log_sync)}")
autoreset_arg = f"sheng-autoreset={autoreset} " if autoreset else ""
expected_kernel_args += autoreset_arg.split()
diag_tail = f"log-sys=1 sheng-diag-export={diag_export}"
expected_kernel_args += ["sheng-diag=1", *diag_tail.split()]
if diag_full and "sheng-diag-full=1" not in expected_kernel_args:
    expected_kernel_args.append("sheng-diag-full=1")
if trace_sysctl:
    expected_kernel_args.append("trace_sysctl=1")
if legacy_display_scale is not None:
    expected_kernel_args.append("log-display=1")
for opt in ("boot-ui-focus=backboardd", "boot-ui-focus2=SpringBoard"):
    if opt in actual_kernel_args:
        expected_kernel_args.append(opt)
if len(trace_roles) > 3 and trace_roles[3]:
    expected_kernel_args.append(f"boot-ui-focus3={trace_roles[3]}")
if len(trace_roles) > 4 and trace_roles[4]:
    expected_kernel_args.append(f"boot-ui-focus4={trace_roles[4]}")
if legacy_display_scale is not None:
    expected_kernel_args += [
        "offline-legacy-register=1", "offline-mobile-graphics-load=1",
        "offline-legacy-gop=1", "offline-legacy-pm=1",
        "offline-legacy-phase=4",
        f"offline-legacy-unit-scale={legacy_display_scale}",
        "offline-legacy-validate=1", "offline-legacy-transfer=1",
        "offline-legacy-retire=1", "offline-legacy-cpu-present=1",
        "vsync=120", "vsync-fixed=1",
    ]
if "smp=1" not in actual_kernel_args:
    expected_kernel_args.append("cpus=1")
if j["ufs_probe"] != 0:
    raise ValueError("Check failed for j['ufs_probe']")
actual_kernel_args = j["kernel_args"].split()
def insert_optional_kernel_arg(name, pattern, anchor):
    matches = [arg for arg in actual_kernel_args if arg.startswith(name + "=")]
    if len(matches) > 1 or any(re.fullmatch(pattern, arg) is None for arg in matches):
        raise ValueError(f"Invalid {name} kernel argument")
    if matches:
        if matches[0].encode() not in image:
            raise ValueError(f"{name} kernel argument is not present in the boot image")
        if matches[0] not in expected_kernel_args:
            expected_kernel_args.insert(expected_kernel_args.index(anchor) + 1, matches[0])


insert_optional_kernel_arg("sheng-gpu-zap", r"sheng-gpu-zap=[0-4]", "sheng-gpu-power=9")
insert_optional_kernel_arg("vm_compression_limit", r"vm_compression_limit=[0-9]{1,7}", "kt_fixed_zones=120")
insert_optional_kernel_arg("gpu-delay-ms", r"gpu-delay-ms=[0-9]{1,6}", "sheng-gpu-power=9")
insert_optional_kernel_arg("sheng-gpu-preempt", r"sheng-gpu-preempt=[0-2]", "sheng-gpu-metal=2")
insert_optional_kernel_arg("task_wakeups_monitor_rate", r"task_wakeups_monitor_rate=[0-9]{1,3}", "boot-ui-focus=backboardd")
insert_optional_kernel_arg("gpu-ttbr", r"gpu-ttbr=[12]", "gpu-pool=1")
insert_optional_kernel_arg("launchd_unsecure_cache", r"launchd_unsecure_cache=1", "boot-ui-focus=backboardd")
insert_optional_kernel_arg("log-power", r"log-power=1", "log-gpu=1")
insert_optional_kernel_arg("log", r"log=[01]", "sheng-log=1")
insert_optional_kernel_arg("boot-ui-trace", r"boot-ui-trace=1", "sheng-diag=1")
insert_optional_kernel_arg("ca-free-wakeup", r"ca-free-wakeup=0", "log-gpu=1")
insert_optional_kernel_arg("gop-latch-drop", r"gop-latch-drop=7", "dpu-scanout=2")
insert_optional_kernel_arg("peridot-usb", r"peridot-usb=[0-2]", "sheng-log=1")
insert_optional_kernel_arg("peridot-usb-always", r"peridot-usb-always=[01]", "sheng-log=1")
insert_optional_kernel_arg("peridot-thermal", r"peridot-thermal=[0-2]", "sheng-log=1")
insert_optional_kernel_arg("peridot-adsp", r"peridot-adsp=[0-3]", "sheng-log=1")
insert_optional_kernel_arg("peridot-battery", r"peridot-battery=[01]", "sheng-log=1")
insert_optional_kernel_arg("peridot-audio", r"peridot-audio=[0-3]", "sheng-log=1")
insert_optional_kernel_arg("peridot-wpss", r"peridot-wpss=[0-3]", "sheng-log=1")
insert_optional_kernel_arg("peridot-sensor-hid", r"peridot-sensor-hid=[01]", "sheng-log=1")
insert_optional_kernel_arg("peridot-fastrpc", r"peridot-fastrpc=[01]", "sheng-log=1")
insert_optional_kernel_arg("peridot-iris", r"peridot-iris=[0-2]", "sheng-log=1")
insert_optional_kernel_arg("peridot-bt", r"peridot-bt=[0-2]", "sheng-log=1")
insert_optional_kernel_arg("peridot-bt-baud", r"peridot-bt-baud=[0-9]{5,7}", "sheng-log=1")
insert_optional_kernel_arg(
    "peridot-panel-hz",
    r"peridot-panel-hz=(?:60|120)",
    "vsync=120" if "vsync=120" in expected_kernel_args else "vsync=60",
)
if sorted(actual_kernel_args) != sorted(expected_kernel_args) or len({a.split("=", 1)[0] for a in actual_kernel_args}) != len(actual_kernel_args):
    raise ValueError(
        f"Unexpected kernel arguments in entry.json: extra={sorted(set(actual_kernel_args)-set(expected_kernel_args))} missing={sorted(set(expected_kernel_args)-set(actual_kernel_args))}"
    )
timer_metadata_ok = (
    (j["secondary_timer_seconds"] == watchdog_idle and j["reset_delay_seconds"] is None)
    if adaptive else
    (j["secondary_timer_seconds"] in (None, 60) and j["reset_delay_seconds"] in (0, 60))
)
if not (
    j["mode"] == "fileset-probe"
    and timer_metadata_ok
    and j["flash_supported"] is False
    and j['image_bytes'] == len(image) and image[:8] == b'ANDROID!'
    and (j["image_sha256"] == args.boot == hashlib.sha256(image).hexdigest())
):
    raise ValueError("Unexpected probe mode, timer, flash flag or image SHA-256")
if not (
    j["data_ramdisk_sha256"] in {
        "20539044d8b972f8a1afd83a3a885d01a434a9860218cfb483e561d73660666a",
        "b12c4acea6bd6c8dc68c6ac637dee4e680e49b4418afd7e35dc4931dfbbf0e86",
        "f186c2e959012e59264bbf656623c27e5bc1733b408848a350bd61967ac92d8c",
        "fa92aad29946dbbe51aff19160b3455789cc75caabef3eb67e374857be1cdc9d",
        "a35d6876d6d94f83f841b79287c67455ff9d0534e0fc5e3c81f1520413b67f0a",
        "f043fd4cc51b3a196051d592222e1251fb95bbe0a6fe904910f3f1ff6151210d",
    }
    and j["data_volume_uuid"] == "CB57576B-CA86-4AE9-960C-88E4849B7B9A"
    and (j["data_persistent"] is False)
):
    raise ValueError("Check failed for j['data_ramdisk_sha256']")
expected_board = tomllib.loads(pathlib.Path("board.toml").read_text())
expected_profile = expected_board.get("board", {}).get("os_profile", "")
expected_override = expected_board.get("os_overrides", {}).get(expected_profile, {})
expected_donor = "v57ap" if expected_profile.endswith("-v57ap") else "d17ap"
expected_policy_dir = (
    "ios-27.0.1-24A446-v57ap" if expected_donor == "v57ap" else "ios-27.0.1-24A446"
)
expected_root_uuid = (
    expected_override.get("payload", {}).get("adt", {}).get("root_match_volume_uuid")
    or expected_board.get("payload", {}).get("adt", {}).get("root_match_volume_uuid")
)
if not expected_root_uuid:
    raise ValueError("board.toml does not pin the active profile root_match_volume_uuid")
policy_dir_candidates = (
    pathlib.Path("scripts/policies") / expected_policy_dir,
    pathlib.Path("../UniXNU/scripts/policies") / expected_policy_dir,
    pathlib.Path("out/peridot") / expected_profile / "peridot/tree/scripts/policies" / expected_policy_dir,
)
policy_dir = next((path for path in policy_dir_candidates
                   if (path / "OS/manifest.header.bin").is_file()), None)
if policy_dir is None:
    raise ValueError(f"policy headers not found for {expected_profile}")
policy_names = [name for name in ("OS", "SystemOS", "App")
                if (policy_dir / name / "manifest.header.bin").is_file()]
if policy_names[:2] != ["OS", "SystemOS"]:
    raise ValueError(f"policy headers not found for {expected_profile}")
expected_policy_headers = b"".join(
    (policy_dir / name / "manifest.header.bin").read_bytes()
    for name in policy_names
)
_policy_cursor = 32 + 16 * len(policy_names)
expected_policies_sha256 = hashlib.sha256(
    struct.pack("<8sQQQ", b"VROOTB01", 1, len(policy_names), _policy_cursor + 544 * len(policy_names))
    + b"".join(struct.pack("<QQ", _policy_cursor + 544 * index, 544)
               for index in range(len(policy_names)))
    + expected_policy_headers
).hexdigest()
official_trust_sha256 = {
    "d17ap": "b8f336d49e5f355c0e5ba6f7e8cfe06da5f0f5d566fb05fc93970db5d03907b1",
    "v57ap": "1a987e8ac16ba31c017b0a0b9fdf26cf355a27c7b8780471b7dd94fb79b6e96b",
}[expected_donor]
owner_trust = j.get("owner_trust_cache_sha256")
owner_trust_valid = (
    j["trust_cache_sha256"] == owner_trust
    and isinstance(owner_trust, str)
    and len(owner_trust) == 64
    and j.get("owner_trust_official_modules_unchanged") is True
    and isinstance(j.get("owner_trust_modules"), int)
    and j["owner_trust_modules"] >= 3
)
if not (
    j["root_match_volume_uuid"] == expected_root_uuid
    and (
        j["trust_cache_sha256"] == official_trust_sha256
        or owner_trust_valid
    )
):
    raise ValueError("Check failed for j['root_match_volume_uuid']")
if j.get("gpu_addon_sha256"):
    if not owner_trust_valid:
        raise ValueError("GPU addon lacks the exact owner trust bundle")
    if (
        not isinstance(j.get("gpu_addon_entries"), int)
        or j["gpu_addon_entries"] < 1
        or j.get("gpu_addon_owner_trust_only") is not True
    ):
        raise ValueError("GPU addon metadata is incomplete")
# Timer builds carry the timed progress grid; panic-only builds alias the
# probe record straight to the panic screen without caller data.
grid_ok = (
    j.get("progress_grid") is True
    or (j.get("checkpoint") == "unixnu_fileset_unmapped:before panic #1"
        and j.get("reset_delay_seconds") == 0)
)
if not (
    grid_ok
    and j["device"] == "peridot"
    and j.get("persistent_diagnostics") is True
    and j.get("sheng_diag_export_seconds") == diag_export
    and j.get("sheng_diag_mode") == diag_mode
    and (
        j["root_policies_sha256"] == expected_policies_sha256
    )
):
    raise ValueError("Check failed for j['progress_grid'] and j['device']")
source_kernel = args.source_kernel or p.parent / "kernel/peridot-ios27-kernel.macho"
source_bytes = source_kernel.read_bytes()
if j["source_sha256"] != hashlib.sha256(source_bytes).hexdigest():
    raise ValueError("Check failed for j['source_sha256']")
archive = pathlib.Path("out/artifacts/driver-fileset/boot-inputs")
saved_image = archive / j["image_sha256"] / img.name
saved_entry = saved_image.with_name("entry.json")
saved_source = archive / "kernel" / (j["source_sha256"] + ".macho")
archive_input(saved_source, source_bytes)
archive_input(saved_image, image)
archive_input(saved_entry, entry_bytes)
del source_bytes
print(f"Verified boot inputs saved in {saved_image.parent}")
if args.archive_only:
    sys.exit(0)
if "Verified partition and all root image extents" not in pathlib.Path("out/logs/unixnu-install.log").read_text(encoding="utf-8"):
    raise ValueError("No verified peridot root installation log")
android_listed = adb_listed()
if android_listed:
    if adb("shell", "readlink -f /dev/block/by-name/unixnu") != "/dev/block/sda32":
        raise ValueError("Unexpected unixnu partition")
    if not (
        adb("shell", "getprop ro.product.device") == "peridot"
        and adb("shell", "getprop ro.boot.slot_suffix") == "_b"
        and (adb("shell", "getprop sys.boot_completed") == "1")
    ):
        raise ValueError("Check failed for adb('shell', 'getprop ro.product.device')")
print(j["checkpoint"], j["image_sha256"])
if adaptive:
    print(
        f"Watchdog idle={watchdog_idle}s absolute={watchdog_max}s "
        f"grace={watchdog_grace}s host_deadline={host_deadline_seconds}s"
    )
if autoreset:
    print(
        f"Autoreset bootloader={autoreset}s "
        f"gunyah={recovery['gunyah_state']} "
        f"host_deadline={host_deadline_seconds}s"
    )
before = adb("shell", "cat /proc/sys/kernel/random/boot_id") if android_listed else None
folder = pathlib.Path("out/captures") / (
    time.strftime("%Y%m%d-%H%M%S") + "-" + j["image_sha256"][:10]
)
folder.mkdir(parents=True)
(folder / "entry.json").write_text(json.dumps(j, indent=2))
(folder / "boot-inputs.json").write_text(
    json.dumps(
        {"image": saved_image.as_posix(), "entry": saved_entry.as_posix(),
         "source_kernel": saved_source.as_posix()},
        indent=2,
    ) + "\n",
    encoding="utf-8",
)
print("capture", folder)


def trace(line):
    print(line, flush=True)
    with (folder / 'fastboot.log').open('a', encoding='utf-8') as log:
        print(f'{time.monotonic() - started:.3f} {line}', file=log)


def record_stale_fastboot(phase, exc):
    recovery_path = (
        "Stop fastboot clients and force the handset down with a long power-button hold. "
        "Return to Android, request bootloader mode, and require a fresh exact OKAYperidot. "
        "No command is retried on the stale interface."
    )
    (folder / "fastboot-stale.json").write_text(json.dumps({
        "phase": phase, "probe": "stale-fastboot", "error": str(exc),
        "image_transfer_attempted": phase != "initial-session", "recovery_path": recovery_path,
    }, indent=2) + chr(10), encoding="utf-8")
    trace(recovery_path)


def start_camera():
    if args.camera:
        return subprocess.Popen([sys.executable, str(args.camera), str(folder)],
                                creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))


def stop_camera(marker):
    if not cam:
        return
    (folder / marker).touch()
    if marker != 'android-returned':
        # Older 640x480 camera scripts only watched android-returned. Stop
        # them promptly instead of waiting for their full timeout.
        (folder / 'stop-camera').touch()
        time.sleep(0.3)
        if cam.poll() is None:
            try:
                cam.wait(timeout=2)
            except subprocess.TimeoutExpired:
                cam.terminate()
                cam.wait(timeout=5)


def wait_for_android(deadline):
    while time.monotonic() < deadline:
        time.sleep(1)
        try:
            if adb("shell", "getprop sys.boot_completed") != "1":
                continue
            if before is not None and (
                adb("shell", "cat /proc/sys/kernel/random/boot_id")
                == before
            ):
                raise ValueError("Android boot_id did not change")
            uptime = float(adb("shell", "cat /proc/uptime").split()[0])
            slot = adb("shell", "getprop ro.boot.slot_suffix")
            return uptime, slot
        except (RuntimeError, subprocess.SubprocessError, ValueError):
            continue
    return None


started = time.monotonic()
cam = None
image_transfer_attempted = False
try:
    if android_listed:
        if args.persistent_report and j.get("persistent_diagnostics"):
            try:
                pull_bootlog(
                    folder / "persistent-before",
                    folder / "persistent-before-pull.log",
                    attempts=2,
                )
            except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
                trace(f"Pre-boot BootLog unavailable: {exc}")
        trace("Rebooting Android into bootloader fastboot")
        adb("reboot", "bootloader")
    wait_for_fastboot_enumeration()
    trace("Fastboot enumerated, waiting for USB interface binding")
    time.sleep(1)
    with peridot_fastboot.connect(serial, trace) as connection:
        connection.check()
        cam = start_camera()
        t = time.monotonic()
        image_transfer_attempted = True
        outcome = connection.boot(image)
    trace(f"boot status={outcome}, elapsed={time.monotonic()-t:.3f}s")
except Exception as exc:
    trace(f'Attempt stopped: {exc}')
    if isinstance(exc, peridot_fastboot.StaleFastboot):
        record_stale_fastboot("image-transfer" if image_transfer_attempted else "initial-session", exc)
    stop_camera('stop-camera')
    raise
saw_boot_departed = False
direct_fastboot_returned = False
deadline = time.monotonic() + host_deadline_seconds
while time.monotonic() < deadline:
    time.sleep(1)
    elapsed = time.monotonic() - t
    android_listed = adb_listed()
    fastboot_visible = bool(peridot_fastboot.enumerated_devices())
    if not fastboot_visible:
        saw_boot_departed = True
    if not android_listed and fastboot_visible and elapsed > 12 and saw_boot_departed:
        # Claim the newly enumerated interface once. If its first query
        # fails, stop instead of polling it or sending an SDK reboot.
        try:
            time.sleep(1)
            with peridot_fastboot.connect(serial, trace) as connection:
                connection.check_bootloader()
                direct_fastboot_returned = True
                trace(f'Device returned to bootloader fastboot elapsed={elapsed:.2f}s')
                if args.persistent_report:
                    trace("Fastboot returned; rebooting Android once to read BootLog")
                    connection.reboot_android()
        except (OSError, RuntimeError, ValueError) as exc:
            trace(f'Recovery stopped: {exc}')
            if isinstance(exc, peridot_fastboot.StaleFastboot):
                record_stale_fastboot("recovery-session", exc)
            stop_camera('stop-camera')
            finish_evidence(folder, {"status": "unavailable",
                                     "reason": f"Device recovery failed: {exc}"}, cam is not None)
            raise
        break
    if not android_listed:
        continue
    try:
        if adb("shell", "getprop sys.boot_completed") == "1":
            if before is not None and adb("shell", "cat /proc/sys/kernel/random/boot_id") == before:
                continue
            uptime = float(adb("shell", "cat /proc/uptime").split()[0])
            slot = adb("shell", "getprop ro.boot.slot_suffix")
            trace(f'Android elapsed={time.monotonic()-t:.2f} uptime={uptime} slot={slot}')
            break
    except (RuntimeError, subprocess.SubprocessError):
        pass
else:
    trace("No verified Android or bootloader return before the host deadline")
    stop_camera('stop-camera')
    finish_evidence(folder, {"status": "unavailable",
                             "reason": "Device did not return for a persistent log pull"}, cam is not None)
    sys.exit("No Android return")


if direct_fastboot_returned:
    stop_camera('fastboot-returned')
else:
    stop_camera('android-returned')

report_available = True
persistent_evidence = {"status": "disabled", "reason": "Persistent report was disabled"}
if direct_fastboot_returned and args.persistent_report:
    report_deadline = time.monotonic() + 180
    result = wait_for_android(report_deadline)
    if result is None:
        report_available = False
        message = (
            "Persistent evidence deferred: autoreset returned directly to "
            "fastboot, but Android did not return for the read-only pull"
        )
        (folder / "persistent-error.txt").write_text(
            message + "\n", encoding="utf-8"
        )
        print(message)
        persistent_evidence = {"status": "unavailable", "reason": message}
    else:
        uptime, slot = result
        (folder / 'report-android-returned').touch()
        trace(
            f'Android report boot elapsed={time.monotonic()-t:.2f} '
            f'uptime={uptime} slot={slot}'
        )
if args.persistent_report and report_available:
    try:
        persistent_evidence = collect_persistent_report(folder)
    except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
        message = f"Persistent evidence unavailable: {exc}"
        (folder / "persistent-error.txt").write_text(
            message + "\n", encoding="utf-8"
        )
        print(message)
        persistent_evidence = {"status": "unavailable", "reason": message}
finish_evidence(folder, persistent_evidence, cam is not None)
if args.leave_fastboot and (not direct_fastboot_returned or args.persistent_report and report_available):
    trace("Rebooting recovered Android back into bootloader fastboot")
    try:
        adb("reboot", "bootloader")
        wait_for_fastboot_enumeration()
        time.sleep(1)
        with peridot_fastboot.connect(serial, trace) as connection:
            connection.check_bootloader()
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
        trace(f'Unable to leave device in fastboot: {exc}')
        raise
    print("Device left in bootloader fastboot for the next probe")
