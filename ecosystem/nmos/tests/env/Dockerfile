# syntax=docker/dockerfile:1

# Copyright (c) 2026 Intel Corporation.
# SPDX-License-Identifier: BSD-3-Clause

# Test image of the NMOS component (ecosystem/nmos): DPDK and MTL as
# docker/ubuntu24.dockerfile builds them, cpprest-lts and nmos-cpp with its
# registry, AMWA nmos-testing with its specification cache, and three builds of
# the component. The containers of compose.yaml run on internal networks, so
# everything they need is in here. The versions are those of versions.env and
# ecosystem/nmos/versions.env.
# The build context is the repository root.
FROM ubuntu:24.04@sha256:168a88cc61bdd95c8f871e3903d4e0a525e340c2b28a70dadd6d1503ecc7c391

ARG PREFIX_PATH=/opt/intel
ARG MTL_REPO=${PREFIX_PATH}/mtl
ENV DEBIAN_FRONTEND="noninteractive"
ENV TZ="Europe/Warsaw"

SHELL ["/bin/bash", "-ex", "-o", "pipefail", "-c"]

# The packages of the tests (iproute2, procps).
RUN apt-get update -y && \
    apt-get install -y --no-install-recommends ca-certificates curl git libcap2-bin \
      python3 python3-venv iproute2 procps xz-utils && \
    rm -rf /var/lib/apt/lists/*

# DPDK, cpprest-lts and nmos-cpp first, from the files that select them, so that
# a change of MTL or of the component does not rebuild them.
COPY script "${MTL_REPO}/script"
COPY versions.env "${MTL_REPO}/versions.env"
COPY patches "${MTL_REPO}/patches"
WORKDIR "${MTL_REPO}"
RUN CICD_BUILD=1 SETUP_ENVIRONMENT=1 SETUP_BUILD_AND_INSTALL_DPDK=1 ./script/mtl_install.sh && \
    rm -rf /var/lib/apt/lists/*
COPY ecosystem/nmos/versions.env "${MTL_REPO}/ecosystem/nmos/versions.env"
RUN ./script/mtl_install_dependencies.sh nmos && \
    ./script/mtl_build_nmos.sh --registry deps && \
    rm -rf script/build /var/lib/apt/lists/*

# The containers have no internet: the specification cache is filled here.
# amwa-specs.lock pins each branch of the cache that the tests read, and
# amwa-constraints.txt the Python packages of nmos-testing, so that a rebuild
# gives the results of amwa_expected.json. sdpoker is the version that
# nmos-testing tests (nmostesting/ExternalTools.py); its dependencies need
# Node.js 20 or later, as the nmos-testing image has. They are not pinned:
# sdpoker.lock records them.
ENV PATH="/opt/node/bin:${PATH}"
COPY ecosystem/nmos/tests/env/amwa-constraints.txt ecosystem/nmos/tests/env/amwa-specs.lock /tmp/amwa/
RUN . ./ecosystem/nmos/versions.env && \
    fetch() { curl -fsSL --retry 3 -o "$3" "$1" && echo "$2  $3" | sha256sum -c -; } && \
    fetch "${NODEJS_REPO}" "${NODEJS_SHA256}" /tmp/node.tar.xz && \
    fetch "${NMOS_TESTING_REPO}" "${NMOS_TESTING_SHA256}" /tmp/nmos-testing.tar.gz && \
    fetch "${SDPOKER_REPO}" "${SDPOKER_SHA256}" /tmp/sdpoker.tar.gz && \
    mkdir -p /opt/node /opt/nmos-testing && \
    tar -xJf /tmp/node.tar.xz -C /opt/node --strip-components=1 && \
    tar -xzf /tmp/nmos-testing.tar.gz -C /opt/nmos-testing --strip-components=1 && \
    cd /opt/nmos-testing && \
    python3 -m venv venv && \
    ./venv/bin/pip install --no-cache-dir -r requirements.txt -c /tmp/amwa/amwa-constraints.txt && \
    ./venv/bin/python -c 'from nmostesting import NMOSTesting; NMOSTesting.init_spec_cache()' && \
    while read -r repo branch commit; do \
      git -C "cache/${repo}" update-ref "refs/remotes/origin/${branch}" "${commit}" || exit 1; \
    done < /tmp/amwa/amwa-specs.lock && \
    for r in cache/*/; do git -C "${r}" reset -q --hard "origin/$(git -C "${r}" branch --show-current)"; done && \
    npm install -g --ignore-scripts /tmp/sdpoker.tar.gz && \
    npm ls -g --all > sdpoker.lock && \
    sdpoker --version && \
    rm /tmp/*.tar.*

COPY . "${MTL_REPO}"
RUN CICD_BUILD=1 MTL_BUILD_AND_INSTALL=1 ./script/mtl_install.sh && \
    ldconfig

# release: the unit tests and the sample; hooks: the failure injection and the
# tools of the end-to-end tests; asan: the nodes that AMWA drives.
RUN ./script/mtl_build_nmos.sh -n -b /opt/nmos/release && \
    ./script/mtl_build_nmos.sh -n -t -b /opt/nmos/hooks && \
    ./script/mtl_build_nmos.sh -n -t -a -b /opt/nmos/asan

HEALTHCHECK NONE
CMD ["/bin/bash"]
