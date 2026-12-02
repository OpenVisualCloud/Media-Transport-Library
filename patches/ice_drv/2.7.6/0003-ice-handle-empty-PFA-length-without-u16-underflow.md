# 0003 ice: handle empty PFA length without u16 underflow

`ice_get_pfa_module_tlv()` computes `(u16)(pfa_len - 1)` without checking whether `pfa_len` is 0 or 1.
When an E810 adapter reports a Preserved Fields Area (PFA) length of 0, `(u16)(0 - 1)` underflows to 65535 and triggers a false 16-bit arithmetic overflow warning.

The patch returns `-ENOENT` when `pfa_len <= 1` before calling `check_add_overflow()`.

## What breaks

On E810 adapters running NVM 5.00 (`mtl-runner-2` and `mtl-runner-11`), every PF probe logs repeated warnings:

```text
PFA starts at offset N. PFA length of 0 caused 16-bit arithmetic overflow.
```

Across the fleet, this produced 124 warning lines in `dmesg`.

## Root cause

1. `ice_get_pfa_module_tlv()` reads `pfa_ptr` and `pfa_len` from Shadow RAM in `src/ice_nvm.c`.
2. Line 566 passes `(u16)(pfa_len - 1)` into `check_add_overflow(pfa_ptr, ..., &max_tlv)`.
3. When `pfa_len` is 0, `(u16)(pfa_len - 1)` wraps to `0xFFFF`, causing `check_add_overflow()` to overflow for every non-zero `pfa_ptr`, emit `dev_warn()`, and return `-EINVAL`.

## Fix

Return `-ENOENT` immediately after reading `pfa_len` when `pfa_len <= 1`.
A PFA length of 0 or 1 cannot contain any TLV entries because the length word itself consumes one word.
All callers (`ice_common.c`, `ice_main.c`, and `ice_nvm.c`) handle `-ENOENT` as a missing optional TLV.

## Why MTL carries the patch

Every `ice` module load or PF rebind on E810 NVM 5.00 runners emits false NVM overflow warnings.
Drop this patch when the Intel out-of-tree `ice` release checks for an empty PFA length before subtracting 1.
