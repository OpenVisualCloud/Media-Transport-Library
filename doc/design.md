# Design Guide

## 1. Introduction

This section provides a detailed design concept of the Media Transport Library, offering an in-depth dive into the technology used.

Similar to other network processing libraries, it consists of a control plane and a data plane. In the data plane, a lockless design is adopted to achieve ultra-high performance.

![Software Stack](png/software_stack.svg)

## 2. Core management

MTL default uses busy polling, also known as busy-waiting or spinning, to achieve high data packet throughput and low latency. This technique constantly checks for new data packets to process rather than waiting for an interrupt. The polling thread is pinned to a single CPU core to prevent the thread from migrating between CPU cores.

Busy polling allows the application to detect and process packets as soon as they arrive, minimizing latency. It provides consistent and predictable packet processing times because there's no waiting time introduced by other scheduling mechanisms. It also avoids context switches between the kernel and user space, which can be costly in terms of CPU cycles.

The drawbacks is it can lead to 100% CPU usage because the cores are always active, checking for new work.

With this PMD design, it is expected that a CPU thread will always be utilized to 100%, even with only one stream active. In our configuration, one core can handle up to a maximum of 16 1080p transmission sessions, although the actual density may vary depending on the hardware configuration.

We provide an option `MTL_FLAG_TASKLET_SLEEP` that enables the sleep option for the PMD thread. However, take note that enabling this option may impact latency, as the CPU may enter a sleep state when there are no packets on the network. If you are utilizing the RxTxApp, it can be enable by `--tasklet_sleep` arguments.
Additionally, the `MTL_FLAG_TASKLET_THREAD` option is provided to disable pinning to a single CPU core, for cases where a pinned core is not feasible.

![Tasklet](png/tasklet.svg)

### 2.1. Tasklet design

To efficient utilize the pinned polling thread, MTL has developed asynchronous scheduler called tasklet. A tasklet is a small, lightweight function that runs in the context of the pinned polling thread and is scheduled by MTL scheduler. Tasklets are used for performing quick, non-blocking operations that can't go to sleep.
The operation of MTL's internal jobs is typically triggered by the availability of packets in the NIC's RX queue, space in the TX queue, or available data in the ring. Consequently, the tasklet design is highly suitable for these processes.
One primary advantage of using tasklets is that all tasklets associated with a single stream session are bound to one thread, allowing for more efficient use of the Last Level Cache (LLC) at different stages of processing.

### 2.2. Scheduler quota

A single scheduler (pinned polling thread) can have numerous tasklets registered. To manage the distribution of tasklets across schedulers, a 'quota' system has been implemented in each scheduler, indicating the total data traffic each core can handle.
Sessions will submit a request to the scheduler manager for a scheduler to manage their jobs. Upon receiving a request, the scheduler manager will assess whether the recent scheduler has enough quota to service this new request.
If not, a new scheduler will be created and allocated to the session for the upcoming tasklet registration. For further details, please refer to the scheduler source code in [here](../lib/src/mt_sch.c).

The performance of the setup can vary, so the data traffic quota for each scheduler is customizable by the application through the `data_quota_mbs_per_sch` parameter.

### 2.3. Session migrate

Additionally, MTL has introduced support for session migration with the `MTL_FLAG_TX_VIDEO_MIGRATE` and `MTL_FLAG_RX_VIDEO_MIGRATE` flags. This feature enables runtime CPU usage calculations. When the system detects that a scheduler is operating at 100% capacity, that overloaded scheduler will attempt to redistribute its last few sessions to other underutilized schedulers.
This migration capability adds flexibility to deployment, accommodating the often unpredictable capacity of a system.

### 2.4. Multi process support

MTL supports multi-process deployment through the use of SR-IOV. Each process operates with its own perspective on core usage, to prevent conflicts that arise when multiple processes attempt to use the same core, MTL utilizes a Manager service which ensures that each MTL instance is allocated a distinct and unused core.
Each instance sends a request to the Manager service, which in return assigns a free core to the instance. The Manager service is also responsible for detecting when an instance disconnects and will subsequently release the associated resources. For more details, please consult the [Manager guide](../manager/README.md)

If the background Manager service is not practical for your setup, there is a fallback method: managing the logical core (lcore) via shared memory. In this approach, all MTL instances loop through a shared memory structure to locate an unused core.
The instructions for this deprecated method can still be accessed in the [lcore Guide](performance/shm_lcore.md). However, we strongly advise against this method and recommend using the Manager service instead, as it has the capability to detect when any instance has been unexpectedly closed.

### 2.5. The tasklet API for application

Applications can also leverage the efficient tasklet framework. An important note is that the callback tasklet function cannot use any blocking methods, as the thread resource is shared among many tasklets. For more information, please refer to the [MTL scheduler API](../include/mtl_sch_api.h). Example usage is provided below:

```c
    mtl_sch_create
    mtl_sch_register_tasklet
    mtl_sch_start
    mtl_sch_stop
    mtl_sch_unregister_tasklet
    mtl_sch_free
```

### 2.6. Runtime session

The session creation and release APIs can be invoked at any time, even while the MTL instance is running.

The standard inital flow is like below:
```c
  /* init mtl instance */
  mtl_init
  /* create sessions before starting mtl instance */
  st20p_tx_create
  st20p_rx_create
  st30_tx_create
  st30_rx_create
  ...
  /* start mtl instance */
  mtl_start
  ...
```

MTL also supports session creation after the MTL instance has been started; therefore, the following workflow operates correctly as well.
```c
  /* init mtl instance */
  mtl_init
  /* start mtl instance */
  mtl_start
  /* create sessions after mtl instance started */
  st20p_tx_create
  st20p_rx_create
  st30_tx_create
  st30_rx_create
  ...
  /* free sessions before stoping mtl instance */
  st20p_tx_free
  st20p_rx_free
  st30_tx_free
  st30_rx_free
  ...
```

### 2.7. Manual assigned lcores

By default, the lcore resources for each MTL instance are automatically assigned by the manager service. However, in certain scenarios, applications may need to manage lcore usage directly.

Additionally, timing-sensitive applications may require the execution of workloads on isolated cores for improved accuracy. To facilitate this, the `struct mtl_init_params` includes a parameter named `lcores`. This parameter allows applications to specify a custom list of logical cores that the MTL can utilize.

For instructions on how to isolate CPU cores using the `isolcpus` kernel boot parameter, refer to the DPDK guide: [Using Linux Core Isolation to Reduce Context Switches](https://doc.dpdk.org/guides/linux_gsg/enable_func.html#using-linux-core-isolation-to-reduce-context-switches).

For user convenience, the built-in RxTxApp also offers a command-line option `--lcores <lcore list>` to enable users to customize their logical cores list.

When the application gives no `lcores`, MTL takes the list from the environment variable `MTL_LCORE_ARGUMENT`, for example `MTL_LCORE_ARGUMENT=10-15`. So the users of a shared host can each keep the MTL schedulers of any application on their own CPUs. The rules are:

- An `lcores` of the application has priority, and an empty variable is the same as no variable. The log line `dev_eal_corelist` gives the source.
- `mtl_init()` fails when the value is not a valid list, is too long, or names a CPU that the host does not have. MTL does not fall back to other CPUs.
- MTL first takes the CPUs of the list on the NUMA node of the port. Only a kernel port, such as `kernel:lo`, can get another CPU of the list, with a warning. For a DPDK port, the creation of the scheduler or the session then fails, and the log names the port and both nodes.
- The lowest lcore of the list is the DPDK main lcore, and no scheduler runs there. So 6 CPUs give 5 schedulers. For `lcores` of the application, the main lcore is CPU 0 or `main_lcore`.
- Processes that get the same list share it: MtlManager, or the shared memory map without it, gives each lcore to one process at a time. When no lcore is free, the creation of the scheduler or the session fails with `no available lcore`. Processes never share an lcore for schedulers.
- The variable does not limit the threads that are not lcores, such as the threads of the application and the schedulers of `MTL_FLAG_TASKLET_THREAD`. Set the CPU affinity of the process for them.

An lcore ID is the CPU ID it runs on, in the list, in the logs, in MtlManager and in `LcoreMgr --info`: lcore 130 is CPU 130.
Processes that list different CPUs never share an lcore.
The DPDK of `script/mtl_build_dpdk.sh` numbers every CPU of the host (see [Build DPDK by Hand](getting_started/build_advanced.md#2-build-dpdk-by-hand)).
If the host has more CPUs than `RTE_MAX_LCORE` of the DPDK, MTL passes `--remap-lcore-ids` and logs a warning: each process then numbers its CPUs from 0, so processes on different CPUs can claim the same lcore; rebuild DPDK with a larger `DPDK_MAX_LCORES`.
MTL 26.09 and earlier number lcores differently: do not run them on the same host (see the [lcore Guide](performance/shm_lcore.md)).

The DPDK `@` syntax, for example `1@130`, sets an lcore ID that is not the CPU ID. MTL claims lcores by ID, so give each process IDs that no other process uses.

### 2.8. CPU Core Isolation

For timing-sensitive workloads and improved performance predictability, isolating CPU cores from the general scheduler can significantly reduce context switches and jitter. This is particularly beneficial when running MTL with dedicated cores.

To isolate CPU cores at boot time, use the `isolcpus` kernel boot parameter. For detailed instructions covering static isolation, dynamic cpuset-based isolation, kernel prerequisites, and verification steps, refer to the [CPU Isolation Guide](performance/isolation.md). For additional background, see also the [DPDK Linux Getting Started Guide - Using Linux Core Isolation to Reduce Context Switches](https://doc.dpdk.org/guides/linux_gsg/enable_func.html#using-linux-core-isolation-to-reduce-context-switches).

Once cores are isolated, you can manually assign them to MTL instances using the `lcores` parameter in `struct mtl_init_params` (see §2.7), or via the RxTxApp `--lcores` command-line option. This ensures MTL tasks run with minimal interference from other system processes.


## 3. Memory management

### 3.1. Huge Page

MTL utilizes hugepages for performance optimization when processing packets at high speed.

* Reduced TLB (Translation Lookaside Buffer) Misses. By using larger page sizes, more physical memory can be addressed with fewer entries in the TLB. Fewer TLB misses mean fewer CPU cycles are spent on memory address translation, which leads to better performance.
* Improved Cache Usage. Contiguous Physical Memory. And the physical memory is contiguous, which is beneficial for I/O operations and can improve DMA (Direct Memory Access) from devices that are used in high-speed packet processing.
* Avoiding Page Faults. With hugepages, more data can be kept in the CPU cache because of the reduced page overhead. This can lead to better cache utilization, reduced cache misses, and faster access to the data needed for packet processing.

HugePages come in two sizes: 2MB and 1GB. MTL recommends using the 2MB pages because they are easier to configure in the system; typically, 1GB pages require many additional settings in the OS. Moreover, according to our performance measurements, the benefits provided by 2MB pages are sufficient.
The hugepages size is dependent on the workloads you wish to execute on the system, usually a 2G huge page is a good start point, consider increasing the value if memory allocation failures occur during runtime.

### 3.2. Memory API

In MTL, memory management is directly handled through DPDK's memory-related APIs, including mempool and mbuf. In fact, all internal data objects are constructed based on mbuf/mempool to ensure efficient lifecycle management.

### 3.3. Public Memory API for application usage

Applications can allocate hugepage memory through the following public APIs:

```c
  mtl_hp_malloc
  mtl_hp_zmalloc
  mtl_hp_free
  mtl_hp_virt2iova
```

## 4. Data path

### 4.1. Backend layer

The library incorporates a virtual data path backend layer, designed to abstract various NIC implementation and provide a unified packet TX/RX interface to the upper network layer. It currently supports three types of NIC devices:

* DPDK Poll-Mode Drivers (PMDs): These drivers fully bypass the kernel's networking stack, utilizing the 'DPDK poll mode' driver.
* Native Linux Kernel Network Socket Stack: This option supports the full range of kernel ecosystems. Related code can be found from [mt_dp_socket.c](../lib/src/datapath/mt_dp_socket.c)
* AF_XDP with eBPF filter: AF_XDP represents a significant advancement in the Linux networking stack, striking a balance between raw performance and integration with the kernel's networking ecosystem. Please refer to [XDP Guide](experimental/xdp.md) for detail.

MTL selects the backend NIC based on input from the application. Users should specify both of the following parameters in `struct mtl_init_params`, the port name should follow the format described below, and the pmd type can be fetched using `mtl_pmd_by_port_name`.

```c
  /**
   *  MTL_PMD_DPDK_USER. Use PCIE BDF port, ex: 0000:af:01.0.
   *  MTL_PMD_KERNEL_SOCKET. Use kernel + ifname, ex: kernel:enp175s0f0.
   *  MTL_PMD_NATIVE_AF_XDP. Use native_af_xdp + ifname, ex: native_af_xdp:enp175s0f0.
   */
  char port[MTL_PORT_MAX][MTL_PORT_MAX_LEN];
  enum mtl_pmd_type pmd[MTL_PORT_MAX];
```

### 4.2. Queue Manager

The library incorporates a queue manager layer, designed to abstract various queue implementation. Please refer to [code](../lib/src/datapath/mt_queue.c) for details.

#### 4.2.1. TX

For transmitting (TX) data, there are two queue modes available:

Dedicated Mode: In this mode, each session exclusively occupies one TX queue resource.

Shared Mode: In contrast, shared mode allows multiple sessions to utilize the same TX queue. To ensure there is no conflict in the packet output path, a spin lock is employed. While this mode enables more efficient use of resources by sharing them, there can be a performance trade-off due to the overhead of acquiring and releasing the lock.
The TX queue shared mode is enabled by `MTL_FLAG_SHARED_TX_QUEUE` flag. Please refer to [code](../lib/src/datapath/mt_shared_queue.c) for details. It paces with TSC; asking for another pacing way with it fails `mtl_init`.

#### 4.2.2. RX

For RX data, there are three queue modes available:

Dedicated Mode: each session is assigned a unique RX queue. Flow Director is utilized to filter and steer the incoming packets to the correct RX queue based on criteria such as IP address, port, protocol, or a combination of these.

Shared Mode: allows multiple sessions to utilize the same RX queue. Each session will configure its own set of Flow Director rules to identify its specific traffic. However, all these rules will direct the corresponding packets to the same shared RX queue. Software will dispatch the packet to each session during the process of received packet for each queue.
The RX queue shared mode is enabled by `MTL_FLAG_SHARED_RX_QUEUE` flag. Please refer to [code](../lib/src/datapath/mt_shared_queue.c) for details.

RSS mode: Not all NICs support Flow Director. For those that don't, we employs Receive Side Scaling (RSS) to enable the efficient distribution of network receive processing across multiple queues. This is based on a hash calculated from fields in packet headers, such as source and destination IP addresses, and port numbers.
Please refer to [code](../lib/src/datapath/mt_shared_rss.c) for details.

#### 4.2.3. Queues resource allocated

The `mtl_init_params` structure offers two configuration options: `tx_queues_cnt` and `rx_queues_cnt`, which specify the number of transmit and receive queues, respectively, that MTL should use for an instance.
The number of queues typically depends on the anticipated number of sessions to be created, with each video session usually requiring one dedicated queue for packet transmission and reception over the network.

If the requested number of queues exceeds the maximum allowed by the hardware resources, then only the maximum permissible number of queues will be created.

### 4.3. ST2110 TX

After receiving a frame from an application, MTL constructs a network packet from the frame in accordance with RFC 4175 <https://datatracker.ietf.org/doc/rfc4175/> and ST2110-21 timing requirement.
The lesson [How a Video Session Works](development/video_session.md) follows one video frame through the TX and RX session code.

#### 4.3.1. Zero Copy Packet Build

Most modern Network Interface Cards (NICs) support a multi-buffer descriptor feature, enabling the programming of the NIC to dispatch a packet to the network from multiple data segments. The MTL utilizes this capability to achieve zero-copy transmission when a DPDK Poll Mode Driver (PMD) is utilized, thereby delivering unparalleled performance.
In one typical setup, capable of sending approximately 50 Gbps (equivalent to 16 streams of 1080p YUV422 at 10-bit color depth and 59.94 fps) requires only a single core.

During the packet construction process, only the RTP header is regenerated to represent the packet position within a frame. The video data is carried in the second segment of an mbuf, which directly points to the original frame.

A zero-copy frame stays in use until the NIC has sent the last packet that points into it.
On a port with the 2048-descriptor default queue (see [4.3.2](#432-st2110-21-pacing)), every TX burst frees the packets the NIC has sent, and a session asks the application for a new frame only once its earlier frames are back, so two frame buffers keep zero copy.
Elsewhere (other ports, RTCP retransmission, or fewer than 32 packets a frame) a packet is freed only about one TX queue later, and a session whose other frame buffers do not cover the queue copies its frames instead.
With RTCP on that port the retransmit ring keeps the last 2048 packets, so on 2 frame buffers 720p and 1080i copy; set `nb_tx_desc` to 512, or use 3 frame buffers, to keep them zero copy.
More frame buffers (`framebuff_cnt`) keep it zero copy.

Note that if the currently used NIC does not support the multi-buffer feature, the MTL will need to copy the video frame into the descriptor, resulting in a loss of performance.

![TX Zero Copy](png/tx_zero_copy.svg)

#### 4.3.2. ST2110-21 pacing

The specific standard ST2110-21 deals with the traffic shaping and delivery timing of uncompressed video. It defines how the video data packets should be paced over the network to maintain consistent timing and bandwidth utilization.

Due to the stringent timing requirements at the microsecond level, existing solutions are primarily built on hardware implementations, which introduce significant dependencies not conducive to cloud-native deployments. The MTL adopts a software-based approach, embracing cloud-native concepts.
MTL addresses this challenge by leveraging the NIC's rate-limiting features along with a software algorithm. This combination has successfully passed numerous third-party interoperability verifications.

The default NIC TX queue depth (`nb_tx_desc`) is 2048 descriptors on a rate-limited (RL, TSN, or AUTO with the iavf/ice TM) port whose iavf or ice driver frees the sent packets every burst, DPDK 26.07 or later, without a shared TX queue or a user `nb_tx_desc`.
Only such a port has the library free the sent packets as each burst leaves and size its TX pools from what that queue keeps.
Every other port keeps 512, and its queue holds what it sent until the slots are reused, as in earlier releases. MTL always keeps the queue full from the tasklet engine. While the scheduler thread is off its CPU, the NIC keeps sending only what is queued, so the queue depth in time is the jitter MTL tolerates within a frame.
A zero-copy video packet takes 2 descriptors (header and payload), so the 2048-descriptor queue holds 1024 packets: ~4.0 ms at 1080p59.94, more than the time slice a busy CPU gives another runnable task (~3 ms). Longer stalls leave a gap on the wire and the receiver's VRX underflows.
For a 4K 60fps session one packet time is ~1 µs, so 2048 descriptors cover ~1 ms. If you observe packet timing jitter, raise `nb_tx_desc`, up to the driver maximum (8160 for iavf); on an RL port a user `nb_tx_desc` turns off the reclaim of [RL Pacing](performance/rl_pacing.md#19-reclaim-and-catch-up).
A deeper queue does not move the packets on the wire, but each frame is queued, and taken from the application, that much earlier.
It also takes more hugepage memory for the TX mbuf pools, and where packets are freed only a queue later (see [4.3.1](#431-zero-copy-packet-build)) a format with few packets per frame and few frame buffers falls back from zero copy to copy mode.

The start of each frame has its own, shorter tolerance. With the rate limiter, the library starts sending padding packets a short time before a frame's scheduled first-packet time, so that the NIC shaper releases the first packet on time (see [8.2](#82-rtp-timestamps-of-paced-video)).
That time is 80% of the ST 2110-21 TR_OFFSET, but at most 128 packet times.
If the scheduler first reaches the frame inside that window, the library still has the NIC time the first packet where enough padding fits before it, and otherwise holds it for the CPU to send just after its scheduled time ([RL Pacing 17](performance/rl_pacing.md#17-late-entry-and-the-tail)).
A scheduler that reaches the frame past its scheduled time leaves the first packet late by how far past it reaches.
The frame-start tolerance below applies when the port has a pad plan (see [8.2](#82-rtp-timestamps-of-paced-video)); without one, the library holds the first packet until its scheduled time, so any scheduler delay at the frame start makes it late.

| Format | One packet time | Frame-start tolerance | Frame tolerance at 2048 descriptors |
|---|---|---|---|
| 1080p29.97 | ~7.8 µs | ~1.0 ms | ~8.0 ms |
| 1080p59.94 | ~3.9 µs | ~0.5 ms | ~4.0 ms |
| 1080p119.88 | ~1.9 µs | ~0.25 ms | ~2.0 ms |
| 2160p59.94 | ~1.0 µs | ~0.12 ms | ~1.0 ms |

The frame-start tolerance cannot exceed the idle time ST 2110-21 leaves between two frames: about 4% of the frame time for gapped senders.
MTL sends every ST 2110-20 stream with the gapped schedule. `ST21_PACING_LINEAR` is not implemented for TX.

> **Tip:** Isolating CPU cores significantly reduces scheduler jitter, lowering the need for large queue depths. See the [CPU Isolation Guide](performance/isolation.md) for setup instructions.

In the case that the rate-limiting feature is unavailable, TSC (Timestamp Counter) based software pacing is provided as a fallback option.

Only `ST21_TX_PACING_WAY_AUTO` falls back. A `pacing` the application asks for in `mtl_init_params` is never replaced; when MTL cannot pace that way, `mtl_init` or the session creation fails with an error, for example:

- RL on ST22 frames, whose packets vary in size, or RL whose queue rate or rate-limiter training fails, as training can for SD formats on a VF, or for 1080p30/60 4:2:2 10-bit GPM_SL on E830 and E835. A driver can clear the port's rate limiter when a queue rate fails, so later RL sessions on that port may fail too, until `mtl_uninit`.
- PTP on the default system time, with no PTP source: enable `MTL_FLAG_PTP_ENABLE` (`--ptp`) or set `ptp_get_time_fn`, which can read a clock that phc2sys disciplines, and do not set `MTL_FLAG_PTP_SOURCE_TSC`.
- `ST30_TX_PACING_WAY_RL` audio at a packet time of 2 ms or more.

How MTL uses the E810/E830 rate limiter to pace the packets, and to launch each frame's first packet on time, is described in [RL Pacing](performance/rl_pacing.md).

![TX Pacing](png/tx_pacing.svg)

#### 4.3.3. TSN launch-time pacing

TSN launch-time pacing (`--pacing_way tsn` / `ST21_TX_PACING_WAY_TSN`) offloads packet pacing to the NIC: MTL stamps each packet with a launch time and the NIC releases it once its internal clock (the PHC) reaches that timestamp. This has three requirements, all checked at `mtl_init`:

- The NIC must be an Intel® E830 Series Ethernet Adapter. E810 lacks the TxPP launch-time hardware engine, so it never advertises the `RTE_ETH_TX_OFFLOAD_SEND_ON_TIMESTAMP` capability.
- The port must be a PF (Physical Function), whose hardware timesync starts. VFs do not support the hardware timesync feature, so there is no HW PHC to compare the launch time against; a PF whose timesync does not start, for example when its PHC cannot be read, fails `mtl_init` too, rather than run PTP on software time.
- The built-in PTP service must be enabled (`--ptp` / `MTL_FLAG_PTP_ENABLE`), and not forced to the TSC source (`MTL_FLAG_PTP_SOURCE_TSC`). The packet launch time is only meaningful if it is expressed in the same, PHC-synced clock domain the NIC compares it against. See [PTP Guide](features/ptp.md) for how to enable it.

A port with no `tx_queues_cnt`, in an instance without the deprecated, instance-wide `tx_sessions_cnt_max`, paces with TSC instead and needs none of these, so an RX-only VF can sit beside a TSN TX PF. A video TX session on such a port fails to create rather than pace TSC, and an instance in which no port requests a TX queue fails `mtl_init`.

### 4.4. ST2110 RX

The RX (Receive) packet classification in MTL includes two types: Flow Director and RSS (Receive Side Scaling). Flow Director is preferred if the NIC is capable, as it can directly feed the desired packet into the RX session packet handling function.
Once the packet is received and validated as legitimate, the RX session will copy the payload to the frame and notify the application if it is the last packet.

#### 4.4.1. RX DMA offload

The process of copying data between packets and frames consumes a significant amount of CPU resources. MTL can be configured to use DMA to offload this copy operation, thereby enhancing performance. For detailed usage instructions, please refer to [DMA Guide](features/dma.md)

![RX DMA Offload](png/rx_dma_offload.svg)

## 5. Control path

For the DPDK Poll Mode Driver backend, given its nature of fully bypassing the kernel, it is necessary to implement specific control protocols within MTL.

### 5.1. ARP

Address Resolution Protocol is a communication protocol used for discovering the link layer address, such as a MAC address, associated with a given internet layer address, typically an IPv4 address. This mapping is critical for local area network communication. The code can be found in [mt_arp.c](../lib/src/mt_arp.c)

### 5.2. IGMP

The internet Group Management Protocol is a communication protocol used by hosts and adjacent routers on IPv4 networks to establish multicast group memberships. IGMP is used for managing the membership of internet Protocol multicast groups and is an integral part of the IP multicast specification. MTL support the IGMPv3 version. The code can be found in [mt_mcast.c](../lib/src/mt_mcast.c)

### 5.3. DHCP

Dynamic Host Configuration Protocol is a network management protocol used on IP networks whereby a DHCP server dynamically assigns an IP address and other network configuration parameters to each device on a network, so they can communicate with other IP networks.
DHCP allows devices known as clients to get an IP address automatically, reducing the need for a network administrator or a user to manually assign IP addresses to all networked devices.

The DHCP option is disabled by default, enable it by setting `net_proto` in `struct mtl_init_params` to `MTL_PROTO_DHCP`.

The code implementation can be found in [mt_dhcp.c](../lib/src/mt_dhcp.c).

### 5.4. PTP

Precision Time Protocol, also known as IEEE 1588, is designed for accurate clock synchronization between devices on a network. PTP is capable of clock accuracy in the sub-microsecond range, making it ideal for systems where precise timekeeping is vital. PTP uses a master-slave architecture for time synchronization.
Typically, a PTP grandmaster is deployed within the network, and clients synchronize with it using tools like ptp4l.

MTL supports two type of PTP client settings, the built-in PTP client implementation inside MTL or using an external PTP time source.

#### 5.4.1. Built-in PTP

This project includes a built-in support for the PTP client protocol, which is also based on the hardware offload timesync feature. This combination allows for achieving a PTP time clock source with an accuracy of approximately 30ns.

To enable this feature in the RxTxApp sample application, use the `--ptp` argument. The control for the built-in PTP feature is the `MTL_FLAG_PTP_ENABLE` flag in the `mtl_init_params` structure.

Note: Currently, the VF (Virtual Function) does not support the hardware timesync feature. Therefore, for VF deployment, the timestamp of the transmitted (TX) and received (RX) packets is read from the CPU TSC (TimeStamp Counter) instead. In this case, it is not possible to obtain a stable delta in the PTP adjustment, and the maximum accuracy achieved will be up to 1us.

Applications can set a `ptp_sync_notify` callback within `mtl_init_params` to receive notifications whenever MTL's built-in Precision Time Protocol (PTP) synchronizes with a PTP grandmaster. This feature is typically utilized to align the MTL's built-in PTP time with the local system time.

Additionally, MTL exports two APIs: `mtl_ptp_read_time` and `mtl_ptp_read_time_raw`, which enable applications to retrieve the current built-in PTP time. The primary difference is that `mtl_ptp_read_time_raw` accesses the NIC's memory-mapped I/O (MMIO) registers directly, providing the most accurate time at the expense of increased CPU usage due to the MMIO read operation.
In contrast, `mtl_ptp_read_time` returns the cached software time, avoiding hardware overhead.

#### 5.4.2. Customized PTP time source by Application

Some setups may utilize external tools, such as `ptp4l`, for synchronization with a grandmaster clock. MTL provides an option `ptp_get_time_fn` within `struct mtl_init_params`, allowing applications to customize the PTP time source. In this mode, whenever MTL requires a PTP time, it will invoke this function to acquire the actual PTP time.
Consequently, it is the application's responsibility to retrieve the time from the PTP client configuration.

#### 5.4.3. 37 seconds offset between UTC and TAI time

There's actually a difference of 37 seconds between Coordinated Universal Time (UTC) and International Atomic Time (TAI). This discrepancy is due to the number of leap seconds that have been added to UTC to keep it synchronized with Earth's rotation, which is gradually slowing down.

It is possible to observe a 37-second offset in some third-party timing equipment using MTL in conjunction with external PTP4L. This is typically caused by the time difference between Coordinated Universal Time (UTC) and International Atomic Time (TAI).
While PTP grandmasters disseminate the offset in their announce messages, this offset is not always accurately passed to the `ptp_get_time_fn` function. The RxTxApp provides a `--utc_offset` option, with a default value of 37 seconds, to compensate for this discrepancy. Consider adjusting the offset if you encounter similar issues.

## 6. ST2110 API

This guide tells how MTL works inside. How a program uses it is in guides of their own:

| API | Header | Guide |
| --- | --- | --- |
| **Session API**, for new programs: all media with the same calls. Still marked experimental | `mtl_session.h` | [Session API](guide/README.md) |
| Old API, pipeline: whole frames | `st_pipeline_api.h`, `st30_pipeline_api.h`, `st40_pipeline_api.h` | [Pipeline API](old_api/pipeline.md) |
| Old API, session level: callbacks, slices, RTP packets | `st20_api.h`, `st30_api.h`, `st40_api.h` | [Session-level API](old_api/session_level.md) |

> **Deprecation notice:** the old API will be deprecated in the next release. Use the [session API](guide/README.md) for new programs. [How to move](guide/from_old_api.md) an old program.

The session API is a layer on the code of the pipelines: `lib/src/st2110/pipeline/st_session.c`. The pipelines are a layer on the sessions of `lib/src/st2110/`.

Comments in the code name sections that were here:

| Section | Now |
| --- | --- |
| 6.1, 6.2, 6.4.2 | [Session-level API](old_api/session_level.md) |
| 6.3, 6.4.1 | [Pipeline API](old_api/pipeline.md) |
| 6.5 Redundancy | [2022-7 redundant support](old_api/options.md#2022-7-redundant-support) |
| 6.6, 6.17 Interlaced | [Interlaced support](old_api/options.md#interlaced-support) |
| 6.7 to 6.13 | [Options](old_api/options.md) |
| 6.16 RX Timing Parser | [RX Timing Parser](old_api/options.md#rx-timing-parser) |

## 7. Misc

### 7.1. Logging

By default, MTL uses the DPDK `RTE_LOG` for outputting logs.

Log levels are governed by the `enum mtl_log_level` definition. During the initialization stage, the log level can be customized using the `enum mtl_log_level log_level;` field within the `struct mtl_init_params`. Additionally, the log level can be altered at runtime using the `mtl_set_log_level` and `mtl_get_log_level` APIs.

To save the `RTE_LOG` output to a file, please use the `mtl_openlog_stream` API with a pointer to a `FILE*` as an argument.

MTL logging includes a timestamp prefix with each output to indicate the timing with second-level accuracy. If millisecond-level accuracy is required, use the `mtl_set_log_prefix_formatter` function to define a custom prefix. Below is an example of a user-defined prefix formatter that includes milliseconds:

```c
static void log_prefix_time_ms(char* buf, size_t sz) {
  struct timespec ts;
  struct tm tm;
  char time_s_buf[64];

  clock_gettime(CLOCK_REALTIME, &ts);
  localtime_r(&ts.tv_sec, &tm);
  strftime(time_s_buf, sizeof(time_s_buf), "%Y-%m-%d %H:%M:%S", &tm);
  snprintf(buf, sz, "%s.%u, ", time_s_buf, (uint32_t)(ts.tv_nsec / NS_PER_MS));
}
```

Applications can register a custom log printer by utilizing the `mtl_set_log_printer` API. This ensures that whenever MTL requires logging, the specified callback function is executed. Below is an example of a callback implementation; note that a variadic argument list is passed using `va_list`, and `vprintf` is utilized to handle the logging:

```c
static void log_user_printer(enum mtl_log_level level, const char* format, ...) {
  MTL_MAY_UNUSED(level);
  va_list args;

  /* Init variadic argument list */
  va_start(args, format);
  /* Use vprintf to pass the variadic arguments to printf */
  vprintf(format, args);
  /* End variadic argument list */
  va_end(args);
}
```

In a production system, the `enum mtl_log_level` is set to the `MTL_LOG_LEVEL_ERR` usually, in this cast USDT probes can be used to fetching the logging, for details see [usdt](debugging/usdt.md) doc, `#### 2.1.1 log_msg USDT` part.

### 7.2. USDT

MTL offer eBPF based User Statically-Defined Tracing (USDT) support to monitor status or issues tracking in a production system, for details see [usdt](debugging/usdt.md) doc.

## 8. Known Issues

### 8.1. Xeon 6 (Granite Rapids) `isolcpus` not fully respected

On Intel Xeon 6 CPUs (GNR), the `isolcpus` kernel parameter may not be fully respected due to a kernel bug in CPU topology handling. Isolated cores can still receive work from the scheduler, undermining latency-sensitive workloads.

This is fixed in kernel 6.19 by the following patch: [sched/fair: Fix imbalance overflow for SD_NUMA domain](https://kernel.googlesource.com/pub/scm/linux/kernel/git/sudeep.holla/linux/+/4d6dd05d07d00bc3bd91183dab4d75caa8018db9). If running an older kernel on GNR, consider backporting this fix, upgrading your kernel, or using `taskset` as a workaround for pinning threads to specific cores.

### 8.2. RTP timestamps of paced video

By default the RTP timestamp of a video frame is the scheduled transmission time of its first packet, `epoch + TR_OFFSET - VRX × TRS` (`tv_transmission_start_time()` in `st_tx_video_priv.h`), rounded to the media clock.
It is the scheduled time, not a measured wire time; no separate latency compensation is applied to the RTP timestamp.
With the rate limiter, if the library knows the port's shaper, it has the NIC start the first packet at that time: shortly before it, the library queues padding the NIC shaper finishes draining at the scheduled time, then queues the first packet behind it.
It knows the shaper when it measured (trained) the port's pad interval and knows its burst bucket: 2 KB for a VF on the out-of-tree ice driver MTL requires for rate limiting, or the `rl_burst_size` set for a DPDK-driven ice PF.
The window must also fit half the TX ring and hold the last-burst padding. SD formats have no such plan: their 8-packet window holds too few pads ([RL Pacing 8](performance/rl_pacing.md#8-ports-without-a-plan)).
The first packet then is not sent before the scheduled time, provided the padding is queued before it, so the load of the TX scheduler does not move it.
The model puts the first packet one aim after the scheduled time (0.75 µs at 1080p59.94, so that the shaper's token grid never sends it early), within one 8-byte step: the library cuts 64 bytes from some of the last padding packets and 8 bytes from the next ones, so the padding drains within one 8-byte step of it, never before.
Measured on E830 VF against the scheduled time, the first packet arrives 1.4 to 6.1 µs late at 1080p25/50/60/59.94, 720p59.94 and 2160p59.94, never early: later than the model by what it leaves out, the CPU gaps under 2 µs, the NIC's descriptor fetch, the wire and the arbitration between queues ([RL Pacing 12](performance/rl_pacing.md#12-the-shaper-model)).
Those streams had packets of 1322 bytes. On an E830 or E835 from NVM 2.x, streams of 1132 to 1262 byte packets sent the first packet up to 10 µs before the scheduled time: that shaper sends packets shorter than about 1280 bytes in pairs, up to two packets ahead of the model.
So no padding packet ahead of the first packet is shorter than 1292 bytes, the shortest size it never paired: the uncut ones are 1356 bytes or the video packet's size if that is longer, and the cut ones at most 64 bytes shorter ([RL Pacing 12](performance/rl_pacing.md#12-the-shaper-model)).
Where the warm-up window is too short for padding that long, as for video packets of a few hundred bytes, the first packet is held until the scheduled time instead.
A tasklet stall between two padding bursts that ends before the scheduled time only shrinks the rest of the padding.
A stall inside a burst (an interrupt or a preemption) can delay its doorbell by an unknown time.
If the padding already queued does not cover it and the burst returns more than 2 µs late (a stall), the library compares the delay with the port's limit.
The limit is 4 µs, the TX share of the 0 to +10 µs launch bound, less what the shaper's token grid and the trim can add, and no more than the VRX check's budget allows: 0.9 µs at 720p59.94, 2.5 µs at 1080p59.94, 3.6 µs at 2160p59.94 ([RL Pacing 15](performance/rl_pacing.md#15-the-limit)).
Within the limit the library keeps the plan: the first packet still goes behind the padding in the same visit, and leaves at most 4 µs after its scheduled time.
Past the limit it queues nothing more. Once the stalled padding has certainly drained and the bucket refilled, a later visit pre-arms again, and the first packet leaves as on a frame without a stall. The first padding burst into an idle shaper, the anchor, has only a few pads (5 at 1080p59.94), so that wait is short ([RL Pacing 6](performance/rl_pacing.md#6-the-anchor)).
If too little of the window is left to pre-arm again, the library holds the first packet until the scheduled time, as without a known shaper. A delay of 2 µs or less is not a stall and can delay the first packet by up to its length.
A held first packet leaves at the first release scan after its scheduled time: a short check the transmitter runs before every session visit and once after the last, so the packet waits only for the visit or tasklet in progress, not for its session's next visit ([RL Pacing 18](performance/rl_pacing.md#18-hold-and-the-release-scans)). The NIC and the clocks add the rest.

```mermaid
sequenceDiagram
    participant T as TX tasklet
    participant N as NIC queue and shaper
    participant W as Wire
    Note over T: up to 128 packet intervals before the scheduled time
    loop bursts of up to 32 padding packets
        T->>N: padding
        N->>W: padding, at the session rate
    end
    alt every burst returns in time
        T->>N: first packet, behind the padding
        N->>W: first packet, as the padding ends: at the scheduled time
    else a burst returns more than 2 µs late, within the limit
        Note over T: keeps the padding, counts stat_trans_recalculate_warmup
        T->>N: first packet, behind the padding, in the same visit
        N->>W: first packet, at most 4 µs after the scheduled time
    else later than the limit (interrupt, preemption), time left to pre-arm again
        Note over T: sends no more padding, counts stat_trans_recalculate_warmup
        T->>N: once the padding drained: padding again, then the first packet
        N->>W: first packet, as the padding ends: at the scheduled time
    else later than the limit, no time left
        Note over T: holds the first packet
        T->>N: first packet, at the first release scan after the scheduled time
        N->>W: first packet
    end
```

A stall inside a padding burst comes from the CPU of the TX scheduler:

| Sign | Cause | Remedy |
|---|---|---|
| `stat_trans_recalculate_warmup` grows, at integer frame rates often on the same frame of a cycle | The kernel timer tick (1 ms, 2-10 µs long) runs inside a burst, at fixed phases of a whole-ms frame grid: every frame at 50p, one in 3 at 60p; at 59.94p it drifts and rarely does. | Stop the tick on the scheduler cores: `nohz_full` or `isolcpus=…,nohz` ([CPU Isolation Guide](performance/isolation.md)) |
| Single frames late by tens to hundreds of µs; with ST 2022-7 on one leg only, as each leg pads on its own | The scheduler thread is preempted past the scheduled time, for example by a `kworker` | Isolate the scheduler cores |

Measured on E830 VF TX at 1080p25 to 1080p120 and 2160p60, with and without redundancy, the minimum first-packet latency was 1.0 µs or more.
Without a known shaper, for example with a user-set pad interval, the library pads one packet per interval and holds the first packet until the scheduled time, so a busy scheduler can send it late.
With ST20 user metadata, the metadata packet goes out when the first packet is queued, so up to the warm-up time (at most 128 packet intervals) before it.

Applications that need RTP timestamps aligned to exact epoch boundaries (N × T_FRAME) should enable `ST20_TX_FLAG_RTP_TIMESTAMP_EPOCH`. This flag derives the RTP timestamp from the frame's epoch count rather than from the pacing cursor, producing timestamps that land precisely on N × T_FRAME points. This is required for compliance with SMPTE ST 2110-20 §7.6.3,
which states that for synthetic or storage-playback video the RTP timestamp of a frame should represent a point in time of N × T_FRAME and shall not deviate by more than ±T_FRAME from the most recent such point.

### 8.3. eBPF/XDP and DPDK Version Compatibility

MTL there are known build compatibility constraints between AF_XDP - DPDK versions and OS releases:

**Ubuntu 22.04:**
- The last DPDK version that successfully builds with eBPF/XDP on Ubuntu 22.04 is **25.11**.
- DPDK 26.03 and newer introduce build failures when compiling xdp-tools/libbpf on Ubuntu 22.04 due to toolchain and kernel header incompatibilities.
- The `docker/ubuntu.dockerfile` (Ubuntu 22.04) therefore ships **without** eBPF/XDP support.
**Ubuntu 24.04 / Rocky Linux 9:** have no such limitation. eBPF/XDP builds cleanly with DPDK 26.03+.
Use `docker/ubuntu24.dockerfile` or `docker/rocky.dockerfile` for AF_XDP support.

**Workaround for Ubuntu 22.04 users who need AF_XDP:**
- Pin DPDK to version 25.11 (set `DPDK_VER=25.11` in `versions.env`) and use the matching patch set under `patches/dpdk/25.11/`.
- Alternatively, upgrade to Ubuntu 24.04 or Rocky Linux 9.

