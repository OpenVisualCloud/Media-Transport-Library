/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2023 Intel Corporation
 */

#include "mt_instance.h"

#ifndef WINDOWSENV

#include <poll.h>
#include <sys/un.h>

#include "../manager/mtl_mproto.h"
#include "mt_log.h"
#include "mt_util.h"

/* How long the manager may take for an answer. It serves one client after the other, and
 * to load the XDP program of an interface can take seconds. */
#ifndef MT_INSTANCE_TIMEOUT_MS /* the unit test sets its own */
#define MT_INSTANCE_TIMEOUT_MS (10 * MS_PER_S)
#endif

static uint64_t instance_deadline(void) {
  return mt_get_monotonic_time() + (uint64_t)MT_INSTANCE_TIMEOUT_MS * (uint64_t)NS_PER_MS;
}

/* the socket, or -ETIMEDOUT or -errno */
static int instance_connect(void) {
  int sock = socket(AF_UNIX, SOCK_STREAM, 0);
  if (sock < 0) {
    sock = -errno;
    err("%s, create socket fail %d\n", __func__, sock);
    return sock;
  }

  struct sockaddr_un addr;
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, MTL_MANAGER_SOCK_PATH, sizeof(addr.sun_path) - 1);
  const uint64_t deadline = instance_deadline();
  int ret = -1;
  do {
    /* connect() waits while the queue of a manager that hangs is full; a signal ends it
     * and must not start the time again */
    int64_t left_us = (int64_t)(deadline - mt_get_monotonic_time()) / NS_PER_US;
    if (left_us <= 0) break;
    struct timeval timeout = {.tv_sec = left_us / US_PER_S,
                              .tv_usec = left_us % US_PER_S};
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    ret = connect(sock, (struct sockaddr*)&addr, sizeof(addr));
  } while (ret < 0 && errno == EINTR);
  if (ret < 0) {
    ret = (errno == EAGAIN || errno == EINTR) ? -ETIMEDOUT : -errno;
    close(sock);
    return ret;
  }
  return sock;
}

/* ret: of a send or receive that failed, 0 for the end of the stream */
static int instance_io_error(ssize_t ret) {
  if (ret == 0 || errno == EPIPE || errno == ECONNRESET) {
    err("MtlManager is gone, restart the application once it runs again\n");
    return -ENOTCONN;
  }
  err("%s, %s\n", __func__, strerror(errno));
  return -EIO;
}

/* Reads the answers that came after their request timed out, else the next request takes
 * one of them for its own. Does not wait: a manager that hangs costs one timeout, not one
 * for each request. */
static int instance_drop_late(struct mtl_main_impl* impl) {
  char buf[sizeof(mtl_message_t)];

  while (impl->instance_late_bytes) {
    ssize_t ret = recv(impl->instance_fd, buf,
                       RTE_MIN(sizeof(buf), impl->instance_late_bytes), MSG_DONTWAIT);
    if (ret < 0 && errno == EAGAIN) {
      err("%s, MtlManager still does not answer\n", __func__);
      return -ETIMEDOUT;
    }
    if (ret <= 0) return instance_io_error(ret);
    impl->instance_late_bytes -= ret;
  }
  return 0;
}

static int instance_receive(int sock, struct msghdr* reply) {
  const uint64_t deadline = instance_deadline();
  struct pollfd pfd = {.fd = sock, .events = POLLIN};
  int ret;

  do { /* a signal does not start the time again */
    int64_t left_ns = (int64_t)(deadline - mt_get_monotonic_time());
    ret = poll(&pfd, 1, left_ns > 0 ? (int)(left_ns / (int64_t)NS_PER_MS) + 1 : 0);
  } while (ret < 0 && errno == EINTR);
  if (ret == 0) {
    err("%s, no answer from MtlManager in %d ms\n", __func__,
        (int)MT_INSTANCE_TIMEOUT_MS);
    return -ETIMEDOUT;
  }
  ssize_t len = ret < 0 ? ret : recvmsg(sock, reply, 0);
  return len > 0 ? 0 : instance_io_error(len);
}

/* reply: one buffer, as long as the answer of the manager */
static int instance_request(struct mtl_main_impl* impl, const mtl_message_t* msg,
                            struct msghdr* reply) {
  int ret;

  mt_pthread_mutex_lock(&impl->instance_mutex);
  ret = instance_drop_late(impl);
  if (ret < 0) goto out;
  if (send(impl->instance_fd, msg, sizeof(*msg), MSG_NOSIGNAL | MSG_DONTWAIT) < 0) {
    ret = instance_io_error(-1);
    goto out;
  }
  ret = instance_receive(impl->instance_fd, reply);
  if (ret == -ETIMEDOUT) impl->instance_late_bytes = reply->msg_iov->iov_len;
out:
  mt_pthread_mutex_unlock(&impl->instance_mutex);
  return ret;
}

static int instance_send_and_receive_message(struct mtl_main_impl* impl,
                                             const mtl_message_t* msg,
                                             mtl_message_type_t response_type) {
  mtl_message_t response;
  struct iovec iov = {.iov_base = &response, .iov_len = sizeof(response)};
  struct msghdr reply = {.msg_iov = &iov, .msg_iovlen = 1};

  memset(&response, 0, sizeof(response));
  int ret = instance_request(impl, msg, &reply);
  if (ret < 0) return ret;
  if (ntohl(response.header.magic) != MTL_MANAGER_MAGIC ||
      ntohl(response.header.type) != response_type) {
    err("%s, invalid response\n", __func__);
    return -EIO;
  }

  return ntohl(response.body.response_msg.response);
}

int mt_instance_put_lcore(struct mtl_main_impl* impl, uint16_t lcore_id) {
  mtl_message_t msg;
  msg.header.magic = htonl(MTL_MANAGER_MAGIC);
  msg.header.type = htonl(MTL_MSG_TYPE_PUT_LCORE);
  msg.body.lcore_msg.lcore = htons(lcore_id);
  msg.header.body_len = sizeof(msg.body.lcore_msg);

  return instance_send_and_receive_message(impl, &msg, MTL_MSG_TYPE_RESPONSE);
}

int mt_instance_get_lcore(struct mtl_main_impl* impl, uint16_t lcore_id) {
  mtl_message_t msg;
  msg.header.magic = htonl(MTL_MANAGER_MAGIC);
  msg.header.type = htonl(MTL_MSG_TYPE_GET_LCORE);
  msg.body.lcore_msg.lcore = htons(lcore_id);
  msg.header.body_len = htonl(sizeof(mtl_lcore_message_t));

  return instance_send_and_receive_message(impl, &msg, MTL_MSG_TYPE_RESPONSE);
}

int mt_instance_request_xsks_map_fd(struct mtl_main_impl* impl, unsigned int ifindex) {
  int ret;
  int xsks_map_fd = -1;

  mtl_message_t mtl_msg;
  mtl_msg.header.magic = htonl(MTL_MANAGER_MAGIC);
  mtl_msg.header.type = htonl(MTL_MSG_TYPE_IF_XSK_MAP_FD);
  mtl_msg.body.if_msg.ifindex = htonl(ifindex);
  mtl_msg.header.body_len = htonl(sizeof(mtl_if_message_t));

  char cms[CMSG_SPACE(sizeof(int))] = {0};
  struct cmsghdr* cmsg;
  struct msghdr msg;
  struct iovec iov;
  char value;

  iov.iov_base = &value;
  iov.iov_len = sizeof(value);

  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = (caddr_t)cms;
  msg.msg_controllen = sizeof(cms);

  ret = instance_request(impl, &mtl_msg, &msg);
  if (ret < 0) {
    err("%s(%u), request fail %d\n", __func__, ifindex, ret);
    return ret;
  }

  cmsg = CMSG_FIRSTHDR(&msg);
  if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
      cmsg->cmsg_len != CMSG_LEN(sizeof(int))) {
    err("%s(%u), invalid cmsg for map fd\n", __func__, ifindex);
    return -EINVAL;
  }

  xsks_map_fd = *(int*)CMSG_DATA(cmsg);
  if (xsks_map_fd < 0) {
    err("%s(%u), get xsks_map_fd fail, %s\n", __func__, ifindex, strerror(errno));
    return errno;
  }

  return xsks_map_fd;
}

int mt_instance_update_udp_dp_filter(struct mtl_main_impl* impl, unsigned int ifindex,
                                     uint16_t dst_port, bool add) {
  mtl_message_t msg;
  msg.header.magic = htonl(MTL_MANAGER_MAGIC);
  msg.header.type =
      add ? htonl(MTL_MSG_TYPE_ADD_UDP_DP_FILTER) : htonl(MTL_MSG_TYPE_DEL_UDP_DP_FILTER);
  msg.body.udp_dp_filter_msg.ifindex = htonl(ifindex);
  msg.body.udp_dp_filter_msg.port = htons(dst_port);
  msg.header.body_len = htonl(sizeof(mtl_udp_dp_filter_message_t));

  return instance_send_and_receive_message(impl, &msg, MTL_MSG_TYPE_RESPONSE);
}

int mt_instance_get_queue(struct mtl_main_impl* impl, unsigned int ifindex) {
  mtl_message_t msg;
  msg.header.magic = htonl(MTL_MANAGER_MAGIC);
  msg.header.type = htonl(MTL_MSG_TYPE_IF_GET_QUEUE);
  msg.body.if_msg.ifindex = htonl(ifindex);
  msg.header.body_len = htonl(sizeof(mtl_if_message_t));

  return instance_send_and_receive_message(impl, &msg, MTL_MSG_TYPE_IF_QUEUE_ID);
}

int mt_instance_put_queue(struct mtl_main_impl* impl, unsigned int ifindex,
                          uint16_t queue_id) {
  mtl_message_t msg;
  msg.header.magic = htonl(MTL_MANAGER_MAGIC);
  msg.header.type = htonl(MTL_MSG_TYPE_IF_PUT_QUEUE);
  msg.body.if_msg.ifindex = htonl(ifindex);
  msg.body.if_msg.queue_id = htons(queue_id);
  msg.header.body_len = htonl(sizeof(mtl_if_message_t));

  return instance_send_and_receive_message(impl, &msg, MTL_MSG_TYPE_RESPONSE);
}

int mt_instance_add_flow(struct mtl_main_impl* impl, unsigned int ifindex,
                         uint16_t queue_id, uint32_t flow_type, uint32_t src_ip,
                         uint32_t dst_ip, uint16_t src_port, uint16_t dst_port) {
  mtl_message_t msg;
  msg.header.magic = htonl(MTL_MANAGER_MAGIC);
  msg.header.type = htonl(MTL_MSG_TYPE_IF_ADD_FLOW);
  msg.body.if_msg.ifindex = htonl(ifindex);
  msg.body.if_msg.queue_id = htons(queue_id);
  msg.body.if_msg.flow_type = htonl(flow_type);
  msg.body.if_msg.src_ip = htonl(src_ip);
  msg.body.if_msg.dst_ip = htonl(dst_ip);
  msg.body.if_msg.src_port = htons(src_port);
  msg.body.if_msg.dst_port = htons(dst_port);
  msg.header.body_len = htonl(sizeof(mtl_if_message_t));

  return instance_send_and_receive_message(impl, &msg, MTL_MSG_TYPE_IF_FLOW_ID);
}

int mt_instance_del_flow(struct mtl_main_impl* impl, unsigned int ifindex,
                         uint32_t flow_id) {
  mtl_message_t msg;
  msg.header.magic = htonl(MTL_MANAGER_MAGIC);
  msg.header.type = htonl(MTL_MSG_TYPE_IF_DEL_FLOW);
  msg.body.if_msg.ifindex = htonl(ifindex);
  msg.body.if_msg.flow_id = htonl(flow_id);
  msg.header.body_len = htonl(sizeof(mtl_if_message_t));

  return instance_send_and_receive_message(impl, &msg, MTL_MSG_TYPE_RESPONSE);
}

static int instance_silent(void) {
  err("MtlManager runs but does not answer in %d s, restart it\n",
      (int)(MT_INSTANCE_TIMEOUT_MS / MS_PER_S));
  return -ETIMEDOUT;
}

int mt_instance_init(struct mtl_main_impl* impl, struct mtl_init_params* p) {
  impl->instance_fd = -1;
  impl->instance_late_bytes = 0;
  mt_pthread_mutex_init(&impl->instance_mutex, NULL);
  int sock = instance_connect();
  if (sock == -ENOENT || sock == -ECONNREFUSED) {
    warn("%s, no MtlManager runs, assume single instance mode\n", __func__);
    return 0;
  }
  if (sock == -EACCES || sock == -EPERM) {
    warn("%s, no right to connect to %s, lcores may be shared with other programs\n",
         __func__, MTL_MANAGER_SOCK_PATH);
    return 0;
  }
  if (sock == -ETIMEDOUT) return instance_silent();
  if (sock < 0) {
    err("%s, connect to MtlManager fail, %s\n", __func__, strerror(-sock));
    return sock;
  }

  struct mt_user_info* u_info = &impl->u_info;

  mtl_message_t msg;
  msg.header.magic = htonl(MTL_MANAGER_MAGIC);
  msg.header.type = htonl(MTL_MSG_TYPE_REGISTER);
  msg.header.body_len = sizeof(mtl_register_message_t);

  mtl_register_message_t* reg_msg = &msg.body.register_msg;
  reg_msg->pid = htonl(u_info->pid);
  reg_msg->uid = htonl(getuid());
  strncpy(reg_msg->hostname, u_info->hostname, sizeof(reg_msg->hostname) - 1);
  reg_msg->hostname[sizeof(reg_msg->hostname) - 1] = '\0';

  /* manager will load xdp program for afxdp interfaces */
  uint16_t num_xdp_if = 0;
  for (int i = 0; i < p->num_ports; i++) {
    if (mtl_pmd_is_af_xdp(p->pmd[i])) {
      const char* if_name;
      if (p->pmd[i] == MTL_PMD_NATIVE_AF_XDP)
        if_name = mt_native_afxdp_port2if(p->port[i]);
      else
        if_name = mt_dpdk_afxdp_port2if(p->port[i]);
      reg_msg->ifindex[num_xdp_if] = htonl(if_nametoindex(if_name));
      num_xdp_if++;
    }
  }
  reg_msg->num_if = htons(num_xdp_if);

  impl->instance_fd = sock;
  int response = instance_send_and_receive_message(impl, &msg, MTL_MSG_TYPE_RESPONSE);
  if (response != 0) {
    err("%s, register fail\n", __func__);
    impl->instance_fd = -1;
    close(sock);
    /* refused or gone: as without a manager */
    return response == -ETIMEDOUT ? instance_silent() : 0;
  }

  info("%s, succ\n", __func__);

  return 0;
}

int mt_instance_uinit(struct mtl_main_impl* impl) {
  int sock = impl->instance_fd;
  mt_pthread_mutex_destroy(&impl->instance_mutex);
  if (sock <= 0) return -EIO;

  return close(sock);
}

bool mtl_is_manager_alive(void) {
  int sock = instance_connect();
  if (sock < 0) {
    err("%s, MTL manager is not alive\n", __func__);
    return false;
  }

  close(sock);
  return true;
}

#else /* not supported on Windows */

int mt_instance_init(struct mtl_main_impl* impl, struct mtl_init_params* p) {
  impl->instance_fd = -1;
  MTL_MAY_UNUSED(p);
  return 0;
}

int mt_instance_uinit(struct mtl_main_impl* impl) {
  MTL_MAY_UNUSED(impl);
  return -ENOTSUP;
}

int mt_instance_get_lcore(struct mtl_main_impl* impl, uint16_t lcore_id) {
  MTL_MAY_UNUSED(impl);
  MTL_MAY_UNUSED(lcore_id);
  return -ENOTSUP;
}

int mt_instance_put_lcore(struct mtl_main_impl* impl, uint16_t lcore_id) {
  MTL_MAY_UNUSED(impl);
  MTL_MAY_UNUSED(lcore_id);
  return -ENOTSUP;
}

int mt_instance_request_xsks_map_fd(struct mtl_main_impl* impl, unsigned int ifindex) {
  MTL_MAY_UNUSED(impl);
  MTL_MAY_UNUSED(ifindex);
  return -ENOTSUP;
}

int mt_instance_get_queue(struct mtl_main_impl* impl, unsigned int ifindex) {
  MTL_MAY_UNUSED(impl);
  MTL_MAY_UNUSED(ifindex);
  return -ENOTSUP;
}

int mt_instance_put_queue(struct mtl_main_impl* impl, unsigned int ifindex,
                          uint16_t queue_id) {
  MTL_MAY_UNUSED(impl);
  MTL_MAY_UNUSED(ifindex);
  MTL_MAY_UNUSED(queue_id);
  return -ENOTSUP;
}

int mt_instance_add_flow(struct mtl_main_impl* impl, unsigned int ifindex,
                         uint16_t queue_id, uint32_t flow_type, uint32_t src_ip,
                         uint32_t dst_ip, uint16_t src_port, uint16_t dst_port) {
  MTL_MAY_UNUSED(impl);
  MTL_MAY_UNUSED(ifindex);
  MTL_MAY_UNUSED(queue_id);
  MTL_MAY_UNUSED(flow_type);
  MTL_MAY_UNUSED(src_ip);
  MTL_MAY_UNUSED(dst_ip);
  MTL_MAY_UNUSED(src_port);
  MTL_MAY_UNUSED(dst_port);
  return -ENOTSUP;
}

int mt_instance_del_flow(struct mtl_main_impl* impl, unsigned int ifindex,
                         uint32_t flow_id) {
  MTL_MAY_UNUSED(impl);
  MTL_MAY_UNUSED(ifindex);
  MTL_MAY_UNUSED(flow_id);
  return -ENOTSUP;
}

bool mtl_is_manager_alive(void) {
  return false;
}

#endif