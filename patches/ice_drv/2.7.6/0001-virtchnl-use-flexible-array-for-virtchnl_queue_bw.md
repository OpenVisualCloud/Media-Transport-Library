# 0001 virtchnl: use flexible array for virtchnl_queue_bw

`struct virtchnl_queues_bw_cfg` declares its trailing element array as `struct virtchnl_queue_bw cfg[1]`.
On kernels built with `CONFIG_UBSAN_BOUNDS_STRICT=y`, indexing `qbw->cfg[i]` for `i >= 1` in `ice_vc_cfg_q_bw()` triggers a UBSAN array-index-out-of-bounds warning on every multi-queue bandwidth message.

The patch changes `cfg[1]` to a C99 flexible array member `cfg[]` and adjusts the structure length check and `struct_size()` calls.
The wire layout and accepted message lengths do not change.

## What breaks

Whenever a VF sends `VIRTCHNL_OP_CONFIG_QUEUE_BW` for two or more queues, `ice_vc_cfg_q_bw()` indexes `qbw->cfg[1]` and higher across lines 3641 to 3682 of `src/ice_virtchnl.c`.
Ubuntu 24.04 kernels (`6.8.0-*-generic`) enable `CONFIG_UBSAN_BOUNDS=y` and `CONFIG_UBSAN_BOUNDS_STRICT=y`.
Each call logs multiple kernel UBSAN traces:

```text
UBSAN: array-index-out-of-bounds in .../ice-2.7.6/src/ice_virtchnl.c:3641
index 1 is out of range for type 'virtchnl_queue_bw [1]'
```

Across 9 E800 CI runners, this produced 3,484 UBSAN hits in `dmesg`.

## Root cause

1. `src/virtchnl.h` defines `struct virtchnl_queues_bw_cfg` with `u16 vsi_id`, `u16 num_queues`, and `struct virtchnl_queue_bw cfg[1]`.
2. Under `CONFIG_UBSAN_BOUNDS_STRICT`, the compiler treats a `[1]` trailing array as a fixed one-element array rather than a flexible array.
3. The compiler inserts `__ubsan_handle_out_of_bounds` checks at each `qbw->cfg[i]` access in `ice_vc_cfg_q_bw()`.
4. Intel already converted most other variable-length structures in `src/virtchnl.h` (including `struct virtchnl_queue_chunks`) to `[]`, but left `virtchnl_queues_bw_cfg` with `[1]`.

## Fix and wire ABI preservation

- Replace `struct virtchnl_queue_bw cfg[1]` with `struct virtchnl_queue_bw cfg[]`.
- Update `VIRTCHNL_CHECK_STRUCT_LEN(4, virtchnl_queues_bw_cfg)` to assert the 4-byte header size at compile time and define `virtchnl_queues_bw_cfg_LEGACY_SIZEOF` as `16`.
- In `virtchnl_vc_validate_vf_msg()`, set the minimum length to `virtchnl_queues_bw_cfg_LEGACY_SIZEOF` and compute `valid_len` with `struct_size(q_bw, cfg, q_bw->num_queues)`.
- In `ice_vc_cfg_q_bw()`, replace `struct_size(qbw, cfg, qbw->num_queues - 1)` with `struct_size(qbw, cfg, qbw->num_queues)`.

`struct virtchnl_queue_bw` is 12 bytes with 4-byte alignment, and the 4-byte header (`vsi_id` and `num_queues`) needs no padding before `cfg`.
Both before and after this patch, `offsetof(struct virtchnl_queues_bw_cfg, cfg)` is 4 bytes and a message for `N` queues is `4 + 12 * N` bytes.

Other `[1]` arrays still remain in `src/virtchnl.h` (`virtchnl_qos_cap_list`, `virtchnl_queue_tc_mapping`, `virtchnl_dcf_vsi_map`, `virtchnl_dcf_bw_cfg_list`, `virtchnl_phc_pins`, `virtchnl_cgu_pins`, `virtchnl_hqos_cfg_list`).
MTL does not invoke those opcodes, so this patch stays scoped to `virtchnl_queues_bw_cfg`.

## Why MTL carries the patch

MTL sends `VIRTCHNL_OP_CONFIG_QUEUE_BW` for multi-queue rate-limit pacing on every E800 VF session.
Drop this patch when the Intel out-of-tree `ice` release converts `virtchnl_queues_bw_cfg.cfg` to a flexible array.
