# NMOS node for MTL sessions

`libmtl_nmos` is an optional NMOS node for the st20p and st30p sessions of the
Media Transport Library. It implements the AMWA IS-04 Node API and the IS-05
Connection API, and it is built on [sony/nmos-cpp](https://github.com/sony/nmos-cpp).

Your application creates its MTL sessions as usual and adds them to one node
with the calls in [include/mtl_nmos.h](include/mtl_nmos.h). The node registers
the sessions with an NMOS registry. When a controller activates a sender or a
receiver, the node re-targets the MTL session in place.

This is not an AMWA certification. AMWA does not certify products, and the
results of the AMWA NMOS Testing Tool in [tests/README.md](tests/README.md) are
self-run.

## What the node supports

- **Session types:** st20p and st30p, TX and RX, with one or two ports
  (ST 2022-7).
- **Clock:** internal. The node advertises an internal clock in IS-04 and
  `a=ts-refclk:localmac` in the SDP of its senders, also when MTL runs on PTP
  time. An application whose senders are PTP-locked cannot advertise that yet.
- **IS-05 activations:** immediate, scheduled absolute and scheduled relative.
  - An activation can change the destination or source address, the UDP port
    and `rtp_enabled` of each leg, and `master_enable`.
  - It cannot change the format, the payload type, the number of ports or the
    interfaces. Those stay as the session was created.
- **Security:** none. The APIs are plain HTTP, and anyone who reaches the node
  can control it: keep it on an isolated network.
- **Registry:** a static address. DNS-SD discovery is not supported.

## Dependencies

| Dependency | Version | Notes |
|---|---|---|
| MTL | this repository | Installed, with its `mtl` pkg-config file. |
| cpprestsdk | [cpprest-lts](https://github.com/cpprest-lts/cpprestsdk), with the WebSocket++ of cpprest-lts | Microsoft archived cpprestsdk. With the patches of `patches/cpprestsdk`, which distribution packages do not have. |
| nmos-cpp | [sony/nmos-cpp](https://github.com/sony/nmos-cpp) | A Release build, with the patches of `patches/nmos-cpp`. |
| Others | Ubuntu 24.04 packages | Boost, OpenSSL 3 and the Avahi `libdns_sd` compatibility library. nmos-cpp builds with the nlohmann-json and jwt-cpp that it supplies. |

[versions.env](versions.env) pins the commits of cpprest-lts, its WebSocket++
and nmos-cpp, with the SHA-256 of their GitHub archives.

## Build

```bash
script/mtl_install_dependencies.sh nmos
script/mtl_build_nmos.sh
```

`mtl_build_nmos.sh` downloads and checks the archives of `versions.env`,
applies the patches of `patches/cpprestsdk` and `patches/nmos-cpp`, builds
cpprest-lts and nmos-cpp, and installs them into `/usr/local` with their licence
files, unless they are there already with these patches. Then it builds the
component and installs these files:

- `libmtl_nmos.a`;
- `mtl/mtl_nmos.h`;
- the reference application `mtl_nmos_node`;
- `share/doc/mtl_nmos/third-party-programs.txt`.

`mtl_build_nmos.sh unit` builds and runs the unit tests, and `--help` gives the
other options. The `nmos-unit` job of `cicd-pr-check.yml` runs `task
ci:nmos-unit` on each pull request that matches the `nmos` path filter: the
unit tests, then a build of the component, its app and its test tools. The
meson options of `ecosystem/nmos` are:

| Option | Default | Use |
|---|---|---|
| `enable_tests` | `false` | Builds the unit tests. `mtl_build_nmos.sh` sets it. |
| `enable_asan` | `false` | Builds with AddressSanitizer. |
| `test_hooks` | `false` | Compiles failure injection into the library, and builds the tools of the e2e tests (`tests/tools`). Only for the tests: never ship a build that has it. |

## Use

### Create the node and add sessions

1. Fill a `struct mtl_nmos_node_ops`. It holds the MTL handle, the
   management IP address, the registry URL and a seed for the UUIDs.
2. Call `mtl_nmos_node_create()`.
3. Add each session with `mtl_nmos_add_st20p_tx()`, `mtl_nmos_add_st20p_rx()`,
   `mtl_nmos_add_st30p_tx()` or `mtl_nmos_add_st30p_rx()`.
4. Before you free a session, call `mtl_nmos_remove()` on it.
5. When you are done, call `mtl_nmos_node_free()`.

The header says which fields are required, and gives the threading and error
rules.

### Run the reference application

`mtl_nmos_node` runs one sender or one receiver. Run it with no options to
see its usage text. For example:

```bash
mtl_nmos_node --port kernel:eth0 --host 10.0.0.5 --registry http://10.0.0.2:8010 \
  --seed studio-a/host-5/0 --tx 239.10.0.1:20000
```

## Deployment rules

- **Keep the APIs on a management network.** The node has no TLS,
  authentication or authorization. It bounds the size of a request and the
  requests that wait, not the number of connections or how long one stays open.
- **With `kernel:` ports, keep receiver UDP ports out of the ephemeral range.**
  The TX sockets of MTL take ephemeral ports on their interface
  (`net.ipv4.ip_local_port_range`, 32768–60999 by default). An activation of a
  receiver on such a port fails, and the node keeps the old connection.
- **The media is not protected.** ST 2110 RTP is neither authenticated nor
  encrypted.
- **Each node needs its own seed, kept across restarts.** The seed makes the
  NMOS IDs stable.
- **TAI comes from `CLOCK_REALTIME`.** IS-05 scheduled activations are in TAI.
  The node takes TAI as `CLOCK_REALTIME` + 37 s, for a host whose
  `CLOCK_REALTIME` keeps UTC: NTP, or linuxptp `phc2sys -w`
  ([doc/features/ptp.md](../../doc/features/ptp.md)). With `MTL_FLAG_PTP_ENABLE`
  and `MTL_FLAG_PHC2SYS_ENABLE`, MTL sets `CLOCK_REALTIME` to the PTP time,
  which is TAI, and the node takes `CLOCK_REALTIME` as TAI. Then:
  - Until the PTP of MTL has stepped `CLOCK_REALTIME`, a few PTP exchanges
    after it hears the grandmaster, `CLOCK_REALTIME` is still UTC, and a
    scheduled absolute activation fires 37 s late. So it does with a
    grandmaster that sends UTC as its PTP time.
  - The log times of the node, and those of the whole host, are 37 s ahead.
  - The live nodes of a process share one TAI clock: node create fails if
    another live node takes `CLOCK_REALTIME` the other way.
  - The node knows only the flags of its own MTL instance. If another process
    sets `CLOCK_REALTIME` to TAI, such as an MTL application with
    `MTL_FLAG_PHC2SYS_ENABLE`, the scheduled activations of the node fire 37 s
    early.

## Tests

[tests/README.md](tests/README.md) describes the unit tests, the end-to-end
tests and the AMWA testing-tool runs, and how to run them.

## Licences

The component is BSD-3-Clause. A program that links `libmtl_nmos.a`, such as
`mtl_nmos_node`, also contains code under other licences, from the library and
from the static libraries of nmos-cpp:

- nmos-cpp and the AMWA schemas, under Apache-2.0;
- several libraries under MIT, BSD-3-Clause, Zlib and BSL-1.0;
- the SafeInt header of cpprestsdk, under Ms-PL.

[third-party-programs.txt](third-party-programs.txt) lists them all, and it is
installed with the library. Ship it with any binary that links the library,
and with the libraries that `mtl_build_nmos.sh` installs.

`mtl_build_nmos.sh` builds nmos-cpp and cpprest-lts with changes made by Intel,
from the patches in `patches/nmos-cpp` and `patches/cpprestsdk`. Each patch
states the licence of the project that it changes, and section 2.12 of
third-party-programs.txt lists the files that the patches change.
