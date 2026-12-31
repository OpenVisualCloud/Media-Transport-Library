---
description: "Use when the user asks to RUN, collect, debug, or diagnose pytest cases under tests/acceptance/tests/single/ (st20p, st22p, st30p, st40, st40p, ffmpeg, gstreamer, dma, ptp, rss_mode, rx_timing, udp, virtio_user, xdp, kernel_socket); running by marker (-m smoke/-m nightly); investigating logs under tests/acceptance/logs/. For AUTHORING new cases see mtl-acceptance-authoring.instructions.md. For host setup (build, hugepages, NFS, configs): call `.github/scripts/acceptance_setup.sh status`/`setup` (interactive, prompts for NFS/PF/EBU choices) or the `mtl-acceptance-setup` MCP tools directly — no dedicated agent."
name: "MTL Acceptance Tests — Run Tests"
applyTo: "tests/acceptance/tests/single/**"
---

# Running MTL Validation pytest

Scope: `tests/acceptance/tests/single/` only. `dual/` needs two hosts.

## Health check first

```bash
./.github/scripts/acceptance_setup.sh status    # read-only; names the broken stage
```

This covers kernel/CPU, hugepages, governor, ICE driver, NIC PFs,
`.local_install` build state, NFS media, venv, and configs. Repair with
`setup --base-only` (build/driver/hugepages) or `setup --pytest-only`
(NFS, SSH, venv, configs); both are idempotent. Rows tagged **(setup)** below
are all fixed this way. Full reference:
[acceptance_quickstart.md](../../doc/development/acceptance_quickstart.md).

**Pytest needs `.local_install/mtl/bin/{MtlManager,RxTxApp}`, NOT `build/manager/MtlManager`
or `tests/tools/RxTxApp/build/RxTxApp`.** `tests/acceptance/mtl_engine/const.py` hardcodes
`PREFIX = ".local_install"` — every app path pytest invokes (RxTxApp, MtlManager, ffmpeg,
gstreamer) resolves under `.local_install/{mtl,ffmpeg,gstreamer}/...`, a separate tree from
the system-wide `build/` + `/usr/local` install gtest/KahawaiTest uses. Symptom when this is
missing: the `mtl_manager` fixture errors with "Failed to start MtlManager on host" even
though gtest works fine and `build/manager/MtlManager` exists.

**If `/mnt/media` is not mounted, you MUST ask the user for the NFS source** before running
setup — do not skip NFS silently. Almost every `tests/single/` test depends on files under
`/mnt/media`. Cold setup takes 7–10 min; warm < 5 s. Do not retry the script during its
first run.

Some failure rows below assume `gdb` is installed (`sudo apt install -y gdb`).

## Hard rules

- Invoke as `./venv/bin/python3 -m pytest …` from `tests/acceptance/`. No `sudo`: the suite gets its rights from the `username` of the topology. System python lacks `pytest_mfd_config` etc.
- Always pass `--topology_config=configs/topology_config.yaml --test_config=configs/test_config.yaml`.
- Tests run over **SSH-to-localhost** even on a single host, as the `username` of the topology: an account with [the permissions of the tests](../../doc/development/ci_runner_setup.md#the-account-that-runs-the-tests), or root.
- `setup --pytest-only` prepares the root login only, and adds a key to `/root/.ssh/authorized_keys`. For a run with no root, follow [these steps](../../doc/development/acceptance_quickstart.md#setup-for-a-run-with-no-root).
- The suite refuses to start while an MtlManager of root runs: stop `mtl-manager.service` first.
- Never edit `conftest.py`, `common/`, or `mtl_engine/` to "fix" a test — fix the env/config.

## Selectors

```bash
cd tests/acceptance
PY="./venv/bin/python3 -m pytest --topology_config=configs/topology_config.yaml --test_config=configs/test_config.yaml"

$PY -m smoke -v                                              # marker
$PY tests/single/st20p/test_fps.py -m smoke --tb=short -v    # one file
$PY tests/single/st20p -v                                    # folder
$PY tests/single/st40p -k multicast -v                       # substring
$PY "tests/single/st20p/test_fps.py::test_st20p_fps[|fps = p60|-Penguin_1080p-|application = rxtxapp|]" -v   # exact (quote brackets)
$PY <selector> --collect-only -q                             # dry run
```

Selection markers: `smoke` (smallest), `nightly` (bulk single-host), `performance` (long,
hardware-bound). The full marker set is in
[Markers](../../doc/development/acceptance_quickstart.md#markers).

## Backend per category

| Category | Backend | Build artifact |
|---|---|---|
| `session_api`/`st20`/`st20p`/`st22p`/`st30p`/`st40p`/`dma`/`ptp`/`rss_mode`/`rx_timing`/`virtio_user`/`xdp`/`kernel_socket` | RxTxApp | `.local_install/mtl/bin/RxTxApp` |
| `application = ffmpeg` in a test ID, `session_api/test_ffmpeg_devices.py` | in-repo FFmpeg + MTL muxer | `.local_install/ffmpeg/bin/ffmpeg`, built by `script/mtl_build_ffmpeg_plugin.sh` (system ffmpeg unused) |
| `gstreamer/` | in-repo GStreamer plugin | `.local_install/gstreamer/gstreamer-1.0/libgstmtl_*.so`, built by `script/mtl_build_gstreamer_plugin.sh` |

## Logs

`tests/acceptance/logs/<UTC>/`, with `logs/latest` symlink. Per-test `.log` files plus
MtlManager + RxTxApp/ffmpeg/gst output and rendered JSON configs.

```bash
grep -E "EAL|hugepage|VF|RxTxApp|RemoteProcess|Traceback|err:" \
  tests/acceptance/logs/latest/*.log | head -40
```

## Failure → fix

| Symptom | Fix |
|---|---|
| `No module named pytest` / `pytest_mfd_config` | You used the system python3. Re-run with `./venv/bin/python3`. |
| `unrecognized arguments: --topology_config` | Run from `tests/acceptance/` (local `conftest.py` registers the plugin). |
| Test hung > test_time + ~30 s | Stale process. `killall -9 RxTxApp MtlManager ffmpeg gst-launch-1.0` and retry. |
| Test hung for hours, no output, idle `audio_integrity.py`, pytest in `futex_wait_queue` | The checker printed past the ~2 MiB paramiko channel window, which `mfd_connect` drains only at command exit. `audio_integrity.py` caps per-frame reports (`MAX_BAD_FRAME_REPORTS`); `video_integrity.py` reports per frame, far under. `integrity_runner.py` bounds file-mode checks at `_INTEGRITY_TIMEOUT`. |
| `is missing N frame(s) of audio within its first 5` (st30p, still PASSED) | Expected: the RX joins a stream in flight, so MTL suppresses its first short frames (`JOIN_FRAMES`/`MAX_JOIN_GAP_FRAMES` in `audio_integrity.py`). A wider gap, or one in a later segment, fails. |
| `Compliance check required ... but ebu_server is not configured` (the test FAILS) | The capture is on, but there is no EBU LIST server. Set `capture_cfg.enable: false` for a run with no verdict, or re-run setup with `--ebu-ip=`/`--ebu-user=`/`--capture-pci-device=` (ask the user first) so `ebu_server`/`capture_cfg` get populated in `test_config.yaml`, and run pytest with `EBU_PASSWORD`. |
| `netsniff-ng: command not found` | `sudo apt install -y netsniff-ng`. |
| `mtl_build_dpdk.sh: line ...: unzip: command not found` | **(setup)** Fixed: `unzip` now in base apt deps. Re-run setup. |
| `no element "mtl_st20p_tx"` (gstreamer) | **(setup)** Plugin not built. |
| `RemoteProcessInvalidState: Process is finished` (ffmpeg) | **(setup)** In-repo ffmpeg/libav not installed. |
| RxTxApp exit `127` with `error while loading shared libraries: librte_*.so.26` | **(setup)** DPDK is installed but the dynamic linker cache is stale. Re-run setup (it refreshes `ldconfig`) or run `sudo ldconfig`, then confirm `ldd .local_install/mtl/bin/RxTxApp` has no `not found`. |
| `RuntimeError: Failed to start MtlManager on host` (pytest `mtl_manager` fixture, setup error not a test failure) | **(setup)** `.local_install/mtl/bin/MtlManager` missing — the host only has the system-wide gtest build. Run `acceptance_setup.sh setup --base-only`; the `build_mtl`/`dpdk_build` MCP tools target `build/` + `/usr/local` instead, which pytest doesn't use. |
| `Media file not present on <host>: /mnt/media/...` (ERROR) | **(setup)** NFS empty/unmounted. ASK the user for the NFS source; never skip silently. |
| `cp: cannot stat /mnt/media/...` | **(setup)** Same — NFS not populated. |
| `mount: bad option ... mount.<type> helper` | **(setup)** `nfs-common` missing. |
| `SSHConnection.__init__() missing … 'password'` | **(setup)** Topology needs `password: ''`. |
| `Incorrect format … PCIDevice` / `not found on host` | **(setup)** A BDF goes in `pci_address` with no `interface_index`, a `vendor:device` in `pci_device`. |
| `TypeError: 'ExtraInfoModel' object is not subscriptable` | **(setup)** Stale `extra_info.custom_interface`. |
| `capture_cfg.sniff_pci_device=<BDF> not found` | **(setup)** The capture port is not in `network_interfaces` of the topology. Regenerate the config with `acceptance_setup.sh setup --pytest-only`. |
| EAL hugepage / VF binding error in logs | **(setup)** Hugepages exhausted or VFs not on `vfio-pci`. |
| RxTxApp `Segmentation fault` inside `iavf_tm_node_add` (after `dev_if_init_pacing(0), try rl as drv support TM`) | **(setup)** In-tree ice loaded instead of the out-of-tree ice of `versions.env::ICE_VER`. Re-run setup — the ice stage version-checks and reloads automatically. |
| RxTxApp `Segmentation fault` anywhere else | **NOT setup.** Capture `gdb -batch -ex 'bt full' .local_install/mtl/bin/RxTxApp /tmp/core.*` (or `coredumpctl gdb RxTxApp`) and report upstream as a real MTL/DPDK bug. Do **not** add a workaround. |
| RX timing parser `FPT AVG` several ms above the expected start on every case, drifting between runs | **NOT setup.** `get_interfaces_list_single("VF")` spreads the VFs over the PFs, so RX reads FPT on the other PF's clock. A case that checks absolute FPT takes both VFs on one PF: `get_interfaces_list_single("2VFxPF", count=2)`. |
| `rv_tp_init(0), can not get total packets number` (legacy `video` RX with `rx_timing_parser`) | The RX timing parser does not run on an RTP-level RX session. Keep TX RTP and set `rx_type_mode="frame"`. |
| `Permission denied (publickey)` to `<user>@127.0.0.1` | Pubkey not in `~/.ssh/authorized_keys` of the `username` in the topology. |

**(setup)** = re-run `.github/scripts/acceptance_setup.sh setup` — `--base-only` for
build/driver/hugepage problems, `--pytest-only` for NFS/SSH/venv/config problems. Both are
idempotent and safe to re-run on an already-prepared host.

If you hit something not in this table: read `logs/latest/*.log`, match against `mtl_engine/` source, fix the env, **add a row here**.

## Reporting

Selector + counts (`X passed, Y failed, Z skipped`); for each FAIL/ERROR: 1-line root cause + offending log line + path to `logs/latest/`.

## See also

Authoring new cases: [mtl-acceptance-authoring.instructions.md](mtl-acceptance-authoring.instructions.md) ·
Architecture: [doc/tests/acceptance.md](../../doc/tests/acceptance.md) ·
Setup, configuration, troubleshooting: [acceptance_quickstart.md](../../doc/development/acceptance_quickstart.md) ·
[tests/acceptance/README.md](../../tests/acceptance/README.md)
