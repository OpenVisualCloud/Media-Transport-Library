# Test Plan

This plan lists the features of MTL and the tests of each feature. Each test is a filter that runs only the tests of the feature.

| Label | Binary or tool | The value is |
| --- | --- | --- |
| `UnitTest` | `build_unit/tests/unit/UnitTest` | a `--gtest_filter` value |
| `KahawaiTest` | `build/tests/KahawaiTest` | a `--gtest_filter` value |
| `pytest` | pytest in `tests/acceptance/` | a node ID or a directory, and an optional `-k` expression |

A gtest filter is a list of patterns with `:` between them. `*` matches each string. The patterns after `-` leave cases out. Two lines with the same label are two filters: run each one.

```bash
build_unit/tests/unit/UnitTest --gtest_filter='St20TxRlWarmUpTest.*'
build/tests/KahawaiTest --nic=e810 --port_list=<VF>,<VF> --gtest_filter='NoCtxTest.st20p_rl_*'
cd tests/acceptance && pytest 'tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_load' -k rl
```

KahawaiTest selects the setup of each case from the card (see [the support contract](integration.md#the-support-contract)). The build and the run of each tier: [unit](../development/unit_quickstart.md), [integration](../development/integration_quickstart.md), [acceptance](../development/acceptance_quickstart.md).

A feature with no filter has no test.

## Instance: start and ports

The parameters of `mtl_init()` and the ports of an instance.

### Init parameters

`mtl_init()` checks the parameters. It refuses a missing port, a bad PCI address, a bad IP address, and a port count above `MTL_PORT_MAX`.

```text
UnitTest     MtlInitParams.*:MtDevEalArgvTest.*:MtDevDevargsTest.*:MtDevEalPmdDirTest.*
KahawaiTest  Main.init_expect_fail:Main.re_init_fail
```

### Start and stop

`mtl_start()` and `mtl_stop()` start and stop the device. A second call does nothing. With `MTL_FLAG_DEV_AUTO_START_STOP`, `mtl_init()` starts the device.

```text
KahawaiTest  Main.start_*:Main.stop_*:Main.dev_started:NoCtxTest.init_mode_auto_start_stop_polarity
```

### Instance information

`mtl_get_fix_info()` and `mtl_get_var_info()` give the ports, the flags, the DMA count, and the lcore count. `mtl_rss_mode_get()`, `mtl_iova_mode_get()`, and `mtl_port_ip_info()` give the modes and the addresses of a port.

```text
KahawaiTest  Main.get_fix:Main.get_var:Main.mode_and_port_info_queries
```

### Port statistics

`mtl_get_port_stats()` gives the packet and byte counts of a port. `mtl_reset_port_stats()` sets them to zero.

```text
UnitTest     MtDevPortStatsTest.*
KahawaiTest  Main.port_stats_and_reset
```

### Port count

One instance opens 1 to `MTL_PORT_MAX` (8) ports. Each session uses one port, or two ports for ST 2022-7.

```text
UnitTest     MtlInitParams.NoPortIsRejected:MtlInitParams.MorePortsThanMtlPortMaxAreRejected
KahawaiTest  Main.init_expect_fail
pytest       tests/single/performance/test_4tx_4rx_4nics_8ports.py::test_perf_4tx_4rx_4nics_8ports
pytest       tests/single/performance/test_2tx_2rx_4nics_4ports.py::test_perf_2tx_2rx_4nics_4ports
pytest       tests/single/performance/test_4tx_4nics_4ports.py::test_perf_4tx_4nics_4ports
```

### PF ports

MTL drives the PF of an Intel E810 or E830 card directly, with no VF. The `pf_pair` setup of the `e830_pf` card runs these cases.

```text
KahawaiTest  NoCtxTest.*_pf_tsn_pacing
pytest       tests/single/backends/test_backends.py::test_backend_pf
pytest       tests/single/ptp/st20_interfaces_mix/test_st20_interfaces_mix_refactored.py::test_st20_interfaces_mix_refactored -k pf_tx_vf_rx
```

### VF reset

The PF driver can reset a VF. MTL then adds its flow rules again and goes on with the sessions.

```text
UnitTest     MtFlowIavfResetTest.*:MtFlowRetryTest.*:DpdkIavfPatch.*:EalIntrCallback.*
```

### TX and RX queue count

`tx_queues_cnt` and `rx_queues_cnt` set the queues of each port. The TX count and the RX count can differ.

```text
UnitTest     MtDevTxDescTest.*:*MtDevTxDescDefaultTest.*:*MtDevRxDescTest.*
UnitTest     *MtDevRxDescDriverTest.*:MtDevRxDescDefaultL3Test.*
KahawaiTest  NoCtxTest.init_*_queues*:NoCtxTest.uninit_rx_only_64_queues_is_fast:NoCtxTest.tx_queue_cnt_24
```

### Shared queues

With `MTL_FLAG_SHARED_TX_QUEUE` and `MTL_FLAG_SHARED_RX_QUEUE`, many sessions use one queue. A shared TX queue takes only the TSC and the auto pacing way.

```text
UnitTest     MtDevPacingTest.SharedTxq*:*St20TxDirectChainIneligibleTest.*/SharedTxQueue
```

### RSS mode

`rss_mode` (`MTL_RSS_MODE_L3`, `MTL_RSS_MODE_L3_L4`) spreads the RX packets over the queues by the IP header, or by the IP and UDP headers.

```text
UnitTest     MtDevRssRetaTest.*:*MtDevRxDescL3Test.*:*MtL3NodeShareTest.*:MtL3SizeTest.*
KahawaiTest  NoCtxTest.init_mode_*rss_l3*
pytest       tests/single/rss_mode/
pytest       tests/single/st20p/test_rss_mode.py::test_st20p_rss_mode
```

### IOVA mode

`iova_mode` (`MTL_IOVA_MODE_VA`, `MTL_IOVA_MODE_PA`) sets the addresses that the NIC and the DMA devices read. With PA, the DMA calls of the application give an error.

```text
UnitTest     St20TxFrameIovaTest.*:*St20TxDirectChainIneligibleTest.*/IovaPaCopiesIntoTheChain
KahawaiTest  NoCtxTest.init_mode_*iova_pa*:NoCtxTest.init_mode_pacing_*_va_*
```

### Mono pool

With `MTL_FLAG_TX_MONO_POOL` and `MTL_FLAG_RX_MONO_POOL`, all queues of a port use one packet pool.

```text
UnitTest     MtDevTxPoolTest.*:MtDevRxMonoPoolTest.*:*St20TxDirectChainIneligibleTest.*/MonoPool*
KahawaiTest  NoCtxTest.*mono_pool*
pytest       tests/single/st20p/test_mono_pool.py::test_st20p_mono_pool
```

### TX packet chain

MTL sends the payload of a video packet from the frame buffer, with no copy. `MTL_FLAG_TX_NO_CHAIN` turns this off and copies each payload.

```text
UnitTest     St20TxDirectChain*:*St20TxDirectChainIneligibleTest.*
KahawaiTest  NoCtxTest.init_mode_mono_pool_no_chain_sep_lcore:NoCtxTest.st40i_split_seq_gap_reports_loss
```

### SIMD level

`MTL_FLAG_RXTX_SIMD_512` sets the SIMD width of the DPDK RX and TX burst to 512 bit (AVX-512).

```text
UnitTest     Cvt.simd_level
KahawaiTest  NoCtxTest.init_mode_rxtx_simd_512
```

### Link down

A port can lose its link while sessions send. MTL drops the packets, counts them, and sends again when the link comes back.

```text
UnitTest     MtDevLinkPollTest.*:St20TxLinkDown*:St30TxLinkDown*:St20TxLinkLossBetweenFramesTest.*
UnitTest     St20TxRlLinkUpTest.*
```

### TX queue recovery

A TX queue can stop. MTL finds the stopped queue, flushes it, and gives the frames back to the session.

```text
UnitTest     St20TxQueueRecovery*:*St20TxQueueRecovery*:St20TxQueueStallTest.*:St20TxHangClockTest.*
```

### TX done and reclaim

MTL frees the sent packets of each TX queue and gives each frame back when the NIC sent its last packet.

```text
UnitTest     MtDevTxReclaimTest.*:MtDevTxFlushTest.*:*MtDevTxFlush*
UnitTest     MtDevTxDoneCleanupTest.*:*MtDevTxDoneCleanup*
```

## Instance: network backends

The data path of a port. Most cases use the DPDK PMD of a VF.

### Kernel socket

`MTL_PMD_KERNEL_SOCKET` sends and receives through a kernel socket (`kernel:<interface>`). KahawaiTest runs the `St20p` suite a second time on `kernel:lo` (setup `kernel_lo`).

```text
UnitTest     MtDpSocketTxTest.*:MtDpSocketRxTest.*:MtRxqNoFlowTest.KernelSocketRejectsMissingFlow
KahawaiTest  St20p.*-St20p.redundant_stats
pytest       tests/single/kernel_socket/
pytest       tests/single/backends/test_backends.py::test_backend_kernel_socket
```

### AF_XDP

`MTL_PMD_DPDK_AF_XDP` and `MTL_PMD_NATIVE_AF_XDP` use an AF_XDP socket of the kernel driver. `MTL_FLAG_AF_XDP_ZC_DISABLE` turns off the zero copy mode.

```text
UnitTest     *MtDevRxDescDriverTest.*/*af_xdp:*MtDevTxDescDefaultTest.*AfXdp*
pytest       tests/single/xdp/
pytest       tests/single/backends/test_backends.py::test_backend_af_xdp
pytest       tests/single/backends/test_backends.py::test_backend_af_xdp_zero_copy
```

### virtio-user

`MTL_FLAG_VIRTIO_USER` adds a virtio-user port as the exception path to the kernel. It needs `CAP_NET_ADMIN`.

```text
pytest       tests/single/backends/test_backends.py::test_backend_virtio_user
```

### PMD and kernel ports in one instance

One instance can open a DPDK port and a kernel socket port at the same time.

```text
pytest       tests/single/kernel_socket/pmd_kernel/
```

## Instance: time

### Built-in PTP

`MTL_FLAG_PTP_ENABLE` starts the PTP client of MTL on the port. The servo locks the time of MTL to the grandmaster.

```text
UnitTest     PiServoTest.*:PtpAdjustDeltaTest.*:PtpDeltaMathTest.*:PtpT3Test.*:PtpT3NoTxTimestampTest.*
UnitTest     PtpHeaderBounds.*:PtpRxqBounds.*:*PtpParseBounds.*:CniPtpBounds.*
pytest       tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_phc
pytest       tests/single/ptp/st20_interfaces_mix/test_st20_interfaces_mix_refactored.py::test_st20_interfaces_mix_refactored
```

### PTP time API

`mtl_ptp_read_time()` gives the PTP time. For 10 ms after a sync, it gives the time from the TSC and does not read the PTP source again. `mtl_ptp_read_time_raw()` always reads the PTP source.

```text
UnitTest     MtTscCalibration.*:Misc.TaiToMClk*:Misc.MClkToTai*
KahawaiTest  Misc.ptp
```

### User PTP time source

`ptp_get_time_fn` gives MTL the time of the application, for example of `phc2sys`. MTL keeps the hardware timestamps of the NIC.

```text
UnitTest     PtpUserSyncTest.*
```

### NIC hardware clock

MTL can read the PTP hardware clock of the NIC and stamp the packets with it.

```text
UnitTest     MtDevIxgbeTimesyncTest.*:MtDevIgcTest.*
KahawaiTest  NoCtxTest.init_mode_hw_ptp_clock
```

### PTP time step

The PTP time can step. The TX sessions find the new epoch and go on with no long gap.

```text
UnitTest     St20TxEpochTest.LargePtpStepResyncsInOneCall:St20TxEpochTest.*Onward*:St40TxPacingTest.*Onward*
KahawaiTest  NoCtxTest.st20p_tx_epoch_onward_recovers_after_ptp_step_*
```

## Instance: CPU, memory, and scheduler

### Lcores

MTL takes the lcores of its schedulers from `lcores` or from MtlManager. `mtl_get_lcore()` and `mtl_bind_to_lcore()` give lcores to the application.

```text
UnitTest     MtSchLcoreTest.*:MtSchLcoreShm.*:MtSchFilelock.*:MtlBindToLcoreTest.*:MtSchMempolicyTest.*
KahawaiTest  Main.lcore*:Main.bind_to_lcore
```

### MtlManager

MtlManager gives the lcores to each MTL process of the host. MTL goes on with no fault when MtlManager stops.

```text
UnitTest     MtInstanceManagerGoneTest.*
KahawaiTest  Misc.manager_probe
pytest       tests/single/manager/
```

### NUMA

MTL puts the memory and the lcores of a port on the NUMA node of the NIC. `MTL_FLAG_ALLOW_ACROSS_NUMA_CORE` lets it take an lcore of another node.

```text
KahawaiTest  Main.get_numa_id:Dma.auto_each_port:NoCtxTest.init_mode_migrate_quota_across_numa
```

### Hugepage memory

`mtl_hp_malloc()` and `mtl_hp_zmalloc()` give hugepage memory. `mtl_hp_virt2iova()` gives its IOVA.

```text
UnitTest     MtMempoolTest.*:StFrameCreateByMalloc.*
KahawaiTest  Misc.hp_*:Misc.page_size:Dma.hp_virt2iova_and_page_size
```

### Scheduler and tasklets

A scheduler runs the tasklets of the sessions on one lcore. `mtl_sch_create()` and `mtl_sch_register_tasklet()` let the application add schedulers and tasklets.

```text
UnitTest     MtSchLoopAvgTest.*:MtSchQuiescentTest.*:*MtSchQuiescentPassTest.*:MtAdminWakeTest.*
KahawaiTest  Sch.*
```

### Tasklet sleep

`MTL_FLAG_TASKLET_SLEEP` lets a scheduler sleep when its tasklets have no work.

```text
UnitTest     MtlSchEnableSleepTest.*
KahawaiTest  Sch.sleep_control:NoCtxTest.st20_tx_tasklet_sleep_idle_peer
```

### Scheduler thread options

`MTL_FLAG_TASKLET_THREAD` runs the schedulers as threads, not as DPDK lcores. `MTL_FLAG_CNI_THREAD` runs the control traffic on its own thread. `MTL_FLAG_RX_SEPARATE_VIDEO_LCORE` puts the RX video sessions on their own lcores.

```text
KahawaiTest  NoCtxTest.init_mode_cni_tasklet_thread_desc:NoCtxTest.init_mode_mono_pool_no_chain_sep_lcore
KahawaiTest  Sch.tasklet_runtime
```

### Scheduler quota

`data_quota_mbs_per_sch` sets the data rate that one scheduler takes. MTL adds a scheduler when the sessions need more.

```text
UnitTest     St20RxQuotaTest.*:St20RxQuotaTopUpTest.*:*St20RxQuotaHostTest.*
KahawaiTest  St20_rx.no_dma_*_sessions_per_sch:NoCtxTest.init_mode_migrate_quota_across_numa
```

### Session migration

`MTL_FLAG_TX_VIDEO_MIGRATE` and `MTL_FLAG_RX_VIDEO_MIGRATE` move a video session to another scheduler when its scheduler is busy.

```text
UnitTest     *MtAdminMigrate*:*St20TxSessionLockMigratedTest.*
KahawaiTest  NoCtxTest.init_mode_migrate_quota_across_numa
```

### SPR tuning

The st20p converters use non-temporal stores on Sapphire, Emerald, and Granite Rapids. `MTL_FLAG_SPR_TUNING_ON` uses them on each CPU, `MTL_FLAG_SPR_TUNING_OFF` on no CPU. `mtl_init()` refuses the two flags together.

```text
UnitTest     MtlInitParams.*SprTuning*:MtSprTuningInitTest.*:*MtSprTuningCpuTest.*:*MtSprTuningEaxTest.*
```

### Log

`mtl_set_log_level()` sets the log level. `mtl_set_log_printer()` and `mtl_openlog_stream()` send the log to the application.

```text
KahawaiTest  Misc.log_*:Misc.thread_setname
```

## Instance: network control

The control traffic of a port: ARP, IGMP, DHCP, and the UDP source port.

### ARP

MTL finds the MAC address of a unicast destination with ARP.

```text
UnitTest     CniArpBounds.*
```

### Multicast

MTL joins a multicast group with IGMP for each RX session. `MTL_FLAG_NO_MULTICAST` sends no join, for an SDN switch that sends the stream directly.

```text
UnitTest     CniIgmpBounds.*:CniRxNoInstance.*
pytest       tests/single/st20p/test_multicast.py::test_st20p_multicast
pytest       tests/single/st30p/test_st30p.py::test_st30p_multicast
pytest       tests/single/st40p/test_st40p.py::test_st40p_multicast_with_compliance
pytest       tests/dual/st20p/test_mode/test_multicast.py::test_multicast_dual
pytest       tests/dual/st30p/test_mode/test_multicast.py::test_multicast_dual
pytest       tests/dual/st40p/test_mode/test_mode.py::test_mode_dual
```

### DHCP

With `net_proto` set to `MTL_PROTO_DHCP`, MTL gets the IP address of the port from a DHCP server.

```text
UnitTest     CniDhcpBounds.*:*CniDhcpShortValue.*
```

### Control packet RX

The CNI path takes the control packets (ARP, IGMP, PTP, DHCP) out of the RX queues and checks each header.

```text
UnitTest     CniRxBounds.*
```

### UDP source port

`MTL_FLAG_MULTI_SRC_PORT` lets an ST 2110-20 TX session send from more than one UDP source port. `MTL_FLAG_RANDOM_SRC_PORT` selects a random source port.

```text
UnitTest     St20TxUpdateDestinationTest.*SourcePort*
KahawaiTest  NoCtxTest.init_mode_pacing_*_multi_src
```

## DMA

The DMA devices (`dma_dev_port`) that copy the RX video payload and the converted frames.

### DMA device lifecycle

`dma_dev_port` of the init parameters lists the DMA devices. `mtl_udma_create()` and `mtl_udma_free()` open and close a DMA device.

```text
KahawaiTest  Dma.create_*
pytest       tests/single/dma/test_dma.py::test_dma_setup_get
```

### DMA copy and fill

`mtl_udma_copy()` and `mtl_udma_fill()` copy and fill memory, with a sync or an async completion.

```text
KahawaiTest  Dma.copy*:Dma.fill*
```

### DMA memory map

`mtl_dma_map()` maps an application buffer for the DMA device. `mtl_dma_mem_alloc()` gives memory that is mapped.

```text
UnitTest     MtMapAddTest.*
KahawaiTest  Dma.map*:Dma.mem_*
```

### DMA auto

`MTL_FLAG_DMA_AUTO` finds a free DMA device (IOAT or DSA) on the NUMA node of each port.

```text
UnitTest     MtDmaAutoProbeTest.*:*MtDmaAutoIdTest.*
KahawaiTest  Dma.auto_each_port
pytest       tests/single/dma/test_dma.py::test_dma_auto_st20p
```

## TX pacing way

The pacing way (`pacing`, `ST21_TX_PACING_WAY_*`) sets how MTL puts each packet on the wire at its time.

### RL pacing

`ST21_TX_PACING_WAY_RL` paces the packets with the rate limiter of the NIC. MTL sends pad packets to keep the rate.

```text
UnitTest     *St20TxRlPlan*:*St20TxRlDrain*:*St20TxRlReclaim*:*St20TxRlRelease*
UnitTest     *St20TxRlAnchor*:*St20TxRlTail*
UnitTest     *St20TxRlPadSizeTest.*:*St20TxRlModelTest.*:*St20TxRlQueueAhead.*
UnitTest     *St20TxRlIdleCost.*:*St20TxRlStallContract.*
UnitTest     MtDevPacingTest.*Rl*:MtDevSetTxBpsTest.*:*MtDevSetTxBpsNoShaperTest.*
KahawaiTest  NoCtxTest.init_mode_pacing_rl_*
pytest       tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_load -k rl
pytest       tests/single/backends/test_backends.py::test_backend_pf -k rl
```

### RL pad training

Before the first frame, MTL measures the pad interval that keeps the rate limiter on the frame rate. A failed training gives a fixed interval.

```text
UnitTest     *St20TxRlTrain*:St20TxRlPreTrainTest.*:St20TxRlTrainingFallbackTest.*
UnitTest     St20TxRlPlanTest.UserPadIntervalHolds
```

### RL warm-up

MTL fills the rate limiter before the first packet of each frame, so that the first packet leaves at its time.

```text
UnitTest     St20TxRlWarmUpTest.*:St20TxRlFastClockTest.*:St20TxRlAbsorb.*:St20TxRlCatchUpBound.*
UnitTest     St20TxRlPlanArming.*:St20TxRlCachedPacingTest.*
```

### RL VRX limit

The RL transmitter counts each frame with a packet that can reach the receiver after its ST 2110-21 drain slot (`vrx_frames`). The statistics dump reports it as an error.

```text
UnitTest     *St20TxRlVrx*
KahawaiTest  NoCtxTest.st20p_redundant_1080p59_s8_equal_vrx_margin
```

### RL overload

More RL sessions than one scheduler can serve make the frames late. MTL writes a VRX warning and a fall-behind warning to the log.

```text
KahawaiTest  NoCtxTest.st20p_rl_staged_overload_is_loud
```

### RL to TSC fallback

When the NIC cannot give a rate limit, MTL uses TSC pacing. An SD format falls back to TSC too.

```text
UnitTest     MtDevPacingTest.AutoRlQueueRateLimitFailureFallsBackToTsc:MtDevPacingTest.IavfTmAutoRl*
KahawaiTest  NoCtxTest.st20p_tsc_pacing_after_rl_process_full_fps
pytest       tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_sd_downgrade
```

### TSC pacing

`ST21_TX_PACING_WAY_TSC` paces the packets with the CPU timestamp counter.

```text
UnitTest     *St20TxTrsPacingWays.*/Tsc:*St20TxNonRlUntouched.*
UnitTest     *St20TxFrameStampWayTest.*:MtDevPacingTest.*Tsc*
KahawaiTest  NoCtxTest.init_mode_pacing_tsc_*
KahawaiTest  NoCtxTest.st20p_tx_epoch_onward_recovers_after_ptp_step_tsc_pacing
pytest       tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_load -k tsc
pytest       tests/single/backends/test_backends.py::test_backend_pf -k tsc
```

### TSC narrow pacing

`ST21_TX_PACING_WAY_TSC_NARROW` sends each packet on its own, so that the stream fits the narrow sender type.

```text
UnitTest     *St20TxSessionVisitExplicitWayTest.*TscNarrow*:*St20TxTrsFuzz.*Narrow*
pytest       tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_x_pacing -k tsc_narrow
```

### TSN pacing

`ST21_TX_PACING_WAY_TSN` gives each packet a launch time, and the NIC sends it at that time. It needs a PF with TX timestamps (E830).

```text
UnitTest     *St20TxTrsPacingWays.*/Tsn:MtDevPacingTest.*Tsn*:MtlInitParams.*Tsn*:*MtDevTxFlushTsnTest.*
KahawaiTest  NoCtxTest.*_pf_tsn_pacing
pytest       tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_phc -k tsn
pytest       tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_tsn_rejected_without_txpp
```

### PTP pacing

`ST21_TX_PACING_WAY_PTP` paces the packets with the PTP time of the built-in PTP client.

```text
UnitTest     *St20TxTrsPacingWays.*/Ptp:MtDevPacingTest.ExplicitPtp*
pytest       tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_phc -k ptp
```

### Best effort pacing

`ST21_TX_PACING_WAY_BE` sends the packets with no pacing.

```text
UnitTest     *St20TxTrsPacingWays.*/Be:St20TxBePacing.*:MtDevPacingTest.IavfTmBe*
KahawaiTest  NoCtxTest.init_mode_pacing_be_rss_l3
```

### Auto pacing

`ST21_TX_PACING_WAY_AUTO` selects the pacing way from the NIC and the format.

```text
UnitTest     MtDevPacingTest.Auto*:St30TxPacingTest.AutoWithFourMsPtimePacesTsc
KahawaiTest  NoCtxTest.uninit_rx_only_64_queues_is_fast
pytest       tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_auto
```

### Audio pacing way

An ST 2110-30 session takes the RL, TSC, or auto pacing way. RL refuses a packet time of 4 ms, and auto selects TSC for it.

```text
UnitTest     St30TxPacingTest.Explicit*:St30TxPacingTest.Auto*:*St30TxRlProfilingTest.*:St30TxRlPadsTest.*
KahawaiTest  St30_tx.audio_pacing_ways
```

## ST 2110-21 timing

The time of the packets on the wire: ST 2110-21 for video, the epoch of each media type.

### Sender type: narrow, wide, linear

`pacing` of `st21_pacing` (`ST21_PACING_NARROW`, `ST21_PACING_WIDE`, `ST21_PACING_LINEAR`) sets the sender type of ST 2110-21.

```text
UnitTest     *St20TxRlVrxFaults.*:*St20TxRlVrxFaultRows.*:St20TxPreFillSnap.*
UnitTest     St20TxRlPlanTest.WidePacingHolds
KahawaiTest  NoCtxTest.st20p_default_timestamps*
pytest       tests/single/st20p/test_pacing.py::test_st20p_pacing
pytest       tests/dual/st20p/pacing/test_pacing.py::test_pacing_dual
pytest       tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_x_pacing
```

### Frame start time

The first packet of a frame leaves at the epoch plus the TRO of ST 2110-21. MTL counts a late frame and a frame that it drops.

```text
UnitTest     St20TxEpochTest.*:St20TxInterlacedFieldEpochTest.*:*St20TxExactEpochTest.*
UnitTest     St20TxFrameStampTest.*:StEpochTai.*
UnitTest     St20TxLead.*:*St20TxFrameBeginTest.*:*St20TxRoundBudget.*:*St20TxRoundLoads.*
KahawaiTest  NoCtxTest.st20p_default_timestamps*
pytest       tests/single/rx_timing/
```

### Packet spacing in the frame

MTL spreads the packets of a frame over the active time of the frame (TRS of ST 2110-21).

```text
UnitTest     *St20TxTrsPacingWays.*:*St20TxTrsFuzz.*:*St20TxTransmitterBoundaryTest.*
KahawaiTest  NoCtxTest.st20p_tx_packets_are_spread_over_frame_pf_tsn_pacing
```

### RX timing parser

`ST20_RX_FLAG_TIMING_PARSER_STAT` and `ST20_RX_FLAG_TIMING_PARSER_META` measure the ST 2110-21 values of the received stream: Cinst, VRX, the frame start, and the RTP offset.

```text
UnitTest     St20RxTp*:St20RxInterlacedTpPhaseTest.*:St20RxBurstSelectAttachTest.TimingParser*
UnitTest     *St20RxBurstSelectFeatureTest.*/timing_parser
KahawaiTest  St20p.digest_1080p_s1:St20p.digest_1080i_s2:St20p.query_params:St20p.rx_timing_parser_critical
KahawaiTest  St20_rx.timing_parser_critical
pytest       tests/single/rx_timing/
pytest       tests/single/st20/test_rtp_user_pacing.py::test_st20_rtp_user_pacing
```

### Audio RX timing parser

`ST30_RX_FLAG_TIMING_PARSER_META` measures the packet times of a received ST 2110-30 stream.

```text
KahawaiTest  St30_rx.timing_parser_meta
```

## Common session features

The features that the sessions of each media type share.

### ST 2022-7: RX merge

A redundant RX session takes the packets of two ports and keeps the first copy of each. A loss on one path does not make a gap.

```text
UnitTest     St20RxRedundancy*:St30RxRedundancyTest.*:St40RxRedundancyTest.*:*RxRedundantIpTest.*
UnitTest     St20RxDmaRedundantTest.*:St20pRxPktConvertRedundantTest.*
KahawaiTest  St20p.redundant_stats:St30p.redundant_stats:St40p.redundant_stats
pytest       tests/single/st20p/test_redundant.py::test_st20p_redundant
pytest       tests/single/st22p/test_redundant.py::test_st22p_redundant
pytest       tests/single/gstreamer/anc_format/test_anc_format.py -k redundant
```

### ST 2022-7: TX on two ports

A redundant TX session sends each packet on two ports.

```text
UnitTest     *St20TxRedundantLegTest.*:St30TxRedundantAllocTest.*:St40TxRedundantAllocTest.*
UnitTest     *PoolSizeTest.*Redundant*
pytest       tests/dual/performance/test_vf_perf_dualhost.py::test_tx_redundant
```

### ST 2022-7: path delay

The second path can come later than the first. The RX session merges the two paths in its time window.

```text
KahawaiTest  NoCtxTest.st30p_redundant_latency:NoCtxTest.st20p_redundant_latency_drops_even_odd
```

### ST 2022-7: loss on each path

Each path loses other packets. The RX session gives full frames.

```text
UnitTest     St30RxCorruptionTest.Redundancy*
KahawaiTest  NoCtxTest.st20p_redundant_latency_drops_even_odd
pytest       tests/single/gstreamer/anc_format/test_anc_format.py -k "redundant and gap"
```

### ST 2022-7: failover

The primary path stops. The RX session goes on with the second path.

```text
KahawaiTest  NoCtxTest.st30p_redundant_latency2
```

### ST 2022-7: capacity

The highest count of redundant sessions on one core and on more cores.

```text
pytest       tests/dual/performance/test_vf_perf_dualhost.py::test_tx_redundant
pytest       tests/dual/performance/test_vf_perf_dualhost.py::test_rx_redundant
```

### User pacing

With `ST20_TX_FLAG_USER_PACING`, the application gives the time of each frame (`timestamp`). MTL sends the frame at the nearest epoch.

```text
UnitTest     St20TxRtpUserPacingTest.*:St20TxSyncPacingTest.*UserPacing*:St30TxPacingTest.*UserPacing*
UnitTest     St40TxPacingTest.*UserPacing*
KahawaiTest  *user_pacing*-*exact_user_pacing*
pytest       tests/single/st20/test_rtp_user_pacing.py::test_st20_rtp_user_pacing -k "user_pacing and not exact"
pytest       tests/single/st20p/test_drop_when_late.py::test_st20p_drop_when_late
```

### Exact user pacing

With `ST20_TX_FLAG_EXACT_USER_PACING`, MTL sends the first packet at the exact time that the application gives, not at an epoch.

```text
UnitTest     *Exact*User*:*St20TxRtpGateSnapTest.*Exact*:*St30TxExactEpochTest.*
KahawaiTest  *exact_user_pacing*
pytest       tests/single/st20/test_rtp_user_pacing.py::test_st20_rtp_user_pacing -k exact_user_pacing
```

### User pacing offset jitter

The time of each frame from the application moves a little from frame to frame. MTL keeps the frames on their epochs.

```text
KahawaiTest  *offset_jitter
```

### User timestamp

With `ST20_TX_FLAG_USER_TIMESTAMP`, the application gives the RTP timestamp of each frame.

```text
UnitTest     *UserTimestamp*:St20TxSyncPacingTest.St22FrameStep*
KahawaiTest  St30_rx.frame_user_timestamp:St40_rx.frame_user_timestamp:St20p.ext_digest_1080p_convert_s2
KahawaiTest  St22p.digest_st22_s2:St22_tx.rtp_user_pacing_nearest_epoch
```

### Lip sync of video, audio, and ANC

Video, audio, and ANC sessions with the same user timestamp leave at the same time and carry RTP timestamps of the same instant.

```text
UnitTest     MultiEssenceUserTimestampSyncTest.*
KahawaiTest  TxUserTimestampSync.*
```

### Default timestamps

With no user pacing, MTL gives each frame the next epoch and its RTP timestamp.

```text
UnitTest     St20TxSyncPacingTest.NormalCursorDerivation
UnitTest     St20TxSyncPacingTest.TimestampIsIgnoredWithoutUserPacing
KahawaiTest  NoCtxTest.*default_timestamps*:*.tx_no_epoch_drop
```

### Drop when late

With `ST20P_TX_FLAG_DROP_WHEN_LATE`, the pipeline drops a frame that comes after its epoch and tells the application.

```text
UnitTest     St22PipelineTxDropWhenLate.*:PipelineTxNotifyFrameLate.*:StFrameIsLate.*:St20TxEpochTest.*Late*
KahawaiTest  St22p.tx_drop_when_late:St30p.frame_is_late:St40p.frame_is_late:*.tx_user_pacing_no_epoch_drop
pytest       tests/single/st20p/test_drop_when_late.py::test_st20p_drop_when_late
```

### RTP timestamp epoch

With `ST20_TX_FLAG_RTP_TIMESTAMP_EPOCH`, the RTP timestamp is the epoch of the frame, with no TR offset.

```text
UnitTest     St20TxSyncPacingTest.FrameTaskletRtpTimestamp*:RtpTimestampRoundingTest.*
UnitTest     St20TxEpochTest.RequiredTaiRoundingToZero*
```

### Static pad

`ST20_TX_FLAG_ENABLE_STATIC_PAD_P` uses a static RL pad interval. MTL has this interval for the E810 only. The feature is off by default.

```text
UnitTest     St20TxRlPlanTest.StaticPadIntervalHolds
```

### Simulated packet loss

`ST20_RX_FLAG_SIMULATE_PKT_LOSS` drops RX packets on purpose, to test the loss paths. `MTL_FLAG_REDUNDANT_SIMULATE_PACKET_LOSS` drops packets on each redundant path.

```text
UnitTest     *St20RxBurstSelectFeatureTest.*/simulated_loss:St20RxBurstSelectAttachTest.SimulatedLoss*
KahawaiTest  St30p.rx_simulate_pkt_loss:St20p.digest_rtcp_s1:St20_rx.digest_rtcp_s3
KahawaiTest  St22_rx.digest_rtcp_s2:St22p.digest_st22_s2_rtcp
```

### Loss count

The RX session counts the lost packets from the RTP sequence numbers.

```text
UnitTest     St20RxLossEstimateTest.*:St40RxBitmapSeqStatsTest.*:St40RxFmdTest.SeqGapCountsLostPackets
KahawaiTest  NoCtxTest.st40i_split_seq_gap_reports_loss
pytest       tests/single/gstreamer/anc_format/test_anc_format.py::test_st40p_rx_seq_loss_logged
```

### Change the destination

`st20_tx_update_destination()` and the same call of each TX type send to a new address while the session runs.

```text
UnitTest     St20TxUpdateDestinationTest.*
KahawaiTest  *update_dest*
```

### Change the source

`st20_rx_update_source()` and the same call of each RX type receive from a new address while the session runs.

```text
KahawaiTest  *update_source*
```

### Session statistics

`st20_tx_get_session_stats()` and the same call of each type give the packet and frame counts. The reset call sets them to zero.

```text
UnitTest     St20RxStats*:St20Stats.*:St30RxStatsTest.*:St40RxStatsTest.*:St20TxSessionStatsTest.*
UnitTest     *St20TxSessionStats*:St20TxStatDumpTest.*
KahawaiTest  *session_stats_reset:St20p.rx_*_stats_concurrent_free_no_uaf
```

### Session parameters

The query calls give the queue meta, the frame size, and the frame count of a session.

```text
KahawaiTest  *query_params
```

### Create and free

Each session type creates and frees the sessions. The create call refuses bad parameters and a session count above the limit.

```text
UnitTest     St20TxAttachFails.*:St20RxAttachFails.*:*PipelineTxCreate.*:*PipelineRxCreate.*
KahawaiTest  *create_free_*:*create_expect_fail*
```

### Create after start

The application creates the sessions after `mtl_start()`.

```text
KahawaiTest  *after_start*
```

### Frame buffer count

`framebuff_cnt` sets the frame buffers of a session. The create call refuses a count out of range.

```text
UnitTest     St20TxPoolSizeTest.*:St30TxPoolSizeTest.*:St40TxPoolSizeTest.*
UnitTest     St30RxFramePoolTest.*:St20RxFramePoolTest.*
KahawaiTest  *create_expect_fail_fb_cnt:St30_tx.get_framebuffer*
KahawaiTest  St40_tx.get_framebuffer*:St20_tx.get_framebuffer*
```

### Ring size

`rtp_ring_size` sets the ring of an RTP level session. The create call refuses 0 and a size that is not a power of two.

```text
UnitTest     St20RxRingTimeTest.*:St30RxRtpRingTest.*:UtTxRingTest.*
KahawaiTest  *create_expect_fail_ring_sz
```

### Block get

With `ST20P_TX_FLAG_BLOCK_GET` and `ST20P_RX_FLAG_BLOCK_GET`, the get frame call waits for a frame up to a timeout.

```text
UnitTest     *PipelineTxBlocking.*:*PipelineRxBlocking.*:*St20PipelineRxBlocking.*
UnitTest     PipelineTxWakeBlock.*:St22PipelineTxEncodeBlocking.*
KahawaiTest  St20p.digest_1080i_s2:St20p.tx_ext_frame_manual_release_two_phase:St20p.put_frame_abort
KahawaiTest  St20p.session_stats_reset:St22p.digest_st22_s2
```

### Put frame abort

A put frame call that waits ends when the session stops.

```text
KahawaiTest  *.put_frame_abort
```

### Thread safety of a pipeline

Many threads call one pipeline session at the same time. A call on a freed session gives an error and no crash.

```text
UnitTest     *Concurrency*:PipelineStaleHandle.*:PipelineTxFrameDone.*:St20pTxCallbackFree.*
KahawaiTest  St20p.rx_*_stats_concurrent_free_no_uaf
```

### Thread safety of a session

The session lock keeps the tasklet, the control calls, and the callbacks of one session from a race.

```text
UnitTest     *SessionLock*
```

### TX from many application threads

Many application threads put frames into one TX pipeline session.

```text
KahawaiTest  NoCtxTest.st20p_tx_multithread_stability
```

### PCAP dump

`st20_rx_pcapng_dump()` and the same call of each RX type write the received packets to a pcapng file.

```text
UnitTest     *St20RxPcapDumpTest.*:St20RxPcapTimestampTest.*
KahawaiTest  *pcap*dump
```

### Dedicated TX queue

`ST30_TX_FLAG_DEDICATE_QUEUE` and `ST40_TX_FLAG_DEDICATE_QUEUE` give the session its own TX queue, not the shared queue.

```text
UnitTest     *TxPool*Test.*Dedicated*
KahawaiTest  St30p.digest_s3:St40_rx.mix_s2
```

### Force NUMA

`ST20_TX_FLAG_FORCE_NUMA` puts the CPU and the memory of the session on the NUMA node that `socket_id` gives. The feature can go away.

```text
UnitTest     St30PipelineTxCreate.*
```

### Data path only

With `ST20_RX_FLAG_DATA_PATH_ONLY`, MTL adds no flow rule and no multicast join for the session. The application does it. The feature can go away.

```text
UnitTest     MtRxqNoFlowTest.DedicatedQueueHandedOutWithoutFlowRule
KahawaiTest  NoCtxTest.init_*_queues*
```

### Destination MAC

`ST20_TX_FLAG_USER_P_MAC` lets the application give the destination MAC address, so that MTL sends no ARP request.

### Source IP filter

`mcast_sip_addr` of each RX session sets a source-specific multicast filter. MTL does not filter the unicast packets by the source IP address.

## Video pipeline

The ST 2110-20 and ST 2110-22 pipeline API (`st20p_*`, `st22p_*`): formats, conversion, frames.

### Frame rates

The video sessions take each frame rate of `enum st_fps`, from 23.98 to 120 fps.

```text
UnitTest     StFrameRateToStFps.*:StFramePeriodNs.*:*OneThousandOneRates*:Main.frame_rate_to_st_fps
KahawaiTest  NoCtxTest.st20p_default_timestamps_*:St20_*.*fps*:St22_rx.fps_*
pytest       tests/single/st20p/test_fps.py::test_st20p_fps
pytest       tests/dual/st20p/fps/
pytest       tests/single/st22p/test_fps.py::test_st22p_fps -k JPEG-XS
```

### Resolutions

The video sessions take each resolution from 480i to 4320p (8K).

```text
KahawaiTest  NoCtxTest.st20p_default_timestamps_*:St20_rx.digest_ooo_slice_4320p
KahawaiTest  St20_rx.digest_frame_4096_2160*:St22p.digest_st22_4k_s1
pytest       tests/single/st20p/test_resolutions.py::test_st20p_resolutions
pytest       tests/dual/st20p/resolutions/
pytest       tests/dual/gstreamer/video_resolution/
```

### Transport formats

The ST 2110-20 sampling and bit depth of the wire (`transport_fmt`): YUV 4:2:2 8, 10, and 12 bit, YUV 4:4:4, and RGB.

```text
UnitTest     Main.fmt_*:Main.st20_pgroup_and_fmt_name:Main.st20_frame_size:St10Conversions.*
KahawaiTest  St20_rx.digest_frame_s4_8bit:St20_rx.digest_frame_s4_10bit
KahawaiTest  St20_rx.digest_frame_4096_2160_fps59_94_12bit_yuv444_s1
pytest       tests/single/st20p/test_transport_format.py::test_st20p_transport_format
```

### Frame format conversion

The pipeline converts between the frame format of the application (`input_fmt`, `output_fmt`) and the transport format.

```text
UnitTest     Cvt.rfc4175*:Cvt.yuv422p16le*:Cvt.st_frame_convert*:*St20pNtConvert*
UnitTest     St20pTxNtConvertTest.*:St20pRxNtConvertTest.*
KahawaiTest  St20p.digest_1080p_s1:St20p.digest_1080p_internal_s2:St20p.ext_digest_1080p_convert_s2
KahawaiTest  St20p.rx_dedicated_ext_digest_1080p_convert_s2
pytest       tests/single/st20p/test_format_conversion.py
pytest       tests/single/st20p/test_input_formats.py
pytest       tests/single/st20p/test_format.py::test_format
pytest       tests/single/st20p/test_rgb24.py
pytest       tests/single/st20p/test_rgb24_multiple.py
pytest       tests/dual/ffmpeg/test_rx_ffmpeg_tx_ffmpeg_rgb24_dual.py
pytest       tests/dual/gstreamer/video_format/
```

### No conversion

When the frame format is the transport format, the pipeline sends and receives the frames with no conversion.

```text
UnitTest     Main.fmt_equal_transport
KahawaiTest  St20p.*no_convert*:St20p.transport_yuv422p10le
```

### RX packet conversion

With `ST20P_RX_FLAG_PKT_CONVERT`, the RX pipeline converts each packet when it comes, not the full frame at the end.

```text
UnitTest     St20pRxPktConvert*:*St20pRxPktConvertRowTest.*:*St20pRxPktConvertStageTest.*
KahawaiTest  St20p.*packet_convert*
```

### TX block conversion

The TX pipeline converts the frame in blocks of lines, so that the first packets leave before the conversion ends.

```text
UnitTest     *St20pTxConvertBlock*
KahawaiTest  St20p.digest_1080p_convert_block*
```

### Non-temporal store

The converters write the frame with non-temporal stores. `ST20P_TX_FLAG_DISABLE_NT_CONVERT` and `ST20P_RX_FLAG_DISABLE_NT_CONVERT` turn this off.

```text
UnitTest     *NtScratchTest.*:St20pNtConvertErrorTest.*
KahawaiTest  St20p.digest_1080p_convert_block_no_nt_s1
```

### DMA conversion

The converter can use a DMA device to move the frame. It goes back to the CPU when the DMA device fails.

```text
UnitTest     St20CvtDmaFallbackTest.*:*St20CvtDmaSkeletonTest.*
KahawaiTest  Cvt.dma_*
```

### Converter plugins

`st_plugin_register()` loads a converter or a codec from a shared library. The pipeline handles a plugin that fails or does not answer.

```text
UnitTest     StPlugin.*:*StPluginSession.*
KahawaiTest  St20p.plugin_register_*:St20p.digest_1080p_fail_interval:St20p.digest_1080p_timeout_interval
KahawaiTest  NoCtxTest.init_mode_pacing_tsc_iova_pa_st20p_timeout
```

### Interlaced video

With `interlaced`, a frame holds one field. MTL sends the two fields of a frame with their own field bit and time.

```text
UnitTest     St20TxInterlacedFieldEpochTest.*:St20RxInterlacedTpPhaseTest.*:St22RxFieldBudgetInterlacedTest.*
UnitTest     St20pTxConvertBlockFieldTest.*:*FieldsAnd16Bit*:Cvt.field_to_frame
KahawaiTest  St20p.digest_1080i_s2:St22p.digest_st22_1080i:St20_rx.digest20_field_slice_s3
KahawaiTest  St20_rx.detect_mix_*:NoCtxTest.st20p_user_pacing_interlaced
pytest       tests/single/st20p/test_interlace.py::test_st20p_interlace
pytest       tests/dual/st20p/interlace/
pytest       tests/single/st22p/test_interlace.py::test_st22p_interlace
```

### TX external frame

With `ST20P_TX_FLAG_EXT_FRAME`, the application gives its own frame buffers to the TX pipeline. MTL sends from them with no copy.

```text
UnitTest     St20TxExtFrameDoneTest.*:St20TxZeroCopy*:*St20TxZeroCopyLazyTest.*
KahawaiTest  St20p.ext_digest_*:St20_tx.ext_frame_mix_s3:St20_tx.set_ext_frame_expect_fail
KahawaiTest  St22p.digest_st22_s2_ext
pytest       tests/single/st20p/test_fps.py::test_st20p_fps -k gstreamer
```

### RX external frame

With `ST20P_RX_FLAG_EXT_FRAME`, the application gives the frame buffers that the RX pipeline fills.

```text
UnitTest     St20RxExtFrameTest.*
KahawaiTest  St20p.rx_ext_digest_1080p_no_convert_s2:St20p.rx_create_expect_fail_packet_convert_ext_frame
KahawaiTest  St20_rx.ext_frame_*
pytest       tests/single/st20p/test_integrity.py::test_integrity -k gstreamer
```

### Dedicated RX external frame

The application gives one buffer of the frame size for each frame buffer of the RX pipeline.

```text
UnitTest     St20RxExtFrameTest.Dedicated*
KahawaiTest  St20p.rx_dedicated_ext_*
```

### Dynamic external frame

The RX session asks the application for a buffer for each new frame (`query_ext_frame`).

```text
UnitTest     St20RxExtFrameTest.Queried*:St20pRxPktConvertTest.DynamicExtFramesRefusedAtCreate
KahawaiTest  St20_rx.dynamic_ext_frame_s3
```

### Manual release of a TX frame

With `ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE`, the application frees each external frame after MTL sent it.

```text
UnitTest     St20PipelineTxExtFrameRelease.*
KahawaiTest  St20p.tx_ext_frame_manual_release_two_phase
```

### Line padding

A frame line can have more bytes than the pixels (`linesize`). MTL skips the pad bytes.

```text
UnitTest     St20pTxConvertBlockRewriteTest.LargerLinesizeKeepsTheSessionLinesize
UnitTest     *St20RxDetectEndTest.*/linesize_too_small
KahawaiTest  St20p.*with_padding*:St20_rx.linesize_*
```

### Vsync

With `ST20P_TX_FLAG_ENABLE_VSYNC` and `ST20P_RX_FLAG_ENABLE_VSYNC`, MTL calls the application at each epoch.

```text
KahawaiTest  St20p.*digest*:St22p.*digest*
```

### RTCP retransmission

With `ST20_TX_FLAG_ENABLE_RTCP` and `ST20_RX_FLAG_ENABLE_RTCP`, the receiver asks for the lost packets with an RTCP NACK, and the sender sends them again.

```text
UnitTest     MtRtcpTxParseNack.*:RtcpNackAttack.*:RtcpCopyPoolTest.*
UnitTest     RtcpTxBufferResetTest.*:*RtcpCopyPoolParityTest.*
UnitTest     *St20TxRtcpPoolTest.*:*St20TxSessionVisitRtcpTest.*:*St20RxBurstSelectFeatureTest.*/rtcp_rx
KahawaiTest  *rtcp*
pytest       tests/single/kernel_socket/kernel_lo_st20p/test_kernel_lo_st20p_rtcp_nack.py::test_kernello_st20p_rtcp_nack
pytest       tests/single/st40p/test_st40p.py::test_st40p_rtcp
```

### Disable bulk

`ST20_TX_FLAG_DISABLE_BULK` moves the objects of the internal rings one at a time, not in bulk. It can make the performance lower.

```text
UnitTest     St20TxPreFillSnap.SnappedStartKeepsNarrowVrxOnEveryPhase
```

### RX burst size

`rx_burst_size` of `struct st20_rx_ops` sets the packets that MTL reads from the queue in one call.

### Incomplete frames

With `ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME`, the RX session gives a frame that lost packets, and marks it incomplete.

```text
UnitTest     St20RxSlotTest.Incomplete*:St20RxCallbackRefusalTest.*:St20PipelineRxTest.RefusedIncomplete*
UnitTest     St20pRxPktConvertTest.Incomplete*
KahawaiTest  St22_rx.fps_1080p_s2:St20_rx.frame_meta_1080p_fps59_94_s1:St30p.rx_simulate_pkt_loss
```

### User meta

The application adds its own data (`user_meta`) to a TX frame. The RX side gets the data with the frame.

```text
UnitTest     St20RxUserMetaTest.*
KahawaiTest  St20p.digest_user_meta_s2:St20_rx.frame_meta_1080p_fps59_94_s1
```

### Format auto detect

With `ST20_RX_FLAG_AUTO_DETECT`, the RX session finds the resolution, the frame rate, and the scan of the stream.

```text
UnitTest     *St20RxBurstSelectDetectTest.*:*St20RxDetectEndTest.*:St20RxBurstSelectAttachTest.*Detect*
UnitTest     St20pRxPktConvertTest.AutoDetectRefusedAtCreate
KahawaiTest  St20_rx.detect_*:St20p.digest_1080p_s1:St20p.rx_ext_digest_1080p_no_convert_s2
```

### RX copy threads

With `ST20_RX_FLAG_USE_MULTI_THREADS`, two threads process the RX packets of a frame level session.

```text
UnitTest     St20RxPktLcoreTest.*:St20RxFrameMemcpyTest.PktLcore*
UnitTest     St20pRxPktConvertTest.SessionsWithPktLcoreRefusedAtCreate
```

### Plugins of FFmpeg and GStreamer

The MTL plugins of FFmpeg and GStreamer send to and receive from RxTxApp.

```text
pytest       tests/single/cross_app/test_cross_app.py::test_cross_app
pytest       tests/dual/ffmpeg/
pytest       tests/dual/gstreamer/
```

## ST 2110-20 session API

The ST 2110-20 session API (`st20_tx_*`, `st20_rx_*`): levels, packing, and offloads.

### Frame level

`ST20_TYPE_FRAME_LEVEL` sends and receives full frames.

```text
UnitTest     St20RxSlotTest.*:St20RxBitmap*:St20RxFirstPktIdxTest.*
KahawaiTest  St20_rx.digest_frame_*:St20_tx.frame_*:St20_tx.mix_s3
```

### RTP level

`ST20_TYPE_RTP_LEVEL` gives the RTP packets to the application, and the application builds them.

```text
UnitTest     *St20RxRtpCheckTest.*:St20TxRtpGateSnapTest.*
KahawaiTest  St20_rx.*rtp*:St20_tx.*rtp*:St20_rx.mix_s2
```

### Slice level

`ST20_TYPE_SLICE_LEVEL` gives the frame to the application in slices of lines, before the frame is complete.

```text
UnitTest     *St20RxBurstSelectFeatureTest.*/slice
KahawaiTest  St20_rx.*slice*
```

### Packing

`packing` (`ST20_PACKING_BPM`, `ST20_PACKING_GPM`, `ST20_PACKING_GPM_SL`) sets how the pixels fill the packets.

```text
UnitTest     *St20TxBuildOracleTest.*:*St20TxBuildOracleFrameTest.*:*St20TxRlTrainLineTailTest.*
UnitTest     St20RxFirstPktIdxTest.GpmSl*
KahawaiTest  St20_rx.digest_frame_s3:St20_rx.digest_*_s3:St20_rx.linesize_digest_crosslines_s3
pytest       tests/single/st20p/test_packing.py::test_st20p_packing
pytest       tests/dual/st20p/packing/
pytest       tests/single/st20p/test_transport_format.py::test_st20p_packing_transport_format
```

### RTP packet size

`rtp_pkt_size` sets the size of the RTP packets of an RTP level session.

```text
UnitTest     *St20TxRtpPktSize*
KahawaiTest  St20_tx.rtp_pkt_size:St22_tx.rtp_pkt_size:St20_rx.digest_rtp_1080p_fps59_94_s1_pkt*
```

### Packets out of order

The RX session puts the packets that come out of order in their place in the frame.

```text
UnitTest     St20RxReorderTest.*:St20RxReorderWideTest.*
KahawaiTest  St20_rx.digest_ooo_*
```

### Header split

With `ST20_RX_FLAG_HDR_SPLIT`, the NIC writes the payload into the frame and the headers into other buffers.

```text
UnitTest     St20RxHdrSplitTest.*:*St20RxHdrSplitSecondRowTest.*:St20RxBurstSelectAttachTest.HeaderSplit*
KahawaiTest  NoCtxTest.init_mode_st20_rx_hdr_split
```

### RX DMA offload

With `ST20_RX_FLAG_DMA_OFFLOAD`, a DMA device copies the RX payload into the frame.

```text
UnitTest     St20RxDmaTest.*:St20RxDmaOffloadTest.*:St20RxDmaRedundantTest.*
UnitTest     *St20RxSessionVisitTest.*:*St20RxBurstSelectFeatureTest.*/dma
KahawaiTest  St20_rx.digest_ooo_slice_4320p:St20_rx.linesize_digest_ext_s3
pytest       tests/dual/performance/test_vf_perf_dualhost.py::test_rx -k "dma and not no_dma"
```

### User frame

With `uframe_size`, the RX session gives each packet to the application, which writes the pixels into its own frame.

```text
UnitTest     *St20RxBurstSelectFeatureTest.*/user_frame
KahawaiTest  St20_rx.uframe_mix_s2:St20_rx.detect_uframe_mix_s2
```

### RX packet checks

The RX session drops a packet with a bad header, a bad size, or a bad line number, and counts it.

```text
UnitTest     St20RxHeaderValidationTest.*:St20RxErrPacketsTest.*:St20RxBurstTest.*:*St20RxOracleTest.*
```

### TX packet build

The TX session builds the headers of each packet, and refuses a frame that it cannot build.

```text
UnitTest     *St20TxBuilderRefuseTest.*:*St20TxTaskletPendingBuilderTest.*:St20TxTaskletPendingTest.*
UnitTest     St20TxSessionVisitTest.*:*St20TxSessionVisitAttachTest.*
```

## ST 2110-22

Compressed video: the codec plugins, the JPEG XS stream, and the boxes of ST 2110-22.

### JPEG XS codec plugin

The JPEG XS plugin encodes the TX frames and decodes the RX frames of a pipeline session.

```text
pytest       tests/single/st22p/test_codec.py::test_st22p_codec -k JPEG-XS
pytest       tests/single/st22p/test_format.py
pytest       tests/single/st22p/test_unicast.py::test_st22p_unicast
```

### Codec interface

A codec plugin takes the frames from the pipeline and gives them back, with a sync call or an async call.

```text
UnitTest     St22PipelineTxEncodeBlocking.*:St22PipelineRxBlocking.*:St22PipelineTxBlocking.*
UnitTest     St22PipelineConcurrency*:St22pRxVideoCallbackTest.*
KahawaiTest  St22p.codec_plugin_register_unregister:St22p.digest_st22_*
```

### Codec fault and timeout

The codec fails a frame or does not answer. The pipeline goes on with the next frame.

```text
KahawaiTest  St22p.digest_st22_1080p_fail_interval:St22p.digest_st22_1080p_timeout_interval
```

### Codestream size

The size of each codestream changes from frame to frame.

```text
KahawaiTest  St22p.digest_st22_1080p_rand_size
```

### Derive mode

When `input_fmt` is a codestream format, the TX pipeline sends the codestream of the application with no encoder. The RX pipeline gives the codestream with no decoder.

```text
KahawaiTest  St22p.digest_derive_s2
```

### Boxes

MTL adds the JPEG XS boxes of ST 2110-22 to the first packet of each frame. `ST22_TX_FLAG_DISABLE_BOXES` turns this off.

```text
UnitTest     St22RxBoxParseTest.*
KahawaiTest  St22_rx.digest_s2:St22_rx.digest_rtcp_s2
```

### Quality

The quality parameter of the codec sets the speed or the quality of the encoder.

```text
pytest       tests/single/st22p/test_quality.py::test_st22p_quality
```

### ST 2110-22 session API

`st22_tx_*` and `st22_rx_*` send and receive the codestream at the frame level or the RTP level.

```text
UnitTest     St22Rx*
KahawaiTest  St22_tx.*:St22_rx.*
```

## ST 2110-30 and ST 2110-31

Audio: PCM of ST 2110-30 and AES3 of ST 2110-31.

### Sampling rate

`sampling` sets the sampling rate: 48 kHz or 96 kHz (`ST30_SAMPLING_48K`, `ST30_SAMPLING_96K`).

```text
UnitTest     Misc.MClkToTaiHandlesAudioSamplingRates
KahawaiTest  St30_tx.mix_48k_96_mix:St30_rx.digest_mix
KahawaiTest  St30_rx.frame_digest_max_channel_96k_24bit_ptime_mix_s5:St30p.digest_s3*
pytest       tests/single/st30p/test_st30p.py::test_st30p_sampling
pytest       tests/dual/st30p/st30p_sampling/
pytest       tests/dual/gstreamer/audio_format/
```

### PCM format

`fmt` sets the sample size: PCM 8, 16, or 24 bit (`ST30_FMT_PCM8`, `ST30_FMT_PCM16`, `ST30_FMT_PCM24`).

```text
UnitTest     St30FormatHelpers.*
KahawaiTest  St30_rx.digest_mix:St30_rx.frame_digest_max_channel_48k_*
KahawaiTest  St30_rx.frame_meta_pcm16_48k_2ch_s1:St30p.digest_s3
pytest       tests/single/st30p/test_st30p.py::test_st30p_format
pytest       tests/single/st30p/test_st30p.py::test_st30p_integrity
pytest       tests/dual/st30p/st30p_format/
pytest       tests/dual/st30p/integrity/
```

### AM824 (ST 2110-31)

`ST31_FMT_AM824` carries AES3 audio in AM824 words.

```text
UnitTest     Cvt.st31_am824_aes3_roundtrip
KahawaiTest  St30_rx.digest_st31_mix:St30_rx.frame_digest_stereo_ptime_mix_s5:St30p.digest_s3_block
```

### Packet time

`ptime` sets the audio time in one packet: 1 ms, 125 us, 250 us, 333 us, 4 ms, and the other values of `enum st30_ptime`.

```text
UnitTest     St30PacketTime.*:*St30TxExactEpochTest.*
KahawaiTest  *sub_ms_ptime*:St30_rx.frame_digest_*_ptime_mix_s5:St30p.digest_s3*
pytest       tests/single/st30p/test_st30p.py::test_st30p_ptime
pytest       tests/dual/st30p/st30p_ptime/
```

### Channels

`channel` sets the channel count, and the channel order of ST 2110-30 (M, DM, ST, LtRt, 51, 71, 222, SGRP).

```text
KahawaiTest  St30_rx.frame_digest_max_channel_*:St30p.digest_s3*
pytest       tests/single/st30p/test_st30p.py::test_st30p_channel
pytest       tests/dual/st30p/st30p_channel/
```

### Frame buffer size

`framebuff_size` of an ST 2110-30 session sets the audio data in one frame buffer, one or more packets.

```text
KahawaiTest  St30_rx.digest_*:St30_rx.frame_digest_*:St30p.digest_s3*
```

### Audio RX frames

The RX session puts the packets in frames by the RTP timestamp. A gap marks the frame corrupt.

```text
UnitTest     St30RxTimestampTest.*:St30RxReorderTest.*:St30RxCorruptionTest.*
UnitTest     St30RxBitmapBoundsTest.*:St30PipelineRxTest.*
KahawaiTest  St30_rx.*digest*:St30p.digest_s3*
```

### Audio RX packet checks

The RX session drops a packet with a bad header or a bad size, and counts it.

```text
UnitTest     St30RxHeaderValidationTest.*:St30RxErrPacketsTest.*:St30RxStatsTest.*
```

### Audio TX pipeline

`st30p_tx_*` takes audio frames from the application and sends them at their epoch.

```text
UnitTest     St30PipelineTxBlocking.*:St30PipelineConcurrency.*
KahawaiTest  St30p.*
```

## ST 2110-40 and ST 2110-41

Ancillary data (ANC) of ST 2110-40 and fast metadata of ST 2110-41.

### ANC stream

`st40_tx_*`, `st40_rx_*`, and the `st40p_*` pipeline send and receive ANC packets at the frame level or the RTP level.

```text
UnitTest     St40RxFrameAssemblyTest.*:St40RxFrameLevelDispatchTest.*:St40TxRtpLevelTest.*
UnitTest     St40PipelineRxTest.*:St40PipelineTxFbs.*
KahawaiTest  St40_tx.*:St40_rx.*:St40p.*
pytest       tests/single/st40p/test_st40p.py::test_st40p_basic
pytest       tests/dual/gstreamer/anc_format/
```

### RFC 8331 payload

MTL packs the ANC data words into the RFC 8331 payload, with the parity bits and the checksum.

```text
UnitTest     St40Rfc8331*:St40TxCorruptParityTest.*
pytest       tests/single/gstreamer/anc_format/test_anc_format.py -k 8331
```

### ANC frame rate and size

The ANC sessions take each frame rate of `enum st_fps` and ANC packets of each size.

```text
KahawaiTest  St40_tx.mix_fps50_fps29_97:St40_tx.frame_fps29_97_fps59_94:St40_rx.rtp_fps50_fps59_94_digest
pytest       tests/single/gstreamer/anc_format/test_anc_format.py::test_st40p_fps_size
pytest       tests/single/gstreamer/anc_format/test_anc_format.py::test_st40p_framebuff
pytest       tests/dual/gstreamer/anc_format/test_anc_format_dual.py::test_st40p_fps_size_dual
```

### Fast metadata (ST 2110-41)

With `ST40_TX_FLAG_FAST_METADATA` and `ST40_RX_FLAG_FAST_METADATA`, the session sends and receives the fast metadata data items of ST 2110-41.

```text
UnitTest     St40RxFmdTest.*:St40TxFmd*:*St40TxFmdBuildTest.*:*St40TxRtpLevelFmdTest.*
UnitTest     *St40TxFmdDitCheckTest.*:*St40TxFmdPayloadTypeCheckTest.*
KahawaiTest  *fmd*
```

### Split ANC by packet

With `ST40_TX_FLAG_SPLIT_ANC_BY_PKT`, MTL sends each ANC packet in its own RTP packet.

```text
KahawaiTest  NoCtxTest.st40i_split_*
pytest       tests/single/gstreamer/anc_format/test_anc_format.py -k split
```

### Interlaced ANC

An interlaced ANC session sends the ANC of each field with the field bits (F) of RFC 8331.

```text
UnitTest     St40RxFBitsTest.*
KahawaiTest  NoCtxTest.st40i_*:St40_rx.*interlaced*
pytest       tests/single/gstreamer/anc_format/test_anc_format.py -k st40i
```

### Interlace auto detect

The ST 2110-40 RX session finds the scan of the stream from the field bits. `ST40_RX_FLAG_DISABLE_AUTO_DETECT` turns this off.

```text
UnitTest     St40RxFBitsTest.InterlaceAuto*
KahawaiTest  NoCtxTest.st40p_rx_auto_detect_interlace
pytest       tests/single/gstreamer/anc_format/test_anc_format.py::test_st40p_interlace_auto_detect_reset
pytest       tests/single/gstreamer/anc_format/test_anc_format.py::test_st40i_interlace_flag_mismatch
```

### Empty frames

A frame with no ANC packet sends one RTP packet with no payload, to keep the stream alive.

```text
KahawaiTest  *empty*
```

### ANC RX errors

The RX session handles a missing marker bit, a bad parity bit, a lost packet, and a stream that stops.

```text
UnitTest     St40RxHeaderValidationTest.*:St40RxErrPacketsTest.*:St40RxMarkerTest.*
UnitTest     St40RxReorderTest.*:St40RxPrevWindowTest.*:St40RxBackpressureTest.*
pytest       tests/single/gstreamer/anc_format/test_anc_format.py -k "rx_missing or rx_bad or rx_seq or rx_timeout or rx_multi"
```

### ANC TX pacing

The ST 2110-40 TX session sends each frame at its epoch, or at the time of the application.

```text
UnitTest     St40TxPacingTest.*:St40TxExactEpochTest.*:St40TxRtpGateSnapTest.*
KahawaiTest  NoCtxTest.st40p_*user_pacing*
pytest       tests/single/gstreamer/anc_format/test_anc_format.py::test_st40p_split_mode_pacing_respected
```

## Performance

### Sessions on one core

The highest count of 1080p and 4K sessions on one core and on more cores, with and without DMA.

```text
UnitTest     St20RxQuotaTest.*:*St20RxQuotaHostTest.*
KahawaiTest  St20_rx.no_dma_*_sessions_per_sch
pytest       tests/dual/performance/test_vf_perf_dualhost.py::test_tx
pytest       tests/dual/performance/test_vf_perf_dualhost.py::test_rx
```

### Sessions on more ports

The highest count of sessions on 1 to 8 ports of 1 to 4 NICs.

```text
pytest       tests/single/performance/
```

### Many sessions

Many video sessions of one type run at the same time.

```text
KahawaiTest  *create_free_max
pytest       tests/single/st20p/test_multisession.py::test_multisession
pytest       tests/single/rss_mode/video/test_performance_refactored.py::test_rss_mode_video_performance_refactored
```

### Compare two builds

The performance of two MTL builds on the same hosts. It runs only with `--perf_compare_slots`.

```text
pytest       tests/dual/performance/test_perf_compare.py::test_perf_compare
```
