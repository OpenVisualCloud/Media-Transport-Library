# Test Tools

How to use the tools of `tests/tools/`. The list of tools is in
[doc/tests/README.md](../tests/README.md#test-tools).

## RxTxApp test scripts

`tests/tools/RxTxApp/script/` holds JSON configurations of RxTxApp, one folder for each kind of test,
for example `loop_json/`, `redundant_json/` and `native_af_xdp_json/`.

1. Copy the media files that the JSON uses to the script folder: `test.yuv` (1080p),
   `test_720p.yuv`, `test_4k.yuv`, `test_8k.yuv`, `test.pcm` (audio), `test.txt`
   (ancillary), `test.pcap` (RTP pcap), `test_st22.pcap` (ST 2110-22 pcap).
2. Put the PCI addresses of your two ports in the JSON file, in place of `0000:af:01.0` and
   `0000:af:01.1`. `mtl_nicctl.sh create_vf` prints the addresses of new VFs.
3. Run RxTxApp from the script folder:

   ```bash
   cd tests/tools/RxTxApp/script
   ../build/RxTxApp --config_file loop_json/1080p59_1v.json --test_time 60
   ```

   For the software timing parser, add `--rx_timing_parser`. For the header split test, use
   `hdr_split_json/` with `--hdr_split`. This test needs PFs: bind each one with
   `../../../../script/mtl_nicctl.sh bind_pmd <pf-bdf>`.

`loop_test.sh`, `multi_port_test.sh` and `hdr_split_test.sh` run each JSON file of their folder. First
set `RXTXAPP=../build/RxTxApp` in the script, because the path in it is old.

## End-to-end latency measurement

`tests/tools/latency_measurement/` measures the latency from the TX FFmpeg to the
RX FFmpeg. Each FFmpeg prints its local time in each frame. `text_detection.py`
reads the two times with OCR and calculates the difference. Only ST 2110-20 and
ST 2110-22 video are supported. Synchronize the two hosts with PTP.

<img src="../../tests/tools/latency_measurement/ffmpeg_based_latency_solution_diagram.jpg" width="520" alt="End-to-End Latency diagram">

The result depends on the hardware and the CPU load. Use it to compare setups
and to check that the latency is stable, not as an absolute value.

### Set up

1. Install MTL on both hosts as the [Build Guide](../getting_started/build.md)
   tells. Remove an old FFmpeg plugin directory.
2. Install the packages:

   ```bash
   sudo apt install libfreetype6-dev libharfbuzz-dev libfontconfig1-dev tesseract-ocr
   pip install "opencv-python>=5.0.0" "pytesseract>=0.3.13" matplotlib~=3.10.3
   ```

3. Build and install FFmpeg with the MTL plugin:

   ```bash
   git clone https://github.com/FFmpeg/FFmpeg.git
   cd FFmpeg
   git checkout release/7.0
   git am <repo_dir>/ecosystem/ffmpeg_plugin/7.0/*.patch
   cp <repo_dir>/ecosystem/ffmpeg_plugin/mtl_*.c -rf libavdevice/
   cp <repo_dir>/ecosystem/ffmpeg_plugin/mtl_*.h -rf libavdevice/
   ./configure --enable-shared --enable-mtl --enable-libfreetype --enable-libharfbuzz --enable-libfontconfig
   make -j "$(nproc)"
   sudo make install
   sudo ldconfig
   ```

4. Connect `network_interface_1` and `network_interface_2` to the same network.
   Start PTP on host-1 (controller clock):

   ```bash
   sudo ptp4l -i <network_interface_1> -m 2
   sudo phc2sys -a -r -r -m
   ```

5. Start PTP on host-2 (worker clock):

   ```bash
   sudo ptp4l -i <network_interface_2> -m 2 -s
   sudo phc2sys -a -r
   ```

### Measure

1. Start the receiver:

   ```bash
   sudo ffmpeg -y -f mtl_st20p -p_port 0000:af:01.0 -p_sip 192.168.96.2 \
      -p_rx_ip 239.168.85.20 -udp_port 20000 -payload_type 96 -fps 59.94 \
      -pix_fmt yuv422p10le -video_size 1920x1080 -i - \
      -vf "drawtext=fontsize=40: text='Rx timestamp %{localtime\\:%H\\\\\:%M\\\\\:%S\\\\\:%3N}': x=10: y=70: fontcolor=white: box=1: boxcolor=black: boxborderw=10" \
      -vcodec mpeg4 -qscale:v 3 recv.mp4
   ```

2. Start the sender:

   ```bash
   sudo ffmpeg -i <video-file-path> \
      -vf "drawtext=fontsize=40: text='Tx timestamp %{localtime\\:%H\\\\\:%M\\\\\:%S\\\\\:%3N}': x=10: y=10: fontcolor=white: box=1: boxcolor=black: boxborderw=10" \
      -f mtl_st20p -fps 59.94 -p_port 0000:af:01.1 -p_sip 192.168.96.3 \
      -p_tx_ip 239.168.85.20 -udp_port 20000 -payload_type 96 -
   ```

   For a raw video file, add `-f rawvideo -pix_fmt yuv422p10le -s 1920x1080` and
   the read rate `-readrate <frame rate / 25>`, for example `-readrate 2.4` for
   60 fps.

3. Run the script on the recorded file. The second argument is the optional
   JPEG file of the latency diagram:

   ```bash
   python text_detection.py recv.mp4 recv-latency.jpg
   ```

   The last line gives the result, for example
   `Average End-to-End Latency: 564.61 ms`.

If you change the `drawtext` filter (`fontsize`, `x`, `y` or `text`), change
`extract_text_from_region(image, x, y, font_size, length)` in
`text_detection.py` too.

## Sphinx documentation of the tests

`tests/doc/` builds the API documentation of the tests: the pytest modules, the
GoogleTest cases (Doxygen and Breathe) and the fuzz targets.

1. Install the tools:

   ```bash
   pip install sphinx sphinx_rtd_theme breathe
   sudo apt-get install doxygen
   ```

2. For the C++ pages, make the Doxygen XML:
   `cd tests/integration_tests && doxygen Doxyfile`.
3. Build: `cd tests/doc && make html`. The output is `_build/html/index.html`.
   Other formats: `make latexpdf`, `make epub`, `make text`.

To document a Python test, give the module and the function a docstring with
`:param name:` and `:type name:`. Add the module to an `.rst` file with
`.. automodule:: path.to.module` and `:members:`. To document a C++ test, give it
a Doxygen comment (`@brief`, `@param`, `@return`).

| Problem | Fix |
| --- | --- |
| An import error | Correct `sys.path` in `tests/doc/conf.py`. |
| A missing dependency | Add it to `autodoc_mock_imports` in `conf.py`. |
| No C++ pages | Make the Doxygen XML, and check `breathe_projects` in `conf.py`. |

CI builds with `sphinx-build -W -b html doc _build/html`: a warning stops the build.
