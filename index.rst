.. Media Transport Library documentation master file, created by
   skolelis
   You can adapt this file completely to your liking, but it should at least
   contain the root `toctree` directive.

   SPDX-License-Identifier: BSD-3-Clause
   Copyright(©) 2025 Intel Corporation
   Media Transport Library


Media Transport Library
======================================================

.. image:: doc/png/mtl-banner.svg
   :alt: Media Transport Library: send and receive live video, audio and ancillary data over IP networks, in software, on standard Intel Xeon servers and Ethernet NICs
   :align: center

MTL sends and receives live video, audio and ancillary data over IP networks, as
the standard SMPTE ST 2110 describes. It runs on standard servers and network
cards.

The demo below shows SMPTE ST 2022-7 seamless redundancy with the
:doc:`MTL with MXL <ecosystem/MTL_with_MXL/README>` bridge. MTL receives an
ST 2110-20 stream over a primary and a redundant path on Intel E835 NICs,
merges the two copies and hands the frames to the Media eXchange Layer (MXL)
over RDMA. While one path is cut or loses packets, or both paths drop
different packets, the merged output keeps playing.

.. image:: doc/png/mtl-st2022-7-redundancy-demo.gif
   :alt: ST 2022-7 seamless redundancy demo: the merged output keeps playing while the primary or the redundant path is cut or drops packets
   :align: center

I Want To ...
-------------

.. list-table::
   :header-rows: 1
   :widths: 45 55

   * - I want to
     - Start here
   * - try it now, without a network card
     - :doc:`Your first stream in 10 minutes <doc/guide/first_stream>`
   * - write a program that sends or receives
     - :doc:`Guide to the session API <doc/guide/README>`
   * - copy a program: player, recorder, live source, forwarder, monitor
     - :doc:`Recipes <doc/guide/recipes>`
   * - keep video, audio and captions in step
     - :doc:`Time <doc/guide/time>`
   * - find out why there is no picture
     - :doc:`Errors and numbers <doc/guide/errors>`
   * - move an old program (``st20p_*``, ``st20_*`` and the like)
     - :doc:`From the old API <doc/guide/from_old_api>`
   * - set up a computer with a network card
     - :doc:`Build Guide <doc/getting_started/build>` and :doc:`Run Guide <doc/getting_started/run>`
   * - use FFmpeg, GStreamer or OBS
     - :doc:`FFmpeg <ecosystem/ffmpeg_plugin/README>`, :doc:`GStreamer <ecosystem/gstreamer_plugin/README>`, :doc:`OBS <ecosystem/obs_mtl/README>`
   * - use Python or Rust
     - :doc:`Python <python/README>`, :doc:`Rust <rust/README>`
   * - know how MTL works inside
     - :doc:`Design Guide <doc/design>`

Session API
-----------

One set of calls for all media. Use it for all new programs. It is still marked
experimental: build your program again with each release.

.. toctree::
   :maxdepth: 1
   :caption: Session API:

   Start of the guide <doc/guide/README.md>
   Your first stream <doc/guide/first_stream.md>
   doc/guide/how_it_works.md
   doc/guide/sending.md
   doc/guide/receiving.md
   doc/guide/time.md
   doc/guide/video.md
   doc/guide/compressed.md
   doc/guide/audio.md
   Ancillary data <doc/guide/anc.md>
   doc/guide/redundancy.md
   doc/guide/errors.md
   Threads and the end <doc/guide/threads.md>
   doc/guide/recipes.md
   doc/guide/from_old_api.md
   doc/guide/limits.md

Old API (Will Be Deprecated)
----------------------------

The old API will be deprecated in the next release. Use the
:doc:`session API <doc/guide/README>` for new programs.

.. toctree::
   :maxdepth: 1
   :caption: Old API (Will Be Deprecated):

   What it is still for <doc/old_api/README.md>
   doc/old_api/pipeline.md
   doc/old_api/session_level.md
   doc/old_api/options.md

About MTL
---------

.. toctree::
   :maxdepth: 1
   :caption: About MTL:

   Introduction <README.md>
   Documentation Map <doc/README.md>
   security.md
   CHANGELOG.md
   Licensing <ATTRIBUTION.md>

Build and Run
-------------

.. toctree::
   :maxdepth: 1
   :caption: Build and Run:

   doc/getting_started/build.md
   doc/getting_started/nic_drivers.md
   doc/getting_started/run.md
   doc/getting_started/troubleshooting.md
   doc/getting_started/build_advanced.md
   doc/getting_started/i226.md
   Scripts <script/README.md>
   MTL Manager <manager/README.md>

Platforms
----------

.. toctree::
   :maxdepth: 1
   :caption: Platforms:

   Build Guide on Windows <doc/platforms/build_WIN.md>
   doc/platforms/run_WIN.md
   doc/platforms/vm.md
   doc/platforms/vm_WIN.md
   doc/platforms/aws.md
   doc/platforms/sdm_appliance.md

Features
---------

.. toctree::
   :maxdepth: 1
   :caption: Features:

   doc/features/convert.md
   doc/features/dma.md
   doc/features/external_frame.md
   doc/features/gpu.md
   doc/features/ptp.md
   gpu_direct/README.md
   doc/features/plugin.md
   doc/features/rtcp.md

Performance
------------

.. toctree::
   :maxdepth: 1
   :caption: Performance:

   doc/performance/rl_pacing.md
   doc/performance/isolation.md
   doc/performance/shm_lcore.md
   ST2110 Compliance Result <doc/performance/compliance.md>
   doc/performance/performance.md

Debugging
----------

.. toctree::
   :maxdepth: 1
   :caption: Debugging:

   doc/debugging/stats_guide.md
   doc/debugging/usdt.md
   doc/debugging/asan.md

Samples
-------

.. toctree::
   :maxdepth: 1
   :caption: Samples:

   app/sample/README.md
   app/v4l2_to_ip/README.md
   doc/getting_started/configuration_guide.md

Ecosystem
----------

.. toctree::
   :maxdepth: 1
   :caption: Ecosystem:

   Ffmpeg Plugin <ecosystem/ffmpeg_plugin/README.md>
   GStreamer Plugin <ecosystem/gstreamer_plugin/README.md>
   GStreamer Plugin on the Session API <ecosystem/gstreamer_plugin/session/README.md>
   plugins/st22_avcodec/README.md
   OBS Studio <ecosystem/obs_mtl/README.md>
   MTL with MXL <ecosystem/MTL_with_MXL/README.md>

Development and Testing
------------------------

.. toctree::
   :maxdepth: 1
   :caption: Development and Testing:

   doc/design.md
   doc/development/coding_standard.md
   doc/development/video_session.md
   doc/development/unit_quickstart.md
   doc/development/integration_quickstart.md
   doc/development/acceptance_quickstart.md
   doc/development/fuzz_quickstart.md
   doc/development/test_tools.md
   doc/development/ci_runner_setup.md
   doc/development/performance_goals.md
   doc/development/perf_compare.md

Tests
-----

.. toctree::
   :maxdepth: 1
   :caption: Tests:

   doc/tests/README.md
   doc/tests/unit.md
   doc/tests/integration.md
   doc/tests/acceptance.md
   doc/tests/fuzz.md
   doc/tests/test_plan.md

API Reference
-------------

.. toctree::
   :maxdepth: 1
   :caption: API Reference:

   doc/doxygen/api.md
   doc/doxygen/programmers_guide.md
   doc/doxygen/main_page.md
   doc/development/doxygen.md

Other
------

.. toctree::
   :maxdepth: 1
   :caption: Other:

   Python Support <python/README.md>
   Rust Support <rust/README.md>
   docker/README.md
   tools/ebpf/README.md
   tools/set_tai_offset/README.md
   doc/sphinx/build_docs.md


Experimental features
----------------------

.. toctree::
   :maxdepth: 1
   :caption: Experimental features:

   doc/experimental/kernel_socket.md
   doc/experimental/xdp.md
   doc/experimental/af_xdp.md
   doc/experimental/af_packet.md
   doc/experimental/header_split.md
   doc/experimental/performance_optimizations.md

