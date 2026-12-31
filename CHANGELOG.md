# Changelog

* deprecation notice: the calls `st20p_*`, `st22p_*`, `st30p_*`, `st40p_*` and the session calls `st20_*`, `st22_*`, `st30_*`, `st40_*` will be deprecated in the next release. Use `mtl_session.h` for new programs; `doc/guide/from_old_api.md` tells how to move. No date for a removal is set
* sample: the samples of the old API are removed. The samples of `mtl_session.h` in `app/sample/session/` take their place; release v26.09 has the old ones
* experimental: `mtl_session.h`: `mtl_open()` starts MTL from one line of text such as `kernel:lo`, and one session type sends and receives video, compressed video, audio and ancillary data (`mtl_session_create()`, `mtl_frame_acquire()`, `mtl_frame_submit()`, `mtl_frame_release()`); samples in `app/sample/session/`, and a guide in `doc/guide/`
* experimental: `mtl_session.h`: a frame has a media time, and MTL sends it `delay_ns` later or says that it was too late, and refuses it more than 0.9 s before (`-ERANGE`)
* experimental: `mtl_session.h`: `mtl_session_stop()` ends all waits and may be called in a signal handler, `mtl_session_drain()` waits for the last frames, and `mtl_session_check()` says in bits, counters and one line of text whether all is well; `mtl_time.h` calculates frame and sample times
* the formats that all APIs share are in the new header `st_types.h`. The old headers include it, so nothing changes for a program; `mtl_session.h` includes no old header
* experimental: `mtl_uninit()` and `mtl_close()` return `-EBUSY` while a session of `mtl_session.h` is there
* experimental: `mtl_open()` runs on `CLOCK_TAI`, not on the UTC system clock
* FFmpeg: experimental devices `mtl_session_video`, `mtl_session_compressed` and `mtl_session_audio` with `mtl_session.h`, only for FFmpeg 7.0, beside the old devices and with their options; `ecosystem/ffmpeg_plugin/README.md` section 6 lists what differs. With an MTL that has no `mtl_session.h`, or an old one, FFmpeg gets only the old devices
* st40 RX: a frame that lost its first packets is `ST_FRAME_STATUS_CORRUPTED` and `seq_lost` counts them, if it starts one frame distance after the frame before, or if the packets found no free frame; `seq_discont` is also true if the end of a frame is missing
* manager: an instance can give back only the lcores that it took; before, a second release of an lcore could free the one that another instance got in between
* MtlManager that runs but does not answer: `mtl_init()` fails after 10 s for the connection and 10 s for the answer, as it could take an lcore in use; later requests, as in a session create, fail after 10 s, and the next ones at once until it answers again. Before, they waited forever. After a restart of the manager, restart the application
* MtlManager: an application that exits before its answer no longer ends the manager, a manager that exits during an AF_XDP request no longer crashes the application, and requests of several threads no longer get each other's answer
* `MTL_FLAG_SHARED_TX_QUEUE`: the free of a video session with the link down waits for a `notify_frame_done` that another session's burst runs; before, that callback used freed memory
* TX queue recovery: packets are no longer freed twice, with a shared TX queue by a burst at the same time, and on iavf, ice and i40e with DPDK 26.07 by the cleanup of the driver
* st20p/st22p/st30p/st40p TX: the free of a session on a port that sends nothing ends after about 1.1 s plus a frame time; before, it took 1 s for each frame that waited. As long as frames go out, it still waits for all of them. `mtl_abort()` ends the wait of all TX frees at once, and the frames left are dropped
* ARP: with more than 60 unicast addresses on a port, a session could get the MAC of another host and send to it; an address that a session waits for now keeps its place in the table, which has 256 entries. An address without an answer is no longer asked for after the wait
* session create and `*_update_destination()` / `*_update_source()`: a wait for ARP no longer blocks the create and free of other sessions, nor stops the session that is updated; after an update without an ARP answer the session goes on with its old address
* session create, kernel port: ends after `arp_timeout_s` (default 60 s) also when the ARP request can not be sent, as with no route or a broadcast address; before, it never returned. `mtl_abort()` ends it too. The log names the address and the reason
* st20/st22/st30/st40 TX: `*_tx_free()` first sends the frames that the session took, each at its time, at most about 1.1 s plus a frame time; before, the last packets were lost. Its callbacks run meanwhile: hold no lock that they take during the free, or it never returns. The pipeline frees also let a converter or encoder plugin finish the frames put
* st30/st40 TX: `*_tx_free()` and the pipeline frees return `-EBUSY` in any callback on the session's scheduler, as st20 and st22 do. Before, a free in its own callback hung the scheduler; a free in another session's callback worked and must now move to another thread
* st20/st22 RX: a receiver takes a video stream back in about two frames when its RTP timestamps step back, as after a restart of the sender, instead of dropping it for as long as the step, up to 6.6 hours. With two ports the step must be more than 500 ms plus the path difference and about three frames, as one path may be that much longer; a smaller one lasts as long as the step
* st20/st22 RX: the packets of a frame that found no free buffer count in `stat_pkts_no_slot` and `err_packets` of the port, no longer as redundant and good packets. ST20p counts such a frame in `stat_frames_dropped`
* st40 RX: a frame with a damaged ANC packet, more ANC data than fits, a lost end or a gap of 64 packets or more is `ST_FRAME_STATUS_CORRUPTED`, no longer `COMPLETE`. With two ports, a frame that lacks a packet at its marker waits for the other port, until the next frame starts or for 50 ms at most, and is delivered whole
* st22 RX: `stat_pkts_unrecovered`, `stat_lost_packets` and `lost_packets` no longer count too few packets for an incomplete frame, so they can grow faster. The count is exact if the last packet of the frame arrived, else a guess from the frame before
* st30/st40 RX: a receiver follows a sender that starts again with older RTP timestamps or packet numbers, also when one ST 2022-7 path is dead. A burst of old packets no longer takes the stream back
* st20 RX timing parser: packets lost in the first frames no longer stop the receiver for good
* st30/st40 TX: on a kernel socket port each session has its own socket, so a destination that the kernel refuses, as with a firewall rule, no longer stops the other sessions. This is one more file descriptor for each session and port: raise `ulimit -n` for hundreds of sessions
* st20/st22/st30/st40 TX: a kernel port whose interface is down or has no carrier counts as no link: its packets are dropped at their time, the other port goes on, and it sends again by itself. A packet that the kernel refuses, as with a firewall rule, is dropped at once, with `ST_EVENT_RECOVERY_ERROR`, no longer `ST_EVENT_FATAL_ERROR`
* st40 TX: a frame that the packet builder refuses, as with ANC data over one packet, is told as `ST_FRAME_STATUS_DROPPED`, and st40p counts it in `stat_frames_dropped`, not in `stat_frames_sent`
* st30/st40 TX: a hung TX queue is noticed on each kind of queue, and one lost queue no longer stops the other port. With a hung queue `get_frame` no longer times out: watch for `ST_FRAME_STATUS_DROPPED`, `stat_frames_dropped`, or the new last field `notify_event` of the ops, read with the new flag `NOTIFY_EVENT` of `ST30_TX`, `ST30P_TX`, `ST40_TX` or `ST40P_TX`
* st30/st40 TX: with no link on a port its packets are dropped at their time on each kind of TX queue: the other port goes on, and nothing leaves in a late burst. A frame that no port sent is told as `ST_FRAME_STATUS_DROPPED`, in the new last field `status` of the TX frame meta, and st30p and st40p count it in `stat_frames_dropped`: `stat_frames_sent` stands still in an outage
* st20/st22 TX: `notify_frame_done` gets `ST_FRAME_STATUS_DROPPED` for a frame that no session port sent whole, as with no link on any port, also in the new last field `status` of the st20 and st22 TX frame meta. st20p counts it in `stat_frames_dropped`: `stat_frames_sent` stands still in an outage. A frame that left on one of two ports is sent
* manager: the native AF_XDP backend runs without root: MtlManager needs only `CAP_NET_ADMIN` and `CAP_BPF`, see `manager/README.md`. It finds `mtl.xdp.o` in its own install prefix, and its fallback to skb mode works. A packet to a UDP port of MTL on a queue with no AF_XDP socket is dropped, no longer given to the kernel
* dev: the environment variable `MTL_LCORE_ARGUMENT` gives the `lcores` of an application that sets none; its lowest lcore is the main lcore, and `mtl_init` fails on an invalid list. Without a free lcore of the list on the NUMA node of a DPDK port, the creation of the scheduler or the session fails; only a kernel port can use another node
* convert: AVX-512 VBMI2 converters between 4:4:4 RFC 4175 and `yuv444p10le`, `gbrp10le`, `yuv444p12le` and `gbrp12le`, about 2 times as fast as the scalar code on an 8K frame
* script: `tests/tools/isolate/isolate.sh` is removed: set `isolcpus=` and `nohz_full=` on the kernel command-line, and `MTL_LCORE_ARGUMENT`
* experimental: `ecosystem/gstreamer_plugin/session/`: a second GStreamer plugin, with the elements `mtl_session_video_tx`/`_rx`, `mtl_session_audio_tx`/`_rx` and `mtl_session_anc_tx`/`_rx` on `mtl_session.h`. They cannot run in one program with the older elements
* DPDK: 26.07 patch 0019: stopping a TSN-paced ice port that does not own the device's shared PHC timer, as a second PF beside a first on the kernel ice driver, no longer stops that timer for the other PFs and the kernel; rebuild DPDK (26.07.98_mtl_)
* dev: only auto `pacing` falls back to tsc; an explicit way MTL cannot pace fails `mtl_init` or the session create: shared TX queues with a way but tsc, ptp with neither `MTL_FLAG_PTP_ENABLE` nor `ptp_get_time_fn` or with `MTL_FLAG_PTP_SOURCE_TSC`, tsn without HW timesync or a TX queue on any port, rl on st22 frames, after a failed queue rate or training (SD on a VF), audio rl at 2 ms or more
* dev: with TSN pacing, a port with no `tx_queues_cnt`, in an instance without the deprecated `tx_sessions_cnt_max`, paces with tsc from the start, so it arms no launch time, needs no PTP and gets a tsc port's TX ring; an RX-only VF, which failed `mtl_init` with -EINVAL, can sit beside a TSN TX PF; a video TX session on such a port, as on a padded iavf queue, fails to create instead of pacing tsc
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
* nicctl.sh: give each VF of an ice PF a 512-entry RSS LUT, so that it can have more than 16 queue pairs
* dev: warn when a port gets fewer queues than it asks for
* st40: carry SMPTE ST 2110-41 Fast Metadata as an opt-in ST40 mode (`ST40_TX_FLAG_FAST_METADATA`/`ST40_RX_FLAG_FAST_METADATA`); add ABI fields `fmd_dit`/`fmd_k_bit` to `st40_tx_ops`; remove RxTxApp `"fastmetadata"` groups and `--*fmd*` options; share one 180-session scheduler limit between ANC and Fast Metadata (previously 180 each)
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
* vm: add Windows guest OS support, see vm_WIN.md.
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
