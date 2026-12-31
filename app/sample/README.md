# Sample Programs

After this page you know which sample is near to your task, and how to run it.

`./build.sh` builds all of them into `build/app/`. The samples of the session API need no network card.
To use a card, the host must be set up for MTL: see the [Quick Start](../../doc/getting_started/build.md#quick-start-one-command).

## Session API

New programs start here. The API is still marked experimental: build your program again with each release of MTL. Each sample is one file of about 100 lines, and runs without a network card:
[Your first stream](../../doc/guide/first_stream.md) shows how, and [Recipes](../../doc/guide/recipes.md) explains each one.

| Program | Source | What it does |
| --- | --- | --- |
| `TxVideoSessionSample` | [tx_video.c](session/tx_video.c) | sends video |
| `RxVideoSessionSample` | [rx_video.c](session/rx_video.c) | receives it, and says each second how it is |
| `PlayFileSessionSample` | [play_file.c](session/play_file.c) | plays a file, each picture at its time |
| `RecordFileSessionSample` | [record_file.c](session/record_file.c) | records a stream to a file |
| `LiveTxSessionSample` | [live_tx.c](session/live_tx.c) | sends video, audio and ANC in step |
| `LiveRxSessionSample` | [live_rx.c](session/live_rx.c) | receives them in one thread, and measures if they are in step |
| `RxPollSessionSample` | [rx_poll.c](session/rx_poll.c) | receives video and audio in one thread with `poll()`, and says when a problem comes or goes |
| `ForwardSessionSample` | [forward.c](session/forward.c) | receives video, draws into it, sends it on |
| `MonitorSessionSample` | [monitor.c](session/monitor.c) | says once a second if a stream is good |
| `TimingSessionSample` | [timing.c](session/timing.c) | measures how exactly a sender sends, by ST 2110-21 |
| `CompressedSessionSample` | [compressed.c](session/compressed.c) | sends and receives compressed video of your own codec |

```bash
taskset -c 0,1 ./build/app/RxVideoSessionSample &
taskset -c 2,3 ./build/app/TxVideoSessionSample
```

With a network card that is set up for MTL, name its port:

```bash
./build/app/TxVideoSessionSample "0000:af:01.0=192.168.85.60/24"
```

Each program takes the ports as its first argument, or uses `kernel:lo`. All other settings are in the source.
For two network paths, see [the guide](../../doc/guide/redundancy.md).

## Other Programs

| Program | Source | What it does |
| --- | --- | --- |
| `DmaSample` | [dma_sample.c](dma/dma_sample.c) | copies memory with a DMA engine: see the [DMA guide](../../doc/features/dma.md) |

`sample_util.c` and `sample_util.h` belong to `DmaSample` and to the programs of `app/perf/`. Do not copy them for a new program.

## Samples of the Old API

They are not in the tree any more: the calls `st20p_*`, `st20_*` and the like will be deprecated in the next release.
[From the old API](../../doc/guide/from_old_api.md) tells how to move a program. For what the session API does not have yet,
the [old API page](../../doc/old_api/README.md#samples) links the samples of release v26.09.

**Next:** [Recipes](../../doc/guide/recipes.md)
