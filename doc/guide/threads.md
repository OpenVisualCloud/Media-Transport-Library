# Threads, Many Sessions, and the End

After this page you can serve many streams at once, and stop your program cleanly.

## The End

![Stop the sessions, join your threads, drain the senders, free, close.](../png/guide/closing.svg)

| Step | Call | What it does |
| --- | --- | --- |
| 1 | `mtl_session_stop()` | each acquire returns `-ECANCELED` at once, also one that waits. What you have submitted goes on |
| 2 | join your threads | each one releases its frame and leaves its loop |
| 3 | `mtl_session_drain()` | only for a sender, and only if the last frames matter: waits until they have left |
| 4 | `mtl_session_free()` | the session is gone. Frames that still wait are dropped, and the log says how many |
| 5 | `mtl_close()` | once for each `mtl_open()` |

**Ctrl-C.** `mtl_session_stop()` is the only call of MTL that is allowed in a signal handler. So this is enough:

<!-- code: app/sample/session/tx_video.c -->
```c
static void on_signal(int signal) {
  (void)signal;
  mtl_session_stop(tx);
}
```

The loop of the sender ends with `-ECANCELED`, and then:

<!-- code: app/sample/session/tx_video.c -->
```c
return mtl_session_drain(tx, MTL_MS(1500)); /* the last frames too */
```

A frame leaves at its time, so allow 1.5 s. To stop at once, leave the drain out.

**What can go wrong**

| Return value | Meaning | Do |
| --- | --- | --- |
| Drain: `-ETIMEDOUT` | Some frames are still under way | call it again, or free |
| Free: `-EBUSY` | You hold a frame. The session is stopped, but still there | release the frame, and free again |
| Close: `-EBUSY` | A session is still there. `mtl_last_error()` names it | free it |

You can give NULL to stop, drain, free, close and release. So the end of your program needs no `if`, also when the start has failed.

`mtl_session_resume()` takes a stop back, for example after a pause.

## The Rules for Threads

- Any thread may call any function, also two threads at the same time. MTL never calls your code.
- For one frame only one thread at a time. You can acquire in one thread, and release in another.
- `mtl_last_error()` is about the last call of the same thread that did not return 0.
- After `fork()` the child cannot use MTL. Start the child before `mtl_open()`.

## One Thread or Many

![Left: three threads, each waits for one session. Right: one thread waits in poll() for four sessions.](../png/guide/threads.svg)

**One thread for each session** is the simplest way, and good for a few sessions. Each waits in acquire with `MTL_FOREVER`, as in
[Receive](receiving.md#2-the-loop).

**One thread for all** waits with `poll()`, also for your sockets and timers. MTL tells the news through an
**eventfd**, a small counter of Linux. Make one, and give it to each session:

<!-- code: app/sample/session/rx_poll.c -->
```c
int wake_fd = eventfd(0, EFD_NONBLOCK);
```

<!-- code: app/sample/session/rx_poll.c -->
```c
config[i].wake_fd = wake_fd; /* one for both */
```

Then wait. After each wake-up first read the eventfd, then take all frames of all sessions, then ask [if all is well](errors.md#is-all-well):

<!-- code: app/sample/session/rx_poll.c -->
```c
while (1) {
  if (poll(&fd, 1, -1) < 0) continue; /* a signal */
  eventfd_read(wake_fd, &news);       /* first this, then all frames */
  for (int i = 0; i < STREAMS; i++) {
    int ret = take_frames(rx[i]);
    if (ret == -ECANCELED) return 0; /* Ctrl-C */
    if (ret != -ETIMEDOUT) return ret;
    say_problems(i);
  }
}
```

<!-- code: app/sample/session/rx_poll.c -->
```c
while ((ret = mtl_frame_acquire(session, &frame, 0)) == 0) {
  /* your work with the frame */
  mtl_frame_release(frame);
}
return ret;
```

- Keep this order. If you read the eventfd last, you can lose a wake-up and wait too long.
- A stop, and a problem that comes or goes, wake the thread too.
- A sender can do the same. Then the wake-up means that a frame is free.
- Only one thread may read an eventfd. If several threads work, give each its own.

## How Long May Your Code Take?

Your thread must be ready again before MTL has no frame left. At 50 pictures per second a frame takes 20 ms.
With `frame_count = 3` a receiver can hold one frame, while one is ready and one is being filled.

| Your work on one picture takes | Do |
| --- | --- |
| less than a frame time | nothing |
| sometimes more, for example a write to a disk | a larger `frame_count`, up to 8 for video |
| always more | several threads. Each acquires, works, and releases |

A sender must release its frames in the order of the acquires. So with several threads, let one thread submit and release.

## CPUs

MTL has its own thread that looks at the network all the time. It needs a CPU for itself, and more of
them if there are many large streams. So a program needs at least two CPUs.

Two programs must not use the same CPU for this. Choose one of these:

- **MtlManager** is a service that gives out the CPUs. This is the recommended way. Start it once on the computer: see the
  [Run Guide](../getting_started/run.md#6-start-the-mtlmanager).
- **`taskset`**: `taskset -c 0,1 ./program`, and other CPUs for the next one. If the log says `processes can share lcores`, this
  is not enough: see [Common Texts](errors.md#common-texts).

Two programs cannot share a port of a card either: give each its own VF.

**When is `mtl_open()` not enough?** It has no settings. Use `mtl_init()`, and then the same session calls, if you need a DMA engine,
the PTP of MTL, your own clock, AF_XDP, a start without a link, or more than 15 video sessions on a port.
To choose the CPUs of MTL, the environment variable `MTL_LCORE_ARGUMENT=10-15` is enough.

MTL starts only once in a process. After the last `mtl_close()` you can open again, but only with the same ports.

**Next:** [Recipes](recipes.md)
