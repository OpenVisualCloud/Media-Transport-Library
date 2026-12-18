# Fuzz Tests

The fuzz tier sends random input to the parsers of the library, and finds the inputs that make them crash, leak or hang. `tests/fuzz/` holds the libFuzzer targets. Each target is one C file that gives each input to one function of `lib/src/`. A target needs no NIC, no hugepages and no root.

[Fuzz tests: build and run](../development/fuzz_quickstart.md) tells how to build and run the targets. The other tiers are in the [test overview](README.md). The Sphinx page of the targets is [tests/doc/fuzz/index.rst](../../tests/doc/fuzz/index.rst).

## The targets

`fuzz_targets` in `tests/fuzz/meson.build` lists the targets. The source of a target is `tests/fuzz/<area>/<target>.c`, with the area `st20`, `st22`, `st30`, `st40`, `rtcp` or `ipmx`. Its top comment tells which function it fuzzes, with which setup.

| Target | Function | Setup | Input |
| --- | --- | --- | --- |
| `st20_rx_frame_fuzz` | `rv_handle_st20_pkt()`, the RX path of an ST 2110-20 session | `ST20_TYPE_FRAME_LEVEL`, 640x480, YUV 4:2:2 8-bit, BPM, 59.94 fps | One packet, from the Ethernet header. It ignores an input shorter than `struct st20_rfc4175_rtp_hdr` (20 bytes) or larger than the 2048-byte data room of one mbuf |
| `st22_rx_frame_fuzz` | `rv_handle_st22_pkt()`, the RX path of an ST 2110-22 session | `ST20_TYPE_FRAME_LEVEL`, a 1920x1080 codestream, frame buffers of 1 MiB | One packet, from the Ethernet header. It ignores an input shorter than `struct st22_rfc9134_video_hdr` (58 bytes) or larger than 2048 bytes |
| `st30_rx_frame_fuzz` | `rx_audio_session_handle_frame_pkt()`, the RX path of an ST 2110-30 session | `ST30_TYPE_FRAME_LEVEL`, PCM16, 2 channels, 48 kHz, 1 ms | One packet, from the Ethernet header, of 54 bytes (`struct st_rfc3550_audio_hdr`) or more. It uses only the first 2048 bytes. The payload length sets the packet size and the frame size of the session |
| `st40_rx_rtp_fuzz` | `rx_ancillary_session_handle_pkt()`, the RX path of an ST 2110-40 session | `ST40_TYPE_RTP_LEVEL`. The notify callback empties the RTP ring after each packet | One packet, from the Ethernet header. It ignores an input shorter than `struct st_rfc8331_anc_hdr` (62 bytes), and uses only the first 2048 bytes |
| `st40_ancillary_helpers_fuzz` | The public helpers `st40_set_udw()`, `st40_get_udw()`, `st40_calc_checksum()`, `st40_add_parity_bits()` and `st40_check_parity_bits()` | No EAL | The first 512 bytes go to a scratch buffer. The input also gives the word index, the word value and the word count |
| `mt_rtcp_tx_parse_fuzz` | `mt_rtcp_tx_parse_rtcp_packet()`, the NACK parser of the TX side | No EAL. The retransmit ring is empty, so the parser touches no mempool | The input goes to a fixed 2048-byte buffer, and the parser gets the length of the input. A NACK walk past the received data overflows this buffer, and ASan reports it |
| `ipmx_sr_parse_fuzz` | `ipmx_sr_rx_parse()`, the IPMX Sender Report parser of the ST 2110-20 and -22 RX side | No EAL. The low bit of the first input byte is the session type: 0 ST 2110-20 (video Media Info Block 0x0001), 1 ST 2110-22 (0x0003 and the JPEG XS 0x0008) | The rest of the input is one RTCP compound packet, in a heap buffer of its exact size, so a read past the packet trips ASan |

The four RX targets start the EAL once for each process, with `--no-huge --no-shconf -c1 -n1 --no-pci --vdev=net_null0`. Before each input, they reset the session to the same state. Because of `-c1`, each of them runs on CPU 0.

## Symbol preemption

Six of the seven targets `#include` a production `.c` file, so that its `static` functions are visible. Such a target defines the same non-static symbols as `libmtl`. It needs no linker flag, because `libmtl` is a shared library and a definition in the executable preempts it. Preemption is global, so a call from inside `libmtl` also goes to the copy of the target.

This is true only while the build sets no `-fvisibility=hidden`, `-Bsymbolic` or `-fno-semantic-interposition`. These flags bind the call inside the library, and the target then loses the coverage with no error. Each target links one source file only, so two targets cannot collide.

## The corpus

The tree has no seed corpus. Each target starts from the inputs in its corpus directory, `fuzz-corpus/<target>/`. libFuzzer adds each input that reaches new code.

In CI, the Actions cache keeps `fuzz-corpus/`. Each run restores the newest entry with the key prefix `fuzz-corpus-`. Only a passed run on `main` saves the corpus, with the key `fuzz-corpus-<run id>`. A pull request reads the corpus of `main`, but does not save its own. So its entries do not push the corpus of `main` out of the 10 GB cache of the repository.

## Add a target

1. Write `tests/fuzz/<area>/<name>_fuzz.c` with the entry point `int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)`. The name must end with `_fuzz`, because `fuzz.sh` runs only `tests/fuzz/*_fuzz`.
2. Start the file with a comment that tells which function the target fuzzes, with which session setup, and which inputs it ignores.
3. To call a `static` function, put `#undef MTL_HAS_USDT` and then `#include` the production `.c` file.
4. If the function needs DPDK, start the EAL and make the mbuf pool and the rings once, on the first input. Use the EAL arguments of the other RX targets.
5. Reset the session state before each input, so that each input starts from the same state.
6. Ignore an input that is too short for the header. Limit the input to the size of the buffer.
7. Free each mbuf and each allocation before the function returns. libFuzzer reports a leak as a fault.
8. Add `['<name>_fuzz', '<area>/<name>_fuzz.c']` to `fuzz_targets` in `tests/fuzz/meson.build`. Keep this form: `test_fuzzing.py` reads the list with a regular expression.
9. Build the targets and run the new one for 60 s, as [Fuzz tests: build and run](../development/fuzz_quickstart.md) shows.

The `fuzz_tests` filter of `.github/path_filters.yml` has `lib/`, `include/` and `tests/fuzz/`. So a pull request that adds a target runs the fuzz job.
