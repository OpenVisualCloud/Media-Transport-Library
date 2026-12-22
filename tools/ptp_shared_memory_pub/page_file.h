/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _MTL_PAGE_FILE_H_
#define _MTL_PAGE_FILE_H_

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* Makes the directory of the page files, if it does not exist, and refuses one where
 * another user can make or change a file. */
static inline int page_dir_prepare(const char* dir, uid_t owner) {
  struct stat st;
  if (mkdir(dir, 0700) != 0 && errno != EEXIST) return -1;
  if (lstat(dir, &st) != 0) return -1;
  if (!S_ISDIR(st.st_mode) || st.st_uid != owner || (st.st_mode & (S_IWGRP | S_IWOTH))) {
    errno = EPERM;
    return -1;
  }
  return 0;
}

/* The fd of the page file at path with size bytes or more, else -1 with errno. A file
 * that another user can have made or can change is refused: QEMU maps the file it finds.
 */
static inline int page_file_open(const char* path, size_t size, uid_t owner) {
  struct stat st;
  int fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return -1;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != owner ||
      st.st_nlink != 1 || (st.st_mode & (S_IWGRP | S_IWOTH))) {
    close(fd);
    errno = EPERM;
    return -1;
  }
  /* only grow it: QEMU gets SIGBUS on the part of its map that a cut removes */
  if (st.st_size < (off_t)size && ftruncate(fd, (off_t)size) != 0) {
    int e = errno;
    close(fd);
    errno = e;
    return -1;
  }
  return fd;
}

#endif
