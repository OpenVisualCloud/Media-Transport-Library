#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Collect platform SW/HW configuration from a remote host via SSH.

This module gathers system information from test hosts and returns it as
a dict with ``sw_configuration`` and ``hw_configuration`` keys.  The
conftest ``collect_platform_config`` fixture saves these per-host JSON
files into the log directory, and the report generator picks them up.

Usage::

    from common.collect_platform_info import collect_platform_info
    config = collect_platform_info(host)
"""

import logging
import re
from typing import Any, Dict

from mtl_engine.root_steps import as_root, has_root

logger = logging.getLogger(__name__)


def _remote_cmd(host, cmd: str) -> str:
    """Execute a command on a remote host and return stripped stdout."""
    try:
        result = host.connection.execute_command(cmd)
        return (result.stdout or "").strip()
    except Exception as e:
        logger.warning(f"Remote command failed on {host.name}: {cmd!r} -> {e}")
        return ""


def _collect_sw_configuration(host) -> Dict[str, str]:
    """Collect software configuration from a remote host."""
    sw = {}

    # OS
    out = _remote_cmd(host, "grep PRETTY_NAME /etc/os-release")
    if "=" in out:
        sw["os"] = out.split("=", 1)[1].strip().strip('"')
    else:
        sw["os"] = out if out else "N/A"

    # Kernel
    sw["kernel"] = _remote_cmd(host, "uname -r")

    # MTL version — try pkg-config, then dpkg/rpm package info, then VERSION file
    mtl_ver = _remote_cmd(host, "pkg-config --modversion mtl 2>/dev/null || echo ''")
    if not mtl_ver:
        mtl_ver = _remote_cmd(
            host,
            "dpkg-query -W -f='${Version}' mtl 2>/dev/null"
            " || rpm -q --qf '%{VERSION}' mtl 2>/dev/null"
            " || echo ''",
        )
    if not mtl_ver:
        build_path = getattr(host, "build_path", "")
        if build_path:
            mtl_ver = _remote_cmd(host, f"cat {build_path}/VERSION 2>/dev/null")
    sw["mtl_version"] = mtl_ver or "N/A"

    # DPDK version
    dpdk_ver = _remote_cmd(
        host, "pkg-config --modversion libdpdk 2>/dev/null || echo ''"
    )
    sw["dpdk_driver"] = dpdk_ver if dpdk_ver else "N/A"

    # ICE driver version
    ice_ver = _remote_cmd(host, "cat /sys/module/ice/version 2>/dev/null || echo ''")
    if ice_ver:
        # Check if it's a Kahawai build
        kahawai_ver = _remote_cmd(
            host, "modinfo ice 2>/dev/null | grep -i kahawai | head -1"
        )
        if kahawai_ver:
            # Extract the Kahawai version tag
            m = re.search(r"(Kahawai[_\s][\d.]+)", kahawai_ver, re.IGNORECASE)
            if m:
                sw["ice_version"] = f"{m.group(1)} (patched with MTL patches)"
            else:
                sw["ice_version"] = f"{ice_ver} (patched with MTL patches)"
        else:
            sw["ice_version"] = ice_ver
    else:
        sw["ice_version"] = "N/A"

    # DDP version
    ddp_ver = _remote_cmd(
        host,
        "cat /sys/kernel/debug/ice/*/ddp_pkg_version 2>/dev/null | head -1 || echo ''",
    )
    if not ddp_ver:
        ddp_ver = _remote_cmd(
            host,
            "dmesg | grep -i 'DDP package' | tail -1 | grep -oP 'version [\\d.]+' | awk '{print $2}'",
        )
    sw["ddp_version"] = ddp_ver or "N/A"

    # BIOS VT-X & VT-D (check IOMMU)
    cmdline = _remote_cmd(host, "cat /proc/cmdline")
    iommu_parts = []
    if "intel_iommu=on" in cmdline:
        iommu_parts.append("intel_iommu=on")
    if "iommu=pt" in cmdline:
        iommu_parts.append("iommu=pt")
    if iommu_parts:
        sw["bios_vtx_vtd"] = f"Enabled ({', '.join(iommu_parts)})"
    else:
        sw["bios_vtx_vtd"] = "Not detected"

    # Isolated CPUs
    isolcpus = ""
    for token in cmdline.split():
        if token.startswith("isolcpus="):
            isolcpus = token.split("=", 1)[1]
            break
    sw["isolcpus"] = isolcpus if isolcpus else "None"

    # Hugepages
    hp_1g = _remote_cmd(
        host,
        "cat /sys/kernel/mm/hugepages/hugepages-1048576kB/nr_hugepages 2>/dev/null || echo 0",
    )
    hp_2m = _remote_cmd(
        host,
        "cat /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages 2>/dev/null || echo 0",
    )
    hp_parts = []
    if hp_1g and hp_1g != "0":
        hp_parts.append(f"1G x {hp_1g}")
    if hp_2m and hp_2m != "0":
        hp_parts.append(f"2M x {hp_2m}")
    sw["hugepages"] = " + ".join(hp_parts) if hp_parts else "N/A"

    # CPU governor
    governor = _remote_cmd(
        host,
        "cat /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor 2>/dev/null"
        ' | sort | uniq -c | awk \'{print $1" cores set in \\""$2"\\" mode"}\''
        " || echo 'N/A'",
    )
    sw["cpu_cores"] = governor if governor and governor != "N/A" else "N/A"

    # BIOS version
    bios_ver = _remote_cmd(host, "cat /sys/class/dmi/id/bios_version 2>/dev/null")
    sw["bios_version"] = bios_ver.strip() if bios_ver else "N/A"

    # CPU Microcode revision
    microcode = _remote_cmd(
        host,
        "grep microcode /proc/cpuinfo 2>/dev/null" " | head -1 | awk '{print $NF}'",
    )
    sw["microcode"] = microcode if microcode else "N/A"

    # Automatic NUMA Balancing
    numa_bal = _remote_cmd(
        host, "cat /proc/sys/kernel/numa_balancing 2>/dev/null || echo ''"
    )
    if numa_bal == "0":
        sw["numa_balancing"] = "Disabled"
    elif numa_bal == "1":
        sw["numa_balancing"] = "Enabled"
    else:
        sw["numa_balancing"] = "N/A"

    # IRQ Balance service status
    irqbal = _remote_cmd(
        host,
        "systemctl is-active irqbalance 2>/dev/null || echo 'unknown'",
    )
    sw["irq_balance"] = irqbal.capitalize() if irqbal else "N/A"

    # Max C-State (intel_idle.max_cstate from kernel cmdline, or cpuidle)
    max_cstate = ""
    for token in cmdline.split():
        if token.startswith("intel_idle.max_cstate="):
            max_cstate = token.split("=", 1)[1]
            break
        if token.startswith("processor.max_cstate="):
            max_cstate = token.split("=", 1)[1]
            break
    if not max_cstate:
        # Fallback: read current deepest available idle state
        max_cstate = _remote_cmd(
            host,
            "ls -d /sys/devices/system/cpu/cpu0/cpuidle/state* 2>/dev/null" " | wc -l",
        )
        if max_cstate and max_cstate != "0":
            max_cstate = f"{int(max_cstate) - 1} (detected)"
        else:
            max_cstate = ""
    sw["max_cstate"] = max_cstate if max_cstate else "N/A"

    return sw


def _collect_hw_configuration(host, topo_pci_addrs: list = None) -> Dict[str, str]:
    """Collect hardware configuration from a remote host.

    Args:
        host: remote host with connection.execute_command().
        topo_pci_addrs: PCI BDF addresses from the topology config
            (e.g. ``["0000:15:00.1", "0000:15:00.0"]``).  When given,
            the **first** address is used to identify the test NIC
            instead of guessing via lspci grep.
    """
    hw = {}

    # Server model
    server = _remote_cmd(host, "cat /sys/class/dmi/id/product_name 2>/dev/null")
    hw["server"] = server.strip() if server else "N/A"

    # CPU info
    cpu_model = _remote_cmd(
        host, "grep 'model name' /proc/cpuinfo | head -1 | cut -d: -f2"
    )
    cpu_model = cpu_model.strip()
    nproc = _remote_cmd(host, "nproc")
    sockets = _remote_cmd(host, "lscpu | grep 'Socket(s):' | awk '{print $2}'")
    cores = _remote_cmd(host, "lscpu | grep 'Core(s) per socket:' | awk '{print $4}'")
    threads = _remote_cmd(host, "lscpu | grep 'Thread(s) per core:' | awk '{print $4}'")
    if cpu_model and nproc:
        detail = f"{nproc} CPUs"
        if sockets and cores and threads:
            detail = (
                f"{nproc} CPUs ({sockets} sockets x {cores} cores x {threads} threads)"
            )
        hw["cpu"] = f"{cpu_model}, {detail}"
    else:
        hw["cpu"] = "N/A"

    # Processor sockets — formatted as "2-socket" or "2-socket (1 used)"
    if sockets:
        hw["processor_sockets"] = f"{sockets}-socket"
    else:
        hw["processor_sockets"] = "N/A"

    # Hyper-Threading / SMT
    if threads:
        ht_enabled = int(threads) > 1 if threads.isdigit() else False
        hw["hyper_threading"] = "Enabled" if ht_enabled else "Disabled"
    else:
        hw["hyper_threading"] = "N/A"

    # TDP (Thermal Design Power)
    root = has_root(host)

    def root_cmd(cmd: str) -> str:
        """The output of *cmd* as root, or "" for an account with no root."""
        return _remote_cmd(host, as_root(cmd)) if root else ""

    tdp = root_cmd(
        "turbostat --quiet --show PkgWatt --num_iterations 1 2>/dev/null"
        " | tail -1 | awk '{print $1}'"
    )
    if not tdp or not tdp.replace(".", "").isdigit():
        # Fallback: lscpu TDP field (available on some platforms)
        tdp = _remote_cmd(
            host,
            "lscpu 2>/dev/null | grep -i 'TDP' | head -1 | awk -F: '{print $2}'",
        )
        tdp = tdp.strip() if tdp else ""
    if tdp and tdp.replace(".", "").isdigit():
        hw["tdp"] = f"{tdp} W"
    elif tdp:
        hw["tdp"] = tdp
    else:
        hw["tdp"] = "N/A"

    # Turbo Boost
    no_turbo = _remote_cmd(
        host,
        "cat /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null || echo ''",
    )
    if no_turbo == "0":
        hw["turbo_boost"] = "Enabled"
    elif no_turbo == "1":
        hw["turbo_boost"] = "Disabled"
    else:
        # Try cpufreq boost as fallback
        boost = _remote_cmd(
            host,
            "cat /sys/devices/system/cpu/cpufreq/boost 2>/dev/null || echo ''",
        )
        if boost == "1":
            hw["turbo_boost"] = "Enabled"
        elif boost == "0":
            hw["turbo_boost"] = "Disabled"
        else:
            hw["turbo_boost"] = "N/A"

    # NUMA nodes
    numa_nodes = _remote_cmd(host, "lscpu | grep 'NUMA node(s):' | awk '{print $3}'")
    hw["numa_nodes"] = f"{numa_nodes} NUMA nodes" if numa_nodes else "N/A"

    # Storage / hard drives
    storage = _remote_cmd(
        host,
        "lsblk -d -n -o NAME,SIZE,MODEL,ROTA 2>/dev/null"
        " | grep -v '^loop\\|^ram\\|^zram'"
        ' | awk \'{type=($4=="0"?"SSD":"HDD");'
        ' printf "%s %s %s %s\\n", $1, $2, $3, type}\''
        " | head -5",
    )
    if not storage:
        storage = _remote_cmd(
            host,
            "lsblk -d -n -o NAME,SIZE 2>/dev/null"
            " | grep -v '^loop\\|^ram\\|^zram'"
            " | head -5",
        )
    hw["storage"] = storage.replace("\n", "; ") if storage else "N/A"

    # Memory
    mem_type = root_cmd(
        "dmidecode -t memory 2>/dev/null"
        " | grep 'Type:' | grep -v 'Error\\|Detail\\|Unknown'"
        " | head -1 | awk '{print $2}'",
    )
    mem_speed = root_cmd(
        "dmidecode -t memory 2>/dev/null"
        " | grep 'Speed:' | grep -v 'Unknown\\|Configured'"
        " | head -1 | awk '{print $2, $3}'",
    )
    mem_total = _remote_cmd(host, "free -h | awk '/^Mem:/ {print $2}'")
    mem_dimm_size = root_cmd(
        "dmidecode -t memory 2>/dev/null"
        " | grep 'Size:' | grep -v 'No Module\\|Maximum'"
        " | head -1 | awk '{print $2, $3}'",
    )
    mem_dimm_count = root_cmd(
        "dmidecode -t memory 2>/dev/null | grep 'Size:' | grep -v 'No Module\\|Maximum' | wc -l",
    )
    parts = [] if root else ["DIMMs N/A"]
    if mem_type:
        parts.append(mem_type)
    if mem_speed:
        parts.append(mem_speed)
    if mem_total:
        total_str = mem_total.rstrip("GiMBT")
        try:
            total_gb = round(float(total_str))
            parts.append(f"{total_gb}GB")
        except (ValueError, TypeError):
            parts.append(mem_total)
    if mem_dimm_count and mem_dimm_size:
        parts.append(f"({mem_dimm_count}x{mem_dimm_size})")
    hw["memory"] = ", ".join(parts) if parts else "N/A"

    # ── Identify the test NIC via topology PCI address ──
    # Derive PF BDF from the first topology PCI address (strip domain,
    # keep bus:slot, set function to .0 to get the PF)
    pf_bdf = ""
    if topo_pci_addrs:
        raw = topo_pci_addrs[0]  # e.g. "0000:15:00.1"
        short = raw.split(":", 1)[-1] if raw.count(":") > 1 else raw  # "15:00.1"
        # PF is always function .0 on the same slot
        pf_bdf = re.sub(r"\.[0-9]+$", ".0", short)  # "15:00.0"

    # Find the netdev interface for the test NIC PF
    nic_iface = ""
    if pf_bdf:
        nic_iface = _remote_cmd(
            host, f"ls /sys/bus/pci/devices/0000:{pf_bdf}/net/ 2>/dev/null | head -1"
        )
    # Fallback: first ice-driver interface
    if not nic_iface:
        nic_iface = _remote_cmd(
            host,
            "for iface in $(ls /sys/class/net/); do "
            "  drv=$(basename $(readlink /sys/class/net/$iface/device/driver "
            "    2>/dev/null) 2>/dev/null); "
            '  if [ "$drv" = "ice" ]; then echo $iface; break; fi; '
            "done",
        )

    # NIC firmware version
    fw_ver = ""
    if nic_iface:
        fw_ver = _remote_cmd(
            host,
            f"ethtool -i {nic_iface} 2>/dev/null | grep firmware-version "
            f"| cut -d' ' -f2-",
        )
    hw["firmware_version"] = fw_ver or "N/A"

    # NIC NUMA node
    nic_numa = ""
    if nic_iface:
        nic_numa = _remote_cmd(
            host, f"cat /sys/class/net/{nic_iface}/device/numa_node 2>/dev/null"
        )
    hw["nic_numa"] = nic_numa if nic_numa and nic_numa != "-1" else "N/A"

    # NIC description — use the PF from topology, fall back to lspci grep
    pci_addr = pf_bdf  # e.g. "15:00.0"
    if not pci_addr:
        nic_line = _remote_cmd(
            host, "lspci 2>/dev/null | grep -i 'Ethernet.*E810' | head -1"
        ) or _remote_cmd(
            host,
            "lspci -d 8086: 2>/dev/null | grep -i 'ethernet' "
            "| grep -v 'Virtual' | head -1",
        )
        pci_addr = nic_line.split()[0] if nic_line else ""

    if pci_addr:
        nic_info = _remote_cmd(host, f"lspci -s {pci_addr} 2>/dev/null")
        subsys = _remote_cmd(
            host,
            f"lspci -s {pci_addr} -v 2>/dev/null " f"| grep 'Subsystem:' | cut -d: -f2",
        )
        subsys = subsys.strip() if subsys else ""

        # Count PF ports that share the same device ID
        dev_id = _remote_cmd(
            host, f"lspci -s {pci_addr} -n 2>/dev/null | awk '{{print $3}}'"
        )  # e.g. "8086:12d2"
        pf_count = ""
        if dev_id:
            pf_count = _remote_cmd(host, f"lspci -d {dev_id} 2>/dev/null | wc -l")

        # Link speed
        link_speed = ""
        if nic_iface:
            link_speed = _remote_cmd(
                host, f"cat /sys/class/net/{nic_iface}/speed 2>/dev/null || echo ''"
            )

        # PCIe gen/width
        pcie = _remote_cmd(
            host, f"lspci -s {pci_addr} -vvv 2>/dev/null | grep 'LnkSta:' | head -1"
        )
        pcie_gen = ""
        if pcie:
            m = re.search(r"Speed (\S+),.*Width (x\d+)", pcie)
            if m:
                speed_to_gen = {
                    "2.5GT/s": "Gen1",
                    "5GT/s": "Gen2",
                    "8GT/s": "Gen3",
                    "16GT/s": "Gen4",
                    "32GT/s": "Gen5",
                }
                gen = speed_to_gen.get(m.group(1), m.group(1))
                pcie_gen = f"PCIe {gen} {m.group(2)}"

        # Build NIC description
        if subsys and "Device" not in subsys:
            nic_name = subsys
        elif nic_info:
            # Use the full lspci description (e.g. "Intel Corporation Device 12d2")
            nic_name = (
                nic_info.split(":", 2)[-1].strip() if ":" in nic_info else nic_info
            )
        else:
            nic_name = "Unknown"
        nic_parts = [
            f"Intel(R) {nic_name}" if not nic_name.startswith("Intel") else nic_name
        ]
        if pf_count:
            nic_parts.append(f"{pf_count} ports")
        if link_speed and link_speed.isdigit():
            speed_gbps = int(link_speed) // 1000
            nic_parts.append(f"{speed_gbps}Gb/s per port")
        if pcie_gen:
            nic_parts.append(pcie_gen)
        hw["nic"] = ", ".join(nic_parts)
    else:
        hw["nic"] = "N/A"

    return hw


def collect_platform_info(host) -> Dict[str, Any]:
    """Collect full platform configuration from a remote host.

    Args:
        host: A host object with host.connection.execute_command() support
              (e.g. from mfd_connect SSHConnection).

    Returns:
        Dict with ``sw_configuration`` and ``hw_configuration`` keys.
    """
    logger.info(f"Collecting platform info from host: {host.name}")

    # Extract topology PCI addresses so we identify the correct test NIC
    topo_pci: list[str] = []
    try:
        for nic in host.network_interfaces:
            addr = getattr(nic.pci_address, "lspci", None) or str(nic.pci_address)
            topo_pci.append(addr)
    except (AttributeError, TypeError):
        pass  # no topology PCI info available

    config = {
        "sw_configuration": _collect_sw_configuration(host),
        "hw_configuration": _collect_hw_configuration(host, topo_pci),
    }

    logger.info(f"Platform info collected from {host.name}")
    return config


if __name__ == "__main__":
    import argparse
    import json
    import subprocess  # nosec B404 # interpolates only local sysfs and lspci output

    class _LocalHost:
        name = "localhost"
        build_path = ""
        network_interfaces = []

        class connection:
            @staticmethod
            def execute_command(cmd, **_kwargs):
                class _Result:
                    pass

                r = _Result()
                try:
                    r.stdout = subprocess.check_output(
                        cmd, shell=True, stderr=subprocess.DEVNULL, text=True
                    )
                except subprocess.CalledProcessError as exc:
                    r.stdout = exc.output or ""
                return r

    _parser = argparse.ArgumentParser(description="Collect local platform info.")
    _parser.add_argument(
        "--json", action="store_true", help="Output raw JSON instead of pretty print"
    )
    _args = _parser.parse_args()

    logging.basicConfig(level=logging.WARNING)
    _config = collect_platform_info(_LocalHost())

    if _args.json:
        print(json.dumps(_config, indent=2))
    else:
        for _section, _data in _config.items():
            print(f"\n{'─' * 50}")
            print(f"  {_section.replace('_', ' ').upper()}")
            print(f"{'─' * 50}")
            for _k, _v in _data.items():
                print(f"  {_k.replace('_', ' ').title():<28} {_v}")
        print()
