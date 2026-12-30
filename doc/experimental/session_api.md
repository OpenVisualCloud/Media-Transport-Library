# Session API

`include/experimental/mtl_session.h` sends and receives video, compressed video, audio and
ancillary data with one set of calls. The header explains each call. The
[samples](../../app/sample/README.md) show whole programs. This page has what a program
needs only sometimes.

## The clock

All times are TAI in ns since 1970. `mtl_ptp_read_time()` reads the clock that MTL uses:

| Start | Clock |
| --- | --- |
| `mtl_open()` | `CLOCK_TAI` of the system |
| `mtl_init()` | `ptp_get_time_fn`, or the PTP of MTL, or else UTC |

TAI is 37 s ahead of UTC. Linux knows this only if a program has told it: ptp4l, phc2sys
and chrony can. Without that `CLOCK_TAI` shows UTC, and a receiver that follows PTP sees
the streams 37 s off. To check it:

```bash
python3 -c 'import time; print(time.clock_gettime(11) - time.clock_gettime(0))'
```

It prints about 37 if the offset is set, and about 0 if not.

Start ptp4l or phc2sys before your program. If the offset arrives while the program runs,
the clock jumps by 37 s. A program that only counts its frame numbers up is then 37 s too
late, and each frame is `MTL_CAUSE_LATE`. So after some late frames calculate the frame
number again from `mtl_ptp_read_time()`.

If the clock goes back by less than 1 s, frames are `MTL_CAUSE_LATE` until the old time
comes again.

## The numbers of mtl_session_get_status()

See the [statistics guide](../debugging/stats_guide.md#mtl_session_get_status).
