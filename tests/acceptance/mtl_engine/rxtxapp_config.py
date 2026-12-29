# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2024-2025 Intel Corporation

config_empty_rx = {
    "interfaces": [
        {
            "name": "",
            "ip": "",
        },
    ],
    "rx_sessions": [
        {
            "ip": [""],
            "interface": [0],
            "video": [],
            "st20p": [],
            "st22p": [],
            "st30p": [],
            "audio": [],
            "ancillary": [],
            "st40p": [],
        },
    ],
}

config_empty_rx_rgb24_multiple = {
    "interfaces": [
        {
            "name": "",
            "ip": "",
        },
        {
            "name": "",
            "ip": "",
        },
    ],
    "rx_sessions": [
        {
            "ip": [""],
            "interface": [0],
            "video": [],
            "st20p": [],
            "st22p": [],
            "st30p": [],
            "audio": [],
            "ancillary": [],
            "st40p": [],
        },
        {
            "ip": [""],
            "interface": [1],
            "video": [],
            "st20p": [],
            "st22p": [],
            "st30p": [],
            "audio": [],
            "ancillary": [],
            "st40p": [],
        },
    ],
}

config_empty_tx = {
    "interfaces": [
        {
            "name": "",
            "ip": "",
        },
    ],
    "tx_sessions": [
        {
            "dip": [""],
            "interface": [0],
            "video": [],
            "st20p": [],
            "st22p": [],
            "st30p": [],
            "audio": [],
            "ancillary": [],
            "st40p": [],
        },
    ],
}

# st20p

config_tx_st20p_session = {
    "replicas": 1,
    "start_port": 20000,
    "payload_type": 112,
    "width": 1920,
    "height": 1080,
    "fps": "p60",
    "interlaced": False,
    "device": "AUTO",
    "pacing": "gap",
    "packing": "BPM",
    "input_format": "YUV422PLANAR10LE",
    "transport_format": "YUV_422_10bit",
    "st20p_url": "",
    "display": False,
    "enable_rtcp": False,
}

config_rx_st20p_session = {
    "replicas": 1,
    "start_port": 20000,
    "payload_type": 112,
    "width": 1920,
    "height": 1080,
    "fps": "p60",
    "interlaced": False,
    "device": "AUTO",
    "pacing": "gap",
    "packing": "BPM",
    "output_format": "YUV422PLANAR10LE",
    "transport_format": "YUV_422_10bit",
    "measure_latency": False,
    "display": False,
    "enable_rtcp": False,
    "st20p_url": "",
}

# st30p

config_tx_st30p_session = {
    "replicas": 1,
    "start_port": 30000,
    "payload_type": 111,
    "audio_format": "PCM24",
    "audio_channel": ["U02"],
    "audio_sampling": "96kHz",
    "audio_ptime": "1",
    "audio_url": "",
}

config_rx_st30p_session = {
    "replicas": 1,
    "start_port": 30000,
    "payload_type": 111,
    "audio_format": "PCM24",
    "audio_channel": ["U02"],
    "audio_sampling": "96kHz",
    "audio_ptime": "1",
}

# st40p (ancillary pipeline API)

config_tx_st40p_session = {
    "replicas": 1,
    "start_port": 40000,
    "payload_type": 113,
    "fps": "p59",
    "st40p_url": "",
    "interlaced": False,
    "enable_rtcp": False,
}

config_rx_st40p_session = {
    "replicas": 1,
    "start_port": 40000,
    "payload_type": 113,
    "fps": "p59",
    "interlaced": False,
    "enable_rtcp": False,
}
