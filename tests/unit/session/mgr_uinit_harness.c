/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "session/mgr_uinit_harness.h"

#include "common/ut_common.h"
#include "session/st20_tx_harness.h"
#include "st2110/st_rx_ancillary_session.h"
#include "st2110/st_rx_audio_session.h"
#include "st2110/st_rx_video_session.h"
#include "st2110/st_tx_ancillary_session.h"
#include "st2110/st_tx_audio_session.h"
#include "st2110/st_tx_video_session.h"

int ut_mgr_uinit_init(void) {
  return ut_eal_init();
}

int ut_mgr_uinit_attached(enum ut_mgr_family family) {
  /* st20_tx_harness.c builds the TX video files with a mock clock that is in its ctx */
  ut_txv_ctx* ctx = ut_txv_create();
  if (!ctx) return -ENOMEM;
  struct mtl_main_impl* impl = (struct mtl_main_impl*)ctx; /* its first member */
  struct mtl_sch_impl* sch = mt_sch_instance(impl, 0);
  int ret = -EINVAL;

  sch->parent = impl;

  switch (family) {
#define UT_CASE(FAMILY, session_type, mgr, inited, owner, trs, uinit) \
  case FAMILY: {                                                      \
    struct session_type* s = mt_rte_zmalloc_socket(sizeof(*s), 0);    \
    sch->mgr.parent = impl;                                           \
    sch->mgr.sessions[0] = s;                                         \
    sch->mgr.max_idx = 1;                                             \
    s->owner = &sch->mgr;                                             \
    sch->trs.parent = impl;                                           \
    sch->inited = true;                                               \
    uinit;                                                            \
    ret = sch->mgr.sessions[0] ? -EBUSY : 0;                          \
    break;                                                            \
  }
    UT_CASE(UT_MGR_TX_VIDEO, st_tx_video_session_impl, tx_video_mgr, tx_video_init, mgr,
            video_transmitter,
            (s->impl = impl, st_tx_video_sessions_sch_uinit(impl, sch)))
    UT_CASE(UT_MGR_RX_VIDEO, st_rx_video_session_impl, rx_video_mgr, rx_video_init,
            parent, rx_video_mgr, st_rx_video_sessions_sch_uinit(impl, sch))
    UT_CASE(UT_MGR_TX_AUDIO, st_tx_audio_session_impl, tx_a_mgr, tx_a_init, mgr, a_trs,
            st_tx_audio_sessions_sch_uinit(sch))
    UT_CASE(UT_MGR_RX_AUDIO, st_rx_audio_session_impl, rx_a_mgr, rx_a_init, mgr, rx_a_mgr,
            st_rx_audio_sessions_sch_uinit(sch))
    UT_CASE(UT_MGR_TX_ANCILLARY, st_tx_ancillary_session_impl, tx_anc_mgr, tx_anc_init,
            mgr, anc_trs, st_tx_ancillary_sessions_sch_uinit(sch))
    UT_CASE(UT_MGR_RX_ANCILLARY, st_rx_ancillary_session_impl, rx_anc_mgr, rx_anc_init,
            mgr, rx_anc_mgr, st_rx_ancillary_sessions_sch_uinit(sch))
#undef UT_CASE
  }

  ut_txv_destroy(ctx);
  return ret;
}
