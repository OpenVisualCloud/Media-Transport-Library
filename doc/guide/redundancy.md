# Two Network Paths

After this page your stream survives a broken cable, a broken switch, and lost packets.

The standard ST 2022-7 sends each packet twice, on two networks. The receiver takes the copy that comes first.
Only if both copies are lost, something is missing. In MTL such a path is a **leg**.

![Each packet goes over two legs. What is lost on one leg comes on the other.](../png/guide/two_legs.svg)

## Use It

Open two ports, and give an address to a second leg. This is the same for each medium, and for both directions:

```c
config.leg[0].ip = "239.168.85.20";
config.leg[1].ip = "239.168.86.20";
mtl_open("0000:af:01.0=192.168.85.60/24,0000:af:01.1=192.168.86.60/24", &mt);
```

Nothing else changes: you submit each frame once, and you receive each frame once.

| Field of `leg[1]` | Meaning |
| --- | --- |
| `ip`, `udp_port` | the address on the second network. A sender needs another address than on leg 0. A receiver can have the same group on both |
| `port` | the network port. NULL: the second one that you opened |

Each leg needs its own port. With only one port create fails, and the text says so.

To try it, add the line with `leg[1]` to `tx_video.c` and `rx_video.c`, build them again, and name two ports with a link.

## Is One Path Broken?

With two legs the picture stays good when one of them fails. So you must ask, else you
learn it only when the second one fails, too. [`mtl_session_check()`](errors.md#is-all-well) tells it:

| It says | Meaning |
| --- | --- |
| `LINK: port ... of leg 1 has no link` | the cable is out, or the other side is off |
| Receiver: `ONE_LEG: nothing from ... only the other leg works` | nothing comes on this path. The picture is still good |
| Sender: `ONE_LEG: port ... of leg 1 takes no packets ...` | there is no route to the address of this leg. The frames leave on the other one |
| `LOST` | packets are missing on both, or no leg can send. Only this harms the picture |

A path that loses only some packets is no problem yet. Watch it in the numbers: `leg[i].pkts_missing` counts what is missing
on one leg, `pkts_lost` what is missing on both.

**Next:** [Errors and numbers](errors.md)
