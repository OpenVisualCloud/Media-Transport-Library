# Errors and Numbers

After this page you can find out why a call failed, why there is no picture, and where frames were lost.

## A Call Failed

Each call returns 0 or a negative number. `mtl_last_error()` says in one sentence which field is wrong,
its value, and what is right. Print it always, and read it before the next call of the API:

```c
if (mtl_session_create(mt, &config, &tx) < 0) printf("%s\n", mtl_last_error());
```

| Number | Name | Meaning | Do |
| --- | --- | --- | --- |
| -110 | `-ETIMEDOUT` | Nothing came in this time. No failure. From a free: see [The end](threads.md#the-end) | try again |
| -22 | `-EINVAL` | A value is wrong | read the text |
| -95 | `-ENOTSUP` | This MTL cannot do it | read the text, and [Limits](limits.md) |
| -34 | `-ERANGE` | Submit: more than about 1 s too early | wait, then submit the same frame again |
| -16 | `-EBUSY` | Free, close: something is still in use | release all frames, then free |
| | | Open: MTL runs already, with other ports or from `mtl_init()`. Or a start failed before | name all ports in the first `mtl_open()`, or use the handle of `mtl_init()`. After a failed start, start the program again |
| -5 | `-EIO` | Open: MTL did not start. Create: MTL could not make the session. Acquire, submit: the session has failed | read the text. Free the session |
| -12 | `-ENOMEM` | No memory for the session | free a session that you do not need |
| -19 | `-ENODEV` | The computer has no such network port | take one of the list in the text |

### Common Texts

| Text | Cause |
| --- | --- |
| `"eth9" is not a port, for example kernel:lo or ...` | Write `kernel:` before the name of a network interface |
| `0000:af:01.0 needs an address: 0000:af:01.0=192.168.85.60/24` | A card that is set up for MTL needs an IP address |
| `MTL already runs in this process without port ...: name it in the first mtl_open()` | Give all ports to the first `mtl_open()` |
| `size is 0, but sizeof(struct mtl_session_config) is ... in this MTL` | You forgot `.size`, or the program was built with another version of MTL. Build it again |
| `audio.channels is set, but a video sender does not use it: it must be 0` | Remove the field |
| `leg[1].ip is ..., but MTL has only one port open` | Open two ports, with a comma |
| `st_frame_get_converter, format not supported` | MTL cannot convert between these two formats: see [Video](video.md#two-formats-in-memory-and-on-the-network) |
| `get encoder fail`, `get decoder fail` | There is no codec plugin: see [Compressed video](compressed.md) |
| `MTL did not start. No huge page is free` | `sudo sysctl -w vm.nr_hugepages=2048`. It is lost at a restart |
| `MTL did not start. The log says: ...`, with a card | The card is not set up: see [Run Problems](../getting_started/troubleshooting.md#3-run-problems) |
| `link not connected` | No cable, or the other side is off. `mtl_open()` waits 30 s for it, then fails. Only `mtl_init()` can start without a link: `MTL_FLAG_ALLOW_DOWN_PORTS` |
| `sch_get_lcore, no available lcore` | The program needs 2 CPUs or more. MTL uses one alone |
| The same, and `... CPUs > RTE_MAX_LCORE ...: processes can share lcores` | DPDK was built for fewer CPUs than this computer has. Then two programs want the same CPU, also with `taskset`. Build both again: `./script/mtl_build_dpdk.sh -f`, then `./build.sh` |
| `framebuff pool empty`, `raise framebuff_cnt or drain via st20_rx_put_framebuff` | You hold too many frames. These are the names of the old API: here they are `frame_count` and `mtl_frame_release()` |
| `fail to find free tx queue`, `rx queue` | Too many sessions on one port of a card: see [Limits](limits.md#limits-of-what-is-there) |
| `is wan but no gateway support`, `get mac fail` | The receiver is not in your network, or does not answer |
| `The frame was submitted already` | One submit for each acquire |
| `The session "..." is in use: 1 frames are not released, or calls run` | See [The end](threads.md#the-end) |

## No Picture

![Four questions: did a call fail, does something arrive, do you hold all frames, is a frame complete.](../png/guide/no_picture.svg)

Ask MTL with `mtl_session_get_status()`. The numbers only grow. So look twice, and compare:

<!-- code: app/sample/session/monitor.c -->
```c
if (now->leg[0].pkts == last->leg[0].pkts)
  return "nothing arrives: look at the sender, the address and the payload type";
if (now->frames_lost[MTL_CAUSE_NO_BUFFER] > last->frames_lost[MTL_CAUSE_NO_BUFFER])
  return "this program holds the frames too long";
if (now->frames_ok == last->frames_ok)
  return "no picture is complete: compare size and format, or many packets are lost";
/* with MTL_SESSION_FLAG_INCOMPLETE they are in frames_damaged */
if (now->frames_lost[MTL_CAUSE_PACKET_LOSS] + now->frames_damaged >
    last->frames_lost[MTL_CAUSE_PACKET_LOSS] + last->frames_damaged)
  return "packets are lost on the way";
return "good";
```

`MonitorSessionSample` is a program with this code: see [Recipes](recipes.md#a-monitor).

### At the Receiver

| You see | It means | Do |
| --- | --- | --- |
| `leg[0].pkts` stays the same | No packet fits. The sender is off, or address, UDP port, `payload_type` or `ssrc` differ | compare both sides. Set `payload_type` and `ssrc` to 0 |
| The same, for audio | Also: the format, the channels or `ptime` differ | compare them |
| `leg[0].pkts` grows, `frames_ok` does not | Packets come, but no frame gets complete: `frames_lost[MTL_CAUSE_PACKET_LOSS]` or `frames_damaged` grows. For video: `width`, `height`, `interlaced` or `wire_fmt` differ. Or each picture loses packets | compare them, then see [the next table](#packets-are-lost) |
| A wrong picture, and `frames_ok` grows | The picture of the sender is larger, or `wire_fmt` differs. MTL does not always see this | compare size and format |
| The picture is green, pink or has stripes | Your program reads or writes another format than `frame_fmt` | see [The memory](video.md#the-memory) |
| `frames_lost[MTL_CAUSE_NO_BUFFER]` or `pkts_no_buffer` grows | No frame was free when the next one came. With 3 frames you can hold only one | release sooner, or a larger `frame_count` |
| `frames_ok` grows, but also `frames_lost[MTL_CAUSE_PACKET_LOSS]` or, with the flag `INCOMPLETE`, `frames_damaged` | The network or this computer loses packets | see [the next table](#packets-are-lost) |
| `leg[1].pkts_missing` grows, `pkts_unrecovered` does not | One of two paths is bad. The picture is still good | repair the path |
| No counter grows, but `media_index` has gaps | Whole pictures are missing | look at the sender |
| Video: `leg[0].pkts` stays the same after the sender started again. With the log level INFO: `tmstamp outside OFO window` | A known fault: its new times are older than the last ones, and MTL drops them until the old time comes again | free the receiver and create it again. Keep the clock of the sender right |
| ANC: after the sender started again only about one frame in 20 comes | A known fault: the new sender counts its packets from 0. If the old one was at a number from 1 to 32767, MTL takes the new packets for old ones until they are past it. This can last some minutes | free the receiver and create it again |

### At the Sender

| You see | It means | Do |
| --- | --- | --- |
| Acquire always returns `-ETIMEDOUT` | You hold all frames, `frames_yours` is `frame_count`. Or the link of the card is down | release each frame. Look at the cable |
| `frames_lost[MTL_CAUSE_LATE]` grows | You submit too late | see [Late frames](time.md#late-frames) |
| `frames_ok` grows, but nobody sees a picture | MTL made the packets. This is no proof that they arrived | look at the receiver, and at its address. To be sure, receive with an ST 2110 analyser or another program, for example [FFmpeg](../../ecosystem/ffmpeg_plugin/README.md) |
| Submit works, but `frames_total` stays 0 | You forgot the release | release each frame |

### Packets Are Lost

| Where | How to see it | Do |
| --- | --- | --- |
| Linux throws them away, with `kernel:` ports | The log says `rcvbuf ... in force but 4194304 asked` | `sudo sysctl -w net.core.rmem_max=4194304` |
| The CPU is too busy | The log says `lead ... frames fall behind`, or it gets better with fewer programs | give the program CPUs of its own, with `taskset` or MtlManager |
| In the network | The counters of the switch. `tcpdump` does not see the packets of a card that is set up for MTL, only those of `kernel:` ports: use a mirror port | a second leg, or `MTL_SESSION_FLAG_RETRANSMIT` |

## The Causes

`frame->cause` of one frame, and the index of `frames_lost[]` in the status:

| `MTL_CAUSE_...` | Sender | Receiver |
| --- | --- | --- |
| `NONE` | The packets were made | The frame is complete |
| `LATE` | Too late, or a time before the last frame | |
| `SAME_TIME` | Its time is already taken by another frame | |
| `NO_BUFFER` | | You held all frames. Only in `frames_lost` |
| `PACKET_LOSS` | | Packets are missing. Audio and ANC: also if they came while you held all frames |
| `CODEC` | A plugin did not take the frame | The same. Only in `frames_lost` |
| `UNKNOWN` | MTL did not take the frame at the release. Only in `frames_lost` | ANC: wrong data, more than `max_size`, or no mark at the end of the frame |

What to do: see [Late frames](time.md#late-frames) for `LATE` and `SAME_TIME`, and [At the receiver](#at-the-receiver) for the others.

## The Numbers

```text
frames_total = frames_ok + frames_damaged + all frames_lost[] + frames_under_way
```

`frames_under_way` are those on which MTL still works, or which wait for your acquire. A number that
MTL cannot count is `MTL_NOT_COUNTED`: do not add it up.

Each number has its limits. The [statistics guide](../debugging/stats_guide.md#mtl_session_get_status) lists them.

## The Log

MTL prints only warnings and errors after `mtl_open()`. For more, call
`mtl_set_log_level(mt, MTL_LOG_LEVEL_INFO)`. Give each session a `name`, so that you find it in the log.

**Next:** [Threads, many sessions, and the end](threads.md)
