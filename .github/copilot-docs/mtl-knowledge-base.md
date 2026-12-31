# MTL Knowledge Base — AI Agent Context

> **Purpose**: Single consolidated reference for AI agents working on MTL.
> This file replaces all prior per-topic copilot-docs files.
> Last verified against codebase: 2025-01.

---

## §1 Architecture & Design Philosophy

### What MTL Is
SMPTE ST 2110 media transport over IP. DPDK-based with HW pacing (Intel E810). Supports:
- ST2110-20 (uncompressed video)
- ST2110-22 (compressed video / JPEG-XS)
- ST2110-30 (audio)
- ST2110-40 (ancillary data)
- ST2110-41 (fast metadata), as an opt-in mode of the ST2110-40 sessions

### Two-World Pattern (Data Plane / Control Plane Split)
- **Data plane**: DPDK hugepage memory, spinlocks, lock-free rings, zero-copy, polling tasklets. Hot path — never blocks.
- **Control plane**: Heap memory, mutexes, POSIX threads. Session create/destroy, config, stats — allowed to block.

Rule: A data-plane code path must NEVER call a control-plane function (no malloc, no mutex, no log at INFO level).

### Three API Layers

| Layer | API Pattern | Who Uses It | What It Handles |
|-------|-------------|-------------|-----------------|
| **Pipeline** | `st20p_tx_get_frame()` / `put_frame()` | Most apps | Format conversion, frame lifecycle, blocking/polling, codec |
| **Session** | `st20_tx_create()` + callbacks | Advanced users | Direct control of frames/slices/RTP |
| **Transport** | Internal only | MTL core | Packet construction, pacing, NIC interaction |

Pipeline wraps session: `st20p_tx_create()` calls `st20_tx_create()` internally.

New programs, samples and guides use the session API; the pipeline and session calls above will be deprecated in the next release (`doc/guide/from_old_api.md`). The session API (`include/experimental/mtl_session.h`, `st_session.c`, still marked experimental) wraps the pipelines: `mtl_open()` starts MTL from one line of text, and `mtl_session_*`/`mtl_frame_*` are the same calls for each media and direction.
- It has no thread or queue. A wait is an event count of the session (`mt_futex.h`): read it, try, then sleep if it did not change. Each `notify_frame_available()` adds one and wakes one waiter, which must be an acquire; stop, free and fatal error wake all. `wake_fd` is written there too, so it must not block.
- `mtl_session_stop()` may run in a signal handler: only atomics, `futex()` and `write()`, no lock and no log, also in what it calls.
- A handle is a place and a generation, never a pointer: `st_session_enter()` counts the call in `life` and refuses an old generation. A new call of the header starts with it. `mtl_session_free()` stops, sets `SESSION_LIFE_CLOSING`, waits for the running calls, and gives `-EBUSY` if a frame is held.
- The free drops what waits with `stXXp_tx_drop_at_free()`. `stXXp_tx_idle()` is for the drain: a session cannot signal that its last packet has left, so the drain looks each ms. It does not use `mt_sleep_ms()`: `rte_delay_us_sleep()` starts `nanosleep()` again after a signal, the kernel adds its slack of 50 us each time, and with a signal each 50 us it never ends.
- The ARP question comes before the create of the pipeline (`session_find_receivers()`), so that a session has its own limit and error.
- `st_session_config.c` has the defaults and the checks. Its table `session_fields` has a row for each field: who uses it and the range of an enum. A new field needs a row, or nobody refuses or compares it. It refuses widths and formats that would arrive wrong but complete, as `session_width_step()` says.
- While a thread keeps its errors (`mt_keep_errors()`), `mt_get_log_printer()` returns a printer that stores the `err()` lines for `mtl_last_error()` and passes them on.
- Media time: `st_media_time.c`, on only for `stXXp_tx_create_media()`. When the session asks for a frame, `st_tx_media_drop()` decides on the oldest one: late, same time (audio: also if it begins in the last frame), or its start. The next `acquire` of that frame tells the result. A frame that the session took ends with the `status` of its frame done: `ST_FRAME_STATUS_DROPPED` is `MTL_CAUSE_NOT_SENT`.
- `mtl_frame_submit()` refuses a start more than `SESSION_AHEAD_NS` (0.9 s) ahead with `-ERANGE`, because the session below refuses a first packet more than 1 s ahead, and that packet leaves a TR offset later than the frame start (3.5 ms for 576 interlaced lines at 23.98). Only if the clock goes back after the submit, such a frame leaves at the next free moment.
- An interlaced ANC stream without a time starts with a first field; `st40p` programs start with any.
- The session gets the start by USER_PACING and the RTP timestamp by `pacing.rtp_delta_ns`, the only new field below the pipelines that the packets use. All times come from the frame number, never from a sum of frame times.
- A late frame is dropped only at that moment. A frame whose packets are built can no longer be late.
- `mtl_session_check()` (`st_session_check.c`) takes no lock of a tasklet: `stXXp_*_get_session_stats()` of ST30, ST40 and ST20 RX holds the session spinlock, and the tasklet skips a session that it cannot lock. A frame is counted before the store that hands it on, and the status is read from the end of the way to its start, so the sum always holds.
- What is missing between two received frames is in `st_media_status.c`. The RTP timestamps give the time, and the packet numbers of each leg what was sent in it, `st_rx_media_packet()`: the first packet behind a jump of the timestamps says pause (the numbers go on), loss (as many as are missing) or new start (a step that the time does not explain).
- In `st_media_status.c` each leg keeps its own holes, and the leg with the smallest loss is right. With 16 bits and so long a gap that the numbers can have gone round, all of it is a loss. The receivers call `st_rx_media_packet()` only for a session of `mtl_session.h`.
- Each check looks itself, `session_look()`, and the admin thread does so each 100 ms, `st_session_watch_all()`: for what needs time to be seen (no packets, one leg) and to write `wake_fd` when a problem comes or goes. Each look has its own time. Each caller has the last look in its own `mtl_session_status`.
- `session_deaf()` is the net for faults of MTL that nobody knows yet: packets that fit come, and for 1 s no frame is counted, good or bad. Then `LOST` says so.
- TX: a leg whose port refuses all packets for 1 s with its link up is `st_tx_link.hung`: `ONE_LEG`, or `LOST` if no leg is left. A kernel port has no other queue, so its `ST_EVENT_RECOVERY_ERROR` is no `RESTARTED`.
- `mtl_frame.opaque` belongs to the memory, not to the frame of the pipeline: a receiver gets the memory from the session below, in any order.
- The counters are read in `st_media_status.h`. A counter must have one writer: with `has_pkt_lcore` two cores write those of an RX video session, so then `uncounted` is set.
- ST40 RX finds lost first packets with `anc_end_*` and `anc_frame_ticks`: the gap to the marker of the frame before counts only if the frame starts one frame distance after it. Else whole frames can be lost.
- `mtl_open()` sets `ptp_get_time_fn` to `CLOCK_TAI`. MTL alone takes `CLOCK_REALTIME`.
- RTCP TX sets `rtcp.buffer_size`: with 0, `tv_mempool_n()` sizes the pool before `tv_init_rtcp()` fills in the default, and a TX without a deep ring stalls after about 1000 packets.

### Naming Conventions

| Prefix | Component |
|--------|-----------|
| `mt_` | Core library (non-media) |
| `st_` / `st20_` / `st22_` / `st30_` / `st40_` | Media session APIs |
| `st20p_` / `st22p_` / `st30p_` / `st40p_` | Pipeline APIs |
| `tv_` | TX video session internals (the builder): `st_tx_video_{build,session,pacing,stats,api}.c`, shared through `st_tx_video_priv.h` (Session Hot Path Shape, Files) |
| `tvs_` / `rvs_` | the TX / RX video manager level, all sessions of a scheduler: `tvs_tasklet_handler`, `rvs_tasklet_handler`, `rvs_tasklet_start` (RX manager functions are `rv_mgr_*`, TX manager functions are `tv_mgr_*`) |
| `rv_` | RX video session internals: `st_rx_video_{handle,session,stats,api}.c`, shared through `st_rx_video_priv.h` |
| `video_trs_` | video transmitter internals, `st_video_transmitter.c`; `st_video_trs_` / `st_video_transmitter_` for the ones it exports |
| `st_tx_` | TX helpers shared across files: the format-independent packet steps of `lib/src/st2110/st_tx_pkt.h` (`st_tx_copy_udp_hdr`, `st_tx_finish_udp_hdr`, `st_tx_attach_frame`, `st_tx_share_chain`), the `st_tx_mbuf_*` mbuf private field accessors in `lib/src/mt_main.h`, `st_tx_video_rl_*` (`st_tx_video_rl.h`), `st_tx_video_pacing_*` (`st_header.h`) |
| `tx_audio_session_` | TX audio internals |
| `rx_audio_session_` | RX audio internals |
| `tx_ancillary_session_` | TX ancillary internals |
| `rx_ancillary_session_` | RX ancillary internals |

### Video Complexity vs Audio/Ancillary/Fast-Metadata

| Aspect | Video (ST2110-20/22) | Audio/Ancillary/FMD |
|--------|---------------------|---------------------|
| Packets/frame | ~4,500 (1080p60) | 1–8 |
| Pacing | Per-packet (µs precision) | Per-frame (ms) |
| Assembly | Slot-based, bitmap, DMA | Sequential, trivial |
| Separate builder+transmitter? | Yes (ring-coupled) | No (single tasklet) |
| Shared queue friendly? | Only with flow director | Yes (low bandwidth) |

**Uniform design**: Adding a new ST2110-xx type = copy the video session pattern and simplify. Don't invent new architecture.

### End-to-End TX Data Journey
```text
App fills frame buffer (hugepage)
→ Pipeline: format convert (optional, via plugin)
→ Session: builder tasklet constructs RTP packets (header mbuf + extbuf chain to frame)
→ Builder enqueues to rte_ring
→ Transmitter tasklet dequeues, applies pacing (RL or TSC)
→ mt_txq_burst() → NIC DMA reads payload from frame buffer
→ NIC transmits on wire
→ extbuf refcnt hits 0 → frame buffer freed for reuse
```

### End-to-End RX Data Journey
```text
NIC receives multicast packet (flow rule steers to session's RX queue)
→ rte_eth_rx_burst() returns mbufs
→ RX tasklet: parse RTP header → extract tmstamp, seq_id, SRD fields
→ Find the slot by tmstamp (rv_slots_find, inline); open one once a frame (rv_slots_open)
→ Calculate frame offset from SRD row/offset
→ Bitmap test-and-set (mt_bitmap_test_and_set) → skip if duplicate
→ memcpy (or DMA) payload into pre-allocated frame buffer
→ When recv_size >= frame_size AND dma_nb == 0 → frame complete
→ Pipeline: optional format convert → deliver to app
→ App returns frame → buffer freed for reuse
```

### Resilience Philosophy
- **Redundancy, not recovery**: ST2110-7 sends same stream on two paths; first-arriving packet wins
- **No retransmission by default**: RTCP-based retransmit is opt-in, custom format
- **Cooperative yield**: Never block, never spin-wait on NIC — save state, return, retry next iteration

### Design Decisions — Alternatives Considered

| Decision | Why This Way | Alternative Rejected |
|----------|-------------|---------------------|
| DPDK not kernel stack | Need µs-level pacing at 100Gbps | Kernel can't poll fast enough |
| Tasklets not threads | Cache locality, cooperative scheduling | Thread-per-session wastes cores |
| extbuf not memcpy TX | Zero-copy: NIC DMAs from app buffer | memcpy at 12Gbps burns CPU |
| rte_ring between builder/transmitter | Decouples timing from packet construction | Single tasklet can't meet both |
| Per-session mempool (TX) | Isolation: one session's leak can't starve others | Shared pool = cascading failures |
| Per-queue mempool (RX) | Multiple sessions share queue; pool sized to queue | Per-session = waste |
| Bitmap not seq tracking (RX) | O(1) dedup with out-of-order delivery | Last-seq useless with reordering |
| Slots not single buffer (RX) | Concurrent assembly of interleaved frames | Single buffer drops early arrivals |
| Round-robin slot eviction | Fair eviction, simple | LRU penalizes longest-waiting slot |
| Hugepages not regular pages | Fewer TLB misses at 5Gbps+ data rates | Regular pages = TLB thrashing |
| DMA threshold 1024 bytes | CPU memcpy faster below threshold | DMA setup cost dominates small copies |
| Stack mempool ops (LIFO) | Better cache reuse than FIFO ring ops | FIFO = cold cache lines |
| Spin polling not epoll/sleep | Only way to achieve <1µs pacing jitter | Any sleep mechanism adds 5-100µs |
| Hardware RL not software pacing | Sub-µs accuracy, zero CPU overhead | TSC pacing: 10-100µs jitter |

### Coding Rules
- Error paths must free in reverse allocation order
- Every `rte_malloc` must have a matching `rte_free` on the same NUMA socket
- `dbg()` / `info()` / `warn()` / `err()` for logging — never `printf`
- No C++ in library core (C99 plus C11 `<stdatomic.h>` atomics); tests use C++ for gtest
- All public API in `include/` — internal headers stay in `lib/src/`

---

## §2 Threading & Scheduler

### Cooperative Tasklet Model
- Tasklets are function pointers called repeatedly by a scheduler thread in a tight loop
- Tasklets **must never block** — one blocked tasklet starves all others
- Deliberate exception: `rv_dma_flush()` busy-polls at most `ST_RX_VIDEO_DMA_FLUSH_TIMEOUT_NS` per newer frame per DMA session, only while the previous frame's copies are pending, since the new frame cannot take a slot before they finish. Do not copy this pattern without such a bound
- Signal "I have work" (positive return) or "I'm idle" (return 0)
- Scheduler-to-tasklet: 1:many
- Each pass ends by publishing the scheduler's quiescent state, which the TX video control plane waits on instead of the tasklets taking session locks (§4)

### Two Scheduler Modes

| Mode | How | When |
|------|-----|------|
| **Lcore** (default) | DPDK lcores, CPU-pinned via `rte_eal_remote_launch()` | Deterministic latency |
| **Pthread** (`MTL_FLAG_TASKLET_THREAD`) | Regular pthreads, not pinned | Containers, non-dedicated cores |

Max schedulers: `MT_MAX_SCH_NUM = 48` (in `mt_main.h`); at most 64, one bit each in `mt_sch_mask_t` (`RTE_BUILD_BUG_ON` in `mtl_init()`)

Layout-sensitive (`doc/development/perf_compare.md` "Read the result"):
- `struct mtl_sch_impl` is an array in `mtl_main_impl` (`sch_mgr.sch[]`), so a size change there moves the data of other schedulers, and one of `struct mt_sch_tasklet_impl`, allocated one by one, moves the DPDK heap; either can move one scheduler's perf with no code change
- Prove a one-scheduler perf diff with a reference build padded to the candidate's struct sizes

Both modes enter `sch_tasklet_func()`, which switches a thread still on `MPOL_DEFAULT` to `MPOL_LOCAL` until the scheduler stops; any other policy is kept:
- Under `kernel.numa_balancing=1` the `task_numa_work` scan runs as task work on busy threads; without `MPOL_F_MOF` it rewrites no PTEs there and nothing migrates on fault, but the VMA walk still runs
- Mitigation only: scans on other default-policy threads still mark shared PTEs, so scheduler threads still take hinting faults; `kernel.numa_balancing=0` is the fix
- Pthread-mode schedulers inherit the policy of the thread calling `sch_start()`, usually `mtl_init()`'s `numa_bind()` `MPOL_BIND` on multi-node hosts, and keep it; plain `MPOL_BIND` has no `MPOL_F_MOF` either; EAL lcores predate that bind
- Other busy lib threads (`rv_pkt_lcore_func`, shared RSS, socket datapath) are not opted out

### Pthread-Mode Tasklets Are Unregistered Non-EAL Threads
- `MTL_FLAG_TASKLET_THREAD` schedulers come from a bare `pthread_create()` (`mt_sch.c`); `lib/` contains zero `rte_thread_register()` calls
- So `rte_lcore_id()` returns `LCORE_ID_ANY`, and each DPDK per-lcore mechanism reacts differently: `RTE_LCORE_VAR` pointers are invalid, `rte_random` falls back to one shared "unregistered" state, while `RTE_PER_LCORE` (`__thread`, e.g. `rte_errno`) still gives every thread its own copy
- For `rte_rand()` / `rte_rand_max()` / `rte_drand()` that instance is documented MT-unsafe when multiple unregistered non-EAL threads call in parallel (`rte_random.h`)
- `rte_thread_register()` is not the fix — `rte_lcore.h` warns it breaks the multi-process feature

### Quota System
Sessions assigned to schedulers by weight in "1080p-equivalents":
1. Search existing schedulers for capacity on right NUMA node
2. If none found, allocate new scheduler (up to `MT_MAX_SCH_NUM`)
3. As sessions freed, quota returned

`tv_sch_get()`, which `st20_tx_create()` and `st22_tx_create()` use, also needs a free TX video slot (`ST_SCH_MAX_TX_VIDEO_SESSIONS`): a scheduler whose slots are taken gives the quota back and the next is tried, so small formats spill instead of failing their create (`St20TxSchSlotTest`, `St22TxSchSlotTest`).
An admin TX migration whose target has no free slot refunds that target and tries the next; when none is left the session keeps its scheduler and quota (`St20TxAdminMigrateTest`). An RX one refunds the target and gives up for this admin period (`MtAdminMigrateNoSlotTest`).

Without a user `data_quota_mbs_per_sch`, a scheduler holds `ST_QUOTA_TX1080P_PER_SCH` (12) 1080p59 TX sessions' bandwidth (`dev_sch_init()`), and ST20 RX is scaled by `ST_QUOTA_TX1080P_PER_SCH` / its own constant (`st_header.h`):
a scheduler packs 12 RX with DMA or RTP and 8 RX without DMA, but 11 frame-level RX without DMA when every port of the session (`rv_ops_rx_ring_dense()`) fits its RX ring to the L3 (`mt_if_rx_l3_fit()`, set in `dev_config_port()`: ice/iavf with dedicated RX queues and cpus, on a known L3 that holds the NUMA node's cpus (an SNC node counts its share), not in a VM),
the RX mbufs of a 1024 ring on every RX queue of its socket fit that whole L3 (`mt_if_rx_l3_desc()`, counted whether or not the user sets `nb_rx_desc`, at least `ST_QUOTA_RX1080P_NO_DMA_FRAME_DESC_MAX`: a fit of 768 at the 75 % budget below),
and its ring (`mt_if_nb_rx_desc()`) has `ST_QUOTA_RX1080P_NO_DMA_FRAME_DESC_MIN` (512) to `ST_QUOTA_RX1080P_NO_DMA_FRAME_DESC_MAX` (1024) descriptors (`St20RxQuotaTest`, `St20RxQuotaHostTest`, `MtDevRxDescDefaultL3Test`).
That is where 11 a core was measured, at a fit of 812 (the 6767P below, 164 queues), 1024 (an SNC2 node of it, 65 queues) and 1067 (one 8480+ port, 39 queues).
A smaller L3 or more queues keep 8 (a Xeon 8358 node of 48 MiB at 36 queues, 528; an 8480+ at 82, 507), as do a ring under 512 (256 lost 13,952 pkts in 1 of 2 runs), a deeper ring, the 1056 of the iavf HW timestamp workaround, other drivers, `MTL_FLAG_TASKLET_THREAD`, a shared RX queue (an AF_PACKET port included) or RSS, an unknown L3 and a VM.
KahawaiTest `St20_rx.no_dma_*_sessions_per_sch` checks the packing on NICs; its frame case runs only with `--nb_rx_desc`, which CI does not pass, so by hand.
Measured on a Xeon 6 6767P (336 MiB L3) with 4 × 100G E830 VFs, 144 × 1080p59.94 at 375 Gb/s on 14 RX cores, 11 a core (RX Video Frame Copy Is Cache-Bound): 512 is clean with stock, NT and per-packet conversion; 1024 is clean with stock (`yuv422p10le` and `v210`) and per-packet, and marginal with NT (2,406 pkts lost in 1 of 3 runs).
11 a core at 375 Gb/s is measured on that host only. At one port it was also clean on a Xeon 8480+ (33 × 1080p59.94 to `yuv422p10le`, 1024 ring) and on an SNC2 node of a Xeon 6 6767P (36 sessions).
2048 collapses at 11 a core on 14 cores (20–33 fps), so deeper rings keep 8. On 512, 12 cores were also clean at 12 a core with stock and at 13 with NT, while per-packet at 13 a core lost 36,322 / 281 pkts.
A frame or slice RX session takes its scheduler at the with-DMA charge and, when the attach gives it no DMA dev, tops up to the no-DMA one with `mt_sch_top_up_quota()`: past the limit when its own charge is the scheduler's only one, as a first request is, so a format whose no-DMA charge passes the limit keeps its scheduler to itself (`St20RxQuotaTopUpTest`).
With a user `data_quota_mbs_per_sch` an ST20 RX session charges its bandwidth times its ports, with or without DMA.

TX video sessions are placed by quota alone; the round is judged at runtime (`doc/performance/rl_pacing.md`, "Check 2"):
- `lead_min_ns` (`tv_pacing_lead_visit()`) is plain `int64_t`, every access under the session lock; the stats dump takes and resets it.
- The stats dump `err()`s `frames fall behind` once a period per scheduler iff a lead went below 0 or the round averaged past the tightest budget (`St20TxRoundLoads.ALoadErrsIffItFallsBehind`, `St20TxRoundBudget`). A sleeping scheduler's round is not judged, its leads are.

**If adding a new session type**: define its quota correctly or schedulers get overloaded.

### Sleep/Wake Design
- Each tasklet declares `advice_sleep_us`
- Scheduler takes minimum across all tasklets
- Below 200µs (`sch_zero_sleep_threshold_us`): just yields
- Above 200µs: `pthread_cond_timedwait()` (works in both lcore and pthread modes)
- `MTL_FLAG_TASKLET_SLEEP` works in both modes

**Gotcha**: `advice_sleep_us = 0` → scheduler never sleeps → 100% CPU.

### Why Spin Polling Is Necessary

1080p60 `trs` ≈ 3.7µs between packets. Any sleep mechanism adds too much jitter:

| Mechanism | Latency | Viable? |
|-----------|---------|---------|
| `usleep()` | 50–100µs | No |
| `nanosleep()` | 50+µs | No |
| `epoll_wait()` | 5–15µs | No |
| **Spin on TSC** | **<0.1µs** | **Yes** |

Cost: 100% CPU per scheduler core. Acceptable because media machines dedicate cores.

### Builder vs Transmitter Split (TX Video Only)
Two manager tasklets serve a scheduler's video sessions, connected per session and leg by an `rte_ring` (`s->ring[port]`; `packet_ring` is the RTP app's ring):
- **Builder** (`tvs_tasklet_handler`): reads frames, constructs RTP packets, enqueues to ring
- **Transmitter** (`video_trs_tasklet_handler`): dequeues, applies pacing, xmits to the NIC

Ring = shock absorber. Builder can be slow; transmitter still has queued packets.

**Ring sizing**: Default 512 entries (`ST_TX_VIDEO_SESSIONS_RING_SIZE`, ≈ 1/9 of a 1080p frame's ~4500 packets). Halved if exceeds `st20_total_pkts`. Uses SP/SC (single-producer/single-consumer) mode — both tasklets run on the same lcore, so no atomics needed (~2-3ns vs ~20+ns for multi-producer).

**Bulk enqueue semantics**: `rte_ring_sp_enqueue_bulk` (all-or-nothing) not `_burst` (best-effort). A bulk's packets (4, 16 on an all-RL ST20 frame-level session with the Sapphire Rapids tuning) have sequential RTP sequence numbers and pacing timestamps (on an all-RL session only a frame's pkt 0 is stamped, the only stamp RL reads) — they must be sent as a unit. Partial enqueue would break batch integrity.

### Cooperative tx_burst: No Retry Loop
If `rte_eth_tx_burst()` returns fewer than requested:
1. Save unsent packets to `inflight` array
2. Return to scheduler immediately (don't starve other sessions)
3. Next tasklet invocation (~0.1–1µs later): retry inflight first

### Session Migration
`MTL_FLAG_TX_VIDEO_MIGRATE`: admin thread monitors scheduler CPU. If >95% busy, moves last session to less-loaded scheduler.
- Lock ordering: **target** manager mutex first, then **source**
- Move session pointer atomically (NULL old slot, set new)

### Thread Inventory

| Thread | Purpose | Detail |
|--------|---------|--------|
| Scheduler (×48 max) | Tasklet polling | Lcore-pinned or pthread |
| TSC Calibration (×1) | Measures TSC frequency | Joins before sessions start transmitting (called lazily by `_mt_start()` and pacing init) |
| Admin (×1) | Watchdog, migration | Periodic alarm-based |
| Statistics (×1) | Stat dump | Configurable `dump_period_us` |
| CNI (×1) | ARP/PTP/DHCP/IGMP | Tasklet or thread mode (`MTL_FLAG_CNI_THREAD`) |
| Socket TX/RX (×4 each) | Kernel socket backend | Only with `kernel:` backend |
| SRSS (×1) | Shared RSS polling | Only for NICs without flow director |

---

## §3 Memory Management

### Two-World Memory Model
- **Hugepage** (DPDK): frames, mbufs, mempools, rings — via `rte_malloc` / `rte_zmalloc`
- **Heap** (libc): control structures, configs, strings — via `mt_rte_zmalloc` wrapper for tracked allocation

### Copy Primitive
Every copy in `lib/` goes through `mt_memcpy()` (`mt_util.h`, `static inline`), never `rte_memcpy` and never a bare `memcpy` in new code. Its one line selects the backend for the whole library, so a change of copy primitive is a one-line change with no call-site churn.
Today that backend is libc `memcpy`: glibc reads the CPU at load time and picks an AVX-512, AVX2 or ERMS path, `rte_memcpy` is fixed to the path DPDK was built for, and `rte_memcpy` measured slower on the RX frame write path. `mtl_memcpy()` is the public API over the same call.
Three paths stream whole cache lines with non-temporal stores instead: the st20p conversion (next section), the RX frame write path, `rv_frame_memcpy()` (`st_rx_video_handle.c`), which copies the misaligned head, the sub-line tail and short payloads through `mt_memcpy()`, and the per-packet st20p RX conversion.
In `rv_frame_memcpy()` a session with a pkt lcore keeps `mt_memcpy()` for the whole copy: two threads write its frame and either may hand it over, and a fence orders only the stores of its own core. A session that migrates mid-frame needs none: the x86 unlock of its session spinlock, released after every tasklet poll, is a locked `xchg` and drains the old core's streaming stores.
The per-packet st20p RX conversion, `rx_st20p_pkt_stream()` (`st20_pipeline_rx.c`), converts each packet into a 4 KiB stage first and then streams it the same way.

### Sapphire Rapids Tuning
- One switch for the st20p NT conversions: `impl->spr_tuning` (`mt_spr_tuning()`), set once at the end of `mtl_init()` by `mt_spr_tuning_init()`, which logs it at INFO with the reason.
- On for GenuineIntel display family 6 models 0x8F (Sapphire Rapids), 0xCF (Emerald Rapids), 0xAD / 0xAE (Granite Rapids-X / -D), and family 19 (Diamond Rapids) and above (`mt_cpu_spr_or_newer()`, raw cpuid in `mt_cpu_signature()`, leaf 1 decoded by `mt_cpu_family_model()`; DPDK has no model API).
  Off for everything else: Ice Lake 0x6A / 0x6C, Skylake / Cascade Lake 0x55, the E-core Xeons Sierra Forest 0xAF and Clearwater Forest 0xDD (not measured yet), client parts, families 15 and 18, AMD, non-x86.
- `MTL_FLAG_SPR_TUNING_ON` / `MTL_FLAG_SPR_TUNING_OFF` force it on any CPU; both set fails `mt_user_params_check()`. KahawaiTest `--spr_tuning auto|on|off`.
- The user-facing list of the CPU families it is intended for, with their family / model numbers, is `doc/performance/performance.md` §6; keep it in step with `mt_cpu_spr_or_newer()`.
- It gates the st20p NT scratch (`tx_st20p_init_nt_scratch()` / `rx_st20p_init_nt_scratch()` take none, so `st_frame_convert_nt()` converts plain), the per-packet st20p RX stage (`ctx->pkt_stage`, so it stores straight) and the RL bulk of 16 (§5 Bulk Size, `tv_bulk()`).
  The per-session `*_DISABLE_NT_CONVERT` flags, and for the stage `enable_rx_video_nt_store`, still turn NT off with it on.
  The RX frame copy, `rv_frame_memcpy()`, streams and quota 11 (§2) packs on every CPU.
- Why: NT stores cut LLC misses and DRAM traffic on SPR and GNR (EMR, the same core generation as SPR, is on without a figure of its own), but lost to ordinary stores on a Xeon Gold 6348 (Ice Lake-SP): an st20p per-packet RX stream cost 442 cycles a packet against 55, fill-buffer-full stalls 8 → 76 a packet.
  The NT RX frame copy did not lose on Ice Lake: one Xeon Platinum 8360Y core held 18 derive RX sessions with it, 15 to 18 without.
- Unit: `*MtSprTuning*`, `MtlInitParams.*SprTuning*`, `*WithoutSprTuning*` (`*St20p*NtScratch*`); the harnesses default it on.

### st20p Conversion With Non-Temporal Stores
- `st_frame_convert_nt()` (`st_convert.c`) runs a converter whose table entry sets `nt_width_align` (rfc4175 422be10 to and from yuv422p10le and v210) 8 lines at a time into a scratch that stays in L2.
  It streams each block to the frame with SSE2 `_mm_stream_si128` and fences once before returning, so the frame is never read for ownership and never fills L3.
  Measured: 28–38 % less DRAM traffic per frame; RX `yuv422p10le` `st20p_rx_get_frame` 12.7 → 8.8 app cores at 375 Gb/s.
  An RX frame converted this way comes back cold in cache: a consumer that reads it right after `st20p_rx_get_frame`, such as the `mtl_memcpy()` into the packet in `ecosystem/ffmpeg_plugin/mtl_st20p_rx.c`, reads it from DRAM, and at low session counts may prefer `ST20P_RX_FLAG_DISABLE_NT_CONVERT`.
- Blocks need a width the kernels take a line at a time (`st_frame_nt_supported()`): any even width for yuv422p10le, a multiple of 48 for v210.
  48 gives whole 12-pg avx512_vbmi batches on every line, and 8-line 422be10 blocks of whole cache lines (20 × width bytes) on the TX side.
  v210 widths that are no multiple of 3 (1280, 2048, 4096) have no whole-byte lines at all: `st_frame_least_linesize()` is 0.
- It falls back to one plain `convert_func()` call for another width, a zero least linesize, padded destination lines, a destination plane or block start off a cache line (the Cr plane of a contiguous 720x486 yuv422p10le frame), or a scratch short of one block.
  A sub-cache-line block tail goes through `mt_memcpy()`, a short last block covers heights such as 540 and 486, and padded source lines are fine.
- The scratch is a per-session `struct st_frame_nt_scratch` (`nt_scratch` in `st20p_tx_ctx` / `st20p_rx_ctx`): `st_frame_nt_scratch_init()` takes it from `mt_rte_zmalloc_socket()` on the session socket, 8 output lines (`st_frame_nt_scratch_size()`, 38,400 B for 1080p 422be10), 16-byte aligned for `_mm_load_si128`; `st_frame_nt_scratch_uinit()` frees it.
  Its `busy` word guards it with one CAS per `st_frame_convert_nt()`: a second app thread that breaks the one-thread-per-session model converts with ordinary stores instead of corrupting it.
  A session gets one at create for its internal converter.
  A TX derive session with a 422be10 frame gets one only from its first `st20p_tx_convert_block()` with the tuning on and no `ST20P_TX_FLAG_DISABLE_NT_CONVERT`, allocated by `tx_st20p_block_scratch()` under the `busy` claim, so a session that never calls it takes no hugepage memory.
  That call converts the app's own yuv422p10le or v210 lines block by block straight into the wire-format frame from `st20p_tx_get_frame()` (app thread, field lines on an interlaced session, error codes in `include/st_pipeline_api.h`).
  None is allocated without the Sapphire Rapids tuning, with `ST20P_TX_FLAG_DISABLE_NT_CONVERT` / `ST20P_RX_FLAG_DISABLE_NT_CONVERT`, for any other session or an unsupported width, or for RX `AUTO_DETECT`, whose width is unknown at create; such a session converts with ordinary stores.
  A failed allocation at create fails create; a failed one in `st20p_tx_convert_block()` warns once and is not retried, and the blocks convert with ordinary stores.
- Output is byte-identical to the stock converters, and the converter call count shows which path ran (`*St20p*NtConvert*`, `*St20pTxConvertBlock*`, `*St20p*NtScratch*` in `tests/unit/pipeline/st20p_nt_convert_test.cpp`).

### NUMA Matters
All DPDK allocations take `socket_id` from `mt_socket_id(impl, port)`. Socket mismatch → 2× DMA latency. Fallback: if preferred socket has no hugepages, allocate from any socket (logs warning).

### Frame Ownership Chains

**TX**: App fills buffer → MTL attaches as extbuf → NIC DMAs → extbuf refcnt drops to 0 → buffer freed for reuse

**RX**: NIC receives → memcpy into pre-allocated frame buffer → app reads → app returns → buffer freed for reuse

### Mempool Architecture

| Scope | Pool Per | Sizing Logic | Why |
|-------|----------|-------------|-----|
| TX video | Session | `nb_tx_desc` + builder ring + RTCP/RTP rings; deep port: builder ring + bulks + RTCP/RTP rings + ring share (`tv_mempool_n()`) | Isolation: one session's leak can't starve others |
| TX audio/anc | Session | `nb_tx_desc` + manager ring (audio 1024, anc 512); deep port: audio transmit ring threshold + 1 + ring share, anc 1 + ring share | Same isolation |
| RX | Queue | `2^q-1` ≥ `nb_rx_desc × 1.5` | Multiple sessions share queue; pool sized to queue |

Pool sizing formula: the smallest `2^q - 1` above the count, so a count of exactly `2^q - 1` doubles (2047 → 4095). Implemented in `mt_util.c`.

On a port that is not deep (Key Constants: Default descriptors) every TX pool is main's: a descriptor each and the ring, the chain pool the primary port's, a padded frame's copy pool that over `st20_total_pkts` / extra pkts. At 512 1080p video, 1 ms audio and anc get 2047.
The RTCP ring counts as `ops.rtcp.buffer_size`, which `tv_init_rtcp()` sets to `ST_TX_VIDEO_RTCP_RING_SIZE` where the app left it 0, so a recovery counts it.

A deep port's TX session pools cover what the session holds while its queue drains, plus the ring share `mt_if_tx_pool_ring_share()`: what its queues can keep, ⌈`nb_tx_desc` / descriptors a mbuf⌉ each (2 chained, 1 copy, RL audio 3 pads more on its 2 queues), and 192 mbufs another lcore's cache keeps (DPDK flushes past 1.5 × `MT_MBUF_CACHE_SIZE`).
- So a stalled queue refuses a burst before the pool runs dry; with every mbuf in the ring nothing would burst and the hang would go unseen. `St20TxPoolStallTest`, `St30TxPoolStallTest` and `St40TxPoolStallTest` run the production tasklets into a hung ring with pools of exactly that count; one mbuf less fails the alloc first (but on RL audio, whose warm-up pads keep descriptors too).
- At 512 they run main's counts, which keep slack, but a copy session's: main's count is short of what it holds, which only the `2^q - 1` rounding covers (a known bug, skipped).
- Session part: video the builder ring (512) and bulk, the transmitter's bulk (2 on RL), the RTCP retransmit and RTP rings; audio the transmit ring up to `trans_ring_thresh` (10 ms of pkts) and the pkt its transmit stage waits on; anc the pkt a refused burst leaves.
- The shared manager ring (audio 1024, anc 512) fills only behind a refused burst while its transmitter keeps up, so the allocs fail after it.
- The slack is one other lcore's cache: a deep port's queues are dedicated. A session that can migrate (`MTL_FLAG_TX_VIDEO_MIGRATE`) leaves a second cache behind: its count is the larger of main's and the deep count plus a second slack.
- A padded frame (`linesize` past the line's bytes) copies its line-crossing pkts from a pool of its own (`tv_copy_mempool_n()`): one a line the held pkts span and one more a frame they touch, plus its own slack (1023 at 2048; `CopiesCoverEveryRunOfHeldPkts`).
- A redundant pkt shares the chain mbuf: with a deep port the chain pool is sized for the port that keeps more.
- At 2048 descriptors 1080p video, 1 ms audio and anc get 2047 (`St*TxPoolSizeTest`), 1080p with RTCP 4095.

Default mempool ops: `"stack"` (LIFO) — better cache reuse than FIFO ring ops. LIFO returns the most-recently-freed mbuf (L1/L2 hot, ~3-5ns). FIFO returns the oldest freed mbuf (L3/DRAM cold, ~15-40ns). Over 260K alloc/free cycles/sec per 1080p60 stream, this saves ~2.6-9.1ms/sec. The spinlock in stack ops is uncontended (single-threaded access) — costs ~1ns.

Pool header coloring (`mt_mempool_create_by_ops()`, `MtMempoolTest`):
- A pool header memzone (`struct rte_mempool` + `RTE_MAX_LCORE` × `struct rte_mempool_cache`, ~1 MB) has one length for every pool with a per-lcore cache and equal private size, whatever the element size,
  and lands at the end of freshly mapped hugepages: such pools (a TX session's header and chain pools alike) share their header address modulo 128 KB, so all their `mp` lines and the scheduler lcore's cache lines hit the same L1/L2 sets.
- Each pool's private area is padded by `(mempool_idx % MT_MEMPOOL_COLORS)` cache lines (at most 4032 B), cycling the headers over every cache line of a 4 KB page, i.e. every L1D set.
- This inlines `rte_pktmbuf_pool_create_by_ops()`, unchanged apart from its logs from DPDK 21.05 to 26.07. `MT_MEMPOOL_COLORED` limits the copy to those versions: a newer DPDK creates uncolored pools (one notice) until the copy is checked against it and the bound raised.
- Measured (Xeon 8480+, E810 VF, DPDK 26.07, one TX scheduler, N × 1080p59.94 RL): uncolored, 81% of the scheduler's L2 misses were in the builder's `rte_mempool_default_cache()`/cache get.
  28 sessions: 5.60 Mpps and failing uncolored (21-22 pass), 6.90 Mpps with all 28 at full rate colored, matching `MTL_FLAG_TX_MONO_POOL`; core capped at 2.0 GHz, 30 sessions: 4.38 → 5.27 Mpps (+20%). Set aliasing, not locality, so per-session pools stay.

### Zero-Copy TX Design
- Header mbufs: allocated from per-session pool, contain RTP/UDP/IP/Eth headers (~62 bytes)
- Chain mbufs: `rte_pktmbuf_attach_extbuf()` points to app's frame buffer (no copy)
  - In **IOVA VA mode** (default with `--in-memory`): chain pool `data_room = 0` — chain mbufs are pure pointer containers
  - In **IOVA PA mode** (legacy): chain pool `data_room = s->st20_pkt_len` (~1200-1260B, session-calculated) — cross-page payloads copied into mbuf
- Cross-page fallback: if payload spans hugepage boundary, memcpy into chain mbuf's data room instead of extbuf
- **Direct chain** (`s->tx_direct_chain`, `tv_tx_direct_chain()`): every payload mbuf but the frame's last is a plain direct mbuf whose `buf_addr`/iova point into the frame; only the last attaches the extbuf and takes the frame's one `sh_info` ref, so `tv_frame_free_cb()` fires once, on its free.
  - Saves 2 locked atomics and the detach a pkt: 4.38 → 4.60 Mpps (+5%) on main, N × 1080p59.94 RL, E810 VF, 8480+ capped at 2.0 GHz.
  - Only where each leg's PMD frees a mbuf only after its descriptor's DD write-back, and the queue completes in order (DPDK 25.11 and 26.07):
    - ice and iavf: the scalar xmit MULTI_SEGS forces (Intel common `ci_xmit_pkts()` in 26.07, `ice_xmit_pkts()`/`iavf_xmit_pkts()` in 25.11).
    - igc: `igc_xmit_pkts()` frees a slot's mbuf when it reuses the slot, and its done cleanup stops at the first pkt without DD.
    - mlx5 inlines a short pkt and frees it at burst while earlier ones wait for DMA: it, every other driver and shared TX queues (another session's burst may free the last pkt) keep a ref a pkt.
  - A redundant pkt's shared payload (mbuf refcnt 2) frees once both legs did. Per-pkt refs complete a frame early if every pkt built so far was freed before the rest were built (`St20TxDirectChainTest`).
  - Eligible also needs chain mode, frame/slice level, no RTCP (its ring resends older pkts), no mono pool (its pool hands chain mbufs out as headers), not IOVA PA (cross-page copy into the data room): a recycled direct mbuf's data room is the frame it last pointed into.
    - Line padding is fine: its line-crossing pkts copy into the copy pool and the last pkt never crosses. Logged at attach: "chain mbuf, direct yes/no".
  - Teardown frees software-held pkts before the queues flush (TX Destroy Order): `tv_frames_hold()` refs every frame in flight first.
    - Stop drops it once the chain pool has no mbuf out (`tv_frames_release()`), so a queue that did not drain keeps its frames. It then also hands back a frame the builder took but built no pkt of, which a ref-a-pkt session never does.
    - Recovery's frame cleanup resets it; a failed recovery keeps it (hand none back).
- `rte_mbuf_ext_shared_info` callback (`tv_frame_free_cb`, through `tv_frames_put()`) copies the frame's meta for the callback, clears an ext frame's addr/iova (`st20_tx_get_framebuffer()` still returns the buffer during the callback), decrements frame refcnt, then calls `notify_frame_done` — so the app (or st20p) may re-arm and re-queue the frame from inside the callback
  - The meta's `status` is COMPLETE when at least one leg sent the whole frame, else DROPPED (`st_tx_frame_status()`). Whoever throws a pkt away before a NIC took it sets the leg's bit in `frame->tx_unsent`, only on cold paths: the link down drop, the software drop of a resync or recovery, the frames a dead or link-down ring still holds. A new path that frees TX pkts must do so too (`St20TxLinkDownPipeTest.*Told*`)
  - st30/st40 mark the leg when a pkt is built while its port has no link (`st_tx_link_count_pkt()`); `st_tx_link_burst()` drops it at its time, on the manager's queue and on a session's own one
  - The NIC does not tell what left the wire: between the link loss and its flag (100 ms poll) an st30, st40 or copy mode frame, handed back at frame end, is still told as sent
- **Cost without zero-copy**: memcpy at 312 MB/s per 1080p60 stream, 1.2 GB/s at 4K60. A 16-stream appliance would need ~19 GB/s just for copying — most of a NUMA node's memory bandwidth
- NIC scatter-gather DMA: segment 1 = header mbuf (~62B), segment 2 = chain extbuf (~1260B). Requires `RTE_ETH_TX_OFFLOAD_MULTI_SEGS`

### RX Frame Buffers
- Allocated via `mt_rte_zmalloc_socket()` (`rte_zmalloc_socket` wrapper) — zero-initialized
- `framebuff_cnt` typically 3: one assembling, one for app, one spare
- Zero-init covers a buffer's **first use only** — buffers are recycled, so a gap left as-is reads as the frame the buffer carried before

### DMA Copy Engine (RX)

Decision tree for each received payload:
```text
payload_size >= 1024 (ST_RX_VIDEO_DMA_MIN_SIZE)?
  ├─ YES → DMA copy (borrow mbuf until DMA completes, inc dma_nb)
  └─ NO  → CPU memcpy (immediate, no tracking needed)
```
- DMA must not cross hugepage boundaries
- Borrowed mbufs tracked via `lender` field in `st_rx_muf_priv_data`; returned after DMA completion
- Frame completion waits for `dma_nb == 0`

### mbuf Private Data (`mt_muf_priv_data`)
**Union** (32 bytes) of TX and RX variants:

| TX fields (`st_tx_muf_priv_data`) | RX fields (`st_rx_muf_priv_data`) |
|---|---|
| `tsc_time_stamp` (8B) — TSC pacing target; all-RL ST20 frames: pkt 0 only | `offset` — destination offset in frame |
| `ptp_time_stamp` (8B) — PTP / launch-time target; all-RL ST20 frames: pkt 0 only | `len` — payload length |
| `priv` (8B) — pointer to owning session/frame | `lender` — borrowed mbuf pointer (DMA) |
| `idx` (4B) — packet index within frame | `padding` |

Chain mbufs have `priv_size = 0` — metadata in header mbuf only.

### Why Not a Mempool for Frame Buffers?
Frame buffers are large (5.2 MB), few (3 per session), long-lived (entire session), and DMA-referenced. A mempool would waste hugepage memory on rounding/alignment/metadata. The alloc/free pattern (refcount/state machine) doesn't match pool semantics (alloc/free). Use `rte_zmalloc_socket` instead.

### RX Session-Level Frame State (Separate from Pipeline States)
Simple refcount-based lifecycle at the session layer:
- `refcnt = 0` → FREE (available for `rv_frames_get()` — linear scan for refcnt==0, atomic increment)
- `refcnt = 1` → IN USE (being filled by RX assembly, or held by app)
- `rte_atomic32_dec` → FREE (returned by app via `rv_frames_put()`)

The pipeline layer (`st20p_rx_frame_status`) adds richer states on top of this.

### Key Constants & Gotchas
- Pool names include `recovery_idx` suffix: `_HDR_0`, `_HDR_1`... (unique across recovery cycles)
- `rte_mempool_create` fails on duplicate names — recovery_idx prevents this
- ASAN: Meson option `enable_asan`, poisons freed hugepage memory
- EAL flags:
  - `--match-allocations`: Forces 1:1 allocation→hugepage mapping. Without it, DPDK may merge adjacent allocations and freeing one pool won't reclaim hugepages because they're merged with a live allocation
  - `--in-memory`: Disables shared memory files in `/var/run/dpdk/`. Avoids filesystem ops, permission issues, stale lockfiles after crash
- x86 cache line: 64 bytes (`RTE_CACHE_LINE_SIZE`)
- Default descriptors (`mt_dev.h`): RX on ice/iavf ports fit to the L3, 1024 to 2048 (RX Video Frame Copy Is Cache-Bound), else `MT_DEV_RX_DESC` 2048 (`MtDevRxDescDriverTest`); TX per port: `MT_DEV_TX_DESC_DEEP` 2048 on a deep port, else `MT_DEV_TX_DESC` 512 (`MtDevTxDescTest`). An AUTO port that falls back to TSC keeps 2048, safe as it reclaims.
  - Deep (`inf->tx_deep`, `dev_tx_deep()` in `dev_config_port()`): an RL, TSN or AUTO-with-TM iavf/ice port whose cleanup frees (`MT_DEV_TX_CLEANUP_FREES`), without a shared TX queue or a user `nb_tx_desc`.
    Only a deep port reclaims, flushes bounded, skips the done cleanup, gives the port pad a ref of its own and sizes its pools from what its queue keeps; every other port keeps main's behaviour there.
  - A zero-copy (chained) video pkt takes 2 TX descriptors, so the deep TX queue holds 1024 pkts, ~3.8 ms at 1080p59.94: one lost scheduler slice (EEVDF ~3 ms). 512 holds 0.95 ms, which a shared CPU overran (`St20TxQueueStallTest`); a port that frees lazily keeps 512, as a deeper ring keeps more sent mbufs.
  - `nb_tx_desc` also sizes, so 512 → 2048 grows each on a deep port:
    - Pools: every TX session pool (video, audio, anc, fmd: its ring share, see Mempool Architecture), the per-port sys
      TX pool (`nb_tx_desc` + 1024), the shared-queue pool, and
      with `MTL_FLAG_TX_MONO_POOL` main's `nb_tx_q` × 2 × `nb_tx_desc` more mbufs per port,
      and on a deep port a mempool cache slack (`MT_MBUF_CACHE_SLACK`, 192) for each EAL lcore
      (`rte_lcore_count()`, every CPU unless `lcores` is set), at most `MT_MAX_SCH_NUM`, as its
      queues free into the cache of the scheduler that bursts them (`dev_tx_sys_pool_elements()`,
      `MtDevTxPoolTest`): 131071 at 17 queues of 2048, 32767 at 512; at 6 queues of 2048 32767 up
      to 26 lcores and 65535 from 27, where main's 18 slacks give 32767. RTCP rings, RTP rings,
      audio and anc sessions on top of that are not counted, as on main.
      - The port's TX queue count is no bound: a scheduler's cache keeps the pool's mbufs after
        its sessions migrate or end, and a session create on the `mtl_init()` thread, the EAL main
        lcore, builds its pads from the pool.
    - RTCP: on a deep port the retransmit ring is at least `nb_tx_desc` (`tv_rtcp_buffer_size()`), and the TX video pools count it.
      Its copy pool (`rtcp_tx_pool_n()`) holds what its queue keeps, a descriptor a copy, the 32 copies a retransmit loop makes before it bursts them, and the cache slack: 4095 at 2048, as many retransmits from a whole-ring NACK as a pool a ring larger (`RtcpCopyPoolParityTest`).
      - A PMD that frees an rs batch of 32 before the loop copies its next bulk leaves that bulk spare: one copy under `nb_tx_desc` + the slack runs dry. Off deep ports the pool is main's retransmit ring + `nb_tx_desc`.
    - Zero copy: a frame is free once the PMD frees the last mbuf pointing into it
      (`tv_frame_free_cb()` → `notify_frame_done`).
      - PMD: the iavf and ice scalar xmit (`ci_xmit_pkts()`, which MULTI_SEGS forces) cleans the
        oldest done rs batch (`tx_rs_thresh`, 32) a burst while fewer than `tx_free_thresh` (32)
        descriptors are free: a TX ring later, 1024 pkts after the frame left at 2048. Only since
        DPDK 26.07 does the cleanup free the mbufs; before, they wait for their sw_ring entry's reuse.
      - 26.07+ (`MT_DEV_TX_CLEANUP_FREES`): on a deep port `dev_start_port()` sets
        `tx_free_thresh` to `nb_tx_desc` − 2 × `tx_rs_thresh`, so a burst, a burst of none too
        (`mt_txq_reclaim()`), frees a batch while 2 are in use, and records
        `mt_if_tx_reclaim_rs_thresh()`. Every other port keeps the PMD defaults (`MtDevTxReclaimTest`).
      - Session (`tv_tx_reclaims()` → `s->reclaim.enabled`): frames of ≥ rs pkts on every
        port (2 × rs − 1 descriptors after a frame's last pkt free its batch, 2 a pkt),
        dedicated queues, no RTCP. `tv_frames_out()` asks the app for a frame only once every
        frame but the last one built is back, reclaiming every `ST_TX_VIDEO_RECLAIM_NS` while
        it waits (`tv_frames_reclaim_poll()`, `STI_FRAME_RECLAIM_WAIT`): any 2 buffers keep zero copy. Before 26.07 it could wait for good.
      - RL transmitter: a visit that waits for the warm-up window or finds the builder ring
        empty bursts none (`video_trs_rl_reclaim()`) only for a batch no call went for. The
        PMD frees the oldest done batch in a tx_burst while more than 2 batches are in use; a
        burst short of room may free more. Every RL transmitter burst goes through
        `video_trs_rl_txq_xmit()`, which counts it as a call for the oldest batch done, one
        a batch time (rs_thresh / 2 NORMAL pkts of shaper time, `trs_reclaim_tsc`), at most
        the ring's batches back; a burst refused or cut short owes none before its return.
        So it makes none while bursts flow or the wire is stuck,
        catches up one call a visit after a gap, and with chained pkts makes no call ahead of
        the wire; with copied ones (1 descriptor each) about half the calls before it free
        nothing. The frame before leaves the ring full of done batches.
        A warm-up pad burst frees one before its doorbell, ~1.4 µs at 720p59.94, which takes
        the first burst past `ST_TX_VIDEO_RL_STALL_NS` (`St20TxRlReclaim`).
        The visit that waits for its window, the one that opens it too, times the reclaim by
        the read that tests the window, so a due batch goes ahead of the pre-arm's pads. A
        visit that finds the builder ring empty reads the TSC for the reclaim only for a
        batch due when the transmitter call began (`mgr->visit_tsc`), and a port that does
        not reclaim (rs_thresh 0, ST22) reads none (`St20TxRlIdleCost`); a batch due since
        goes in the port's next NIC call, a late packet 0's burst included
        (`St20TxRlReclaim.ABatchDueSinceTheCallStartGoesInTheNextNicCall`).
      - Hang: a hung queue holds the frames too, and with nothing to send the transmitter sees no
        burst fail. A wait past `tx_hang_detect_time_thresh` (at least 2 frame times) flags the
        recovery of every leg idle as long (`tv_frames_out_hang()`); a reclaim gap past half of
        it restarts the wait, as the scheduler stalled, not the queue. The wait counts from the
        next frame's warm-up start at the earliest (`tv_next_frame_open_tsc()`:
        `tsc_time_frame_start` − `warm_pkts` × `trs`), as the waited frame's last batches leave
        only behind it, so a USER_PACING gap is no hang; a target past 1 s, which the
        transmitters send at once, counts from the wait. No per-leg signal tells a
        hung R leg from a healthy P, so both recover, and P's recovery first flushes R (TX Pad
        Flush): to the flush deadline in the tasklet, 2 ms + 2048 × 1538 B at the queue's rate,
        ~60 ms at 480p59.94 (54.4 MB/s), or 2 ms and a batch's drain, ~3 ms there, if the full
        ring refuses the mark. Where R did not drain (-EBUSY), or the flush had no sys TX mbuf
        for its mark (-ENOMEM), R's queue may still hold the frames and pool mbufs, so the
        session ends unrecoverable (`stat_unrecoverable_error`, `ST_EVENT_FATAL_ERROR`) before
        it hands a frame back or replaces a pool (`St20TxQueueRecoveryFlushFailTest`).
    - `rte_eth_tx_done_cleanup()`: in DPDK 26.07 iavf, ice and i40e walk the `nb_tx_free` entries
      from `tx_tail` and each batch their own cleanup frees, freeing again the mbufs
      `ci_tx_xmit_cleanup()` freed and left in the sw_ring: up to the free part of the ring, ~1984
      at `tx_free_thresh` = 2048 − 64. `mt_dev_tx_done_cleanup()` and `mt_tsq_done_cleanup()` never
      call it there (`mt_dev_tx_done_cleanup_unsafe()`); without a deep port they return -ENOTSUP.
      It runs only on TX hang recovery (`mt_txq_done_cleanup()`): video
      `tv_queue_fatal_error()`, audio and ancillary `st_tx_link_renew_queue()`. There a deep port
      flushes the failed queue instead with the bounded flush alone (TX Pad Flush), so its done
      mbufs are back before the session pools go; without a sys TX mbuf for its mark it returns
      -ENOMEM rather than run the lazy loop, 2 × `nb_tx_desc` timeouts of 1-2 ms each in the
      tasklet on a hung ring. A deep port with a ring under 3 batches has no bounded flush and
      leaves the done mbufs, ≤ 63, to the queue. While it holds them `tv_mempool_free()` refuses
      to replace the session pools, so that recovery ends with the session dead
      (`stat_unrecoverable_error`) instead of the pools corrupted. Every other port, a shared
      queue's too, calls it as on main, where 26.07 iavf, ice and i40e free those mbufs twice: a
      known bug (`MtDevTxDoneCleanupNotDeepTest.FreesNoMbufTwice`, skipped).
    - Other sessions: on a deep port `tv_pkts_capable_chain()` keeps zero copy while
      `st20_total_pkts` × (frames − 1) ≥ `nb_tx_desc` / 2 (the queue at 2 descriptors a pkt), or
      the larger RTCP retransmit ring (≥ `nb_tx_desc` pkts, it holds queued pkts too, and only
      newer pkts release it), plus the 512 of the builder ring; short of it
      `tv_st20_frame_begin()` refuses a frame still referenced ("refcnt not zero"). At 2048 with
      RTCP and 2 buffers 720p and 1080i copy: a user decision, the workaround is `nb_tx_desc` 512
      or 3 buffers. Every other port keeps main's bound (`nb_tx_desc` pkts, no builder ring),
      which zero-copies 480p BPM (686 pkts) on 2 buffers at 512 and meets its frames still
      referenced where the PMD frees lazily, and a 576p RTCP session too: known bugs
      (`St20TxZeroCopyLazyTest` P480Fb2Desc512, `NotDeepRtcpRingSpanningEverySpareBufferCopies`,
      skipped).
    - Time: the RL training pad trains fill the ring, and the training waits for it to drain (video ~7.5 ms at 1080p59.94, audio ~170 ms at 0.33 ms ptime), and the stop-time flush waits for each queue to drain (TX Pad Flush; on a lazy port 2 × `nb_tx_desc` pads at the queue's rate, ~0.2 s per audio RL queue at 0.33 ms ptime).
    - Recovery: `tv_queue_fatal_error()` flushes the other redundant leg inside the tasklet, its ring's drain if it is healthy (~4 ms at 1080p59.94, ~8 ms with 2048 descriptors queued), so the scheduler's other sessions miss that much once, after a TX hang that is already fatal (a hung one: see Zero copy, Hang).
      - On a deep port, without a sys TX mbuf for the mark it skips that flush (`mt_txq_recovery_flush()`, -ENOMEM) rather than run the lazy loop, and the session ends unrecoverable (see Zero copy, Hang).
- RX mempool element count: `nb_rx_desc + 1024` (headroom), rounded to `2^q - 1`: 4095 at 1024 or 2048 descriptors, 2047 at 512
- Mempool element size cache-aligned: e.g., 1494 → 1536 (rounded to `MT_MBUF_CACHE_SIZE = 128`)

---

## §4 Concurrency & Locking

### Two-Tier Locking
- **Data plane**: `rte_spinlock_t` — never sleeps, used in tasklets
- **Control plane**: `pthread_mutex_t` — allowed to sleep, used in create/destroy

### Session Access Pattern
Three variants (RX video; audio and ancillary alike):
- `rx_video_session_get()` — blocking `rte_spinlock_lock`
- `rx_video_session_try_get()` — non-blocking `rte_spinlock_trylock`, used by the tasklets
- `rx_video_session_get_timeout()` — `mt_spinlock_lock_timeout`

Paired with `rx_video_session_put()` (unlock). Always get→work→put.

TX video (ST20/ST22) tasklets take no lock. `tx_video_session_dp_get()` publishes the slot it
is on in `mgr->dp_slot` (a plain store), checks `rte_spinlock_is_locked()` (an acquire load)
and skips the session while it is held; there is no put, and `tx_video_session_dp_done()`
publishes -1 at the end of the loop. Every control-plane
access (`tx_video_session_get()`, `_get_timeout()`, `_get_empty()`, and
`tv_api_lock()` for `update_destination`) locks, then calls
`mt_sch_quiescent_wait()` on the manager's scheduler (`mt_sch_instance(mgr->parent, mgr->idx)`).
`st_tx_video_session_migrate()` re-points `s->mgr` / `s->idx` before the old slot is released,
so `tv_api_lock()` that finds the old slot no longer holding `s` retries once at the new one;
-EIO only if neither try found `s` where it read it (migrations racing both, e.g. across a
stall of one admin period):
- Writer: `t = fetch_add(qs_token) + 1`, a seq_cst fence, then poll until `qs_seen >= t`: `MT_SPIN_POLLS_BEFORE_SLEEP` (1000) `rte_pause()` polls, then 1 µs sleeps, since an unpinned `MTL_FLAG_TASKLET_THREAD` scheduler may need the writer's CPU; `mt_spinlock_lock_timeout()` backs off the same way. Returns at once on the scheduler's own thread
- A pass still running after those polls may be blocked on the writer (a callback on an app mutex it holds, an internal `tx_video_session_get()` from a callback path on a session it holds, `tx_mutex` of a shared queue).
  The writer then issues one `membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED)` and also returns once `dp_slot.idx` is not its slot: so it waits only while the tasklets are in that session, as it did for the per-session lock they used to hold
- Why it is sound: the IPI makes the tasklet's earlier slot stores visible to the writer and the writer's lock visible to the tasklet's later lock loads (the asymmetric fence of liburcu's urcu-memb and folly; the light side is `atomic_signal_fence()`). If the writer saw the slot change after it was its own, a second membarrier drains the tasklet's WC doorbell stores, as a pass end does
- `mt_sch_dp_slot_init()` registers the process once. Without membarrier(2) (kernel < 4.14, a seccomp filter) `dp_slot.fence` makes each slot store a full fence instead; Windows uses `FlushProcessWriteBuffers()`
- `_get_timeout()` bounds the lock and the wait each, unlocks and returns NULL on timeout; the stats dump passes `ST_TX_VIDEO_STAT_TIMEOUT_US` (1 ms), as a busy pass takes tens of µs
- Scheduler (`sch_tasklet_func()`): a pass ends by publishing `qs_seen = qs_token` when the token changed; asleep or stopped, `qs_seen = UINT64_MAX` (offline), so it never blocks a writer. Going online stores the token then a full fence, else the pass's first loads could pass that store
- Publishing and going offline issue `rte_wmb()` first: the old per-session unlock `xchg` drained the WC / MOVDIRI doorbell stores, and a migrated session keeps its TX queue on the new core
- `ops->start` runs offline on the scheduler thread at loop entry, so its wait returns at once; it still takes the blocking get, as `tvs_tasklet_start()` does, to exclude other writers.
  On runtime registration (`mtl_sch_register_tasklet()` on a started scheduler) it runs on the registering thread with the scheduler online, but the manager has no sessions yet (`max_idx == 0`), so it takes no lock and does not wait
- Loading the writer's token, not counting passes, is what makes it sound: the next pass's loads cannot pass that acquire load. Against going online it is the store-buffering pattern: writer stores the lock, fence, loads `qs_seen`; scheduler stores `qs_seen`, fence, loads the lock
- A get holds the lock until no pass that could have missed it runs, so the tasklets can skip that session for up to about two passes: the rest of the pass in flight, the next one, until the put. Admin CPU-busy does this to every TX video session every 6 s, the stats dump every 10 s
- Stats get/reset take no session lock and do not wait for the tasklets. `st20_tx_get_session_stats()` is lock-free: per field it loads `stat_api_base` acquire, then the `port_user_stats` counter relaxed, and returns the difference.
  The base is a value the counter had, so the counter it then reads is no smaller (read-read coherence) and the difference never underflows; a get racing a reset may mix fields counted from before and after it.
  A reset release-stores the current values into the base instead of zeroing, so the counters stay monotonic and the stats dump's `stat_snapshot` deltas run across a reset. `stat_reset_lock` only serializes resets, so the base never goes back: the tasklets' own code never takes it, a callback calling reset may. `s` does not move on migration, so neither call needs the slot.
  A formal C11 data race (plain `++` / `+=` against atomic loads), relied on for aligned 64-bit counters on 64-bit targets (`RTE_BUILD_BUG_ON`s at the walk). Writer rule: after `tv_attach()` only `++` / `+=`, by the session's scheduler thread; no memset, struct assign or constant stores.
  Why: a stats reader in a loop re-locked before each pass reached its session and kept it off every pass (`St20TxSessionLockStarvation*`)
- Callbacks run on a scheduler thread, mid-pass, and a writer may hold a session lock while it waits for the tasklets to leave that session.
  Stats get/reset work from any callback, the session's own included, as they take no session lock
- Everything else is not for callbacks: `*_tx_free()` and `st20p/st22p_tx_free()` return -EBUSY on the session's own scheduler thread (the calling tasklet may still use the session, and the pipeline would free a ctx the transport still calls back into); `update_destination` too, as `mt_dst_macs()` may wait for ARP (`arp_timeout_ms`, 60 s by default) and stall the scheduler;
  `*_tx_create()` takes `tx_video_mgr_mutex`, which attach/detach hold across an untimed wait
- The untimed wait lasts as long as the tasklets are in that one session, as the old lock did: two callback paths on different schedulers that each take the other's session with an internal `tx_video_session_get()` deadlock, as they did under the lock
- Why: the per-session `trylock`/`unlock` is a locked `xchg` each, and the unlock after `rte_eth_tx_burst()` waits for the descriptor stores and the doorbell; it was ~19% of a saturated scheduler core. An unprotected prototype that dropped both locks went from 6.98 to 7.89 Mpps (+13%); this protocol, 28 1080p59.94 sessions at full clock:
  5.60 to 6.45 Mpps (+15%, the aliasing still present; Xeon 8480+, E810 VF, RL pacing)

RX video (ST20/ST22) tasklets keep the lock: `rvs_tasklet_handler()` trylocks each
session and runs its callbacks under it, so a blocking get from such a callback spins forever.
On the session's scheduler thread (`mt_sch_on_own_thread()` of the handle's `sch`):
- `*_rx_free()`, `*_rx_update_source()` (st20, st22, st20p, st22p) and `st20rc_rx_free()` return -EBUSY in any callback there, as on TX: whether the lock is held depends on other threads (admin, stat dump), and an update would run the queue, flow and mcast setup on the scheduler
- The pipelines and `st20rc_rx_free()` check once, before they release anything, then free their transports with `rv_st20_free()` / `rv_st22_free()`, so no later check can refuse mid-teardown; `st20rc_rx_create()` cleans up a partial create with the unchecked `rx_st20rc_free()`
- Stats get/reset (`rv_stats_lock()`) only trylock there: -EBUSY in the session's own callbacks, a transient -EBUSY in other callbacks or tasklets while another thread holds the lock; `st20p_rx_reset_session_stats()` then keeps the pipeline counters. Other threads block on the lock as before
- Not covered: the pkt lcore thread (`rv_pkt_lcore_func()`) completes frames without the lock and is not the scheduler thread; a free from its callbacks waits for that very thread to stop.
  Nor are two callbacks on different schedulers that each query the stats of the other callback's session: the blocking branch of `rv_stats_lock()` spins on the lock that callback holds, so they deadlock, as on TX

Never log under a session spinlock: tasklets skip the session while it is held. Copy the
counters under the lock, `put`, then log the copy (TX video: `tv_stat_collect()` /
`tv_stat_log()`).

### Lock Ordering
- Manager mutex → session spinlock (never reverse)
- Migration: target manager mutex → source manager mutex
- No ARP lookup under any of them: it may take `arp_timeout_ms` for each port. The creates and address updates call `mt_dst_macs()` first and pass the MACs down
- RX flows: `rx_queues_mutex` → flow `mutex` (`impl->flow[port]`) → `vf_cmd_mutex` (leaf). An iavf VF reset holds the flow mutex from the pre to the post reset callback, on the `dpdk-iavf-event` thread, so `mt_rx_flow_create/free()` wait out a reset
  - `rv_mgr_update_src()` and `rv_mgr_detach()` reach the flow mutex under a session slot spinlock (`rv_uinit_hw()` → `mt_rxq_put()`), so other lockers of that slot (e.g. `admin_cal_cpu_busy()`) spin until a reset ends; no cycle
- `lcore_mutex` serialises lcore get/put per instance and is a leaf, taken under `mgr_mutex`, a scheduler's `mutex` and the RX video slot spinlocks; only the lcore flock and the manager round trip run inside it. RX auto-detect takes it on a tasklet to add a pkt lcore, where flock / IPC already blocked
- `instance_mutex` serialises all `instance_fd` messages (lcore, flow, UDP filter, queue, xsk map) and is a leaf below it. A round trip takes at most `MT_INSTANCE_TIMEOUT_MS`; while an answer is late (`instance_late_bytes`), further requests fail at once.

### Atomics Usage
- Frame refcnt (`rte_atomic32_t`) — TX extbuf lifecycle
- Session count in managers — manager needs to know when all sessions gone
- Stats counters — relaxed ordering sufficient
- RX bitmap `mt_bitmap_test_and_set()` — atomic test-and-set per packet
- RX DMA mbuf borrowing — `lender` field tracks borrowed mbufs

### Shared Queue Contention
- TX Shared Queue (TSQ): spinlock-protected, multiple sessions enqueue
- RX Shared Queue (RSQ): dispatcher thread distributes mbufs to per-session rings

### Common Race Conditions
- Create vs destroy: manager mutex prevents
- Create vs admin migrate: a video create publishes the session in `sessions[]` before it stores its `st20_handle`/`st22_handle`, which holds the quota a move needs. The create stores it under the session spinlock, and the admin scan, under the same lock, skips a session without one (`MtAdminMigrateTest`)
- Free vs admin migrate: a free may follow the admin scan before the move. The scan reads the session's quota and slot under the slot lock, and the move gives up unless that slot still holds the session, with a handle, that quota and, for RX, migration allowed.
  A free and a create can still put a session passing all of that at the same address in the same slot; the move then takes it, with a matching charge (`MtAdminMigrateReplacedTest`)
  A move may also come between the free's read of the handle's `sch` and its manager mutex: `tv_api_free()` / `rv_api_free()` re-check `sch` under the mutex and retry on the new scheduler (`MtAdminMigrateFreeTest`).
  After a failed detach they neither put the quota nor free the handle.
- RX update source vs admin migrate: `rv_api_lock()` works as `tv_api_lock()`: it checks that the slot it locked still holds the session, and retries once at the new one (`St20RxSessionLockRacingTest`)
- Port reset during active sessions: drain queues first
- Stats read during session teardown: get/put pattern protects

---

## §5 Pacing, Timing & Performance

### Why Pacing Exists
ST2110-21 mandates packets spread evenly across frame period. 1080p60: ~4,500 packets in ~16.7ms, ideal spacing ~3.7µs (`trs`).

### Hardware Rate Limiter (RL) — Preferred
Intel E810 Traffic Manager enforces per-flow rate limits:
- Configured with exact wire rate adjusted for blanking (`reactive` factor: active_lines/total_lines, e.g., 1080/1125)
- NIC hardware spaces packets — CPU just enqueues
- Sub-microsecond accuracy, zero CPU overhead for timing
- Max shapers: `MT_MAX_RL_ITEMS = 128` per port
- IAVF queue rates persist in the PF across processes and nothing resets them at uninit; with DPDK 26.07.91 or later the next non-RL init clears them, and an RL init overwrites them, see [iavf Per-Queue Rate Limits Outlive the Process](#iavf-per-queue-rate-limits-outlive-the-process)

### Software TSC Pacing — Fallback
When no hardware RL available:
- Read TSC → compare against `pacing.tsc_time_cursor`
- Too early → return, let scheduler poll again
- On time → transmit

Only AUTO falls back. An explicit `mtl_init_params.pacing` is never replaced by TSC; where it cannot be honoured, `mtl_init` or the session create fails. `mt_user_auto_pacing()` tells the two apart:
- `mtl_init`: `MTL_FLAG_SHARED_TX_QUEUE` with any way but TSC; PTP on the system-time default (neither `MTL_FLAG_PTP_ENABLE` nor `ptp_get_time_fn`) or with `MTL_FLAG_PTP_SOURCE_TSC`; TSN without launch time, PTP or a started HW timesync, or with no TX queue on any port, so an RX-only instance asks AUTO.
- Session create: `tv_init_pacing_ways()` refuses a leg whose port paces another way than asked, a TSN port with no TX queue or RL on ST22 frames. A failed pad training fails `tv_attach()`.
- RL queue rate: `mt_dev_get_tx_queue()` gives no queue when an RL rate fails and the port stays RL, so a session create or a queue recovery there fails, the recovery with `ST_EVENT_FATAL_ERROR`. A failed commit may have cleared the driver's TM hierarchy, which nothing rebuilds, so later RL queues on the port may fail too.
- Audio: `ST30_TX_PACING_WAY_RL` at a ptime of 2 ms or more fails with -ENOTSUP. An RL queue request of audio, also for ST30 AUTO, fails on an explicit RL port whose rate fails.
- Audio on a port that chose RL for AUTO: the rate failure still turns the port to TSC and hands out the queue, and audio does not read the port's way again after `mt_txq_get()`: with a cached trained rate the ST30 RL session keeps RL on that unshaped queue, without one its profiling (ratio over 1.15) or `mt_txq_set_tx_bps()` (-ENOTSUP, no longer RL) fails it.
- Pinned by `MtDevPacingTest.*`, `MtlInitParams.Tsn*`, `MtlInitParams.OnlyTsnNeedsATxQueue`, `St20TxSessionVisitTest.*`, `Ways/St20TxSessionVisitExplicitWayTest.*` (each explicit way on each session kind), `St20TxRlTrainingTest.*`, `St20TxAttachFails.ExplicitRl*`, `St20TxQueueRecoveryTest.NoNewQueueEndsTheSession`, `St30TxPacingTest.ExplicitRl*` and `St30TxPacingTest.AutoWithFourMsPtimePacesTsc`.

### Bulk Size: 4, or 16 on RL
`s->bulk` is the pkts a builder visit builds and enqueues and an RL/TSC transmitter dequeues and bursts. `tv_bulk()` (`st_tx_video_pacing.c`) sets it in `tv_attach()` after `tv_init_pacing_ways()` and before `tv_init_sw()`, as `tv_mempool_n()` (two transmitter bulks on RL) needs it (`St20TxBulkAttachTest`, `St20TxBulkTest`):
- `ST_TX_VIDEO_RL_BULK` 16 only with the Sapphire Rapids tuning (`mt_spr_tuning()`, by default on SPR and later): an ST20 frame-level session (`MT_HANDLE_TX_VIDEO`, `ST20_TYPE_FRAME_LEVEL`) whose every port is RL and whose builder ring takes a bulk (`ring_count` > 16, so frames of ≥ 32 pkts).
  The per-visit cost (tasklet dispatch, ring ops, the `mt_txq_burst()` layers, the PMD prologue, the doorbell) then covers 16 pkts.
- `ST_SESSION_MAX_BULK` 4 (which `ST22_ENCODE_MIN_FRAME_SZ` also uses) otherwise, and always with the tuning off: slice level (a bulk waits for the lines of all its pkts), RTP level, ST22, any TSC/PTP/TSN port.
- 1 with `ST20_TX_FLAG_DISABLE_BULK`, and `tv_init_pacing()` forces 1 on TSC Narrow.
- `tv_init_pacing()` re-runs `tv_bulk()` after an RL training fails to TSC and keeps the smaller: TSC needs 4, and the pools stay sized for 16.
- `ST_TX_VIDEO_MAX_BULK` sizes `inflight`, `trs_inflight`, `trs_inflight2`, the builder's `struct tv_bulk` (`St20TxFrameStampTest.AllRlBulkOf16BuildsItsPktsInOneVisit`) and the RL transmitter's local `pkts[]`; the TSC, TSN and PTP transmitters never see 16 and keep 4.

**RL pads stay where bulk-4 bursts put them.** A pad follows a bulk-4 run (a dequeue's pkts up to a frame's start or end) at frame index q of k pkts when `video_trs_rl_pad_due(q, pi, k)` (the double form of `fmodf(q + 1 + pi / 2, pi) < k`) and the queue is not behind (§5 Warm-Up Padding, queue end).
- `video_trs_rl_slices()` walks a bulk of 16 in 4-pkt slices, bursting up to each due slice's end, then its pad; with none due the bulk is one burst. `video_trs_rl_due_slices()` gives the due slices with one double division a bulk (the later slices lie 4 apart in the remainder; only a bulk near a wrap tests each), bit-exact against `video_trs_rl_pad_due()` (`St20TxRlBulkDueSlicesTest`).
- `video_trs_rl_behind()` runs once per due slice, after the burst that ends it, with the next pkt's index, as bulk 4 runs it per due run, and counts `pads_left_out` alike (`St20TxRlDrainModel.ABulkOf16LeavesOutThePadsBulk4LeavesOut`).
  Every NIC call still goes through `video_trs_rl_txq_xmit()` and `video_trs_rl_xmit()`, so a refused bulk holds the queue end (`video_trs_rl_queue_full()`) and an accepted one adds its bytes (`video_trs_rl_queue_add()`) per call, unchanged.
  The full-ring premise is per pkt: the PMD (`ci_xmit_pkts()`) frees a batch for each pkt that does not fit, so a refused 16-pkt bulk of 32 descriptors still found the oldest batch not done (`St20TxRlDrainModel.ARefusedBulkOf16HoldsTheQueueEnd`); `St20TxRlDrainStream` runs at bulk 4 and 16.
- A short burst stashes the rest in `trs_inflight` and pads the slice it stopped in at once, as that slice's bulk-4 burst would; the retry walks the next slices. A refused pad stops the bulk too, so no pkt passes it: the rest starts at an untried slice (`trs_inflight_new_slice`), whose pad the retry checks.
- A held frame's first bulk sends no pad after its first slice, as bulk 4 never did. The tail (`video_trs_rl_xmit_tail()`) carries the held bulk up to its first due slice after that one, all 16 when none is due, and `video_trs_rl_slices()` sends the rest in the same visit (`St20TxRlTail.Bulk16Tail*`).
- With no burst short the pkt and pad order is bulk 4's, also at small user `pad_interval`s that put several pads in one bulk (`St20TxRlBulkWireTest` against a run model of bulk 4); under backpressure each pad leaves after 0..k pkts of its slice, as at bulk 4 (`St20TxRlBulkShortBurstTest`).
- A link down drops the same pkts and pads per NIC call as bulk 4, with a link check per burst instead of per 4 pkts (`St20TxRlBulkTest.LinkDownDropsWhatBulk4Drops`); the resume test still runs on packet 0, which heads its bulk.
- `st_tx_video_pacing_tx_trs()` adds a cached `bulk4_trs_u32` per whole slice of a burst, as that many bulk-4 bursts add, so the wire end needs no long double for 8, 12 or 16 pkts.
- `tv_rl_sawtooth_ns()` takes the slice, min(bulk, 4), so the RL plan (absorb, VRX budget) does not depend on the tuning (`TheRlBulkKeepsTheRlPlanOfBulk4`); `St20TxRlStallContractSpr` holds the stall contract with packet 0 heading a bulk of 16 (rows in `MTL_UT_RL_CONTRACT_SPR_CSV`).
- Bulks of 4 or less keep the plain `trs_inflight` retry: RTP-level bulks need not be 4-aligned, as `st20_pkt_idx` restarts at an RTP timestamp change mid-bulk (`St20TxRlBulkOffsetTest`).
- Check 1 judges the first pkt of each burst, so a bulk of 16 is judged per burst, and check 2's round budget is a bulk per visit (`d->round_ns_max`).

**RL mode**: NIC paces regardless of CPU burst size. RL transmitter sends up to 2 bulks per iteration (double-call). VRX compensation is for NIC burst behavior (`max_burst_size=2048`):
```c
pacing->vrx -= 2; /* VRX compensate to rl burst */
pacing->vrx -= 2; /* leave VRX space for deviation */
```

**TSC mode**: CPU controls timing. Bulk=4 → 3 packets of VRX budget consumed:
```c
pacing->vrx -= (s->bulk - 1); /* compensate for bulk */
```

**TSC Narrow mode**: Forces `s->bulk = 1` for maximum accuracy.

**Start snap**: outside RL the default `vrx` is VRX_full − (bulk − 1), and that − (bulk − 1)
covers the bursts TSC and PTP send back to back at each bulk's first target only when the start
is not early. So a start before its edge, epoch + `tr_offset` − `vrx`·`trs`, overflows VRX at
zero TX latency at bulk 1 (TSC_NARROW, `ST20_TX_FLAG_DISABLE_BULK`), on TSC and PTP at bulk 4,
and with a `start_vrx` near VRX_full. `tv_snap_start()` snaps a non-RL start up to the next
90 kHz tick, not the nearest, when the pre-fill spans at least a tick (`vrx`·`trs` ≥ 1/90 kHz),
and the EXACT-frame guard in `tv_frame_count_since_epoch()` uses the same snap. A user
`start_vrx` is not cut by bulk − 1, so one near VRX_full still overflows on TSC and PTP at bulk 4.
A shorter
pre-fill (a small `start_vrx`, ST22's 0) cannot overflow and keeps the nearest, as snapped up its
packet 0 could pass `tr_offset`; RL keeps it too, as its `snap_loss_ns` budget assumes. Snapped
up, a start is up to one tick (11.1 µs) after its edge, not half a tick either side, so the bound
on the headroom before a stall underflows VRX falls by half a tick: 29.5 → 23.9 µs for a `vrx` of
VRX_full at 1080p59.94 and 2160p59.94.

| Constraint | Impact |
|-----------|--------|
| `ST_TX_VIDEO_MAX_BULK = 16` | Array sizing, compile-time |
| Ring efficiency | Amortizes ring atomics over a bulk |
| PCIe doorbell | ~200-500ns per `tx_burst` MMIO. Bulk=4 → ~65K doorbells/sec vs 260K at bulk=1 |
| TSC VRX headroom | 3 of ~8 packets Narrow budget consumed |
| `ST20_TX_FLAG_DISABLE_BULK` | App can override to bulk=1 |

### Warm-Up Padding
At target − `warm_pkts`·`trs` the RL transmitter warms the NIC shaper with pads (`mt_build_pad()`, no RTP header). What follows depends on whether `tv_rl_plan_init()` planned the port: `s->rl_plan[port].armed` (`struct st_tx_video_rl_plan`, which also keeps `pad_size`, S below, the uncut pre-arm pad's bytes, and `trim_pads`; `pad_ns` and `bucket_ns` are 0 without a plan).
- A plan needs the inputs below, and the trim pads `tv_init_trim_pads()` builds on every RL port:
  - `pad_ns` = `trs`·pi/(pi+1), the shaper time of the mean training pad at that port's own
    measured `pad_interval` pi (trained or pre-trained, `tv_set_measured_pad_interval()`), scaled
    to a NORMAL pad by bytes: training sends a frame's pkts as pads, as `tv_build_st20()`
    builds them (`tv_pacing_train_pad_type()`: EXTRA 6 bytes longer, FRAME_TAIL the frame's rest;
    GPM_SL its NORMAL and LINE_TAIL ones), the pre-arm its own, to which `tv_rl_plan_init()` rescales `pad_ns` (pre-arm pad size, below). Unscaled, 1080p25 BPM
    (share 0.99881 before this fix, 0.99904 now) launched packet 0 13 ns a pad
    early on E830, 1.7 µs over a 130-pad warm-up. `tv_pacing_train()`
    keeps the whole ring full of pads for 71 frames, 32 a burst call (one a call measured an E810
    VF at 38.1 Gb/s, short of 4320p59.94's 41.7), then sleeps until it drains (`nb_tx_desc` pads,
    ~7.5 ms at 2048 and 1080p59.94): the pre-arm and the WAIT_TARGET hold both assume an idle queue.
    Untrained rates only. A pre-train result is keyed by the rate and the training's pad mix
    (`struct mt_pacing_pad_mix`, `tv_pacing_train_mix()`: bytes, NORMAL size, pads with the remain), so a
    session of another mix at that rate trains its own; reused, its `pad_ns` came out 0.119% too
    long (that BPM mix, before this fix) and packet 0 early. It is keyed by the
    queue's programmed rate too (`txq->bps`): a retrain
    for another mix makes `tv_init_hw()` program the rate's later queues ≥ 0.5% faster, so a
    session of the first mix trains again there. The bps retrain result stays the rate's alone,
    as audio uses it, and a new mix measuring slow on a retrained rate falls back to TSC under AUTO, with an `err()`, and fails the session under explicit RL.
    A training whose own retrain then fails drops that result, and its TSC fallback takes the leg's queue off the shaper, see [iavf Per-Queue Rate Limits Outlive the Process](#iavf-per-queue-rate-limits-outlive-the-process).
    The other leg of a 2022-7 session, set to TSC with it, keeps its trained shaper, which drains faster than TSC sends.
    A user `ops.pad_interval` or the static table gives none;
    `pacing->pad_interval` keeps only the last port's pi.
  - The rate programmed on the queue, bps = `s->queue[i]->txq->bps`: `tv_rl_bps()`, a bps retrain result, or the cached one `tv_init_hw()` looked up. A queue without its own `txq` (shared TX queue, AF_XDP, kernel socket) has none. `tv_queue_fatal_error()` gets the new queue at the old one's rate, which `pad_interval` and the plan were trained on.
    A queue an RL port left without a rate, as a training fallback does, is replaced by one asked for none, and the rate it carries is taken off: on iavf `ST_DEFAULT_RL_BPS` from `dev_init_ratelimit_all()` on a queue no session used yet, so nearly every time, else a last user's.
  - `bucket_ns` = B/bps + aim.
    - B/bps: the shaper fills the full burst bucket B at the programmed rate. On E830 its clock runs ~11.7% ahead of the 446.43 MHz psm_clk ice computes the profile with, so training measures a faster drain; the bucket measured 2048 B/bps (80.0 µs at 720x288p50), not `pad_ns`·B/S (71.6 µs), which launched packet 0 early. Where the clocks agree (E810) the two match within ~0.3%.
    - `tv_rl_burst_size()`: iavf VF 2048 (`ICE_SCHED_DFLT_BURST_SIZE` of the out-of-tree ice, already required for RL: 2 KB as released since 2.7.6, through `patches/ice_drv` before); DPDK ice PF only an explicit `rl_burst_size`, as `ice_cfg_rl_burst_size()` programs it (DPDK's own default is 15 KB); any other driver, native AF_XDP included, unknown.
    - aim = `st_tx_video_rl_tokens(bps)`·`pad_ns`/S, the longest token timeslot ice can program at that rate, as the shaper drains it. `ice_sched_bw_to_rl_profile()` picks the shortest timeslot (32 << encode psm_clk cycles) that adds more than 128 B, so at most 257 B.
      Above ~1.47 GB/s even the shortest, encode 0, adds more; 257 B still bounds it up to ~2.95 GB/s, where the bound becomes the tokens of 32 cycles of the slowest psm_clk, 367 MHz.
      A timeslot passes those tokens at the true rate, which drains at least S per `pad_ns`, so this holds whatever the NIC clock (`St20TxRlModelTest.TokensCoverEveryIceTimeslot` checks it against a copy of ice's encode on all four psm_clks).
- With a plan, `video_trs_rl_pre_arm()` queues pads that a shaper with a `bucket_ns` bucket would finish at the target; the real one, an aim smaller, finishes them at target + aim. Packet 0 follows them to the NIC in the same pass, so the shaper, not the tasklet, sets its launch.
  Every drain end the pre-arm counts, its idle clamp included, is the shaper's less the aim (`St20TxRlFastClockTest.FluidShaperLaunchesOneAimPastTheTarget`).
- The pads cover `(target − now) + bucket_ns`: `ceil()` pre-arm
  pads, the last burst holding the ≤ S/64 + 8 pads that take the surplus as cuts of 64 or 8 bytes
  (cut rounded down). `st_tx_video_rl_next_burst()` in `st_tx_video_rl.h` plans each burst, pure
  code that `St20TxRlModelTest` pins, and `video_trs_rl_trim()` points its cut pads at the two
  `trim_pad` mbufs of the port, whose 64 B or 8 B cut leaves them near full. The shaper drains such
  near-full pads by their bytes (the EXTRA pads, 6 B longer, showed it, see `pad_ns`); much shorter
  ones it does not (S/2, S/4, S/8 pads cost ~0.2–0.7 µs each), so no pad is cut by more than 64 B.
- The model puts the launch at target + aim, or within one 8 B cut after it (~56 ns at 1080p25);
  never before it. It counts pkt bytes only: a shaper that charges a per-frame overhead o (the
  trained rates fit ~4 B, the FCS) makes the cuts and the NORMAL share save less, so the launch
  lands later by up to ~o/S of the cut (~0.03 µs at 1080p25). The longer pre-arm pad would make it
  err the other way, so its `pad_ns` counts 8 B a frame, more than o (pre-arm pad size, below).
- **Token timeslots.** The shaper adds its tokens a timeslot apart, so it releases packet 0 at a
  tick, up to one timeslot before or after the drain end; the target's phase in the grid, random
  per run and beating with the frame period, picks the group (hardware: 2 or 3 groups a timeslot
  apart). A timeslot T ≤ aim releases packet 0 within T of target + aim, so in
  [target, target + 2·aim]: the aim makes it never early and adds at most 2·aim of lateness the
  plan cannot see (`St20TxRlFastClockTest.TimeslotGridNeverReleasesPacket0EarlyBehindTheAim`,
  `ut_trs_set_shaper_timeslot()`).
  - `tv_rl_plan_init()` keeps a plan only while aim + T ≤ `ST_TX_VIDEO_RL_GRID_LATE_MAX_NS`
    (4 µs), the TX side's share of the 0..+10 µs launch bound, calibrated on E830, not an
    ice or DPDK TM limit. T is
    `st_tx_video_rl_timeslot_tokens(bps)`·`pad_ns`/S: the longest timeslot
    `ice_sched_bw_to_rl_profile()` programs at the kbps iavf or the PMD truncates bps to, over
    the four psm_clks ice reads (`St20TxRlModelTest.TimeslotTokensAreTheLongestIcePrograms`).
    That model gives 720x288p50's measured ~8.2 µs timeslot (446 MHz, encode 7, 235 B, on a
    clock ~11.7% fast).
  - On E830, 720p25 (aim 4.05 + T ~2.2 µs) reached +10.8 µs, 720p50 (2.03 + ~1.1 µs) stayed
    within +8.1 µs, and the hold path measured +3.6..+5.1 µs at those rates.
  - SD holds: at ~30 MB/s every timeslot is over 128 B, > 4.2 µs, so 2·T alone exceeds the
    0..+10 µs launch budget whatever the aim.
  - The ~2 µs release grid once inferred on the early side came from frame-to-frame step sizes
    and is unconfirmed. Measured directly on the shaper at 720x288p50 (~25.6 MB/s programmed,
    ~8.2 µs timeslot; forced leads, credit sweeps), the launch minus the plan stayed within
    ±0.6 µs, and with the bucket at B/bps the main group sits at the hold latency. The armed
    formats measured never earlier than the hold path's minimum, +3.6 µs.
- The target is the 90 kHz tick the frame's RTP timestamp names (`tv_pacing_sync()` snaps
  epoch + `tr_offset` − `vrx`·`trs` to it), so the target sits −5.56..+5.56 µs off the unsnapped
  epoch time, by format: −2.67 µs at 1080p25, −1.34 µs at 1080p50, +4.63 µs at 1080p60, frame by
  frame at 59.94.
- Measured on E830 VF (NoCtx, NIC RX timestamps, packet 0 against that target, budget 0..+10 µs). The hold path (no plan) measured +3.6..+7.7 µs across formats; 720x288p50 alone held ±0.13 µs around +4.2 µs.

  | Format | aim | Old plan (`pad_ns`·B/S, no aim) | B/bps + aim, no timeslot gate | Now |
  |---|---|---|---|---|
  | 720x288p50 | ~9.4 µs | −12.0 / −4.8 / −1.6 µs, two groups ~8 µs apart | — | hold |
  | 1920x64p59.94 | ~13 µs | −11.9 / −7.6 / +24.5 µs, three groups | — | hold |
  | 480p59.94 | ~4.7 µs | −4.2 / −0.8 / +7.7 µs | hold (trim pads) | hold |
  | 576p50 | ~4.2 µs | −2.5 / +3.0 / +14.1 µs | — | hold |
  | 720p25 | 4.05 µs | −0.6 / +1.1 / +5.0 µs | +5.6..+9.3 µs, one frame +10.76 µs | hold |
  | 720p50 | 2.03 µs | +0.7 / +2.0 / +5.2 µs | +5.4..+8.1 µs | armed |
  | 1080p25 | 1.80 µs | — | +4.8..+7.5 µs | armed |
  | 1080p59.94 | 0.75 µs | +3.0 / +4.3 / +5.7 µs | +4.3 / +5.8 / +7.5 µs | armed |
  | 1080p59.94 ×8, VRX margin | 0.75 µs | — | pass | armed |

  The bucket alone without the aim (720p25: +1.9..+6.0 µs over 4 runs) leaves the early group a timeslot before the plan, which the model says can go early.
- Pre-arm pad size. The table is BPM, 1322 B pkts. An E830/E835 from NVM 2.x sends pkts shorter than ~1280 B in back-to-back pairs, up to 2 pkts ahead of the byte model, and two of ≥ 1292 B bring it back
  (1214–1274 B paired; 1292, 1304, 1314, 1322, 1342, 1400 B never; any burst size; NVM 1.20 and E810 do not pair). Pre-armed on such pads, packet 0 was early by up to 10 µs in EBU LIST: 1080p25 GPM_SL 1214/1262 B, 720p50 GPM_SL 1132 B, and tails on cut pads.
  - Rule: `st_tx_video_rl_pad_size()` = max(N, `ST_TX_VIDEO_RL_PRE_ARM_PAD`), 1356 B = `ST_TX_VIDEO_RL_PAD_MIN` (1292) + `TRIM_COARSE`, so every pre-arm and tail pad, cut ones too, is ≥ 1292 B. `tv_init_trim_pads()` builds `s->pre_arm_pad[]` and both trim pads on every RL port.
    In-frame and warm-up pads stay NORMAL. No NIC gate: a VF cannot tell E810 from E830.
  - Charge: `st_tx_video_rl_pad_ns()` scales by (S + 8)/(N + 8), `ST_TX_VIDEO_RL_FRAME_CHARGE` = 2 · `RTE_ETHER_CRC_LEN`. The trained E810/E830/E835 rates fit ~4 B a frame (3.98–4.06 over 16 rows at the 446 MHz psm_clk),
    and the E810 default scheduler recipe counts the frame and its CRC, no preamble or IFG.
    So packet 0 is late by 4(S − N)/((S + 8)(N + 4)) of the pre-arm, 0.02 % at 1262 B to 0.1 % at 1022 B; a shaper charging over 8 B would make it early. Whole-window lateness is not in `vrx_budget_ns`, `absorb_ns` or check 1 (which times from the plan's own drain end): at 24 B, 1080p59.94 4:2:0 8-bit (1022 B) landed 3.7 µs late against a 2.5 µs budget (`ShortestArmedPktLandsWithinItsVrxBudget`).
    The other byte ratios (cuts, drain end, aim, timeslot) count pkt bytes: late for N > S/2 − 4 = 674 B, early below it by under 1 % of what they scale, far less than the scaling's lateness. `video_trs_rl_reclaim()`'s batch scales back to NORMAL with the same charge.
  - Refused pads: `s->trs_pad_inflight[port]` is the mbuf all `trs_pad_inflight_num` refused copies hold references on and retry as. A refused pre-arm or tail pad, cut or not, retries as the uncut pad (later, never early); a refused in-frame or warm-up pad stays NORMAL.
    One pointer is enough because a port's refused pads are of one kind: in-frame pads and the tail go only past the retry block, which returns while any wait, and NORMAL pads refused in the call dequeuing packet 0 are dropped before any pre-arm (`trs_rl_pads_end` is 0 from that dequeue).
  - Costs: fewer, longer pads; the trim-pad gate needs a longer window and the late-entry zone, (trim_pads − 1) `pad_ns`, grows. A port whose window, `warm_pkts`·`trs` + `bucket_ns`, holds no more than `trim_pads` − 1 pre-arm pads has no plan and holds packet 0: pkts of a few hundred bytes, which main armed on their own pads. BPM pre-arms on 1356 B, not its 1322 B NORMAL pad.
  - Tests: `St20TxRlPadSizeTest.OnlyBurstOnCutPadsIsNeverEarly` and `St20TxRlTail.TailOnCutPadsOfAnE830IsNeverEarly` start a shaper that sends pads ≤ 1274 B early on cut pads, and fail with 1228 B cuts.
    `Packet0IsNeverEarlyForAChargeUpToThePlans` drains by a real 8 B and 4 B charge and fails with a `FRAME_CHARGE` of 4 or 24; `ShortestArmedPktLandsWithinItsVrxBudget` (1022 B, 4 B shaper) fails at 24 B.
  - Measured (EBU LIST, E830 NVM 2.20 and E810): every stream tested compliant, 1022 B 4:2:0 8-bit, 1214/1262 B GPM_SL, RGB-10, 4:4:4-10, 720p50/59.94 GPM_SL, 1080p25 and 2160p25 BPM, 2160p25 GPM_SL, forced tails and refusals: packet 0 +3.1 to +9.5 µs at 25/50 fps, +2.4 to +13.6 µs at 59.94 fps, whose spread main shows too.
    Main fails `packet_ts_vs_rtp_ts` at 1022 B on both NICs (−3.8 to +4.3 µs) and at 1262 B on E830 (−10.0 to +1.0 µs). MTL's check 1 flags packet 0 at 1022 B on about half the frames, on main as often: `tv_rl_plan_init()` warns that its vrx 4 leaves no stall limit.
    Open: other rates (at 1080p30/60 4:2:2-10 GPM_SL RL training fails on E830/E835, on main too, and falls back to TSC under AUTO; explicit RL fails the session), and 720p25 GPM_SL (1132 B), which had no plan before.
- Target is MTL's PTP time turned into TSC once per frame in `tv_pacing_sync()`, so on the wire the launch also carries that clock's error. It is independent of how many sessions share the scheduler only while every warm-up starts before its target and has a plan.
- The user-meta packet (`tv_frame_tx_start()`, sys queue) leaves when packet 0 is queued, up to `warm_pkts`·`trs` ahead of it, but after the previous frame's last packet; RX matches it by RTP timestamp and the timing parser skips it.
- The first burst into an idle shaper is the anchor: `plan->anchor_pads` = `ceil((bucket_ns + ST_TX_VIDEO_RL_TICK_NS + ST_TX_VIDEO_RL_STALL_NS) / pad_ns)` pads, at most 32 (4-6 at 720p and 1080p, 14 at 2160p59.94, 32 at 4320p59.94).
  Its return bounds when the shaper started.
  After its doorbell the shaper drains for those pads less the bucket it sent at once: where the 32-pad cap does not bind, for the aim, a 10 µs tick and the 2 µs a healthy next burst takes to its own doorbell.
  At 4320p59.94 the cap binds: in `St20TxRlAnchor`'s fixture (1262 B pkts, on 1356 B pre-arm pads) 32 pads are 7.9 µs in all, so a 10 µs tick in the second burst is a counted stall there, and a 5 µs one is covered.
- Pre-arm pads follow in bursts of up to `ST_TX_VIDEO_RL_MAX_PADS_PER_BURST` (32) copies of one mbuf (lib sets no `MBUF_FAST_FREE`, which would forbid the shared refcount). Each burst is sized from a fresh TSC and the drain end of a token bucket `bucket_ns` deep over what is queued.
- Three events count `stat_trans_recalculate_warmup`, each once: a stall between bursts, a stall inside a burst, kept or not (so a pre-arm that starts over after one stalled burst counts 1, and 2 only if a burst of the second pre-arm stalls too), and a pre-arm restarted because its refused pads went stale (below). A tail call that stalls counts as a burst.
  - Between bursts: every queued pad reached the NIC before it. If the queue drained and the bucket refilled (the drain end fell behind TSC − `bucket_ns`), the drain end resets to TSC − `bucket_ns` and the rest shrinks. While `trim_pads` still fit it, the cuts land packet 0 on the plan;
    with fewer the pre-arm stops and WAIT_TARGET holds packet 0 behind the pads already queued, which drain before the target (`St20TxRlFastClockTest.PreemptedBetweenBurstsShortOfTheTrimPadsHolds`, `IdleShaperKeepsThePlanWhileTheTrimPadsFit`).
  - Inside a burst: its doorbell rang at some time up to the return, `last_burst_succ_time_tsc` (read by `video_trs_xmit_succ()`, no extra TSC read).
  - If the return is more than `ST_TX_VIDEO_RL_STALL_NS` (2 µs) past the burst's planned drain start, the doorbell may have found the shaper idle; the stall is counted.
    Where the shaper is, is then unknown by the gap: pads planned on end late by up to it, never early. Within the plan's `absorb_ns` they go on, and packet 0 follows them in that visit (`St20TxRlAnchor.StallWithinAbsorbKeepsThePlanInThatVisit`).
    Past `absorb_ns` none follow, as re-planned from the return they could end early, and the port stays in WAIT_WARMUP.
    A later visit, once `trs_rl_pads_end` + `bucket_ns` has passed (those pads drained, the bucket full again), starts the pre-arm over as on a fresh frame; packet 0 then leaves on its plan, whatever the stall was.
    If `trim_pads` no longer fit behind `trs_rl_pads_end`, WAIT_TARGET holds packet 0 at once. Invariants:
    - Packet 0 is never early (`St20TxRlAnchor`, `St20TxRlStallContract`, `St20TxRlVrxFaults`): starting over too soon finds pads queued or the bucket short, which only delays.
    - A port waiting to start over keeps its target in the release scans (`video_trs_rl_pkt0_tsc()`), so past its target it leaves as a held one, and as one it counts no `stat_trans_troffset_mismatch` on top of its stall (`St20TxRlAnchor.StartingOverPastTheTargetLeavesInTheReleaseScan`).
    - Its waiting visits call `video_trs_rl_reclaim()` as the visits before the window do, so the anchor of the pre-arm that starts over carries no batch free ahead of its doorbell (`WaitingToStartOverFreesTheDueBatch`).
    - A queue recovery drops a late entry's pending tail (`trs_rl_tail`, `tv_transmitter_port_state_init()`).
  - VRX detector (no silent non-compliance, `doc/performance/rl_pacing.md`, "Check 1"): `plan->vrx_budget_ns` is how far past its own target a pkt may leave and still reach the receiver by its drain slot; 0 judges nothing. At create a port warns once if its vrx leaves no budget, or, armed, no stall limit (`St20TxRlVrxDetectBudgetBelowZero`).
    - The drain slot is `vrx` trs after the target (ST 2110-21 6.6.2); EBU LIST reads VRX 0 for one trs more.
    - The budget is that slot less the worst 90 kHz snap, the sawtooth and `ST_TX_VIDEO_RL_WIRE_NS`, the 5.5 µs the NIC and the wire add past the shaper (E810 TX to E830 RX).
    - `absorb_ns` is the smaller of the 4 µs share less aim, T and a fine trim, and this budget less two aims and a fine trim: check 1 takes packet 0 that late behind a kept stall, so one at the limit is not flagged (`St20TxRlAnchor.AStallAtTheLimitIsKeptUnflaggedAndPastItIsNotKept`).
    - The second binds at 1080p60 (2.18 µs GPM_SL, 1.90 µs BPM, 1.62 µs GPM) and 1080p59.94 (2.25 µs GPM, 2.53 µs BPM).
    - At 1080p60 BPM and GPM the limit is under the 2 µs stall test: a counted stall is never kept there, but a gap between the limit and 2 µs is not counted, so the plan goes on behind it and check 1 flags the frame (`St20TxRlAnchor.AGapBetweenTheLimitAndTheStallTestIsKeptAndFlagged`).
    - Every armed default format's budget is above check 1's on-plan lateness, a healthy first burst plus two aims and a fine trim: 0.87 µs of room at least, at 1080p60 GPM (`St20TxRlPlanArming.EveryRlFormatArmsItsPlanOrWarns`).
    - A frame past the budget counts once in `stat_rl.vrx_frames`, in `vrx_pkt0` too if at packet 0, and fires `tx_rl_event` cause 0; a frame started later than the budget counts in `start_late`, cause 1.
    - Every session below VRX 0 is flagged, with and without absorb (`St20TxRlVrxFaults`, `St20TxRlVrxDetect*`).
    - `St20TxRlVrxFaults` runs each fault twice: on the transmitter tasklet, and with a hold, where the test puts a session a counted stall left waiting to start over to WAIT_TARGET (a pre-arm restarted for stale refused pads re-plans inside the call, so in F6 and F7 the second run starts over too).
      The two make their pad calls at different times, so a fault at a fixed time lands in the calls of one only.
      A cell below the hold is therefore judged by its case, the fault at all its instants: with its own limit it is no deeper than the hold's worst, and `kBelow` pins which cases have such cells and how many (21 in 10 cases).
      That no longer catches a fault that costs the library's run at one instant and the hold as much at another, within those counts; one cell more, or a new case, fails.
    - Not judged: TSC/PTP pacing, a shaper drifting slower than `pad_ns`, the frame before's tail ahead of packet 0.
  - The 2 µs is absolute because a burst's CPU cost does not scale with the format, while a pad does (a pre-arm pad ~0.99 µs at 2160p59.94, ~8.9 µs at 720p60).
  - It is above a healthy burst (a 24-32 pad one returns 0.5-1.0 µs after its sizing read on an E810 VF) and at or below most timer ticks (2–10 µs). A shorter stall before the doorbell is not detected and delays packet 0 by up to its length.
  - The anchor and the bucket cover `bucket_ns` + 12 µs from the anchor's doorbell (7.9 µs in `St20TxRlAnchor`'s 4320p59.94 fixture, where the anchor is capped), and the bursts after it longer: a later burst's stall leaves the shaper no gap unless it outlasts them.
  - Tests: `St20TxRlWarmUpTest.Packet0LeavesOnTargetAfterAStallInAPadBurst` and `St20TxRlAnchor.ATickInTheBurstBehindTheAnchorChangesNothing`; `ut_trs_set_burst_stall()` stalls a burst before or after its doorbell.
  - Hardware, before the hold: E830 VF, 2× 720p60 st20p, wire timestamps from an E810 capture port whose PHC follows `CLOCK_REALTIME`, bpftrace for context switches and ≥ 1 µs interrupts on the scheduler CPU.
    - The 1 ms tick inside the pre-arm call moved packet 0 by 7.4 µs median (2.0 → 9.4 µs, max 4.0 → 15.4 µs).
    - 720p60's grid repeats in 3 frames (50 ticks): on that boot one phase met the tick in 1687 of 2395 calls, the others never. 1080p59.94 drifts (1–2 of 7177).
    - Not isolated, `kworker` preemptions gave 33 single-leg shifts of 52–272 µs in 240 s, and once the next frame's pre-arm took the still-busy shaper as idle (104 µs late, no stall of its own).
    - One 139 µs stall had no context switch, traced interrupt or SMI: unexplained.
- Refused pads count as queued and retry, batched the same way, via `trs_pad_inflight_num` ahead of packet 0, which can only delay it. They retry as uncut pre-arm pads: a refused cut pad hands its reference to the uncut one, so packet 0 is later, never early. Ports without a plan keep one pad per burst and per retry.
  On a plan, that holds only while the pads the NIC took still drain.
  Once they have drained and the bucket refilled (TSC − `bucket_ns` ≥ `trs_rl_pads_end`, the test the pre-arm's entry makes), a retry would launch packet 0 late by the wait, so each RL pass (`video_trs_rl_drop_late_pads()` in `video_trs_rl_pace()`) drops the pads waiting ahead of an unsent packet 0,
  with their references, and a pre-arm they ended starts over (`St20TxRlAnchor.PadsRefusedBehindADrainedAnchorStartOver`, `St20TxRlWarmUpTest.RefusedPadsOfAnIdleShaperAreDroppedNotRetried`).
  A burst stalled past `absorb_ns` drops its refused rest at once (`StalledAnchorPartlyRefusedDropsItsRest`).
  A pre-arm whose every pad was refused has `trs_rl_pads_end` 0, so past its target by two `trs` it counts a `stat_trans_troffset_mismatch`, which one that queued pads does not.
- Queue end (`doc/performance/rl_pacing.md`, "A queue behind its targets"): with every frame ready the queue is a ring ahead of the wire, so a NIC slower than the stream (DRAM load on its node) leaves the frame before queued at the next window, and pads planned from TSC would carry the lateness over, up to the ring.
  `trs_rl_queue[]` holds a lower bound of when the NIC ends what is queued, on a port with a plan and a deep queue; `video_trs_rl_queue_init()` sets it up with the reclaim batch, and `tv_transmitter_port_state_init()` drops it on every leg at a recovery.
  Only a refused burst of video pkts sets it, a full ring (`nb_tx_desc` less 3 rs batches, 2 descriptors a pkt, its small pkts counted at most, less the bucket `bucket_ns`, which a queue sending below rate refills) after the call's return,
  or after its floor, the later of `mgr->visit_tsc` and the port's last return, when the call returned past the margin of 2 batches less 4 pkts since (also at bulk 16); RTP-level sessions hold none;
  a burst the NIC took adds its bytes' shaper time to a held end past its return and drops one that is not, so no stall after a doorbell can lift it; refused pads leave it; a link change drops it, as `video_trs_link_down()` waits out the stale ring itself.
  The pre-arm starts its pads at a held end past its own start, and holds packet 0 to its target behind one past the target;
  `video_trs_rl_send_bulk()` leaves a due pad out while a held end is more than one trs past the next pkt's target (`video_trs_rl_behind()`, integer math, on the cache line of `trs_pkt0_tsc`). A full ring counts from the call's return and the dead band is one trs: a pre-call stamp and a wider band measured worse (`St20TxRlDrainModel`, `St20TxRlDrainStream`).
- Without a plan, `video_trs_rl_warm_up()` queues `ceil((target − now) / trs)` single-pad bursts and `ST_TX_VIDEO_RL_STATE_WAIT_TARGET` holds packet 0 until the TSC reaches target, so a late tasklet launches it late. A planned port whose target is more than `warm_pkts`·`trs` away holds too, without pads. Target already past: no pads, packet 0 goes at once.
- `video_trs_tasklet_handler()` runs the release scan before each session's visit and after the last (`video_trs_rl_release()`, `doc/performance/rl_pacing.md`, "The release scans"): a held packet 0 leaves at the first scan past its target, not a round later (`St20TxRlRelease`), and a port at most once a handler call (`trs_released`).
  The scan reads the clock again after each release, so a target its own sends pass leaves in it if its port comes after the releaser in scan order (`St20TxRlReleaseScan`).
  Behind a port whose pads the ring refused (`video_trs_rl_refused()`), the scans and the catch-up serve no later port, so a release can wait up to a round, bounded by hang detection (`tx_hang_detect_ms`, 1 s by default) (`F7RefusedRingWindow`).
  A late entry found at the window entry holds while its other port or another session waits on refused pads (`St20TxRlRelease.LateEntryHoldsBehindARefusalOfTheCallBefore`, `LateEntryHoldsBehindItsOtherPortsRefusal`); one the sizing read finds is not checked. A tail call the ring refuses whole drops its pads and holds packet 0 to its target.
- The mid-frame catch-up (`video_trs_rl_catch_up()`, `doc/performance/rl_pacing.md`, "Catch-up") is skipped while a visited RL packet 0 is due within 2 of its warm-up windows (`St20TxRlQueueAhead`).
- `tv_init_pacing()` sets `warm_pkts` to 80% of `pkts_in_tr_offset`, capped at 128, or 8 at height ≤ 576; 0 without RL, for wide pacing and for ST22.
- `stat_trans_troffset_mismatch`: target about two `trs` or more past, or more than `warm_pkts` pads (`warm_pkts`·`trs` with a plan) needed; no pads are sent.

### RL Pacing Limits
Progressive, height ≥ 1080; T = frame time. Interlaced, 720p and SD use their own `reactive`/`tr_offset` (`tv_init_pacing()`), same reasoning.
- **Frame budget.** Packets span `reactive`·T = 1080/1125·T at `trs` each. From the previous frame's last packet to the next target is `frame_idle_time` + `tr_offset` = (2 + 43)/1125·T, 0.67 ms at 59.94.
- **Warm-up window** [target − `warm_pkts`·`trs`, target], with `warm_pkts` = min(0.8·`tr_offset`/`trs`, 128).
  - Uncapped, the window is 34.4/1125·T. It opens ~10/1125·T (~150 µs at 60p) after the previous frame's last packet left the NIC.
  - That margin is what lets `video_trs_rl_pre_arm()` treat the queue as empty and the bucket as full: its drain starts at TSC − `bucket_ns`.
  - The bucket refills at the programmed rate in that idle gap, `frame_time`·(1 − `reactive`) − `warm_pkts`·`trs` (192.8 µs at 1080p59.94), so `tv_rl_plan_init()` holds a port whose B/bps is longer: only a DPDK ice PF `rl_burst_size` gets there (~63 KB at 1080p59.94); a larger one would have packet 0 land up to the shortfall late.
  - Pads queued behind an unfinished frame would make packet 0 late, so the window cannot grow past that idle gap. The 80% is margin, not a tuning knob.
- **Ring bound on a plan.** `tv_rl_plan_init()` keeps a plan only if (`warm_pkts`·`trs` + `bucket_ns`)/`pad_ns` + 1 ≤ `nb_tx_desc`/2, the aim inside `bucket_ns`. With the deep `MT_DEV_TX_DESC_DEEP` 2048, that must fit in 1023 pad drains (1024 less the `ceil()` pad), so the `warm_pkts` cap of 128 binds first; an RL port that frees lazily keeps 512, 255 drains, which the cap still fits.
- **Trim pads in the window.** The last burst keeps `trim_pads` pads, enough to cut up to a pad (S/64 + 8, 29 for the 1356 B pre-arm pad; a cut takes fewer, and the slack absorbs the one-pad drop to a fresh TSC). With fewer, packet 0 would launch late by what they cannot cut (seen +14..+24 µs at SD). `tv_rl_plan_init()` holds a port whose full window has at most `trim_pads` − 1 pads:
  `warm_pkts` 8 at height ≤ 576 gives ~10. Each frame, `video_trs_rl_pre_arm()` checks the pads left the same way, at its entry before any burst and after an idle shaper between bursts. After an idle shaper with too few left, it holds packet 0: WAIT_TARGET sends it at the target.
  At the entry, a plan whose `absorb_ns` takes a pad sends the pads that fit with packet 0 in one tail call, as a held release would go, so packet 0 lands under a pad late whenever the tasklet next runs (`St20TxRlFastClockTest.LateEntryShortOfTheTrimPadsLandsWithinAPad`).
  Without that, it holds (`LateEntryShortOfTheTrimPadsHoldsPacket0ToItsTarget`).
  A last burst whose own sizing read leaves too few pads to cut, as when the tasklet is preempted between the entry check and that read, is judged on what they cannot cut: within `absorb_ns` it goes with packet 0 in one tail call, else packet 0 is held (`LateEntryTheSizingReadFindsIsJudgedAsOne`).
- **Where the 128 cap binds.** Only UHD and above: 2160p is 524 → 128, a 4× shorter window. At 1080p it is 130 → 128, which makes no difference.
- **A stream's first frame (known limit).** At a port's first frame a late entry that may not tail, or a start-over that no longer fits (`video_trs_rl_fits()`), holds packet 0, as main holds every packet 0, and the CPU sends it at the first release scan past its target (`video_trs_rl_release()`).
  At stream start that scan waits behind the first frames of the scheduler's other tasklets, such as ANC and audio sessions, so packet 0 can leave tens of µs late; check 1 reports the frame. Later frames are not affected.
  Packet 0 holds there because letting a first-frame late entry tail within the VRX budget would move frame 0 close to the NoCtx 0..+10 µs launch bound.

**Tolerance at each point** (scheduler lateness, or a tasklet stall):

| Point | With a plan | Without a plan |
|---|---|---|
| Reaching WAIT_WARMUP's pre-arm | While `trim_pads` pads fit: packet 0 lands at target + aim, within an 8 B cut after it. Later: if `pad_ns` ≤ `absorb_ns`, the pads that fit go with packet 0, under a pad late; else WAIT_TARGET holds it to the poll at the target. At or past target: no pads, packet 0 late by the lateness. | ~0: WAIT_TARGET holds packet 0, so its launch is the tasklet's poll time. |
| Between pad bursts | A stall that ends before target shrinks the remaining pads (`stat_trans_recalculate_warmup`). If fewer than `trim_pads` are left, WAIT_TARGET holds packet 0, which leaves at the tasklet's poll at the target. | — |
| Inside a pad burst | Covered by queued pads: no change. A gap up to the larger of `ST_TX_VIDEO_RL_STALL_NS` (2 µs) and `absorb_ns`: packet 0 late by up to it. Longer (`stat_trans_recalculate_warmup`): the pre-arm starts over at a later visit, packet 0 on its plan; if `trim_pads` no longer fit, WAIT_TARGET holds it to the later of the tasklet's poll and the drain end of the pads in the NIC. | — |
| Frame body | The transmitter keeps the NIC ring full, so a stall up to `nb_tx_desc`/2·`trs` (2 descriptors per chained pkt; `nb_tx_desc`·`trs` in copy mode) drains on time. Longer gives a wire gap, VRX underflow at RX, then a burst. | Same |

| Format | `trs` | `tr_offset` | `warm_pkts` | Window | Default ring body (1024 pkts) | Ring-capped window: 512 / 2048 |
|---|---|---|---|---|---|---|
| 1080p29.97 | 7.78 µs | 1.27 ms | 128 | 1.0 ms | 8.0 ms | same (cap not binding) |
| 1080p59.94 | 3.89 µs | 0.64 ms | 128 | 0.50 ms | 4.0 ms | same |
| 1080p119.88 | 1.95 µs | 0.32 ms | 128 | 0.25 ms | 2.0 ms | same |
| 2160p29.97 | 1.95 µs | 1.27 ms | 128 | 0.25 ms | 2.0 ms | 251 → 0.49 ms / 524 → 1.0 ms |
| 2160p59.94 | 0.97 µs | 0.64 ms | 128 | 0.12 ms | 1.0 ms | 251 → 0.24 ms / 524 → 0.51 ms |
| 2160p119.88 | 0.49 µs | 0.32 ms | 128 | 62 µs | 0.50 ms | 251 → 0.12 ms / 524 → 0.26 ms |

- **Longer pad trains.** Measured 2160p59.94, E830 VF TX, isolated, rx_timing parser, `pad_ns` 965 ns:

  | `warm_pkts` | `nb_tx_desc` | Latency avg | Latency min |
  |---|---|---|---|
  | 128 | 512 | 3824 ns | 3032 ns |
  | 128 | 2048 | 3848 ns | 3288 ns |
  | 256 | 2048 | 3817 ns | 3288 ns |
  | 512 | 2048 | 3700 ns | 2776 ns |

  All runs were compliant narrow, with 0 VRX failures. A 4× longer train moved packet 0 by less than one pad, so shaper drift over the train is not what limits `warm_pkts`.
- **Concurrent sessions.** Each planned session's packet 0 is set by its own queue's shaper, as long as the scheduler loop reaches its pre-arm inside the window. Every other tasklet on that scheduler adds its pass time. A pre-arm pass costs the anchor and ⌈(n − anchor)/32⌉ more `tx_burst` calls: one more than ⌈n/32⌉ where the plan had no short burst (720p: 3 calls for 2).
- **Non-isolated cores.** The tolerances above are the whole margin. A preemption, softirq or SMT sibling on a shared core can exceed them, so this is best effort (`doc/performance/isolation.md`). A larger `nb_tx_desc` raises only the frame-body row, unless the cap is ring-derived.
- **No plan, so the #1622 behavior.** `tv_rl_plan_init()` warns once a port at session create. This happens with:
  - a user `ops.pad_interval` or the static pad table;
  - a DPDK ice PF without the `rl_burst_size` devarg, or with one that cannot refill in the idle gap before the window;
  - drivers other than iavf and ice;
  - no programmed rate on the queue: a shared TX queue, AF_XDP, the kernel socket path;
  - a window that fails the half-ring check, for example with a small `nb_tx_desc`;
  - a window of at most `trim_pads` − 1 pads: every format of height ≤ 576;
  - aim + T past `ST_TX_VIDEO_RL_GRID_LATE_MAX_NS`: SD, 720p25 and 8-bit 1080p25.
- **Linear.** `ST21_PACING_LINEAR` is declared in `st20_api.h`, but nothing in `lib/src` reads it on TX, so every TX schedule is gapped.
  - Linear has no idle gap, so there is no window for warm-up or pre-arm, and RL alone has no launch time to re-anchor each frame.
  - It would need closed-loop rate correction on RL, or TSN launch time (§4.3.3 in `doc/design.md`, E830 PF), which stamps every packet.

### PTP: The Time Reference
- MTL implements PTP slave in software (`mt_ptp.c`)
- NIC hardware timestamps PTP packets
- Every RTP packet carries PTP-derived timestamp
- Without PTP: local TSC-based pacing works but clocks drift

### Epoch Timing
Frame transmission aligned to PTP epoch boundaries. For 59.94fps: frame period ≈ 16.683ms.
- Epoch math is exact integer, in ST20/ST22, ST30 and ST40 TX: `st_epoch_to_tai()`,
  `st_tai_to_epoch()` and `st_tai_to_nearest_epoch()` (`st_fmt.c`, 128-bit) take the period as
  `den/mul` s: `fps_tm.den/fps_tm.mul`, or for ST30 `sample_num` samples at the sampling rate.
  - Epoch k starts at `floor(k·1e9·den/mul)` ns, so its TAI maps back to k, and the steps alternate
    between the floor and ceil of the period without drift.
  - Floor, not ceil: odd 59.94 epochs fall on a half tick, which the 90 kHz snap rounds down; a
    ceil-ed ns would round them up and break the 1501/1502 RTP alternation.
  - A `double` period is off by up to ~2e-9 ns, times ~1e11 epochs at today's TAI: the ST20 epoch
    was +67 ns off at 59.94 and +107 ns at 23.98, growing with the date; an ST30 80 µs packet
    −105 ns, and its TAI read back as the packet before it.
  - `pacing->frame_time` stays for the floating uses (`trs`, `tr_offset`, windows); vsync
    (`st_vsync_calculate()`) still divides by it.
- Late frame (next free epoch already past) → snap to the current epoch, `stat_epoch_drop` += skipped epochs, `notify_frame_late` fires (`tv_frame_count_since_epoch()`)
- Fix is in the application, not MTL
- Interlaced TX: `frame_time` is one FIELD period, so the ST 2110-21 frame grid is every
  SECOND epoch slot (even = first field). Corrected at the `tv_pacing_sync()` call site;
  `tv_frame_count_since_epoch()` stays parity-blind. Exclusions: EXACT_USER_PACING with a
  usable timestamp, and ST22 at RTP level (`tv_is_st22(s) &&
  !tv_is_st22_frame(s)`). Do **not** add 6.3.3's `T_LINE/2` — it reaches the RTP timestamp and
  breaks ST 2110-10 7.6.1.
- USER_PACING range: `tv_pacing_sync()` refuses a non-EXACT start more than 1 s ahead (after
  parity bump and snap, the only place the real start is known), as the transmitters do not
  wait over 1 s; `tv_frame_count_since_epoch()` judges only a past epoch without EXACT.
  After an EXACT frame, `pacing->exact_start_tai` steps the next default-paced epoch so it
  starts at least one frame time later. `pacing->user_start_tai`, the start of the last
  user-paced frame, blocks the out-of-onward-range resync while it is ahead by at most 1 s:
  the packet ring is FIFO, so a resynced frame would leave after it, unpaced, RTP timestamp
  ~1 s back. A PTP step back that leaves it more than 1 s ahead lets the resync fire again;
  a smaller one keeps the frames behind it.
- RTP-level USER_PACING: the TAI of `st20_tx_put_mbuf_tai()` / `st22_tx_put_mbuf_tai()`
  rides on the app mbuf in the `mtl_tx_video_user_tai` dynfield (`tv_init_packet_ring()`
  registers it), not on the session —
  `packet_ring` holds frames ahead of the tasklet. `tv_rtp_required_tai()` reads it at the
  new-frame branch of `tv_build_rtp()` / `tv_build_rtp_chain()`. Not the mbuf priv area: the
  chain pool has none and the tasklet overwrites the hdr pool's.
- The 20/525, 26/625, 22/1125 TROFFSET numerators are legacy ST 2110-21:2017 fixed values; the
  2022 Table 1 TRO_DEFAULT equation is defective for the 525/625 rows (dangling `+` in the
  published PDF). Do not "re-derive" them.

### MEDIA_CLK User-Timestamp Anchoring (`st10_media_clk_to_tai`)
`ST10_TIMESTAMP_FMT_MEDIA_CLK` carries only a raw 32-bit tick count — not a full TAI
instant — so a USER_TIMESTAMP flag path must unwrap it before use:
- `uint64_t st10_media_clk_to_tai(uint64_t anchor_tai_ns, uint32_t media_ts, uint32_t sampling_rate)`
  in `include/st_api.h`, implemented in `lib/src/st2110/st_fmt.c`. Public API — apps that
  track their own RTP timestamps can estimate the real TAI instant directly, alongside
  `st10_get_tai()`/`st10_get_media_clk()`.
- Anchors on the caller's current pacing instant (video: `pacing->ptp_time_cursor`) —
  picks the 32-bit tick cycle nearest the anchor, then converts to ns in one
  `st_muldiv_u64_round_closest()` step. Rounding the anchor and the tick delta as two
  independent steps can push the result across a tick boundary at a rounding tie —
  this compounding-rounding bug is what dc8df092 fixed for st20.
- Disambiguation window: the app's MEDIA_CLK timestamp must represent a time within
  about half a 32-bit tick cycle of the session's actual current time — ~6.6 hours at
  90kHz (video/ancillary), ~12.4 hours at 48kHz (audio) — or the unwrap resolves to the
  wrong cycle.
- Shared by st20 (video), st30 (audio), and st40 (ancillary) TX, each anchoring on their
  own pacing cursor rather than reimplementing the tick-unwrap math.

### VRX (Virtual Receiver Buffer) Conformance
RX diagnostic stats:
- `vrx_min` / `vrx_max` — buffer excursion bounds
- High vrx_max → sender too bursty
- Negative vrx_min → packets arriving late

### Performance Numbers (Intuition)
- 1080p60 uncompressed ≈ 5 Gbps
- 4K60 uncompressed ≈ 12 Gbps
- One E810 100G port ≈ 8× 4K60 or 20× 1080p60 (theoretical)
- RL: 128 shapers per port
- TSC resolution ≈ 1ns, scheduler poll adds 10-100µs jitter

### RX Video Frame Copy Is Cache-Bound, Not CPU-Bound

At high session density the RX video scheduler core still has idle cycles while the
NIC starts dropping — what runs out first is cache residency of the freshly DMA'd
mbufs, not CPU time. Hence `rv_handle_burst()` software-prefetches the next packet's
header line (and, only for the handlers that CPU-copy out of the same mbuf, the line
behind it). The hardware L2 streamer cannot do this job: each packet sits in an
independently recycled mbuf element, so successive packet-data addresses within one
burst carry no stride for the prefetcher to lock onto.

Corollaries when tuning: enlarging `nb_rx_desc` past what fits in LLC makes density
*worse*, not better — more in-flight mbufs than the last-level cache holds means the
payload is cold by the time the copy reads it (on a 2-socket Xeon 8480+, 4096 RX
descriptors × 22 1080p59.94 sessions was catastrophically worse than 1024). For the
same reason, deliberately deferring polls to amortize per-pass overhead backfires: a
deeper per-session backlog is a colder backlog. Benchmark on a quiet host — co-tenant
memory traffic moves this ceiling by a whole session, so compare variants interleaved
back-to-back, never across time.

So an ice/iavf port without a user `nb_rx_desc` sizes its RX ring to the L3
(`dev_rx_desc_default()` in `dev_config_port()`, logged at info with its inputs):
`nb_rx_desc = clamp(pow2_floor(L3 × 3/4 / (RX queues × mbuf)), 1024, 2048)`
(`dev_rx_desc_by_l3()`, `MtDevRxDescL3Test`), so 1024 too when even less than 1024 fits. The
floor is `MT_DEV_RX_DESC_MIN` (1024): 36 × 2160p59.94 lost packets on 512 (below), and the
rule counts provisioned queues, not active ones. An app that wants 512, the best ring
measured for dense 1080p below, sets `nb_rx_desc`.

Every other port keeps `MT_DEV_RX_DESC` 2048 (`MtDevRxDescDefaultL3Test`):
- Other drivers, none of them measured: igc, igb, ixgbe, i40e, mlx5, ena, DPDK AF_XDP and
  AF_PACKET, kernel socket and native AF_XDP.
- A VM (`rte_hypervisor_get()` is not `RTE_HYPERVISOR_NONE`): the L3 a hypervisor reports is
  made up unless it passes the host's cache topology through, which MTL cannot tell. DPDK
  reports `RTE_HYPERVISOR_UNKNOWN` on every CPU but x86, so a host of another arch keeps 2048 too.
- `MTL_FLAG_TASKLET_THREAD`: a scheduler on a shared cpu can stall longer than the ~4 ms a
  1024 ring holds at 235 kpps.
- `MTL_FLAG_SHARED_RX_QUEUE` or a shared RSS mode: one queue carries many sessions, at a
  packet rate the measurements below do not cover. A DPDK AF_PACKET port sets the flag for
  every port before any is configured (`dev_force_shared_rxq()`).
- An unknown L3: `mt_l3_size()` reads the unified level-3 `cache/indexK` in sysfs of the
  first cpu of the port's NUMA node. It returns 0 on Windows, without sysfs, or when that L3's
  `shared_cpu_list` does not hold all of the node's `cpulist`: an AMD CCD's L3 covers part of a
  node. An Intel SNC node's L3 spans the whole socket, so the node counts its cpus' share of it
  (`mt_l3_node_share()`): 168 MiB of a Xeon 6 6767P's 336 MiB on SNC2. SNC3 and SNC4 shares are
  not measured.

The inputs:
- Budget: `MT_DEV_RX_L3_PERCENT` (75) of the L3, a margin: the measured cases below only bound
  it from below, as 36 × 2160p needs 65 % to keep 2048, and they get the same ring at 100 %.
- RX queues: `dev_socket_rx_queues()`, those of every port on that socket, the rings that
  share its L3, as `mt_dev_if_init()` will set them: `rx_queues_cnt[]`, or
  `rx_sessions_cnt_max`, plus on an `MTL_PMD_DPDK_USER` port the CNI, PTP and TAP queues
  (`dev_sys_rx_queues()`), capped at each port's `max_rx_queues`; 1 on an AF_PACKET port.
  `mt_dev_if_init()` reads every port's `dev_info` (`dev_probe_port_info()`) before it
  configures any, so each port counts the others capped. Only this process's ports:
  separate MTL instances do not see each other.
  Each audio or ancillary RX session counts as a queue (`st_rx_sessions_queue_cnt()`, as
  `mtl_api.h` recommends for `rx_queues_cnt` and RxTxApp uses).
  With mixed PMDs on one socket the count is approximate: an AF_XDP port counts its
  `rx_queues_cnt[]`, not the `max(tx, rx)` of `mt_dev_if_init()`, and a kernel socket port
  counts its queues though it has no DPDK ring.
  `nb_rx_q` is no option, as `mt_dev_if_init()` sets it port by port; the iavf queue pairs
  it adds stay idle.
- mbuf: what a session RX pool object takes (`MtDevRxElemSizeTest`):
  `rte_mempool_calc_obj_size()` of `rte_mbuf` + priv + headroom + data room
  (`ST_PKT_MAX_ETHER_BYTES` aligned to 1536, 2048 with a mono pool, or `rx_pool_data_size`),
  so with the object header and stride padding: 1984 bytes. The `mt_mempool_create_by_ops()`
  log size counts data room and priv only (1696).
- Spare mbufs: a queue pool holds `nb_rx_desc + 1024` rounded to `2^q - 1`, so at 1024 a queue
  keeps 3071 mbufs beyond its ring, against 2047 at 2048 and 1535 at a user 512.
- The iavf HW timestamp ±32 workaround still applies after it (§7).

At 375 Gb/s RX on a Xeon 6 6767P (336 MiB L3), 4 × 100G VFs, with the best ring of each and
the rule at 1984 bytes. NT converters are pixel-format converters that write their output
with non-temporal stores.
- 144 × 1080p59.94, 41 queues a port (164): 2048 collapses on 14 MTL RX cores (quota 11: NT
  converters 30–33 fps, stock 20 fps, per-packet 30 fps). With NT, MTL's RX L3 miss ratio is
  35% (57% at 4096, 8% at 1024, 1% at 512); with per-packet it stays at 42–59 %. 512 is clean
  with stock and NT converters on 12–14 cores and with per-packet conversion on 14 (on 12,
  quota 13, it lost 36,322 / 281 pkts). 1024 on 14 is clean with stock (`yuv422p10le` and
  `v210`) and per-packet, and marginal with NT: 2,406 pkts lost in 1 of 3 runs. 256 lost
  13,952 in 1 of 2. A buffer posted to a 2048 ring is filled ~8.7 ms later at 235 kpps a
  queue, after its mbuf header has left the cache. Rule: 1024, the floor (fit 812).
- 36 × 2160p59.94, 9 a port, 14 queues a port (56), ~940 kpps a queue: 512 lost 17,997 / 0
  (NT) and 4,401 / 1,671 (wire format) pkts, as 512 descriptors last only 0.54 ms there;
  1024 (NT, 2 runs) and 2048 are clean. Few queues leave each ring a large L3 share.
  Rule: 2048.

On a Xeon 8480+ (105 MiB L3), 72 × 1080p59.94 on 2 ports, 9 a core on 8 MTL RX cores, NT
converters, 41 queues a port (82): RX received every packet at every depth, but the generator
in the same process fell short as the RX buffers filled the L3. At 2048 51.9 fps (162 Gb/s,
generator L3 miss 68 %), at 1024 54.7–54.9 fps (171 Gb/s, 66–67 %), at 512 58.8–59.2 fps
(182 Gb/s, 43–44 %). Rule: 1024, the floor (fit 507).

1024 at 2160p rates, measured on the 336 MiB host only: 36 × 2160p59.94 (NT) lost nothing in
2 runs, and 9 × 2160p59.94 ST 2022-7 on 2 ports of 14 queues nothing in 1 run, as at 2048.
Not measured on a smaller L3, where 2160p gets 1024 sooner: every port gets it once its socket
counts over 65 queues on 336 MiB, but over 20 on 105 MiB. E.g. a dual-port 2022-7 2160p
receiver, 2 × 14 queues on a 105 MiB L3 (1486, so 1024), or a 2022-7 receiver of 4 × 2160p59.94
with 7 audio sessions each, 34 queues a port (612 on 105 MiB, so 1024).

`rv_attach()` warns once a DPDK port when the port's ring holds less than
`ST_RX_VIDEO_RING_MIN_NS` (0.75 ms) of the session's packets
(`st20_frame_size / ST_VIDEO_BPM_SIZE` a frame), and names `nb_rx_desc`; not for ST22,
`ST20_RX_FLAG_AUTO_DETECT`, or a kernel socket or native AF_XDP port, whose ring a user
`nb_rx_desc` does not set (`St20RxRingTimeTest`). 0.75 ms sits between the 512 that lost
packets at 2160p59.94 (about 0.5 ms) and the 1024 that was clean (about 1 ms): at 1024,
2160p119.88 (0.52 ms) and 4320p59.94 (0.26 ms) warn, 2160p59.94 and 1080p59.94 (4.2 ms) do not.

### Performance Debugging Mental Model

1. **NIC bottleneck?** Check `stat_tx_burst` vs `stat_tx_bytes`
2. **Scheduler overloaded?** 100% CPU, never sleeping → too many sessions
3. **Pacing broken?** RX: VRX stats. TX: `stat_epoch_drop`, `stat_epoch_onward`; audio/anc/fmd also `stat_epoch_mismatch`
4. **NUMA problem?** Socket mismatch → 2× DMA latency
5. **Ring underflow?** Transmitter sends fewer packets than expected → increase ring or reduce builder load
6. **RX losing packets?** NIC `imissed` counter → increase `nb_rx_desc`, mempool, or drain faster (continuous burst: if `rte_eth_rx_burst` returns ≥ `rx_burst_size/2`, loop immediately via `MTL_TASKLET_HAS_PENDING`)
7. **RX memcpy bottleneck?** 4K60 = 1.2GB/s memcpy per stream. Use DMA engine for payloads ≥1024 bytes
8. **TX scheduler L2 misses in mempool cache get?** Pool headers aliasing on the same cache sets: the logged pool addresses (`succ at %p`) should spread over bits 6-11 (§3 pool header coloring)

### USDT Tracepoints
Probes in `lib/src/mt_usdt_provider.d`, compiled when `MTL_HAS_USDT`. Attach with bpftrace/SystemTap.

| Provider | Key Probes | Traces |
|----------|-----------|--------|
| `sys` | `log_msg`, `tasklet_time_measure` | Logging, tasklet timing |
| `ptp` | `ptp_msg`, `ptp_result` | PTP timestamps, sync delta |
| `st20`/`st22`/`st30` | `tx_frame_next/done`, `rx_frame_available/put` | Session frame lifecycle |
| `st20p`/`st22p`/`st30p`/`st40p` | `tx_frame_get/put/drop`, `rx_frame_get/put` | Pipeline frame transitions |

Several probes are **attach-to-enable**: zero cost until tracing tool attaches.


---

## §6 Session Lifecycle & Data Flow

### Session Creation Order (TX Video)
1. Validate ops (`*_ops_check`) — reject invalid configs before allocating
2. Acquire scheduler quota — find/create scheduler with capacity
3. Attach to manager — claim slot (protected by mutex)
4. Allocate resources — frames, mempools, rings (NUMA-pinned)
5. Acquire NIC TX queue
6. Initialize pacing (RL or TSC)
7. Register tasklets (builder + transmitter)

Cheap checks first, then scarce resources (scheduler, queue), then expensive (memory).
The attach itself is `tv_attach()` (`st_tx_video_session.c`),
a list of named steps: `tv_init_format()`, `tv_transmitter_state_init()`, `tv_init_pkt()`, `tv_init_vrx()`, `tv_init_builder()`, `tv_init_ports()`, `tv_init_chain()`, `tv_init_pacing_ways()`, `tv_init_sw()`, `tv_select_build_burst()`, `tv_init_hw()`, `tv_init_hdr()`, `tv_init_rtcp()`, `tv_init_pacing()`, `tv_select_pacing_bursts()`, `tv_init_visit()`, `tv_init_stats()`, `tv_reset_pacing_epoch()`.
A step never cleans up after itself: on a failure `tv_attach()` jumps to its one `fail:`, which calls `tv_uinit()`; `rv_attach()` does the same with `rv_uinit()`.

### Session Creation Order (RX Video)
Actual sequence in `rv_attach()`:
1. `rv_init_hw()` — acquire RX queue + install flow rule + drain queue
2. `rv_init_sw()` — internally calls `rv_init_frames()` (`rv_frames_alloc()`, then `rv_slots_init()`), allocates bitmap, creates rings
3. `rv_init_mcast()` — register multicast MAC + IGMP join (2 duplicate reports)
4. `rv_init_rtcp()` — conditional, if RTCP enabled
5. `rv_select_handle_burst()` — select the burst variant from type, detect status and features

Tasklet is per-manager (not per-session), registered in `st_rx_video_sessions_sch_init`.

Alternative path: `rv_detector_init()` instead of `rv_init_sw()` when auto-detect mode enabled.

### Session Hot Path Shape
The TX builder (`st_tx_video_build.c`), RX (`st_rx_video_handle.c`) and the video
transmitter (`st_video_transmitter.c`) have one shape: a manager tasklet visits each session,
the visit calls the session's burst variant through a pointer chosen at attach, and the
variant is a one-line level over one run function that reads as the whole
flow. The jobs that differ by format or way sit in a const ops table the level passes in, so
every job call is direct after compilation. Read the vocabulary and the level table once; the
rest of this section is detail. Audio and ancillary do not have this shape yet
(last subsection).

#### Files

The TX and RX code is split by how often it runs. The data-path file holds the run function, its tables, the jobs, the frame begin and end, so every job inlines.

| File | Holds | Runs |
|---|---|---|
| `st_tx_video_build.c` | tasklet, visit, run function, ops tables, jobs, frame begin and end, packet builders, the `tv_frames_*` / `tv_pacing_*` / `tv_bulk_*` steps the jobs use | every visit, frame and packet |
| `st_tx_video_session.c` | attach and detach steps, frames and mempools, queues, headers, rtcp, link and queue recovery (`tv_queue_fatal_error()`) | at create and destroy, on a link or queue event |
| `st_tx_video_pacing.c` | pacing init, training, RL plan, trim pads, way selection (`tv_select_pacing_bursts()`) | at create, on recovery |
| `st_tx_video_stats.c` | stat collect, log and the stat dump | every stat period |
| `st_tx_video_api.c` | managers (`tv_mgr_*`), ops checks, shared `tv_api_*` bodies, the public `st20_tx_*` / `st22_tx_*` | on an API call |
| `st_tx_video_priv.h` | what crosses these files: inline helpers and the declarations | build time |
| `st_rx_video_handle.c` | tasklet, visit, burst, run function, ops tables, jobs, slots on the data path (`rv_slots_*`, `rv_slot_*`), frame pool get, frame deliver, DMA, pkt lcore | every visit, burst and packet |
| `st_rx_video_session.c` | attach, init and uinit steps (also `rv_slots_init()`, `rv_slots_uinit()`, `rv_slot_clear()`), detection, pcap, source update, frame pool alloc and free (`rv_frames_*`) | at create and destroy, on an update |
| `st_rx_video_stats.c` | stat log and the stat dump | every stat period |
| `st_rx_video_api.c` | managers (`rv_mgr_*`), ops checks, the public `st20_rx_*` / `st22_rx_*` | on an API call |
| `st_rx_video_priv.h` | what crosses these files | build time |
| `st_video_transmitter.c` | the whole transmitter in one file, bottom-up: the hot path, then the pacing burst selector and the setup | every visit and bulk; setup at create |

Every file is ordered bottom-up: callees above, entry points last. A function is `static`
unless another file of its object calls it; then it is declared `MT_PRIVATE` (hidden, not
exported from `libmtl.so`, so its calls stay direct) in the object's `*_priv.h`.

#### Vocabulary

| Word | Means | Not |
|---|---|---|
| manager tasklet | the one tasklet of a sessions manager, looping over the video sessions of its scheduler | a session's function |
| session visit | one session's turn in that loop (`tv_session_visit()`, `rv_session_visit()`, `video_trs_session_visit()`) | |
| burst | one call of the session's variant: a bulk (TX builder), one `mt_rxq_burst()` result (RX), one port's pacing (transmitter) | a NIC call |
| variant | the burst function chosen at attach, kept in a pointer, called once a burst; it calls a level | a per-packet pointer |
| xmit | a NIC TX call (`mt_txq_burst()` underneath): `video_trs_xmit()`, `video_trs_rl_xmit()`, `video_trs_tsn_xmit()`, `video_trs_xmit_pads()`, `video_trs_rl_xmit_tail()`, the inflight xmits | a burst |
| frame begin / end | the once-a-frame steps outside the packet loop | |
| packet unit | the per-packet work: the TX `packetize` job, an RX handler (`rv_handle_pkt()` or a detect handler); the transmitter works per bulk | |
| run function | the one function per hot-path object that reads as its whole flow: `tv_session_run()`, `rv_handle_pkt()`, `video_trs_pace()` (`__rte_always_inline`), `video_trs_rl_pace()` (`static`) | a variant |
| ops table | a const struct of the jobs that differ by format or way: `struct tv_format_ops`, `struct rv_kind_ops`, `struct video_trs_way_ops`; a NULL member is a job the kind does not have | a per-packet pointer |
| level | the one-line `__rte_always_inline` function that passes a table to its run function: `tv_st20_run()`, `rv_st20_pkt()`, `video_trs_tsc_pace()` | a Levels table row |
| job | a one-purpose function a run function calls through the table, or a helper it calls directly; mostly `__rte_always_inline` (Conventions) | |
| hook point | a named place where an optional feature acts (Hook points below) | |
| `st20`, `st22`, `rtp` | the format | "frame", which is only the level |

`video_trs_xmit_fail()` / `_succ()` are the xmits' bookkeeping. Older stats and codes keep the
word burst for an xmit: `last_burst_succ_time_tsc`, `stat_pkts_burst`, `stat_pkts_burst_dummy`,
the `STI_*TRS_BURST_*` codes.

Verbs: the TX builder builds (`tv_build_*`), RX handles (`rv_handle_*`), the transmitter
paces (`pacing_burst`) and xmits (`video_trs_*xmit*`). "Lead" is the builder's measured lead
over its packets (`tv_pacing_lead_visit()`); packets sent ahead of packet 0 are not called lead.

#### Levels

| Level | TX builder | RX | Transmitter |
|---|---|---|---|
| Manager tasklet | `tvs_tasklet_handler()` | `rvs_tasklet_handler()`, which times each visit | `video_trs_tasklet_handler()`: a release scan before each visit and after the last (`video_trs_rl_release_due()`), then the catch-up |
| Session visit | `tv_session_visit()`: `tv_visit_link()`, `tv_visit_features()`, the code reset, `s->build_burst()` | `rv_session_visit()`: `rv_dma_poll()`; per port `mt_rxq_burst()`, `rv_burst_stats()`, `rv_burst()`; `rv_dma_submit()`, `rv_visit_features()` | `video_trs_session_visit()`: per port a pending recovery or `s->pacing_burst[port]()`; `video_trs_rl_visited()` |
| Variant pointer | `build_burst` | `handle_burst` | `pacing_burst[port]` |
| Selector, re-chosen when | `tv_select_build_burst()` from `tv_is_st22_frame()` and `ops.type`; at attach only | `rv_select_handle_burst()` from type, detect status and features; at attach and in `rv_detect_change_status()` | `st_video_trs_select_pacing_burst()` from `pacing_way[port]`, called per port by `tv_select_pacing_bursts()` after `tv_init_pacing()` at attach; `-EIO` for an unknown way |
| Variants | `tv_build_st20_burst`, `tv_build_st22_burst`, `tv_build_rtp_burst`: each calls its level | the seven `rv_handle_*_burst` instances of `rv_handle_burst()` (RX table below) | `video_trs_rl_burst`, `video_trs_tsc_burst` (TSC, TSC_NARROW), `video_trs_be_burst`, `video_trs_ptp_burst`, `video_trs_tsn_burst`: each calls its level |
| Run function | `tv_session_run(impl, s, fmt)` | `rv_handle_pkt(s, mbuf, s_port, slot_owner, kind)` | `video_trs_pace(impl, s, s_port, way)`; RL: `video_trs_rl_pace()` |
| Ops table | `struct tv_format_ops`: `tv_st20_ops`, `tv_st22_ops`, `tv_rtp_ops` | `struct rv_kind_ops`: `rv_st20_ops`, `rv_st22_ops`, `rv_rtp_ops`, `rv_hdr_split_ops` | `struct video_trs_way_ops`: `video_trs_{tsc,be,ptp,tsn}_ops`; RL has none |
| Inline level (passes the table) | `tv_st20_run()`, `tv_st22_run()`, `tv_rtp_run()` | `rv_st20_pkt()`, `rv_st22_pkt()`, `rv_rtp_pkt()`, `rv_hdr_split_pkt()` | `video_trs_{tsc,be,ptp,tsn}_pace()` |
| Burst entry | `tv_burst_begin()`: P ring room, each leg's inflight retried | `rv_burst(s, s_port, mbuf, nb)`: attached, `rv_pcap_burst()`, `rv_pkt_ring_burst()` for a pkt lcore session, `s->handle_burst()` | the variant's first steps: the inflight retries and target waits |
| Frame begin | `tv_frame_needed()`, then the `frame_begin` job `tv_st20_frame_begin()` / `tv_st22_frame_begin()`, which takes the frame (`tv_frames_take()`) | the `find_slot` job `rv_pkt_find_slot()`: `rv_slots_find()` per packet, `rv_slots_open()` once a frame | none; BE holds only a bulk that `video_trs_starts_frame()`, RL packet 0 in `video_trs_rl_pkt0_wait()` |
| Frame end | after the last packet, the `frame_end` job: `tv_st20_frame_end()` / `tv_st22_frame_end()` around `tv_frame_end()` | in `rv_handle_pkt()`, when the `account` job returns true: the `frame_end` job `rv_st20_frame_end()` / `rv_st22_frame_end()` | none; `tv_frame_tx_start()` runs in the xmit that sends packet 0 |
| Packet unit | the `packetize` job: `tv_st20_build_pkts()`, `tv_st22_packetize()`, `tv_rtp_build_pkts()`; the builders `tv_build_{st20,st22,rtp}` | `rv_handle_pkt()`; `rv_handle_{st20,st22,rtp,hdr_split}_pkt` wrap the levels; `rv_handle_detect_pkt` and `_err` are their own | per bulk: `video_trs_ring_empty()`, `_valid_bulk()`, `_hold()`, `_send()`; RL: `video_trs_rl_pace()` |
| Packet jobs | shared `st_tx_*` (`lib/src/st2110/st_tx_pkt.h`), local `tv_copy_*_hdr`, `tv_build_*_hdr` | shared `rv_pkt_*`; local `rv_<kind>_pkt_<job>`, `rv_detect_pkt_*` | the xmits: `video_trs_xmit`, `video_trs_tsn_xmit`, `video_trs_rl_xmit`, `video_trs_xmit_pads`, `video_trs_rl_xmit_tail` |

#### Conventions

| | TX builder | RX | Transmitter |
|---|---|---|---|
| Job return | 0 or a negated `STI_*` code (`tv_st20_build_pkts()` always 0); `frame_begin` > 0: the packets follow next visit | `RV_PKT_NEXT` (> 0) goes on, else 0 / -errno ends the packet; `rv_handle_pkt()` has one exit | the tasklet return; an xmit returns the packets the NIC took, or the dropped count while the link is down (`video_trs_link_down_drop()`) |
| bool job | true when the burst stops there: the `wait` jobs `tv_st20_bulk_wait()`, `tv_st22_frame_wait()`; question: `tv_frame_needed()` | true when the packet stops there: `rv_burst_loss_rtcp()`; result: the `account` jobs (frame full) | true when the burst stops there, the return in `*tasklet_ret`: the `*_wait()` steps, `video_trs_hold()`; question: `video_trs_starts_frame()` |
| Why a burst stopped | `tv_burst_ret(s, code)` writes `stat_build_ret_code`; `tv_burst_enqueue()` writes a refused leg's code and goes on | not recorded: each drop bumps its `stat_pkts_*`, a failed handler `port[].err_packets` | `video_trs_ret(s, s_port, code, tasklet_ret)` writes `stat_trs_ret_code[port]`; RL writes 1 when it sent and reads it back |
| Reset | 0 each visit, in `tv_session_visit()` before the burst; a burst that stops with no code (the st22 start-time wait) leaves 0 | - | RL: 0 before each pass, in `video_trs_rl_burst()` and `video_trs_rl_catch_up()`. TSC, PTP, TSN: only in `tv_transmitter_port_state_init()` (port init and `tv_transmitter_port_state_cleanup()`), so the last code stays until another is written |
| Inline | variants static; run function, level, jobs `__rte_always_inline`; frame begins noinline | variants, handlers static; `rv_handle_burst()`, `rv_handle_pkt()`, levels, jobs inline; `rv_slots_open()`, `rv_detect_frame()` noinline | variants, RL xmits, `video_trs_rl_pace()` static; `video_trs_pace()`, levels, jobs, `video_trs_xmit()` inline; `video_trs_xmit_up()`, rare RL paths noinline |
| Visit features | before the burst | after the bursts | none |

Notes to the table:

- `tv_session_visit()` times the visit itself; RX's manager tasklet times `rv_session_visit()`,
  which also runs `rv_usdt_pcap()` per port and frees each burst.
- RL reads `stat_trs_ret_code` back for control: the second pass, `video_trs_rl_refused()`,
  `video_trs_rl_short()` and the catch-up treat > 0 as sent. The summed RX handler return is
  read only by a dbg.
- Inline exceptions, kept where the compiled code was better: plain `static inline`
  `tv_user_busy()`, `tv_pacing_lead_visit()` and the stamp helpers; plain `static` `tv_frames_take()`,
  `tv_frame_end()`, the RX frame ends, `video_trs_rl_send_bulk()` and
  `video_trs_rl_target_wait()`. The `__rte_noinline` RL paths are `video_trs_rl_warm_up`,
  `_pre_arm`, `_window_open`, `_retry_pads`, `_pads_drop` and `video_trs_rl_xmit_tail`; their
  locals stay off the pass's stack, as the frame begins' stay off the TX burst's. The body of
  `video_trs_xmit()` is the one noinline copy `video_trs_xmit_up()`.

Names say what a variant or job does. A comment says only why, a non-obvious side effect (calls the
app, writes a stat, hands an mbuf to DMA, sends packets) or an invariant.

The visit-feature order is the code's order from before the renames, kept so behaviour is
identical. TX runs `tv_visit_features()` first: the retransmits the received NACKs ask for go
out (`tv_visit_rtcp()`) and the app gets its vsync event before the burst builds new packets
and asks for the next frame. RX runs `rv_visit_features()` last: the NACKs it sends cover the
losses the bursts just fed to `rtcp_rx[]`, and the vsync poll follows the frames they
delivered.

#### Hook points

| Hook point | Where | Runs | How "on" is tested today |
|---|---|---|---|
| TX visit features | `tv_visit_features()`, in `tv_session_visit()` before the burst | once a visit | `ops.flags`: `ST20_TX_FLAG_ENABLE_RTCP` (`tv_visit_rtcp()`), `ST20_TX_FLAG_ENABLE_VSYNC` (`tv_poll_vsync()`) |
| RX visit features | `rv_visit_features()`, last in `rv_session_visit()` | once a visit | `ops.flags`: `ST20_RX_FLAG_ENABLE_VSYNC` (`rv_poll_vsync()`), `ST20_RX_FLAG_ENABLE_RTCP` (`rv_send_nack()`) |
| TX frame begin | the checks in `tv_st20_frame_begin()` / `tv_st22_frame_begin()`, each returning its negated `STI_*` code | once a frame | any test: `meta.user_meta`, `ops->interlaced`, `MT_USDT_*_DUMP_ENABLED()` |

The rule by frequency: once a visit or a frame any test is fine; once a burst or a packet only
a pointer set at attach (NULL when off: RX `rtcp_rx[]`, `dma_dev`, transmitter `rtcp_tx[]`),
the variant, a constant option of the variant (`enum rv_burst_opt`, `warm_payload`), or a NULL member of an ops table.
Older tests that break it: `ops.flags & ST20_RX_FLAG_SIMULATE_PKT_LOSS` per packet in
`rv_burst_loss_rtcp()`, `enable_timing_parser` per packet in `rv_st20_pkt_time()`, `ops.type`
per burst in `tv_st20_bulk_wait()`.

Packets that must go ahead of packet 0 (guidance; no such code exists): on RL inside the tail's
one xmit, between the pads and the packets (`video_trs_rl_xmit_tail()` fills `tx_pkts` with the
pads, then the inflight packets), so the shaper times them as it times the pads; on TSC, PTP
and TSN before the `video_trs_xmit()` / `video_trs_tsn_xmit()` that carries packet 0, a refusal
counting as an xmit fail (`video_trs_xmit_fail()`) with packet 0 kept back. For an RL packet 0
that goes without a tail no place is chosen yet.

Planned, not in the code: per hook point an array of the enabled features' functions, built at
attach from each feature's ops struct, so a hook with no feature costs one count test.

#### How to add something

- **A format or way.** A new const table plus a one-line level that passes it to the run
  function, a variant that calls the level, and a case in the selector (`tv_select_build_burst()`,
  `rv_select_handle_burst()`, `st_video_trs_select_pacing_burst()`). An input of the choice
  written after attach calls the selector again (`rv_detect_change_status()` does), or may only
  switch a feature off (DMA migrate can only drop DMA; `rv_update_src` changes none of them); no
  TX or transmitter input changes after attach today. An RX variant is an instance of
  `rv_handle_burst()` with its handler and options as constants; a new handler kind gets a
  variant, never a per-packet pointer.
- **An optional job.** A NULL-able member of the table, tested in the run function
  (`if (fmt->wait && ...)`); where the table is constant the test folds away. Only a job that
  every kind needs is called without the test. A job that differs by format is a new member,
  not a branch on `ops.type` in the run function.
- **A per-frame check.** TX: a step in `tv_st20_frame_begin()` / `tv_st22_frame_begin()` (the
  shared steps are in TX builder detail) that returns its negated `STI_*` code. Transmitter: at packet 0, in `video_trs_pace()` (`video_trs_starts_frame()`) and `video_trs_rl_pkt0_wait()`. RX: where a
  slot opens (`rv_slots_open()`, which tests `dma_dev` there) or in the frame end.
- **A per-packet job.** TX: an `st_tx_*` step when it does not depend on the format (it takes
  a header template that starts with `mt_udp_hdr`, a checksum offload flag or an iova, not a
  session), else a local one called by a `packetize` job. RX: a member of `struct rv_kind_ops`
  that returns `RV_PKT_NEXT` or 0 / -errno and keeps what it finds in `struct rv_pkt`; a shared
  `rv_pkt_*` one when more than one kind needs it. A test in the RX loop (as RTCP) is an
  `rv_burst_opt` option set in every instance but the plain st20 one, and a term in the plain
  predicate of `rv_select_handle_burst()`; the `kFeatures` list of
  `tests/unit/session/st20/rx_burst_select_test.cpp` fails until the term is there. A test
  inside a job needs no term unless its sessions should keep `rv_handle_st20_burst`.
  Transmitter: a job around the xmit of a bulk; it has no per-packet loop.
- **A visit feature.** A call in `tv_visit_features()` or `rv_visit_features()`.
- **Which file.** By how often it runs (Files). What the run function, a job, a frame begin or end or a packet builder calls goes in the data-path file (`st_tx_video_build.c`, `st_rx_video_handle.c`), above its caller, so it inlines.
  Attach, detach, recovery and update steps go in the session file; TX pacing init and training in `st_tx_video_pacing.c`; a stat in the stats file; an API body or ops check in the API file. Make it `static`; declare it `MT_PRIVATE` in the object's `*_priv.h` only when another file of the object calls it.
  A new attach step is a named `tv_init_*` / `rv_init_*` function called from `tv_attach()` / `rv_attach()`.

Whatever the level, a feature that acts in the data path keeps its state behind a pointer set
at attach (NULL when off) and the data path tests that pointer where the feature acts.

#### GCC rules for the ops tables

- Each table reaches its run function through the one-line `__rte_always_inline` level. Without
  it GCC folds the table after its early inlining of small functions, so the jobs inline late
  and the run function keeps calls and weaker branch prediction. Never call a run function
  with a table from a variant directly.
- RX jobs byte-swap with `__builtin_bswap16()` / `__builtin_bswap32()`, never `ntohs()` /
  `ntohl()`: the latter is still a call when GCC predicts the branches of an inlined job (see
  the comment on `struct rv_kind_ops`).
- Where an inlined early `return` loses GCC's early-return prediction, the run function exits
  through one `out:` label instead (`rv_handle_pkt()`); TX and the transmitter compile neutral
  with plain returns.

#### TX builder detail

`tv_session_run(impl, s, fmt)`, in order (each step may end the visit):

1. `tv_burst_begin()`: P ring room, each leg's inflight retried.
2. If `tv_frame_needed()` and the table has `frame_begin`: the job; it returns a negated `STI_*`
   code, or > 0 when the frame's packets follow from the next visit.
3. `wait`, if any: true ends the visit with the code the job recorded.
4. `alloc`, then `packetize`, each returning a negated `STI_*` code.
5. `tv_burst_enqueue()`; then, past the last packet, `frame_end`, if any.

| Table | `frame_begin` | `wait` | `alloc` | `packetize` | `frame_end` |
|---|---|---|---|---|---|
| `tv_st20_ops` | `tv_st20_frame_begin()` | `tv_st20_bulk_wait()`: slice lines through `tv_st20_slice_wait()`, the lead of a bulk inside a frame through `tv_pacing_lead_visit()` | `tv_bulk_alloc()` | `tv_st20_build_pkts()` | `tv_st20_frame_end()` |
| `tv_st22_ops` | `tv_st22_frame_begin()` | `tv_st22_frame_wait()`: start time, ends the visit with code 0 | `tv_st22_alloc_bulk()`: none past the codestream | `tv_st22_packetize()`: `tv_st22_pad_pkts()` past the codestream, else `tv_st22_build_pkts()` | `tv_st22_frame_end()` |
| `tv_rtp_ops` | none | none | `tv_rtp_alloc_bulk()`: `tv_rtp_pkts_bulk()`, `tv_rtp_take()` (the app's packets, `notify_rtp_done`) | `tv_rtp_build_pkts()` | none |

`struct tv_burst_codes` (the table's `codes`) holds the codes that differ per format. `struct tv_bulk`
is the bulk of one visit (both legs' mbufs, `n`, `send_r`); a job takes it and never reads `s->bulk`. A
frame begin gets the app's frame, checks it, takes it, syncs pacing and stamps the frame meta.
The st20 and st22 frame begins share one step list, each step a `tv_st20_*` or `tv_st22_*`
function where the format differs: `tv_frames_out()` (a reclaim wait), `tv_st20_frame_next()` /
`tv_st22_frame_next()`, `tv_frames_check_free()`, the st20 meta (`tv_st20_frame_set_meta()`) or the
st22 size check (`tv_st22_frame_check_size()`), `tv_frames_take()`, `tv_st20_frame_sync()` /
`tv_st22_frame_sync()` (which call `tv_pacing_sync()`; st22 first `tv_pacing_set_trs()`),
`tv_st20_frame_stamp()` / `tv_st22_frame_stamp()`, and the USDT dump (`tv_frame_dump_due()`). The packet loops (`tv_st20_build_pkts()`,
`tv_st22_build_pkts()`, `tv_st22_pad_pkts()`, `tv_rtp_build_pkts()`) build, stamp and count
each leg's packets, and dummies past the frame; `tv_st20_build_pkts()` stamps every packet
when `s->stamp_all` (`tv_init_stamp_all()`: some leg not RL), else packet 0 only. The st22 pad
path builds nothing: it takes references on the pad mbuf and leaves the R leg's pads
unstamped. `tv_burst_enqueue()` records a refused leg's code but the burst goes on: the R leg
is still tried and the frame still ends.

Build order of one packet: copy the header template (st22 and rtp: the eth/ip/udp headers with
`st_tx_copy_udp_hdr()` through `tv_copy_udp_hdr()`; the st20 P leg: the whole template inside
`tv_build_st20_hdr()`; every R leg: `tv_copy_video_hdr()`), fill the media header
(`tv_build_st20_hdr`, `tv_build_st22_hdr`), place the
payload (copy, or `st_tx_attach_frame` onto a chain mbuf), finish the ip/udp lengths and
checksum (`st_tx_finish_udp_hdr`). In chain mode the R leg gets its own headers and shares the
payload (`st_tx_share_chain`); in copy mode `tv_build_st20_redundant` copies the whole packet,
for st22 and rtp too. The mbuf private fields the transmitter reads (`st_tx_mbuf_set_idx`,
`_priv`, `_tsc`, `_ptp`, `_vrx_room` and their getters) are in `lib/src/mt_main.h`. The bulk
steps `tv_bulk_flush_inflight`, `tv_bulk_enqueue`, `tv_bulk_alloc` stay video's: they hold a bulk of
mbufs per leg for the leg's `rte_ring`.

#### RX detail

`rv_handle_burst()` is the loop of every variant: `rv_burst_prefetch()` (with `warm_payload`
the payload line too), with `RV_BURST_LOSS_RTCP` `rv_burst_loss_rtcp()`, the handler,
`rv_burst_account()`; with `RV_BURST_DETECT` the loop stops once detection ends and hands the
rest of the burst to the variant just selected. `slot_owner` is true when the calling thread
owns the slots: no pkt lcore, or `rv_pkt_lcore_func`, which calls `rv_handle_st20_pkt`
directly; a pkt lcore session's tasklet handles what the ring refused with it false.

| Variant | Handler | Options, `warm_payload` | Selected for |
|---|---|---|---|
| `rv_handle_plain_st20_burst` | `rv_handle_st20_pkt` | none, true; `slot_owner` always true | an st20 frame session with none of: pkt lcore, DMA, simulated loss, RTCP, timing parser, user frame, slice |
| `rv_handle_st20_burst` | `rv_handle_st20_pkt` | `RV_BURST_LOSS_RTCP`, `!s->dma_dev` | st20 frame or slice with any of them |
| `rv_handle_st22_burst` | `rv_handle_st22_pkt` | `RV_BURST_LOSS_RTCP`, `!s->dma_dev` | st22 |
| `rv_handle_hdr_split_burst` | `rv_handle_hdr_split_pkt` | `RV_BURST_LOSS_RTCP`, false | header split; the payload is in `mbuf->next` |
| `rv_handle_rtp_burst` | `rv_handle_rtp_pkt` | `RV_BURST_LOSS_RTCP`, false | `ST20_TYPE_RTP_LEVEL`; packets go to the app on `rtps_ring` |
| `rv_handle_detect_burst` | `rv_handle_detect_pkt` | `RV_BURST_LOSS_RTCP`, `RV_BURST_DETECT`, false | while detecting |
| `rv_handle_detect_err_burst` | `rv_handle_detect_err` | `RV_BURST_LOSS_RTCP`, false | after detection failed |

`rv_handle_pkt()` is the handler of the st20, st22, rtp and hdr_split kinds. It keeps what each
job finds in a `struct rv_pkt` and runs the jobs of the kind's `struct rv_kind_ops` in this
order, ending the packet when a job returns <= 0 (a NULL job is skipped):

`parse`, `check_hdr`, `check_mbuf`, `find_slot`, `place_user_meta` (a meta packet ends there),
`check_payload`, `find_idx`, `time`, `place`, `account`; when `account` returns true,
`frame_end`.

| Table | Jobs it has (beyond `parse`, `check_hdr`, `find_slot`, `find_idx`, `place`, `account`) |
|---|---|
| `rv_st20_ops` | `check_mbuf`, `place_user_meta`, `check_payload`, `time` (`rv_tp_pkt_handle()` with the timing parser), `frame_end` = `rv_st20_frame_end()` |
| `rv_st22_ops` | `frame_end` = `rv_st22_frame_end()`; `parse` drops a packet shorter than the header; `find_idx` boxes on the first packet |
| `rv_hdr_split_ops` | `check_payload` drops a packet whose length is not the declared one (wrong_len); `check_hdr` also checks the mbuf pool is ready; `frame_end` = `rv_st20_frame_end()`; the payload is in `mbuf->next` |
| `rv_rtp_ops` | none; `find_slot` is `rv_rtp_pkt_find_slot`, `find_idx` counts the loss, `place` fills the rtp ring, `account` = `rv_rtp_pkt_notify` (calls the app) |

`rv_handle_detect_pkt` is not a table kind: main port only, `rv_pkt_check_rtp`,
`rv_detect_pkt_shape`, on a marker the noinline `rv_detect_frame`, which applies a detected
format (`rv_detect_apply`). `rv_handle_detect_err` is the handler after detection failed.
The `find_idx` jobs of st20, st22 and hdr_split mark the packet through `rv_pkt_mark_idx`.

Slots and frames: `rv_slot_*` is one slot (`rv_slot_close()`, `_reset()`, `_take_frame()`,
`_begin_frame()`, `_add_slice()`, `_charge_loss()`); `rv_slots_*` is the set (`rv_slots_find()` inline per
packet, `rv_slots_open()` noinline once a frame, `rv_slots_init()`, `_uinit()`); `rv_frames_*`
is the frame pool (`rv_frames_get()` in the handle file, the inline `rv_frames_put()` in the priv header,
`rv_frames_alloc()` and `rv_frames_free()` in `st_rx_video_session.c`). `rv_st20_frame_end()` / `rv_st22_frame_end()` and
`rv_slot_close()` both end in `rv_st20_frame_deliver()` / `rv_st22_frame_deliver()`, built from the same
shared steps; `rv_st20_notify_frame_ready()` / `rv_st22_notify_frame_ready()` call the app.

#### Transmitter detail

`st_video_transmitter.c` is one file, ordered bottom-up: the xmits, then the RL steps, the run functions, the variants, the manager tasklet, `st_video_trs_select_pacing_burst()`, and the setup last.

`video_trs_rl_burst()` resets the code and runs `video_trs_rl_pace()`, and a second pass
when the first wrote a code > 0 (it sent), so the NIC gets two bulks on the critical path.
`video_trs_rl_pace()` is the RL run function: one pass, in order (each step may end it):

1. `video_trs_rl_inflight2_xmit()` while the frame before's packets wait in inflight2, ahead of
   packet 0.
2. `video_trs_rl_drop_late_pads()`: refused pads that would now launch packet 0 late.
3. At WAIT_WARMUP, `video_trs_rl_warm_up_wait()`: a reclaim, `video_trs_rl_target_wait()` to
   the window, then `video_trs_rl_window_open()` (warm-up pads without a plan,
   `video_trs_rl_pre_arm()` with one).
4. `video_trs_rl_retry_pads()` for pads the NIC refused.
5. At WAIT_TARGET, `video_trs_rl_target_wait()`, then IDLE (`video_trs_rl_set_idle()`).
6. `video_trs_rl_inflight_xmit()`: packet 0 with the tail (`video_trs_rl_xmit_tail()`), or the
   inflight packets alone (`video_trs_rl_xmit()`).
7. The bulk from the ring: `video_trs_rl_ring_idle()` when empty; `video_trs_rl_last_bulk()`
   when it holds dummies (the packets ahead go, the dummies are freed by
   `video_trs_drop_dummy()`); packet 0 goes to `video_trs_rl_pkt0_wait()` (a hold to its
   window, or past its target a warm-up and send); else
   `video_trs_rl_send_bulk()`, with an in-frame pad when `video_trs_rl_pad_due()`.

The pre-arm, tail, hold, release scans and catch-up are in §5 "Warm-Up Padding" and
`doc/performance/rl_pacing.md`.

`video_trs_pace(impl, s, s_port, way)` is the run function of TSC, BE, PTP and TSN, in order
(each step may end the visit):

1. With a clock: `video_trs_target_wait()` for a held bulk.
2. `video_trs_inflight_xmit()` while packets wait in inflight.
3. `video_trs_ring_empty()`, then `video_trs_valid_bulk()` (dequeue, free the dummies).
4. With a clock: `video_trs_hold()`, for packet 0 only on BE; then `video_trs_send()`. Without
   one (TSN): `video_trs_launch()`, which stamps (`video_trs_tsn_stamp()`) and sends, and a
   short bulk ends the visit.

| Table | `clock` | `target_of` | `xmit` | `pkt0_only` |
|---|---|---|---|---|
| `video_trs_tsc_ops` (TSC, TSC_NARROW) | `video_trs_tsc_now` | `st_tx_mbuf_get_tsc` | `video_trs_xmit` | false |
| `video_trs_be_ops` | `video_trs_tsc_now` | `st_tx_mbuf_get_tsc` | `video_trs_xmit` | true: bulk of one |
| `video_trs_ptp_ops` | `video_trs_ptp_now` | `st_tx_mbuf_get_ptp` | `video_trs_xmit` | false |
| `video_trs_tsn_ops` | NULL | `st_tx_mbuf_get_ptp` | `video_trs_tsn_xmit` | false |

`video_trs_xmit()` is an inline link check (a down link drops through
`video_trs_link_down_drop()`) before the noinline body `video_trs_xmit_up()`.

#### Audio and ancillary today

The model does not apply to them yet:
- No variant pointer: `tx_audio_sessions_tasklet()` tests `ops.type` each visit for the build
  function and `tx_pacing_way` per port each visit for the transmit one; RX audio
  (`rx_audio_session_handle_mbuf()`, still a `void* priv` callback) tests `ops.type` each burst.
- Burst, frame and packet are one function each (`tx_audio_session_tasklet_frame()` and the
  like, 150-250 lines), not named steps.
- `stat_build_ret_code` is written inline at each stop; the transmitters keep one stop code
  per port in the manager (`mgr->stat_trs_ret_code[]`, `st_audio_transmitter.c`,
  `st_ancillary_transmitter.c`).
- Their builders do not use `st_tx_pkt.h`.

To give another media type this shape: choose its burst variant once at attach (a member as
`build_burst` / `handle_burst`) instead of per visit or per burst, write each loop once with
its per-packet tests as constant options, name its frame begin and end, and build its packets
from the `st_tx_*` copy and finish steps; keep its own per-packet stats.

### TX Destroy Order (Load-Bearing)
Dependency chain: `NIC TX descriptors → hold mbufs → hold extbuf refs → point to frame buffers`

`st20_tx_free()`, `st22_tx_free()`, `st30_tx_free()` and `st40_tx_free()` first run
`st_tx_drain()` (`st_tx_drain.h`): the tasklets still run and send the frames that the session took,
up to 1 s ahead of their time, while `get_next_frame` is replaced so that no new frame starts. It
polls under the session's lock each ms, for at most 1.1 s plus a frame time, and stops when
`mtl_stop()` or `mtl_abort()` runs. A TSN port has its pkts in the NIC long before their time, so `tv_drained()` also
waits until the PTP clock of the port passed `pacing.ptp_time_cursor`: the clock the NIC launches by,
so it holds for a second port and after a PTP step, which a TSC time does not. The lock waits for a running callback without a limit, so an app that holds a
lock which its callback takes hangs. The flush of the shared audio and ancillary queue
(`*_flush()`) ends at the same deadline, but has at least 100 ms for each port from its own start: a
pool that still has pkts out after it is leaked. It runs under the manager mutex, so sessions of one
scheduler flush one after another, and a create on that scheduler waits too. On a port that takes no packets each free may cost its full limit; frees in
parallel threads wait at the same time. With the link down video and audio drop
their pkts at their time, so only ancillary runs into the deadline. The pipeline frees flush
before it (`st_tx_wait_taken()`), with the codec plugin still working (`lc_encode_destroying` /
`lc_convert_destroying` close after the flush). Flush and drain have one limit together, the
`free_deadline_ns` of the session: it starts again with each frame that the transport takes, so a port
that works sends all frames, and a dead one costs 1.1 s plus a frame time, not that for each frame.
`st_tx_drop_at_free()` before the free drops the waiting frames at once and gives the last pkts 0.1 s.
`mtl_abort()` ends both.
A kernel socket with send threads then has 100 ms to empty its ring (`mt_tx_socket_put()`).
Each of these frees returns -EBUSY on the session's own scheduler thread (in a callback of any
session): the tasklets that send the last pkts cannot run there, and in the session's own callback the
tasklet holds the lock that the free takes.
A new place where a tasklet keeps a pkt must be added to `*_drained()`. `tx_drained_test.cpp` runs the
real tasklets and fails without it for frame level sessions: video with TSC, PTP and TSN pacing, audio
with TSC pacing, ancillary. `St20TxTrsFuzz` does so for the video transmitter with every pacing way, on
one port. Not covered: audio with RL pacing, RTP level sessions, and `inflight[]` of the video builder,
which is never the only place as the ring is full then.

The callbacks of the app run during all of this, so the handle has two steps (`mt_handle_guard.h`).
`mt_handle_begin_destroy()` refuses each call with `MT_HANDLE_GUARD`. In a callback a call with
`MT_HANDLE_GUARD_CLOSING` works until `mt_handle_end()`, after the last callback and before the frames
are freed. Each other thread is refused at once: one that polls until a call fails must stop long before
the handle is freed. This includes a thread that gives a frame back; the flush then waits for that
frame until its limit. A callback that can run during a free runs between `mt_callbacks_begin()` and
`mt_callbacks_end()`: a scheduler has the pair around its loop, for all tasklets, and code that other
threads may run has it around the callback (`tv_notify_meta_done()`, the `put_frame` of the plugins). New
code that runs callbacks outside a tasklet needs the pair. The mark covers the whole scheduler thread, so
a tasklet of the app is not refused while closing. Use CLOSING if the call gives no new work,
does not take the session's lock (the tasklet holds it in a callback) and does not use a pipeline's
transport. If in doubt, use `MT_HANDLE_GUARD`.
For video `mt_handle_end()` is inside `tv_uinit()`: a pkt that step 2 gives back can still call
`notify_frame_done`.

Actual sequence in `tv_uinit()`:
0. direct chain only: `tv_frames_hold()` refs every frame in flight (see below)
1. `st_tx_video_transmitter_state_cleanup()` — free software-held mbufs: `inflight[]`,
   `trs_inflight[]`, `trs_inflight2[]`, and one pad reference per `trs_pad_inflight_num`
2. `tv_uinit_hw()` — drain ring (`mt_ring_dequeue_clean`), free ring, flush TX queue
   (`mt_txq_flush()` pushes pad packets to force all session mbufs out of the NIC),
   release queue (`mt_txq_put()`), then free the pad mbufs
   - direct chain only: `tv_frames_release()` drops those refs if the chain pool has no mbuf out
   - `mt_handle_end()` refuses the last calls on the handle
3. `tv_uinit_sw()` — free packet ring, chain + header pools (`tv_mempool_free()`),
   then frame buffers (`tv_frames_free()` → `rte_free(frame->addr)`)

**Why software mbufs first (step 1 before 2)**: `tv_uinit_hw()` frees and NULLs `s->pad[i][j]`.
The pad references retained by failed bursts are counted in `trs_pad_inflight_num` and can only
be returned while the pad pointer is still live — release them later and they leak. Pads come
from the per-interface `tx_mbuf_pool` (`mt_sys_tx_mempool()`), not a session pool, so that leak
is never reclaimed for the process lifetime and never shows up in `tv_mempool_free()`.

**Why this is not a use-after-free**: freeing a chain mbuf drops one `sh_info` reference and can
run `tv_frame_free_cb()`. With a ref a pkt, `sh_info` counts every live chain mbuf, NIC-owned ones
included, so the callback cannot fire while a packet of that frame is still in a TX descriptor.
A direct chain (§3) holds the frame by its last pkt alone, which step 1 or the ring drain may free
first, so `tv_uinit()` refs every frame in flight before step 1 and drops it after step 2 once no
payload is out; `tv_queue_fatal_error()` holds them the same way.

**Why HW before the pools and frames (step 2 before 3)**: after the flush the NIC holds no
references, so the frame buffers the extbufs pointed into can finally be freed. This is the
constraint the old *"must uinit hw firstly as frame use shared external buffer"* comment named.

`tv_queue_fatal_error()` reuses step 1 for a different reason — the payload pools *are*
session-owned and shared across redundant ports, so every port must give its mbufs back before
the pools are replaced.
There `tv_mempool_free()`'s return value is load-bearing: `mt_mempool_free()` returns 0 even
when it declines to free an in-use pool, so recovery escalates to `ST_EVENT_FATAL_ERROR` rather
than dropping the session's only handle to a pool that was never freed.

### RX Destroy Order
Actual sequence in `rv_uinit()`:
1. `rv_stop_pcap_dump()`
2. `rv_uinit_rtcp()`
3. `rv_uinit_mcast()` — remove multicast MAC + IGMP leave
4. `rv_uinit_sw()` — internally calls `rv_frames_free()`, frees bitmap, destroys rings
5. `rv_uinit_hw()` — destroy flow rule + release RX queue

**Key asymmetry with TX**: NO queue drain/flush on RX destroy. RX mbufs hold copies (memcpy'd) — not references to frame buffers via extbuf.

### Frame State Machines

**TX Pipeline** (`st20p_tx_frame_status`):
```text
FREE → IN_USER (app fills) → READY → IN_CONVERTING (optional) → CONVERTED → IN_TRANSMITTING → FREE
```
If no conversion needed: READY → IN_TRANSMITTING directly.
Late frame handling: if IN_USER when epoch arrives → skip. If older READY exists alongside newer READY → drop older (newest-first).

**RX Pipeline** (`st20p_rx_frame_status`):
```text
FREE → READY (transport delivers) → IN_CONVERTING (optional) → CONVERTED → IN_USER (app reads) → FREE
```
With `ST20P_RX_FLAG_PKT_CONVERT` the uframe callback converts each packet as it arrives: the first
packet of an RTP timestamp takes a FREE framebuff into IN_CONVERTING, later ones find it by timestamp
(two at once with redundant ports or RTCP), and frame_ready moves it to CONVERTED. A frame whose
first packet finds no framebuff, or comes before the pipeline is ready, is refused whole, so the
session sees no wire loss; if its frame_ready comes after ready it counts as one drop
(`stat_busy` and `stat_frames_dropped`). A lossy frame the app did not ask for counts so only when it
was refused; one that had a framebuff is released silently, as the session drops it in other modes.
The pipeline always sets `ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME` on the transport, so a frame dropped
incomplete still reaches frame_ready. In every mode where incomplete frames reach frame_ready, one it
does not deliver it puts back itself with `st20_rx_put_framebuff()`; before ready `ctx->transport` may
still be unset, so such a frame is parked (a slot per transport frame) and put back by create once
ready, or by the next frame_ready if it missed that.
With a stage, `rx_st20p_packet_convert_staged()` converts each packet into `ctx->pkt_stage`; its whole lines then stream into the framebuff, and the partial ones at its ends, which the packets next to it share, go through `mt_memcpy()`.
Stored straight, every line cost a read-for-ownership: 106k LLC misses a 1080p frame on Xeon 6, against 4.4k streamed (measured with RxTxApp --rx_pkt_convert).
Without the stage (no Sapphire Rapids tuning, `ST20P_RX_FLAG_DISABLE_NT_CONVERT`, allocation failed, warned, or no SSE2 / `enable_rx_video_nt_store`) `rx_st20p_packet_convert()` stores straight with its per-format code;
`St20pRxPktConvertRowTest` pins the unaligned packet splits, `St20pRxPktConvertStageTest` the stage, its short copies and the straight store of a packet larger than it, `St20pRxPktConvertStageFlagTest` its absence without the tuning, with the converted bytes, or under that flag.
`rx_st20p_frame_ready()` fences before it marks the frame CONVERTED, and `st20p_rx_free()` frees the stage only after `rv_st20_free()` detaches the session, whose tasklet converts into it until then.
Create refuses PKT_CONVERT with `ST20P_RX_FLAG_EXT_FRAME` (a queried ext frame would arrive only at frame_ready)
and wherever the session could add a pkt lcore (`ST20P_RX_FLAG_USE_MULTI_THREADS`,
`ST20P_RX_FLAG_AUTO_DETECT`, or above `ST_RX_VIDEO_PKT_LCORE_MBPS`): the uframe callback is not safe on
the pkt lcore and tasklet at once.

**Session-Level TX** (`st21_tx_frame_status`):
```text
WAIT_FRAME ──(get_next_frame)──► SENDING_PKTS ──(all pkts sent)──► WAIT_FRAME
```
Note: `ST21_TX_STAT_WAIT_PKTS` exists in enum but is dead code (never assigned/checked).

### RX Packet Assembly: Slot Design

**Why slots**: Packets from different frames (different RTP timestamps) can arrive interleaved. Slots allow concurrent assembly.

- `slot_max = 1` for single-port
- `slot_max = 2` for redundant (ST2110-7) or RTCP-enabled sessions

### Slot Assignment (`rv_slots_find`, `rv_slots_open`)
```text
1. SCAN (`rv_slots_find()`, inline, per packet): check active slots — if tmstamp matches, return it. A miss calls `rv_slots_open()`, noinline, once a frame:
2. STALE (`rv_slots_in_past()`): If T < every slot's tmstamp → drop packet (old frame).
   A pkt further behind than `ST_RX_VIDEO_RESTART_FRAMES` (3), with two ports 500 ms
   (`ST_RX_VIDEO_PATH_DIFF_TICKS`), cannot be late. It opens the slot as a sender restart once its
   port's stream is 1.5 frames past that port's kept pkt (`restart_tmstamp[]`) and no port sent a
   new or a late pkt since. After a restart the slots alone do not tell old from new:
   - up to 500 ms behind `restart_end` (the newest frame before it) and no next frame of the new
     stream: late from the old stream, dropped
   - more than 3 frames behind `restart_newest` (the restart pkt, then newer complete frames):
     late or judged as a restart as above, also if it is newer than a slot. Else two streams
     alternate on the two slots
3. DMA GUARD (`rv_slots_dma_wait()`): If the session has copies pending (!mt_dma_empty(), lender nb_borrowed > 0)
   → rv_dma_flush(): copies go to the engine once per tasklet pass, so a burst holding
   frame N's tail and N+1's head gets here with N's copies unsubmitted. Submit them and
   poll completions for up to ST_RX_VIDEO_DMA_FLUSH_TIMEOUT_NS, which completes N if N is
   full. Still pending (tried once per newer frame; never with a pkt lcore) → drop the
   packet (dma_previous_busy_cnt). Worst case per engine: each of up to
   MT_DMA_MAX_SESSIONS sessions sharing it spends one bounded flush per new frame
4. EVICT (round-robin): Pick next free/oldest slot. If occupied → deliver the partial frame (`rv_slot_close()`, CORRUPTED status)
5. CLAIM: `rv_slot_reset()` sets tmstamp and recv_size, `rv_slot_take_frame()` acquires the frame buffer, `rv_slot_begin_frame()` clears the bitmap
6. RETURN: Caller writes payload into slot's frame
```

### RTP Header Layout (ST2110-20)
```text
Ethernet (14B) + IPv4 (20B) + UDP (8B) + RTP (12B) + SRD (8B) = 62 bytes
```
- `seq_number` (16-bit) + `seq_number_ext` (16-bit) → 32-bit sequence: `(ext << 16) | seq`
- `tmstamp` (32-bit) — same for all packets in one frame (frame ID)
- SRD: `srd_length`, `srd_row_number`, `srd_offset`, continuation bit for multi-line packets

### Frame Offset Calculation
```text
offset = srd_row_number × bytes_per_line + (srd_offset / pixel_coverage) × pg_size
```
Example (1080p YCbCr-422 10-bit): `bytes_per_line = 1920/2 × 5 = 4800`

### Bitmap Duplicate Detection
```text
bitmap_size = frame_size / 800 / 8    (normal path: `rv_init_format()`)
           = frame_size / 1000 / 8   (detect path: `rv_detect_apply()`)
Floor: max(bitmap_size, height * 2 / 8)
→ 1080p: 5,184,000 / 800 / 8 = 810 bytes

pkt_idx = (seq_id - base_seq_id) & 0xFFFFFFFF  // handles 32-bit wraparound
base_seq_id estimated from first packet: seq_id - (offset / payload_length)
mt_bitmap_test_and_set(bitmap, pkt_idx) → atomic, skip if already set
```

### Frame Completion
1. `recv_size >= frame_size`
2. `dma_nb == 0` (all DMA copies finished)
3. No pending mbuf borrows

Complete → `rv_st20_frame_end()` → `ST_FRAME_STATUS_COMPLETE`. Incomplete/evicted → `ST_FRAME_STATUS_CORRUPTED`, recycled rather than delivered unless the app set `ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME` (`rv_st20_frame_deliver()`).
Frame ownership at `notify_frame_ready`: a complete frame it refuses (< 0) the session puts back itself,
but an incomplete one belongs to the receiver whatever it returns; in-tree receivers put it back and
return -1. The `uframe_pg_callback` return is ignored, so a refused payload still counts toward `recv_size`.
`rv_st22_frame_deliver()` hands incomplete frames over the same way, and `rx_st22p_refuse_frame()`
puts back in the same way one that st22p refuses.

### Inflight Pattern (Cooperative Non-Blocking Retry)
- **Builder inflight**: ring full → save packets to `s->inflight[port][]` → return → retry next iteration
- **Transmitter inflight**: `tx_burst` sends fewer → save unsent to `s->trs_inflight[]` → retry next iteration
- Never discard (data loss + refcount leak), never block (starves other sessions)

### Recovery via `recovery_idx`
When TX queue hangs (`tv_queue_fatal_error`):
1. Drain rings → release old queue → `recovery_idx++`
2. Acquire new queue → `tv_mempool_free()` → `tv_mempool_init()` with new name suffix
3. Reset state → notify app (`ST_EVENT_RECOVERY_ERROR`)
4. If recovery fails → `s->active = false` → `ST_EVENT_FATAL_ERROR`

st30 and st40 do the same for the manager's queue (`st_audio_queue_fatal_error()`, `st_ancillary_queue_fatal_error()`) and for a session's own queues, RL ones at the trained rate (`tx_audio_session_own_queue_hung()`, `tx_ancillary_session_own_queue_hung()`):

- `st_tx_link_burst()` starts the hang time at the first refused burst and clears it at each pkt taken, so idle time and time with no link do not count
- `st_tx_link_renew_queue()` gives a queue up only with a new one in hand, then `tx_audio_session_recover()` or its ancillary twin renews each session on it
- With no new one the leg is `tx_link[].hung`: each pkt still tries the old queue at its time and is dropped if refused, so the session comes back by itself. All legs hung is `ST_EVENT_FATAL_ERROR`, told once for each `hang_id`; coming back is `ST_EVENT_RECOVERY_ERROR`. `s->active` goes false only when the new pools fail
- A new queue that hangs before it completed a pkt (`unproven`) is kept: the port stands, and swaps would use up its queues, as a fatal queue is never given again
- An attach on a hung manager queue sets `renew`: the transmitter tries once more to get a queue

A kernel port has no other queue that would help. `mt_dev_link_poll()` sets its `link_down` from the interface's `IFF_RUNNING`. One that takes nothing for 1 s with the link up is `tx_link[].hung` for video too: the leg drops what the socket refuses until it takes a pkt. That tells `ST_EVENT_RECOVERY_ERROR`, never `ST_EVENT_FATAL_ERROR`.
A send that fails with another errno than "full for a moment" (`tx_socket_refused()`), as with a firewall rule, is final for its pkt: `mt_txq_entry.refused` has the errno after a burst of 0, and the leg is hung at once, so neither leg waits. A rule that refuses now and then is told once a second for each leg (`st_tx_link_hung()`).
The send threads of a fast queue drop the pkt and set `mt_tx_socket_entry.refused`. A pkt that another thread sent clears it only after a burst told of it (then it is negative), else the frame passes for sent. `burst_refused` is what the burst went by: a second read may find 0, and the pkt leaves twice.
On such a socket an ANC pkt marks its frame when its burst drops it, not at build. Audio is built up to 10 ms ahead: a drop marks the frame in build only if the pkt is of that frame, and the build marks frames from the second refused pkt in a row on (`tx_link[].lasts`).
st30 and st40 keep the socket then, but for one new one after a link up (`renew`): an interface made again has a new index

Each st30 or st40 session has its own socket on a kernel socket port: `shared_queue[]` is per session port and false there. On one socket nobody knows whose pkt the kernel refused, and a full one blocks every session of the scheduler. A NIC or AF_XDP port of the same session stays on the manager's queue, as its queues are few

### RTCP Retransmission
Custom format (RTCP type 204, name "IMTL"):
- RX detects bitmap gaps → NACK with (start_seq, follow_count) ranges
- TX maintains circular buffer of recent packets → deep-copies for retransmit (original mbufs may be freed)
- Standard RTCP NACKs (RFC 4585) too inefficient for thousands of packets per frame

### Redundancy: Active-Active Merging

**Video RX** — Packet-level bitmap merge:
- Two ports with independent queues/flow rules
- Same bitmap for both paths — first write wins (atomic test-and-set)
- Even 50% loss on one path recoverable if other path has missing packets
- Extra slot: `slot_max = 2`

**Audio/Ancillary RX** — Timestamp-based dedup:
- Reject packets where RTP timestamp ≤ current (`mt_seq32_greater`)
- Ancillary also checks `seq_id` via `mt_seq16_greater`
- Sender restart (`st_rx_sender_restarted()`, `st_rx_restart.h`): when a port sends only old
  packets for `ST_RX_RESTART_NS` (45 ms) and no port a new one meanwhile, the session joins that
  stream as with its first packet. This must be so on each port, or the packets more than
  `ST_RX_RESTART_LATE_MS` (500 ms) old: with a dead port, the other may only have the longer path.
  With one port audio waits only 20 packet times, and ANC one frame when just the packet numbers
  went back. With two ports, a gap in arrival that the timestamps do not have (a tasklet stall) does
  not count
- "the sender started again" in logs → investigate source

**TX Redundancy**: Clone packet with different headers for second port. Clone shares same chain payload mbuf (refcnt incremented). Frame not free until BOTH ports complete DMA.

### IGMP Multicast Group Management
- Join: 2 duplicate IGMPv3 Membership Reports (reliability — IGMP has no ACK)
- Keepalive: 10-second periodic re-join (`IGMP_JOIN_GROUP_PERIOD_S = 10`)
- Leave: IGMPv3 Leave on session destroy
- Well-known group `224.0.0.1` always joined (accept IGMP Query from routers)
- Switch without IGMP snooping → multicast floods all ports (doesn't break MTL, wastes bandwidth)

### Audio/Ancillary/Fast-Metadata Sessions
Same lifecycle pattern as video, simplified:
- No per-packet pacing (frame-level)
- No assembly complexity (1-8 packets per frame)
- Low scheduler quota
- Shared queue friendly
- ST2110-41 fast metadata is not a separate session type: an ST40 session opts in with
  `ST40_TX_FLAG_FAST_METADATA` / `ST40_RX_FLAG_FAST_METADATA` (`st40_api.h`). The mode swaps
  only the RTP payload format: `struct st40_fmd_rtp_hdr` (22-bit DIT, K-bit, 9-bit word length,
  no extended seq), header 58 bytes, default payload type 115, marker always 0, one zero-padded
  data item per frame from `st40_frame.data`/`data_size`. `data_size` 0 sends a zero-item
  packet (bare 12-byte RTP header), since a Data Item Length of 0 is illegal. TX create rejects
  the reserved DITs 0x300000-0x3FEFFF and payload types 1-95. Pacing, redundancy and stats are
  the ST40 ones; RTP_LEVEL packets sharing a timestamp go out back to back, so more than 4 per
  timestamp breaks the ST 2110-41 §7 network compatibility model.
  RX in this mode is RTP_LEVEL only and must leave the payload untouched — the RFC 8331 F-bit
  parse and in-place byte swap would corrupt it. `st40_rx_get_mbuf()` takes `len` from the UDP
  header, because the 54-byte zero-item frame is padded to 60 on the wire.
  Spec conflict: Annex A says segment words = DIL - 2, but §5.4 makes DIL count the words after
  the DIT/K/DIL word; the Annex A integration test follows §5.4 (DIL - 1 segment words).
- ST30 RX, like ST20: a short frame counts `stat_frames_incomplete` and is recycled, or zeroed-then-delivered under `ST30_RX_FLAG_RECEIVE_INCOMPLETE_FRAME`
- ST30 TX RL (`ST30_TX_PACING_WAY_AUTO` picks it below 0.5 ms ptime) uses two queues per port, alternating each 10 ms.
  - `tx_audio_session_profiling_rl_bps()` trains the first one by filling its whole ring (`nb_tx_desc` pkts and pads, 4 per `trs`).
  - It then sleeps until that ring drains (~170 ms at 2048 descriptors and 0.33 ms ptime, ~43 ms at 512): the session paces each chunk as if its queue were idle. Untrained rates only, so the first session per rate pays.

### Manager Pattern
Sessions organized into managers (`st_tx_video_sessions_mgr`), one per session type per scheduler:
- Fixed-size session array (indexed by `idx`)
- Manager mutex protects attach/detach
- Tasklet handler iterates all sessions in local array

Per-scheduler (not global) → no filtering needed in tasklet hot path.

### Global Init Ordering
`mtl_init()`: DMA → queues → ARP/mcast → CNI → admin → plugins → DHCP → PTP → TSC calibration thread

`mtl_start()` blocks on TSC calibration via `mt_wait_tsc_stable()` before starting ports.

Sessions can be created between init and start (allocate queues/mempools/flow rules against stopped port).

`MTL_FLAG_DEV_AUTO_START_STOP`: init calls start internally, stop becomes no-op.

### Plugin Contract
3-phase: Registration → Session binding → Frame exchange

Registration: `dlopen` → resolve 3 symbols (`st_plugin_get_meta`, `st_plugin_create`, `st_plugin_free`) → version/magic check

Binding: search by capability bitmask (`input_fmt_caps`, `output_fmt_caps`). First match wins.

- Plugins own their threads (not called from tasklets)
- The session handle is live as soon as `create_session` is entered: its `*_get_frame` returns NULL until the pipeline is ready, and the plugin's writes to the create request land in the session's copy
- Devs registered by `st_plugin_create` on its calling thread are owned by that plugin (`owner`, via the per-thread `st_plugin_loading`, saved and restored around a nested register); devs registered elsewhere (app, lazily, other threads) have no owner, so a plugin doing that is unsupported
- `st_plugin_create` runs without `plugins_lock`, its slot published as `loading`, so it may register another plugin; `st_plugin_free` runs under `plugins_lock` and must not call `st_plugin_(un)register`
- Unregister: `-EBUSY` while the plugin is `loading` or any owned dev has `ref_cnt`; else the plugin is marked closing (its devs grant no new sessions) and `st_plugin_free` runs; an owned dev still registered after it (or after a failed create) keeps the `.so` loaded, never `dlclose`d
- Uninit: a busy plugin keeps its `.so` mapped and its devs (any dev with a session, or of a plugin not freed) alive, so plugin threads never run unmapped code or touch freed `sessions[]`; `mtl_uninit` still frees `impl`, so any st2x put after it is undefined: apps must free sessions first (`mt_main_free` warns)
- Max 8 plugins per MTL instance (`ST_MAX_DL_PLUGINS = 8`)
- Loaded during `mtl_init()` from JSON config

### Validation Checklist (`*_ops_check()`)
- `num_port`: 1-2, `payload_type`: 0-127, `framebuff_cnt`: 2-8 (video)
- IP: not all zeros, multicast = 224.x-239.x, redundant ports must differ, except that both RX ports may join one multicast group (the NIC does not filter by source, see Flow Rules)
- Required callbacks checked based on `type` field

---

## §7 DPDK Usage Patterns

### Abstraction Layer
Queue management abstracted via `mt_queue.c` (in `lib/src/datapath/`). Functions: `mt_txq_burst()`, `mt_txq_flush()`, etc.

### Port Initialization
Static functions in `mt_dev.c`:
- `dev_config_port()` — configure device (RSS, promiscuous, multi-seg TX, checksum offload)
- `dev_start_port()` — start device, then `rte_eth_stats_reset()` (clean baseline, prevents stale counters from probe/startup contaminating session stats)
- TX offloads: `MULTI_SEGS` (scatter-gather for header+chain) + `IPV4_CKSUM` (HW checksum). RX offloads: `TIMESTAMP` only with `MTL_FLAG_ENABLE_HW_TIMESTAMP` (no scatter-gather, `rx_nseg=0`)
- `rte_eth_dev_set_ptypes()`: tells NIC to only classify TIMESYNC/ARP/VLAN/QINQ/ICMP/IPv4/UDP/FRAG — reduces per-packet classification overhead. Only applied when driver reports ≥5 supported ptypes
- No promiscuous mode by default — hardware flow rules steer traffic. `MTL_FLAG_NIC_RX_PROMISCUOUS` enables it for debugging

### TX Callback Safety Net
`dev_tx_pkt_check()` registered via `rte_eth_add_tx_callback()` on every TX queue. Validates each packet:
- `pkt_len > 16` (catches zero-length mbufs)
- `pkt_len ≤ MTL_MTU_MAX_BYTES` (catches oversized)
- `nb_segs ≤ 2` (catches corrupted scatter-gather chains)

Failing packets are replaced with pad mbuf (not dropped — preserves burst count). Disabled with `MTL_FLAG_TX_NO_BURST_CHK`. Cost: ~1ns per packet (two integer comparisons).

### Flow Rules
Created in `mt_flow.c`. Two patterns:
- **Multicast**: match destination IP only (`mt_is_multicast_ip()` check)
- **Unicast**: match both source and destination IP

No explicit ASM/SSM distinction in flow code — just multicast vs unicast.

### Multicast MAC Registration
IP-to-MAC formula in `mt_mcast_ip_to_mac()` (`mt_mcast.h`): `01:00:5E` + `ip[1]&0x7f` + `ip[2]` + `ip[3]`

Two driver paths:
- `rte_eth_dev_set_mc_addr_list()` (preferred, when using kernel control)
- `rte_eth_dev_mac_addr_add()` (fallback)

Well-known group `224.0.0.1` always joined for IGMP query reception (unless kernel-ctl or user-no-multicast flags).

### Queue Architecture

| Strategy | When Used | How |
|----------|----------|-----|
| **Dedicated queue** | Default for video | One TX/RX queue per session, best isolation |
| **Flow director** | NIC supports flow rules | Multiple sessions share port, flow rules steer to per-session queues |
| **Shared RX Queue (RSQ)** | Flow director unavailable | Dispatcher distributes mbufs to per-session rings |
| **Shared TX Queue (TSQ)** | Low-bandwidth sessions | Spinlock-protected, multiple sessions enqueue |
| **RSS** | Fallback | Hash-based distribution, no per-flow control |

A burst of one session on a shared TX queue frees mbufs of the others and runs their `notify_frame_done`.
`tx_mutex` covers all that sends or frees mbufs of the ring. A free that could not flush, as with the link
down, first turns the free callbacks of its frames off, reads their counts, and then calls `mt_txq_sync()`:
after it no other session is in a callback of this one (`tv_frames_leave_shared_queues()`).

### TX Pad Flush
`mt_txq_flush()` → `mt_dpdk_flush_tx_queue()` / `mt_tsq_flush()` frees every mbuf queued before it:
- Lazy ports (the PMD frees an mbuf when it reuses the slot): `mt_if_nb_tx_burst(impl, port) × 2` pad packets (for DPDK ports, `nb_tx_burst = nb_tx_desc`), one burst each with a 1 ms timeout (10 ms on a shared queue).
- Deep `mt_if_tx_reclaim_rs_thresh()` ports, never a shared queue (`dev_flush_tx_eager()`): a copy of the pad from the sys
  TX pool, the mark, then 2 × rs pads, so the mark's batch is cleaned with 2 batches in use;
  in-order cleanup frees everything before it first. Then a burst of none every 10 µs until the
  mark is back: 65 descriptors, not 4096. A full ring takes the mark and pads as its batches
  drain; a send gives up once nothing went in for 2 ms + rs × 1538 B at the queue's rate (line
  rate without one), the mark's refs freed if it never went in. The whole flush gives up
  (-EBUSY) at 2 ms + `nb_tx_desc` × 1538 B at that rate; without a copy it runs the lazy loop, which teardown needs to free the pools. `mt_txq_recovery_flush()`, the other-leg flush of `tv_queue_fatal_error()` in the tasklet, returns -ENOMEM instead (`MtDevTxFlushTest`).
- `tx_audio_session_sq_flush_port()` and its ancillary twin push pads through the transmitter ring instead, unchanged.

Pad destination MAC: `01:80:C2:00:00:01` (IEEE slow-protocol, switches won't forward).

The port pad (`mt_get_pad()`) is one mbuf every thread may send. On a deep port, whose bounded flush and recovery send it from the tasklets too, `mt_dev_if_init()` takes a ref of its own on it, so its refcnt never reads 1, where `rte_mbuf_refcnt_update()` sets the count instead of adding atomically.
Two schedulers flushing at once could lose a ref and free the pad from under the ring. Other ports keep main's single ref, open to that race, and `dev_tx_pkt_check()` hands it to the PMD in place of an invalid pkt without one: known bugs (`NotDeepPortPadKeepsARefOfItsOwn`, `NotDeepPadInPlaceOfAnInvalidPktKeepsItsRef`, skipped).

Why pads instead of `tx_done_cleanup`: the API only frees already-completed descriptors — if the NIC hasn't finished DMA-reading an mbuf, cleanup won't touch it.
Pads actively force the ring to cycle, guaranteeing completion regardless of NIC state.
(Note: MTL calls `rte_eth_tx_done_cleanup` only on TX hang recovery, best-effort, and never where it double frees (Pools, `rte_eth_tx_done_cleanup()`); pad flush is the authoritative cleanup.)

### RX Burst Pattern
Default burst: 128 (runtime assignment: `s->rx_burst_size = 128`). RX packets fit in a single mbuf because `data_room = 1664` > max packet size (1494 bytes) — no multi-segment reassembly needed.

Continuous burst: if `rte_eth_rx_burst` returns ≥ `rx_burst_size / 2` (≥64), track as continuous burst. Tasklet returns `MTL_TASKLET_HAS_PENDING` when any packets received → scheduler re-polls immediately.

### Header-Split RX
Intel E810 with `ST20_RX_FLAG_HDR_SPLIT`: NIC writes payload directly into frame buffer, bypassing CPU memcpy. Requires DPDK ice driver patches.

### iavf HW RX Timestamp Workaround
Only with `MTL_FLAG_ENABLE_HW_TIMESTAMP` on iavf VFs.
- **Defect (DPDK 26.07)**: iavf AVX2/AVX512 flex RX (`iavf_rxtx_vec_avx2.c`, `iavf_rxtx_vec_avx512.c`) flags every mbuf timestamp-valid without checking `IAVF_RX_FLX_DESC_TS_VALID` and seeds `rxq->phc_time` from the last mbuf, so one unstamped descriptor makes later timestamps jump by ~2^32 ns. Scalar RX (`iavf_rxtx.c`) checks the bit.
- **Workaround**: after `rte_eth_dev_adjust_nb_rx_tx_desc()`, `dev_config_port()` raises a power-of-2 `nb_rx_desc` by 32 (2048 → 2080), or lowers it by 32 at `rx_desc_lim.nb_max`. Vector RX needs a power-of-2 ring, so iavf picks "Scalar Bulk Alloc Flex" (a multiple of `rx_free_thresh` 32 keeps bulk alloc). Applies to a user-set `nb_rx_desc` too; no measurable cost at ~0.9 Mpps/queue.
- **Verify**: testpmd `show rxq info` burst mode is "Scalar Bulk Alloc Flex". On regression, strict NoCtx pacing tests fail with ~2^32 ns jumps.
- **Remove** once iavf vector RX checks TS_VALID upstream.

### iavf Close vs. Interrupt Callback Race
- **Defect (DPDK 26.07 and upstream main)**: `iavf_dev_close()` ignores the `-EAGAIN` that `rte_intr_callback_unregister()` returns while the EAL interrupt thread is inside iavf's callback. Likely when `dpdk-intr` shares a CPU with the closing thread, e.g. in a NoCtx exclusive partition.
- **Symptoms** at `mtl_uninit()`, after a passing test: SIGSEGV during `mt_dev_if_uinit`, or `EAL: PANIC in eal_intr_thread_main(): Error adding fd N epoll_ctl, Bad file descriptor` in `rte_eal_cleanup()`.
- **Fix**: `patches/dpdk/26.07/0009-net-iavf-fix-interrupt-callback-race-on-close.patch`; root cause, evidence, reproducers and upstream status in the [.md next to it](../../patches/dpdk/26.07/0009-net-iavf-fix-interrupt-callback-race-on-close.md).
- **Verify**: `UnitTest --gtest_filter='EalIntrCallback.*:DpdkIavfPatch.*'`; `DpdkIavfPatch.*` fails when the loaded iavf PMD lacks the patch.

### iavf VF Reset Frees the RX Flows
- **Defect (DPDK 26.07 iavf, `auto_reset` on by default, and upstream main)**: on a VF reset by the PF (`VIRTCHNL_EVENT_RESET_IMPENDING`, e.g. a PF reset, an MDD auto reset, or a LAN overflow event when PFC or link flow control is on at the PF; or a VFLR seen by the iavf watchdog) iavf recovers the port on its `dpdk-iavf-event` thread, and `iavf_flow_uninit()` frees every `rte_flow` of the port.
- **Symptoms**: every session of the port stops receiving (0 fps, traffic on queue 0), and `mtl_uninit()` crashes in `iavf_flow_destroy()` from `mt_rx_flow_free()` on a freed handle. The kernel logs only "VF n granted request of m queues" a second time; the LAN overflow reset shows with `dyndbg 'func ice_vf_lan_overflow_event +p'`.
- **Fix**: `mt_flow.c` keeps every `rte_flow` based `mt_rx_flow_rsp` with its request on the port's list.
  With DPDK 26.03+ it registers iavf's reset callbacks (`rte_pmd_iavf_register_post/pre_reset_cb()`, looked up in the loaded PMD plugin) in `mt_dev_create()`: post first, since post alone holds no lock past a reset and pre alone would keep the flow mutex; unregistration in `mt_dev_free()` clears pre first.
  iavf returns -EBUSY while a reset is in progress, which within iavf's own bounds can last minutes (two 40 s reset done waits, a 10 s close, a second `iavf_dev_reset()` with more than 16 queue pairs, then post itself).
  Registration retries for 60 s, best effort: a failure only logs. Unregistration retries until iavf accepts, since the reset ends with post, and a callback left set would run on the state `mt_flow_uinit()` frees. Both callbacks ignore a NULL arg, since iavf sets a callback and its arg without a lock.
  Pre takes the flow mutex, post creates each flow again into the same response and releases it, so the queues' responses stay valid and an `mt_rx_flow_free()` waits out a reset.
  Post also tries when iavf reports a failed reset, since it does so for a failed settings restore (`iavf_post_reset_reconfig()`) on a running port; it stops at the first flow that fails. It has no WA sleep: on E810-C, 500 flows are created again in ~2 s, against ~4.5 s with `rx_flow_create()`'s 5 ms sleep, and the `dpdk-iavf-event` thread serves every iavf port.
  - Relies on the no `RUNTIME_RX_QUEUE_SETUP` patch (26.07: 0001, 26.03: 0005): with deferred RX queue start, `iavf_start_queues()` would leave MTL's queues stopped after the reset.
  - On 26.03, iavf has `auto_reset` off unless a devarg sets it, and MTL sets none: the callbacks only fire with `auto_reset=1`. By default the fix takes effect from 26.07.
  - Not restored either: iavf's TX rate limit (TM) tree. `iavf_dev_close()` calls `iavf_tm_conf_uninit()` and `iavf_init_vf()` makes an empty one; whether the PF then replays the old queue rates (see below) is not checked.
- **Verify**: `UnitTest --gtest_filter='MtFlowIavfResetTest.*'`; on hardware a VF reset logs `flow_iavf_post_reset(...), VF reset done, N RX flows created again`. `ip link set <pf> vf <n> trust on` (then `off`) makes the PF reset the VF.

### iavf Per-Queue Rate Limits Outlive the Process
- **Defect (ice PF)**: RL pacing puts every iavf TX queue on a shaper (`ST_DEFAULT_RL_BPS`, then each session's rate). The PF saves each queue's rate and replays it whenever a later process enables the queue, until the VF is destroyed.
- **Symptom**: a later TSC run on the same VFs is capped, e.g. 1080p59.94 at ~27 fps.
- **Fix**: `dev_if_clear_iavf_queue_rate()` commits every TX queue without a shaper, which the PF applies as no limit, for every non-RL way, the shared TX queue included. After an AUTO RL init that failed past the TM root, `dev_rl_drop_hierarchy()` first deletes the nodes it left. Best effort: a failure only warns.
  - Nothing resets the rates at uninit, so after an RL run a non-MTL user of the VF, or an MTL run built against DPDK older than 26.07.91, inherits the caps.
  - Needs DPDK 26.07.91 (`MT_DEV_HAS_IAVF_TM_QOS_CHECK`): patch 0010 sends each unshaped queue's own ID, and 0011 makes the TM ops return `-ENOTSUP` on a VF without PF-granted QoS, where `rte_tm_capabilities_get()` probes first.
- **Verify**: `UnitTest --gtest_filter='MtDevPacingTest.*'`; on hardware `.github/scripts/gtest.sh <card> vf --gtest_filter=NoCtxTest.st20p_tsc_pacing_after_rl_process_full_fps`.
- **RL training fallback**: on an ICX E810-C host with ice 2.4.5 the PF applied a VF queue rate only at the next queue enable, so `tv_pacing_train()` measured the queue unshaped, retrained it ~30x slower and failed. The rate then reached the next process on the VF: training ~35 s a session, TSC capped at ~2 fps, runs alternating fast and slow.
  - `tv_pacing_train_ports()`'s TSC fallback under AUTO takes the queue off its shaper (`mt_txq_set_tx_bps()` with 0: a node without a shaper, as above; on iavf only from DPDK 26.07.91), and a TX queue recovery of a queue without a rate gets one without either.
    A TSC leg whose queue has a rate keeps it across a recovery: an ST22 frame leg, which `tv_init_hw()` programs at `tv_rl_bps()` untrained, or the 2022-7 partner of a fallback.
    `tv_pacing_train()` drops a bps retrain result it added when the retrain fails, so later queues of the rate start at `tv_rl_bps()`; another session's retrain that trained stays.
  - On that PF the unshape too lands at the next queue enable, so a cap an older build left on the VF lasts one more process.
  - **Verify**: `UnitTest --gtest_filter='*MtDevSetTxBpsNoShaper*:St20TxRlTrainingFallbackTest.*:St20TxRlPreTrainTest.*:*St20TxQueueRecovery*'`.

### mbuf Lifecycle

**TX**: alloc header → fill headers → chain extbuf → enqueue ring → tx_burst → NIC DMA → mbuf freed back to pool (extbuf refcnt dec)

**RX**: NIC writes to mbuf data room → rx_burst returns mbuf → parse + memcpy/DMA payload to frame → `rte_pktmbuf_free()` returns to pool

### Traffic Manager (Rate Limiter)
Hierarchy: port → shapers (max 128, `MT_MAX_RL_ITEMS`). Each shaper = one session's rate limit.

### Multi-Process
Not supported: `dev_eal_init()` always passes `--in-memory`, so no DPDK runtime files exist for a `--proc-type=secondary` process to attach to.
Independent MTL processes (one EAL each, e.g. on separate VFs) coordinate lcore use through MtlManager instead, or without it through the SysV shm table in `mt_sch.c`. `mtl_init()` takes the shm table only when no manager runs (ENOENT, ECONNREFUSED), it has no right to connect (EACCES, EPERM) or the manager refuses the instance; with one that does not answer in 10 s it fails.
Both key an lcore by its ID, and the ID is the CPU ID.
`dev_eal_init()` passes `--remap-lcore-ids` only when the host has more CPUs (`_SC_NPROCESSORS_CONF`) than `RTE_MAX_LCORE`, and warns: with it every process numbers its CPUs 0, 1, 2, ... and claims the same IDs.
`script/mtl_build_dpdk.sh` sets `max_lcores` to the build host's CPU count, at least 128, or `DPDK_MAX_LCORES`, so `RTE_MAX_LCORE` covers every CPU of the build host.
The shm table has `RTE_MAX_LCORE` entries, so its size follows the DPDK build: `shmget()` fails with `EINVAL` in a process whose table is larger than the segment that exists (`doc/getting_started/troubleshooting.md` §3.7).
`mtl_init()` then removes the segment if no process is attached, as after a SIGKILL, and creates its own: `sch_init_lcores()` holds the lockfile for it, and `IPC_RMID` needs root or the owner.
An attached segment fails the init; LcoreMgr (`mtl_lcore_shm_print()`/`mtl_lcore_shm_clean()`, no lock) never removes one.
MTL 26.01-26.09 keep remapped IDs in a 128-entry table: a newer process with a larger table fails to start while one runs, but an older process started later attaches to the larger one without noticing, so the versions must not run together (also not with an older MtlManager, which refuses IDs >= 128).

### Backend Support

| Backend | Prefix | When To Use |
|---------|--------|-------------|
| DPDK PMD | (PCI BDF) | Production — full speed |
| AF_XDP | `native_af_xdp:` or `dpdk_af_xdp:` | When kernel driver can't unbind |
| AF_PACKET | `dpdk_af_packet:` | Testing only — very slow |
| Kernel socket | `kernel:` | Development/testing — no DPDK needed |

### Debugging
- `rte_eth_stats_get()` → check `imissed`, `ierrors`, `oerrors`
- `rte_eth_xstats_get()` → detailed per-queue stats
- `RTE_LOG_LEVEL` controls DPDK log verbosity

---

## §8 Testing

### Test Layers

| Layer | Framework | Language | What | Speed |
|-------|-----------|----------|------|-------|
| Integration (gtest) | Google Test | C++ | Internal APIs via loopback | Minutes |
| Fuzz | LLVM libFuzzer | C | RX packet parsers | Hours |
| Acceptance Tests (pytest) | pytest | Python | E2E via RxTxApp/FFmpeg/GStreamer | 10s of minutes |
| Shell scripts | bash | Shell | JSON-driven loopback scenarios | Minutes each |

### Integration Tests (`tests/integration_tests/`)

One binary:
- `KahawaiTest` — main ST2110 tests (links MTL)

Architecture: one `mtl_init()` for each process. KahawaiTest runs the shared cases of each suite and setup in one process (`st_test_ctx()`), and each NoCtxTest case in a process of its own. Sessions are ephemeral per test.

Key CLI flags: `--p_port`, `--r_port`, `--port_list`, `--lcores`, `--dma_dev`, `--log_level`, `--spr_tuning`, `--nb_rx_desc`, `--nic`, `--pr`, `--list_plan`. `--nic=<card>` runs the cases of the CI job of the card (`harness/cards.hpp`). Execution modes (`pacing_way`, `iova_mode`, `rss_mode`, etc.) are tested via self-contained `NoCtxTest.init_mode_*` cases.

#### Test Suites

| Suite | What |
|-------|------|
| `Main` | Init, null handles, fix/var info, lcores, port stats, NUMA |
| `Misc` | Hugepage malloc, page size, PTP, log level and callbacks, thread name, manager probe |
| `St20_tx`/`St20_rx` | Session-level video |
| `St20p` | Pipeline video, plugins, digest, RTCP |
| `St22_tx`/`St22_rx` | Compressed video session |
| `St22p` | Compressed pipeline, encode/decode |
| `St30_tx`/`St30_rx` | Audio session |
| `St30p` | Audio pipeline |
| `St40_tx`/`St40_rx` | Ancillary |
| `SessionVideo`/`SessionCompressed`/`SessionAudio`/`SessionAnc` | `mtl_session.h`; `session_api/README.md` maps the pipeline cases to them |
| `Sch` | Scheduler create/tasklet registration |
| `Dma` | DMA copy/fill sweeps |
| `Cvt` | DMA conversion tiers (`dma_auto`, `dma_avx512`, `dma_avx512_vbmi2`); the stateless conversions are in UnitTest (`tests/unit/fmt/cvt_test.cpp`) |

#### Verification Patterns
- **Data integrity (digest)**: TX SHA256 → RX SHA256 → compare
- **FPS accuracy**: Count frames over timed window
- **Create/free stress**: `create_free_test(base, step, repeat)`
- **Expected failure**: Invalid params → expect NULL
- **Test markings**: Each integration test declares `api`, `feature`, `checks`, and `summary` via GTest `RecordProperty` (`--list_plan` dumps the full catalog)

#### Noctx Tests (`tests/integration_tests/noctx/`)
Tests needing isolated `mtl_init`/`mtl_uninit` per test. DPDK EAL cannot
re-init within one process, so each `NoCtxTest.*` case runs in its own
`KahawaiTest` subprocess (dispatched automatically by `KahawaiTest`). The MCP `run_noctx_tests`
tool also runs matching cases one process per test. What each case proves:
`tests/integration_tests/noctx/README.md`.

### Fuzz Tests (`tests/fuzz/`)

| Target | File | What |
|--------|------|------|
| ST2110-20 video RX | `st20/st20_rx_frame_fuzz.c` | RFC4175 video parsing |
| ST2110-22 compressed RX | `st22/st22_rx_frame_fuzz.c` | RFC9134 compressed parsing |
| ST2110-30 audio RX | `st30/st30_rx_frame_fuzz.c` | Audio parsing |
| ST2110-40 ancillary RX | `st40/st40_rx_rtp_fuzz.c` | Ancillary parsing |
| ST40 helpers | `st40/st40_ancillary_helpers_fuzz.c` | UDW, checksum, parity |
| RTCP TX | `rtcp/mt_rtcp_tx_parse_fuzz.c` | RTCP NACK parsing |

Architecture: minimal DPDK EAL (no hugepages, no PCI) → full session context reset per input → call internal handler.

**Limitations**: single-packet fuzzing only (no multi-packet sequence bugs), no TX/control/PTP coverage.

**Stub context must track the session**: a harness hand-builds `g_impl`/`g_session`, so a new mandatory field breaks it silently. Set `ops.type` explicitly (0 is FRAME_LEVEL for ST40, which reads PTP time the stub lacks) and supply any per-session buffer the create path allocates (ST30 `frame_bitmap`).

Build with clang (gcc lacks `-fsanitize=fuzzer-no-link`); `-Denable_asan=true` fails under clang (needs gcc `libasan`), use `b_sanitize`:

```bash
CC=clang CXX=clang++ meson setup build_fuzz -Denable_fuzzing=true \
  -Db_sanitize=address -Db_lundef=false
ninja -C build_fuzz
./build_fuzz/tests/fuzz/st20_rx_frame_fuzz corpus/st20
```

The guide is `tests/doc/fuzz/index.rst`.
The `fuzz-tests` job of `cicd-pr-check.yml` and of `nightly.yml` runs `.github/scripts/ci/fuzz/fuzz.sh` (`task ci:fuzz -- build|run`) on `ubuntu-22.04` (clang 14) and uploads `fuzz-report`: 60 s per target on a pull request that matches the `fuzz_tests` path filter, 600 s per target in `nightly.yml` (Monday to Friday on `main`, and on a manual run).
The harnesses link `libmtl`, so the filter holds all of `lib/**` and `include/**`. `ci-result` always runs and is the workflow's branch-protection check.

### Acceptance Tests (`tests/acceptance/`)
E2E framework launching real MTL apps over SSH. Tests do NOT call MTL C API.

Config: `topology_config.yaml` (hosts, PCI BDFs) + `test_config.yaml` (test time, paths). The addresses come from `MTL_TEST_IP_RANGE` and `MTL_TEST_MCAST_RANGE`

Setup: `.github/scripts/setup_acceptance.sh` stage functions must run in the parent shell; `stage_ssh` exports `SSH_KEY` for `stage_configs`.

Setup gotcha: `pkg-config --exists libdpdk` is not enough; warm DPDK setup must also refresh/verify `ldconfig` or RxTxApp can fail with exit 127 and missing `librte_*.so.26`.

Shell gotcha: in `setup_acceptance.sh` (`set -o pipefail`), avoid `producer | grep -q pattern` readiness probes; early `grep -q` exit can SIGPIPE the producer and make a true match look false. Capture output once or use non-early-exit matching.

Validation methods: log parsing, FPS check, MD5 per-frame integrity, EBU LIST compliance (optional)

Markers: `@pytest.mark.smoke`, `@pytest.mark.nightly`, `@pytest.mark.dual`, `@pytest.mark.ptp`

Root required. Depends on `mfd-*` Intel-internal packages for SSH/NIC automation.

For one-shot host preparation (build, hugepages, SSH, NFS, plugin builds, configs), call `.github/scripts/acceptance_setup.sh` (interactive, or `--auto` for scripted use) or the `mtl-acceptance-setup` MCP tools directly — no dedicated agent; the interactive script prompts for NFS/PF/EBU choices at zero token cost.
For invoking pytest itself and triaging failures, use `.github/instructions/mtl-acceptance-tests.instructions.md` — it auto-attaches when working under `tests/acceptance/`.

### RxTxApp (`tests/tools/RxTxApp/`)
Universal JSON-driven test vehicle. Max sessions: 180 video, 1024 audio, 180 ancillary (fast metadata included) (each direction).

JSON config directories: `loop_json/`, `audio_json/`, `native_af_xdp_json/`, `kernel_socket_json/`, `rss_json/`, `redundant_json/`

### Key Testing Gotchas
- DPDK can't reinit within a process → noctx pattern for isolated tests
- Add round-trip conversion tests for a new pixel format in `tests/unit/fmt/cvt_test.cpp`
- Fuzz harnesses are single-packet — multi-packet protocol bugs uncovered
- `--level` is removed: `--nic=<card>` selects the cases of the CI job of a card, `--pr` those of a pull request
