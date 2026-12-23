# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

LOG_FOLDER = "logs"
PERF_LOG_FOLDER = f"{LOG_FOLDER}/performance"
TESTCMD_LVL = 24  # Custom logging level for test commands
FRAMES_CAPTURE = 4  # Number of frames to capture for compliance tests

# Intel NIC PCI device IDs (lowercased, vendor-less form of pci_device.device_id)
E810_DEVICE_ID = "1592"  # Intel E810 Series Ethernet Adapter
E830_DEVICE_ID = "12d2"  # Intel E830 Series Ethernet Adapter
E835_DEVICE_ID = "1249"  # Intel E835 Series Ethernet Adapter

NIC_FAMILY_BY_DEVICE_ID = {
    E810_DEVICE_ID: "e810",
    E830_DEVICE_ID: "e830",
    E835_DEVICE_ID: "e835",
}

# E810 has no TxPP launch-time engine, so it never advertises
# RTE_ETH_TX_OFFLOAD_SEND_ON_TIMESTAMP and mtl_init() rejects tsn pacing on it
# even on a PF (doc/design.md#4.3.3). Membership here is the single source of
# truth for the requires_txpp marker.
TXPP_FAMILIES = frozenset({"e830", "e835"})

PREFIX = ".local_install"
FFMPEG_PATH = f"{PREFIX}/ffmpeg/bin"
FFMPEG_EXE = f"{FFMPEG_PATH}/ffmpeg"
FFPROBE_EXE = f"{FFMPEG_PATH}/ffprobe"
RXTXAPP_PATH = f"{PREFIX}/mtl/bin"
RXTXAPP_EXE = f"{RXTXAPP_PATH}/RxTxApp"
# The performance tests select their CPUs, so the CPU list of the user must not.
PERF_RXTXAPP_PATH = f"env -u MTL_LCORE_ARGUMENT {RXTXAPP_PATH}"
MTL_MANAGER_EXE = f"{RXTXAPP_PATH}/MtlManager"
MTL_LIB_PATH = f"{PREFIX}/mtl/lib64"
MTL_LIB_PATH = f"{MTL_LIB_PATH}:{PREFIX}/mtl/lib/x86_64-linux-gnu"
DPDK_LIB_PATH = f"{PREFIX}/dpdk/lib/x86_64-linux-gnu"
FFMPEG_LIB_PATH = f"{PREFIX}/ffmpeg/lib"
GSTREAMER_LIB_PATH = f"{PREFIX}/gstreamer/gstreamer-1.0"
PLUGIN_PATH = f"{PREFIX}/plugins/lib/x86_64-linux-gnu"
# The plugin registry build.sh writes, with the absolute plugin paths.
KAHAWAI_CFG = f"{PREFIX}/conf/kahawai.json"
ISOLATE_SH = "tests/tools/isolate/isolate.sh"  # relative to mtl_path


LD_LIB_PATH_REL = f"{MTL_LIB_PATH}:{DPDK_LIB_PATH}:{FFMPEG_LIB_PATH}:{GSTREAMER_LIB_PATH}:{PLUGIN_PATH}"
