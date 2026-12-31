# GPU

> **Deprecation notice:** the old API will be deprecated in the next release. Use the [session API](../guide/README.md) for new programs. [How to move](../guide/from_old_api.md) an old program.
>
> The session API cannot use the memory of a GPU [yet](../guide/limits.md#not-there-yet): only for this use the calls below.

## General Info

It's possible to create a memory buffer in GPU for the frames in st20 protocol.
This is done by using [gpu direct](../../gpu_direct/README.md) library.

**Only a receiver can do it**: `st20p`, or `st20_rx_create()`. MTL has no code to send from the memory of a GPU: copy the picture into a frame first.
Release v26.09 has a sample [receiver](https://github.com/OpenVisualCloud/Media-Transport-Library/blob/v26.09/app/sample/gpu_direct/rx_st20_pipeline_gpu_direct.c).

## Build MTL GPU-Direct Library

Use Meson to build the GPU-Direct library specifically.

```bash
cd <mtl>/gpu_direct
meson setup build
sudo meson install -C build

# check package installed
pkg-config --libs mtl_gpu_direct

# build the mtl library
./build.sh
```

## How to enable it in MTL

To enable this feature, use the following flag while initializing the session:  
`ST20P_RX_FLAG_USE_GPU_DIRECT_FRAMEBUFFERS`

This setting instructs MTL to allocate frames directly in VRAM.

Additionally, you must initialize the GPU device in your application using gpu direct library by
`init_gpu_device` function.

Pass the address of the device with the gpu_context parameter:  
`gpu_context` to the st20p rx flags during session initialization.

**Warning:** Direct memory access functionality is disabled when using this flag. Memory allocated in VRAM cannot be accessed directly using DPDK API.
