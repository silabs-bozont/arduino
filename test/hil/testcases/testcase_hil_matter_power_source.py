import os
import re
import time

import util.hil_util as hil_util
import util.matter_otbr_util as matter_otbr_util

POWER_SOURCE_SKETCH = os.path.normpath(os.path.join(
    os.path.dirname(__file__),
    "..", "..", "..",
    "libraries", "Matter", "examples", "matter_power_source",
    "matter_power_source.ino",
))

NODE_ID = matter_otbr_util.DEFAULT_NODE_ID

# Example: current_percent_remaining -= 5; wrap 0 -> 100
PERCENT_STEP = 5
# Serial: Battery percent remaining: 100%
#         Battery voltage: 4200 mV
BATTERY_SERIAL_RE = re.compile(
    r"Battery percent remaining: (\d+)%\n"
    r"Battery voltage: (\d+) mV\n"
)


def _expected_voltage_mv(percent):
    """Match matter_power_source.ino: 3000 + percent * 12."""
    return 3000 + int(percent) * 12


def _wait_for_next_battery_serial(monitor, after_index=0, timeout=30):
    """
    Wait for the next battery percent/voltage Serial pair at/after after_index.
    Returns ((percent, voltage_mv), match_end_index) or (None, after_index).
    """
    print("-" * 40)
    print(
        f"Waiting up to {timeout}s for next battery Serial lines "
        f"(after idx {after_index})"
    )
    print("-" * 40)
    deadline = time.time() + timeout
    while time.time() < deadline:
        text = monitor.text()
        for match in BATTERY_SERIAL_RE.finditer(text):
            if match.start() >= after_index:
                percent = int(match.group(1))
                voltage_mv = int(match.group(2))
                print(
                    f"Observed Serial battery: {percent}%, {voltage_mv} mV"
                )
                return (percent, voltage_mv), match.end()
        time.sleep(0.1)
    print("Timed out waiting for battery Serial lines")
    return None, after_index


def _is_one_percent_decrement(previous, current):
    """True if current is previous - 5, or wrap from 0 → 100."""
    if previous == 0:
        return current == 100
    return current == previous - PERCENT_STEP


def _latest_battery_serial(monitor):
    """Return (percent, voltage_mv) from the last battery Serial pair, or None."""
    last = None
    for match in BATTERY_SERIAL_RE.finditer(monitor.text()):
        last = (int(match.group(1)), int(match.group(2)))
    return last


def _matter_battery_matches_serial(monitor, serial_percent, serial_mv, matter_percent, matter_mv):
    """
    Accept Matter percent/voltage equal to Serial, or up to 2 discharge steps
    ahead/behind (-5% / matching mV, wrap 0->100). Rebase to the latest Serial
    pair after chip-tool retries. Behind is needed after rebase: the Matter
    sample can be older than the newest Serial line. Percent and voltage are
    checked independently.
    """
    latest = _latest_battery_serial(monitor)
    if latest is not None:
        latest_pct, latest_mv = latest
        if latest_pct != serial_percent or latest_mv != serial_mv:
            print(
                f"Serial baseline refreshed for Matter compare: "
                f"{serial_percent}%/{serial_mv} mV -> {latest_pct}%/{latest_mv} mV"
            )
            serial_percent, serial_mv = latest_pct, latest_mv

    pct_ok = matter_otbr_util.matter_matches_serial_or_steps_ahead(
        serial_percent, matter_percent, -PERCENT_STEP,
        max_steps_ahead=2, max_steps_behind=2,
        wrap_below=0, wrap_to=100, tol=0,
    )
    # Voltage follows percent; allow the same +/-2 step window around Serial %
    allowed_mv = set()
    p = int(serial_percent)
    allowed_mv.add(_expected_voltage_mv(p))
    p_fwd = p
    p_back = p
    for _ in range(2):
        p_fwd = 100 if p_fwd == 0 else p_fwd - PERCENT_STEP
        p_back = 0 if p_back == 100 else p_back + PERCENT_STEP
        allowed_mv.add(_expected_voltage_mv(p_fwd))
        allowed_mv.add(_expected_voltage_mv(p_back))
    mv_ok = int(matter_mv) in allowed_mv
    if not pct_ok:
        print(
            f"Matter percent {matter_percent}% is not Serial {serial_percent}% "
            f"or within +/-2 discharge steps"
        )
    if not mv_ok:
        print(
            f"Matter voltage {matter_mv} mV is not Serial {serial_mv} mV "
            f"or within +/-2 discharge steps"
        )
    return pct_ok and mv_ok


def testcase_hil_matter_power_source(current_board, variant, current_board_port):
    """
    Testcase: HIL Matter power source
    Description: Flashes the Matter power source example, commissions it via SSH
    chip-tool on a Silicon Labs Matter Hub (Pi), then verifies one battery
    update (~10s, -5% percent / matching voltage) on Serial and via PowerSource
    attributes.

    Opt-in only: requires test_hil.py --matter-otbr <pi-ip>.
    """
    did_run = False
    if variant != "matter":
        return did_run, True
    if not matter_otbr_util.is_enabled():
        return did_run, True

    did_run = True
    monitor = None

    if not matter_otbr_util.check_ssh_connectivity():
        print(f"Cannot SSH to Matter Hub at {matter_otbr_util.otbr_host}")
        return did_run, False

    # Clear Matter commissioning / NVM from any previous run
    if not hil_util.arduino_cli_burn_bootloader(current_board, current_board_port):
        print(f"Bootloader burn failed for '{current_board}'")
        return did_run, False

    success = hil_util.arduino_cli_build_and_flash(
        current_board, variant, POWER_SOURCE_SKETCH, current_board_port
    )
    if not success:
        print(f"Build/upload failed for '{variant}' on '{current_board}'")
        return did_run, False

    time.sleep(2)
    try:
        monitor = hil_util.SerialMonitor(current_board_port)
    except Exception as e:
        print(f"Failed to open serial monitor: {e}")
        return did_run, False

    try:
        time.sleep(5)

        def _before_commission_retry():
            nonlocal monitor
            ok, monitor = hil_util.prepare_matter_dut_recommission(
                current_board, variant, POWER_SOURCE_SKETCH, current_board_port, monitor
            )
            return ok

        if not matter_otbr_util.commission_with_defaults(
            node_id=NODE_ID, before_retry=_before_commission_retry
        ):
            print("Commissioning via Matter Hub failed")
            return did_run, False

        # First attribute read marks the appliance online so setup() can exit into loop()
        ok, _ = matter_otbr_util.matter_read_bat_percent_remaining(node_id=NODE_ID)
        if not ok:
            print("bat-percent-remaining read failed (needed to mark DUT online)")
            return did_run, False

        if not monitor.wait_for("Matter device is now online", timeout=60):
            print("DUT did not come online on Matter after attribute read")
            return did_run, False

        bat_1, idx = _wait_for_next_battery_serial(monitor, after_index=0, timeout=30)
        if bat_1 is None:
            print("DUT did not print an initial battery update")
            return did_run, False

        percent_1, voltage_1 = bat_1
        if voltage_1 != _expected_voltage_mv(percent_1):
            print(
                f"Serial voltage {voltage_1} mV does not match expected "
                f"{_expected_voltage_mv(percent_1)} mV for {percent_1}%"
            )
            return did_run, False

        ok, matter_pct_1 = matter_otbr_util.matter_read_bat_percent_remaining(
            node_id=NODE_ID
        )
        if not ok or matter_pct_1 is None:
            print("Failed to read initial BatPercentRemaining")
            return did_run, False

        ok, matter_mv_1 = matter_otbr_util.matter_read_bat_voltage_mv(node_id=NODE_ID)
        if not ok or matter_mv_1 is None:
            print("Failed to read initial BatVoltage")
            return did_run, False
        if not _matter_battery_matches_serial(
            monitor, percent_1, voltage_1, matter_pct_1, matter_mv_1
        ):
            return did_run, False

        # Example publishes every 10s; wait for the next stepped value
        bat_2, _ = _wait_for_next_battery_serial(monitor, after_index=idx, timeout=20)
        if bat_2 is None:
            print("DUT did not print a second battery update (expected -5% step)")
            return did_run, False

        percent_2, voltage_2 = bat_2
        if not _is_one_percent_decrement(percent_1, percent_2):
            print(
                f"Battery percent did not decrement by {PERCENT_STEP}: "
                f"{percent_1}% -> {percent_2}%"
            )
            return did_run, False
        if voltage_2 != _expected_voltage_mv(percent_2):
            print(
                f"Serial voltage {voltage_2} mV does not match expected "
                f"{_expected_voltage_mv(percent_2)} mV for {percent_2}%"
            )
            return did_run, False

        ok, matter_pct_2 = matter_otbr_util.matter_read_bat_percent_remaining(
            node_id=NODE_ID
        )
        if not ok or matter_pct_2 is None:
            print("Failed to read BatPercentRemaining after decrement")
            return did_run, False

        ok, matter_mv_2 = matter_otbr_util.matter_read_bat_voltage_mv(node_id=NODE_ID)
        if not ok or matter_mv_2 is None:
            print("Failed to read BatVoltage after decrement")
            return did_run, False
        if not _matter_battery_matches_serial(
            monitor, percent_2, voltage_2, matter_pct_2, matter_mv_2
        ):
            return did_run, False

        print(
            f"Power source update OK: {percent_1}%/{voltage_1} mV -> "
            f"{percent_2}%/{voltage_2} mV"
        )
        return did_run, True
    finally:
        if monitor is not None:
            monitor.close()
