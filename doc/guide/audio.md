# Audio

After this page you can send and receive sound with the right number of channels, packet time and byte order.

Audio is `.media = MTL_SESSION_AUDIO`, the standard ST 2110-30. The sound is not compressed (PCM).

<!-- code: app/sample/session/live_tx.c -->
```c
.audio = {.fmt = ST30_FMT_PCM16, .channels = 2, .frame_samples = SAMPLES},
```

## The Memory

![Sample 0 of the left channel, sample 0 of the right channel, then sample 1. A frame has 10 packets of 48 samples.](../png/guide/audio.svg)

- Each sample of all channels comes together: left 0, right 0, left 1, right 1.
- **The high byte comes first**, as on the network. The CPU of a PC has the low byte first. So swap the bytes,
  for 16 bit with `htons()` when you write, and `ntohs()` when you read. MTL does not do it for you.
- 24 bit is 3 bytes for each value, without a gap. One sample of two channels has 6 bytes:

  | Byte | 0 | 1 | 2 | 3 | 4 | 5 |
  | --- | --- | --- | --- | --- | --- | --- |
  | Channel | left | left | left | right | right | right |
  | Bits | 23-16 | 15-8 | 7-0 | 23-16 | 15-8 | 7-0 |

- A frame must be full: `data_size` is `buffer_size`. If you have less sound, write zeros.

<!-- code: app/sample/session/live_tx.c -->
```c
int16_t* p = frame->addr[0]; /* big-endian: high byte first */
for (int i = 0; i < SAMPLES; i++, p += 2) {
  uint64_t sample = index + i;
  p[0] = p[1] = htons(sample % RATE < 4800 ? (sample % 48 < 24 ? 8000 : -8000) : 0);
}
```

## The Fields

| Field of `config.audio` | Default | Values |
| --- | --- | --- |
| `fmt` | **PCM8** | `ST30_FMT_PCM8`, `ST30_FMT_PCM16`, `ST30_FMT_PCM24`, `ST31_FMT_AM824`. Most devices use PCM24, so set it |
| `channels` | none | see the next table |
| `sampling` | 48 kHz | `ST30_SAMPLING_48K`, `ST30_SAMPLING_96K`, `ST31_SAMPLING_44K` |
| `ptime` | 1 ms | the time of the sound in one packet. The other side must have the same |
| `frame_samples` | about 10 ms | samples of each channel in one frame. A multiple of those in a packet |

`ST31_FMT_AM824` is for ST 2110-31, which carries AES3 data.

## How Many Channels Fit

All channels of one packet time go into one packet. The most channels at 48 kHz:

| `ptime` | Samples in a packet | PCM16 | PCM24 | AM824 |
| --- | --- | --- | --- | --- |
| `ST30_PTIME_4MS` | 192 | 3 | 2 | 1 |
| `ST30_PTIME_1MS` | 48 | 15 | 10 | 7 |
| `ST30_PTIME_333US` | 16 | 45 | 30 | 22 |
| `ST30_PTIME_250US` | 12 | 60 | 40 | 30 |
| `ST30_PTIME_125US` | 6 | 120 | 80 | 60 |
| `ST31_PTIME_80US` | 4 | 180 | 120 | 90 |

At 96 kHz it is about half. For 44.1 kHz take `ST31_PTIME_1_09MS`, `ST31_PTIME_0_14MS` or `ST31_PTIME_0_09MS`.
With too many channels create fails, and says how many are possible.

## How Long Is a Frame?

A frame is only how you and MTL hand over the sound. The other side does not see it, and can have another size.

| `frame_samples` | Good for |
| --- | --- |
| Small, for example 48 (1 ms) | a short delay. Your program must run every ms |
| 480 (10 ms) | most programs |
| Large | a file |

MTL sends while you fill the next frames. So have enough of them for the longest time in which your
program does something else. The live source sends 4 audio frames after each picture, and has 16 of them: 160 ms.

## The Time

The media time of an audio frame is that of its first sample:

```c
mtl_frame_submit(tx, frame, st_sample_media_time(48000, sample));
sample += 480;
```

At a receiver `media_index` is the number of the first sample. If it is not the last one plus
`frame_samples`, sound is missing.

**It clicks?** At the receiver look at `pkts_unrecovered` (the network) and `pkts_no_buffer` (your program is too slow), at the
sender at `LATE` and `SAME_TIME`: see [Errors and numbers](errors.md#no-picture).

With `MTL_SESSION_FLAG_INCOMPLETE` you also get frames with lost packets, and the holes are silence.

**Next:** [Ancillary data](anc.md)
