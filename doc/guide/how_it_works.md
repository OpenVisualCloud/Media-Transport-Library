# How It Works

After this page you can say who owns a frame at each moment, when a frame leaves, and how you learn
what became of it.

## Two Things: Session and Frame

A **session** is one stream in one direction. You describe it once: the address, the size of the
picture, the format. A **frame** is one piece of the stream. For video it is one picture.

The calls are the same for video, compressed video, sound and ancillary data:

![Send: acquire, fill, submit, release. Receive: acquire, read, release.](../png/guide/loops.svg)

MTL never calls your code. Your program calls MTL when it wants to, from its own threads.

## Who Owns a Frame

The memory of the frames belongs to MTL. Three frames go round in a circle, or more if you ask for more:

![Three frames of a sender. Each one is filled by you, then sent by MTL, then free, then filled again.](../png/guide/ownership.svg)

| Between | The frame is | You may |
| --- | --- | --- |
| acquire and submit | yours | read and write |
| submit and release | yours, but MTL may be sending it | only read |
| release and the next acquire | MTL's | do nothing with it |

Three rules follow from this:

1. **Release each frame that you acquired, exactly once.** Also if the submit failed. Without the release nothing is sent, and soon you get no more frames.
2. **Do not write after the submit.** Else the receiver can get a picture that is half old and half new.
3. **Do not keep a pointer to a frame after the release.**

A receiver has only acquire and release. In between you read the frame.

## From Submit to the Network

![Submit does not wait. MTL waits for the moment of the frame, then sends its packets. A frame that is too late is not sent.](../png/guide/submit_to_wire.svg)

A picture of 1080p with 10 bit is more than 4000 packets. MTL makes them and sends them one after
the other during the frame time. So one picture at 50 frames per second takes nearly 20 ms on the network. The receiver gets it when
it is complete: about one frame time plus `delay_ns` after its media time.

You say with the last argument of `mtl_frame_submit()` when the frame leaves:

| Argument | Meaning |
| --- | --- |
| `0` | The next free moment. The frame is never late, but if you are too slow the frame rate falls. Good for a start, and for a stream that needs no other stream |
| A media time | The moment to which the content belongs. Good for a file, a camera, and for video with sound. See [Time](time.md) |

## What Became of It

`mtl_frame_submit()` cannot know if the frame will be sent in time. The answer comes later: when
acquire gives you **the same frame again**, look at two fields before you fill it.

![Four frames: three were sent with some time left, one was 7 ms too late and was not sent.](../png/guide/result.svg)

| Field | Tells |
| --- | --- |
| `cause` | `MTL_CAUSE_NONE`: it was sent. `MTL_CAUSE_LATE`: it was too late, and was not sent. There are [others](errors.md#the-causes) |
| `margin_ns` | how much time was left. If it gets smaller and smaller, frames will soon be late |

The first time that you get a frame, both are 0. They also stay 0 if you gave no media time and nothing went wrong.

## If You Hold Too Many Frames

![A receiver that holds all three frames has no place for the next picture. It is lost.](../png/guide/no_buffer.svg)

MTL never takes a frame away from you. If you hold all of them:

- **A receiver** loses the pictures that arrive. Copy what you need, or have more frames with `frame_count`.
- **A sender** gets no more: acquire waits, or returns `-ETIMEDOUT`. Release what you hold.

In both cases `mtl_session_check()` says so.

## What MTL Does for You

| Your program | MTL |
| --- | --- |
| Opens the ports once with `mtl_open()` | Starts its threads. One of them always runs, on a CPU of its own |
| Fills or reads whole frames | Makes the packets, sends them at the right time, puts them together again |
| Says in which format the frames are in memory | Converts to and from the format of the network, if they differ |
| Joins a group by its address | Tells the network that it wants the packets of this group |
| Gives a second leg | Sends each packet twice, and takes the first copy that arrives |
| Asks if all is well | Says what is wrong, and counts frames and packets |

**Next:** [Send](sending.md) or [receive](receiving.md)
