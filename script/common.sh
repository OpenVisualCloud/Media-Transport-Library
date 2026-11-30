#!/bin/bash

# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

# MTL deprecated name: common.sh is now mtl_common.sh.
# The old name stays for two releases, for the scripts of users that source it.
echo "WARNING: common.sh is a deprecated name, source mtl_common.sh" >&2
# shellcheck source=mtl_common.sh disable=SC1091
. "$(dirname -- "$(readlink -f -- "${BASH_SOURCE[0]}")")/mtl_common.sh"
