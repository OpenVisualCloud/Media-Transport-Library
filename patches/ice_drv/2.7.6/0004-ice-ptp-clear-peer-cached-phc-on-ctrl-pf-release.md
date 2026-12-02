# 0004 ice: ptp: clear peer cached phc on ctrl pf release

When the controlling PF (PF0) is unbound to `vfio-pci` or reset, its PTP worker stops updating `cached_phc_time` for peer PFs on the same adapter.
When the controlling PF later binds back to `ice`, peer PFs still hold their old `cached_phc_time` and `cached_phc_jiffies`, triggering a false stale-update warning.

The patch clears `cached_phc_time` on all adapter ports when the clock owner stops its worker, continues across `-EAGAIN` in `ice_ptp_update_cached_phctime_all()`, and suppresses the redundant `PTP failed -95` error when no controlling PF is present.

## What breaks

MTL PF tests unbind PF0 to `vfio-pci` while PF1 stays bound to `ice`, then rebind PF0 after the test finishes.
This triggers two spurious kernel log messages:

- On PF1 when PF0 returns: `<N> msecs passed between update to cached PHC time` (for example, `170466 msecs`).
- On PF1 if it probes while PF0 is absent: `PTP unavailable: no controlling PF` followed by `PTP failed -95`.

## Root cause

1. `ice_ptp_update_cached_phctime()` warns whenever `pf->ptp.cached_phc_time != 0` and more than 2,000 ms elapsed since `cached_phc_jiffies`.
   `ice_ptp_release()` and `ice_ptp_prepare_for_reset()` cancel the clock owner worker without clearing `cached_phc_time` on peer ports in `pf->adapter->ptp_ports`.
2. `ice_ptp_update_cached_phctime_all()` breaks out of the port loop as soon as one port returns `-EAGAIN`, skipping updates for remaining ports until the next retry.
3. `ice_ptp_setup_pf()` already logs `dev_info("PTP unavailable: no controlling PF")` and returns `-EOPNOTSUPP`, and `ice_ptp_init()` then logs a redundant `dev_err("PTP failed -95")`.

## Fix

- Add `ice_ptp_clear_cached_phctime_all()` and call it after stopping the PTP worker on the source-timer owner in `ice_ptp_release()` and `ice_ptp_prepare_for_reset()`.
- In `ice_ptp_update_cached_phctime_all()`, record the error and continue updating remaining ports on `-EAGAIN`.
- In `ice_ptp_init()`, skip `dev_err("PTP failed %d", err)` when `err == -EOPNOTSUPP`.

## Why MTL carries the patch

MTL PF tests bind and unbind individual PFs to `vfio-pci` on every CI run.
Drop this patch when the Intel out-of-tree `ice` release includes these PTP cleanup fixes.
