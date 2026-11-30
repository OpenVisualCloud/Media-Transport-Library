#!/bin/bash

# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

# MTL deprecated name: isolation_monitor.sh is now mtl_isolation_monitor.sh.
# The old name stays for two releases, for the scripts of users that call it.
# A file, not a git symlink: a symlink is a text file in a Windows checkout and
# in a download by raw URL, and it gives no warning.
new_script="$(dirname -- "$(readlink -f -- "${BASH_SOURCE[0]}")")/mtl_isolation_monitor.sh"
echo "WARNING: isolation_monitor.sh is a deprecated name, use script/mtl_isolation_monitor.sh" >&2
if [ ! -f "${new_script}" ]; then
	echo "ERROR: ${new_script} is missing: copy all of script/, not one file" >&2
	exit 1
fi
exec "${new_script}" "$@"
