# Header Split Guide

## 1. Background

Header split is a hardware-based feature for RX memory copy offload. The NIC writes the headers of each packet into a small header buffer, and the pixels straight into the frame. The CPU does not copy the pixels.

Note: header split is experimental.

![RX header split](../png/hdr_split.svg)

See section 7 of [Performance](../performance/performance.md) for where header split helps and how to measure the gain.

There are two modes. `hdr_split_mode` in `struct mtl_init_params` selects one for all the header split queues.

| | `MTL_HDR_SPLIT_ST2110` (default) | `MTL_HDR_SPLIT_UDP` |
| --- | --- | --- |
| The NIC splits after | 128 bytes, behind the SRD headers | The UDP header |
| Frame | Contiguous pixels, no headers | Slots with the RTP headers, see section 4 |
| `st20p` converter | Yes, for frames in host memory | No |
| Frames in GPU memory | Yes, see [GPU memory](../features/gpu.md) | No |
| CPU copy per packet | The first 54 to 66 bytes of pixels | None |
| After a lost packet | The frame is incomplete, and sometimes the next one | The frame has a gap |

## 2. Use cases

Header split helps an application that reads the frame in the transport format and spends its CPU time on the payload copy.

* A recorder that writes the RFC 4175 data of many 1080p or 4K sessions to storage.
* A gateway or a forwarder that sends the received RFC 4175 data again with no change.
* A receiver of many 1080p59 sessions on few cores. On an E810 PF, one RX core received 32 sessions with header split and 16 sessions with the CPU copy, with no loss.
* A host that is bound by memory bandwidth. Header split removes the read of each packet from its mbuf.
* A host with no free DSA device. Header split removes the copy from the CPU and needs no DMA device.

An application that needs a contiguous frame, a `st20p` converter or a GPU uses `MTL_HDR_SPLIT_ST2110`. With `MTL_HDR_SPLIT_UDP`, the application must read each packet from its slot. See section 7.2 of [Performance](../performance/performance.md) for the other limits.

## 3. Requirements

* An E810 PF on the ice PMD. The port must support `RTE_ETH_RX_OFFLOAD_BUFFER_SPLIT`.
* IOVA as VA. The slots of a frame sit at the IOVA of the frame plus an offset.
* The ice bulk alloc RX path: `rx_free_thresh` is at least 32, smaller than `nb_rx_desc`, and divides `nb_rx_desc`. Else MTL drops the header split queues of the port.
* DPDK with the MTL patches in `patches/dpdk/${DPDK_VER}/`. Patch `0021-net-ice-fix-Rx-path-selection-for-per-queue-buffer-s.patch` is necessary: without it, the ice PMD selects a vector RX path for the split queue, and this path leaks payload mbufs.
* For `MTL_HDR_SPLIT_ST2110`, the default, also patch `0022-net-ice-support-buffer-split-by-length.patch`.
* `nb_rx_hdr_split_queues` in `struct mtl_init_params`, one queue for each header split session.
* Enough payload mbufs in each header split queue: `hdr_split_slots` in `struct mtl_init_params`. The default, 21600, holds a session of 4 frames of 1080p GPM_SL.

A session of `MTL_HDR_SPLIT_UDP` needs `(framebuff_cnt + 1) * packets per frame - 1` slots. With BPM and 3 frames, 1080p needs 16459 slots, 4K needs 65831 slots, and 8K needs 263315 slots. Set `hdr_split_slots` to the value of the largest session. With too few slots, `mt_hdr_split_bind()` fails with `-ENOSPC` and MTL does not create the session.

`MTL_HDR_SPLIT_ST2110` needs `framebuff_cnt * packets per frame` slots. `(framebuff_cnt - 2) * packets per frame` must be at least `nb_rx_desc + rx_free_thresh + 32 + rx_burst_size`, 2240 with the defaults. Else MTL does not create the session. Use 4 frames or more.

When an application sets `nb_rx_hdr_split_queues`, MTL adds its mempool driver to DPDK before `rte_eal_init()`. DPDK has 16 entries for mempool drivers, and a full shared DPDK build uses all of them. Then the DPDK driver that loads last does not register, and DPDK logs `Maximum number of mempool ops structs exceeded`.

The order of the plugin directory sets which driver that is. If it is `stack`, the default mempool driver of MTL, MTL logs an error.

Once one RX queue of a port splits, the ice PMD uses the scalar RX path for all the RX queues of that port.

With DPDK patch 0020 (26.07), ice changes a rate limit on the running port, also while a header split session runs. Without it, the change fails with `-EBUSY`, because ice stops and starts the port to commit it. The port then keeps rate limit pacing:

* A new TX session gets a queue only if a free queue has its rate already. Else it fails to create.
* A TX session whose training needs another rate, or TSC pacing, fails to create.
* When MTL replaces a TX queue after a fault, a TX session that gets no queue of its rate stops with `ST_EVENT_FATAL_ERROR`. A session with TSC pacing stops also if the first free queue has a rate.

Without the patch, create the TX sessions of the port before the header split sessions.

If an RX queue fails to give the frames back, the queue stays bound, and this lasts until the process exits.

## 4. Frame layout

This section is about `MTL_HDR_SPLIT_UDP`. The frame is slotted. Each packet has its own slot, and the slot keeps the RTP header and the SRD headers before the pixels. `ST20_RX_FLAG_HDR_SPLIT` in `include/st20_api.h` gives the stride of the slots, 1664 bytes by default.

The RX session calculates the slot size from the packing in `st20_rx_ops.packing` (`st20p_rx_ops.transport_packing`), so the TX side must send the same packing.

The NIC writes a slot again one lap later, also when the application still holds the frame.

With `MTL_HDR_SPLIT_ST2110`, the NIC skips a frame that the application holds. With the default descriptors and 1080p or larger, hold at most `framebuff_cnt - 2` frames. An outage can take one more frame for a moment, so hold one less to be safe. If no frame is free, no packet arrives until the application puts a frame back.

## 5. Run

Check the log to see if header split is enabled.

```text
MT: rv_init_options(0), hdr_split enabled in ops
MT: rv_init_hdr_split(0), frames (...), 17279 slots, pkt_len 1200 slot 1226 stride 1664, ...
```
