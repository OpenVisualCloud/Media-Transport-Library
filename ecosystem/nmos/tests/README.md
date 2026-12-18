# Tests of the NMOS component

The component has three test tiers. Each tier catches a different class of fault.

| Tier | Where | When | What it checks |
| --- | --- | --- | --- |
| Unit | `unit/`, built by `script/mtl_build_nmos.sh unit` | Each pull request that matches the `nmos` path filter (`nmos-unit` job of `cicd-pr-check.yml`, release build), and the `nmos` job of `nightly.yml` (release build) | The model, the activation logic, the request guard and the request gate, with no MTL instance and no network |
| E2E and AMWA | `e2e/`, on the compose environment of `env/` | `nmos` job of `nightly.yml`, or a manual run | Registration, connection, disable on the wire, ST 2022-7 legs, the restore after a failed activation, the AMWA suites, and on `dpdk_af_packet` ports the TX flush of a mute, the re-target tail and ST 2022-7 under impairments |
| Fleet | `tests/acceptance` (not written yet) | Nightly, on the NICs of the fleet | The DPDK data path, real flow rules, PTP, a switch with IGMP snooping |

The second tier runs MTL on kernel socket ports. It checks the behavior of the
component and of MTL session updates, but not the DPDK data path or the timing
of a real NIC. For example, the TX queue flush is a no-op on a kernel port.
`e2e/test_dpdk.py` covers part of that gap on `dpdk_af_packet` ports (see
[The DPDK tests](#the-dpdk-tests)).

## The test environment

`env/compose.yaml` runs these containers from one image, `env/Dockerfile`:

```text
red 198.18.10.0/24 (internal)              blue 198.18.20.0/24 (internal)
 ├─ registry .2  nmos-cpp-registry
 ├─ amwa .4      AMWA nmos-testing
 ├─ media .11 ───────────────────────────── media .11
 │    tx  :3212  tx1, tx2, tx3 (2 legs)        (tx and rx share the network
 │    rx  :3213  rx1, rx2 (2 legs)              namespace of media)
 ├─ rxu .13      rxu1, unicast
 ├─ txu .15      txu0-txu5 (audio), ARP timeout 3 s
 ├─ txp .16      txp0 (audio), MTL_FLAG_PTP_ENABLE and MTL_FLAG_PHC2SYS_ENABLE
 ├─ wire .31     dtx :3214, drx :3215 (the DPDK tests, see below)
 └─ dut .21 ─────────────────────────────── dut .21   (the AMWA target, ASan build)
```

The environment follows these rules:

- Both networks are internal. No port is published and no container is
  privileged. The nodes have the capabilities `IPC_LOCK`, `SYS_NICE`,
  `NET_ADMIN` and `NET_RAW`.
- Docker drops multicast between the containers of an internal bridge.
  Because of this, the multicast sender and receiver share one network
  namespace.
- DNS-SD is off. The nodes and AMWA use the static registry address.
- DPDK runs with `--in-memory`. It takes memfd hugepages, so the containers
  need no hugetlbfs mount. The host must still have free hugepages: 512 MiB of
  2 MiB pages. Five nodes run at once at the most (tx, rx, rxu, txu and txp, in
  `e2e/test_clock.py`). The largest use measured is 378 MiB (tx, rx, rxu and
  dut). With 1 GiB pages, each node takes one page.
- The nodes use four CPUs. These are `NMOS_CPUS` (a comma list), or else the
  first four CPUs that pytest may use.

`e2e/test_http_stack.py` checks the HTTP listener of cpprest-lts, as
`mtl_build_nmos.sh` builds it with the patches of `patches/cpprestsdk`: a
request whose path it cannot decode (`GET /%zz`) gets 400 before its body is
read, and a chunk size line longer than 64 KiB ends the request, so the node
answers at once and does not grow while the client goes on sending.

## The DPDK tests

`e2e/test_dpdk.py` runs two nodes on `dpdk_af_packet` ports, `dtx` and `drx`,
in the network namespace of `wire`. `env/wire.sh` makes one Linux bridge per
leg there, with no IGMP snooping:

```text
dtx vtx0 ── ta0 [br0] ra0 ── vrx0 drx    red:  dtv, dta, dtu, dts
dtx vtx1 ── ta1 [br1] ra1 ── vrx1 drx    blue: dtv, dta, dts
```

- The senders are `dtv` (video, two legs), `dta` (audio, two legs), `dtu`
  (video, one leg) and `dts` (video, two legs). The node sets the RTP
  timestamps of `dts`, so that a test can move them back. The receivers are
  `drv` (video) and `dra` (audio), both with two legs.
- The af_packet PMD bypasses the qdisc and the capture of its own interface.
  So the tests capture `ta<n>` (what dtx sent) and `vrx<n>` (what drx got), and
  put tc netem on `ra<n>`, the way to drx.
- The scheduler lcores and the hugepages of dtx and drx are those of the kernel
  port nodes. The DPDK tests stop the kernel port nodes first, and start again
  those that ran when they end.
- drx asks for no queues (`--queues 0,0`). With more queue pairs, the PMD opens
  one socket for each pair in one `PACKET_FANOUT` group, and the kernel spreads
  the flows over these sockets by hash. MTL polls only the first one, so the
  packets of a flow that hashes to another socket stay there unread until its
  ring is nearly full and the kernel rolls its packets over to another socket.
  With no queues, each port has one socket.

These ports have real DPDK TX and RX queues, and MTL's TX flush, packet ring,
TSC pacing and shared RX queue run on them. They do not prove what needs a
NIC: flow rules and queue steering, rate limit and TSN pacing, the drain time
of a NIC ring at line rate, PTP and hardware timestamps, a switch with IGMP
snooping, and the link events of a real PHY. The af_packet RX path is the
kernel's, and the CPUs are shared with the host, so the timing is that of this
host. The timing limits need the four CPUs of the environment to themselves: with two
other busy threads on them, 14 of 40 mute calls of the video leg saw a gap over 5 ms.

Two known MTL defects shape these tests:

- A receiver update holds the MTL session lock across the kernel's multicast
  leave and join, and these wait for the host's RTNL lock. An update that waits
  longer than the shared queue ring holds (512 packets, 44 ms of `drv`) loses
  packets of the other leg too. The detach test skips when an update takes
  longer than 20 ms, with its time: the host is then too loaded for it.
- ST 2022-7 audio closes the open frame when the leading leg starts the next
  one. So a lost packet is recovered only if its copy on the other leg comes
  before that: with one leg 5 ms behind, half the frames that lose a packet on
  the other leg are lost. This test is a strict xfail.

## Run the tests

You need Docker with Compose v2, Python 3.11 or later with venv, and free
hugepages (see `script/mtl_host_setup.sh --hugepages`).

```bash
task ci:nmos-build       # the test image mtl-nmos-env:ci
task ci:nmos-image-unit  # the unit tests of its release build
task ci:nmos-e2e         # pytest arguments may follow --, for example -- -k amwa
task ci:nmos-down
```

pytest takes the environment down when it ends. `ci:nmos-down` is for a run
that was stopped before that. The files of the nodes stay in `NMOS_RUN`, which is
`$RUNNER_TEMP/mtl-nmos` or `/tmp/mtl-nmos` when you do not set it. These files
are the logs, the stats, the IGMP groups, the wire captures and the AMWA
results. When a test module starts a node again, the log of its run before
stays as `<node>.<test module>.log`, named after the module that started it.

## CI

The `nmos-unit` job of a pull request runs `task ci:nmos-unit`: the release
build of the unit tests, against the MTL headers of the build job, with
cpprest-lts and nmos-cpp with their patches from a cache of main, then a build
of the component with its app and its test tools against that MTL. The `nmos`
job of the nightly workflow builds the test image, runs the unit tests of its
release build, reserves 256 hugepages of 2 MiB (`task ci:nmos-host`), and then
runs the e2e and AMWA tests. Its artifact has the files of `NMOS_RUN`.

## The AMWA results

`env/amwa_expected.json` (the suites against `dut`) holds two things for each
suite: the count of passes, and each result that is not a pass, with the reason
for it. A result that changes fails the test, and so does a pass that appears.
Update the file only with the reason for the change.
