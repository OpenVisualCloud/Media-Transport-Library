# Errors and Numbers

After this page you can find out why a call failed, why there is no picture, and where frames were lost.

## Is All Well?

One call tells it, for a sender and for a receiver:

```c
static struct mtl_session_status status; /* all 0 at the start, then leave it as it is */

int problems = mtl_session_check(session, &status, sizeof(status));
if (problems) printf("%s\n", status.text);
```

It returns 0 if all is well. Else it returns one or more problems, and `status.text` says the first one in words, with what to do.
Call it once a second, or [when `wake_fd` wakes you](threads.md#one-thread-or-many). It does not wait, and does not disturb the stream.

**Keep the status** from one call to the next: it remembers your last look. Any number of threads can watch, each with a status of its own.

| `MTL_PROBLEM_...` | It means | Do |
| --- | --- | --- |
| `FAILED` | The session cannot go on. Its calls return `-EIO` | free it, and create a new one |
| `LINK` | A port has no link | look at the cable. When it is back, the session goes on by itself |
| `NO_PACKETS` | Receiver: nothing came for 1 s | [see below](#no-picture) |
| `ONE_LEG` | One of [two paths](redundancy.md) does not work: nothing comes, or the port of a sender takes no packets. The picture is still good | repair the path. For a sender: is there a route to the address? |
| `CLOCK` | The media times are more than 1 s wrong | see [Which clock?](time.md#which-clock) |
| `LATE` | Your program is too slow, or holds all frames | release sooner, or see [Late frames](time.md#late-frames) |
| `OVERLOAD` | MTL is too slow | give it [a CPU of its own](threads.md#cpus) |
| `LOST` | Frames were lost, or not sent. A pause of the sender is no loss | see [Packets are lost](#packets-are-lost) |
| `REFUSED` | Receiver: packets come that do not fit the config | compare payload type, size and format with the sender |
| `RESTARTED` | Receiver: the sender began again. Sender: MTL replaced a queue of the card that hung | nothing, it goes on |

A sender of audio, ANC or compressed video that starts again after a long time (audio of 1 ms: 66 s) can give `LOST` in place of `RESTARTED`.

A problem stays for at least 1 s, so you do not miss it. Test the bits only to act on them. To show them, use the text:
later versions can have more bits.

**A sender cannot know if anybody receives.** It says "OK" also if nobody listens.

**Read the rate too:** `ok: 16.2 of 25 frames/s` means that your program is too slow. If it submits with the time 0, no frame is
late, and only the rate tells it.

## No Picture

![Four questions: did a call fail, does something arrive, do you hold all frames, is a frame complete.](../png/guide/no_picture.svg)

| `status.text` or what you see | Look at |
| --- | --- |
| `NO_PACKETS: nothing from ...` | Is the sender on? Address and UDP port? Both in the same VLAN? With `kernel:` ports: the firewall |
| `NO_PACKETS: packets come to ..., but none fits the config` | `payload_type`. For audio also: `fmt`, `channels`, `packet_samples` |
| `LOST`, and `frames_ok` stays 0 | `width`, `height`, `interlaced` or `wire_fmt` differ from the sender. Or each picture loses packets |
| `LOST: packets come to ..., but no frame for 3 s` | First compare the same fields. If they are right, free the session, and create a new one |
| `LATE: you held all 3 frames ...` | You forgot a release |
| `ok`, but the picture is wrong | The sender has another size or `wire_fmt`. MTL does not always see it |
| `ok`, but it is green, pink or has stripes | You read or write another format than `frame_fmt`: see [The memory](video.md#the-memory) |
| The sender says `LOST: ... takes no packets for ..., maybe it has no route` | Correct the address, or the network settings of the port. The session goes on by itself |
| The sender says `ok`, but nobody sees a picture | Look at the receiver. Or receive with another program, for example [FFmpeg](../../ecosystem/ffmpeg_plugin/README.md) |

### Packets Are Lost

| Where | How to see it | Do |
| --- | --- | --- |
| Linux throws them away, with `kernel:` ports | The log says `rcvbuf ... in force but 4194304 asked` | `sudo sysctl -w net.core.rmem_max=4194304` |
| The CPU is too busy | The log says `frames fall behind`, or it gets better with fewer programs | give the program [CPUs of its own](threads.md#cpus) |
| In the network | The counters of the switch. `tcpdump` does not see the packets of a card that is set up for MTL: use a mirror port | [a second leg](redundancy.md), or `MTL_SESSION_FLAG_RETRANSMIT` |

## A Call Failed

`mtl_last_error()` says in one sentence which field is wrong, its value, and what is right. Print it always:

```c
if (mtl_session_create(mt, &config, &tx) < 0) printf("%s\n", mtl_last_error());
```

| Number | Name | Meaning | Do |
| --- | --- | --- | --- |
| -22 | `-EINVAL` | The call is wrong: a field, a handle or a frame | read the text, correct the program |
| -95 | `-ENOTSUP` | The call is right, but this MTL or this port cannot do it | read the text, and [Limits](limits.md) |
| -16 | `-EBUSY` | Something is still in use: a frame that you hold, a session that is there, or MTL with other ports | release, free, or name all ports in the first `mtl_open()` |
| -110 | `-ETIMEDOUT` | It did not happen in time. Nothing is broken | try again |
| -125 | `-ECANCELED` | `mtl_session_stop()` was called | go to [the end](threads.md#the-end) |
| -34 | `-ERANGE` | Submit: more than 0.9 s too early | wait, then submit the same frame again |
| -5 | `-EIO` | It has failed | read the text. A session: free it, and create a new one |

### Common Texts

| Text | Cause |
| --- | --- |
| `No huge page is free` | `sudo sysctl -w vm.nr_hugepages=2048`. It is lost at a restart |
| `MTL did not start. The log says: ...`, with a card | The card is not set up: see [Run Problems](../getting_started/troubleshooting.md#3-run-problems) |
| `link not connected` | `mtl_open()` waits 30 s for the cable, then fails. Only `mtl_init()` can start without a link: `MTL_FLAG_ALLOW_DOWN_PORTS` |
| `sch_get_lcore, no available lcore` | The program needs 2 CPUs or more. MTL uses one alone |
| The same, and `this DPDK was built for ... CPUs and the computer has ...` | Then two programs can want the same CPU, also with `taskset`. The text has the two commands that repair it |
| `is ... ms from now, ... Is it of another clock` | Do not take the time from `time()` or `CLOCK_REALTIME`: see [Which clock?](time.md#which-clock) |
| `this looks like ms, and the unit is ns` | Write `MTL_MS(40)`, not 40 |
| `get encoder fail`, `get decoder fail` | There is no codec plugin: see [Compressed video](compressed.md) |
| `fail to find free tx queue`, `rx queue` | Too many sessions on one port of a card: see [Limits](limits.md#limits-of-what-is-there) |

## The Numbers

`mtl_session_check()` also fills in the numbers. They begin with the session, and only grow.

```text
frames_total = frames_ok + frames_bad + frames_under_way
```

| Field of the status | Counts |
| --- | --- |
| `frames_by_cause[]` | the bad frames, each by its [cause](#the-causes) |
| `frames_under_way` | sender: waiting or leaving. Receiver: not finished, or waiting for your acquire |
| `pkts_lost` | receiver: packets that are missing on all legs |
| `leg[i].pkts`, `.pkts_missing`, `.pkts_refused`, `.link_up` | the same for each leg |
| `restarts` | how often `RESTARTED` happened |

The monitor prints what is new since the last look:

<!-- code: app/sample/session/monitor.c -->
```c
for (int cause = 1; cause < MTL_CAUSE_SLOTS; cause++) {
  uint64_t frames = now.frames_by_cause[cause] - last.frames_by_cause[cause];
  if (frames)
    printf("  %" PRIu64 " frames: %s\n", frames, mtl_cause_text((enum mtl_cause)cause));
}
```

Counts of packets can be a guess. The [statistics guide](../debugging/stats_guide.md#mtl_session_check) has the details.

## The Causes

`frame->cause` of one frame, and the index of `frames_by_cause[]`. `mtl_cause_text()` gives it in words.

| `MTL_CAUSE_...` | Who | What happened |
| --- | --- | --- |
| `NONE` | both | Sender: the port has taken the frame. Receiver: it is complete |
| `LATE` | sender | You were too late, or its time is before the last one |
| `SAME_TIME` | sender | Its time is already taken by the last frame |
| `OVERLOAD` | sender | You were in time, but MTL was too late |
| `NOT_SENT` | sender | No leg sent all of it, for example without a link |
| `NO_BUFFER` | receiver | You held all frames. You do not get this one |
| `PACKET_LOSS` | receiver | Packets are missing, on all legs |
| `BAD_DATA` | receiver of ANC | The data is wrong, or more than `max_size` |
| `CODEC` | both | A codec or converter plugin did not take it |

## The Log

MTL prints only warnings and errors after `mtl_open()`. For more, call
`mtl_set_log_level(mt, MTL_LOG_LEVEL_INFO)`. With many sessions give each a `name`, so that you find it in the log.

**Next:** [Threads, many sessions, and the end](threads.md)
