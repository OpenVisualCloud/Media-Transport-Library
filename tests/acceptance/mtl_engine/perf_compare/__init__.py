# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Two isolated MTL instances side by side: placement, USDT collection, comparison.

The design, the isolation and the metrics are described in
doc/development/perf_compare.md. PerfCompare (compare.py) runs a case through the
others: host.py lays out the slots, load.py spreads the sessions over the ports,
instance.py runs each instance and its collectors, records.py reads what they record,
rounds.py runs the rounds and the compliance passes, scoring.py scores B against A,
and report.py writes the pages.
"""

from .compare import CODECS, PerfCompare

__all__ = ["CODECS", "PerfCompare"]
