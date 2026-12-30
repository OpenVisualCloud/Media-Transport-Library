/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "main/mt_instance_harness.h"

#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#undef MTL_HAS_USDT

static char ut_manager_path[100];
#define MTL_MANAGER_SOCK_PATH ut_manager_path
#define MT_INSTANCE_TIMEOUT_MS UT_INSTANCE_TIMEOUT_MS
#include "mt_instance.c"

#define UT_MANAGER_QUEUE 8 /* requests, and clients that fill the socket's queue */

struct ut_instance_ctx {
  struct mtl_main_impl impl;
};

ut_instance_ctx* ut_instance_create_unread(int* manager) {
  int fds[2];
  ut_instance_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) < 0) {
    free(ctx);
    return NULL;
  }
  *manager = fds[1];
  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->impl.instance_fd = fds[0];
  return ctx;
}

ut_instance_ctx* ut_instance_create_orphan(void) {
  int manager;
  ut_instance_ctx* ctx = ut_instance_create_unread(&manager);
  if (ctx) close(manager);
  return ctx;
}

void ut_instance_destroy(ut_instance_ctx* ctx) {
  if (!ctx) return;
  mt_instance_uinit(&ctx->impl);
  free(ctx);
}

int ut_instance_put_lcore(ut_instance_ctx* ctx, unsigned int lcore) {
  return mt_instance_put_lcore(&ctx->impl, lcore);
}

int ut_instance_request_xsks_map_fd(ut_instance_ctx* ctx, unsigned int ifindex) {
  return mt_instance_request_xsks_map_fd(&ctx->impl, ifindex);
}

struct ut_manager {
  char dir[80];
  int listen_fd;
  int clients[UT_MANAGER_QUEUE];
  int num_clients;
  atomic_bool silent;
  atomic_bool stop;
  pthread_t thread;
};

static void ut_manager_answer(int fd, const mtl_message_t* req) {
  mtl_message_t rsp = {.header.magic = htonl(MTL_MANAGER_MAGIC),
                       .header.type = htonl(MTL_MSG_TYPE_RESPONSE)};
  struct iovec iov = {.iov_base = &rsp, .iov_len = sizeof(rsp)};
  struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
  char control[CMSG_SPACE(sizeof(int))] = {0};

  if (ntohl(req->header.type) == MTL_MSG_TYPE_PUT_LCORE)
    rsp.body.response_msg.response = htonl(ntohs(req->body.lcore_msg.lcore));
  if (ntohl(req->header.type) == MTL_MSG_TYPE_IF_XSK_MAP_FD) {
    iov.iov_len = 1; /* as send_fd() of the manager */
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd, sizeof(fd));
  }
  sendmsg(fd, &msg, MSG_NOSIGNAL);
}

static bool ut_readable(int fd) {
  struct pollfd pfd = {.fd = fd, .events = POLLIN};
  return poll(&pfd, 1, 1) > 0;
}

static void* ut_manager_thread(void* arg) {
  struct ut_manager* m = arg;
  const uint64_t end = mt_get_monotonic_time() + UT_MANAGER_LIFE_MS * (uint64_t)NS_PER_MS;
  mtl_message_t queue[UT_MANAGER_QUEUE];
  int queued = 0;
  int fd = -1;

  while (!atomic_load(&m->stop) && mt_get_monotonic_time() < end) {
    if (m->num_clients) { /* serves nobody */
      mt_sleep_ms(1);
    } else if (fd < 0) {
      if (ut_readable(m->listen_fd)) fd = accept(m->listen_fd, NULL, NULL);
    } else {
      if (queued < UT_MANAGER_QUEUE && ut_readable(fd)) {
        if (recv(fd, &queue[queued], sizeof(queue[0]), MSG_WAITALL) <= 0) break;
        queued++;
      }
      if (atomic_load(&m->silent)) continue;
      for (int i = 0; i < queued; i++) ut_manager_answer(fd, &queue[i]);
      queued = 0;
    }
  }
  if (fd >= 0) close(fd);
  close(m->listen_fd);
  return NULL;
}

ut_manager* ut_manager_start(bool accepts) {
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  const char* tmp = getenv("TMPDIR");
  ut_manager* m = calloc(1, sizeof(*m));
  if (!m) return NULL;

  snprintf(m->dir, sizeof(m->dir), "%s/ut_manager_XXXXXX", tmp ? tmp : "/tmp");
  if (!mkdtemp(m->dir)) goto fail;
  snprintf(ut_manager_path, sizeof(ut_manager_path), "%s/sock", m->dir);
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", ut_manager_path);
  m->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (bind(m->listen_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 ||
      listen(m->listen_fd, 0) < 0)
    goto fail_fd;
  while (!accepts && m->num_clients < UT_MANAGER_QUEUE) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    m->clients[m->num_clients++] = fd;
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) break; /* full */
  }
  if (pthread_create(&m->thread, NULL, ut_manager_thread, m) == 0) return m;

fail_fd:
  close(m->listen_fd);
  unlink(ut_manager_path);
  rmdir(m->dir);
fail:
  free(m);
  return NULL;
}

void ut_manager_deny(ut_manager* m) {
  (void)m;
  chmod(ut_manager_path, 0);
}

void ut_manager_exit(ut_manager* m) {
  atomic_store(&m->stop, true);
  pthread_join(m->thread, NULL);
  m->thread = 0;
}

void ut_manager_stop(ut_manager* m) {
  if (!m) return;
  if (m->thread) ut_manager_exit(m);
  for (int i = 0; i < m->num_clients; i++) close(m->clients[i]);
  unlink(ut_manager_path);
  rmdir(m->dir);
  free(m);
}

void ut_manager_set_silent(ut_manager* m, bool silent) {
  atomic_store(&m->silent, silent);
}

ut_instance_ctx* ut_instance_create(int* ret) {
  struct mtl_init_params p = {0};
  ut_instance_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  ctx->impl.type = MT_HANDLE_MAIN;
  *ret = mt_instance_init(&ctx->impl, &p);
  return ctx;
}

bool ut_instance_connected(ut_instance_ctx* ctx) {
  return mt_is_manager_connected(&ctx->impl);
}
