/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "win_posix.h"

#ifdef WINDOWSENV

#include <errno.h>
#include <io.h>

char szName[] = "STSharedMemory";
static uint32_t numberofmapping = 0;
static struct filemap_info map_info[1024];

static size_t shm_section_size(HANDLE section) {
  MEMORY_BASIC_INFORMATION mbi;
  size_t size = 0;
  void* view = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);

  if (!view) return 0;
  if (VirtualQuery(view, &mbi, sizeof(mbi))) size = mbi.RegionSize;
  UnmapViewOfFile(view);
  return size;
}

int shmget(key_t key, size_t size, int shmflg) {
  MTL_MAY_UNUSED(key);
  MTL_MAY_UNUSED(shmflg);
  if (numberofmapping >= sizeof(map_info) / sizeof(map_info[0])) {
    errno = ENOSPC;
    return -1;
  }
  /* size 0 opens the section that exists, as shmget(key, 0, 0) does */
  HANDLE hMapFile = size ? CreateFileMapping(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                             size >> 32, size & 0xffffffff, szName)
                         : OpenFileMapping(FILE_MAP_ALL_ACCESS, FALSE, szName);
  if (hMapFile == NULL) {
    DWORD error = GetLastError();
    errno = (error == ERROR_ACCESS_DENIED)    ? EACCES
            : (error == ERROR_FILE_NOT_FOUND) ? ENOENT
                                              : ENOMEM;
    return -1;
  }
  bool exists = !size || GetLastError() == ERROR_ALREADY_EXISTS;
  size_t section_size = exists ? shm_section_size(hMapFile) : size;
  /* as POSIX: a section that another process made smaller cannot give this size */
  if (section_size < size || !section_size) {
    CloseHandle(hMapFile);
    errno = EINVAL;
    return -1;
  }
  /* Windows keeps no attach count: 2 means that another handle held the section */
  map_info[numberofmapping].nattch = exists ? 2 : 1;
  map_info[numberofmapping].maphandle = hMapFile;
  map_info[numberofmapping].size = size ? size : section_size;
  return numberofmapping++;
}

void* shmat(int shmid, const void* shmaddr, int shmflg) {
  MTL_MAY_UNUSED(shmaddr);
  MTL_MAY_UNUSED(shmflg);
  if (shmid < 0 || (uint32_t)shmid >= numberofmapping) {
    errno = EINVAL;
    return (void*)-1;
  }
  void* pBuf = MapViewOfFile(map_info[shmid].maphandle, FILE_MAP_ALL_ACCESS, 0, 0,
                             map_info[shmid].size);
  if (!pBuf) {
    errno = ENOMEM;
    return (void*)-1;
  }
  return pBuf;
}

int shmdt(const void* shmaddr) {
  int ret = UnmapViewOfFile(shmaddr);
  return ret ? 0 : 1;
}

int shmctl(int shmid, int cmd, struct shmid_ds* buf) {
  if (shmid < 0 || (uint32_t)shmid >= numberofmapping || cmd != IPC_STAT) {
    errno = EINVAL;
    return -1;
  }
  buf->shm_nattch = map_info[shmid].nattch;
  buf->shm_segsz = (int)map_info[shmid].size;
  return 0;
}

int flock(int fd, int operation) {
  HANDLE file = (HANDLE)_get_osfhandle(fd);
  OVERLAPPED ov = {0};
  BOOL ok;

  if (file == INVALID_HANDLE_VALUE) {
    errno = EBADF;
    return -1;
  }
  if (operation & LOCK_UN) {
    ok = UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &ov);
  } else {
    DWORD flags = (operation & LOCK_EX) ? LOCKFILE_EXCLUSIVE_LOCK : 0;
    if (operation & LOCK_NB) flags |= LOCKFILE_FAIL_IMMEDIATELY;
    ok = LockFileEx(file, flags, 0, MAXDWORD, MAXDWORD, &ov);
  }
  if (ok) return 0;
  errno = (GetLastError() == ERROR_LOCK_VIOLATION) ? EWOULDBLOCK : EINVAL;
  return -1;
}

#define POW10_7 10000000
#define POW10_9 1000000000

/* Number of 100ns-seconds between the beginning of the Windows epoch
 * (Jan. 1, 1601) and the Unix epoch (Jan. 1, 1970)
 */
#define DELTA_EPOCH_IN_100NS INT64_C(116444736000000000)

#endif
