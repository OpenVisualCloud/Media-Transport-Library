# Self-hosted runner setup for MTL CI

MTL's hardware jobs run on self-hosted bare-metal runners that own the NIC they
test. This page describes the contract between those hosts and the workflows.

## Who configures what

Three layers configure a test host, and each setting belongs to one of them.
The full table is in
[`mtl-scripts.instructions.md`](../../.github/instructions/mtl-scripts.instructions.md#who-configures-what).

| Layer | When | Who does it | Examples |
| --- | --- | --- | --- |
| Host | Once, and again after each boot | Not CI: the fleet watchdog, or a person with `mtl_install.sh` and `acceptance_setup.sh` | packages, kernel command-line, hugepages, CPU governor, `vfio` access, `net.core.rmem_max`, `/mnt/media`, SSH self-login, [the environment](#the-environment-of-the-account) of the account |
| Test cycle | Start of each CI job | the `validate-host` action and the `ci:pytest-setup` steps | stop stale processes, restore the builds, check the loaded ICE driver, bind the DMA devices, the acceptance virtualenv |
| Test | One test or suite, undone after it | `gtest.sh`, the pytest fixtures | VFs on a PF, PF driver, C-states, NoCtx CPU isolation |

A CI job never installs packages and never changes a host setting. A missing
host setting fails the job, and the host owner fixes the host. A host that
silently gets repaired by each job hides the drift of its image, and two jobs
that repair it at the same time race.

The acceptance virtualenv is a test-cycle item, not a host setting. It is built
from `tests/acceptance/requirements.txt` of the checkout, it lives in the cache
of the runner user, and `task ci:pytest-setup -- ensure` builds it again when
`requirements.txt` changes. Two jobs can reach that step together, so the build
takes an `flock`. It lives outside the workspace (`~/.cache/mtl-ci`, or
`MTL_CI_VENV`), because the clean of `actions/checkout` deletes the gitignored
`tests/acceptance/.venv`. An existing `tests/acceptance/.venv` or the
`tests/acceptance/venv` that `setup_acceptance.sh` writes is used when it is
present.

## The environment of the account

The host gives these variables to the runner service and to a login shell of the account.
The jobs read them from the environment and read no file of the host. A job stops with
the name of a variable that it needs and does not have.

| Variable | Value | Needed for |
| --- | --- | --- |
| `MTL_TEST_IP_RANGE` | `192.168.11.0/25`: 128 addresses that no other account uses | the sender, the receiver and each unicast destination |
| `MTL_TEST_MCAST_RANGE` | `239.1.11.0/25`: 128 multicast groups that no other account uses. Their low 23 bits must also be unique, because the multicast MAC holds only these | each multicast destination |
| `MTL_LCORE_ARGUMENT` | a CPU list | a host with isolated CPUs |
| `EBU_IP`, `EBU_USER` | the address and the account of the [analyser](#the-ebu-list-compliance-analyser) | a job that captures |
| `EBU_PASSWORD_FILE` | the path of a file with only the password, mode 0600 | a job that captures |
| `PERF_PCI_DEVICE` | the first port of the card, or its `vendor:device` | `performance.yml`, `perf-compare.yml` |
| `SUT_IP`, `SHADOW_IP`, `SHADOW_USER` | the address of this host, and the address and the account of the other one | a job on a pair of hosts |

The password is in a file, because each step of a job can print its environment. Only the
code that logs in to the analyser reads the file.

`task ci:configure-host -- shadow` syncs the SUT's `.local_install`, `script/`, `tests/`
and its cache and host scripts to the shadow host, at the same path, and then runs
the SUT's ICE check and DMA setup there. `performance.yml` and `perf-compare.yml` run it,
and `custom-pytest.yml` with `enable_shadow_host`. `SHADOW_USER` needs the permissions of
[the account that runs the tests](#the-account-that-runs-the-tests). The VFs need no kernel module: DPDK's iavf driver is part of the
synced `.local_install`.

Only credentials for genuinely external services remain repository secrets:
`COVERITY_EMAIL`, `COVERITY_TOKEN`, and the built-in `GITHUB_TOKEN`.

## The account that runs the tests

The jobs and the tests run each command as one account, with no `sudo`. Root has all of
these permissions. Another account needs them from the host. In the code, a comment
`needs permission:` marks each command that uses one.

Capabilities, as ambient capabilities of the runner service and of the SSH sessions of
the account (the suite logs in to its own host over SSH):

| Capability | For |
| --- | --- |
| `CAP_NET_ADMIN` | link state, addresses, VF trust, `tc` rules, promiscuous mode, `ethtool --reset`, the flow rules of the kernel datapath |
| `CAP_NET_RAW` | the packet sockets of `netsniff-ng` and `tcpdump` |
| `CAP_SYS_NICE` | real-time priority and CPU affinity of the data-plane threads |
| `CAP_SYSLOG` | `dmesg`: the ice driver prints its TX scheduler there |

Files. The kernel makes new files, owned by root, for each new VF and for each
`/dev/vfio` group, so give them with a udev rule and not once at boot. A script waits up
to 5 s for the rule.

| Write access to | For |
| --- | --- |
| `sriov_numvfs`, `sriov_drivers_autoprobe` and `driver_override` of each test PF | to create and remove VFs, to bind the PF. CI resets only a card whose `sriov_numvfs` the account can write, so two accounts can share a host with one card each |
| `driver_override`, `reset` and `rss_lut_vf_attr` (out-of-tree `ice` only) of each VF of these PFs | to bind the VF, to reset it after a crash, to give it more than 16 queue pairs |
| `driver_override` of each DMA device of the account | `script/mtl_dma_setup.sh` |
| `bind` and `unbind` of the drivers `vfio-pci`, `ice`, `iavf`, `igc`, `ioatdma` and `idxd` in `/sys/bus/pci/drivers`, and `/sys/bus/pci/drivers_probe` | each driver change. `driver/unbind` of a device is the `unbind` of its driver |
| `/sys/kernel/debug/ice/<PF>/command`, and search on the directories above it | to read the TX scheduler of the card after a job |
| `/dev/vfio/<group>` of the VFs, PFs and DMA devices, also read | RxTxApp, KahawaiTest, FFmpeg and GStreamer |
| `/dev/ptp<N>` of the test ports, also read | `phc2sys` and the PTM check |
| `/var/run/imtl`, which exists | the socket of MtlManager |

The account also needs an unlimited `memlock`, write access to `/dev/hugepages`, and
`MTL_LCORE_ARGUMENT` with CPUs that the kernel isolates with both `isolcpus=` and
`nohz_full=`. Without isolated CPUs, the `isolated_cpus` cases of KahawaiTest and the
pytest cases with `cpu_isolation="require"` fail.

A job loads no module, mounts nothing, and stops no service. A bus rescan, after a port
that does not answer, needs root: the test then fails and names the port.

The host must also be ready. A message names what is missing:

| State of the host | Without it |
| --- | --- |
| Each PF is up | The tests stop |
| `mtl-manager.service` does not run | The tests stop |
| The media share is mounted | The job stops after 5 minutes |
| `/dev/shm` has 32 GiB for the media and 8 GiB for a pcap file | The tests stop |
| logind keeps the files of the account in `/dev/shm` when its last login ends: `RemoveIPC=no`, or `loginctl enable-linger` | The tests lose their media when the SSH connection drops |
| `vfio-pci` is loaded with `disable_denylist=1 disable_idle_d3=1` | The DMA setup and the `e830_pf` cases stop |
| The out-of-tree `ice` of `ICE_VER` in `versions.env` is loaded (E8xx hosts) | The job stops |

## NIC labels

A runner label is a claim about hardware, so it is verified rather than trusted:
`task ci:pytest-setup -- pci` resolves the label against `lspci` and fails with
the list of Intel network devices actually present when the card is not there.

| Label  | Device IDs (8086:)        | Notes                                     |
| ------ | ------------------------- | ----------------------------------------- |
| `e810` | 1592, 1593, 159b          | ICE                                       |
| `e830` | 12d2, 12d3                | ICE                                       |
| `e825` | 579d, 579e                | ICE                                       |
| `e835` | 1249, 124a                | ICE                                       |
| `i225` | 15f2, 15f3, 15f8, 0d9f, 3100 | IGC, 2.5 GbE, no SR-IOV                |
| `i226` | 125b, 125c, 125d, 3102    | IGC, 2.5 GbE, no SR-IOV                   |

### Datapath follows the card, not the job

A DPDK port belongs to one process, so a test that transmits and receives needs
two of them. The i225/i226 cards have no virtual functions to hand out, so
`task ci:pytest-setup -- pci` resolves the datapath from the ports it actually
finds instead of the job declaring one:

| Ports found        | Datapath | How the tests attach                     |
| ------------------ | -------- | ---------------------------------------- |
| SR-IOV card        | `VF`     | two VFs of one PF                        |
| two ports, no VFs  | `PF`     | the two PFs                              |
| one port, no VFs   | `KERNEL` | MTL's kernel socket, `kernel:<ifname>`   |

`KERNEL` is the only datapath a single-port card has: transmitter and receiver
are two sockets on the one interface. It is slower than DPDK, so it is never
chosen for a card with two ports. The resolved value is exported as
`INTERFACE_TYPE` and reaches the framework through `test_config.yaml`.

### The label also decides whether ICE is needed

Only the E8xx family is served by the out-of-tree ICE driver. `task ci:ice-required`
answers for the label in `NIC`, and `.github/actions/validate-host` skips both
the ICE validation and the driver alignment when the answer is `false` — an
i225 runner neither needs a kernel module built for a card it does not have, nor
should fail because that artifact was built for a different kernel. An unlabeled
runner (the performance rig) is assumed to need it, which is what every job did
before this existed.

#### On an E8xx host the out-of-tree ICE driver is not optional

The in-tree `ice` of a distribution kernel loads, brings the link up and carries
traffic, so a host that never had the out-of-tree module aligned looks healthy. It
is not: the VF rate limiter MTL paces with is a capability the PF grants, and
only the out-of-tree build offers it. Under the in-tree driver the VF negotiates no
QoS capability, `vf->qos_cap` in DPDK's iavf PMD stays NULL, and MTL's TM pacing
path — `dev_if_init_pacing` selecting `ST21_TX_PACING_WAY_RL`, then
`dev_rl_init_nonleaf_nodes` calling `rte_tm_node_add` — dereferences it. The
symptom is a `SIGSEGV` in `iavf_tm_node_add` a minute or two into the first test,
right after `dev_if_init_pacing(0), try rl as drv support TM` in the log, with
nothing tying it to the driver. `rte_tm_capabilities_get` is no help as a
pre-check: the iavf implementation reads the same pointer in its first
instructions.

The host loads the driver at boot. A job changes no module: the validation action
runs `ci:activate-ice` on the test host and on a configured shadow host, and it
fails when the loaded `ice` is not the release of `ICE_VER` in `versions.env`.

`ci:activate-ice` also stops when the kernel had an oops since boot: bit 7 (`D`) of `/proc/sys/kernel/tainted` is set. After an oops, a
driver can hold a lock for ever, and a write to `sriov_numvfs` then blocks the
job until its timeout. Read the oops in the kernel log, then reboot the host.

After a change of the driver, verify that each expected PF has a kernel netdev and
that the capture PF exposes a PHC and hardware RX timestamping (`ethtool -T`).
A loaded module alone does not establish capture readiness.

#### A capture leg needs both ports cabled

`gen_config.py` takes the sniff device from the second `--pci_device` entry, which
on an E8xx runner is the card's second port, and the acceptance framework builds
one VF per port: on a two-port E830 the transmitter lands on a VF of port 0 and
the receiver on a VF of port 1. Both therefore need a link. With only the first
port cabled, MTL reports `dev_detect_link(1), link not connected for
0000:<bus>:11.0` and `mt_dev_create` fails with `-5` before any traffic; with the
first port cabled but nothing on the second, traffic flows and the capture stays
empty, which EBU LIST returns as a report with `total_streams: 0` and no compliance
verdict. Neither is an MTL fault, and neither is visible from the
label — a runner advertising `e830` has to be cabled port to port as well as
carrying the card.

#### The NoCtx strict pacing cases need both ports cabled

The NoCtx run transmits on one port and receives on the other. The six strict
pacing cases need the NIC RX timestamp. Only traffic that crossed the wire has
this timestamp. Thus, the cases fail if the second port has no link or connects
to a different port.

#### The ST 2022-7 leg needs both ports cabled too

The performance rig carries no NIC label, so `performance.yml` resolves its card
from `PERF_PCI_DEVICE` (`task ci:pytest-setup -- pci-env`) rather
than from a label. One entry there is enough: the step asks `lspci` how many
ports the named card has and declares two of them, because a redundant session
needs a second interface to put its second leg on and `gen_config.py` numbers
`interface_index` within a `vendor:device` group. Two is also the ceiling — index
0 becomes `host.vfs` and index 1 `host.vfs_r`, and nothing reads a third, so a
card with more ports still declares two. The exception is perf-compare with
`nics` other than `single`, which asks for four (`PERF_PORTS=4`): both ports of the
second card, so both perf hosts need that card cabled port to port like the first,
with its node's cores isolated alike
([perf_compare.md](perf_compare.md#34-two-nics)). Naming a single port instead
leaves `conftest.py` no port to build `host.vfs_r` on, and every `*_redundant`
case skips with `Redundant requires VFs on TX port 1` inside a run that reports
success.

So port 1 of the perf pair has to be cabled port to port, like the capture leg
above — but a dark port 1 here shows up as a run that hangs past its timeout
rather than as a link error. The redundant leg is live traffic, so MTL resolves
its destination MAC by ARP and waits `arp_timeout_ms` (60 s) for a reply, and a
timed-out lookup is not remembered, so every session of the run pays the wait
again. A single-port card is handled: it yields one entry and the redundant cases
keep skipping, honestly, instead of failing against a port the host does not have.

#### The perf pair needs a link of its own

A receive case near the session ceiling fills the SUT's 100G port. A switch that
floods multicast across its VLAN puts every other runner's ST 2110 tests on that
port as well, and once the two together exceed it the switch drops packets on the
way to the SUT: the iteration reads `0/N` while the SUT dropped nothing, and the
night's maximum drops by up to half. The sweep compares the MAC counters of the two
ports and re-runs an RX iteration that failed only because packets were lost
between them, failing the case after three such attempts, so a shared link costs
time and failed runs rather than wrong numbers. Only a link of its own gives a
result every night: put the four perf ports in a VLAN of their own, or cable the
two hosts back to back. To check, run this twice on the SUT, for the netdev of
its perf port, while other runners are busy; it must advance by no more than the
few packets a second of PTP and STP:

```bash
ethtool -S <perf-port-netdev> | grep rx_multicast.nic
```

### The i225 leg of the smoke suite

2.5 Gbps of link means only the `low_bandwidth` subset fits: ST 2110-22, ST
2110-20 at up to 1080p29, ST 2110-30 and ST 2110-40. That subset is the `i225`
leg of the `smoke-tests-bare-metal` matrix, running concurrently with the E8xx
legs. The card has no third port to sniff with, so the leg sets `no_capture` and
carries no EBU compliance verdict, and it is `continue-on-error` while the
platform is being brought up.

The label was served by nothing until `mtl-runner-12` came online on 2026-08-21,
so the leg was queued-and-cancelled on every run before that and looked like a
failure.

Turning capture on for this leg takes more than dropping `no_capture`, and the
failure mode if you only drop it is total: `gen_config.py` derives the sniff
device from the *second* `--pci_device` entry, a single-port card has only one, so
neither branch runs and no `capture_cfg` is written at all — which the
`pcap_capture` fixture reads as "compliance is required and this host is
misconfigured" and fails every test that uses the fixture. What is missing is a
way for `gen_config.py` to say "capture on the DUT interface itself". That is
sound on this card specifically, because a single-port i225 runs MTL's
kernel-socket datapath, where the traffic stays visible to `AF_PACKET` instead of
being taken over by DPDK, and `conftest._select_sniff_interface` already falls
back to the DUT interface when no sniff device is named.

## A DPDK artifact remembers the path it was built at

The build job installs DPDK under its own workspace, and meson bakes that prefix
into the install: `libdpdk.pc` records it, and `librte_eal` records
`RTE_EAL_PMD_PATH`, `<prefix>/lib/<arch>/dpdk/pmds-<abi>`, as the one directory
EAL loads drivers from. There is no environment override for it.

When the runner that builds and the runner that tests keep their workspace at the
same path, this is invisible. When they do not — a different `_work` root, or a
local run that builds in a container and tests on the host that owns the card —
no driver registers and the first failure is inside `mtl_init`:

```text
Error: mt_mempool_create_by_ops(1), fail(Invalid argument) for T_P0_SYS, n 2047
Error: mtl_init, st dev if init fail -12
```

The mempool, not the NIC, because the mempool ops MTL asks for (`stack`) ship as
a plugin like every driver. So when the baked directory does not exist, MTL looks
for the same `dpdk/pmds-<abi>` beside the `librte_eal` it actually loaded and
passes it to EAL with `-d` (`dev_eal_pmd_dir` in `lib/src/dev/mt_dev.c`). A tree
restored or moved anywhere loads its own drivers, in CI jobs and in the acceptance
tests over SSH alike. Earlier versions linked the baked path to the restored
drivers instead. Such a leftover link keeps a runner on another tree's drivers, so
`task ci:configure-host -- dpdk-plugins` fails the job when it finds one, and the
host owner removes it.

The plugin registry has no such fallback. `build.sh` writes
`.local_install/conf/kahawai.json` with the absolute plugin paths of the build
job's workspace, the MTL cache carries it, and every job points
`KAHAWAI_CFG_PATH` at it. So the build and test runners must keep the workspace
at the same path. When they do not, `task ci:validate-dependencies` fails with
`enables a plugin that is not installed`.

## The EBU LIST compliance analyser

The acceptance framework does not judge ST 2110 compliance itself. The
`pcap_capture` fixture records the stream with `netsniff-ng`, posts the pcap to an
EBU LIST instance, and reads the verdict out of the returned report
(`tests/acceptance/mtl_engine/pcap_compliance.py`). A host with no reachable
analyser therefore produces no verdict, and says so late, inside a test.

`task ci:ebu-list -- verify` checks it up front: that `netsniff-ng` is installed
and that a capture starts on the second port of `PCI_DEVICE`, and that the instance in
`EBU_IP` returns a token for `EBU_USER`. Like every other CI-facing check it installs
nothing and fails with one line that names what is missing.

EBU LIST is a Docker Compose stack. On the fleet, the watchdog writes and starts
the stack on a host with `EBU_LIST_ROLE=server`. The stack publishes port 80
through an nginx proxy, so a host running its own analyser sets
`EBU_IP=127.0.0.1`.

pi-list has no self-service registration, so the account named by `EBU_USER` has
to be created once against the running instance — the web UI has no sign-up form
either, and the API endpoint is `POST /user/register`, not the `/auth/register`
that its sibling `/auth/login` suggests:

```bash
curl --noproxy '*' -X POST -H 'Content-Type: application/json' \
  -d '{"username": "gta", "password": "..."}' http://127.0.0.1/user/register
```

Use `--noproxy` (or `no_proxy`) for anything aimed at the analyser: a lab host
exports `http_proxy` for internet access, and without it an upload to a lab
address is handed to a proxy that cannot route there. The Python client avoids
the same trap by setting `session.trust_env = False`.

### TAI and capture clock requirements

The sender's media clock is `CLOCK_TAI` (`app_platform.h`, and the FFmpeg
plugin's `ptp_get_time_fn`), so the capture PHC has to sit on the same clock.
The suite therefore reads the host's live TAI-UTC offset at capture time and
passes it to `phc2sys -O`, instead of imposing an offset of its own. What
matters is that sender and capture agree, not what the offset is: a host that
reports 0 puts both on UTC.

Do not set the kernel offset from a job. It is host-wide state, and the fleet
watchdog cron re-asserts its own expected value every ten minutes; a job that
disagrees loses the race mid-run, and every `CLOCK_TAI` reader on the host --
including a session that is streaming -- sees the media clock jump by the
leap-second offset. Change the watchdog's expected value if the fleet needs a
different one.

A PF probed ahead of its shared-clock owner comes up without hardware RX
timestamps or a PHC, until it is bound to `ice` again. `ci:activate-ice` reports
such a PF and does not fail: only the sniff PF's timestamps reach a verdict, and the
acceptance suite gates that interface itself — a capture clock that will not
synchronise blocks the test. PTP tests and hosts using `capture_cfg.phc_sync:
false` need their configured clock arrangement verified rather than an additional
competing `phc2sys` process.

### Proving the chain without a working transmitter

`task ci:ebu-list -- verify` proves the analyser answers, not that a capture off
this host's wire reaches it and comes back judged. To prove the whole chain when
MTL itself cannot transmit, replay a known-good ST 2110 capture onto the interface
and capture it back. Public vendor samples live in the
[`ST2110_pcap_zoo`](https://github.com/NEOAdvancedTechnology/ST2110_pcap_zoo)
repository; this needs `tcpreplay`, which is not otherwise a host prerequisite.

```bash
gh api repos/NEOAdvancedTechnology/ST2110_pcap_zoo/contents/ST2110-20_720p_59_94_color_bars.pcap \
  -H 'Accept: application/vnd.github.raw' >/tmp/st2110.pcap
sudo netsniff-ng --silent --in "${IFACE}" --out /tmp/replay.pcap -T 0xa1b23c4d \
  --num 10001 'udp and dst 239.0.0.1' &
sudo tcpreplay --preload-pcap --intf1="${IFACE}" /tmp/st2110.pcap
python3 tests/acceptance/compliance/upload_pcap.py --ip "${EBU_IP}" \
  --user "${EBU_USER}" --pcap /tmp/replay.pcap <"${EBU_PASSWORD_FILE}"
```

A working chain reports `video_streams: 1` and a `media_specific` block carrying
the raster, sampling and depth that were on the wire. Do not expect a *compliant*
verdict from a replay: `tcpreplay` does not reproduce the sender's ST 2110-21
pacing, and the vendor samples are real senders rather than ideal ones, so the
timing checks legitimately fail. `media_type: video` plus a correct
`media_specific` is what this test is for.

### Capture needs privilege, and it fails quietly without it

`netsniff-ng` opens a `PF_PACKET` socket and sets promiscuous mode, so it needs
`CAP_NET_RAW` and `CAP_NET_ADMIN`. Without them it prints `Creation of PF socket
failed`, and some versions then **exit 0**. The verify step starts a capture for 3 seconds and fails when it does not keep running.

## The DMA channels that host validation serves

`script/mtl_dma_setup.sh reset` serves two DMA channels on each NUMA node, on the
test host and on the shadow host. It first unbinds each channel from vfio-pci,
except a channel that a process holds, so a job starts from the same state.
Then it binds a channel that has no driver, and it takes a channel from `idxd`.
The gtest suite and the pytest suite give `--dma_auto` to the library, and the
library takes the channels on the NUMA node of the ports.

Taking them is the whole point, because a stock host serves none. Every DSA
device comes up on `idxd`, so a step that refused to touch those refused every
host in the fleet — and it refused the leg, not just the DMA cases, which cost
three gtest legs a round for nothing.

Two facts make this work:

- `vfio-pci` carries a denylist that includes Intel DSA (`8086:0b25`), and a bind
  against a denylisted device ends in `Cannot bind to driver vfio-pci: [Errno
  22]` with `exists in vfio-pci device denylist, driver probing disallowed` in
  `dmesg`. `disable_denylist=1` turns it off, and the parameter is `0444` once
  the module is loaded. So the host sets it at boot, and the step fails without it.
- `idxd` releases a DSA device on request. On the EMR host this was proven on
  (kernel 6.8) `dpdk-devbind.py -b vfio-pci` moved one over with `dmesg` reading
  `device denylist disabled - allowing device 8086:0b25`, and all 17 `Dma` gtest
  cases then passed on it.

`dpdk-devbind.py --status-dev dma` is the check: two entries reading
`drv=vfio-pci` on the same NUMA node as the test card. A host that ends up with
fewer runs the suite anyway — the cases that copy with DMA ask the library for a
channel and report themselves skipped when there is none, so the alternative is
running nothing at all.

The node the channels are on is a requirement and not a preference. MTL grants a
session a channel of the port's own socket and no other
([`dma.md` section 3.4](../features/dma.md#34-dma-socket)), while the suite's
`st_test_dma_available` only counts the channels that registered — so a channel
from another node is worse than no channel at all: the DMA cases neither skip
themselves nor offload, they check the offload path's expectations against a
plain `memcpy`. Both halves of the job therefore take the ports' own node and
nothing else. An E810 host whose card sits on NUMA 2 while its channels sit on 0
and 1 failed `St20_rx.digest_ooo_slice_4320p` with 143 incomplete frames against
a limit of 16 for exactly this reason, and now runs the leg without DMA offload
instead.

A platform that lists no DMA device at all needs its DSA or CBDMA engines
enabled in the BIOS first. The options of `vfio-pci`, which need a reboot when
the module is loaded:

```bash
echo 'options vfio-pci disable_denylist=1 disable_idle_d3=1' | sudo tee /etc/modprobe.d/vfio-pci.conf
```

## Test hosts need hugepages

Each NUMA node needs at least 2048 x 2 MB hugepages. Every gtest process is a
DPDK process. EAL stops with `Cannot get hugepage information` without these
pages. A reboot clears a reservation that is not on the kernel command-line.

The floor is per node, not per host. EAL allocates a port's pools on the port's
node, and a global count is split evenly across nodes, so 2048 pages on a
two-node host leave 2 GiB beside the NIC. `NoCtxTest.init_128_queues` needs about
2.8 GiB there and fails `mtl_init` with ENOMEM on less.

Hugepages are a host setting. The host reserves them; `gtest.sh` and the pytest
session only check that free pages exist, and fail when there are none.

## The VFIO group nodes are handed to the test account by the suite

A VF is bound to `vfio-pci` by root, and the `/dev/vfio/<group>` node the kernel
creates with it is `0600 root:root` unless the host carries the udev rule from
[`run.md` section 3](../getting_started/run.md#3-give-your-user-access-to-vfio).
The acceptance suite reaches the DUT over SSH as an unprivileged account, so on a
host without that rule every case dies in EAL with

```text
EAL: Cannot open /dev/vfio/468: Permission denied
PCI_BUS: Requested device 0000:38:01.0 cannot be used
```

which reads as a binding problem and is a file mode. Three E8xx hosts of the
fleet lost a whole smoke leg to it in one round while a fourth, which happens to
carry the rule, passed.

`Nicctl.grant_vfio_access` now hands those nodes to the account the suite
connects as, in the same session that created the VFs. The udev rule is still
worth having — it is the general answer for anyone running MTL by hand — but it
is no longer a prerequisite for a CI host, and it could not be a complete one
anyway: the node is recreated with root ownership every time the VFs are.

## Host image prerequisites the jobs check but cannot fix

Because jobs install nothing, a gap in the host image surfaces as a failed check
with the command that closes it. `task ebpf:check` is that check for the build
toolchain — headers, tools and kernel configuration alike — and it names the
package to install for each thing it finds missing, so run it on a new host
before wiring it into the fleet.

It answers for two different consumers, so it takes a scope. `task ebpf:check`
is everything needed to build and run the eBPF/XDP paths, which is what to run
before `task ebpf:install`. `task ebpf:check-build` is the subset a plain MTL
build consumes: the `libelf` and `zlib` that `libdpdk.pc` names in
`Requires.private`, and `make`. The build job runs the latter, because it builds
DPDK, MTL and the plugins and never builds xdp-tools — held to the full set it
failed on `cap-ng.h`, a header nothing it compiles includes.

Three prerequisites are easy to miss:

- `libelf-dev`. `.local_install/dpdk`'s `libdpdk.pc` lists `libelf` in
  `Requires.private`, so `pkg-config --exists libdpdk` — and therefore every
  build against the restored DPDK — fails without it, even though DPDK itself is
  already built.
- `libcap-ng-dev`. `xdp-tools` links `libcap-ng` to drop capabilities, so the
  manager's eBPF/XDP objects do not build without it. A host provisioned before
  the eBPF path was wired into the manager will have every other prerequisite
  and still fail `task ebpf:check` on this one; the full apt line for the XDP
  toolchain is in [`xdp.md`](../experimental/xdp.md). A host that only builds MTL does not need
  it, which is what the build scope above is for.
- `python3-venv`. Debian and Ubuntu keep the venv module out of `python3`, and
  `python3 -m venv` stops on "ensurepip is not available". The job builds the
  acceptance virtualenv with `python3 -m venv` only.
- **an SSH login to itself.** The framework talks to the DUT over SSH even when
  the DUT is the runner: `gen_config.py` writes `ip_address: 127.0.0.1` with
  `connection_type: SSHConnection`, and mfd_connect opens a paramiko session
  before the first case. So the test account needs its own public key in its own
  `authorized_keys` (`ssh-keygen -t ed25519 -N '' -f ~/.ssh/id_ed25519`, then
  `cat ~/.ssh/id_ed25519.pub >> ~/.ssh/authorized_keys` with `~/.ssh` at mode
  700 and the file at 600 — sshd's `StrictModes` ignores a key that anyone else
  in the group could have written). Not `ssh-copy-id`: it authenticates before
  it copies, and a fleet host that offers publickey only cannot let it in to do
  the work, which is the very failure being fixed. Worth checking deliberately, because
  the failure names the wrong thing: paramiko is handed the key *and* the empty
  password `gen_config.py` always writes, and it tries the password last, so a key
  it cannot use is reported two minutes in as
  `BadAuthenticationType: allowed types: ['publickey']` — a password problem on a
  host that has no password. `task ci:pytest-setup -- connection` is one second of
  `ssh` instead, in its own step, and prints what `ssh` said.
- the media assets. The tests read ST 2110 source files from `media_path`
  (`/mnt/media` by default), normally the lab's NFS share. `task ci:media-assets
  -- verify` lists each file a suite reads and fails when one is missing. It gives the
  host 5 minutes to mount the share, and does not mount it. The test
  jobs run it, because a case whose file is absent skips, and a host that lost
  the share would otherwise report a green leg that transmitted nothing.
  `MEDIA_ASSET_SET=perf` selects the sources of the performance sweep.
- `bpftrace` on both perf hosts. `perf-compare.yml` measures its two builds through
  USDT, and the job fails when it copies the builds to the companion if a host lacks
  it. Optionally a `linux-tools-<version>` package on both, for the `perf stat` rows:
  the case takes the first perf that counts every event, `/usr/bin/perf` or else the
  newest installed `linux-tools` one, which may be another kernel's, and measures a
  host without one without those rows. Design and isolation:
  [perf_compare.md](perf_compare.md).

## A test leg that waits for the fleet

The bare-metal test jobs do not build their own artifacts: in each of
`cicd-pr-check.yml`, `nightly.yml`, `performance.yml` and `custom-pytest.yml`,
the smoke, gtest and pytest legs need the `build` job of the same run, start
only when it is green, and download its install trees as the artifact
`mtl-build`. No job polls for another workflow. While the build host is busy,
the `build` job and the legs after it stay queued; the queue in front of the build
host is often longer than the build itself.

A build that ran and failed skips the legs, and the `*-result` check fails
with the reason "failed or did not run". A build that never left the queue
fails at its own `timeout-minutes`, or stays queued until GitHub cancels it.
Either way the commit was never tested: re-run the workflow once a runner is
back; there is nothing to fix in the change.

Worth knowing when reading such a run: a queued job holds no runner, so the leg
that never started is invisible in the Actions UI beyond its own spinner, and
`gh run view <id> --json jobs` reports `runnerName` empty for it. The way to see
which host carries a label is the jobs API of the last run that did get picked
up.
