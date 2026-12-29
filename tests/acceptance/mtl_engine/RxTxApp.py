# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2024-2025 Intel Corporation
import copy
import json
import logging
import os
import re
from typing import List, Optional, Tuple

from mtl_engine import ip_pools
from mtl_engine.const import RXTXAPP_EXE

from . import rxtxapp_config
from .execute import log_fail, run

logger = logging.getLogger(__name__)


def capture_stdout(proc, proc_name: str):
    """Capture and log stdout from a process"""
    try:
        if proc and hasattr(proc, "stdout_text"):
            output = proc.stdout_text
            if output and output.strip():
                logger.info(f"{proc_name} Output:\n{output}")
            return output
        else:
            logger.debug(f"No stdout available for {proc_name}")
            return ""
    except Exception as e:
        logger.warning(f"Failed to capture stdout for {proc_name}: {e}")
        return ""


def _parse_expected_fps(fps: str) -> Optional[float]:
    """Extract numeric FPS from strings like ``p59`` or ``i50``."""
    match = re.match(r"[pi](\d+(?:\.\d+)?)", fps)
    if not match:
        logger.info(f"Unable to parse fps value from '{fps}'")
        return None
    try:
        return float(match.group(1))
    except ValueError:
        logger.info(f"FPS value is not numeric: '{fps}'")
        return None


def _extract_rx_st20p_results(output: List[str]) -> List[Tuple[int, str, float]]:
    """Parse st20p RX result lines for session index, status, and measured fps."""
    pattern = re.compile(
        r"app_rx_st20p_result\((\d+)\),\s+(OK|FAILED),\s+fps\s+([\d.]+)"
    )
    results: list[tuple[int, str, float]] = []
    for line in output:
        match = pattern.search(line)
        if not match:
            continue
        try:
            idx = int(match.group(1))
            status = match.group(2)
            fps = float(match.group(3))
            results.append((idx, status, fps))
        except (ValueError, IndexError):
            logger.debug(f"Failed to parse st20p result line: {line}")
    return results


def check_tx_output(
    config: dict,
    output: list,
    session_type: str,
    fail_on_error: bool,
    host=None,
    build: str = "",
) -> bool:
    # Check if this is a performance config with st20p sessions
    is_performance_st20p = False
    if (
        len(config["tx_sessions"]) > 0
        and session_type == "st20p"
        and any(
            "st20p" in session
            and len(session.get("st20p", [])) > 0
            and "video" not in session
            or len(session.get("video", [])) == 0
            for session in config["tx_sessions"]
        )
    ):
        is_performance_st20p = True

    if is_performance_st20p:
        return check_tx_fps_performance(
            config, output, session_type, fail_on_error, host, build
        )

    # Regular check for OK results
    ok_cnt = 0
    logger.info(f"Checking TX {session_type} output for OK results")

    for line in output:
        if f"app_tx_{session_type}_result" in line and "OK" in line:
            ok_cnt += 1
            logger.info(f"Found TX {session_type} OK result: {line}")

    replicas = 0
    for session in config["tx_sessions"]:
        if session[session_type]:
            for s in session[session_type]:
                replicas += s["replicas"]

    logger.info(f"TX {session_type} check: {ok_cnt}/{replicas} OK results found")

    if ok_cnt == replicas:
        logger.info(f"TX {session_type} check PASSED: all {replicas} sessions OK")
        return True

    reason = f"tx {session_type} session failed: {ok_cnt}/{replicas} OK markers found"
    if fail_on_error:
        log_fail(reason)
    else:
        logger.info(reason)

    return False


def check_tx_fps_performance(
    config: dict,
    output: list,
    session_type: str,
    fail_on_error: bool,
    host=None,
    build: str = "",
) -> bool:

    # Get expected FPS from config
    expected_fps = None
    replicas = 0

    for session in config["tx_sessions"]:
        if session_type in session and session[session_type]:
            for s in session[session_type]:
                fps_str = s.get("fps", "")
                if fps_str.startswith("p") or fps_str.startswith("i"):
                    expected_fps = int(fps_str[1:])  # Remove 'p' or 'i' prefix
                replicas += s["replicas"]
                break

    if expected_fps is None:
        logger.info("Could not determine expected FPS from config")
        return False

    logger.info(
        f"Checking TX FPS performance: expected {expected_fps} fps for {replicas} replicas"
    )

    # Look for TX_VIDEO_SESSION fps lines - check if any reading reaches target
    fps_pattern = re.compile(
        r"TX_VIDEO_SESSION\(\d+,(\d+):app_tx_st20p_(\d+)\):\s+fps\s+([\d.]+)"
    )

    # Set to track which sessions have achieved target FPS
    successful_sessions = set()
    fps_tolerance = 2  # Allow 2 fps tolerance (e.g., 49 is pass for 50 fps)

    # Check all FPS values to see if any session reaches target
    for line in output:
        match = fps_pattern.search(line)
        if match:
            session_id = int(match.group(2))  # Extract session ID from app_tx_st20p_X
            actual_fps = float(match.group(3))

            # Check if FPS is within tolerance
            if abs(actual_fps - expected_fps) <= fps_tolerance:
                if session_id not in successful_sessions:
                    successful_sessions.add(session_id)

    successful_count = len(successful_sessions)
    logger.info(
        f"TX FPS performance check: {successful_count}/{replicas} sessions achieved target"
    )

    if successful_count == replicas:
        return True

    if fail_on_error:
        log_fail(
            f"tx {session_type} fps performance failed: {successful_count}/{replicas} sessions"
        )
    else:
        logger.info(
            f"tx {session_type} fps performance failed: {successful_count}/{replicas} sessions"
        )

    return False


def check_rx_output(
    config: dict,
    output: list,
    session_type: str,
    fail_on_error: bool,
    host=None,
    build: str = "",
) -> bool:
    ok_cnt = 0
    logger.info(f"Checking RX {session_type} output for OK results")

    pattern = re.compile(r"app_rx_.*_result")
    if session_type == "anc":
        pattern = re.compile(r"app_rx_anc_result")
        session_type = "ancillary"
    elif session_type == "ancillary":
        pattern = re.compile(r"app_rx_anc_result")
    elif session_type == "st20p":
        pattern = re.compile(r"app_rx_st20p_result")
    elif session_type == "st22p":
        pattern = re.compile(r"app_rx_st22p_result")
    elif session_type == "st30p":
        pattern = re.compile(r"app_rx_st30p_result")
    elif session_type == "st40p":
        pattern = re.compile(r"app_rx_st40p_result")
    elif session_type == "video":
        pattern = re.compile(r"app_rx_video_result")
    elif session_type == "audio":
        pattern = re.compile(r"app_rx_audio_result")
    else:
        pattern = re.compile(r"app_rx_.*_result")

    for line in output:
        if pattern.search(line) and "OK" in line:
            ok_cnt += 1
            logger.info(f"Found RX {session_type} OK result: {line}")

    replicas = config["rx_sessions"][0][session_type][0]["replicas"]

    logger.info(f"RX {session_type} check: {ok_cnt}/{replicas} OK results found")

    failure_reasons: List[str] = []

    if session_type == "st20p":
        # Parse detailed st20p result lines to capture per-session status and fps
        results = _extract_rx_st20p_results(output)
        if not results:
            failure_reasons.append("no app_rx_st20p_result lines captured in log")
        else:
            expected_fps = _parse_expected_fps(
                config["rx_sessions"][0][session_type][0]["fps"]
            )
            for idx, status, measured_fps in results:
                if status != "OK":
                    failure_reasons.append(
                        f"session {idx} reported {status} at {measured_fps:.2f} fps"
                    )
                if expected_fps:
                    delta = abs(measured_fps - expected_fps)
                    tolerance = expected_fps * 0.05
                    if delta > tolerance:
                        failure_reasons.append(
                            f"session {idx} fps mismatch: expected ~{expected_fps}, got {measured_fps:.2f}"
                        )

            missing = replicas - len(results)
            if missing > 0:
                failure_reasons.append(
                    f"missing {missing} st20p result line(s) (replicas={replicas})"
                )

    if ok_cnt == replicas and not failure_reasons:
        logger.info(f"RX {session_type} check PASSED: all {replicas} sessions OK")
        return True

    if not failure_reasons:
        # Try to surface failure lines to aid debugging
        failure_lines = [
            line
            for line in output
            if pattern.search(line) and any(tag in line for tag in ("FAIL", "ERR"))
        ]
        if failure_lines:
            failure_reasons.append(f"failure lines: {'; '.join(failure_lines[:3])}")

    reason = f"rx {session_type} session failed: {ok_cnt}/{replicas} OK. " + (
        "; ".join(failure_reasons) if failure_reasons else ""
    )

    if fail_on_error:
        log_fail(reason)
    else:
        logger.info(reason)

    return False


def check_tx_converter_output(
    config: dict,
    output: list,
    session_type: str,
    fail_on_error: bool,
    host=None,
    build: str = "",
) -> bool:
    ok_cnt = 0
    transport_format = config["tx_sessions"][0]["st20p"][0]["transport_format"]
    input_format = config["tx_sessions"][0]["st20p"][0]["input_format"]

    logger.info(f"Checking TX {session_type} converter output")

    for line in output:
        if (
            f"st20p_tx_create({ok_cnt}), transport fmt ST20_FMT_{transport_format.upper()}, input fmt: {input_format}"
            in line
        ):
            ok_cnt += 1
            logger.info(f"Found TX converter creation: {line}")

    if session_type == "anc":
        session_type = "ancillary"
    replicas = config["tx_sessions"][0][session_type][0]["replicas"]

    logger.info(
        f"TX {session_type} converter check: {ok_cnt}/{replicas} converters created"
    )

    if ok_cnt == replicas:
        logger.info(f"TX {session_type} converter check PASSED")
        return True

    reason = (
        f"tx {session_type} converter missing expected line: "
        f"transport={transport_format}, input={input_format}; "
        f"found {ok_cnt}/{replicas}"
    )
    if fail_on_error:
        log_fail(reason)
    else:
        logger.info(reason)

    return False


def check_rx_converter_output(
    config: dict,
    output: list,
    session_type: str,
    fail_on_error: bool,
    host=None,
    build: str = "",
) -> bool:
    ok_cnt = 0

    transport_format = config["rx_sessions"][0]["st20p"][0]["transport_format"]
    output_format = config["rx_sessions"][0]["st20p"][0]["output_format"]

    logger.info(f"Checking RX {session_type} converter output")

    for line in output:
        if (
            f"st20p_rx_create({ok_cnt}), transport fmt ST20_FMT_{transport_format.upper()}, output fmt {output_format}"
            in line
        ):
            ok_cnt += 1
            logger.info(f"Found RX converter creation: {line}")

    if session_type == "anc":
        session_type = "ancillary"
    replicas = config["rx_sessions"][0][session_type][0]["replicas"]

    logger.info(
        f"RX {session_type} converter check: {ok_cnt}/{replicas} converters created"
    )

    if ok_cnt == replicas:
        logger.info(f"RX {session_type} converter check PASSED")
        return True

    reason = (
        f"rx {session_type} converter missing expected line: "
        f"transport={transport_format}, output={output_format}; "
        f"found {ok_cnt}/{replicas}"
    )
    if fail_on_error:
        log_fail(reason)
    else:
        logger.info(reason)

    return False


def check_and_set_ip(interface_name: str, ip_address: str, connection):
    """Configure IP address on a kernel network interface."""
    result = connection.execute_command(f"ip addr show {interface_name}", shell=True)

    ip_without_mask = ip_address.split("/")[0]
    if ip_without_mask in result.stdout:
        logger.debug(f"IP {ip_address} already configured on {interface_name}")
        return

    # needs permission: CAP_NET_ADMIN
    connection.execute_command(
        f"ip addr add {ip_address} dev {interface_name}", shell=True
    )
    connection.execute_command(f"ip link set {interface_name} up", shell=True)
    logger.info(f"Configured IP {ip_address} on {interface_name}")


def configure_kernel_interfaces(config: dict, connection, interface_setup=None):
    """Configure OS-level IP addresses for kernel socket interfaces."""
    for interface in config.get("interfaces", []):
        if "_os_ip" not in interface:
            continue

        if not interface["name"].startswith("kernel:"):
            continue

        if_name = interface["name"].replace("kernel:", "")
        ip_addr = interface["_os_ip"]

        # Add default /24 netmask if not specified
        if "/" not in ip_addr:
            ip_addr = f"{ip_addr}/24"

        check_and_set_ip(if_name, ip_addr, connection)

        # Register for cleanup if interface_setup provided
        if interface_setup is not None:
            interface_setup.register_ip_cleanup(connection, if_name, ip_addr)


def get_case_id() -> str:
    case_id = os.environ.get("PYTEST_CURRENT_TEST", "rxtxapp_test")
    # Extract the test function name and parameters
    full_case = case_id[: case_id.rfind("(") - 1] if "(" in case_id else case_id
    # Get the test name after the last ::
    test_name = full_case.split("::")[-1]
    return test_name


def create_empty_dual_config() -> dict:
    return {
        "tx_config": copy.deepcopy(rxtxapp_config.config_empty_tx),
        "rx_config": copy.deepcopy(rxtxapp_config.config_empty_rx),
    }


def add_dual_interfaces(
    tx_config: dict,
    rx_config: dict,
    tx_nic_port_list: list,
    rx_nic_port_list: list,
    test_mode: str,
) -> tuple:
    tx_config["interfaces"][0]["name"] = tx_nic_port_list[0]
    rx_config["interfaces"][0]["name"] = rx_nic_port_list[0]

    is_kernel_tx = tx_nic_port_list[0].startswith("kernel:")
    is_kernel_rx = rx_nic_port_list[0].startswith("kernel:")

    # Check if using loopback interface (kernel:lo)
    is_loopback_tx = tx_nic_port_list[0] == "kernel:lo"
    is_loopback_rx = rx_nic_port_list[0] == "kernel:lo"

    if test_mode in ("unicast", "multicast"):
        # Assign IPs to both configs
        tx_config["interfaces"][0]["ip"] = ip_pools.tx[0]
        rx_config["interfaces"][0]["ip"] = ip_pools.rx[0]

        # Set session IPs based on mode
        if test_mode == "unicast":
            tx_config["tx_sessions"][0]["dip"][0] = ip_pools.rx[0]
            rx_config["rx_sessions"][0]["ip"][0] = ip_pools.tx[0]
        else:  # multicast
            tx_config["tx_sessions"][0]["dip"][0] = ip_pools.rx_multicast[0]
            rx_config["rx_sessions"][0]["ip"][0] = ip_pools.rx_multicast[0]

        # Handle kernel interfaces - move IP to _os_ip marker for OS configuration
        if is_kernel_tx:
            tx_config["interfaces"][0]["_os_ip"] = tx_config["interfaces"][0]["ip"]
            del tx_config["interfaces"][0]["ip"]
        if is_kernel_rx:
            rx_config["interfaces"][0]["_os_ip"] = rx_config["interfaces"][0]["ip"]
            del rx_config["interfaces"][0]["ip"]

    elif test_mode == "kernel":
        # For loopback interface (kernel:lo), use 127.0.0.x addresses
        # For other kernel interfaces, use IP pools
        if is_loopback_tx and is_loopback_rx:
            # Both interfaces are loopback - use same IP for socket binding
            # TX sends from 127.0.0.1 to 127.0.0.1, RX binds to 127.0.0.1
            tx_config["interfaces"][0]["_os_ip"] = "127.0.0.1"
            rx_config["interfaces"][0]["_os_ip"] = "127.0.0.1"
            tx_config["tx_sessions"][0]["dip"][0] = "127.0.0.1"
            rx_config["rx_sessions"][0]["ip"][0] = "127.0.0.1"
        else:
            # Regular kernel interfaces - use IP pools
            tx_config["interfaces"][0]["_os_ip"] = ip_pools.tx[0]
            rx_config["interfaces"][0]["_os_ip"] = ip_pools.rx[0]

            tx_config["tx_sessions"][0]["dip"][0] = ip_pools.rx[0]
            rx_config["rx_sessions"][0]["ip"][0] = ip_pools.tx[0]
    else:
        log_fail(f"wrong test_mode {test_mode}")

    return tx_config, rx_config


def add_st20p_dual_sessions(
    config: dict,
    tx_nic_port_list: list,
    rx_nic_port_list: list,
    test_mode: str,
    width: int,
    height: int,
    fps: str,
    input_format: str,
    transport_format: str,
    output_format: str,
    st20p_url: str,
    interlaced: bool = False,
    pacing: str = "gap",
    packing: str = "BPM",
    enable_rtcp: bool = False,
    measure_latency: bool = False,
    out_url: str = "",
) -> dict:
    tx_config = config["tx_config"]
    rx_config = config["rx_config"]

    tx_config, rx_config = add_dual_interfaces(
        tx_config=tx_config,
        rx_config=rx_config,
        tx_nic_port_list=tx_nic_port_list,
        rx_nic_port_list=rx_nic_port_list,
        test_mode=test_mode,
    )

    tx_session = copy.deepcopy(rxtxapp_config.config_tx_st20p_session)
    tx_config["tx_sessions"][0]["st20p"].append(tx_session)

    rx_session = copy.deepcopy(rxtxapp_config.config_rx_st20p_session)
    rx_config["rx_sessions"][0]["st20p"].append(rx_session)

    # Configure TX session
    tx_config["tx_sessions"][0]["st20p"][0]["width"] = width
    tx_config["tx_sessions"][0]["st20p"][0]["height"] = height
    tx_config["tx_sessions"][0]["st20p"][0]["fps"] = fps
    tx_config["tx_sessions"][0]["st20p"][0]["input_format"] = input_format
    tx_config["tx_sessions"][0]["st20p"][0]["transport_format"] = transport_format
    tx_config["tx_sessions"][0]["st20p"][0]["interlaced"] = interlaced
    tx_config["tx_sessions"][0]["st20p"][0]["pacing"] = pacing
    tx_config["tx_sessions"][0]["st20p"][0]["packing"] = packing
    tx_config["tx_sessions"][0]["st20p"][0]["enable_rtcp"] = enable_rtcp
    tx_config["tx_sessions"][0]["st20p"][0]["st20p_url"] = st20p_url

    # Configure RX session
    rx_config["rx_sessions"][0]["st20p"][0]["width"] = width
    rx_config["rx_sessions"][0]["st20p"][0]["height"] = height
    rx_config["rx_sessions"][0]["st20p"][0]["fps"] = fps
    rx_config["rx_sessions"][0]["st20p"][0]["transport_format"] = transport_format
    rx_config["rx_sessions"][0]["st20p"][0]["output_format"] = output_format
    rx_config["rx_sessions"][0]["st20p"][0]["interlaced"] = interlaced
    rx_config["rx_sessions"][0]["st20p"][0]["pacing"] = pacing
    rx_config["rx_sessions"][0]["st20p"][0]["packing"] = packing
    rx_config["rx_sessions"][0]["st20p"][0]["enable_rtcp"] = enable_rtcp
    rx_config["rx_sessions"][0]["st20p"][0]["measure_latency"] = measure_latency
    rx_config["rx_sessions"][0]["st20p"][0]["st20p_url"] = out_url

    return {"tx_config": tx_config, "rx_config": rx_config}


def add_st30p_dual_sessions(
    config: dict,
    tx_nic_port_list: list,
    rx_nic_port_list: list,
    test_mode: str,
    filename: str,
    audio_format: str = "PCM24",
    audio_channel: list = ["U02"],
    audio_sampling: str = "96kHz",
    audio_ptime: str = "1",
    out_url: str = "",
) -> dict:
    tx_config = config["tx_config"]
    rx_config = config["rx_config"]

    tx_config, rx_config = add_dual_interfaces(
        tx_config=tx_config,
        rx_config=rx_config,
        tx_nic_port_list=tx_nic_port_list,
        rx_nic_port_list=rx_nic_port_list,
        test_mode=test_mode,
    )

    tx_session = copy.deepcopy(rxtxapp_config.config_tx_st30p_session)
    tx_config["tx_sessions"][0]["st30p"].append(tx_session)

    rx_session = copy.deepcopy(rxtxapp_config.config_rx_st30p_session)
    rx_config["rx_sessions"][0]["st30p"].append(rx_session)

    # Configure TX session
    tx_config["tx_sessions"][0]["st30p"][0]["audio_format"] = audio_format
    tx_config["tx_sessions"][0]["st30p"][0]["audio_channel"] = audio_channel
    tx_config["tx_sessions"][0]["st30p"][0]["audio_sampling"] = audio_sampling
    tx_config["tx_sessions"][0]["st30p"][0]["audio_ptime"] = audio_ptime
    tx_config["tx_sessions"][0]["st30p"][0]["audio_url"] = filename

    # Configure RX session
    rx_config["rx_sessions"][0]["st30p"][0]["audio_format"] = audio_format
    rx_config["rx_sessions"][0]["st30p"][0]["audio_channel"] = audio_channel
    rx_config["rx_sessions"][0]["st30p"][0]["audio_sampling"] = audio_sampling
    rx_config["rx_sessions"][0]["st30p"][0]["audio_ptime"] = audio_ptime
    rx_config["rx_sessions"][0]["st30p"][0]["audio_url"] = out_url

    return {"tx_config": tx_config, "rx_config": rx_config}


def add_st40p_dual_sessions(
    config: dict,
    tx_nic_port_list: list,
    rx_nic_port_list: list,
    test_mode: str,
    fps: str,
    st40p_url: str,
    payload_type: int = 113,
    interlaced: bool = False,
    enable_rtcp: bool = False,
) -> dict:
    """Add a TX st40p session on one host and the matching RX st40p session on
    the other. The pipeline API has no type or ancillary_format: the pipeline
    cuts the file into frames at the given fps."""
    tx_config = config["tx_config"]
    rx_config = config["rx_config"]

    tx_config, rx_config = add_dual_interfaces(
        tx_config=tx_config,
        rx_config=rx_config,
        tx_nic_port_list=tx_nic_port_list,
        rx_nic_port_list=rx_nic_port_list,
        test_mode=test_mode,
    )

    tx_session = copy.deepcopy(rxtxapp_config.config_tx_st40p_session)
    tx_session["fps"] = fps
    tx_session["st40p_url"] = st40p_url
    tx_session["payload_type"] = payload_type
    tx_session["interlaced"] = interlaced
    tx_session["enable_rtcp"] = enable_rtcp
    tx_config["tx_sessions"][0]["st40p"].append(tx_session)

    rx_session = copy.deepcopy(rxtxapp_config.config_rx_st40p_session)
    rx_session["fps"] = fps
    rx_session["payload_type"] = payload_type
    rx_session["interlaced"] = interlaced
    rx_session["enable_rtcp"] = enable_rtcp
    rx_config["rx_sessions"][0]["st40p"].append(rx_session)

    return {"tx_config": tx_config, "rx_config": rx_config}


def execute_dual_test(
    config: dict,
    build: str,
    test_time: int,
    tx_host,
    rx_host,
    fail_on_error: bool = True,
    virtio_user: bool = False,
    rx_timing_parser: bool = False,
    ptp: bool = False,
    interface_setup=None,
) -> bool:
    case_id = os.environ["PYTEST_CURRENT_TEST"]
    case_id = case_id[: case_id.rfind("(") - 1]

    tx_config = config["tx_config"]
    rx_config = config["rx_config"]

    tx_config_json = json.dumps(tx_config, indent=4)
    rx_config_json = json.dumps(rx_config, indent=4)

    # Log test start
    logger.info(f"Starting dual RxTxApp test: {get_case_id()}")

    # Configure kernel socket interfaces before creating config files
    # This must happen before MTL initialization
    configure_kernel_interfaces(tx_config, tx_host.connection, interface_setup)
    configure_kernel_interfaces(rx_config, rx_host.connection, interface_setup)

    # Prepare TX config
    tx_config_file = f"{build}/tests/tx_config.json"
    tx_f = tx_host.connection.path(build, "tests", "tx_config.json")
    tx_json_content = tx_config_json.replace('"', '\\"')
    tx_f.write_text(tx_json_content)

    # Prepare RX config
    rx_config_file = f"{build}/tests/rx_config.json"
    rx_f = rx_host.connection.path(build, "tests", "rx_config.json")
    rx_json_content = rx_config_json.replace('"', '\\"')
    rx_f.write_text(rx_json_content)

    # See single-host execute_test for the rationale: replicas are concurrent,
    # so the only adjustment needed for high-res is a small warm-up floor.
    HIGHRES_FLOOR_S = 20
    if (
        "st20p" in tx_config["tx_sessions"][0]
        and len(tx_config["tx_sessions"][0]["st20p"]) > 0
    ):
        if tx_config["tx_sessions"][0]["st20p"][0]["height"] in (4320, 2160):
            test_time = max(test_time, HIGHRES_FLOOR_S)

    # Prepare commands
    base_command = f"{RXTXAPP_EXE} --test_time {test_time}"
    if virtio_user:
        base_command += " --virtio_user"
    if rx_timing_parser:
        base_command += " --rx_timing_parser"
    if ptp:
        base_command += " --ptp"

    tx_command = f"{base_command} --config_file {tx_config_file}"
    rx_command = f"{base_command} --config_file {rx_config_file}"

    logger.info(f"TX Command: {tx_command}")
    logger.info(f"RX Command: {rx_command}")

    # Start RX first
    rx_cp = run(
        rx_command,
        cwd=build,
        timeout=test_time + 90,
        testcmd=True,
        host=rx_host,
        background=True,
    )

    # Start TX
    tx_cp = run(
        tx_command,
        cwd=build,
        timeout=test_time + 90,
        testcmd=True,
        host=tx_host,
    )

    # Wait for both processes
    tx_cp.wait()
    rx_cp.wait()

    # Capture stdout output for logging
    capture_stdout(tx_cp, "TX RxTxApp")
    capture_stdout(rx_cp, "RX RxTxApp")

    # Get output from both hosts
    tx_output = tx_cp.stdout_text.splitlines()
    rx_output = rx_cp.stdout_text.splitlines()

    # Check results
    passed = True

    if len(tx_config["tx_sessions"][0]["st20p"]) > 0:
        passed = passed and check_tx_output(
            config=tx_config,
            output=tx_output,
            session_type="st20p",
            fail_on_error=fail_on_error,
        )
        passed = passed and check_tx_converter_output(
            config=tx_config,
            output=tx_output,
            session_type="st20p",
            fail_on_error=fail_on_error,
        )

    if len(rx_config["rx_sessions"][0]["st20p"]) > 0:
        passed = passed and check_rx_output(
            config=rx_config,
            output=rx_output,
            session_type="st20p",
            fail_on_error=fail_on_error,
        )
        passed = passed and check_rx_converter_output(
            config=rx_config,
            output=rx_output,
            session_type="st20p",
            fail_on_error=fail_on_error,
        )

    if len(rx_config["rx_sessions"][0]["st30p"]) > 0:
        passed = passed and check_rx_output(
            config=rx_config,
            output=rx_output,
            session_type="st30p",
            fail_on_error=fail_on_error,
        )

    if len(rx_config["rx_sessions"][0]["st40p"]) > 0:
        passed = passed and check_rx_output(
            config=rx_config,
            output=rx_output,
            session_type="st40p",
            fail_on_error=fail_on_error,
        )

    logger.info(f"Dual RxTxApp test completed with result: {passed}")

    return passed
