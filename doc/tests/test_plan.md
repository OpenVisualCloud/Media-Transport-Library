# Test Plan

This plan lists the features of MTL and the tests of each feature, in one table for each area.

| Column | Binary or tool | A cell holds |
| --- | --- | --- |
| UnitTest | `build_unit/tests/unit/UnitTest` | `--gtest_filter` patterns |
| KahawaiTest | `build/tests/KahawaiTest` | `--gtest_filter` patterns |
| pytest | pytest in `tests/acceptance/` | node IDs or directories, each with an optional `-k` expression |

Join the patterns of a cell with `:` to get one `--gtest_filter` value. `*` matches each string. The patterns after `-` leave cases out. An empty cell means that the tier has no test of the feature.

```bash
build_unit/tests/unit/UnitTest --gtest_filter='St20TxRlWarmUpTest.*:St20TxRlFastClockTest.*'
build/tests/KahawaiTest --nic=e810 --port_list=<VF>,<VF> --gtest_filter='NoCtxTest.st20p_rl_*'
cd tests/acceptance && pytest 'tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_load' -k rl
```

KahawaiTest selects the setup of each case from the card (see [the support contract](integration.md#the-support-contract)). The build and the run of each tier: [unit](../development/unit_quickstart.md), [integration](../development/integration_quickstart.md), [acceptance](../development/acceptance_quickstart.md).

<!-- markdownlint-disable line-length -->

## Instance: start and ports

The parameters of `mtl_init()` and the ports of an instance.

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| Init parameters | `mtl_init()` checks the parameters. It refuses a missing port, a bad PCI address, a bad IP address, and a port count above `MTL_PORT_MAX`. | `MtlInitParams.*`<br>`MtDevEalArgvTest.*`<br>`MtDevDevargsTest.*`<br>`MtDevEalPmdDirTest.*` | `Main.init_expect_fail`<br>`Main.re_init_fail` |  |
| Start and stop | `mtl_start()` and `mtl_stop()` start and stop the device. A second call does nothing. With `MTL_FLAG_DEV_AUTO_START_STOP`, `mtl_init()` starts the device. |  | `Main.start_*`<br>`Main.stop_*`<br>`NoCtxTest.init_mode_auto_start_stop_polarity` |  |
| Instance information | `mtl_get_fix_info()` and `mtl_get_var_info()` give the ports, the flags, the DMA count, and the lcore count. `mtl_rss_mode_get()`, `mtl_iova_mode_get()`, and `mtl_port_ip_info()` give the modes and the addresses of a port. |  | `Main.get_fix`<br>`Main.get_var`<br>`Main.mode_and_port_info_queries` |  |
| Port statistics | `mtl_get_port_stats()` gives the packet and byte counts of a port. `mtl_reset_port_stats()` sets them to zero. | `MtDevPortStatsTest.*` | `Main.port_stats_and_reset` |  |
| Port count | One instance opens 1 to `MTL_PORT_MAX` (8) ports. Each session uses one port, or two ports for ST 2022-7. | `MtlInitParams.NoPortIsRejected`<br>`MtlInitParams.MorePortsThanMtlPortMaxAreRejected` | `Main.init_expect_fail` |  |
| PF ports | MTL drives the PF of an Intel E810 or E830 card directly, with no VF. `gtest.sh e830 pf` runs these cases. |  | `NoCtxTest.*_pf_tsn_pacing` | `tests/single/backends/test_backends.py::test_backend_pf`<br>`tests/single/ptp/st20_interfaces_mix/test_st20_interfaces_mix_refactored.py::test_st20_interfaces_mix_refactored -k pf_tx_vf_rx` |
| VF reset | The PF driver can reset a VF. MTL then adds its flow rules again and goes on with the sessions. | `MtFlowIavfResetTest.*`<br>`MtFlowRetryTest.*`<br>`DpdkIavfPatch.*`<br>`EalIntrCallback.*` |  |  |
| TX and RX queue count | `tx_queues_cnt` and `rx_queues_cnt` set the queues of each port. The TX count and the RX count can differ. | `MtDevTxDescTest.*`<br>`*MtDevTxDescDefaultTest.*`<br>`*MtDevRxDescTest.*`<br>`*MtDevRxDescDriverTest.*`<br>`MtDevRxDescDefaultL3Test.*` | `NoCtxTest.init_*_queues*`<br>`NoCtxTest.uninit_rx_only_64_queues_is_fast`<br>`NoCtxTest.tx_queue_cnt_24` |  |
| Shared queues | With `MTL_FLAG_SHARED_TX_QUEUE` and `MTL_FLAG_SHARED_RX_QUEUE`, many sessions use one queue. A shared TX queue takes only the TSC and the auto pacing way. | `MtDevPacingTest.SharedTxq*`<br>`*St20TxDirectChainIneligibleTest.*/SharedTxQueue` |  |  |
| RSS mode | `rss_mode` (`MTL_RSS_MODE_L3`, `MTL_RSS_MODE_L3_L4`) spreads the RX packets over the queues by the IP header, or by the IP and UDP headers. | `MtDevRssRetaTest.*`<br>`*MtDevRxDescL3Test.*`<br>`*MtL3NodeShareTest.*`<br>`MtL3SizeTest.*` | `NoCtxTest.init_mode_*rss_l3*` | `tests/single/rss_mode/`<br>`tests/single/st20p/test_rss_mode.py::test_st20p_rss_mode` |
| IOVA mode | `iova_mode` (`MTL_IOVA_MODE_VA`, `MTL_IOVA_MODE_PA`) sets the addresses that the NIC and the DMA devices read. With PA, the DMA calls of the application give an error. | `St20TxFrameIovaTest.*`<br>`*St20TxDirectChainIneligibleTest.*/IovaPaCopiesIntoTheChain`<br>`MtlDmaIovaModeTest.*` | `NoCtxTest.init_mode_*iova_pa*`<br>`NoCtxTest.init_mode_pacing_*_va_*` |  |
| Mono pool | With `MTL_FLAG_TX_MONO_POOL` and `MTL_FLAG_RX_MONO_POOL`, all queues of a port use one packet pool. | `MtDevTxPoolTest.*`<br>`MtDevRxMonoPoolTest.*`<br>`*St20TxDirectChainIneligibleTest.*/MonoPool*` | `NoCtxTest.*mono_pool*` | `tests/single/st20p/test_mono_pool.py::test_st20p_mono_pool` |
| TX packet chain | MTL sends the payload of a video packet from the frame buffer, with no copy. `MTL_FLAG_TX_NO_CHAIN` turns this off and copies each payload. | `St20TxDirectChain*`<br>`*St20TxDirectChainIneligibleTest.*` | `NoCtxTest.init_mode_mono_pool_no_chain_sep_lcore`<br>`NoCtxTest.st40i_split_seq_gap_reports_loss` |  |
| SIMD level | `MTL_FLAG_RXTX_SIMD_512` sets the SIMD width of the DPDK RX and TX burst to 512 bit (AVX-512). | `Cvt.simd_level` | `NoCtxTest.init_mode_rxtx_simd_512` |  |
| Link down | A port can lose its link while sessions send. MTL drops the packets, counts them, and sends again when the link comes back. | `MtDevLinkPollTest.*`<br>`St20TxLinkDown*`<br>`St30TxLinkDown*`<br>`St20TxLinkLossBetweenFramesTest.*`<br>`St20TxRlLinkUpTest.*` |  |  |
| TX queue recovery | A TX queue can stop. MTL finds the stopped queue, flushes it, and gives the frames back to the session. | `St20TxQueueRecovery*`<br>`*St20TxQueueRecovery*`<br>`St20TxQueueStallTest.*`<br>`St20TxHangClockTest.*` |  |  |
| TX done and reclaim | MTL frees the sent packets of each TX queue and gives each frame back when the NIC sent its last packet. | `MtDevTxReclaimTest.*`<br>`MtDevTxFlushTest.*`<br>`*MtDevTxFlush*`<br>`MtDevTxDoneCleanupTest.*`<br>`*MtDevTxDoneCleanup*` |  |  |

## Instance: network backends

The data path of a port. Most cases use the DPDK PMD of a VF.

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| Kernel socket | `MTL_PMD_KERNEL_SOCKET` sends and receives through a kernel socket (`kernel:<interface>`). KahawaiTest runs the `St20p` and `Session*` suites a second time on `kernel:lo` (setup `kernel_lo`). | `MtDpSocketTxTest.*`<br>`MtDpSocketRxTest.*`<br>`MtRxqNoFlowTest.KernelSocketRejectsMissingFlow` | `St20p.*-St20p.redundant_stats`<br>`Session*` | `tests/single/kernel_socket/`<br>`tests/single/backends/test_backends.py::test_backend_kernel_socket` |
| AF_XDP | `MTL_PMD_DPDK_AF_XDP` and `MTL_PMD_NATIVE_AF_XDP` use an AF_XDP socket of the kernel driver. `MTL_FLAG_AF_XDP_ZC_DISABLE` turns off the zero copy mode. | `*MtDevRxDescDriverTest.*/*af_xdp`<br>`*MtDevTxDescDefaultTest.*AfXdp*` |  | `tests/single/xdp/`<br>`tests/single/backends/test_backends.py::test_backend_af_xdp`<br>`tests/single/backends/test_backends.py::test_backend_af_xdp_zero_copy` |
| virtio-user | `MTL_FLAG_VIRTIO_USER` adds a virtio-user port as the exception path to the kernel. It needs `CAP_NET_ADMIN`. |  |  | `tests/single/backends/test_backends.py::test_backend_virtio_user` |
| PMD and kernel ports in one instance | One instance can open a DPDK port and a kernel socket port at the same time. |  |  | `tests/single/kernel_socket/pmd_kernel/` |

## Instance: time

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| Built-in PTP | `MTL_FLAG_PTP_ENABLE` starts the PTP client of MTL on the port. The servo locks the time of MTL to the grandmaster. | `PiServoTest.*`<br>`PtpAdjustDeltaTest.*`<br>`PtpDeltaMathTest.*`<br>`PtpT3Test.*`<br>`PtpT3NoTxTimestampTest.*`<br>`PtpHeaderBounds.*`<br>`PtpRxqBounds.*`<br>`*PtpParseBounds.*`<br>`CniPtpBounds.*` |  | `tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_phc`<br>`tests/single/ptp/st20_interfaces_mix/test_st20_interfaces_mix_refactored.py::test_st20_interfaces_mix_refactored` |
| PTP time API | `mtl_ptp_read_time()` gives the PTP time. For 10 ms after a sync, it gives the time from the TSC and does not read the PTP source again. `mtl_ptp_read_time_raw()` always reads the PTP source. | `MtTscCalibration.*`<br>`Misc.TaiToMClk*`<br>`Misc.MClkToTai*` | `Misc.ptp` |  |
| User PTP time source | `ptp_get_time_fn` gives MTL the time of the application, for example of `phc2sys`. MTL keeps the hardware timestamps of the NIC. | `PtpUserSyncTest.*` |  |  |
| NIC hardware clock | MTL can read the PTP hardware clock of the NIC and stamp the packets with it. | `MtDevIxgbeTimesyncTest.*`<br>`MtDevIgcTest.*` | `NoCtxTest.init_mode_hw_ptp_clock` |  |
| PTP time step | The PTP time can step. The TX sessions find the new epoch and go on with no long gap. | `St20TxEpochTest.LargePtpStepResyncsInOneCall`<br>`St20TxEpochTest.*Onward*`<br>`St40TxPacingTest.*Onward*` | `NoCtxTest.st20p_tx_epoch_onward_recovers_after_ptp_step_*` |  |

## Instance: CPU, memory, and scheduler

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| Lcores | MTL takes the lcores of its schedulers from `lcores` or from MtlManager. `mtl_get_lcore()` and `mtl_bind_to_lcore()` give lcores to the application. | `MtSchLcoreTest.*`<br>`MtSchLcoreShm.*`<br>`MtSchFilelock.*`<br>`MtlBindToLcoreTest.*`<br>`MtSchMempolicyTest.*` | `Main.lcore*`<br>`Main.bind_to_lcore` |  |
| MtlManager | MtlManager gives the lcores to each MTL process of the host. MTL goes on with no fault when MtlManager stops. | `MtInstanceManagerGoneTest.*`<br>`MtlManagerFiles.*` | `Misc.manager_probe` |  |
| NUMA | MTL puts the memory and the lcores of a port on the NUMA node of the NIC. `MTL_FLAG_ALLOW_ACROSS_NUMA_CORE` lets it take an lcore of another node. |  | `Main.get_numa_id`<br>`Dma.auto_each_port`<br>`NoCtxTest.init_mode_migrate_quota_across_numa` |  |
| Hugepage memory | `mtl_hp_malloc()` and `mtl_hp_zmalloc()` give hugepage memory. `mtl_hp_virt2iova()` gives the IOVA of any address in it. | `HpVirt2IovaTest.*`<br>`MtMempoolTest.*`<br>`StFrameCreateByMalloc.*` | `Misc.hp_*`<br>`Misc.page_size`<br>`Dma.hp_virt2iova_and_page_size` |  |
| Scheduler and tasklets | A scheduler runs the tasklets of the sessions on one lcore. `mtl_sch_create()` and `mtl_sch_register_tasklet()` let the application add schedulers and tasklets. | `MtSchLoopAvgTest.*`<br>`MtSchQuiescentTest.*`<br>`*MtSchQuiescentPassTest.*`<br>`MtAdminWakeTest.*` | `Sch.*` |  |
| Tasklet sleep | `MTL_FLAG_TASKLET_SLEEP` lets a scheduler sleep when its tasklets have no work. | `MtlSchEnableSleepTest.*` | `Sch.sleep_control`<br>`NoCtxTest.st20_tx_tasklet_sleep_idle_peer` |  |
| Scheduler thread options | `MTL_FLAG_TASKLET_THREAD` runs the schedulers as threads, not as DPDK lcores. `MTL_FLAG_CNI_THREAD` runs the control traffic on its own thread. `MTL_FLAG_RX_SEPARATE_VIDEO_LCORE` puts the RX video sessions on their own lcores. |  | `NoCtxTest.init_mode_cni_tasklet_thread_desc`<br>`NoCtxTest.init_mode_mono_pool_no_chain_sep_lcore`<br>`Sch.tasklet_runtime` |  |
| Scheduler quota | `data_quota_mbs_per_sch` sets the data rate that one scheduler takes. MTL adds a scheduler when the sessions need more. | `St20RxQuotaTest.*`<br>`St20RxQuotaTopUpTest.*`<br>`*St20RxQuotaHostTest.*` | `St20_rx.no_dma_*_sessions_per_sch`<br>`NoCtxTest.init_mode_migrate_quota_across_numa` |  |
| Session migration | `MTL_FLAG_TX_VIDEO_MIGRATE` and `MTL_FLAG_RX_VIDEO_MIGRATE` move a video session to another scheduler when its scheduler is busy. | `*MtAdminMigrate*`<br>`*St20TxSessionLockMigratedTest.*` | `NoCtxTest.init_mode_migrate_quota_across_numa` |  |
| SPR tuning | The st20p converters use non-temporal stores on Sapphire, Emerald, and Granite Rapids. `MTL_FLAG_SPR_TUNING_ON` uses them on each CPU, `MTL_FLAG_SPR_TUNING_OFF` on no CPU. `mtl_init()` refuses the two flags together. | `MtlInitParams.*SprTuning*`<br>`MtSprTuningInitTest.*`<br>`*MtSprTuningCpuTest.*`<br>`*MtSprTuningEaxTest.*` |  |  |
| Log | `mtl_set_log_level()` sets the log level. `mtl_set_log_printer()` and `mtl_openlog_stream()` send the log to the application. |  | `Misc.log_*`<br>`Misc.thread_setname` |  |

## Instance: network control

The control traffic of a port: ARP, IGMP, DHCP, and the UDP source port.

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| ARP | MTL finds the MAC address of a unicast destination with ARP. | `CniArpBounds.*` |  |  |
| Multicast | MTL joins a multicast group with IGMP for each RX session. `MTL_FLAG_NO_MULTICAST` sends no join, for an SDN switch that sends the stream directly. | `CniIgmpBounds.*`<br>`CniRxNoInstance.*` |  | `tests/single/st20p/test_multicast.py::test_st20p_multicast`<br>`tests/single/st30p/test_st30p.py::test_st30p_multicast`<br>`tests/single/st40p/test_st40p.py::test_st40p_multicast_with_compliance`<br>`tests/dual/st20p/test_mode/test_multicast.py::test_multicast_dual`<br>`tests/dual/st30p/test_mode/test_multicast.py::test_multicast_dual`<br>`tests/dual/st40p/test_mode/test_mode.py::test_mode_dual` |
| DHCP | With `net_proto` set to `MTL_PROTO_DHCP`, MTL gets the IP address of the port from a DHCP server. | `CniDhcpBounds.*`<br>`*CniDhcpShortValue.*` |  |  |
| Control packet RX | The CNI path takes the control packets (ARP, IGMP, PTP, DHCP) out of the RX queues and checks each header. | `CniRxBounds.*` |  |  |
| UDP source port | `MTL_FLAG_MULTI_SRC_PORT` lets an ST 2110-20 TX session send from more than one UDP source port. `MTL_FLAG_RANDOM_SRC_PORT` selects a random source port. | `St20TxUpdateDestinationTest.*SourcePort*` | `NoCtxTest.init_mode_pacing_*_multi_src` |  |

## DMA

The DMA devices (`dma_dev_port`) that copy the RX video payload and the converted frames.

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| DMA device lifecycle | `dma_dev_port` of the init parameters lists the DMA devices. `mtl_udma_create()` and `mtl_udma_free()` open and close a DMA device. |  | `Dma.create_*` | `tests/single/dma/test_dma.py::test_dma_setup_get` |
| DMA copy and fill | `mtl_udma_copy()` and `mtl_udma_fill()` copy and fill memory, with a sync or an async completion. |  | `Dma.copy*`<br>`Dma.fill*` |  |
| DMA memory map | `mtl_dma_map()` maps an application buffer for the DMA device. `mtl_dma_mem_alloc()` gives memory that is mapped. | `MtMapAddTest.*` | `Dma.map*`<br>`Dma.mem_*` |  |
| DMA auto | `MTL_FLAG_DMA_AUTO` finds a free DMA device (IOAT or DSA) on the NUMA node of each port. | `MtDmaAutoProbeTest.*`<br>`*MtDmaAutoIdTest.*` | `Dma.auto_each_port` | `tests/single/dma/test_dma.py::test_dma_auto_st20p` |

## TX pacing way

The pacing way (`pacing`, `ST21_TX_PACING_WAY_*`) sets how MTL puts each packet on the wire at its time.

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| RL pacing | `ST21_TX_PACING_WAY_RL` paces the packets with the rate limiter of the NIC. MTL sends pad packets to keep the rate. | `*St20TxRlPlan*`<br>`*St20TxRlDrain*`<br>`*St20TxRlReclaim*`<br>`*St20TxRlRelease*`<br>`*St20TxRlAnchor*`<br>`*St20TxRlTail*`<br>`*St20TxRlPadSizeTest.*`<br>`*St20TxRlModelTest.*`<br>`*St20TxRlQueueAhead.*`<br>`*St20TxRlIdleCost.*`<br>`*St20TxRlStallContract.*`<br>`MtDevPacingTest.*Rl*`<br>`MtDevSetTxBpsTest.*`<br>`*MtDevSetTxBpsNoShaperTest.*` | `NoCtxTest.init_mode_pacing_rl_*`<br>`NoCtxTest.st20_tx_rl_130_rates_one_at_a_time` | `tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_load -k rl`<br>`tests/single/backends/test_backends.py::test_backend_pf -k rl` |
| RL pad training | Before the first frame, MTL measures the pad interval that keeps the rate limiter on the frame rate. A failed training gives a fixed interval. | `*St20TxRlTrain*`<br>`St20TxRlPreTrainTest.*`<br>`St20TxRlTrainingFallbackTest.*`<br>`St20TxRlPlanTest.UserPadIntervalHolds` |  |  |
| RL warm-up | MTL fills the rate limiter before the first packet of each frame, so that the first packet leaves at its time. | `St20TxRlWarmUpTest.*`<br>`St20TxRlFastClockTest.*`<br>`St20TxRlAbsorb.*`<br>`St20TxRlCatchUpBound.*`<br>`St20TxRlPlanArming.*`<br>`St20TxRlCachedPacingTest.*` |  |  |
| RL VRX limit | The RL transmitter counts each frame with a packet that can reach the receiver after its ST 2110-21 drain slot (`vrx_frames`). The statistics dump reports it as an error. | `*St20TxRlVrx*` | `NoCtxTest.st20p_redundant_1080p59_s8_equal_vrx_margin` |  |
| RL overload | More RL sessions than one scheduler can serve make the frames late. MTL writes a VRX warning and a fall-behind warning to the log. |  | `NoCtxTest.st20p_rl_staged_overload_is_loud` |  |
| RL to TSC fallback | When the NIC cannot give a rate limit, MTL uses TSC pacing. An SD format falls back to TSC too. | `MtDevPacingTest.AutoRlQueueRateLimitFailureFallsBackToTsc`<br>`MtDevPacingTest.IavfTmAutoRl*` | `NoCtxTest.st20p_tsc_pacing_after_rl_process_full_fps` | `tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_sd_downgrade` |
| TSC pacing | `ST21_TX_PACING_WAY_TSC` paces the packets with the CPU timestamp counter. | `*St20TxTrsPacingWays.*/Tsc`<br>`*St20TxNonRlUntouched.*`<br>`*St20TxFrameStampWayTest.*`<br>`MtDevPacingTest.*Tsc*` | `NoCtxTest.init_mode_pacing_tsc_*`<br>`NoCtxTest.st20p_tx_epoch_onward_recovers_after_ptp_step_tsc_pacing` | `tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_load -k tsc`<br>`tests/single/backends/test_backends.py::test_backend_pf -k tsc` |
| TSC narrow pacing | `ST21_TX_PACING_WAY_TSC_NARROW` sends each packet on its own, so that the stream fits the narrow sender type. | `*St20TxSessionVisitExplicitWayTest.*TscNarrow*`<br>`*St20TxTrsFuzz.*Narrow*` |  | `tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_x_pacing -k tsc_narrow` |
| TSN pacing | `ST21_TX_PACING_WAY_TSN` gives each packet a launch time, and the NIC sends it at that time. It needs a PF with TX timestamps (E830). | `*St20TxTrsPacingWays.*/Tsn`<br>`MtDevPacingTest.*Tsn*`<br>`MtlInitParams.*Tsn*`<br>`*MtDevTxFlushTsnTest.*` | `NoCtxTest.*_pf_tsn_pacing` | `tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_phc -k tsn`<br>`tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_tsn_rejected_without_txpp` |
| PTP pacing | `ST21_TX_PACING_WAY_PTP` paces the packets with the PTP time of the built-in PTP client. | `*St20TxTrsPacingWays.*/Ptp`<br>`MtDevPacingTest.ExplicitPtp*` |  | `tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_phc -k ptp` |
| Best effort pacing | `ST21_TX_PACING_WAY_BE` sends the packets with no pacing. | `*St20TxTrsPacingWays.*/Be`<br>`St20TxBePacing.*`<br>`MtDevPacingTest.IavfTmBe*` | `NoCtxTest.init_mode_pacing_be_rss_l3` |  |
| Auto pacing | `ST21_TX_PACING_WAY_AUTO` selects the pacing way from the NIC and the format. | `MtDevPacingTest.Auto*`<br>`St30TxPacingTest.AutoWithFourMsPtimePacesTsc` | `NoCtxTest.uninit_rx_only_64_queues_is_fast` | `tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_auto` |
| Audio pacing way | An ST 2110-30 session takes the RL, TSC, or auto pacing way. RL refuses a packet time of 4 ms, and auto selects TSC for it. | `St30TxPacingTest.Explicit*`<br>`St30TxPacingTest.Auto*`<br>`*St30TxRlProfilingTest.*`<br>`St30TxRlPadsTest.*` | `St30_tx.audio_pacing_ways` |  |

## ST 2110-21 timing

The time of the packets on the wire: ST 2110-21 for video, the epoch of each media type.

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| Sender type: narrow, wide, linear | `pacing` of `st21_pacing` (`ST21_PACING_NARROW`, `ST21_PACING_WIDE`, `ST21_PACING_LINEAR`) sets the sender type of ST 2110-21. | `*St20TxRlVrxFaults.*`<br>`*St20TxRlVrxFaultRows.*`<br>`St20TxPreFillSnap.*`<br>`St20TxRlPlanTest.WidePacingHolds` | `NoCtxTest.st20p_default_timestamps*` | `tests/single/st20p/test_pacing.py::test_st20p_pacing`<br>`tests/dual/st20p/pacing/test_pacing.py::test_pacing_dual`<br>`tests/single/st20p/test_pacing_way.py::test_st20p_pacing_way_x_pacing` |
| Frame start time | The first packet of a frame leaves at the epoch plus the TRO of ST 2110-21. MTL counts a late frame and a frame that it drops. | `St20TxEpochTest.*`<br>`St20TxInterlacedFieldEpochTest.*`<br>`*St20TxExactEpochTest.*`<br>`St20TxFrameStampTest.*`<br>`StEpochTai.*`<br>`St20TxLead.*`<br>`*St20TxFrameBeginTest.*`<br>`*St20TxRoundBudget.*`<br>`*St20TxRoundLoads.*` | `NoCtxTest.st20p_default_timestamps*` | `tests/single/rx_timing/` |
| Packet spacing in the frame | MTL spreads the packets of a frame over the active time of the frame (TRS of ST 2110-21). | `*St20TxTrsPacingWays.*`<br>`*St20TxTrsFuzz.*`<br>`*St20TxTransmitterBoundaryTest.*` | `NoCtxTest.st20p_tx_packets_are_spread_over_frame_pf_tsn_pacing` |  |
| RX timing parser | `ST20_RX_FLAG_TIMING_PARSER_STAT` and `ST20_RX_FLAG_TIMING_PARSER_META` measure the ST 2110-21 values of the received stream: Cinst, VRX, the frame start, and the RTP offset. | `St20RxTp*`<br>`St20RxInterlacedTpPhaseTest.*`<br>`St20RxBurstSelectAttachTest.TimingParser*`<br>`*St20RxBurstSelectFeatureTest.*/timing_parser` | `St20p.digest_1080p_s1`<br>`St20p.digest_1080i_s2`<br>`St20p.query_params`<br>`St20p.rx_timing_parser_critical`<br>`St20_rx.timing_parser_critical` | `tests/single/rx_timing/`<br>`tests/single/st20/test_rtp_user_pacing.py::test_st20_rtp_user_pacing` |
| Audio RX timing parser | `ST30_RX_FLAG_TIMING_PARSER_META` measures the packet times of a received ST 2110-30 stream. |  | `St30_rx.timing_parser_meta` |  |

## Common session features

The features that the sessions of each media type share.

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| ST 2022-7: RX merge | A redundant RX session takes the packets of two ports and keeps the first copy of each. A loss on one path does not make a gap. | `St20RxRedundancy*`<br>`St30RxRedundancyTest.*`<br>`St40RxRedundancyTest.*`<br>`*RxRedundantIpTest.*`<br>`St20RxDmaRedundantTest.*`<br>`St20pRxPktConvertRedundantTest.*` | `St20p.redundant_stats`<br>`St30p.redundant_stats`<br>`St40p.redundant_stats` | `tests/single/st20p/test_redundant.py::test_st20p_redundant`<br>`tests/single/st22p/test_redundant.py::test_st22p_redundant`<br>`tests/single/gstreamer/anc_format/test_anc_format.py -k redundant` |
| ST 2022-7: TX on two ports | A redundant TX session sends each packet on two ports. | `*St20TxRedundantLegTest.*`<br>`St30TxRedundantAllocTest.*`<br>`St40TxRedundantAllocTest.*`<br>`*PoolSizeTest.*Redundant*` |  | `tests/dual/performance/test_vf_perf_dualhost.py::test_tx_redundant` |
| ST 2022-7: path delay | The second path can come later than the first. The RX session merges the two paths in its time window. |  | `NoCtxTest.st30p_redundant_latency`<br>`NoCtxTest.st20p_redundant_latency_drops_even_odd` |  |
| ST 2022-7: loss on each path | Each path loses other packets. The RX session gives full frames. | `St30RxCorruptionTest.Redundancy*` | `NoCtxTest.st20p_redundant_latency_drops_even_odd` | `tests/single/gstreamer/anc_format/test_anc_format.py -k "redundant and gap"` |
| ST 2022-7: failover | The primary path stops. The RX session goes on with the second path. |  | `NoCtxTest.st30p_redundant_latency2` |  |
| ST 2022-7: capacity | The highest count of redundant sessions on one core and on more cores. |  |  | `tests/dual/performance/test_vf_perf_dualhost.py::test_tx_redundant`<br>`tests/dual/performance/test_vf_perf_dualhost.py::test_rx_redundant` |
| User pacing | With `ST20_TX_FLAG_USER_PACING`, the application gives the time of each frame (`timestamp`). MTL sends the frame at the nearest epoch. | `St20TxRtpUserPacingTest.*`<br>`St20TxSyncPacingTest.*UserPacing*`<br>`St30TxPacingTest.*UserPacing*`<br>`St40TxPacingTest.*UserPacing*` | `*user_pacing*-*exact_user_pacing*` | `tests/single/st20/test_rtp_user_pacing.py::test_st20_rtp_user_pacing -k "user_pacing and not exact"`<br>`tests/single/st20p/test_drop_when_late.py::test_st20p_drop_when_late` |
| Exact user pacing | With `ST20_TX_FLAG_EXACT_USER_PACING`, MTL sends the first packet at the exact time that the application gives, not at an epoch. | `*Exact*User*`<br>`*St20TxRtpGateSnapTest.*Exact*`<br>`*St30TxExactEpochTest.*` | `*exact_user_pacing*` | `tests/single/st20/test_rtp_user_pacing.py::test_st20_rtp_user_pacing -k exact_user_pacing` |
| User pacing offset jitter | The time of each frame from the application moves a little from frame to frame. MTL keeps the frames on their epochs. |  | `*offset_jitter` |  |
| User timestamp | With `ST20_TX_FLAG_USER_TIMESTAMP`, the application gives the RTP timestamp of each frame. | `*UserTimestamp*`<br>`St20TxSyncPacingTest.St22FrameStep*` | `St30_rx.frame_user_timestamp`<br>`St40_rx.frame_user_timestamp`<br>`St20p.ext_digest_1080p_convert_s2`<br>`St22p.digest_st22_s2`<br>`St22_tx.rtp_user_pacing_nearest_epoch` |  |
| Lip sync of video, audio, and ANC | Video, audio, and ANC sessions with the same user timestamp leave at the same time and carry RTP timestamps of the same instant. | `MultiEssenceUserTimestampSyncTest.*` | `TxUserTimestampSync.*` |  |
| Default timestamps | With no user pacing, MTL gives each frame the next epoch and its RTP timestamp. | `St20TxSyncPacingTest.NormalCursorDerivation`<br>`St20TxSyncPacingTest.TimestampIsIgnoredWithoutUserPacing` | `NoCtxTest.*default_timestamps*`<br>`*.tx_no_epoch_drop` |  |
| Drop when late | With `ST20P_TX_FLAG_DROP_WHEN_LATE`, the pipeline drops a frame that comes after its epoch and tells the application. | `St22PipelineTxDropWhenLate.*`<br>`PipelineTxNotifyFrameLate.*`<br>`StFrameIsLate.*`<br>`St20TxEpochTest.*Late*` | `St22p.tx_drop_when_late`<br>`St30p.frame_is_late`<br>`St40p.frame_is_late`<br>`*.tx_user_pacing_no_epoch_drop` | `tests/single/st20p/test_drop_when_late.py::test_st20p_drop_when_late` |
| RTP timestamp epoch | With `ST20_TX_FLAG_RTP_TIMESTAMP_EPOCH`, the RTP timestamp is the epoch of the frame, with no TR offset. | `St20TxSyncPacingTest.FrameTaskletRtpTimestamp*`<br>`RtpTimestampRoundingTest.*`<br>`St20TxEpochTest.RequiredTaiRoundingToZero*` |  |  |
| Static pad | `ST20_TX_FLAG_ENABLE_STATIC_PAD_P` uses a static RL pad interval. MTL has this interval for the E810 only. The feature is off by default. | `St20TxRlPlanTest.StaticPadIntervalHolds` |  |  |
| Simulated packet loss | `ST20_RX_FLAG_SIMULATE_PKT_LOSS` drops RX packets on purpose, to test the loss paths. `MTL_FLAG_REDUNDANT_SIMULATE_PACKET_LOSS` drops packets on each redundant path. | `*St20RxBurstSelectFeatureTest.*/simulated_loss`<br>`St20RxBurstSelectAttachTest.SimulatedLoss*` | `St30p.rx_simulate_pkt_loss`<br>`St20p.digest_rtcp_s1`<br>`St20_rx.digest_rtcp_s3`<br>`St22_rx.digest_rtcp_s2`<br>`St22p.digest_st22_s2_rtcp` |  |
| Loss count | The RX session counts the lost packets from the RTP sequence numbers. | `St20RxLossEstimateTest.*`<br>`St40RxBitmapSeqStatsTest.*`<br>`St40RxFmdTest.SeqGapCountsLostPackets` | `NoCtxTest.st40i_split_seq_gap_reports_loss` | `tests/single/gstreamer/anc_format/test_anc_format.py::test_st40p_rx_seq_loss_logged` |
| Change the destination | `st20_tx_update_destination()` and the same call of each TX type send to a new address while the session runs. | `St20TxUpdateDestinationTest.*` | `*update_dest*` |  |
| Change the source | `st20_rx_update_source()` and the same call of each RX type receive from a new address while the session runs. |  | `*update_source*` |  |
| Session statistics | `st20_tx_get_session_stats()` and the same call of each type give the packet and frame counts. The reset call sets them to zero. | `St20RxStats*`<br>`St20Stats.*`<br>`St30RxStatsTest.*`<br>`St40RxStatsTest.*`<br>`St20TxSessionStatsTest.*`<br>`*St20TxSessionStats*`<br>`St20TxStatDumpTest.*` | `*session_stats_reset`<br>`St20p.rx_*_stats_concurrent_free_no_uaf` |  |
| Session parameters | The query calls give the queue meta, the frame size, and the frame count of a session. |  | `*query_params` |  |
| Create and free | Each session type creates and frees the sessions. The create call refuses bad parameters and a session count above the limit. | `St20TxAttachFails.*`<br>`St20RxAttachFails.*`<br>`*PipelineTxCreate.*`<br>`*PipelineRxCreate.*` | `*create_free_*`<br>`*create_expect_fail*` |  |
| Create after start | The application creates the sessions after `mtl_start()`. |  | `*after_start*` |  |
| Frame buffer count | `framebuff_cnt` sets the frame buffers of a session. The create call refuses a count out of range. | `St20TxPoolSizeTest.*`<br>`St30TxPoolSizeTest.*`<br>`St40TxPoolSizeTest.*`<br>`St30RxFramePoolTest.*`<br>`St20RxFramePoolTest.*` | `*create_expect_fail_fb_cnt`<br>`St30_tx.get_framebuffer*`<br>`St40_tx.get_framebuffer*`<br>`St20_tx.get_framebuffer*` |  |
| Ring size | `rtp_ring_size` sets the ring of an RTP level session. The create call refuses 0 and a size that is not a power of two. | `St20RxRingTimeTest.*`<br>`St30RxRtpRingTest.*`<br>`UtTxRingTest.*` | `*create_expect_fail_ring_sz` |  |
| Block get | With `ST20P_TX_FLAG_BLOCK_GET` and `ST20P_RX_FLAG_BLOCK_GET`, the get frame call waits for a frame up to a timeout. | `*PipelineTxBlocking.*`<br>`*PipelineRxBlocking.*`<br>`*St20PipelineRxBlocking.*`<br>`PipelineTxWakeBlock.*`<br>`St22PipelineTxEncodeBlocking.*` | `St20p.digest_1080i_s2`<br>`St20p.tx_ext_frame_manual_release_two_phase`<br>`St20p.put_frame_abort`<br>`St20p.session_stats_reset`<br>`St22p.digest_st22_s2` |  |
| Put frame abort | A put frame call that waits ends when the session stops. |  | `*.put_frame_abort` |  |
| Thread safety of a pipeline | Many threads call one pipeline session at the same time. A call on a freed session gives an error and no crash. | `*Concurrency*`<br>`PipelineStaleHandle.*`<br>`PipelineTxFrameDone.*`<br>`St20pTxCallbackFree.*` | `St20p.rx_*_stats_concurrent_free_no_uaf` |  |
| Thread safety of a session | The session lock keeps the tasklet, the control calls, and the callbacks of one session from a race. | `*SessionLock*` |  |  |
| TX from many application threads | Many application threads put frames into one TX pipeline session. |  | `NoCtxTest.st20p_tx_multithread_stability` |  |
| PCAP dump | `st20_rx_pcapng_dump()` and the same call of each RX type write the received packets to a pcapng file. | `*St20RxPcapDumpTest.*`<br>`St20RxPcapTimestampTest.*` | `*pcap*dump` |  |
| Dedicated TX queue | `ST30_TX_FLAG_DEDICATE_QUEUE` and `ST40_TX_FLAG_DEDICATE_QUEUE` give the session its own TX queue, not the shared queue. | `*TxPool*Test.*Dedicated*` | `St30p.digest_s3`<br>`St40_rx.mix_s2` |  |
| Force NUMA | `ST20_TX_FLAG_FORCE_NUMA` puts the CPU and the memory of the session on the NUMA node that `socket_id` gives. The feature can go away. | `St30PipelineTxCreate.*` |  |  |
| Data path only | With `ST20_RX_FLAG_DATA_PATH_ONLY`, MTL adds no flow rule and no multicast join for the session. The application does it. The feature can go away. | `MtRxqNoFlowTest.DedicatedQueueHandedOutWithoutFlowRule` | `NoCtxTest.init_*_queues*` |  |
| Destination MAC | `ST20_TX_FLAG_USER_P_MAC` lets the application give the destination MAC address, so that MTL sends no ARP request. |  |  |  |
| Source IP filter | `mcast_sip_addr` of each RX session sets a source-specific multicast filter. MTL does not filter the unicast packets by the source IP address. |  |  |  |

## Experimental API

`include/experimental/mtl_session.h`: one API for video, compressed video, audio and ancillary data. `tests/integration_tests/session_api/README.md` maps each KahawaiTest case of the pipelines to one of this API. `SessionLoopbackTest` tests it on `kernel:lo` too, see [unit tests](unit.md).

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| Open | `mtl_open()` starts MTL from a text with the ports. | `MtlOpen*` |  |  |
| Create, update and free | `mtl_session_create()` refuses each wrong setting with its name. `mtl_session_update()` changes the addresses. `mtl_session_stop()` ends all waits, also from a signal handler, `mtl_session_drain()` waits for the last frames, and `mtl_session_free()` drops them. | `MtlSession*` | `Session*.create_and_free`<br>`Session*.most_sessions`<br>`Session*.wrong_settings`<br>`Session*.update_*` |  |
| Frames | `mtl_frame_acquire()`, `mtl_frame_submit()` and `mtl_frame_release()` send and receive the content in each format, size and frame rate. | `MtlSessionTest.*` | `Session*.digest*`<br>`Session*.release_without_submit`<br>`Session*.slow_sender` |  |
| Media time | A frame leaves at its media time plus `delay_ns`, and arrives with this time. A late frame is not sent. | `MediaTime*`<br>`LoopbackTime.*` | `Session*.media_time`<br>`Session*.late_frames`<br>`SessionVideo.one_programme_of_all_media` |  |
| Status | `mtl_session_check()` finds problems and says them in one line. It counts the frames by cause, and the packets of each leg. | `MtlSessionCheckTest.*`<br>`MediaStatus*`<br>`RxMediaTest.*`<br>`LoopbackStatus.*` | `Session*.digest*`<br>`Session*.late_frames`<br>`Session*.incomplete_frames`<br>`Session*.two_legs` |  |
| Wake descriptor | MTL writes to the eventfd `wake_fd` when a frame is there, or when a problem comes or goes. | `MtlSessionWakeTest.*` | `Session*.wake_fd` |  |
| Loss | A receiver gives a frame that lost packets with its cause, or asks for the packets again. |  | `Session*.incomplete_frames`<br>`Session*.retransmit` |  |
| ST 2022-7 | A session with two legs sends and receives on two ports. |  | `Session*.two_legs` |  |

## Video pipeline

The ST 2110-20 and ST 2110-22 pipeline API (`st20p_*`, `st22p_*`): formats, conversion, frames.

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| Frame rates | The video sessions take each frame rate of `enum st_fps`, from 23.98 to 120 fps. | `StFrameRateToStFps.*`<br>`StFramePeriodNs.*`<br>`*OneThousandOneRates*`<br>`Main.frame_rate_to_st_fps` | `NoCtxTest.st20p_default_timestamps_*`<br>`St20_*.*fps*`<br>`St22_rx.fps_*` | `tests/single/st20p/test_fps.py::test_st20p_fps`<br>`tests/dual/st20p/fps/`<br>`tests/single/st22p/test_fps.py::test_st22p_fps -k JPEG-XS` |
| Resolutions | The video sessions take each resolution from 480i to 4320p (8K). |  | `NoCtxTest.st20p_default_timestamps_*`<br>`St20_rx.digest_ooo_slice_4320p`<br>`St20_rx.digest_frame_4096_2160*`<br>`St22p.digest_st22_4k_s1` | `tests/single/st20p/test_resolutions.py::test_st20p_resolutions`<br>`tests/dual/st20p/resolutions/`<br>`tests/dual/gstreamer/video_resolution/` |
| Transport formats | The ST 2110-20 sampling and bit depth of the wire (`transport_fmt`): YUV 4:2:2 8, 10, and 12 bit, YUV 4:4:4, and RGB. | `Main.fmt_*`<br>`Main.st20_pgroup_and_fmt_name`<br>`Main.st20_frame_size`<br>`St10Conversions.*` | `St20_rx.digest_frame_s4_8bit`<br>`St20_rx.digest_frame_s4_10bit`<br>`St20_rx.digest_frame_4096_2160_fps59_94_12bit_yuv444_s1` | `tests/single/st20p/test_transport_format.py::test_st20p_transport_format` |
| Frame format conversion | The pipeline converts between the frame format of the application (`input_fmt`, `output_fmt`) and the transport format. | `Cvt.rfc4175*`<br>`Cvt.yuv422p16le*`<br>`Cvt.st_frame_convert*`<br>`*St20pNtConvert*`<br>`St20pTxNtConvertTest.*`<br>`St20pRxNtConvertTest.*` | `St20p.digest_1080p_s1`<br>`St20p.digest_1080p_internal_s2`<br>`St20p.ext_digest_1080p_convert_s2`<br>`St20p.rx_dedicated_ext_digest_1080p_convert_s2` | `tests/single/st20p/test_format_conversion.py`<br>`tests/single/st20p/test_input_formats.py`<br>`tests/single/st20p/test_format.py::test_format`<br>`tests/single/st20p/test_rgb24.py`<br>`tests/single/st20p/test_rgb24_multiple.py`<br>`tests/dual/ffmpeg/test_rx_ffmpeg_tx_ffmpeg_rgb24_dual.py`<br>`tests/dual/gstreamer/video_format/` |
| No conversion | When the frame format is the transport format, the pipeline sends and receives the frames with no conversion. | `Main.fmt_equal_transport` | `St20p.*no_convert*`<br>`St20p.transport_yuv422p10le` |  |
| RX packet conversion | With `ST20P_RX_FLAG_PKT_CONVERT`, the RX pipeline converts each packet when it comes, not the full frame at the end. | `St20pRxPktConvert*`<br>`*St20pRxPktConvertRowTest.*`<br>`*St20pRxPktConvertStageTest.*` | `St20p.*packet_convert*` |  |
| TX block conversion | The TX pipeline converts the frame in blocks of lines, so that the first packets leave before the conversion ends. | `*St20pTxConvertBlock*` | `St20p.digest_1080p_convert_block*` |  |
| Non-temporal store | The converters write the frame with non-temporal stores. `ST20P_TX_FLAG_DISABLE_NT_CONVERT` and `ST20P_RX_FLAG_DISABLE_NT_CONVERT` turn this off. | `*NtScratchTest.*`<br>`St20pNtConvertErrorTest.*` | `St20p.digest_1080p_convert_block_no_nt_s1` |  |
| DMA conversion | The converter can use a DMA device to move the frame. It goes back to the CPU when the DMA device fails. | `St20CvtDmaFallbackTest.*`<br>`*St20CvtDmaSkeletonTest.*` | `Cvt.dma_*` |  |
| Converter plugins | `st_plugin_register()` loads a converter or a codec from a shared library. The pipeline handles a plugin that fails or does not answer. | `StPlugin.*`<br>`*StPluginSession.*` | `St20p.plugin_register_*`<br>`St20p.digest_1080p_fail_interval`<br>`St20p.digest_1080p_timeout_interval`<br>`NoCtxTest.init_mode_pacing_tsc_iova_pa_st20p_timeout` |  |
| Interlaced video | With `interlaced`, a frame holds one field. MTL sends the two fields of a frame with their own field bit and time. | `St20TxInterlacedFieldEpochTest.*`<br>`St20RxInterlacedTpPhaseTest.*`<br>`St22RxFieldBudgetInterlacedTest.*`<br>`St20pTxConvertBlockFieldTest.*`<br>`*FieldsAnd16Bit*`<br>`Cvt.field_to_frame` | `St20p.digest_1080i_s2`<br>`St22p.digest_st22_1080i`<br>`St20_rx.digest20_field_slice_s3`<br>`St20_rx.detect_mix_*`<br>`NoCtxTest.st20p_user_pacing_interlaced` | `tests/single/st20p/test_interlace.py::test_st20p_interlace`<br>`tests/dual/st20p/interlace/`<br>`tests/single/st22p/test_interlace.py::test_st22p_interlace` |
| TX external frame | With `ST20P_TX_FLAG_EXT_FRAME`, the application gives its own frame buffers to the TX pipeline. MTL sends from them with no copy. | `St20TxExtFrameDoneTest.*`<br>`St20TxZeroCopy*`<br>`*St20TxZeroCopyLazyTest.*` | `St20p.ext_digest_*`<br>`St20_tx.ext_frame_mix_s3`<br>`St20_tx.set_ext_frame_expect_fail`<br>`St22p.digest_st22_s2_ext` | `tests/single/st20p/test_fps.py::test_st20p_fps -k gstreamer` |
| RX external frame | With `ST20P_RX_FLAG_EXT_FRAME`, the application gives the frame buffers that the RX pipeline fills. | `St20RxExtFrameTest.*` | `St20p.rx_ext_digest_1080p_no_convert_s2`<br>`St20p.rx_create_expect_fail_packet_convert_ext_frame`<br>`St20_rx.ext_frame_*` | `tests/single/st20p/test_integrity.py::test_integrity -k gstreamer` |
| Dedicated RX external frame | The application gives one buffer of the frame size for each frame buffer of the RX pipeline. | `St20RxExtFrameTest.Dedicated*` | `St20p.rx_dedicated_ext_*` |  |
| Dynamic external frame | The RX session asks the application for a buffer for each new frame (`query_ext_frame`). | `St20RxExtFrameTest.Queried*`<br>`St20pRxPktConvertTest.DynamicExtFramesRefusedAtCreate` | `St20_rx.dynamic_ext_frame_s3` |  |
| Manual release of a TX frame | With `ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE`, the application frees each external frame after MTL sent it. | `St20PipelineTxExtFrameRelease.*` | `St20p.tx_ext_frame_manual_release_two_phase` |  |
| Line padding | A frame line can have more bytes than the pixels (`linesize`). MTL skips the pad bytes. | `St20pTxConvertBlockRewriteTest.LargerLinesizeKeepsTheSessionLinesize`<br>`*St20RxDetectEndTest.*/linesize_too_small` | `St20p.*with_padding*`<br>`St20_rx.linesize_*` |  |
| Vsync | With `ST20P_TX_FLAG_ENABLE_VSYNC` and `ST20P_RX_FLAG_ENABLE_VSYNC`, MTL calls the application at each epoch. |  | `St20p.*digest*`<br>`St22p.*digest*` |  |
| RTCP retransmission | With `ST20_TX_FLAG_ENABLE_RTCP` and `ST20_RX_FLAG_ENABLE_RTCP`, the receiver asks for the lost packets with an RTCP NACK, and the sender sends them again. | `MtRtcpTxParseNack.*`<br>`RtcpNackAttack.*`<br>`RtcpCopyPoolTest.*`<br>`RtcpTxBufferResetTest.*`<br>`*RtcpCopyPoolParityTest.*`<br>`*St20TxRtcpPoolTest.*`<br>`*St20TxSessionVisitRtcpTest.*`<br>`*St20RxBurstSelectFeatureTest.*/rtcp_rx` | `*rtcp*`<br>`St22pRtcp.*` | `tests/single/kernel_socket/kernel_lo_st20p/test_kernel_lo_st20p_rtcp_nack.py::test_kernello_st20p_rtcp_nack`<br>`tests/single/st40p/test_st40p.py::test_st40p_rtcp` |
| Disable bulk | `ST20_TX_FLAG_DISABLE_BULK` moves the objects of the internal rings one at a time, not in bulk. It can make the performance lower. | `St20TxPreFillSnap.SnappedStartKeepsNarrowVrxOnEveryPhase` |  |  |
| RX burst size | `rx_burst_size` of `struct st20_rx_ops` sets the packets that MTL reads from the queue in one call. |  |  |  |
| Incomplete frames | With `ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME`, the RX session gives a frame that lost packets, and marks it incomplete. | `St20RxSlotTest.Incomplete*`<br>`St20RxCallbackRefusalTest.*`<br>`St20PipelineRxTest.RefusedIncomplete*`<br>`St20pRxPktConvertTest.Incomplete*` | `St22_rx.fps_1080p_s2`<br>`St20_rx.frame_meta_1080p_fps59_94_s1`<br>`St30p.rx_simulate_pkt_loss` |  |
| User meta | The application adds its own data (`user_meta`) to a TX frame. The RX side gets the data with the frame. | `St20RxUserMetaTest.*` | `St20p.digest_user_meta_s2`<br>`St20_rx.frame_meta_1080p_fps59_94_s1` |  |
| Format auto detect | With `ST20_RX_FLAG_AUTO_DETECT`, the RX session finds the resolution, the frame rate, and the scan of the stream. | `*St20RxBurstSelectDetectTest.*`<br>`*St20RxDetectEndTest.*`<br>`St20RxBurstSelectAttachTest.*Detect*`<br>`St20pRxPktConvertTest.AutoDetectRefusedAtCreate` | `St20_rx.detect_*`<br>`St20p.digest_1080p_s1`<br>`St20p.rx_ext_digest_1080p_no_convert_s2` |  |
| RX copy threads | With `ST20_RX_FLAG_USE_MULTI_THREADS`, two threads process the RX packets of a frame level session. | `St20RxPktLcoreTest.*`<br>`St20RxFrameMemcpyTest.PktLcore*`<br>`St20pRxPktConvertTest.SessionsWithPktLcoreRefusedAtCreate` |  |  |
| Plugins of FFmpeg and GStreamer | The MTL plugins of FFmpeg and GStreamer send to and receive from RxTxApp. |  |  | `tests/single/cross_app/test_cross_app.py::test_cross_app`<br>`tests/dual/ffmpeg/`<br>`tests/dual/gstreamer/` |

## ST 2110-20 session API

The ST 2110-20 session API (`st20_tx_*`, `st20_rx_*`): levels, packing, and offloads.

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| Frame level | `ST20_TYPE_FRAME_LEVEL` sends and receives full frames. | `St20RxSlotTest.*`<br>`St20RxBitmap*`<br>`St20RxFirstPktIdxTest.*` | `St20_rx.digest_frame_*`<br>`St20_tx.frame_*`<br>`St20_tx.mix_s3` |  |
| RTP level | `ST20_TYPE_RTP_LEVEL` gives the RTP packets to the application, and the application builds them. | `*St20RxRtpCheckTest.*`<br>`St20TxRtpGateSnapTest.*` | `St20_rx.*rtp*`<br>`St20_tx.*rtp*`<br>`St20_rx.mix_s2` |  |
| Slice level | `ST20_TYPE_SLICE_LEVEL` gives the frame to the application in slices of lines, before the frame is complete. | `*St20RxBurstSelectFeatureTest.*/slice` | `St20_rx.*slice*` |  |
| Packing | `packing` (`ST20_PACKING_BPM`, `ST20_PACKING_GPM`, `ST20_PACKING_GPM_SL`) sets how the pixels fill the packets. | `*St20TxBuildOracleTest.*`<br>`*St20TxBuildOracleFrameTest.*`<br>`*St20TxRlTrainLineTailTest.*`<br>`St20RxFirstPktIdxTest.GpmSl*` | `St20_rx.digest_frame_s3`<br>`St20_rx.digest_*_s3`<br>`St20_rx.linesize_digest_crosslines_s3` | `tests/single/st20p/test_packing.py::test_st20p_packing`<br>`tests/dual/st20p/packing/`<br>`tests/single/st20p/test_transport_format.py::test_st20p_packing_transport_format` |
| RTP packet size | `rtp_pkt_size` sets the size of the RTP packets of an RTP level session. | `*St20TxRtpPktSize*` | `St20_tx.rtp_pkt_size`<br>`St22_tx.rtp_pkt_size`<br>`St20_rx.digest_rtp_1080p_fps59_94_s1_pkt*` |  |
| Packets out of order | The RX session puts the packets that come out of order in their place in the frame. | `St20RxReorderTest.*`<br>`St20RxReorderWideTest.*` | `St20_rx.digest_ooo_*` |  |
| Header split | With `ST20_RX_FLAG_HDR_SPLIT`, the NIC writes the payload into the frame and the headers into other buffers. | `St20RxHdrSplitTest.*`<br>`*St20RxHdrSplitSecondRowTest.*`<br>`St20RxBurstSelectAttachTest.HeaderSplit*` | `NoCtxTest.init_mode_st20_rx_hdr_split` |  |
| RX DMA offload | With `ST20_RX_FLAG_DMA_OFFLOAD`, a DMA device copies the RX payload into the frame. | `St20RxDmaTest.*`<br>`St20RxDmaOffloadTest.*`<br>`St20RxDmaRedundantTest.*`<br>`*St20RxSessionVisitTest.*`<br>`*St20RxBurstSelectFeatureTest.*/dma` | `St20_rx.digest_ooo_slice_4320p`<br>`St20_rx.linesize_digest_ext_s3` | `tests/dual/performance/test_vf_perf_dualhost.py::test_rx -k "dma and not no_dma"` |
| User frame | With `uframe_size`, the RX session gives each packet to the application, which writes the pixels into its own frame. | `*St20RxBurstSelectFeatureTest.*/user_frame` | `St20_rx.uframe_mix_s2`<br>`St20_rx.detect_uframe_mix_s2` |  |
| RX packet checks | The RX session drops a packet with a bad header, a bad size, or a bad line number, and counts it. | `St20RxHeaderValidationTest.*`<br>`St20RxErrPacketsTest.*`<br>`St20RxBurstTest.*`<br>`*St20RxOracleTest.*` |  |  |
| TX packet build | The TX session builds the headers of each packet, and refuses a frame that it cannot build. | `*St20TxBuilderRefuseTest.*`<br>`*St20TxTaskletPendingBuilderTest.*`<br>`St20TxTaskletPendingTest.*`<br>`St20TxSessionVisitTest.*`<br>`*St20TxSessionVisitAttachTest.*` |  |  |

## ST 2110-22

Compressed video: the codec plugins, the JPEG XS stream, and the boxes of ST 2110-22.

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| JPEG XS codec plugin | The JPEG XS plugin encodes the TX frames and decodes the RX frames of a pipeline session. |  |  | `tests/single/st22p/test_codec.py::test_st22p_codec -k JPEG-XS`<br>`tests/single/st22p/test_format.py`<br>`tests/single/st22p/test_unicast.py::test_st22p_unicast` |
| Codec interface | A codec plugin takes the frames from the pipeline and gives them back, with a sync call or an async call. | `St22PipelineTxEncodeBlocking.*`<br>`St22PipelineRxBlocking.*`<br>`St22PipelineTxBlocking.*`<br>`St22PipelineConcurrency*`<br>`St22pRxVideoCallbackTest.*` | `St22p.codec_plugin_register_unregister`<br>`St22p.digest_st22_*` |  |
| Codec fault and timeout | The codec fails a frame or does not answer. The pipeline goes on with the next frame. |  | `St22p.digest_st22_1080p_fail_interval`<br>`St22p.digest_st22_1080p_timeout_interval` |  |
| Codestream size | The size of each codestream changes from frame to frame. |  | `St22p.digest_st22_1080p_rand_size` |  |
| Derive mode | When `input_fmt` is a codestream format, the TX pipeline sends the codestream of the application with no encoder. The RX pipeline gives the codestream with no decoder. |  | `St22p.digest_derive_s2` |  |
| Boxes | MTL adds the JPEG XS boxes of ST 2110-22 to the first packet of each frame. `ST22_TX_FLAG_DISABLE_BOXES` turns this off. | `St22RxBoxParseTest.*` | `St22_rx.digest_s2`<br>`St22_rx.digest_rtcp_s2` |  |
| Quality | The quality parameter of the codec sets the speed or the quality of the encoder. |  |  | `tests/single/st22p/test_quality.py::test_st22p_quality` |
| ST 2110-22 session API | `st22_tx_*` and `st22_rx_*` send and receive the codestream at the frame level or the RTP level. | `St22Rx*` | `St22_tx.*`<br>`St22_rx.*` |  |

## ST 2110-30 and ST 2110-31

Audio: PCM of ST 2110-30 and AES3 of ST 2110-31.

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| Sampling rate | `sampling` sets the sampling rate: 48 kHz or 96 kHz (`ST30_SAMPLING_48K`, `ST30_SAMPLING_96K`). | `Misc.MClkToTaiHandlesAudioSamplingRates` | `St30_tx.mix_48k_96_mix`<br>`St30_rx.digest_mix`<br>`St30_rx.frame_digest_max_channel_96k_24bit_ptime_mix_s5`<br>`St30p.digest_s3*` | `tests/single/st30p/test_st30p.py::test_st30p_sampling`<br>`tests/dual/st30p/st30p_sampling/`<br>`tests/dual/gstreamer/audio_format/` |
| PCM format | `fmt` sets the sample size: PCM 8, 16, or 24 bit (`ST30_FMT_PCM8`, `ST30_FMT_PCM16`, `ST30_FMT_PCM24`). | `St30FormatHelpers.*` | `St30_rx.digest_mix`<br>`St30_rx.frame_digest_max_channel_48k_*`<br>`St30_rx.frame_meta_pcm16_48k_2ch_s1`<br>`St30p.digest_s3` | `tests/single/st30p/test_st30p.py::test_st30p_format`<br>`tests/single/st30p/test_st30p.py::test_st30p_integrity`<br>`tests/dual/st30p/st30p_format/`<br>`tests/dual/st30p/integrity/` |
| AM824 (ST 2110-31) | `ST31_FMT_AM824` carries AES3 audio in AM824 words. | `Cvt.st31_am824_aes3_roundtrip` | `St30_rx.digest_st31_mix`<br>`St30_rx.frame_digest_stereo_ptime_mix_s5`<br>`St30p.digest_s3_block` |  |
| Packet time | `ptime` sets the audio time in one packet: 1 ms, 125 us, 250 us, 333 us, 4 ms, and the other values of `enum st30_ptime`. | `St30PacketTime.*`<br>`*St30TxExactEpochTest.*` | `*sub_ms_ptime*`<br>`St30_rx.frame_digest_*_ptime_mix_s5`<br>`St30p.digest_s3*` | `tests/single/st30p/test_st30p.py::test_st30p_ptime`<br>`tests/dual/st30p/st30p_ptime/` |
| Channels | `channel` sets the channel count, and the channel order of ST 2110-30 (M, DM, ST, LtRt, 51, 71, 222, SGRP). |  | `St30_rx.frame_digest_max_channel_*`<br>`St30p.digest_s3*` | `tests/single/st30p/test_st30p.py::test_st30p_channel`<br>`tests/dual/st30p/st30p_channel/` |
| Frame buffer size | `framebuff_size` of an ST 2110-30 session sets the audio data in one frame buffer, one or more packets. |  | `St30_rx.digest_*`<br>`St30_rx.frame_digest_*`<br>`St30p.digest_s3*` |  |
| Audio RX frames | The RX session puts the packets in frames by the RTP timestamp. A gap marks the frame corrupt. | `St30RxTimestampTest.*`<br>`St30RxReorderTest.*`<br>`St30RxCorruptionTest.*`<br>`St30RxBitmapBoundsTest.*`<br>`St30PipelineRxTest.*` | `St30_rx.*digest*`<br>`St30p.digest_s3*` |  |
| Audio RX packet checks | The RX session drops a packet with a bad header or a bad size, and counts it. | `St30RxHeaderValidationTest.*`<br>`St30RxErrPacketsTest.*`<br>`St30RxStatsTest.*` |  |  |
| Audio TX pipeline | `st30p_tx_*` takes audio frames from the application and sends them at their epoch. | `St30PipelineTxBlocking.*`<br>`St30PipelineConcurrency.*` | `St30p.*` |  |

## ST 2110-40 and ST 2110-41

Ancillary data (ANC) of ST 2110-40 and fast metadata of ST 2110-41.

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| ANC stream | `st40_tx_*`, `st40_rx_*`, and the `st40p_*` pipeline send and receive ANC packets at the frame level or the RTP level. | `St40RxFrameAssemblyTest.*`<br>`St40RxFrameLevelDispatchTest.*`<br>`St40TxRtpLevelTest.*`<br>`St40PipelineRxTest.*`<br>`St40PipelineTxFbs.*` | `St40_tx.*`<br>`St40_rx.*`<br>`St40p.*` | `tests/single/st40p/test_st40p.py::test_st40p_basic`<br>`tests/dual/gstreamer/anc_format/` |
| RFC 8331 payload | MTL packs the ANC data words into the RFC 8331 payload, with the parity bits and the checksum. | `St40Rfc8331*`<br>`St40TxCorruptParityTest.*` |  | `tests/single/gstreamer/anc_format/test_anc_format.py -k 8331` |
| ANC frame rate and size | The ANC sessions take each frame rate of `enum st_fps` and ANC packets of each size. |  | `St40_tx.mix_fps50_fps29_97`<br>`St40_tx.frame_fps29_97_fps59_94`<br>`St40_rx.rtp_fps50_fps59_94_digest` | `tests/single/gstreamer/anc_format/test_anc_format.py::test_st40p_fps_size`<br>`tests/single/gstreamer/anc_format/test_anc_format.py::test_st40p_framebuff`<br>`tests/dual/gstreamer/anc_format/test_anc_format_dual.py::test_st40p_fps_size_dual` |
| Fast metadata (ST 2110-41) | With `ST40_TX_FLAG_FAST_METADATA` and `ST40_RX_FLAG_FAST_METADATA`, the session sends and receives the fast metadata data items of ST 2110-41. | `St40RxFmdTest.*`<br>`St40TxFmd*`<br>`*St40TxFmdBuildTest.*`<br>`*St40TxRtpLevelFmdTest.*`<br>`*St40TxFmdDitCheckTest.*`<br>`*St40TxFmdPayloadTypeCheckTest.*` | `*fmd*` |  |
| Split ANC by packet | With `ST40_TX_FLAG_SPLIT_ANC_BY_PKT`, MTL sends each ANC packet in its own RTP packet. |  | `NoCtxTest.st40i_split_*` | `tests/single/gstreamer/anc_format/test_anc_format.py -k split` |
| Interlaced ANC | An interlaced ANC session sends the ANC of each field with the field bits (F) of RFC 8331. | `St40RxFBitsTest.*` | `NoCtxTest.st40i_*`<br>`St40_rx.*interlaced*` | `tests/single/gstreamer/anc_format/test_anc_format.py -k st40i` |
| Interlace auto detect | The ST 2110-40 RX session finds the scan of the stream from the field bits. `ST40_RX_FLAG_DISABLE_AUTO_DETECT` turns this off. | `St40RxFBitsTest.InterlaceAuto*` | `NoCtxTest.st40p_rx_auto_detect_interlace` | `tests/single/gstreamer/anc_format/test_anc_format.py::test_st40p_interlace_auto_detect_reset`<br>`tests/single/gstreamer/anc_format/test_anc_format.py::test_st40i_interlace_flag_mismatch` |
| Empty frames | A frame with no ANC packet sends one RTP packet with no payload, to keep the stream alive. |  | `*empty*` |  |
| ANC RX errors | The RX session handles a missing marker bit, a bad parity bit, a lost packet, and a stream that stops. | `St40RxHeaderValidationTest.*`<br>`St40RxErrPacketsTest.*`<br>`St40RxMarkerTest.*`<br>`St40RxReorderTest.*`<br>`St40RxPrevWindowTest.*`<br>`St40RxBackpressureTest.*` |  | `tests/single/gstreamer/anc_format/test_anc_format.py -k "rx_missing or rx_bad or rx_seq or rx_timeout or rx_multi"` |
| ANC TX pacing | The ST 2110-40 TX session sends each frame at its epoch, or at the time of the application. | `St40TxPacingTest.*`<br>`St40TxExactEpochTest.*`<br>`St40TxRtpGateSnapTest.*` | `NoCtxTest.st40p_*user_pacing*` | `tests/single/gstreamer/anc_format/test_anc_format.py::test_st40p_split_mode_pacing_respected` |

## Session API of `mtl_session.h`

The experimental API that has one session type for all media. Its pytest cases run RxTxApp with `--session_api`, except those of the FFmpeg devices and the GStreamer elements.

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| Settings, frames and status | `mtl_open()` and `mtl_session_create()` refuse a wrong setting with a reason. A program acquires, submits and releases frames. | `MtlOpen*`<br>`*MtlOpenBadPortsTest.*`<br>`MtlSession*`<br>`*MtlSessionBad*`<br>`MediaStatus*`<br>`RxMediaTest.*` |  |  |
| Video formats, rates and packing | `MTL_SESSION_VIDEO` takes the frame rates, resolutions, frame formats, packings and sender types (narrow, wide) of ST 2110-20. |  |  | `tests/single/session_api/test_video.py -k "resolution or fps or format or packing or pacing or conversion"` |
| Video scan and paths | Interlaced video, unicast, ST 2022-7 and two sessions in each direction. |  |  | `tests/single/session_api/test_video.py -k "interlace or unicast or redundant or multisession"` |
| Media time | MTL sends a frame at its media time plus `delay_ns`. It drops a late frame and counts it. | `MtlTimeTest.*`<br>`MediaTimeAudioTest.*`<br>`*MediaTimeTest.*` |  | `tests/single/session_api/test_video.py::test_media_time`<br>`tests/single/session_api/test_video.py::test_drop_when_late` |
| DMA, PTP and RTCP | A receiver copies with a DMA device, the sessions run on the PTP time, and a sender answers NACKs. |  |  | `tests/single/session_api/test_video.py::test_dma`<br>`tests/single/session_api/test_video.py::test_ptp`<br>`tests/single/session_api/test_video.py::test_rtcp` |
| Compressed video | `MTL_SESSION_COMPRESSED` sends and receives JPEG XS with the codec plugin. |  |  | `tests/single/session_api/test_compressed.py` |
| Audio | `MTL_SESSION_AUDIO` takes the channel groups, packet times, sampling rates and sample formats of ST 2110-30. |  |  | `tests/single/session_api/test_audio.py` |
| Ancillary data | `MTL_SESSION_ANC` sends and receives ST 2110-40, unicast and multicast. |  |  | `tests/single/session_api/test_anc.py` |
| Mixed media | Video, audio and ancillary data run in one instance. |  |  | `tests/single/session_api/test_mixed.py` |
| Result of RxTxApp | RxTxApp ends with an error if a stream has the wrong rate. |  |  | `tests/single/session_api/test_result.py` |
| FFmpeg devices | The devices `mtl_session_*` of FFmpeg send and receive. |  |  | `tests/single/session_api/test_ffmpeg_devices.py` |
| GStreamer elements | The elements `mtl_session_*` of GStreamer send and receive video, refuse a wrong setting and an older element beside them, and warn if no packet comes. |  |  | `tests/single/session_api/test_gstreamer.py` |

## Performance

| Feature | Description | UnitTest | KahawaiTest | pytest |
| --- | --- | --- | --- | --- |
| Sessions on one core | The highest count of 1080p and 4K sessions on one core and on more cores, with and without DMA. | `St20RxQuotaTest.*`<br>`*St20RxQuotaHostTest.*` | `St20_rx.no_dma_*_sessions_per_sch` | `tests/dual/performance/test_vf_perf_dualhost.py::test_tx`<br>`tests/dual/performance/test_vf_perf_dualhost.py::test_rx` |
| Sessions on two ports | The highest count of ST 2022-7 sessions, each on two ports. |  |  | `tests/dual/performance/test_vf_perf_dualhost.py::test_tx_redundant`<br>`tests/dual/performance/test_vf_perf_dualhost.py::test_rx_redundant` |
| Many sessions | Many video sessions of one type run at the same time. |  | `*create_free_max` | `tests/single/st20p/test_multisession.py::test_multisession`<br>`tests/single/rss_mode/video/test_performance_refactored.py::test_rss_mode_video_performance_refactored` |
| Compare two builds | The performance of two MTL builds on the same hosts, with `--compare_builds`. |  |  | `tests/dual/performance/test_vf_perf_dualhost.py::test_tx`<br>`tests/dual/performance/test_vf_perf_dualhost.py::test_rx` |
