# Media Transport Library

> **Warning:**
>
> FFmpeg is an open source project licensed under LGPL and GPL;
> GStreamer is an open source framework licensed under LGPL.
>
> Both FFmpeg and GStreamer is an unmodified dependency of Intel Media Transport Library
> software and not distributed by Intel, You are solely responsible for determining
> if users use of FFmpeg or Gstreamer requires any additional licenses.
>
> Intel is not responsible for obtaining any such licenses, nor liable
> for any licensing fees due, in connection with your use of Ffmpeg or Gstreamer.


| Component Name                  | Origin                                                                       | License                                       |
|---------------------------------|----------------------------------                                            |-----------------------------------------------|
| libpthread.so.0 (Linux)         | [GNU C Library (glibc)](https://sourceware.org/git/?p=glibc.git)             | Part of GNU glibc / LGPLv2.1                  |
| libwinpthread-1.dll (Windows)   | [MinGW-w64](https://sourceforge.net/projects/mingw-w64/)                     | Part of GNU glibc / LGPLv2.1                  |
| libm.so.6 (Linux)               | Same as libpthread.so.0                                                      | Part of GNU glibc / LGPLv2.1                  |
| libc.so.6 (Linux)               | Same as libpthread.so.0                                                      | Part of GNU glibc / LGPLv2.1                  |
| DPDK                            | [DPDK](https://github.com/DPDK/dpdk)                                         | BSD-3-clause                                  |
| Simple DirectMedia Layer (SDL2) | [Simple DirectMedia Layer (SDL2)](https://github.com/libsdl-org/SDL)         | zlib license                                  |
| libpcap                         | [libpcap](https://github.com/the-tcpdump-group/libpcap)                      | BSD-3-clause                                  |
| Json-c                          | [Json-c](https://github.com/json-c/json-c)                                   | MIT license                                   |
| OpenSSL                         | [OpenSSL](https://github.com/openssl/openssl)                                | OpenSSL License                               |
| google/googletest               | [Google Test (googletest)](https://github.com/google/googletest)             | BSD 3-Clause "New" or "Revised" License       |
| Libgcc_s_seh-1.dll(Windows)     | [GCC Repository](https://gcc.gnu.org/git/?p=gcc.git)                         | Part of GNU glibc /LGPLv2.1                   |
| Libgcc_s_seh-1.dll (Windows)    | [GCC Repository](https://gcc.gnu.org/git/?p=gcc.git)                         | Part of GNU glibc / LGPLv2.1                  |
| FFMPEG                          | [FFmpeg](https://git.ffmpeg.org/ffmpeg.git)                                  | GNU Lesser General Public License version 2.1 |
| Libbpf                          | [Libbpf](https://github.com/libbpf/libbpf)                                   | LGPL-2.1 OR BSD-2-Clause                      |
| Libxdp                          | [Libxdp](https://github.com/xdp-project/xdp-tools/tree/master)               | LGPL-2.1 OR BSD-2-Clause                      |
| Gstreamer                       | [GStreamer](https://github.com/GStreamer/gstreamer)                          | LGPL v2.1                                     |
| level-zero                      | [Level Zero](https://github.com/oneapi-src/level-zero)                       | MIT                                           |
| level-zero-dev                  | [Level Zero Dev](https://github.com/oneapi-src/level-zero)                   | MIT                                           |
| xpu-smi                         | [XPU SMI](https://github.com/intel/xpumanager)                               | MIT                                           |
| ethtool                         | [ethtool](https://git.kernel.org/pub/scm/network/ethtool/ethtool.git)        | GNU Public License V2                         |
| libelf                          | [libelf](https://sourceware.org/elfutils/)                                   | GNU Public License V2                         |
| libnuma                         | [libnuma](https://github.com/numactl/numactl)                                | GNU Public License V2                         |
| zlib1g                          | [zlib1g](https://zlib.net/)                                                  | zlib license                                  |
| libatomic                       | [libatomic](https://gcc.gnu.org/git/?p=gcc.git)                              | GNU Public License V2                         |
| python3                         | [CPython](https://github.com/python/cpython)                                 | PSF                                           |
| pip                             | [pip](https://github.com/pypa/pip)                                           | MIT                                           |
| nmos-cpp (NMOS)                 | [nmos-cpp](https://github.com/sony/nmos-cpp)                                 | Apache-2.0                                    |
| AMWA NMOS JSON schemas (NMOS)   | [AMWA-TV](https://github.com/AMWA-TV), as copied by nmos-cpp                 | Apache-2.0                                    |
| cpprestsdk (NMOS)               | [C++ REST SDK (cpprest-lts)](https://github.com/cpprest-lts/cpprestsdk)      | MIT; SafeInt3.hpp: MS-PL                      |
| WebSocket++ (NMOS)              | [WebSocket++ (cpprest-lts)](https://github.com/cpprest-lts/websocketpp)      | BSD-3-Clause; parts MIT and Zlib              |
| Boost (NMOS)                    | [Boost](https://www.boost.org/)                                              | BSL-1.0; rational.hpp: own notice             |
| dns_sd.h (NMOS)                 | [Avahi](https://github.com/avahi/avahi), the DNS-SD API header of Apple      | BSD-3-Clause                                  |
| libdns_sd (NMOS)                | [Avahi](https://github.com/avahi/avahi)                                      | LGPL-2.1-or-later                             |
| nlohmann/json (NMOS)            | [JSON for Modern C++](https://github.com/nlohmann/json)                      | MIT                                           |
| json-schema-validator (NMOS)    | [json-schema-validator](https://github.com/pboettch/json-schema-validator)   | MIT                                           |
| jwt-cpp (NMOS)                  | [jwt-cpp](https://github.com/Thalhammer/jwt-cpp)                             | MIT                                           |

The components marked (NMOS) are those of the NMOS component (`ecosystem/nmos`).
[ecosystem/nmos/third-party-programs.txt](ecosystem/nmos/third-party-programs.txt) has their notices and license texts.
nmos-cpp and cpprestsdk are built with changes made by Intel, from the patches in `patches/nmos-cpp` and `patches/cpprestsdk`.
