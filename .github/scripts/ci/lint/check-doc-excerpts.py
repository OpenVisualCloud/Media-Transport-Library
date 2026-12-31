#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

"""The code in doc/guide/ must be in the sample that the page names.

A page names it in a comment before the code block:

    <!-- code: app/sample/session/tx_video.c -->

Each line must be in the file, in this order and without a line between.
The indentation does not count.

The example at the top of mtl_session.h must be in the test that compiles it.
"""

import re
import sys
from pathlib import Path

BLOCK = re.compile(r"<!-- code: (\S+) -->\n+```c\n(.*?)```", re.S)


def lines(text: str) -> str:
    return "\n".join(line.strip() for line in text.strip().splitlines())


bad = 0
for page in sorted(Path("doc/guide").glob("*.md")):
    text = page.read_text()
    blocks = BLOCK.findall(text)
    if len(blocks) != text.count("<!-- code"):
        bad += 1
        print(f"{page}: a code comment has no ```c block after it")
    for sample, code in blocks:
        if f"\n{lines(code)}\n" not in f"\n{lines(Path(sample).read_text())}\n":
            bad += 1
            print(f"{page}: this code is not in {sample}:\n{code}")

HEADER = "include/experimental/mtl_session.h"
TEST = "tests/unit/experimental/mtl_session_loopback_test.cpp"
example = re.search(
    r"\n \*\n( \*   mtl_handle mt;\n.*?)\n \*\n", Path(HEADER).read_text(), re.S
)
code = lines(re.sub(r"^ \*", "", example[1], flags=re.M)) if example else None
if not code or f"\n{code}\n" not in f"\n{lines(Path(TEST).read_text())}\n":
    bad += 1
    print(f"{HEADER}: its example is not in {TEST}")
sys.exit(bad > 0)
