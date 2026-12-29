// SPDX-License-Identifier: BSD-3-Clause
// Copyright 2026 Intel Corporation

// Usage: swig -python -I/usr/local/include -o pyipmx_wrap.c pyipmx.i

%module pyipmx

// The handle types come from pymtl, so its handles pass into these functions.
%import "../pymtl.i"

%{
#include <mtl/ipmx/ipmx_api.h>
%}

// get_sdp(handle) returns [ret, sdp]; the zeroed buffer reads "" when the library leaves it untouched.
%typemap(in, numinputs=0) (char* buf, size_t len) {
  $1 = calloc(IPMX_SDP_MAX, 1);
  if (!$1) SWIG_exception_fail(SWIG_MemoryError, "no memory for the SDP buffer");
  $2 = IPMX_SDP_MAX;
}
%typemap(argout, fragment="SWIG_FromCharPtr") (char* buf, size_t len) {
  %append_output(SWIG_FromCharPtr($1));
}
%typemap(freearg) (char* buf, size_t len) {
  free($1);
}

// get_info(handle, info) and the like: Python passes the struct, the wrapper adds its size.
%typemap(in) (struct ipmx_tx_info* info, size_t size) (void* p = NULL),
             (struct ipmx_rx_sr_info* info, size_t size) (void* p = NULL),
             (struct ipmx_rx_tp_stat* stat, size_t size) (void* p = NULL) {
  int res = SWIG_ConvertPtr($input, &p, $1_descriptor, 0);
  if (!SWIG_IsOK(res)) SWIG_exception_fail(SWIG_ArgError(res), "in $symname, not a $1_type");
  $1 = p;
  $2 = sizeof(*$1);
}

%include <mtl/ipmx/ipmx_api.h>
