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

/* The fd of the page file at path with size bytes, else -1 with errno */
static inline int page_file_open(const char* path, size_t size, uid_t owner) {
  (void)owner;
  int fd = open(path, O_RDWR | O_CREAT, 0600);
  if (fd < 0) return -1;
  if (ftruncate(fd, (off_t)size) != 0) {
    int e = errno;
    close(fd);
    errno = e;
    return -1;
  }
  return fd;
}

#endif
