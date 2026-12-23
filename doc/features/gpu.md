# GPU Memory for RX Frames

## 1. Overview

A `st20p` RX session can put its frames in GPU memory. A GPU kernel then reads the frame, and the application does not copy it. `include/mtl_gpu_api.h` gives the GPU functions, on oneAPI Level Zero.

The frames are in shared memory: the CPU copies the packets to them, and the GPU driver moves them on access. MTL allocates the frames. There is no GPU memory for TX frames.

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
