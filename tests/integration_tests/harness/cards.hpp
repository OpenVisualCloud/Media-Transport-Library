/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#pragma once

#include <cstdlib>
#include <string>

namespace mtl_test {

/*
 * The support contract: the features that the CI job of each card must pass.
 * KahawaiTest --nic=<name> checks that each PCI port is a function of the card,
 * runs each case whose needs the card has, and leaves out the others. A case
 * that the card has fails when the ports do not give its setup:
 * it does not skip. A case declares its needs with MTL_NEEDS(); the setup is
 * one of them:
 *
 *   vf_pair        2 VFs of one PF: the default of a shared case
 *   cross_pf_quad  A0,B0,A1,B1: 2 VFs of PF A, 2 of PF B of the same card;
 *                  the default of a NoCtxTest case (NIC RX timestamps)
 *   pf_pair        2 PFs of one card on vfio-pci: the setup of --pf
 *   kernel_lo      the kernel socket datapath; kKernelLoCases run on it again
 *   isolated_cpus  each CPU of MTL_LCORE_ARGUMENT is in isolcpus and nohz_full;
 *                  the host setup gives it, and the case does not check it
 *
 * The other needs are what a run can lack: dma, bw_mbps:N (the link speed),
 * ports:N, iova_va, dpdk_pmd, hdr_split, avx512 and launch_time. A run is on
 * one hardware setup: the VFs of the card, or with --pf its PFs.
 */
struct Card {
  const char* name;
  const char* pci_ids;     /* the PF device IDs, each between spaces */
  const char* features;    /* on its VFs */
  const char* pf_features; /* on its PFs (--pf), "" if no case runs there */
};

/* bw_mbps: each CI runner has 100 Gb/s links. */
#define MTL_CI_FEATURES \
  "vf_pair,cross_pf_quad,kernel_lo,isolated_cpus,ports:4,dma,bw_mbps:100000"

inline const Card kCards[] = {
    {"e810", " 0x1591 0x1592 0x1593 0x1599 0x159a 0x159b ", MTL_CI_FEATURES, ""},
    {"e830", " 0x12d1 0x12d2 0x12d3 0x12d5 0x12d8 0x12da 0x12dc 0x12dd 0x12de ",
     MTL_CI_FEATURES, "pf_pair,launch_time"},
    {"e835", " 0x1248 0x1249 0x124a 0x1261 0x1262 0x1263 0x1265 0x1266 0x1267 ",
     MTL_CI_FEATURES, ""},
};

/* The cases of a pull request (--pr), a gtest filter; each on vf_pair, as --pr
 * leaves out the special setups: cross_pf_quad, pf_pair, kernel_lo, isolated_cpus. */
inline const char* const kPrCases =
    "St20_rx*:St20_tx*:St20p*:St22*:St3*:St4*:Session*:NoCtxTest.tx_queue_cnt_24"
    "-Session*.digest_each_fps:Session*.digest_each_format:"
    "Session*.digest_each_wire_format:Session*.digest_each_conversion";

/* The vf_pair cases that run again on kernel_lo, without --pr. */
inline const char* const kKernelLoCases = "St20p*:Session*";

inline const char* const kFeatureKeys =
    " vf_pair cross_pf_quad pf_pair kernel_lo isolated_cpus ports dma iova_va dpdk_pmd "
    "bw_mbps hdr_split avx512 launch_time ";

inline const Card*& active_card() {
  static const Card* card = nullptr;
  return card;
}

/* True if the comma list has need: the same token, or the same key with a number >= N. */
inline bool features_have(const std::string& features, const std::string& need) {
  const size_t colon = need.find(':');
  const std::string list = features + ",";
  for (size_t start = 0, end; (end = list.find(',', start)) != std::string::npos;
       start = end + 1) {
    const std::string have = list.substr(start, end - start);
    if (have == need) return true;
    if (colon != std::string::npos &&
        have.compare(0, colon + 1, need, 0, colon + 1) == 0 &&
        strtoull(have.c_str() + colon + 1, nullptr, 10) >=
            strtoull(need.c_str() + colon + 1, nullptr, 10))
      return true;
  }
  return false;
}

/* --pr: only the kPrCases. */
inline bool& pr_only() {
  static bool pr = false;
  return pr;
}

/* --pf: the run is on the PFs of the card. */
inline bool& on_pfs() {
  static bool pf = false;
  return pf;
}

inline bool card_has(const std::string& need) {
  const Card* card = active_card();
  return card && features_have(on_pfs() ? card->pf_features : card->features, need);
}

/* The setup of a case: the one that its needs name, else the default of its suite. */
inline std::string case_setup(const std::string& suite, const std::string& needs) {
  for (const char* setup : {"pf_pair", "cross_pf_quad", "vf_pair"})
    if (features_have(needs, setup)) return setup;
  return suite == "NoCtxTest" ? "cross_pf_quad" : "vf_pair";
}

}  // namespace mtl_test
