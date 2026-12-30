# Self-hosted runner setup for MTL CI

MTL's hardware jobs run on self-hosted bare-metal runners that own the NIC they
test. This page describes the contract between those hosts and the workflows.

## Who configures what

Three layers configure a test host, and each setting belongs to one of them.
The full table is in
[`mtl-scripts.instructions.md`](../../.github/instructions/mtl-scripts.instructions.md#who-configures-what).

| Layer | When | Who does it | Examples |
| --- | --- | --- | --- |
| Host | Once, and again after each boot | Not CI: the host owner, for example with `mtl_install.sh` and `mtl_host_setup.sh` | packages, kernel command-line, hugepages, CPU governor, `vfio` access, `net.core.rmem_max`, `/mnt/media`, SSH self-login, [the environment](#the-environment-of-the-account) of the account |
| Test cycle | Start of each CI job | the `validate-host` action and the `ci:pytest-setup` steps | stop stale processes, restore the builds, bind the DMA devices, the acceptance virtualenv |
| Test | One test or suite, undone after it | `gtest.sh`, the pytest fixtures | VFs on a PF, PF driver |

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
The jobs read them from the environment and read no file of the host. `validate-host`
starts with `task ci:check-env`: one message names each variable that the job needs
and the account does not set, and the job stops. It checks no value. It also masks
`EBU_PASSWORD` in the job log.

| Variable | Value | Needed for |
| --- | --- | --- |
| `MTL_TEST_PORTS` | `0000:38:00.0,0000:38:00.1`: the PCI addresses of the ports of the account. The first two are the two ports of the card under test | each job. `gtest.sh` and `task cleanup` change no other port, and stop when the account cannot write `driver_override` of a port |
| `MTL_TEST_IP_RANGE` | `192.168.11.0/25`: 128 addresses that no other account uses | the sender, the receiver and each unicast destination |
| `MTL_TEST_MCAST_RANGE` | `239.1.11.0/25`: 128 multicast groups that no other account uses. Their low 23 bits must also be unique, because the multicast MAC holds only these | each multicast destination |
| `MTL_LCORE_ARGUMENT` | a list of isolated CPUs on the NUMA node of the ports. The lowest one runs no scheduler. Without a free CPU of the list on that node, a session on a DPDK port fails | each job. A pair of hosts needs it on both |
| `EBU_IP`, `EBU_USER`, `EBU_PASSWORD` | the address, the account and the password of the [analyser](#the-ebu-list-compliance-analyser) | a job that captures |
| `SHADOW_IP`, `SHADOW_USER` | the address and the account of the other host | a job on a pair of hosts |

The password goes on the standard input of a command, never on a command-line or in a file
that others can read: other users can read the arguments of a process, and each report is public.

A job can read all of these variables, also the job of a pull request from a fork. So the
workflows of a fork run only after a person approves them: read the diff first.

`task ci:sync-shadow-host` syncs the SUT's `.local_install`, `script/`, `.github/scripts/`,
`tests/` and `versions.env` to the shadow host, at the same path. There it stops a leftover
RxTxApp, does the port steps of `task cleanup`, and runs the DMA setup. The `run-performance`
action runs it, and `custom-pytest.yml` with `enable_shadow_host`. At its end, also when the job
is cancelled, the action runs `task ci:stop-shadow-host`, which stops RxTxApp there. `SHADOW_USER` needs the permissions of
[the account that runs the tests](#the-account-that-runs-the-tests), and its login shell must set
`MTL_TEST_PORTS` of that host. The VFs need no kernel module: DPDK's iavf driver is part of the
synced `.local_install`.

Only credentials for genuinely external services remain repository secrets:
`COVERITY_EMAIL`, `COVERITY_TOKEN`, and the built-in `GITHUB_TOKEN`.

## The account that runs the tests

The jobs and the tests run each command as one account, with no `sudo`. Root has all of
these permissions. Another account needs them from the host: see
[the example](#example-prepare-a-host). In the code, a comment
`needs permission:` marks the first command of a file that uses one.

The account of a runner must have no root: no `sudo` rule, and its key must not be in
`/root/.ssh/authorized_keys`. `acceptance_setup.sh` adds that key, except with `--base-only`:
do not use it on a runner without this flag.

Capabilities, as ambient capabilities of the runner service and of the SSH sessions of
the account (the suite logs in to its own host over SSH):

| Capability | For |
| --- | --- |
| `CAP_NET_ADMIN` | link state, addresses, VF trust, `tc` rules, promiscuous mode, `ethtool --reset`, the flow rules of the kernel datapath |
| `CAP_NET_RAW` | the packet sockets of `netsniff-ng` and `tcpdump` |
| `CAP_SYS_NICE` | real-time priority and CPU affinity of the data-plane threads |
| `CAP_SYSLOG` | `dmesg`: the ice driver prints its TX scheduler there |
| `CAP_BPF` | only for the XDP tests, on the runner with the label `xdp`: loading the XDP program |

Files. The kernel makes new files, owned by root, for each new VF and for each
`/dev/vfio` group, so give them with a udev rule and not once at boot. A script waits up
to 10 s for the rule.

| Write access to | For |
| --- | --- |
| `sriov_numvfs`, `sriov_drivers_autoprobe` and `driver_override` of each test PF | to create and remove VFs, to bind the PF. CI resets only a card of `MTL_TEST_PORTS`, so two accounts can share a host with one card each |
| `driver_override`, `reset` and `rss_lut_vf_attr` (out-of-tree `ice` only) of each VF of these PFs | to bind the VF, to reset it after a crash, to give it more than 16 queue pairs |
| `driver_override` of each DMA device of the account | `script/mtl_dma_setup.sh` |
| `bind` and `unbind` of the drivers `vfio-pci`, `ice`, `iavf`, `igc`, `ioatdma` and `idxd` in `/sys/bus/pci/drivers`, and `/sys/bus/pci/drivers_probe` | each driver change. `driver/unbind` of a device is the `unbind` of its driver |
| `/sys/kernel/debug/ice/<PF>/command`, and search on the directories above it | to read the TX scheduler of the card after a job |
| `/dev/vfio/<group>` of the VFs, PFs and DMA devices, also read | RxTxApp, KahawaiTest, FFmpeg and GStreamer. Without it, EAL stops with `Cannot open /dev/vfio/<group>: Permission denied` |
| `/dev/ptp<N>` of the test ports, also read | `phc2sys` and the PTM check |
| `/var/run/imtl`, which exists | the socket of MtlManager, `mtl_manager.sock`. The path is fixed, so two accounts of one host share it, and the last MtlManager to start has it. An MtlManager gives each CPU to one process: give each account its own `MTL_LCORE_ARGUMENT` |
| `/sys/fs/resctrl/mon_groups/mtl_perf/tasks`, only on the SUT of the performance tests, with resctrl mounted and the monitor group made | the CPU memory bandwidth of a [comparison](perf_compare.md). Without it the comparison has no such row |

These rights reach the network of the whole host, so an approved job can take the host off the
network. The checks of `MTL_TEST_PORTS` stop mistakes only, not hostile code.

The account also needs an unlimited `memlock`, and
`MTL_LCORE_ARGUMENT` with CPUs that the kernel isolates with both `isolcpus=` and
`nohz_full=`. CI checks only that the variable is set.

A job loads no module, mounts nothing, and stops no service. A test fails when a
port does not answer.

The host must also be ready. A message names what is missing:

| State of the host | Without it |
| --- | --- |
| Each PF is up | The tests stop |
| No MtlManager of root runs: `mtl-manager.service` is off | The acceptance suite refuses to start: it runs its own |
| The media share is mounted | The job stops |
| `net.core.rmem_max` is 4194304 or more | The job stops |
| [Hugepages](#test-hosts-need-hugepages) are reserved | The job stops in `task ci:check-hugepages` |
| Only for the XDP tests: the first two ports have an IPv4 address each, in one subnet. MTL takes the address of an AF_XDP port from the kernel | The tests fail |
| `/dev/shm` has 32 GiB for the media and 8 GiB for a pcap file | The tests stop |
| logind keeps the files of the account in `/dev/shm` when its last login ends: `RemoveIPC=no`, or `loginctl enable-linger` | The tests lose their media when the SSH connection drops |
| `vfio-pci` is loaded with `disable_denylist=1 disable_idle_d3=1` | The DMA setup and the PF cases of gtest stop |
| The out-of-tree `ice` of `ICE_VER` in `versions.env` is loaded (E8xx hosts) | The rate limit cases fail or crash |

### Example: prepare a host

This example is for Ubuntu 24.04, one account `ci`, and an E8xx card on `0000:38:00.0` and
`0000:38:00.1`. A developer can use their own account. Do it one time, as a user with `sudo`, in
an MTL tree.

1. Turn on the IOMMU, make the group `vfio`, give it the `/dev/vfio` nodes and the locked memory,
   and keep the hugepages. Then add the account, and stop the MtlManager service if there is one:

   ```bash
   ./script/mtl_host_setup.sh
   sudo usermod -aG vfio ci
   sudo loginctl enable-linger ci
   sudo systemctl disable --now mtl-manager.service
   ```

2. Install the packages that give and use the rights, and set the options of the kernel:

   ```bash
   sudo apt install -y libpam-cap libcap2-bin netsniff-ng linuxptp ethtool psmisc
   echo 'options vfio-pci disable_denylist=1 disable_idle_d3=1' | sudo tee /etc/modprobe.d/vfio-pci.conf
   echo vfio-pci | sudo tee /etc/modules-load.d/vfio-pci.conf
   echo 'net.core.rmem_max=4194304' | sudo tee /etc/sysctl.d/90-mtl-test.conf
   echo 'd /run/imtl 2775 root vfio -' | sudo tee /etc/tmpfiles.d/90-mtl-test.conf
   ```

3. Write [the environment of the account](#the-environment-of-the-account) to
   `/etc/mtl-test.env`. The login, the runner service and the next step read this one file:

   ```bash
   sudo install -m 0640 -g vfio /dev/stdin /etc/mtl-test.env <<'EOF'
   MTL_TEST_PORTS=0000:38:00.0,0000:38:00.1
   MTL_TEST_IP_RANGE=192.168.11.0/25
   MTL_TEST_MCAST_RANGE=239.1.11.0/25
   MTL_LCORE_ARGUMENT=10-15
   EOF
   ```

4. Give the sysfs files to the group. udev runs this script for each new network port, DMA device
   and PCI driver. The debugfs file is only for `task cleanup`:

   ```bash
   sudo install -m 0755 /dev/stdin /usr/local/sbin/mtl-test-grants <<'EOF'
   #!/bin/bash
   . /etc/mtl-test.env
   dma="" # the PCI addresses of the DMA devices of the account, with spaces
   give() {
     local file
     for file in "$@"; do
       [ ! -e "$file" ] || { chgrp vfio "$file" && chmod g+w "$file"; }
     done
   }
   cd /sys/bus/pci || exit 1
   give drivers_probe drivers/{vfio-pci,ice,iavf,igc,ioatdma,idxd}/{bind,unbind}
   chgrp vfio /sys/kernel/debug && chmod 0710 /sys/kernel/debug
   for bdf in ${MTL_TEST_PORTS//,/ } $dma; do
     give "devices/$bdf"/{sriov_numvfs,sriov_drivers_autoprobe,driver_override}
     give "/sys/kernel/debug/ice/$bdf/command"
     for vf in "devices/$bdf"/virtfn*; do
       # The out-of-tree ice makes rss_lut_vf_attr after udev sees the VF.
       for _ in {1..50}; do
         [ -e "$vf" ] && [ -e /sys/module/ice/version ] && [ ! -e "$vf/rss_lut_vf_attr" ] || break
         sleep 0.1
       done
       give "$vf"/{reset,rss_lut_vf_attr,driver_override}
     done
   done
   EOF
   sudo tee /etc/udev/rules.d/90-mtl-test.rules <<'EOF'
   SUBSYSTEM=="ptp", GROUP="vfio", MODE="0660"
   ACTION=="add|bind", SUBSYSTEM=="pci", ATTR{class}=="0x02*|0x0880*", RUN+="/usr/local/sbin/mtl-test-grants"
   ACTION=="add", SUBSYSTEM=="drivers", DEVPATH=="/bus/pci/drivers/*", RUN+="/usr/local/sbin/mtl-test-grants"
   EOF
   sudo install -D -m 0644 /dev/stdin /etc/systemd/system/systemd-udev-trigger.service.d/mtl-test.conf <<'EOF'
   [Unit]
   After=sys-kernel-debug.mount
   EOF
   ```

5. Give the capabilities to each login of the account. sshd clears the ambient capabilities and
   keeps the inheritable ones, which `pam_cap` gives. So the login shell makes them ambient again,
   with a copy of `setpriv` that gives nothing to other users:

   ```bash
   caps=cap_net_admin,cap_net_raw,cap_sys_nice,cap_syslog
   sudo sed -i "1i $caps ci" /etc/security/capability.conf
   sudo install -m 0755 /usr/bin/setpriv /usr/local/sbin/mtl-test-setpriv
   sudo setcap "$caps=ei" /usr/local/sbin/mtl-test-setpriv
   sudo install -m 0755 /dev/stdin /usr/local/bin/mtl-test-shell <<'EOF'
   #!/bin/sh
   set -a; . /etc/mtl-test.env; set +a
   export SHELL=/bin/bash
   raise="/usr/local/sbin/mtl-test-setpriv --ambient-caps +net_admin,+net_raw,+sys_nice,+syslog --"
   $raise true || raise=
   exec $raise /bin/bash -l "$@"
   EOF
   sudo usermod --shell /usr/local/bin/mtl-test-shell ci
   ```

6. Only for a CI runner: give the same to the runner service. `<unit>` is in the file `.service`
   of the runner directory:

   ```bash
   sudo install -D -m 0644 /dev/stdin "/etc/systemd/system/<unit>.d/mtl-test.conf" <<'EOF'
   [Service]
   AmbientCapabilities=CAP_NET_ADMIN CAP_NET_RAW CAP_SYS_NICE CAP_SYSLOG
   LimitMEMLOCK=infinity
   EnvironmentFile=/etc/mtl-test.env
   EOF
   ```

7. For the timing cases, isolate the CPUs of `MTL_LCORE_ARGUMENT` with `isolcpus=`, `nohz_full=` and
   `rcu_nocbs=` on the kernel command-line: see [CPU isolation](../performance/isolation.md).
   Reboot.

8. As the account, make [the SSH login to its own host](#host-image-prerequisites-the-jobs-check-but-cannot-fix)
   and check the result:

   ```bash
   ssh 127.0.0.1 'grep CapAmb /proc/self/status; ulimit -l; echo "$MTL_TEST_PORTS"
     ls -l /sys/bus/pci/devices/0000:38:00.0/driver_override'
   ```

   It prints `0000000400803000`, `unlimited`, the ports, and a file that the group `vfio` can write.

For the XDP tests, add `CAP_BPF` to each list of capabilities. With two accounts on one host, use a
group for each account, and give it only the files and the nodes of its own ports.

## NIC labels

The jobs use the ports of `MTL_TEST_PORTS`, by PCI address. So two accounts of one
host can each have a card of the same model. The label only selects the runner, and
the ports must be this card. `gtest.sh` checks it, and the acceptance suite does not:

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
`task ci:pytest-setup -- config-single` takes the datapath from the label and the
number of ports in `MTL_TEST_PORTS`:

| Ports              | Datapath | How the tests attach                     |
| ------------------ | -------- | ---------------------------------------- |
| SR-IOV card        | `VF`     | two VFs of one PF                        |
| two ports, no VFs  | `PF`     | the two PFs                              |
| one port, no VFs   | `KERNEL` | MTL's kernel socket, `kernel:<ifname>`   |

`KERNEL` is the only datapath a single-port card has: transmitter and receiver
are two sockets on the one interface. It is slower than DPDK, so it is never
chosen for a card with two ports. The value is `interface_type`
in `test_config.yaml`.

### The label also decides the DMA setup

`.github/actions/validate-host` skips the DMA setup on an `i225` or `i226` runner.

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

`task cleanup`, the first step of `validate-host` that uses the NIC, stops when the kernel
had an oops since boot: bit 7 (`D`) of `/proc/sys/kernel/tainted` is set. After an oops, a
driver can hold a lock for ever, and a write to `sriov_numvfs` then blocks the
job until its timeout. Read the oops in the kernel log, then reboot the host. It also
fails when a port of `MTL_TEST_PORTS` has no network interface.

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

The performance rig carries no NIC label, so the `run-performance` action resolves its card
from the first port of `MTL_TEST_PORTS` (`task ci:pytest-setup -- pci-env`) rather
than from a label. One port is enough: the step asks `lspci` how many
ports the named card has and declares two of them, because a redundant session
needs a second interface to put its second leg on and `gen_config.py` numbers
`interface_index` within a `vendor:device` group. Two is also the ceiling — index
0 becomes `host.vfs` and index 1 `host.vfs_r`, and nothing reads a third, so a
card with more ports still declares two. Naming a single port instead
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
way to the SUT: the run reads `0/N` while the SUT dropped nothing. The case compares
the MAC counters of the two ports and repeats an RX run that failed only because
packets were lost between them. After three such runs the case fails with the result
"not decided", so a shared link costs time and red nights. Only a link of its own gives a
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
leg of the `run-smoke-tests` matrix, running concurrently with the E8xx
legs. The card has no third port to sniff with, so the leg sets `no_capture` and
carries no EBU compliance verdict, and it is `continue-on-error` while the
platform is being brought up.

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
tests over SSH alike.

The plugin registry has no such fallback. `build.sh` writes
`.local_install/conf/kahawai.json` with the absolute plugin paths of the build
job's workspace, the MTL cache carries it, and `gtest.sh` and the acceptance suite point
`KAHAWAI_CFG_PATH` at it. The build and the cache can come from another account, so
`task ci:validate-dependencies` first writes the path of this checkout into it, and then
fails with `enables a plugin that is not installed` when a plugin is missing.

## The EBU LIST compliance analyser

The acceptance framework does not judge ST 2110 compliance itself. The
`pcap_capture` fixture records the stream with `netsniff-ng`, posts the pcap to an
EBU LIST instance, and reads the verdict out of the returned report
(`tests/acceptance/mtl_engine/pcap_compliance.py`). A host with no reachable
analyser therefore produces no verdict, and says so late, inside a test.

`task ci:ebu-list -- verify` checks it up front: that `netsniff-ng` is installed
and that a capture starts on the second port of `MTL_TEST_PORTS`, and that the instance in
`EBU_IP` returns a token for `EBU_USER`. Like every other CI-facing check it installs
nothing and fails with one line that names what is missing.

EBU LIST is a Docker Compose stack, which the host owner starts. It publishes port 80
through an nginx proxy, so a host running its own analyser sets
`EBU_IP=127.0.0.1`.

pi-list has no self-service registration, so the account named by `EBU_USER` has
to be created once against the running instance — the web UI has no sign-up form
either, and the API endpoint is `POST /user/register`, not the `/auth/register`
that its sibling `/auth/login` suggests:

```bash
jq -n '{username: env.EBU_USER, password: env.EBU_PASSWORD}' |
  curl --noproxy '*' -H 'Content-Type: application/json' --data @- http://127.0.0.1/user/register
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

Do not set the kernel offset from a job. It is host-wide state that the host
owner sets. After a change, every `CLOCK_TAI` reader on the host, including a session
that is streaming, sees the media clock jump by the leap-second offset.

A PF probed ahead of its shared-clock owner comes up without hardware RX
timestamps or a PHC, until it is bound to `ice` again. The
acceptance suite checks the capture port: a capture clock that will not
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
  --user "${EBU_USER}" --pcap /tmp/replay.pcap <<<"${EBU_PASSWORD}"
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
enabled in the BIOS first.

## Test hosts need hugepages

Each NUMA node needs at least 2048 x 2 MB hugepages. Every gtest process is a
DPDK process. EAL stops with `Cannot get hugepage information` without these
pages. A reboot clears a reservation that is not on the kernel command-line.

The floor is per node, not per host. EAL allocates a port's pools on the port's
node, and a global count is split evenly across nodes, so 2048 pages on a
two-node host leave 2 GiB beside the NIC. `NoCtxTest.init_128_queues` needs about
2.8 GiB there and fails `mtl_init` with ENOMEM on less.

A job stops in `task ci:check-hugepages` when the host reserves no pages, and the pytest session stops when none is free. Neither checks the number.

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

These prerequisites are easy to miss:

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
- An SSH login to itself. The framework talks to the DUT over SSH even when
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
  -- verify` lists each file a suite reads and fails when one is missing. It does not
  mount the share. The test
  jobs run it, because a case whose file is absent skips, and a host that lost
  the share would otherwise report a green leg that transmitted nothing.
  `MEDIA_ASSET_SET=perf` selects the sources of the performance cases.
- `meson`, `ninja` and a C compiler on the SUT, only for a run of `performance.yml` with
  a `baseline`, which builds both versions there ([perf_compare.md](perf_compare.md)).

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
