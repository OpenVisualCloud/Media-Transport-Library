# MTL Manager Documentation

## Overview

![MTL Manager Design](manager_design.svg)

MTL Manager is a daemon server designed to operate with root privileges. Its primary role is to manage the lifecycle and configurations of MTL instances. It addresses a variety of administrative tasks, including:

- Lcore Management: Ensures that MTL instances are aware of the lcores used by others, optimizing resource allocation.
- eBPF/XDP Loader: Dynamically loads and manages eBPF/XDP programs for advanced packet processing and performance tuning.
- NIC Configuration: Configures Network Interface Cards (NICs) with capabilities like adding or deleting flow and queue settings.
- Instances Monitor: Continuously monitors MTL instances, providing status reporting and clearing mechanisms.

## Build

To build with XDP support, install the dependencies:

```bash
sudo apt-get update
sudo apt-get install make m4 clang llvm zlib1g-dev libelf-dev libpcap-dev libcap-ng-dev gcc-multilib
```

To compile and install the MTL Manager, use the following commands:

```bash
meson setup build
meson compile -C build
sudo meson install -C build
```

Besides MTL Manager, it will also install a built-in XDP program for udp port filtering.

## Run

The host setup of the [Quick Start](../doc/getting_started/build.md#quick-start-one-command) (`mtl_host_setup`) runs the MTL Manager as the service `mtl-manager.service`, at each boot:

```bash
systemctl status mtl-manager.service
sudo systemctl restart mtl-manager.service    # for example, after a new build
```

Without the service, run the MTL Manager in a second terminal:

```bash
sudo MtlManager
```

This command will start the MTL Manager with root privileges, which are necessary for the advanced eBPF and network configurations and management tasks it performs.

When an application registers an AF_XDP interface, the manager attaches its XDP program `mtl_dp_filter` to it. The program sends the packets of the registered UDP ports to the AF_XDP sockets of MTL, and all other packets to the kernel. The manager looks for the program (`mtl.xdp.o`) in `../lib/bpf` of its own directory, then where libxdp looks.

As root, the manager attaches the program through the xdp-dispatcher of libxdp, which runs more than one XDP program on an interface. The DPDK AF_XDP driver needs this: it adds its own program `xsk_def_prog`. Check the loaded programs with xdp-loader:

```text
sudo xdp-loader status
```
```text
Interface        Prio  Program name      Mode     ID   Tag               Chain actions
--------------------------------------------------------------------------------------
ens785f0               xdp_dispatcher    native   23661 90f686eb86991928 
 =>              19     mtl_dp_filter             23670 02aea45cd16e8656  XDP_DROP
```

### Run AF_XDP without root

The native AF_XDP backend needs no root. These are enough:

- `CAP_NET_ADMIN` and `CAP_BPF` for the manager.
- `CAP_NET_RAW` and an unlimited `memlock` for the application. A kernel before 5.19 also needs `CAP_BPF`.
- Write access to `/var/run/imtl` for the manager.

[This example](../doc/development/ci_runner_setup.md#example-prepare-a-host) gives an account these permissions.

Without `CAP_SYS_ADMIN`, libxdp cannot manage XDP programs. The manager then attaches its program with a BPF link: no other XDP program can be on the interface, and the kernel removes the program when the manager stops.

## Run in a Docker container

Please note that the Dockerfile provided is intended for development use only. It has been tested for functionality, but not for security. Users are advised to review and modify it as necessary before using it in a production environment.

Build the Docker image:

```bash
docker build --build-arg VERSION=$(cat ../VERSION) -t mtl-manager:latest -f Dockerfile ..
# docker build --build-arg VERSION=$(cat ../VERSION) -t mtl-manager:latest --build-arg HTTP_PROXY=$http_proxy --build-arg HTTPS_PROXY=$https_proxy -f Dockerfile ..
```

The container runs the manager as uid 1001, which must be able to create its socket in the host's `/var/run/imtl`. Give that uid the directory, for example with the systemd-tmpfiles line `d /run/imtl 0755 1001 - -`, as `/run` is emptied at boot. Do not make the directory writable by every user: any user could then replace the socket, and a manager that runs as root removes that write bit.

Run the Docker container as a daemon:

```bash
docker run -d \
  --name mtl-manager \
  --privileged --net=host \
  -v /var/run/imtl:/var/run/imtl \
  -v /sys/fs/bpf:/sys/fs/bpf \
  mtl-manager:latest
```

Print the MTL Manager logs:

```bash
docker logs -f mtl-manager
```

Shutdown the Docker container with SIGINT:

```bash
docker kill -s SIGINT mtl-manager
# docker rm mtl-manager
```
