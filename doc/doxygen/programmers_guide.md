# Programmer's Guide

After this page you know where the guide for your program is, and the frame of each program that uses MTL.

## Which Guide?

| Your program | Guide |
| --- | --- |
| Is new | [Session API](../guide/README.md) |
| Uses `st20p_*`, `st20_*` or the like | [Move it to the session API](../guide/from_old_api.md) |
| Needs what the session API does not have yet | [Old API](../old_api/README.md) |

> **Deprecation notice:** the old API will be deprecated in the next release. Use the [session API](../guide/README.md) for new programs. [How to move](../guide/from_old_api.md) an old program.

## The Frame of a Program

| Step | Session API | Old API |
| --- | --- | --- |
| Start MTL | `mtl_open()` | `mtl_init()` |
| Create a stream | `mtl_session_create()` | for example `st20p_tx_create()` |
| Start the network | not needed | `mtl_start()`, or the flag `MTL_FLAG_DEV_AUTO_START_STOP` |
| Send or receive | `mtl_frame_acquire()`, `mtl_frame_submit()`, `mtl_frame_release()` | for example `st20p_tx_get_frame()`, `st20p_tx_put_frame()` |
| End a stream | `mtl_session_free()` | for example `st20p_tx_free()` |
| Stop MTL | `mtl_close()` | `mtl_stop()`, `mtl_uninit()` |

The [samples](../../app/sample/README.md) are whole programs that you can copy.
