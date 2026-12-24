"""Select persistent logs first, with camera grids as a diagnostic fallback."""

from pathlib import Path
import json
import subprocess
import sys

SCRIPTS = Path(__file__).resolve().parent


def persistent_report(folder, *, run=subprocess.run):
    """Require the pre-boot baseline before attributing a report to this test."""
    folder = Path(folder)
    output = folder / "persistent-report.txt"
    report = run(
        [sys.executable, str(SCRIPTS / "peridot-trace-report.py"),
         str(folder / "persistent"), "--entry", str(folder / "entry.json"),
         "--baseline", str(folder / "persistent-before")],
        text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        check=False, timeout=60,
    )
    output.write_text(report.stdout, encoding="utf-8")
    print(report.stdout.strip())
    if report.returncode == 0:
        return {"status": "verified", "reason": "Fresh BootLog passed baseline comparison and report parsing",
                "report": output.name}
    return {"status": "excluded" if report.returncode == 2 else "unavailable",
            "reason": report.stdout.strip() or f"Trace report exited with {report.returncode}",
            "report": output.name}


def select_evidence(persistent, camera_available):
    """Choose an analysis source without claiming that a grid was decoded."""
    verified = persistent.get("status") == "verified"
    return {
        "primary_source": "persistent-log" if verified else ("camera-grid" if camera_available else "none"),
        "persistent": dict(persistent),
        "grid": {
            "fallback": not verified and bool(camera_available),
            "status": "pending" if not verified and camera_available else "not-requested",
            "reason": ("Fresh persistent report is available. Camera frames remain preserved" if verified
                       else persistent.get("reason", "Persistent report is unavailable")),
        },
    }


def grid_modes(folder):
    """Try full frames independently when their renderer metadata is supported."""
    folder = Path(folder)
    try:
        metadata = json.loads((folder / "entry.json").read_bytes())
    except (OSError, ValueError):
        metadata = {}
    if not isinstance(metadata, dict):
        metadata = {}
    has_full = any(p.is_file() and p.stem[4:].isdigit() for p in folder.glob("full*.jpg"))
    modes = ["full-frames"] if has_full and metadata.get("grid_version") in (3, 4) else []
    return modes + ["crop"]


def finish_evidence(folder, persistent, camera_available, *, run=subprocess.run):
    """Preserve the source decision even when fallback decoding fails."""
    folder = Path(folder)
    evidence = select_evidence(persistent, camera_available)
    output = folder / "evidence.json"

    def save():
        output.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")

    save()
    if evidence["grid"]["fallback"]:
        print(f"Using camera grid fallback. {persistent.get('reason', '')}")
        attempts = evidence["grid"]["attempts"] = []
        for mode in grid_modes(folder):
            command = [sys.executable, str(SCRIPTS / "peridot_grid.py"), str(folder)]
            if mode == "full-frames":
                command.append("--full-frames")
            attempt = {"mode": mode}
            attempts.append(attempt)
            try:
                decoded = run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              check=False, timeout=120)
                report = f"grid-report-{mode}.txt"
                (folder / report).write_text(decoded.stdout, encoding="utf-8")
                # Retain the existing summary filename for report consumers.
                (folder / "grid-report.txt").write_text(decoded.stdout, encoding="utf-8")
                print(decoded.stdout.strip())
                # Completion is a process result, not verification of a crash.
                attempt.update(status="completed" if decoded.returncode == 0 else "failed",
                               returncode=decoded.returncode, report=report)
            except (OSError, subprocess.SubprocessError) as exc:
                attempt.update(status="failed", error=str(exc))
            # Preserve every attempt separately. Never combine their frame votes.
            for key in ("mode", "status", "returncode", "report", "error"):
                evidence["grid"].pop(key, None)
            evidence["grid"].update(attempt)
            save()
            if attempt["status"] == "completed":
                break
    elif evidence["primary_source"] == "persistent-log":
        print("Using fresh persistent logs. Camera frames remain available for manual replay")
    else:
        print("No attributed persistent report or camera fallback is available")
    return evidence
