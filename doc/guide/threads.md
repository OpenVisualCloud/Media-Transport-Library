# Threads, Many Sessions, and the End

After this page you can serve many streams at once, and stop your program without losing a frame.

![Left: three threads, each waits for one session. Right: one thread waits in poll() for four sessions.](../png/guide/threads.svg)

## The Rules

- Any thread may call any function, also two threads at the same time.
- For one frame only one thread at a time. You can acquire in one thread, and release in another.
- `mtl_session_free()` is the last call of its session. No other thread may be in a call then.
- `mtl_last_error()` is about the last call of the same thread.
- After `fork()` the child cannot use MTL. Start the child before `mtl_open()`.
- MTL never calls your code. So you need no locks because of MTL.

## One Thread for Each Session

This is the simplest way, and good for a few sessions. The thread waits in acquire. Take a short timeout,
for example 100 ms, and look each time if the program shall stop:

```c
while (!stopped) {
  ret = mtl_frame_acquire(rx, &frame, MTL_MS(100));
  if (ret == -ETIMEDOUT) continue;
```

## One Thread for All Sessions

One thread can wait for many sessions, sockets and timers with `poll()`. MTL tells the news through an
**eventfd**. This is a small counter of Linux that a thread can wait for. Make one, and give it to each session:

<!-- code: app/sample/session/live_rx.c -->
```c
int wake_fd = eventfd(0, EFD_NONBLOCK);
```

<!-- code: app/sample/session/live_rx.c -->
```c
configs[i].wake_fd = wake_fd; /* one for all */
```

Then wait. After each wake-up first read the eventfd, then take all frames of all sessions:

<!-- code: app/sample/session/live_rx.c -->
```c
struct pollfd fd = {.fd = wake_fd, .events = POLLIN};
eventfd_t news;
if (poll(&fd, 1, 1000) <= 0) continue; /* nothing for a second, or a signal */
eventfd_read(wake_fd, &news);          /* first this, then all frames */

for (int i = 0; i < STREAMS; i++) {
  struct mtl_frame* frame;
  int ret;
  while ((ret = mtl_frame_acquire(rx[i], &frame, 0)) == 0) {
    take(i, frame);
    mtl_frame_release(frame);
  }
  if (ret != -ETIMEDOUT) return ret;
}
```

Keep this order. If you read the eventfd last, you can lose a wake-up and wait too long.

A sender can do the same. Then the wake-up means that a frame is free.

To stop the thread from another one, write to the eventfd: `eventfd_write(wake_fd, 1)`.

If several threads work, give each its own eventfd: only one thread may read an eventfd.

## How Long May Your Code Take?

Your thread must be ready again before MTL has no frame left. At 50 pictures per second a frame takes 20 ms.
With `frame_count = 3` a receiver can hold one frame, while one is ready and one is being filled.

| Your work on one picture takes | Do |
| --- | --- |
| less than a frame time | nothing |
| sometimes more, for example a write to a disk | a larger `frame_count`, up to 8 for video |
| always more | several threads. Each acquires, works, and releases |

A sender must submit its frames in the order of the acquires. So with several threads, let one thread submit.

## CPUs

MTL has its own thread that looks at the network all the time. It needs a CPU for itself, and more of
them if there are many large streams. So a program needs at least two CPUs.

Two programs must not use the same CPU for this. Programs of one user look for a free one by themselves. For several
programs choose one of these, so that it is sure:

- **MtlManager** is a service that gives out the CPUs. This is the recommended way. Start it once on the computer: see the
  [Run Guide](../getting_started/run.md#6-start-the-mtlmanager).
- **`taskset`**: `taskset -c 0,1 ./program`, and other CPUs for the next one.

If the log says `processes can share lcores`, neither is enough: see the [Run Guide](../getting_started/run.md#6-start-the-mtlmanager).

Two programs cannot share a port of a card either: give each its own VF.

**When is `mtl_open()` not enough?** It has no settings. Use `mtl_init()`, and then the same session calls, if you need:

- a DMA engine
- the PTP of MTL, or your own clock
- AF_XDP
- a start without a link
- more than 15 video sessions on a port

To choose the CPUs of MTL, the environment variable `MTL_LCORE_ARGUMENT=10-15` is enough.

## The End

![Stop your threads, release all frames, free the sessions, close.](../png/guide/closing.svg)

1. Stop your threads. No call of the API may run any more.
2. Release all frames that you hold.
3. Free each session. If the sender and receiver are in one program, free the sender first.
4. Close MTL with `mtl_close()`. `mtl_uninit()` is only for `mtl_init()`. If you called `mtl_open()` twice, close twice.

A sender still has frames that wait for their time. The timeout of the free says how long it may wait for them:

<!-- code: app/sample/session/play_file.c -->
```c
if (tx) mtl_session_free(tx, MTL_MS(1000)); /* waits until the last picture has left */
```

You need no sleep before it: the free also waits for the last packets. So it can take a second or more
longer than its timeout, also with 0, and many seconds if the port sends nothing.

| `mtl_session_free()` returns | Meaning |
| --- | --- |
| 0 | The session is gone |
| `-ETIMEDOUT` | It is gone too, but MTL does not know if the last frames were sent. A network card always keeps the last video frame, so a video sender on a card returns this each time. It is no failure |
| `-EBUSY` | You hold a frame, or a call runs. **The session is still there.** Release the frame, and free again |

`mtl_close()` returns `-EBUSY` if a session is still there, and names it.

MTL starts only once in a process. After the last `mtl_close()` you can open again, but only with the same ports.

**Next:** [Recipes](recipes.md)
