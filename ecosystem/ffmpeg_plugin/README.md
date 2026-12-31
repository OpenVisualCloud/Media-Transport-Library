# The MTL Plugin for FFmpeg

> **Which device?** Use `mtl_session_video`, `mtl_session_compressed` and `mtl_session_audio` of [section 6](#6-the-devices-with-mtl_sessionh). The devices of sections 2 to 5 use the old API of MTL, which will be deprecated in the next release. They go on working. Use them only for FFmpeg other than 7.0, and for what section 6 says is missing.

## Notice

FFmpeg is an open source project licensed under LGPL and GPL. See <https://www.ffmpeg.org/legal.html>. You are solely responsible for determining if your use of FFmpeg requires any additional licenses. Intel is not responsible for obtaining any such licenses, nor liable for any licensing fees due, in connection with your use of FFmpeg.

## 1. Build

`script/mtl_build_ffmpeg_plugin.sh` does the whole build: it downloads the FFmpeg
release in `versions.env`, adds the MTL devices and the patches of this
directory, builds openh264 when the system has none, and installs into
`/usr/local`. Run it from the top of the source tree, as your own user, after
MTL is installed:

```bash
./script/mtl_install_dependencies.sh ffmpeg   # the build packages, Ubuntu only
./script/mtl_build_ffmpeg_plugin.sh           # add --jpegxs for the SVT-JPEG-XS codecs
./script/mtl_build_ffmpeg_plugin.sh -h        # all options
```

With `MTL_INSTALL_PREFIX` set, as `build.sh` and `mtl_build_dpdk.sh` take it, FFmpeg
goes into the `ffmpeg` sibling of that prefix (`.local_install/ffmpeg` beside
`.local_install/mtl`). The installed `ffmpeg` then records the paths of the MTL,
DPDK and SVT-JPEG-XS libraries it was built against, so it runs without
`LD_LIBRARY_PATH` and cannot pick up another copy; the script checks that with
`ldd` before it finishes. The paths are relative, so the tree can be moved.

The install replaces the `ffmpeg`, `ffprobe` and the FFmpeg libraries of the
prefix. The FFmpeg of the distribution, in `/usr/bin`, stays. If you built your
own FFmpeg into `/usr/local`, install the MTL FFmpeg into another directory, and
run it from there:

```bash
./script/mtl_build_ffmpeg_plugin.sh -p /opt/mtl-ffmpeg
/opt/mtl-ffmpeg/bin/ffmpeg -hide_banner -devices | grep mtl
```

Without `-p`, the script stops before the install when `/usr/local/lib` holds
the libraries of another FFmpeg release with the same major versions (FFmpeg
7.1 beside 7.0), because the new `ffmpeg` would load them.

The manual way of building is described below

### 1.1. Build openh264

Before building, check which openh264 is already installed, if any:

```bash
pkg-config --modversion openh264
```

If it prints the `OPENH264_VER` from `versions.env` or a later version, skip the build step below. An older openh264 has known vulnerabilities, so build the pinned version.

> Note: `$mtl_source_code` should be pointed to top source code tree of Media Transport Library.

```bash
. $mtl_source_code/versions.env

git clone https://github.com/cisco/openh264.git
cd openh264
git checkout "v${OPENH264_VER}"
make -j "$(nproc)"
sudo make install
sudo ldconfig
cd ../
```


### 1.2. Build FFmpeg with MTL patches

> Note: `$mtl_source_code` should be pointed to top source code tree of Media Transport Library.

```bash
. $mtl_source_code/versions.env

git clone https://github.com/FFmpeg/FFmpeg.git
cd FFmpeg
git checkout release/${FFMPEG_VERSION}
# apply the build patch
git am $mtl_source_code/ecosystem/ffmpeg_plugin/${FFMPEG_VERSION}/*.patch
# copy the mtl in/out implementation code
cp $mtl_source_code/ecosystem/ffmpeg_plugin/mtl_*.c -rf libavdevice/
cp $mtl_source_code/ecosystem/ffmpeg_plugin/mtl_*.h -rf libavdevice/
# build with --enable-mtl, customize the option as your setup
./configure --enable-shared --disable-static --enable-pic --enable-libopenh264 --enable-encoder=libopenh264 --enable-mtl
make -j
sudo make install
sudo ldconfig
```

> Note: For FFmpeg version 4.4 or 6.1, export `FFMPEG_VERSION=4.4` or 6.1.

In order to build the FFmpeg in a non-default path, use `--prefix="<path>"` within the `./configure` command to point to an empty installation folder.

### 1.3. Unit tests

`./script/mtl_build_ffmpeg_plugin.sh unit` builds and runs the unit tests in `tests/`.
MTL and FFmpeg are stubbed, so they need neither installed, nor a NIC or root.
`FfmpegMtlCommonTest.ConcurrentGetsCreateOneSharedHandle` waits up to one second
for each of its two threads, so a heavily loaded host can fail it.

## 2. ST20P raw video run guide

The MTL ST20P plugin is implemented as an FFmpeg input/output device, enabling direct reading from or sending raw video via the ST 2110-20 stream.

> **Note:** The default `payload_type` value for Media Transport Library raw video is 112. Below, it is changed to 96 - a commonly used number for raw video transmissions.

### 2.1. St20p input

Reading a ST 2110-20 10-bit YUV422 stream on 239.168.85.20:20000 with payload_type 96:

```bash
ffmpeg -p_port 0000:af:01.0 -p_sip 192.168.96.2 -p_rx_ip 239.168.85.20 -udp_port 20000 -payload_type 96 -fps 59.94 -pix_fmt yuv422p10le -video_size 1920x1080 -f mtl_st20p -i "k" -f rawvideo /dev/null -y
```

Following error indicates that MTL cannot detect a video stream on the listening address.

```text
[mtl_st20p @ 0x55634f8b3c80] mtl_st20p_read_packet(0), st20p_rx_get_frame timeout
[in#0/mtl_st20p @ 0x55634f8b3b40] Error during demuxing: Input/output error
[in#0/mtl_st20p @ 0x55634f8b3b40] Error retrieving a packet from demuxer: Input/output error
[vost#0:0/rawvideo @ 0x55634f8bcc80] No filtered frames for output stream, trying to initialize anyway.
```

Reading two ST 2110-20 10-bit YUV422 stream, one on 239.168.85.20:20000 and the second on 239.168.85.20:20002:

<!-- markdownlint-disable line-length -->
```bash
ffmpeg -p_port 0000:af:01.0 -p_sip 192.168.96.2 -p_rx_ip 239.168.85.20 -udp_port 20000 -payload_type 96 -fps 59.94 -pix_fmt yuv422p10le -video_size 1920x1080 -f mtl_st20p -i "1" -p_port 0000:af:01.0 -p_sip 192.168.96.2 -p_rx_ip 239.168.85.20 -udp_port 20002 -payload_type 96 -fps 59.94 -pix_fmt yuv422p10le -video_size 1920x1080 -f mtl_st20p -i "2" -map 0:0 -f rawvideo /dev/null -y -map 1:0 -f rawvideo /dev/null -y
```

Reading a ST 2110-20 10-bit YUV422 stream on 239.168.85.20:20000 with payload_type 96, and use libopenh264 to encode the stream to out.264 file:

```bash
ffmpeg -p_port 0000:af:01.0 -p_sip 192.168.96.2 -p_rx_ip 239.168.85.20 -udp_port 20000 -payload_type 96 -fps 59.94 -pix_fmt yuv422p10le -video_size 1920x1080 -f mtl_st20p -i "k" -c:v libopenh264 out.264 -y
```

The st20p input copies the payload with DMA if it has a DMA device. Give the
devices with `-dma_dev 0000:80:04.0,0000:80:04.1`, or give `-dma_auto 1` to use
the DMA devices on `vfio-pci` on the NUMA node of the port (see
[DMA setup](../../doc/features/dma.md)). Give the same DMA option to each input of one
process.

### 2.2. St20p output

Reading from a yuv stream from a local file and sending a ST 2110-20 10-bit YUV422 stream on 239.168.85.20:20000 with payload_type 96:

```bash
ffmpeg -stream_loop -1 -video_size 1920x1080 -f rawvideo -pix_fmt yuv422p10le -i yuv422p10le_1080p.yuv -filter:v fps=59.94 -p_port 0000:af:01.1 -p_sip 192.168.96.3 -p_tx_ip 239.168.85.20 -udp_port 20000 -payload_type 96 -f mtl_st20p -
```

### 2.2.1 Additional NIC port options (multi-BDF)

The TX path can load more NICs than the primary and the redundant port. Use these options:

1. `-p2_port` / `-p2_sip`
1. `-p3_port` / `-p3_sip`
1. `-p4_port` / `-p4_sip`
1. `-p5_port` / `-p5_sip`
1. `-p6_port` / `-p6_sip`
1. `-p7_port` / `-p7_sip`

Each `*_port` is a PCI BDF (for example `0000:af:01.2`). Each `*_sip` is the
source IP address of that NIC.

Example with two additional NICs:

```bash
ffmpeg -stream_loop -1 -video_size 1920x1080 -f rawvideo -pix_fmt yuv422p10le -i yuv422p10le_1080p.yuv -filter:v fps=59.94 -p_port 0000:af:01.1 -p_sip 192.168.96.3 -p2_port 0000:af:01.2 -p2_sip 192.168.97.3 -p3_port 0000:af:01.3 -p3_sip 192.168.98.3 -p_tx_ip 239.168.85.20 -udp_port 20000 -payload_type 96 -f mtl_st20p -
```

All inputs and outputs of one FFmpeg process share one MTL instance. The first
session that opens loads the ports. A later session must load the same ports,
or a subset of them. Each port of a later session must have the same `*_sip`
and the same queue counts as the loaded port.

FFmpeg opens the outputs in no fixed order. Thus, give each output the same
device options, and select the NIC of each output with `-p_tx_port`. The value
must be one of the device ports of that output. Without `-p_tx_port`, an output
sends on its `-p_port`.

A second loaded port is the redundant port (ST 2022-7) only when an output
sets `-r_tx_ip`, or an input sets `-r_rx_ip`. When an output sets `-p_tx_port`
and `-r_tx_ip`, it must also set `-r_tx_port`. `-r_tx_port` needs `-r_tx_ip`,
and it must be a different port than the primary port of the output.

Example with two outputs, one on each NIC:

```bash
ffmpeg -stream_loop -1 -video_size 1920x1080 -f rawvideo -pix_fmt yuv422p10le -i yuv422p10le_1080p.yuv -map 0:v -filter:v fps=59.94 -p_port 0000:af:01.1 -p_sip 192.168.96.3 -p2_port 0000:af:01.2 -p2_sip 192.168.97.3 -p_tx_port 0000:af:01.1 -p_tx_ip 239.168.85.20 -udp_port 20000 -payload_type 96 -f mtl_st20p "1" -map 0:v -filter:v fps=59.94 -p_port 0000:af:01.1 -p_sip 192.168.96.3 -p2_port 0000:af:01.2 -p2_sip 192.168.97.3 -p_tx_port 0000:af:01.2 -p_tx_ip 239.168.85.21 -udp_port 20000 -payload_type 96 -f mtl_st20p "2"
```

### 2.3. Supported pixel formats

The `mtl_st20p` plugin maps the following FFmpeg `pix_fmt` values to MTL frame
formats. The same `-pix_fmt` must be used on TX and RX.

| `-pix_fmt`    | Wire format                   | ST 2110-20:2022 §6.2 compliant |
| ------------- | ----------------------------- | ------------------------------ |
| `yuv422p10le` | YUV 4:2:2 10-bit RFC 4175 PG2BE10 | yes (Table 2)              |
| `yuv444p10le` | YUV 4:4:4 10-bit RFC 4175 PG4BE10 | yes (Table 1)              |
| `yuv422p12le` | YUV 4:2:2 12-bit RFC 4175 PG2BE12 | yes (Table 2)              |
| `yuv444p12le` | YUV 4:4:4 12-bit RFC 4175 PG2BE12 | yes (Table 1)              |
| `y210le`      | YUV 4:2:2 10-bit RFC 4175 PG2BE10 | yes (Table 2)              |
| `uyvy422`     | YUV 4:2:2 8-bit RFC 4175          | yes (Table 2)              |
| `gbrp10le`    | RGB 4:4:4 10-bit RFC 4175 PG4BE10 | yes (Table 1)              |
| `gbrp12le`    | RGB 4:4:4 12-bit RFC 4175 PG2BE12 | yes (Table 1)              |
| `yuv420p`     | Planar I420 passthrough (`ST_FRAME_FMT_YUV420CUSTOM8`) | **no** — MTL-to-MTL only, not interoperable with third-party receivers |

## 3. ST22 compressed video run guide

A typical workflow for processing an MTL ST22 compressed stream with FFmpeg is outlined in the following steps: Initially, FFmpeg reads a YUV frame from the input source, then forwards the frame to a codec to encode the raw video into a compressed codec stream. Finally, the codec stream is sent to the MTL ST22 plugin.
The MTL ST22 plugin constructs the codec stream and transmits it as ST 2110-22 RTP packets, adhering to the standard. In addition to the JPEG XS stream, the MTL ST22 plugin is capable of supporting various other common compressed codecs, including H.264 (AVC), and H.265 (HEVC), among others.

> **Note:** The default `payload_type` value for Media Transport Library compressed video is 112. Below, it is changed to 98 - a commonly used number for compressed video transmissions.

![Tasklet](ffmpeg_st22_flow.png)

### 3.1. St22 output

Reading from a yuv stream from local source file, encode with h264 codec and sending a ST 2110-22 codestream on 239.168.85.20:20000 with payload_type 98:

```bash
ffmpeg -stream_loop -1 -video_size 1920x1080 -f rawvideo -pix_fmt yuv420p -i yuv420p_1080p.yuv -filter:v fps=59.94 -c:v libopenh264 -p_port 0000:af:01.1 -p_sip 192.168.96.3 -p_tx_ip 239.168.85.20 -udp_port 20000 -payload_type 98 -f mtl_st22 -
```

### 3.2. St22 input

Reading a ST 2110-22 codestream on 239.168.85.20:20000 with payload_type 98, decode with FFmpeg h264 codec:

```bash
ffmpeg -p_port 0000:af:01.0 -p_sip 192.168.96.2 -p_rx_ip 239.168.85.20 -udp_port 20000 -payload_type 98 -fps 59.94 -video_size 1920x1080 -st22_codec h264 -f mtl_st22 -i "k" -f rawvideo /dev/null -y
```

### 3.3. SVT JPEG XS

Make sure the FFmpeg is build with both MTL and SVT JPEG XS plugin:

```bash
# start rx
ffmpeg -p_port 0000:af:01.0 -p_sip 192.168.96.2 -p_rx_ip 239.168.85.20 -udp_port 20000 -payload_type 98 -fps 59.94 -video_size 1920x1080 -st22_codec jpegxs -timeout_s 10 -f mtl_st22 -i "k" -vframes 10 -f rawvideo /dev/null -y
# start tx
ffmpeg -stream_loop -1 -video_size 1920x1080 -f rawvideo -pix_fmt yuv420p -i yuv420p_1080p.yuv -filter:v fps=59.94 -c:v libsvt_jpegxs -p_port 0000:af:01.1 -p_sip 192.168.96.3 -p_tx_ip 239.168.85.20 -udp_port 20000 -payload_type 98 -f mtl_st22 -
```

### 3.4. SVT HEVC

Make sure the FFmpeg is build with both MTL and SVT HEVC plugin:

```bash
# start rx
ffmpeg -p_port 0000:af:01.0 -p_sip 192.168.96.2 -p_rx_ip 239.168.85.20 -udp_port 20000 -payload_type 98 -fps 59.94 -video_size 1920x1080 -st22_codec h265 -timeout_s 10 -f mtl_st22 -i "k" -vframes 10 -f rawvideo /dev/null -y
# start tx
ffmpeg -stream_loop -1 -video_size 1920x1080 -f rawvideo -pix_fmt yuv420p -i yuv420p_1080p.yuv -filter:v fps=59.94 -c:v libsvt_hevc -p_port 0000:af:01.1 -p_sip 192.168.96.3 -p_tx_ip 239.168.85.20 -udp_port 20000 -payload_type 98 -f mtl_st22 -
```

### 3.5. St22p support

Another option involves utilizing the MTL built-in ST22 codec plugin, where FFmpeg can directly send or retrieve the YUV raw frame to/from the MTL ST22P plugin. MTL will then internally decode or encode the codec stream. On the TX side, `-st22_quality speed|quality` selects the encoder quality mode (default `speed`).

Reading a ST 2110-22 pipeline jpegxs codestream on 239.168.85.20:20000 with payload_type 98:

```bash
ffmpeg -p_port 0000:af:01.0 -p_sip 192.168.96.2 -p_rx_ip 239.168.85.20 -udp_port 20000 -payload_type 98 -st22_codec jpegxs -fps 59.94 -pix_fmt yuv422p10le -video_size 1920x1080 -f mtl_st22p -i "k" -f rawvideo /dev/null -y
```

Reading from a yuv file and sending a ST 2110-22 pipeline jpegxs codestream on 239.168.85.20:20000 with payload_type 98:

```bash
ffmpeg -stream_loop -1 -video_size 1920x1080 -f rawvideo -pix_fmt yuv422p10le -i yuv422p10le_1080p.yuv -filter:v fps=59.94 -p_port 0000:af:01.1 -p_sip 192.168.96.3 -p_tx_ip 239.168.85.20 -udp_port 20000 -payload_type 98 -st22_codec jpegxs -f mtl_st22p -
```

## 4. ST30P audio run guide

> **Note:** The default `payload_type` value for Media Transport Library raw audio is 111. Below, it is changed to 97 - a commonly used number for raw audio transmissions.

### 4.1. St30p input

Reading a ST 2110-30 stream (pcm24, 1ms packet time, 2 channels) on 239.168.85.20:30000 with payload_type 97 and encoded to a wav file:

```bash
ffmpeg -p_port 0000:af:01.0 -p_sip 192.168.96.2 -p_rx_ip 239.168.85.20 -udp_port 30000 -payload_type 97 -pcm_fmt pcm24 -ptime 1ms -channels 2 -f mtl_st30p -i "0" dump.wav -y
```

### 4.2. St30p output

Reading from a wav file and sending a ST 2110-30 stream (pcm24, 1ms packet time, 2 channels) on 239.168.85.20:30000 with payload_type 97:

```bash
ffmpeg -stream_loop -1 -i test.wav -p_port 0000:af:01.1 -p_sip 192.168.96.3 -p_tx_ip 239.168.85.20 -udp_port 30000 -payload_type 97 -ptime 1ms -f mtl_st30p -
```

### 4.3. St30p pcm16 example

For pcm16 audio, use `mtl_st30p_pcm16` muxer, set `pcm_fmt` to `pcm16` for demuxer.

```bash
ffmpeg -stream_loop -1 -i test.wav -p_port 0000:af:01.1 -p_sip 192.168.96.3 -p_tx_ip 239.168.85.20 -udp_port 30000 -payload_type 97 -ptime 1ms -f mtl_st30p_pcm16 -

ffmpeg -p_port 0000:af:01.0 -p_sip 192.168.96.2 -p_rx_ip 239.168.85.20 -udp_port 30000 -payload_type 97 -pcm_fmt pcm16 -ptime 1ms -channels 2 -f mtl_st30p -i "0" dump_pcm16.wav -y
```

## 5. St20 GPU direct guide

The MTL_GPU_DIRECT experimental feature aims at enhancing FFmpeg's performance by allowing direct access to GPU memory, which can be particularly beneficial when working with high-throughput video streams such as those handled by the MTL ST20 codec plugin.

### 5.1. Enabling experimental MTL_GPU_DIRECT in FFmpeg with ST20p Support

To take advantage of the MTL_GPU_DIRECT feature FFmpeg has to be built with this option enabled. Here’s how to do it:

```bash
./configure --enable-shared --disable-static --enable-pic --enable-libopenh264 --enable-encoder=libopenh264 --enable-mtl --extra-cflags="-DMTL_GPU_DIRECT_ENABLED"
```

or use

```bash
./mtl_build_ffmpeg_plugin.sh -g
```

Reading a ST 2110-20 10-bit YUV422 stream on 239.168.85.20:20000 with payload_type 96 and
enabled gpu_direct:

```bash
./ffmpeg -p_port 0000:af:01.0 -p_sip 192.168.96.2 -p_rx_ip 239.168.85.20 -udp_port 20000 -payload_type 96 -fps 59.94 -pix_fmt yuv422p10le -video_size 1920x1080 -gpu_direct 1 -gpu_driver 0 -gpu_device 0 -f mtl_st20p -i "k" -f rawvideo /dev/null -y
```

### 5.2. Additional Notes

**GPU Direct Flag:** When compiling FFmpeg with the MTL_GPU_DIRECT feature enabled, ensure that your system's GPU drivers and hardware support direct GPU memory access.  
GPU device IDs and GPU driver IDs are printed during initialization.

**Options:**

1. `-gpu_device`
1. `-gpu_driver`

Both default to 0, but if your device doesn't initialize, adjust it using the information printed during initialization.

**Example:**

```text
Drivers count: 1
Driver: 0: Device: 0: Name: Intel(R) Data Center GPU Flex 170, Type: 1, VendorID: 8086, DeviceID: 22208
```


[GPU Documentation](../../doc/features/gpu.md)

By following these steps, you can effectively build and utilize FFmpeg with the MTL_GPU_DIRECT feature enabled.

## 6. The devices with mtl_session.h

EXPERIMENTAL, and only in FFmpeg 7.0. Three devices use the new session API of MTL,
[mtl_session.h](../../include/experimental/mtl_session.h). Each is an input and an output,
and has the name of its medium in that API. The build of section 1 includes them, if the
header of the installed MTL has `mtl_session_check()`.

| Device | Instead of | Standard |
| --- | --- | --- |
| `mtl_session_video` | `mtl_st20p` | ST 2110-20 |
| `mtl_session_compressed` | `mtl_st22p` and `mtl_st22` | ST 2110-22 |
| `mtl_session_audio` | `mtl_st30p` and `mtl_st30p_pcm16` | ST 2110-30 |

The options have the names and the defaults of the old devices, so in most commands only
the name after `-f` changes. One default differs: without `-pix_fmt` the input of
`mtl_session_compressed` gives the compressed stream, as `mtl_st22` does. `mtl_st22p` gives
`yuv422p10le`. Old and new devices understand each other on the network, but one FFmpeg
process can use only one kind.

Try it on one computer, with no network card and no root. Without MtlManager the two
programs need different CPUs:

```bash
taskset -c 2-4 ffmpeg -p_port kernel:lo -p_rx_ip 239.168.85.20 -video_size 640x360 -pix_fmt yuv422p10le -fps 25 -init_retry 20 -f mtl_session_video -i k -f rawvideo out.yuv -y
taskset -c 5-7 ffmpeg -re -f lavfi -i testsrc2=s=640x360:r=25:d=10 -pix_fmt yuv422p10le -p_port kernel:lo -p_tx_ip 239.168.85.20 -f mtl_session_video -
```

Compressed video: the output sends an H.264, H.265 or JPEG XS stream of FFmpeg as it is,
and gives raw video to a codec plugin of MTL. The input gives the compressed stream, and
with `-pix_fmt` it gives the pixels of a codec plugin:

```bash
ffmpeg -i in.mp4 -an -c:v libopenh264 -p_port 0000:af:01.1 -p_sip 192.168.96.3 -p_tx_ip 239.168.85.20 -f mtl_session_compressed -
ffmpeg -p_port 0000:af:01.0 -p_sip 192.168.96.2 -p_rx_ip 239.168.85.20 -fps 25 -video_size 1920x1080 -st22_codec h264 -f mtl_session_compressed -i k out.yuv
```

Audio: 24 bit, or `-c:a pcm_s16be` or `-c:a pcm_s8` at the output, and `-pcm_fmt pcm16` or
`-pcm_fmt pcm8` at the input:

```bash
ffmpeg -i in.wav -c:a pcm_s16be -p_port 0000:af:01.1 -p_sip 192.168.96.3 -p_tx_ip 239.168.85.20 -udp_port 30000 -f mtl_session_audio -
ffmpeg -p_port 0000:af:01.0 -p_sip 192.168.96.2 -p_rx_ip 239.168.85.20 -udp_port 30000 -channels 2 -pcm_fmt pcm16 -f mtl_session_audio -i k out.wav
```

An input takes only the payload type 112, if you do not give `-payload_type`; 0 takes any. For two paths (ST 2022-7) add
`-r_port`, and `-r_rx_ip` or `-r_tx_ip`.

What differs from the old devices:

- These options stop with an error, because `mtl_session.h` has nothing for them:
  `-dma_dev`, `-dma_auto`, `-pacing_way`, all `*_queues`, and `-ptp_enable`, `-ptp_pi` and
  `-ptp_unicast`. GPU direct is not there either. Use the old devices.
- `kernel:` ports have the address of the system, so `-p_sip` is an error with them.
- Without `-p_port`, the ports come from the environment variable `MTL_PORTS`.
- An address with no port, a port with no address, and a codec option that the stream
  cannot use are errors.
- `-ptime` takes each packet time of ST 2110-30 and -31, such as `250us` or `4ms`. 44.1 kHz
  needs `1.09ms`, `0.14ms` or `0.09ms`.
- `-bpp` of `mtl_session_compressed` is the most bits per pixel of a frame, also for a
  stream that FFmpeg compressed. There the default is 16.
- The first wait of an input is `-timeout_s` (0: 1 s) times `-init_retry`. FFmpeg reads once
  more after it, so without a sender it ends after one more `-timeout_s`.
- FFmpeg ends with the exit code 0 also if an input got no frame. With `-xerror` it is an
  error. But then it is one too when the sender ends and no `-t` or `-frames` ended before.
- Ctrl-C ends an output cleanly: the frames that wait are still sent, with a long audio
  queue (`-fb_cnt`) for that long. A second Ctrl-C ends it at once, and MTL says how many
  frames it dropped. When no frame comes, an input can take up to one more `-timeout_s`
  after the first Ctrl-C, because FFmpeg does not pass it on. The second one ends it at once.
- With `-nostdin` or `-i -`, FFmpeg 7.0 itself ignores the first Ctrl-C, with each device. So
  the examples have `-i k`.
- Interlaced video is refused at the output, because FFmpeg has both fields in one packet and
  MTL has a frame for each. Add `-vf bwdif` to send it as progressive video. An input cannot
  receive it, and says that packets are missing.
- A lost frame is a gap in the timestamps. FFmpeg fills it with copies of a frame when the
  output has a constant frame rate, such as `-f rawvideo`. `-fps_mode passthrough` stops this.
- FFmpeg cuts out a gap of more than 10 s, also with `-c copy`, because it can come from a
  new sender with another clock. But a real pause is cut too, and then sound and picture of
  two inputs no longer fit. The option `-dts_delta_threshold 100000` keeps the real time.
- Picture and sound from two inputs: FFmpeg opens the second one only when the first one has a
  frame, and starts both at 0, so the sound is up to 0.1 s early. Put `-isync 0` before the
  second `-i`, and both have the time of the sender. Give the sound a longer queue, such as
  `-fb_cnt 20`: the default of 3 frames is only 30 ms.
- While it runs, a device writes a warning when MTL finds a new problem, for example that no
  packets come, that they do not fit the options, or that FFmpeg is too slow. The sentences
  are those of `mtl_session_check()`.
- At its end a device writes how many frames were OK, and how many were not sent, or lost or
  damaged. These include frames of which nothing came, and those that came while FFmpeg was
  too slow.
- An output waits at its end until its last frames have left. If they do not leave, FFmpeg
  ends with an error.
- `-c copy` from MP4 to `mtl_session_compressed` needs `-bsf:v h264_mp4toannexb` or
  `-bsf:v hevc_mp4toannexb`. Without it the output stops with an error.
- Send H.264 and H.265 without B-frames, because the input does not know in which order to
  show them: give the encoder `-bf 0`. An MP4 file with B-frames must be encoded again,
  `-c copy` is not enough.
- The end of an audio output is silence up to a full frame of about 10 ms.
- MTL writes only warnings and errors. With `-v verbose` it writes its other lines too.
