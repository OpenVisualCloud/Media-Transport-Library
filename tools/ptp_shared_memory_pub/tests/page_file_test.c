/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * page_file_open() in a temporary directory: QEMU maps the page file that it finds, so
 * the tool must refuse a file that another user can have made or can still change.
 */

#include "../page_file.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SIZE ((size_t)4096)

static char dir[] = "/tmp/page_file_test.XXXXXX";
static int fails;

static void expect(int ok, const char* what) {
  printf("%s: %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) fails++;
}

static void path_of(char* out, size_t size, const char* name) {
  snprintf(out, size, "%s/%s", dir, name);
}

int main(void) {
  char page[256], target[256], link_path[256];
  struct stat st;
  int fd;

  if (!mkdtemp(dir)) return 1;

  path_of(page, sizeof(page), "new");
  fd = page_file_open(page, SIZE, geteuid());
  expect(fd >= 0, "a new page file opens");
  expect(fd >= 0 && !fstat(fd, &st) && (st.st_mode & 0777) == 0600 &&
             st.st_size == (off_t)SIZE,
         "a new page file is 0600 with the page size");
  if (fd >= 0) close(fd);

  fd = page_file_open(page, SIZE, geteuid());
  expect(fd >= 0, "the page file of an earlier run opens again");
  if (fd >= 0) close(fd);

  expect(!truncate(page, 4 * SIZE), "make the page file of a larger QEMU memory");
  fd = page_file_open(page, SIZE, geteuid());
  expect(fd >= 0 && !fstat(fd, &st) && st.st_size == (off_t)(4 * SIZE),
         "a larger page file keeps its size");
  if (fd >= 0) close(fd);

  path_of(target, sizeof(target), "target");
  path_of(link_path, sizeof(link_path), "link");
  FILE* f = fopen(target, "w");
  expect(f && !fclose(f), "make the target of the link");
  expect(!symlink(target, link_path), "make a symbolic link");
  expect(page_file_open(link_path, SIZE, geteuid()) < 0, "a symbolic link is refused");
  expect(!stat(target, &st) && st.st_size == 0, "the target of the link is not changed");

  expect(page_file_open(page, SIZE, geteuid() + 1) < 0,
         "a file of another owner is refused");

  chmod(page, 0666);
  expect(page_file_open(page, SIZE, geteuid()) < 0,
         "a file that other users can write is refused");
  chmod(page, 0600);

  path_of(link_path, sizeof(link_path), "hard");
  expect(!link(page, link_path), "make a hard link");
  expect(page_file_open(page, SIZE, geteuid()) < 0, "a file with two links is refused");

  char cmd[300];
  snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
  if (system(cmd)) return 1;
  return fails ? 1 : 0;
}
