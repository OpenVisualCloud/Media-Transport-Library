# GPU Memory for RX Frames

## 1. Overview

A `st20p` RX session can put its frames in GPU memory. A GPU kernel then reads the frame, and the application does not copy it. `include/mtl_gpu_api.h` gives the GPU functions, on oneAPI Level Zero.

There are two ways:

| | Shared memory | NIC to GPU memory |
| --- | --- | --- |
| Writes the pixels | The CPU | The NIC |
| Allocates the frames | `mtl_gpu_malloc_shared()` | `mtl_gpu_malloc_device()` |
| NIC | All | E810 PF with header split |
| Session flags | `ST20P_RX_FLAG_USE_GPU_DIRECT_FRAMEBUFFERS` | The same flag and `ST20P_RX_FLAG_HDR_SPLIT` |

MTL allocates the frames in both ways. There is no GPU memory for TX frames.

## 2. Build

Install the GPU driver, the Level Zero loader and its development files. Make sure that pkg-config finds Level Zero, then build MTL:

```bash
pkg-config --modversion level-zero
./build.sh
```

If pkg-config does not find `level-zero`, MTL builds without it. Then `mtl_gpu_init()` returns NULL.

## 3. Open the GPU

`mtl_gpu_list()` logs the driver index and the device index of each GPU.

```c
#include <mtl/mtl_gpu_api.h>

mtl_gpu_handle gpu = mtl_gpu_init(driver_index, device_index);
```

Create the kernels in the context of `mtl_gpu_ze_context()`. `mtl_gpu_device_ptr()` changes the address of a frame, `st_frame.addr[0]`, to the address for a kernel.

Free each session before you call `mtl_gpu_uninit()`.

## 4. Shared memory

The CPU copies each packet to the frame. The GPU driver moves the frame to the GPU when a kernel reads it. The CPU and the GPU use the same address.

```c
ops.transport_fmt = ST20_FMT_YUV_422_10BIT;
ops.output_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
ops.flags |= ST20P_RX_FLAG_USE_GPU_DIRECT_FRAMEBUFFERS;
ops.gpu_context = gpu;
```

Set `output_fmt` to the transport format. With a different format, MTL converts the frame, and the application gets a frame in host memory.

[rx_st20_pipeline_gpu_sample.c](../../app/sample/gpu/rx_st20_pipeline_gpu_sample.c) shows this way. [tx_st20_pipeline_gpu_sample.c](../../app/sample/gpu/tx_st20_pipeline_gpu_sample.c) sends the frames from host memory:

```bash
./build/app/TxSt20PipelineGpuSample --p_port 0000:af:01.0 --p_sip 192.168.75.11 --p_tx_ip 239.168.75.20 --pipeline_fmt YUV422RFC4175PG2BE10 --tx_url test.yuv
./build/app/RxSt20PipelineGpuSample --p_port 0000:af:01.1 --p_sip 192.168.75.22 --p_rx_ip 239.168.75.20 --pipeline_fmt YUV422RFC4175PG2BE10
```

## 5. NIC to GPU memory

The NIC splits each packet after the RTP and SRD headers, and writes the pixels to the GPU through the PCIe BAR. The first pixels of each packet stay in the header buffer. `st20p_rx_get_frame()` runs a small kernel that moves them to the frame. The frame is contiguous.

### 5.1. Requirements

* The NIC requirements of [Header Split](../experimental/header_split.md#3-requirements).
* DPDK with the MTL patch `0022-net-ice-support-buffer-split-by-length.patch`.
* A GPU with a resizable BAR over all its memory.

### 5.2. Set up the session

```c
/* struct mtl_init_params */
p.nb_rx_hdr_split_queues = sessions;
p.hdr_split_mode = MTL_HDR_SPLIT_ST2110;
p.hdr_split_slots = packets_per_frame * framebuff_cnt;

/* struct st20p_rx_ops */
ops.transport_fmt = ST20_FMT_YUV_422_10BIT;
ops.output_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
ops.transport_packing = ST20_PACKING_BPM;
ops.flags |= ST20P_RX_FLAG_HDR_SPLIT | ST20P_RX_FLAG_USE_GPU_DIRECT_FRAMEBUFFERS;
ops.gpu_context = gpu;
```

* `hdr_split_mode` applies to all the header split queues of the instance.
* `output_fmt` must be the transport format. No converter can read a frame in GPU memory.
* `transport_packing` must be the packing of the sender.
* Do not set `ext_frames`.

An application that uses `st20_rx_create()` calls `st20_rx_sync_framebuff()` once for each frame, before the GPU reads it.

Do not read the frame with the CPU. Each read goes over PCIe and is slow. Copy the frame to host memory with the GPU.

[gpu_perf.c](../../tests/tools/gpu_perf/gpu_perf.c) shows this way with kernels, and measures it against a copy from host memory.

### 5.3. Limits

* The PCIe path from the NIC to the GPU can be slower than the port. Above the limit, no session gets complete frames. Measure your host first.
* Leave GPU memory free. VFIO holds no lock on the frames: if the GPU memory is full, the driver moves them, and the NIC writes to memory that has a new owner. MTL then logs an error and marks the frames as corrupted. One frame, received during the move, can be wrong and not marked. Free the session.
* A lost or a late packet makes the frame incomplete, and sometimes the next one.
* One RX port for each session. There is no ST 2022-7 redundancy.
* The RX tasklet polls the queue each 20 us, and writes 8 bytes to the GPU each time. This write keeps the GPU memory awake in the blanking gap. With the tasklet sleep of MTL on, the GPU memory can sleep and packets are lost.

## 6. Measure

`tests/tools/gpu_perf` receives streams and runs a kernel on each frame. Build it with `TOOLS_BUILD_AND_INSTALL_MTL_GPU_PERF=1 script/mtl_install.sh`, or with meson in its directory. It needs `ocloc`.

It has three paths to the GPU:

| `--path` | Who writes the pixels | Where the GPU finds the frame |
| --- | --- | --- |
| `copy` | The CPU copies the packets to a host frame | The GPU copies the frame to its memory |
| `host` | The NIC, to a host frame (header split) | The GPU copies the frame to its memory |
| `gpu` | The NIC, to GPU memory (header split) | It is there |

and the work of real applications:

| `--work` | Application |
| --- | --- |
| `none` | Only the way to the GPU |
| `csc` | Ingest: BT.709 YCbCr to RGB |
| `hdr2sdr` | An HDR program (PQ, BT.2020) for an SDR channel |
| `denoise` | The same for a noisy camera, with a 3 x 3 filter |
| `tile` | A multiviewer: each stream is a tile of a 4 x 4 wall |

Start the receiver first, then the sender with the same `--gate` file:

```bash
gpu_perf --port 0000:af:01.1 --sip 192.168.100.20 --ip 192.168.100.10 --sessions 2 --work hdr2sdr --path copy --check 20 --gate /tmp/gate --kernels kernels.spv
gpu_perf --tx --port 0000:af:01.0 --sip 192.168.100.10 --ip 192.168.100.20 --sessions 2 --gate /tmp/gate --seconds 60
```

The receiver prints one JSON line: frame rate, incomplete frames, packets that the NIC dropped, time of the CPU for each packet, times of the copy and of the kernel, and latency. `--check N` compares each Nth frame with the sent frame, and its result with an exact result of the CPU. `--port`, `--sip` and `--ip` take a list for more than one port.

The acceptance test `tests/acceptance/tests/single/performance/test_rx_gpu.py` runs these loads, on one port and close to 200 Gb/s on two ports.
