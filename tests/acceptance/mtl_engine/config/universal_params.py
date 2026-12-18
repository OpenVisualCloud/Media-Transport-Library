# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

# Universal parameter definitions for all media applications
# This serves as the common interface for RxTxApp, FFmpeg, and GStreamer

UNIVERSAL_PARAMS = {
    # Network parameters
    "source_ip": None,  # Source IP address (interface IP)
    "destination_ip": None,  # Destination IP address (session IP)
    "multicast_ip": None,  # Multicast group IP
    "port": 20000,  # UDP port number
    "nic_port": None,  # Network interface/port name
    "nic_port_list": None,  # List of network interfaces/ports
    "tx_nic_port": None,  # Override NIC port for TX direction
    "rx_nic_port": None,  # Override NIC port for RX direction
    "rx_queues_cnt": None,  # Number of RX queues per interface (overrides auto-calculation)
    "tx_queues_cnt": None,  # Number of TX queues per interface (overrides auto-calculation)
    # Redundant mode parameters (ST2022-7 dual-port)
    "redundant": False,  # Enable redundant (dual-port) mode
    "nic_port_r": None,  # Redundant NIC port name (2nd E810 port VF)
    "source_ip_r": None,  # Source IP for redundant port
    "destination_ip_r": None,  # Destination IP for redundant port
    # Video parameters
    "width": 1920,  # Video width in pixels
    "height": 1080,  # Video height in pixels
    "framerate": "p60",  # Frame rate (p25, p30, p50, p60, etc.)
    "interlaced": False,  # Progressive (False) or Interlaced (True)
    "pixel_format": "YUV422PLANAR10LE",  # Pixel format for TX input and RX output
    "output_pixel_format": None,  # Optional override for RX output pixel format (st20p conversion)
    "transport_format": "YUV_422_10bit",  # Transport format for streaming
    # Audio parameters
    "audio_format": "PCM24",  # Audio format
    "audio_channels": ["U02"],  # Audio channel configuration
    "audio_sampling": "96kHz",  # Audio sampling rate
    "audio_ptime": "1",  # Audio packet time
    # Legacy video/audio/ancillary session parameters
    "video_format": "",  # Video format for legacy video sessions
    "pg_format": "",  # Pixel group format for legacy video sessions
    "video_url": "",  # Video URL for legacy video sessions
    "audio_url": "",  # Audio URL for legacy audio sessions
    "ancillary_format": "closed_caption",  # Ancillary data format
    "ancillary_url": "",  # Ancillary data URL
    "ancillary_fps": "p59",  # Ancillary data frame rate
    "tr_offset": "default",  # TR offset for legacy video sessions
    # ST2110-41 fast metadata, an opt-in of the st40p session
    "fast_metadata": False,  # st40p session carries ST2110-41 fast metadata
    "fastmetadata_data_item_type": 1234567,  # 22-bit Data Item Type
    "fastmetadata_k_bit": 0,  # Data Item K-bit
    # Data Item Contents bytes TX cuts from the input: GStreamer takes up to
    # 1436, RxTxApp and FFmpeg cut 1024 (mtl_engine/integrity.py FMD_ITEM_BYTES)
    "fastmetadata_item_bytes": 1024,
    # Sparse events, RxTxApp only: a data item each N frames, and the keep-alive
    # packets of ST40P_TX_FLAG_FMD_KEEP_ALIVE between them
    "fastmetadata_frame_every": 1,
    "fastmetadata_keep_alive": False,
    "type_mode": "frame",  # Session type mode: "rtp" or "frame"
    "rx_type_mode": None,  # RX legacy video type; None = same as type_mode
    # Streaming parameters
    "payload_type": 112,  # RTP payload type
    "session_type": "st20p",  # Session type (st20p, st22p, st30p, video, audio, etc.)
    "direction": None,  # Direction: tx, rx, or None (both for RxTxApp)
    "tx_application": None,  # Application providing the transmit endpoint
    "rx_application": None,  # Application providing the receive endpoint
    "replicas": 1,  # Number of session replicas
    "framebuffer_count": None,  # Frame buffer count (RX video: rx_video_fb_cnt)
    # Quality and encoding parameters
    "pacing": "gap",  # Pacing mode (gap, auto, etc.)
    "packing": "BPM",  # Packing mode
    "user_pacing": False,  # TX user pacing (app supplies per-frame timestamps)
    "exact_user_pacing": False,  # TX first packet at the timestamp; implies user_pacing
    "drop_when_late": False,  # Drop TX frames that miss their pacing window
    "user_time_offset": None,  # User-pacing clock offset in ns (negative = past)
    "device": "AUTO",  # Device selection
    "codec": "JPEG-XS",  # Codec for compressed formats
    "quality": "speed",  # Quality setting
    "codec_threads": 2,  # Number of codec threads
    # File I/O parameters
    "input_file": None,  # Input file path
    "output_file": None,  # Output file path
    # Test configuration
    "test_mode": "multicast",  # Test mode (unicast, multicast, kernel)
    "test_time": 30,  # Test duration in seconds
    "enable_rtcp": False,  # Enable RTCP
    "measure_latency": False,  # Enable latency measurement
    "display": False,  # Enable display output
    "enable_ptp": False,  # Enable PTP synchronization
    "virtio_user": False,  # Enable virtio-user mode
    "afxdp_zc_disable": False,  # Disable AF_XDP zero-copy
    "shared_tx_queues": False,  # Share TX queues between sessions
    "shared_rx_queues": False,  # Share RX queues between sessions
    "rx_burst_size": None,  # RX burst depth
    "static_pad": False,  # Send pad packets from a static buffer
    "no_bulk": False,  # Disable bulk mbuf allocation
    "random_src_port": False,  # Randomise the UDP source port
    "hdr_split": False,  # Split RX header and payload into separate queues
    "rx_video_fb_cnt": None,  # RX video framebuffer count
    # RxTxApp specific parameters
    "config_file": None,  # JSON config file path
    "lcores": None,  # DPDK lcore list (e.g., "28,29,30,31")
    "cpu_isolation": None,  # None or "require" (exclusive cpuset partition, RxTxApp only)
    "dma_dev": None,  # DMA device list (e.g., "DMA1,DMA2,DMA3")
    "dma_auto": False,  # Probe the DMA devices on the NUMA node of the ports
    "log_level": None,  # Log level (debug, info, notice, warning, error)
    "log_file": None,  # Log file path
    "arp_timeout_s": None,  # ARP timeout in seconds (default: 60)
    "allow_across_numa_core": False,  # Allow cores across NUMA nodes
    "no_multicast": False,  # Disable multicast join message
    "rx_separate_lcore": False,  # RX video on dedicated lcores
    "rx_mix_lcore": False,  # Allow TX/RX video on same core
    "runtime_session": False,  # Start instance before creating sessions
    "rx_timing_parser": False,  # Enable timing check for video RX streams
    "rx_timing_narrow": True,  # With rx_timing_parser, require narrow compliance
    "auto_stop": False,  # Auto stop after input file ends
    # Uncapped, one RX recording grows until it fills the ramdisk (4K p119 writes
    # 2.5 GB/s). RxTxApp stops on a frame boundary here and keeps receiving, so the
    # file stays a complete, verifiable prefix. configs/gen_config.py sizes the
    # media ramdisk for this.
    "rx_max_file_size": 8 * 1024**3,  # Maximum RX file size in bytes (0 = no limit)
    "pcapng_dump": None,  # Dump n packets to pcapng files
    "rx_video_file_frames": None,  # Dump received video frames to yuv file
    "promiscuous": False,  # Enable RX promiscuous mode
    "cni_thread": False,  # Use dedicated thread for CNI messages
    "sch_session_quota": None,  # Max sessions count per lcore
    "disable_migrate": False,  # Disable lcore migration for busy sessions
    "p_tx_dst_mac": None,  # Destination MAC for primary port
    "r_tx_dst_mac": None,  # Destination MAC for redundant port
    "nb_tx_desc": None,  # Number of TX descriptors per queue
    "nb_rx_desc": None,  # Number of RX descriptors per queue
    "tasklet_time": False,  # Enable tasklet running time stats
    "tsc": False,  # Force TSC pacing
    "pacing_way": None,  # Pacing way (auto, rl, tsn, tsc, tsc_narrow, ptp, be)
    "shaping": None,  # ST21 shaping type (narrow, wide)
    "start_vrx": None,  # ST21 start VRX buffer level
    "pad_interval": None,  # Packet interval for the padding tasklet
    "timestamp_epoch": False,  # Derive RTP timestamp from the epoch
    "ts_delta_us": None,  # RTP timestamp delta in microseconds
    "mono_pool": False,  # Use mono pool for all queues
    "tasklet_thread": False,  # Run tasklet under thread
    "tasklet_sleep": False,  # Enable sleep if tasklets report done
    "tasklet_sleep_us": None,  # Sleep microseconds value
    "app_bind_lcore": False,  # Run app thread on pinned lcore
    "rxtx_simd_512": False,  # Enable DPDK SIMD 512 path
    "rss_mode": None,  # RSS mode (l3_l4, l3, none)
    "tx_no_chain": False,  # Use memcopy instead of mbuf chain
    "tx_copy_once": False,  # Copy TX frames once, skip memcpy on subsequent passes
    "multi_src_port": False,  # Use multiple source ports for ST20 TX
    "audio_fifo_size": None,  # Audio FIFO size
    "dhcp": False,  # Enable DHCP for all ports
    "phc2sys": False,  # Enable built-in phc2sys function
    "ptp_sync_sys": False,  # Enable PTP to system time sync
    "rss_sch_nb": None,  # Number of schedulers for RSS dispatch
    "log_time_ms": False,  # Enable ms accuracy log printer
    "rx_audio_dump_time_s": None,  # Dump audio frames for n seconds
    "dedicated_sys_lcore": False,  # Run MTL system tasks on dedicated lcore
    "bind_numa": False,  # Bind all MTL threads to NIC NUMA
    "force_numa": None,  # Force NIC port NUMA ID
    # Execution control defaults
    "sleep_interval": 4,  # Delay between starting TX and RX
    "tx_first": True,  # Whether to start TX side before RX
    # Extra seconds added to the shell `timeout` wrapper around the app command.
    # Must cover DPDK EAL init (~5-15s), the extra `sleep(1)` iteration the
    # RxTxApp main loop performs after test_time elapses, and `mtl_stop()`
    # cleanup. Matches the legacy RxTxApp.execute_test() behavior (90s) and
    # `process_timeout_buffer` so the shell timeout never fires before the
    # Python `proc.wait()` budget. A too-small value caused tests to be killed
    # mid-shutdown with rc=124 and reported as failing/"never finishing".
    "timeout_grace": 90,
    "process_timeout_buffer": 90,  # Buffer added to test_time for run() timeout
    "pattern_duration": 30,  # Duration for generated test patterns
    "default_framerate_numeric": 60,  # Fallback numeric framerate
    "ptp_sync_time": 50,  # Seconds to wait for PTP synchronization
    # Process-stop ladder for unbounded processes (FFmpeg / RxTxApp without
    # --test_time). Bounded processes use the shell `timeout N cmd` wrapper
    # and don't consult these.
    "stop_graceful_s": 10,  # SIGINT grace before SIGTERM
    "stop_term_s": 5,  # SIGTERM grace before SIGKILL
    "stop_vfio_idle_s": 15,  # Max wait for /dev/vfio/* refcount to drop
    # Output file lifecycle. Subclasses that produce per-test artifacts on the
    # remote host (e.g. FFmpeg RX yuv/h264 dumps) populate ``self._output_files``
    # in ``prepare_execution``; the base class deletes them after validation
    # unless ``keep_output=True``.
    "keep_output": False,
}
