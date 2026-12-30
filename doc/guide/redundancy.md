# Two Network Paths

After this page your stream survives a broken cable, a broken switch, and lost packets.

The standard ST 2022-7 sends each packet twice, on two networks. The receiver takes the copy that comes first.
Only if both copies are lost, something is missing. In MTL such a path is a **leg**.

![Each packet goes over two legs. What is lost on one leg comes on the other.](../png/guide/two_legs.svg)

## Use It

Open two ports, and fill in a second leg. This is the same for each medium, and for both directions:

<!-- code: app/sample/session/tx_video.c -->
```c
if (strchr(ports, ','))
  config.leg[1] = (struct mtl_session_leg){.ip = "239.168.86.20", .udp_port = 20000};
```

Nothing else changes: you submit each frame once, and you receive each frame once.

| Field of `leg[1]` | Meaning |
| --- | --- |
| `ip`, `udp_port` | the address on the second network. A sender needs another address than on leg 0. A receiver can have the same group on both |
| `port` | the network port. Empty: the second one that you opened |

Each leg needs its own port. With only one port create fails, and the text says so.

## Try It

You need two network interfaces with an IPv4 address. `ip -br address` lists them. This example uses `docker0`:
take one of yours.

```bash
taskset -c 0,1 ./build/app/RxVideoSessionSample kernel:lo,kernel:docker0
```

In a second terminal:

```bash
taskset -c 2,3 ./build/app/TxVideoSessionSample kernel:lo,kernel:docker0
```

Stop both with Ctrl-C, the sender first. The receiver prints what came on each leg:

```text
153 complete, 0 damaged
leg 0: 629595 packets, 0 missing
leg 1: 629595 packets, 0 missing
```

## Is One Path Broken?

With two legs the picture stays good when one of them fails. So you must look at the numbers, else you
learn it only when the second one fails, too.

<!-- code: app/sample/session/rx_video.c -->
```c
for (uint32_t i = 0; i < status.num_leg; i++)
  printf("leg %u: %" PRIu64 " packets, %" PRIu64 " missing\n", i, status.leg[i].pkts,
         status.leg[i].pkts_missing);
```

| Number of `mtl_session_get_status()` | Counts |
| --- | --- |
| `leg[i].pkts` | packets that came on this leg. If it stops, the leg is broken |
| `leg[i].pkts_missing` | packets that are missing on this leg |
| `pkts_unrecovered` | packets that are missing on both. Only these harm the picture |

For one frame, `frame->pkts_recv[i]` says how many packets came on leg `i`.

**Next:** [Errors and numbers](errors.md)
