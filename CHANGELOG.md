# Changelog

* GPU: `mtl_gpu_api.h` of libmtl replaces the `mtl_gpu_direct` library, which is removed. The GPU samples are now `app/sample/gpu`, and the FFmpeg plugin has the GPU options in each build. See `doc/features/gpu.md`.
* tests: `tests/tools/gpu_perf` runs a GPU kernel on each frame of ST 2110-20 streams and compares the result with the CPU; `test_rx_gpu.py` uses it for the acceptance loads
* RX header split: a new default mode, `MTL_HDR_SPLIT_ST2110`, splits after the RTP and SRD headers, so the frame is contiguous and can be in GPU memory. The old layout is `MTL_HDR_SPLIT_UDP` of `hdr_split_mode` in `struct mtl_init_params`. `hdr_split_slots` gives the payload mbufs of a queue.
* RX header split: without DPDK patch 0020, a rate limit change on the port fails while a header split session runs. Rebuild DPDK (26.07.100_mtl_, patches 0021 and 0022) and the applications: public structs are larger. See `doc/experimental/header_split.md`
* sch: `mtl_sch_get_stats()` gives the time that each tasklet of a scheduler spent on work, with `MTL_FLAG_TASKLET_TIME_MEASURE`
* DPDK: 26.07 patch 0020: the ice PMD changes the shaper of a TM node with `rte_tm_node_shaper_update()`, at once on a running queue, with no port stop and start; rebuild DPDK (26.07.99_mtl_)
* st40 TX: an RFC 8331 frame that fails to build, such as an ANC packet of more than 255 user data words, now ends with a packet of ANC_Count 0 and the marker in its own epoch, as SMPTE ST 2110-40 §5.5 asks
* DPDK: 26.07 patch 0019: stopping a TSN-paced ice port that does not own the device's shared PHC timer, as a second PF beside a first on the kernel ice driver, no longer stops that timer for the other PFs and the kernel; rebuild DPDK (26.07.98_mtl_)
* dev: only auto `pacing` falls back to tsc; an explicit way MTL cannot pace fails `mtl_init` or the session create: shared TX queues with a way but tsc, ptp with neither `MTL_FLAG_PTP_ENABLE` nor `ptp_get_time_fn` or with `MTL_FLAG_PTP_SOURCE_TSC`, tsn without HW timesync or a TX queue on any port, rl on st22 frames, after a failed queue rate or training (SD on a VF), audio rl at 2 ms or more
* dev: with TSN pacing, a port with no `tx_queues_cnt`, in an instance without the deprecated `tx_sessions_cnt_max`, paces with tsc from the start, so it arms no launch time, needs no PTP and gets a tsc port's TX ring; an RX-only VF, which failed `mtl_init` with -EINVAL, can sit beside a TSN TX PF; a video TX session on such a port, as on a padded iavf queue, fails to create instead of pacing tsc
* API: `mtl_port_init_params.mac_addr` gives a DPDK port (`MTL_PMD_DPDK_USER`) and its virtio_user netdev their MAC address at start, for example for a NIC whose NVM holds a placeholder address; all zero keeps the NIC address. Another PMD warns and does not set the MAC, so the host netdev of an AF_PACKET or AF_XDP port keeps its own
* ABI: `mac_addr` makes `struct mtl_port_init_params` 8 bytes larger, so `struct mtl_init_params` grows and each field after `port_params` moves. `libmtl.so` has no soname version: build each application and plugin again with the new `mtl_api.h`, because one built with the 26.09 headers gives `mtl_init()` wrong values
* dev: an ice PF with RL takes up to 64 TX queues, the system queue included, in 8 TM queue groups of 8; with more, auto pacing selects TSC with a warning, and an explicit `rl` fails with `-ENOTSUP`. Before, the TM commit left the port unable to start TX queue 8
* dev: an ice PF with RL gives each TX queue its TM node at `mtl_init` in one commit, with no shaper. A TX session then changes only the shaper of its queue (DPDK 26.07.99_mtl_), and a queue taken with no rate has none, so the port no longer stops and starts: a TX session made while RX sessions run on the port, as in FFmpeg, hung the process. With an older DPDK each rate change still commits
* dev: an ice PF with RL refuses a queue rate above 4294967295 bytes per second (34.36 Gbit/s), because the ice PMD reads the rate in 32 bits and a higher rate wrapped to a low one: an explicit `rl` session fails, and auto pacing falls back to TSC
* st20: the RL training of a TX video session times each frame of pads on the TSC and converts the rate to PTP time with the trimmed PTP times of the frames, so a PTP step no longer gives a wrong rate or a wait of minutes; at a step it measures again, up to 3 times. A measured rate of 0 or not finite fails the training, and the drain wait is at most twice the ring time at the queue rate
* lib: on Windows, each scheduler lcore thread registers with MMCSS "Pro Audio" at critical priority and keeps its lcore pin, or takes `THREAD_PRIORITY_HIGHEST` when MMCSS is not available; the process priority class does not change, and a scheduler of `MTL_FLAG_TASKLET_THREAD` keeps its priority
* lib: with no `mtl_init_params.lcores`, MTL takes the corelist of the `MTL_LCORES` environment variable, on Linux and on Windows. On Windows, `windows_setup.ps1` sets it to one thread of each core that it reserves for the MTL schedulers
* lib: the `MTL_EAL_MEMORY_MB` environment variable gives the EAL `-m`, the memory in MB that it reserves at the start, on Linux and on Windows, whose EAL has no `--socket-mem`. A value that is not a whole number from 1 fails `mtl_init()`
* API: `MTL_FLAG_PTP_SHARED_MEMORY` takes the PTP time of a VM from an ivshmem page that `tools/ptp_shared_memory_pub` (`mtl-ptp-shared-memory-pub`) writes on the host from the PHC that ptp4l syncs; no PTP protocol runs on the port, and TSN pacing is not available with it
* script: `mtl_host_setup` sets up the runtime one time and for each boot: the IOMMU on the kernel command-line, VFIO access, 2 MiB hugepages, the NIC ports (`mtl-ports.service`) and `mtl-manager.service`; `mtl_install.sh --quickstart` runs it with `MTL_PORTS`
* script: `mtl_build_drivers.sh` adds a kernel hook that builds `ice` for each new kernel; `doc/getting_started/nic_drivers.md` replaces the two E800 driver pages
* script: `mtl_install.sh --quickstart` sets up a new Ubuntu host in one command: packages, DPDK, the NIC drivers and MTL. `mtl_build_drivers.sh` also installs the in-tree `ixgbe` (E610, X540, X550). The Docker images build with `mtl_install.sh`
* script: deprecated: each old script name of `script/` (`nicctl.sh`, `build_dpdk.sh`, `common.sh`, ...) stays for two releases as a stub that warns on stderr and runs the `mtl_` script with the same arguments and exit code. `script/README.md` "Old names" lists each pair
* script: `mtl_build_ffmpeg_plugin.sh` stops before the install when the prefix holds the libraries of another FFmpeg release with the same major versions, such as an FFmpeg 7.1 of the user in `/usr/local`: `ldconfig` selected those, and the installed FFmpeg 7.0 had no MTL device. Use `-p` for another directory
* build.sh: when `pkg-config` gives a DPDK other than the DPDK of `versions.env` (a `PKG_CONFIG_PATH` that names another DPDK, or the DPDK package of the distribution), a warning before the build and again at the end names that DPDK, its `libdpdk.pc` directory and the fix
* dev: on an SNC host, where the L3 spans more CPUs than the NUMA node, the node counts its CPUs' share of that L3 for the RX ring default and the 11-a-scheduler RX packing, half on SNC2; an L3 that holds only part of the node's CPUs, as an AMD CCD's, still counts as unknown
* st20 RX: a frame-level session without a DMA dev packs 11 per scheduler instead of 8 when each of its ports is an ice/iavf port with dedicated RX queues and cpus (no `MTL_FLAG_SHARED_RX_QUEUE`, shared RSS or `MTL_FLAG_TASKLET_THREAD`) on a known L3 that holds a 1024 ring's RX mbufs on every RX queue of its NUMA socket, and has an RX ring, default or user, of 512 to 1024; other sessions keep 8
* dev: in a VM (`rte_hypervisor_get()`), and on CPUs other than x86 where DPDK cannot tell, the L3 counts as unknown, so an ice/iavf port there keeps the 2048 RX ring default and no-DMA ST20 RX frame sessions keep 8 per scheduler
* st20 RX: a session that does not auto-detect its format warns at create for each DPDK port whose RX ring holds less than 0.75 ms of its packets, e.g. 2160p119.88 on a ring of 1024, and names `nb_rx_desc`
* sch: one MTL instance runs up to 48 schedulers (`MT_MAX_SCH_NUM`), up from 18, and RxTxApp up to 48 video lcores; with `MTL_FLAG_TX_MONO_POOL` a deep TX port's sys pool counts a cache slack per EAL lcore up to 48 instead of 18, so 6 TX queues of 2048 take 65535 mbufs instead of 32767 on 27 or more lcores
* dev: an ice/iavf port without a user `nb_rx_desc` sizes its RX ring to the L3: the largest power of 2 from 1024 to 2048 at which the RX mbufs of its NUMA socket's RX queues fit in 3/4 of the L3, or 1024 when less fits, instead of 2048; other drivers, `MTL_FLAG_TASKLET_THREAD`, `MTL_FLAG_SHARED_RX_QUEUE`, a shared RSS mode and an unknown L3 keep 2048
* st20/st22 RX: on a session's own scheduler, `*_rx_free()` and `*_rx_update_source()` (st20, st22, st20p, st22p) and `st20rc_rx_free()` return `-EBUSY` instead of deadlocking, as do the stats APIs from the session's own callbacks (and transiently from other callbacks or tasklets on that scheduler); `st20p_rx_reset_session_stats()` keeps the pipeline counters when the transport reset fails
* iavf: after a VF reset by the PF, which the iavf PMD of DPDK 26.07 recovers by itself, MTL creates its RX flows again, instead of every session of the port no longer receiving and the exit crashing in `iavf_flow_destroy()`
* dev: with `MTL_FLAG_RX_MONO_POOL` (RxTxApp `--mono_pool` or `--rx_mono_pool`) each RX queue polls its own queue; since 22.12 every queue polled queue 0 of DPDK port 0, so the sessions' own queues overflowed and sessions on several schedulers shared one queue
* igc (I225, I226): with `MTL_FLAG_ENABLE_HW_TIMESTAMP` (RxTxApp `--pcapng_dump`, `--rx_timing_parser`) each RX packet now has its NIC timestamp; DPDK kept only the timestamp of the last packet of a queue, so dumps and the timing parser on igc ports got no per-packet time; rebuild DPDK (26.07.97_mtl_)
* pcapng dumps: a dump on a port without NIC RX timestamps warns that its packets carry their RX burst time, no basis for ST 2110-21 timing; RxTxApp `--pcapng_dump` now sets `MTL_FLAG_ENABLE_HW_TIMESTAMP`, as `--rx_timing_parser` does
* ixgbe (E610): the built-in PTP syncs: MTL enables timesync after the port start, and DPDK 26.07.95_mtl_ sets the IEEE1588 TX timestamp bit with no `RTE_LIBRTE_IEEE1588` build option, so vector RX stays on
* ixgbe (E610): a DPDK port stop keeps the copper PHY powered, so the next start does not restart the autoneg, whose false link up and 4.7 s link down hung the first TX; rebuild DPDK (26.07.94_mtl_)
* st20/st22 TX: a TX queue that sends nothing after the link is up, as an E610 one that held packets at the link loss, is recovered a hang threshold after the up, so the session sends again; a session survives 3 such dead queues, and its free keeps the frame counts the dead queues still use
* st20/st22/st30 TX: a port with no link no longer gets its TX queue marked fatal: the hang detectors wait while the link is down, the transmitter drops the packets at their time (stat dump `pkts link down drop`), a video session starts its next frame on a new epoch, and after the link up a video leg starts again at a frame start, once the NIC ring had the time to send what it held
* script: each script name starts with `mtl_` (`mtl_build_dpdk.sh`, `mtl_nicctl.sh`, `mtl_common.sh`). `.github/scripts/setup_environment.sh` is now `script/mtl_install.sh`, with `--dry-run`, an option check and `script/mtl_install_template.env`. `meson install` adds the host tools to `share/mtl/script`, with a link in `bin` that has no `.sh` (`bin/mtl_nicctl`). See `script/README.md`
* script: `.github/scripts/setup_environment.sh` has no stub at its old path: a caller changes to `script/mtl_install.sh`, whose options have the same names
* DPDK: two 26.07 TX hot path patches: 0013 builds the TX offload word in one store, 0014 passes iavf's IPsec TX callbacks only with `RTE_ETH_TX_OFFLOAD_SECURITY`; rebuild DPDK (26.07.93_mtl_)
* st20 RX timing parser: at a frame rate with a fractional number of 90 kHz ticks per frame (59.94, 23.98, 119.88 fps), every other frame's latency no longer reads half a tick (5.6 µs at 59.94) low, which failed frames whose first packet arrives less than that after their RTP time
* pcapng dumps (st20/st22/st30 RX, CNI): the filename no longer carries the packet count, which at 100,000 packets or more overflowed `MTL_PCAP_FILE_MAX_LEN` (32) and failed the dump; the count stays in the log
* st20/st22 TX: the video tasklets no longer take the session spinlock; on a session's own scheduler, `*_tx_free()` and `*_tx_update_destination()` (st20, st22, st20p, st22p) return `-EBUSY` instead of deadlocking
* st20/st20p TX: the stats get and reset take no session lock and do not wait for the tasklets, so a thread calling them in a loop no longer stops the session sending, and they work from any callback; a reset records a baseline instead of zeroing the counters, which the periodic stats dump keeps counting across
* Documentation: sort `doc/` into topic folders (`getting_started`, `platforms`, `features`, `performance`, `debugging`, `experimental`, `development`); `doc/README.md` is the start page. A link to an old `doc/<name>.md` path must change to the new folder.
* Documentation: sort `doc/` into topic folders; `doc/README.md` is the start page, and a link to an old `doc/<name>.md` path must change. The Build, E800 driver and Run guides give only the steps of a new install; the other parts go to `build_advanced.md`, `e800_legacy.md`, `troubleshooting.md`, `i226.md` and `features/ptp.md`
* ice: default to driver version 2.7.6, built as released with no MTL patches; versions before 2.7.6 keep their `patches/ice_drv` series
* nicctl.sh: give each VF of an ice PF a 512-entry RSS LUT, so that it can have more than 16 queue pairs; `vf_rss_lut` does so for existing VFs
* dev: warn when a port gets fewer queues than it asks for
* st40: carry SMPTE ST 2110-41 Fast Metadata as an opt-in ST40 mode (`ST40_TX_FLAG_FAST_METADATA`/`ST40_RX_FLAG_FAST_METADATA`); add ABI fields `fmd_dit`/`fmd_k_bit` to `st40_tx_ops`; remove RxTxApp `"fastmetadata"` groups and `--*fmd*` options; share one 180-session scheduler limit between ANC and Fast Metadata (previously 180 each)
* st40p: add `ST40P_TX_FLAG_FAST_METADATA` and `ST40P_RX_FLAG_FAST_METADATA`; ST40 RX frame level now accepts fast metadata and delivers each data item as its own frame; add ABI fields `fmd_dit`/`fmd_k_bit` to `st40p_tx_ops`, `st40_frame_info` and `st40_rx_frame_meta`
* GStreamer: add fast metadata to `mtl_st40p_tx` (`tx-fast-metadata`, `tx-fmd-dit`, `tx-fmd-k-bit`) and `mtl_st40p_rx` (`rx-fast-metadata`); `mtl_st40p_rx` with no `payload-type` now receives only payload type 113, or 115 with fast metadata
* FFmpeg 7.0: add the `mtl_st40p` device for ST 2110-40 ancillary data and ST 2110-41 fast metadata
* st40: add `ST40_FMD_MAX_ITEM_BYTES` (1436), the largest fast metadata data item of one packet
* GStreamer, FFmpeg 7.0: `mtl_st40p_tx` and the `mtl_st40p` muxer refuse a fast metadata buffer above `ST40_FMD_MAX_ITEM_BYTES` instead of cutting it into data items with no Segment Data Offset; `mtl_st40p_tx` also refuses a `max-combined-udw-size` above it with `tx-fast-metadata`
* st40 TX: when the R mbuf alloc of a frame level redundant session fails, the retry sends the frame with the same RTP seq, instead of a one-packet seq gap on both ports
* st40: add `ST40_TX_FLAG_FMD_KEEP_ALIVE` and `ST40P_TX_FLAG_FMD_KEEP_ALIVE`: a frame level fast metadata session sends a zero-item packet when no frame packet goes out, less than 400 ms after the last packet (ST 2110-41 asks for 500 ms); add ABI field `stat_fmd_keep_alive` to `st40_tx_user_stats`, so an app that reads the ST40 TX stats needs a rebuild
* st40: `st40_tx_update_destination()` and `st40p_tx_update_destination()` no longer restart the RTP seq at 0; the fast metadata RX dropped the next items as old packets
* GStreamer: `mtl_st40p_tx` gives a frame back with `st40p_tx_put_frame_abort()` when `st40p_tx_put_frame()` fails, so the frame no longer stays with the element
* st40 RX: with fast metadata, `seq_lost` of a data item counts only the RTP seqs skipped past the highest seq received, so a reorder counts a gap once; a late (out of order) item sets `seq_discont` with `seq_lost` 0; RxTxApp resyncs its fast metadata check after a failed compare
* st40 RX: add ABI field `stat_pkts_fmd_sender_fault` to `st40_rx_user_stats`: fast metadata packets with marker 1, a payload type out of 96-127 (when ops `payload_type` is 0) or a reserved Data Item Type; the items are still delivered; an app that reads the ST40 RX stats needs a rebuild
* st40 RX: add ABI fields `stat_pkts_fmd_parse_err` and `stat_fmd_items_dropped` to `st40_rx_user_stats`, which only the log had; an app that reads the ST40 RX stats needs a rebuild
* lcore: an lcore ID is the CPU ID again, so processes on different CPUs no longer claim the same lcore: build DPDK with `max_lcores` = build host CPUs (at least 128, at most 1024) or `DPDK_MAX_LCORES` (26.07.92_mtl_) and pass `--remap-lcore-ids` only on a host with more CPUs than `RTE_MAX_LCORE`, MtlManager hands out CPUs up to 1023; do not run MTL 26.09 or earlier on the same host

## Changelog for 26.09

* DPDK: add support for DPDK 26.03 and 26.07
* ice: add support for driver version 2.5.4, 2.6.6, and 2.6.7; iavf: add support for 4.13.35
* e830: add TX time launch support for TSN pacing
* Add the Intel I226-V run guide (DPDK and AF_XDP flows) and an I225 CI leg
* Add a global flag that lets ports be down at initialization time, also in GStreamer
* st20p: add st20p_tx_notify_ext_frame_done for a safe ext_frame lifecycle
* TX pipelines: add late-frame drop, and a late-frame check in st20p
* st40p: add interlace auto-detection on RX; add st40p support to RxTxApp
* st40: add RFC 8331 encode and decode helpers
* Stats: add per-port RX stats with reorder and duplicate counters, and frame-level counters
* RTCP: bound NACK parsing and retransmit work; count invalid RTCP packets per drop reason
* FFmpeg: add 12-bit and UYVY pixel formats, PTP AVOptions, and p2-p7 NIC AVOptions
* Add the CPU isolation guide and scripts, and the set_tai_offset tool
* Add the MTL with MXL ecosystem bridge
* Remove the deprecated user-space UDP stack and the deprecated gst_mtl_st40_rx plugin
* Documentation: add the acceptance test, isolation, stats, fuzzing, and GStreamer guides to the site
* General bugfixes and stability improvements

## Changelog for 26.01

* DPDK: add support for DPDK 25.03, 25.07, and 25.11
* st40: promote ST40 pipeline API out of experimental tree with full RX/TX support
* st40: add split-packet and interlaced mode for ancillary data
* st40: add RX timestamp to st40_frame_info
* st30: add RX timestamp to st30_frame
* st20/st30/st40: add TX_FLAG_EXACT_USER_PACING for precise user-controlled pacing
* st20p: add ST20P_TX_FLAG_DROP_WHEN_LATE to fix buffer overflow in case of epoch drops
* st20: Change ST2022-7 stream class from D to A; update packet detection and slot allocation
* GStreamer: add ST40 RX plugin, DMA offload, zero-copy for ST20, PTP/redundant support
* FFmpeg: add redundant mode support
* Add unified stats retrieval API
* ice: add support for driver version 1.16.3, and 2.2.8
* Add support for e830 NIC
* Remove RDMA and Intel Media SDK support
* General bugfixes and stability improvements

## Changelog for 25.02

* Add plugins for GStreamer audio video and ancillary data
* Add experimental st40 tx pipeline mode
* Correct the implementation of flow rules in DPDK
* Add Sphinx documentation
* General code improvements and optimizations

## Changelog for 24.09

* ice: update driver to 1.14.9
* st2110/20: add force NUMA option support on session level, see ST20_TX_FLAG_FORCE_NUMA/ST20_RX_FLAG_FORCE_NUMA
* st2110/30: add force NUMA option support on session level, see ST30_TX_FLAG_FORCE_NUMA/ST30_RX_FLAG_FORCE_NUMA
* ffmpeg: fix RX side dropping frames at the beginning of the session with st20/st22/st30.
* st22: fix last frame dropping in TX. Ensure that last frame status changed to FREE.
* DPDK: optimizing memory pool size.
* manager: fix docker build.
* ffmpeg: improve unicast initialization, reduce amount of dropping frames in the beginning of the session.
* ixgbe: add driver support. Tested on 10-Gigabit X540-AT2 (1528) and Intel 10G X550T (1563).
* sch/tasklet: fix API correct NUMA assigned when `mtl_sch_create` is used.
* sch/tasklet: fix segfault when lcore out of `RTE_MAX_LCORE` assigned.
* app: add new video formats to sample app - YUV_420_16bit, YUV_422_8BIT, YUV_444_8bit, YUV_444_16bit.
* RTP: fix checking for valid payload type.
* st30: add `fifo_size` parameter parsing from user.
* st41: add `St2110-41` format for 'Fast Metadata Framework' standard.
* ffmpeg: add support of `44100` rate for `st30` format.
* ffmpeg: add support for v7.0 version
* st22: fix correct NUMA assigned `socket_id` with pipeline when creating a new session.
* GPU: add support for GPU direct buffers in ST2110/20. See `app/sample/gpu_direct` for usage.
* ffmpeg: add support for GPU buffers.

## Changelog for 24.06

* DPDK: upgrade DPDK version to 23.11.
* st22: add interlaced support.
* log: add custom log printer, see mtl_set_log_printer.
* rx/timing_parser: add timing_parser stat report for RX video, `--rx_timing_parser` in RxTxApp to enable.
* pipeline: add block get mode support, see `ST20P_TX_FLAG_BLOCK_GET`/`ST20P_RX_FLAG_BLOCK_GET`/`ST22P_TX_FLAG_BLOCK_GET`/`ST22P_RX_FLAG_BLOCK_GET`.
* rx/timing_parser: add support to export the timing_parser to app, see `app/sample/rx_st20p_timing_parser_sample.c` for usage.
* st40: add interlaced support.
* cvt: add st20_rfc4175_422be10_to_yuv422p8 with avx512
* backend: add XDP based backend, see doc/experimental/xdp.md.
* manager: add a daemon server for privileged control management, see manager/README.md.
* backend/xdp: add UDP port filter XDP program for splitting data path traffic.
* ice: update driver to 1.13.7
* rx/timing_parser: add timing_parser for audio, see `ST30_RX_FLAG_TIMING_PARSER_STAT` and `ST30_RX_FLAG_TIMING_PARSER_META`
* tools/ebpf: add lcore_monitor to monitor the lcore status for debug usage
* tools/ebpf: add udp_monitor to sniff all UDP streaming on the network
* usdt: add eBPF based User Statically-Defined Tracing (USDT) probes support, see `doc/debugging/usdt.md`
* multicast: add MTL_FLAG_NO_MULTICAST option
* st30p: add get/put support for audio, detail see `include/st30_pipeline_api.h`
* ffmpeg: add audio plugin support

## Changelog for 23.12

* log: add log to file support, see mtl_openlog_stream.
* DPDK: upgrade DPDK version to 23.07.
* virtio_user: add virtio_user support for exception path, deprecate kni.
* st22p/tx: add external frame support, see ST22P_TX_FLAG_EXT_FRAME.
* backend: add kernel socket based backend, see doc/experimental/kernel_socket.md.
* DPDK pmd: add AF_PACKET PMD support, see doc/experimental/af_packet.md.
* st22p/rx: add external frame support, see ST22P_RX_FLAG_EXT_FRAME.
* ptp: add user callback for ptp sync message. See ptp_sync_notify in struct mtl_init_params.
* api: add arp timeout parameter support for st2110 unicast address. See arp_timeout_s in struct mtl_init_params.
* st2110/tx: fix RTP passthrough interface support when PMD doesn't support multi segment mbuf.
* st2110/tx: fix redundant when PMD doesn't support multi segment mbuf.
* backend/kernel: add multi thread support for both TX and RX.
* convert: add interlace support.
* rtcp: add retransmit packet support for st20 sessions, see STxx_RX_FLAG_ENABLE_RTCP.
* st2110: add ssrc support.
* rss: add multi-core support.
* log: default add time info print, and a API `mtl_set_log_prefix_formatter` to customize the log prefix formatter.
* lcore: add `LcoreMgr` tools to manage the inactive lcore status. See doc/lcore.md
* ice: update driver to 1.12.7

## Changelog for 23.08

* lib: add DHCP client implementation.
* ice: update driver to 1.11.14
* udp: add LD_PRELOAD to support no-code change deployment, see doc/udp.md
* udp: add select/epoll/send_msg/recvmsg support.
* ecosystem/ffmpeg: add output support.
* rss: add shared mode support, see mt_shared_rss.h
* st/video: add multi_src_port support.
* sample: add hdr split with gpu direct, see app/sample/ext_frame/rx_st20p_hdr_split_gpu_direct.c
* api/ops: add udp_src_port configuration
* build: disable Werror for debug build.
* tx/st30: separate build and pacing stage.
* tx/pacing: add epoch drop/onward stat.
* tx/st2110: add epoch information in stxx_tx_frame_meta for get_next_frame callback.
* DPDK: upgrade DPDK version to latest 23.03
* Windows: add MSYS2 build guide and CI
* vm: add Windows guest OS support, see doc/platforms/windows_vm.md.
* rx/video: add fpt(first packet time to epoch) in struct st20_rx_frame_meta.
* st20p: add interlace format support, refer to tests/script/loop_json/st20p_2v_1080i50.json
* CI: add ossf scorecard support.
* gtest: support run with AWS ena driver.
* dhcp: set proto to dhcp in interfaces segment of JSON to enable DHCP.
* rx/video: support out of sequence for both first and last(marker) packet.
* udp: add gso(general segment offload) for tx
* udp: add reuse port support.
* udp: add fork support
* Windows: add MSVC sample build, refer to app/sample/msvc/imtl_sample.
* audio: improve max density per process to 750 for both tx and rx by shared queue and no_tx_chain.
* ptp: add tsc time source support for VF.
* doc: use vf mode as default for E810 nic.
* tx/st20: improve the pacing profile accuracy.

## Changelog for 23.04

* DPDK: upgrade DPDK version to latest 22.11 for both Windows and Linux.
* ptp: add pi controller and software frequency adjust to improve the accuracy to ~100ns.
* mtl_init_params: add gateway and netmask support for wan.
* udp: introduce a highly efficient udp stack support, see mudp_api.h
* udp: add POSIX socket compatible(file descriptor) API support, see mudp_sockfd_api.h
* udp: add sample code, see app/udp
* arp: add zero timeout support for UDP stack.
* mtl_init_params: add multi port support, user can initial MTL instance with up to 8 ports. See tests/script/multi_port_json/ for how to use from RxTxApp.
* sch/tasklet: add runtime unregister support.
* udp: add lcore daemon mode support for rx, see MTL_FLAG_UDP_LCORE.
* dev: add rss mode support for rx queue in case no rte_flow available.
* st2110/rx: add rss queue mode support
* st2110/tx/video: add tx no chain mode support
* st2110/tx/video: enable IOVA PA mode in 2M huge page environment
* sample/pipeline: add SQD split and merge sample
* sample/pipeline: add downscale sample
* sample/pipeline: add 2si-down sample
* CSC: add rfc4175 422be12 to le/planar avx512 version
* AWS: add ENA running guide, see aws.md for detail

## Changelog for 22.12

* tasklet: add thread and sleep option for core usage, see ST_FLAG_TASKLET_THREAD and ST_FLAG_TASKLET_SLEEP.
* tx: add user timestamp control, see ST20_TX_FLAG_USER_TIMESTAMP/ST30_TX_FLAG_USER_TIMESTAMP/ST40_TX_FLAG_USER_TIMESTAMP.
* rx/video: add dual core redundant mode support. See st20_redundant_api.h for detail. Header split only support this dual core redundant mode.
* lib/log: add notice level log, see ST_LOG_LEVEL_NOTICE.
* build: add clang support. See "Build with clang" section in build.md.
* tx: add user pacing control, see ST20_TX_FLAG_USER_PACING, ST30_TX_FLAG_USER_PACING, ST40_TX_FLAG_USER_PACING.
* video: add notify_vsync callback which happened when epoch time change to a new frame, vsync period is same to fps. See notify_vsync parameter in the session create ops for detail.
* csc: add y210 format support, y210 is the format for GPU 10bit yuv422 layout.
* sch/tasklet: enhance sleep feature with timer based sleep and user control.
* build: add AddressSanitizer(aka ASan) support, see asan.md
* fps: add full fps support, see README.md.
* plugin: implement OBS Studio source plugin, support UYVY/NV12/I420 formats.
* ext frame: add external frame support, see doc/features/external_frame.md.
* build: rename package name to mtl, also API naming prefix to mtl_xxx.
* st20p: add YUV_422_12bit YUV_444_10bit YUV_444_12bit RGB_10bit RGB_12bit support.
* plugin: add ffmpeg support with MTL package, see plugins/ffmpeg_plugin/.
* st20p: add packet level convert mode, see ST20P_RX_FLAG_PKT_CONVERT.
* arp: cache the results to a table, the second arp request can use the history results directly.
* st20p: add plane and linesize support, see struct st_frame.
* st20p: add st_frame_convert API which both the source and destination are st_frame.
* sample: add MSDK encode sample with MTL source, see app/msdk.

## Changelog for 22.09

* License: update to BSD-3
* DPDK: update DPDK to v22.07
* ice: update driver to 1.9.11
* vf: add SRIOV based virtual NIC support, see vf.md.
* vm: add SRIOV+KVM based virtualization support, see vm.md.
* CSC: Color format SIMD convert API from CPU little endian format to RFC4175 YUV422 10bit BE, see st_convert_api.h.
* AF_XDP: introduce AF_XDP PMD experimental support, see af_xdp.md.
* pipeline: introduce pipeline friendly API for both st20 tx and rx, see st_pipeline_api.h for detail.
* iova: add map/unmap support for IO device, see st_dma_map and st_dma_unmap.
* Header split: introduce hdr split offload experimental support, see header_split.md.
* Ext frame: external frame mode to support user allocated memory, see st20_ext_frame and ST20_TX_FLAG_EXT_FRAME/ST20P_TX_FLAG_EXT_FRAME.
* st30: support 250us, 333us, and 4ms packet time.
* Windows: support DSA for rx offload.
* Windows: add TAP driver support.
* API: change st20_frame_meta to st20_rx_frame_meta, also add st20_tx_frame_meta for get_next_frame of st20 tx.
* API: change st_frame_meta to st_frame, also change the callback arg of st20p.notify_frame_done from (void*) to struct (st_frame*).
* plugin: add Media Transport Library as a plugin to OBS, only rx path now.
* fps: add 120(119.88) fps support, see ST_FPS_P119_88.

## Changelog for 22.06

* User frame mode with uframe_pg_callback for rx video session.
* Color format SIMD convert API between RFC4175 YUV422 10bit BE and other LE format, see st_convert_api.h.
* SIMD build and runtime framework.
* Migration suppport for tx/rx video session if the cpu lcore usage is too busy, see ST_FLAG_TX_VIDEO_MIGRATE/ST_FLAG_RX_VIDEO_MIGRATE.
* DMA/DSA helper on SIMD convert API to reduce LLC usage for 4K/8K resolution, see st_convert_api.h.
* Format auto detect for rx video session, see ST20_RX_FLAG_AUTO_DETECT.
* rx: add payload type check in the hdr sanity inspection.
* st22: add frame mode support for tx and rx.
* st22: add pipeline mode support for both tx and rx, see st_pipeline_api.h for the API, tx_st22_pipeline_sample.c/rx_st22_pipeline_sample.c for the sample code.
* st22: add encode/decode plugin sample code, see jpegxs_plugin_sample.c for the sample and kahawai.json for the plugin so config.
* app: json config support for st22 pipeline mode.
* tx/st20: runtime session create/free features, adding runtime ratelimit support.
* st30: support 125us and 80us in audio pacing

## Changelog for Beta 22.04

* Enabled field mode to support 1080i,PAL,NTSC with narrow pacing.
* Mempool usage optimization for both TX/RX, each TX session has dedicated mempool, one mempool for each RX queue. It also improve LLC affinity extremely.
* DMA offload support for RX video, lcore usage reduced.
* DPDK 21.11 support.
* VF pass all GTest tests.
* Support for 25fps.
* Enhanced algorithm with noise filter for video pacing profiling and TSC freq calibration.
* Fix check sum calculation(rf1071) for multicast report message.
* RX video slice mode support for low latency.
* TX video slice mode support for low latency.
* DMA(copy/fill) user API support, st_udma_xxx.
* PCAP dump API support for RX video session.
* Support for yuv444 8, 10, 12, 16 bit.

## Changelog for V0.7.1

* Dynamic IP address change support for RX video session.
* Provide metadata info in the RX callback.
* Full audio channels support.
* GPM(general packet mode) and BPM(block packet mode) support for TX.
* 8K resolution support for both TX and RX.
* More automatic test cases coverage, 144 Gtest items totally.
* Add rtp path sample code.
* Add ST2110-22 sample code.

## Changelog for first version V0.7.0

* First version with new design based on DPDK 21.08.
