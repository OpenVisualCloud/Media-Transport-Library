# 0002 ice: avoid WARN_ON on late FDIR completion after timeout

`ice_vc_fdir_irq_handler()` and `ice_vf_fdir_timer()` both call `WARN_ON_ONCE(1)` when `ICE_VF_FDIR_CTX_VALID` is already cleared.
A late hardware completion after a timeout, or a timer firing just before `timer_delete()`, triggers a kernel WARNING stack trace and sets `TAINT_WARN`.

The patch replaces those `WARN_ON_ONCE(1)` calls with `dev_dbg()`, moves `timer_setup()` to `ice_vf_fdir_init()`, updates the context under `ctx_lock`, and uses a fixed 500 ms timeout.

## What breaks

During VF Flow Director rule programming on E800 runners, `ice` logs `VF N: ctrl_vsi irq timeout` followed by a hard-IRQ kernel `WARNING` stack trace at `ice_virtchnl_fdir.c:3478`.
This taints the kernel with `W` (`TAINT_WARN`) until the host reboots.
Across `mtl-runner-1` and `mtl-runner-4`, the fleet recorded 189 `ctrl_vsi irq timeout` errors and 21 kernel `WARNING` stack traces.

## Root cause

1. `ice_vc_fdir_set_irq_ctx()` arms `rx_tmr` with `round_jiffies(msecs_to_jiffies(10) + jiffies)`.
   During the first 250 ms of every second and just before a second boundary, `round_jiffies()` falls back to about 10 ms.
   Meanwhile, `ice_prgm_fdir_fltr()` runs after `mod_timer()` and can sleep up to 10 iterations of `msleep_interruptible(1)`.
2. `ice_vc_fdir_set_irq_ctx()` also releases `ctx_lock` before populating `conf`, `v_opcode`, `stat`, and arming `rx_tmr`, and calls `timer_setup()` on every request.
3. When `ice_vf_fdir_timer()` expires first, it clears `ICE_VF_FDIR_CTX_VALID` and queues a timeout completion.
4. When hardware delivers the completion descriptor later, `ice_vc_fdir_irq_handler()` sees `ICE_VF_FDIR_CTX_VALID` is clear and executes `WARN_ON_ONCE(1)`.
5. The symmetric race occurs when `ice_vc_fdir_irq_handler()` clears `ICE_VF_FDIR_CTX_VALID` and `ice_vf_fdir_timer()` runs before `timer_delete()` completes, hitting `WARN_ON_ONCE(1)` in the timer callback and `dev_err("Unexpected inactive timer!")` in the IRQ handler.

## Fix

- Replace `WARN_ON_ONCE(1)` in `ice_vf_fdir_timer()` and `ice_vc_fdir_irq_handler()` with `dev_dbg()`.
- Downgrade the `timer_delete()` inactive message in `ice_vc_fdir_irq_handler()` from `dev_err()` to `dev_dbg()`.
- Initialize `rx_tmr` once in `ice_vf_fdir_init()` instead of calling `timer_setup()` on each request.
- Populate `ctx_irq` fields and call `mod_timer()` under `ctx_lock` with a deterministic 500 ms timeout (`jiffies + msecs_to_jiffies(500)`).

## Why MTL carries the patch

Spurious FDIR timeouts and `WARN_ON_ONCE(1)` traces fail kernel health checks and taint CI runners until reboot.
Drop this patch when the Intel out-of-tree `ice` release fixes the VF FDIR timer timeout and race handling.
