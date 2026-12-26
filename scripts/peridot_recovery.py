"""Describe configured reset paths without claiming hardware recovery."""


def autoreset_metadata(seconds):
    """BootLog marks a reset reason but currently leaves Gunyah unarmed."""
    return {
        "sheng_autoreset_seconds": seconds,
        "sheng_autoreset_bootloader": bool(seconds),
        "sheng_autoreset_gunyah_armed": False,
        "sheng_autoreset_gunyah_ping_until_seconds": None,
        "sheng_autoreset_gunyah_bite_seconds": None,
    }


def recovery_timing(entry):
    idle = entry.get("watchdog_idle_seconds")
    maximum = entry.get("watchdog_max_seconds")
    grace = entry.get("watchdog_reset_grace_seconds")
    autoreset = entry.get("sheng_autoreset_seconds", 0)
    adaptive = (type(idle) is int and type(maximum) is int
                and 0 < idle <= maximum <= 1800)
    if adaptive and grace is None and (idle, maximum) == (180, 360):
        grace = 0
    if adaptive and (type(grace) is not int or not 0 <= grace <= 30):
        raise ValueError("Missing or invalid watchdog reset grace metadata")
    if type(autoreset) is not int or autoreset < 0:
        raise ValueError("Invalid sheng-autoreset metadata")
    if autoreset and adaptive and autoreset >= idle:
        raise ValueError("sheng-autoreset must fire before the CPU1 idle watchdog")
    if "sheng_autoreset_bootloader" in entry and (
        type(entry["sheng_autoreset_bootloader"]) is not bool
        or entry["sheng_autoreset_bootloader"] != bool(autoreset)
    ):
        raise ValueError("Inconsistent sheng-autoreset bootloader metadata")
    armed = entry.get("sheng_autoreset_gunyah_armed")
    if armed is not None and type(armed) is not bool:
        raise ValueError("Invalid Gunyah armed metadata")
    if armed is False and any(entry.get(key) is not None for key in (
        "sheng_autoreset_gunyah_ping_until_seconds",
        "sheng_autoreset_gunyah_bite_seconds",
    )):
        raise ValueError("Unarmed Gunyah watchdog cannot have an active deadline")
    # The writer may stall, and progress can postpone the CPU1 idle reset.
    # Observe the configured absolute limit plus grace and boot allowance.
    # Archived entries without an armed flag have unknown Gunyah state.
    # Their legacy bite timestamp does not justify a shorter observation.
    # Without the CPU1 watchdog (panic-only / non-timer entry) sheng-autoreset
    # is the only reset path; allow for BootLog writer start plus Android boot.
    deadline = (maximum + grace + 120 if adaptive
                else (autoreset + 150 if autoreset else 120))
    return {
        "adaptive": adaptive, "idle": idle, "maximum": maximum,
        "grace": grace, "autoreset": autoreset,
        "gunyah_state": "armed" if armed else ("unarmed" if armed is False else "unknown"),
        "host_deadline_seconds": deadline,
    }
