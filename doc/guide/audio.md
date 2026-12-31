# Audio

After this page you can send and receive sound with the right number of channels, packet time and byte order.

Audio is `MTL_SESSION_AUDIO`, the standard ST 2110-30. The sound is not compressed (PCM).

<!-- code: app/sample/session/live_tx.c -->
```c
config[AUDIO].audio.fmt = MTL_AUDIO_PCM16;
config[AUDIO].audio.channels = 2;
config[AUDIO].frame_count = 16; /* 160 ms, as long as 4 pictures */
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
uint16_t* p = (uint16_t*)frame->addr[0]; /* two channels, high byte first */
for (size_t i = 0; i < frame->data_size / 4; i++, index++, p += 2) {
  int16_t value = index % 48 < 24 ? 8000 : -8000; /* 1 kHz for 0.1 s */
  p[0] = p[1] = htons(index % 48000 < 4800 ? (uint16_t)value : 0);
}
```

## The Fields

| Field of `config.audio` | Default | Values |
| --- | --- | --- |
| `fmt` | none | `MTL_AUDIO_PCM24`, which most devices use, `MTL_AUDIO_PCM16`, `MTL_AUDIO_PCM8`, `MTL_AUDIO_AM824` |
| `channels` | none | see the next table |
| `sample_rate` | 48000 | 48000, 96000 or 44100. In Hz, not kHz |
| `packet_samples` | 1 ms: 48 | samples of each channel in one packet. The other side must have the same |
| `frame_samples` | about 10 ms | samples of each channel in one frame. A multiple of those in a packet |

`MTL_AUDIO_AM824` is for ST 2110-31, which carries AES3 data.

## How Many Channels Fit

A packet has all channels, and at most 1440 bytes. The most channels at 48 kHz:

| Time of a packet | `packet_samples` | PCM16 | PCM24 | AM824 |
| --- | --- | --- | --- | --- |
| 4 ms | 192 | 3 | 2 | 1 |
| 1 ms | 48 | 15 | 10 | 7 |
| 333 us | 16 | 45 | 30 | 22 |
| 250 us | 12 | 60 | 40 | 30 |
| 125 us | 6 | 120 | 80 | 60 |
| 80 us | 4 | 180 | 120 | 90 |

At 96 kHz it is about half. For 44.1 kHz `packet_samples` is 48, 6 or 4.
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
mtl_frame_submit(tx, frame, mtl_media_time(mtl_rate_of(48000, 1), sample));
sample += 480;
```

At a receiver `media_index` is the number of the first sample, and `missing_before` says how many samples are missing before it.

**It clicks?** Ask [`mtl_session_check()`](errors.md#is-all-well) at both sides: `LOST` is the network, `LATE` is a program that is too slow.

With `MTL_SESSION_FLAG_INCOMPLETE` you also get frames with lost packets, and the holes are silence.

**Next:** [Ancillary data](anc.md)
