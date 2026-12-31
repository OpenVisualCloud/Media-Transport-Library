# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

# configure_file() cannot write into a directory below its own.
foreach header : ['mtl_session.h', 'mtl_time.h']
  configure_file(input : '../../../../../include/experimental/' + header, output : header, copy : true)
endforeach
