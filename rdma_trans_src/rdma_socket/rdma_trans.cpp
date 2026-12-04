#include "rdma_trans.hpp"

#include <arpa/inet.h>
#include <byteswap.h>
#include <endian.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace rdma {

namespace {

#if __BYTE_ORDER == __LITTLE_ENDIAN
inline uint64_t htonll(uint64_t x) { return bswap_64(x); }
inline uint64_t ntohll(uint64_t x) { return bswap_64(x); }
#elif __BYTE_ORDER == __BIG_ENDIAN
inline uint64_t htonll(uint64_t x) { return x; }
inline uint64_t ntohll(uint64_t x) { return x; }
#else
#error "__BYTE_ORDER is neither __LITTLE_ENDIAN nor __BIG_ENDIAN"
#endif

int sock_connect(const char *servername, int port) {
  struct addrinfo *resolved_addr = nullptr;
  char service[16];
  int sockfd = -1;
  int listenfd = -1;
  struct addrinfo hints {};
  hints.ai_flags = AI_PASSIVE;
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;

  if (std::snprintf(service, sizeof(service), "%d", port) < 0) {
    return -1;
  }

  int gai_rc = getaddrinfo(servername, service, &hints, &resolved_addr);
  if (gai_rc != 0) {
    std::fprintf(stderr, "%s for %s:%d\n", gai_strerror(gai_rc),
                 servername ? servername : "(null)", port);
    return -1;
  }

  for (struct addrinfo *it = resolved_addr; it != nullptr; it = it->ai_next) {
    sockfd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
    if (sockfd < 0) {
      continue;
    }

    if (servername != nullptr) {
      if (connect(sockfd, it->ai_addr, it->ai_addrlen) == 0) {
        break;
      }
      std::fprintf(stderr, "failed connect\n");
      close(sockfd);
      sockfd = -1;
    } else {
      listenfd = sockfd;
      sockfd = -1;
      int opt = 1;
      if (setsockopt(listenfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) <
          0) {
        std::fprintf(stderr, "failed to set SO_REUSEADDR\n");
      }
      if (bind(listenfd, it->ai_addr, it->ai_addrlen) != 0) {
        perror("server bind");
        close(listenfd);
        listenfd = -1;
        continue;
      }
      if (listen(listenfd, 1) != 0) {
        perror("server listen");
        close(listenfd);
        listenfd = -1;
        continue;
      }
      sockfd = accept(listenfd, nullptr, nullptr);
      close(listenfd);
      listenfd = -1;
      if (sockfd >= 0) {
        break;
      }
    }
  }

  if (listenfd >= 0) {
    close(listenfd);
  }
  if (resolved_addr) {
    freeaddrinfo(resolved_addr);
  }
  if (sockfd < 0) {
    if (servername) {
      std::fprintf(stderr, "Couldn't connect to %s\n", servername);
    } else {
      perror("server accept");
      std::fprintf(stderr, "accept() failed\n");
    }
  }
  return sockfd;
}

int sock_sync_data(int sock, int xfer_size, const char *local_data,
                   char *remote_data) {
  int total_written = 0;
  while (total_written < xfer_size) {
    ssize_t rc = write(sock, local_data + total_written,
                       static_cast<size_t>(xfer_size - total_written));
    if (rc < 0) {
      if (errno == EINTR)
        continue;
      std::fprintf(stderr,
                   "Failed writing data during sock_sync_data (errno=%d)\n",
                   errno);
      return -1;
    }
    if (rc == 0) {
      return -1;
    }
    total_written += static_cast<int>(rc);
  }

  int total_read_bytes = 0;
  while (total_read_bytes < xfer_size) {
    ssize_t read_bytes = read(sock, remote_data + total_read_bytes,
                              static_cast<size_t>(xfer_size - total_read_bytes));
    if (read_bytes > 0) {
      total_read_bytes += static_cast<int>(read_bytes);
    } else if (read_bytes == 0) {
      std::fprintf(stderr, "Peer closed connection during sock_sync_data\n");
      return -1;
    } else {
      if (errno == EINTR)
        continue;
      return -1;
    }
  }
  return 0;
}

int sock_async_data(RdmaResources &res, WorkRequest &msg, const Config &config) {
  if (!config.server_name.empty()) {
    size_t length = msg.wr_len;
    size_t written = 0;
    while (written < sizeof(size_t)) {
      ssize_t rc = write(res.sock,
                         reinterpret_cast<const char *>(&length) + written,
                         sizeof(size_t) - written);
      if (rc < 0) {
        if (errno == EINTR)
          continue;
        std::fprintf(
            stderr,
            "Failed writing length data during sock_async_data (errno=%d)\n",
            errno);
        return -1;
      }
      if (rc == 0) {
        return -1;
      }
      written += static_cast<size_t>(rc);
    }
    return 0;
  }

  if (msg.wr_len != 0) {
    return 0;
  }

  size_t remote_len = 0;
  size_t total_read_bytes = 0;
  while (total_read_bytes < sizeof(size_t)) {
    ssize_t read_bytes = read(
        res.sock, reinterpret_cast<char *>(&remote_len) + total_read_bytes,
        sizeof(size_t) - total_read_bytes);
    if (read_bytes > 0) {
      total_read_bytes += static_cast<size_t>(read_bytes);
    } else if (read_bytes == 0) {
      std::fprintf(stderr, "Peer closed connection during sock_async_data\n");
      return -1;
    } else {
      if (errno == EINTR)
        continue;
      std::fprintf(stderr, "Read error during sock_async_data (errno=%d)\n",
                   errno);
      return -1;
    }
  }
  msg.wr_len = remote_len;
  return 0;
}

int poll_completion(RdmaResources &res) {
  struct ibv_wc wc {};
  struct timeval cur_time {};
  gettimeofday(&cur_time, nullptr);
  unsigned long start_time_msec =
      static_cast<unsigned long>(cur_time.tv_sec) * 1000UL +
      static_cast<unsigned long>(cur_time.tv_usec) / 1000UL;
  unsigned long cur_time_msec = start_time_msec;

  do {
    int poll_result = ibv_poll_cq(res.cq, 1, &wc);
    if (poll_result > 0) {
      if (wc.status != IBV_WC_SUCCESS) {
        std::fprintf(stderr, "got bad completion status: 0x%x, opcode: %d\n",
                     wc.status, wc.opcode);
        return 1;
      }
      if (wc.opcode == IBV_WC_RDMA_WRITE || wc.opcode == IBV_WC_SEND ||
          wc.opcode == IBV_WC_RDMA_READ) {
        return 0;
      }
    }
    gettimeofday(&cur_time, nullptr);
    cur_time_msec = static_cast<unsigned long>(cur_time.tv_sec) * 1000UL +
                    static_cast<unsigned long>(cur_time.tv_usec) / 1000UL;
  } while ((cur_time_msec - start_time_msec) < kMaxPollCqTimeoutMs);

  std::fprintf(stderr, "completion wasn't found in the CQ after timeout\n");
  return 1;
}

int post_send_wr(RdmaResources &res, const WorkRequest &msg) {
  std::array<struct ibv_sge, kQpMaxSendSge> sge_stack{};
  std::vector<struct ibv_sge> sge_heap;
  struct ibv_sge *sge_list = sge_stack.data();

  if (msg.sge_count > kQpMaxSendSge) {
    sge_heap.resize(static_cast<size_t>(msg.sge_count));
    sge_list = sge_heap.data();
  }

  for (int i = 0; i < msg.sge_count; ++i) {
    sge_list[i].addr = reinterpret_cast<uintptr_t>(msg.sges[i].buf);
    sge_list[i].length = static_cast<uint32_t>(msg.sges[i].buf_len);
    sge_list[i].lkey = msg.sges[i].mr->lkey;
  }

  struct ibv_send_wr sr {};
  sr.next = nullptr;
  sr.wr_id = 0;
  sr.sg_list = sge_list;
  sr.num_sge = msg.sge_count;

  switch (msg.op_type) {
  case OpType::Send:
    sr.opcode = IBV_WR_SEND;
    break;
  case OpType::Read:
    sr.opcode = IBV_WR_RDMA_READ;
    break;
  case OpType::Write:
    sr.opcode = IBV_WR_RDMA_WRITE;
    break;
  case OpType::WriteWithImm:
    sr.opcode = IBV_WR_RDMA_WRITE_WITH_IMM;
    sr.imm_data = htonl(msg.imm_data);
    break;
  default:
    std::fprintf(stderr, "failed to post msg post_send\n");
    return 1;
  }

  sr.send_flags = IBV_SEND_SIGNALED;
  if (sr.opcode != IBV_WR_SEND) {
    sr.wr.rdma.remote_addr = res.remote_props->mrs.addr + msg.remote_offset;
    sr.wr.rdma.rkey = res.remote_props->mrs.rkey;
  }

  struct ibv_send_wr *bad_wr = nullptr;
  int rc = ibv_post_send(res.qp, &sr, &bad_wr);
  if (rc) {
    std::fprintf(stderr, "failed to post SR\n");
  }
  return rc;
}

int mr_create(RdmaResources &res, WorkRequest &msg) {
#ifdef SCP_DEBUG
  std::fprintf(stderr, "you are in mr_create() \n");
#endif
  size_t size = 0;
  if (msg.wr_len != 0) {
    size = msg.wr_len;
  } else {
    if (!res.remote_props || res.remote_props->mrs.len == 0) {
      std::fprintf(stderr, "failed to create mr3\n");
      return 1;
    }
    size = res.remote_props->mrs.len;
  }

  (void)size;
#ifdef SCP_DEBUG
  std::fprintf(stderr, "mr_create  msg->wr_len: %zu \n", msg.wr_len);
  std::fprintf(stderr, "mr_create  size: %zu \n", size);
#endif

  int mr_flags =
      IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE;

  for (int i = 0; i < msg.sge_count; ++i) {
    msg.sges[i].mr =
        ibv_reg_mr(res.pd, msg.sges[i].buf, msg.sges[i].buf_len, mr_flags);
    if (!msg.sges[i].mr) {
      std::fprintf(stderr, "ibv_reg_mr failed with mr_flags=0x%x\n", mr_flags);
      return 1;
    }
  }

  if (!res.cdc_mr) {
    const int slots = kCdcRecvSlots;
    auto storage = std::make_unique<CdcMessage[]>(static_cast<size_t>(slots + 1));
    std::memset(storage.get(), 0, sizeof(CdcMessage) * static_cast<size_t>(slots + 1));

    size_t total_size = sizeof(CdcMessage) * static_cast<size_t>(slots + 1);
    res.cdc_mr = ibv_reg_mr(res.pd, storage.get(), total_size, mr_flags);
    if (!res.cdc_mr) {
      std::fprintf(stderr, "CDC: Failed to register MR for CDC message\n");
      return 1;
    }

    res.cdc_storage = std::move(storage);
    res.cdc_recv_slots = slots;
    res.cdc_recv_bufs.resize(static_cast<size_t>(slots));
    for (int idx = 0; idx < slots; ++idx) {
      res.cdc_recv_bufs[static_cast<size_t>(idx)] = &res.cdc_storage[idx];
    }
    res.cdc_send_buf = &res.cdc_storage[slots];
    res.cdc_recv_post_idx = 0;
    res.cdc_recv_cons_idx = 0;
    res.cdc_last_consumed = res.cdc_recv_bufs[0];
  }

  return 0;
}

int modify_qp_to_init(struct ibv_qp *qp, const Config &config) {
  struct ibv_qp_attr attr {};
  attr.qp_state = IBV_QPS_INIT;
  attr.port_num = static_cast<uint8_t>(config.ib_port);
  attr.pkey_index = 0;
  attr.qp_access_flags =
      IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE;

  int flags =
      IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS;
  int rc = ibv_modify_qp(qp, &attr, flags);
  if (rc) {
    std::fprintf(stderr, "failed to modify QP state to INIT\n");
  }
  return rc;
}

int modify_qp_to_rtr(struct ibv_qp *qp, uint32_t remote_qpn, uint16_t dlid,
                     const uint8_t *dgid, const Config &config) {
  struct ibv_qp_attr attr {};
  attr.qp_state = IBV_QPS_RTR;
  attr.path_mtu = IBV_MTU_4096;
  attr.dest_qp_num = remote_qpn;
  attr.rq_psn = 0;
  attr.max_dest_rd_atomic = 1;
  attr.min_rnr_timer = 0x12;
  attr.ah_attr.is_global = 0;
  attr.ah_attr.dlid = dlid;
  attr.ah_attr.sl = 0;
  attr.ah_attr.src_path_bits = 0;
  attr.ah_attr.port_num = static_cast<uint8_t>(config.ib_port);

  if (config.gid_idx >= 0) {
    attr.ah_attr.is_global = 1;
    attr.ah_attr.port_num = static_cast<uint8_t>(config.ib_port);
    std::memcpy(&attr.ah_attr.grh.dgid, dgid, 16);
    attr.ah_attr.grh.flow_label = 0;
    attr.ah_attr.grh.hop_limit = 1;
    attr.ah_attr.grh.sgid_index = static_cast<uint8_t>(config.gid_idx);
    attr.ah_attr.grh.traffic_class = 0;
  }

  int flags = IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
              IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER;
  int rc = ibv_modify_qp(qp, &attr, flags);
  if (rc) {
    std::fprintf(stderr, "failed to modify QP state to RTR\n");
  }
  return rc;
}

int modify_qp_to_rts(struct ibv_qp *qp) {
  struct ibv_qp_attr attr {};
  attr.qp_state = IBV_QPS_RTS;
  attr.timeout = 0x12;
  attr.retry_cnt = 6;
  attr.rnr_retry = 7;
  attr.sq_psn = 0;
  attr.max_rd_atomic = 1;

  int flags = IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
              IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC;
  int rc = ibv_modify_qp(qp, &attr, flags);
  if (rc) {
    std::fprintf(stderr, "failed to modify QP state to RTS\n");
  }
  return rc;
}

int connect_qp(RdmaResources &res, const WorkRequest &msg,
               const Config &config) {
  union ibv_gid my_gid {};
  if (config.gid_idx >= 0) {
    int rc = ibv_query_gid(res.ib_ctx, static_cast<uint8_t>(config.ib_port),
                           config.gid_idx, &my_gid);
    if (rc) {
      std::fprintf(stderr, "could not get gid for port %d, index %d\n",
                   config.ib_port, config.gid_idx);
      return rc;
    }
  }

  CmConDataEx local_con_data{};
  CmConDataEx tmp_con_data{};
  local_con_data.mrs.addr =
      htonll(reinterpret_cast<uintptr_t>(msg.sges[0].buf));
  local_con_data.mrs.rkey = htonl(msg.sges[0].mr->rkey);
  local_con_data.mrs.len = htonll(msg.wr_len);
  local_con_data.qp_num = htonl(res.qp->qp_num);
  local_con_data.lid = htons(res.port_attr.lid);
  std::memcpy(local_con_data.gid, &my_gid, 16);

  if (sock_sync_data(res.sock, static_cast<int>(sizeof(CmConDataEx)),
                     reinterpret_cast<const char *>(&local_con_data),
                     reinterpret_cast<char *>(&tmp_con_data)) < 0) {
    std::fprintf(stderr, "failed to exchange connection data between sides\n");
    return 1;
  }

  auto remote_con_data = std::make_unique<CmConDataEx>();
  remote_con_data->mrs.addr = ntohll(tmp_con_data.mrs.addr);
  remote_con_data->mrs.rkey = ntohl(tmp_con_data.mrs.rkey);
  remote_con_data->mrs.len = ntohll(tmp_con_data.mrs.len);
  remote_con_data->qp_num = ntohl(tmp_con_data.qp_num);
  remote_con_data->lid = ntohs(tmp_con_data.lid);
  std::memcpy(remote_con_data->gid, tmp_con_data.gid, 16);

  res.remote_props = std::move(remote_con_data);

  struct ibv_qp_attr query_attr {};
  struct ibv_qp_init_attr init_attr {};
  int rc = ibv_query_qp(res.qp, &query_attr, IBV_QP_STATE, &init_attr);
  if (rc == 0 && query_attr.qp_state == IBV_QPS_RESET) {
    rc = modify_qp_to_init(res.qp, config);
    if (rc) {
      std::fprintf(stderr, "change QP state to INIT failed\n");
      return rc;
    }

    if (config.sync_mode == SyncMode::Cdc) {
      CdcMessage *buf = res.acquire_cdc_post_buf();
      rc = post_receive_cdc(buf, res.qp, res.cdc_mr);
      if (rc) {
        std::fprintf(stderr, "in connect qp: post_receive_cdc failed\n");
        return rc;
      }
    }

    rc = modify_qp_to_rtr(res.qp, res.remote_props->qp_num,
                          res.remote_props->lid, res.remote_props->gid,
                          config);
    if (rc) {
      std::fprintf(stderr, "failed to modify QP state to RTR\n");
      return rc;
    }

    rc = modify_qp_to_rts(res.qp);
    if (rc) {
      std::fprintf(stderr, "failed to modify QP state to RTS\n");
      return rc;
    }
  }

  return rc;
}

} // namespace

CdcMessage *RdmaResources::acquire_cdc_post_buf() {
  if (cdc_recv_bufs.empty() || cdc_recv_slots == 0) {
    return nullptr;
  }
  CdcMessage *buf = cdc_recv_bufs[static_cast<size_t>(cdc_recv_post_idx)];
  cdc_recv_post_idx = (cdc_recv_post_idx + 1) % cdc_recv_slots;
  return buf;
}

CdcMessage *RdmaResources::consume_cdc_buf() {
  if (cdc_recv_bufs.empty() || cdc_recv_slots == 0) {
    return nullptr;
  }
  CdcMessage *buf = cdc_recv_bufs[static_cast<size_t>(cdc_recv_cons_idx)];
  cdc_recv_cons_idx = (cdc_recv_cons_idx + 1) % cdc_recv_slots;
  cdc_last_consumed = buf;
  return buf;
}

void RdmaResources::destroy() {
  if (cdc_mr) {
    ibv_dereg_mr(cdc_mr);
    cdc_mr = nullptr;
  }
  cdc_send_buf = nullptr;
  cdc_recv_bufs.clear();
  cdc_storage.reset();
  cdc_recv_slots = 0;
  cdc_recv_post_idx = 0;
  cdc_recv_cons_idx = 0;
  cdc_last_consumed = nullptr;

  qp_destroy(*this);
  cq_destroy(*this);
  pd_destroy(*this);

  if (ib_ctx) {
    if (ibv_close_device(ib_ctx)) {
      std::fprintf(stderr, "failed to close device context\n");
    }
    ib_ctx = nullptr;
  }
  if (sock >= 0) {
    if (close(sock)) {
      std::fprintf(stderr, "failed to close socket\n");
    }
    sock = -1;
  }
  remote_props.reset();
}

int sock_established(RdmaResources &res, WorkRequest &msg, const Config &config) {
  if (res.sock < 0) {
    if (!config.server_name.empty()) {
      res.sock = sock_connect(config.server_name.c_str(),
                              static_cast<int>(config.tcp_port));
      if (res.sock < 0) {
        std::fprintf(stderr,
                     "failed to establish TCP connection to server %s, port %u\n",
                     config.server_name.c_str(), config.tcp_port);
        return 1;
      }
    } else {
#ifdef SCP_DEBUG
      std::fprintf(stdout, "waiting on port %u for TCP connection\n",
                   config.tcp_port);
#endif
      res.sock = sock_connect(nullptr, static_cast<int>(config.tcp_port));
      if (res.sock < 0) {
        std::fprintf(
            stderr,
            "failed to establish TCP connection with client on port %u\n",
            config.tcp_port);
        return 1;
      }
    }
  }

  if (sock_async_data(res, msg, config) != 0) {
    std::fprintf(stderr, "sock_async_data failed\n");
    if (res.sock >= 0) {
      close(res.sock);
      res.sock = -1;
    }
    return 1;
  }
  return 0;
}

int pd_create(RdmaResources &res) {
  res.pd = ibv_alloc_pd(res.ib_ctx);
  if (!res.pd) {
    std::fprintf(stderr, "ibv_alloc_pd failed\n");
    return 1;
  }
  return 0;
}

void pd_destroy(RdmaResources &res) {
  if (res.pd) {
    if (ibv_dealloc_pd(res.pd)) {
      std::fprintf(stderr, "failed to deallocate PD\n");
    }
    res.pd = nullptr;
  }
}

int cq_create(RdmaResources &res, int cq_size) {
  res.cq = ibv_create_cq(res.ib_ctx, cq_size, nullptr, nullptr, 0);
  if (!res.cq) {
    std::fprintf(stderr, "failed to create CQ with %d entries\n", cq_size);
    return 1;
  }
  return 0;
}

void cq_destroy(RdmaResources &res) {
  if (res.cq) {
    if (ibv_destroy_cq(res.cq)) {
      std::fprintf(stderr, "failed to destroy CQ\n");
    }
    res.cq = nullptr;
  }
  if (res.epoll_fd >= 0) {
    close(res.epoll_fd);
    res.epoll_fd = -1;
  }
  if (res.comp_channel) {
    ibv_destroy_comp_channel(res.comp_channel);
    res.comp_channel = nullptr;
  }
  res.async_mode = false;
}

int cq_create_async(RdmaResources &res, int cq_size) {
  res.epoll_fd = -1;
  res.comp_channel = nullptr;
  res.async_mode = false;

  res.comp_channel = ibv_create_comp_channel(res.ib_ctx);
  if (!res.comp_channel) {
    std::fprintf(stderr, "cq_create_async: failed to create comp_channel\n");
    return 1;
  }

  int flags = fcntl(res.comp_channel->fd, F_GETFL);
  if (flags < 0 ||
      fcntl(res.comp_channel->fd, F_SETFL, flags | O_NONBLOCK) < 0) {
    std::fprintf(stderr, "cq_create_async: failed to set non-blocking\n");
    cq_destroy(res);
    return 1;
  }

  res.cq =
      ibv_create_cq(res.ib_ctx, cq_size, nullptr, res.comp_channel, 0);
  if (!res.cq) {
    std::fprintf(stderr, "cq_create_async: failed to create CQ with %d entries\n",
                 cq_size);
    cq_destroy(res);
    return 1;
  }

  if (ibv_req_notify_cq(res.cq, 0)) {
    std::fprintf(stderr,
                 "cq_create_async: failed to request CQ notification\n");
    cq_destroy(res);
    return 1;
  }

  res.epoll_fd = epoll_create1(0);
  if (res.epoll_fd < 0) {
    std::fprintf(stderr, "cq_create_async: failed to create epoll\n");
    cq_destroy(res);
    return 1;
  }

  struct epoll_event ev {};
  ev.events = EPOLLIN;
  ev.data.fd = res.comp_channel->fd;
  if (epoll_ctl(res.epoll_fd, EPOLL_CTL_ADD, res.comp_channel->fd, &ev) < 0) {
    std::fprintf(stderr, "cq_create_async: failed to add to epoll\n");
    cq_destroy(res);
    return 1;
  }

  res.async_mode = true;
#ifdef SCP_DEBUG
  std::fprintf(stdout, "cq_create_async: created async CQ with epoll\n");
#endif
  return 0;
}

int async_wait_completion(RdmaResources &res, struct ibv_wc *wc, int max_wc,
                          int timeout_ms) {
  int ne = ibv_poll_cq(res.cq, max_wc, wc);
  if (ne > 0) {
    return ne;
  }
  if (ne < 0) {
    std::fprintf(stderr, "async_wait_completion: poll_cq error\n");
    return -1;
  }
  if (timeout_ms == 0) {
    return 0;
  }

  {
    struct ibv_cq *ev_cq = nullptr;
    void *ev_ctx = nullptr;
    int drained = 0;
    while (ibv_get_cq_event(res.comp_channel, &ev_cq, &ev_ctx) == 0) {
      drained++;
    }
    if (drained > 0) {
      ibv_ack_cq_events(res.cq, static_cast<unsigned int>(drained));
    }
  }

  if (ibv_req_notify_cq(res.cq, 0)) {
    std::fprintf(stderr, "async_wait_completion: req_notify error\n");
    return -1;
  }

  ne = ibv_poll_cq(res.cq, max_wc, wc);
  if (ne > 0) {
    return ne;
  }
  if (ne < 0) {
    std::fprintf(stderr, "async_wait_completion: poll_cq error after rearm\n");
    return -1;
  }

  struct epoll_event events[1] {};
  int n = epoll_wait(res.epoll_fd, events, 1, timeout_ms);
  if (n < 0) {
    if (errno == EINTR) {
      return 0;
    }
    std::fprintf(stderr, "async_wait_completion: epoll_wait error\n");
    return -1;
  }
  if (n == 0) {
    return 0;
  }

  {
    struct ibv_cq *ev_cq = nullptr;
    void *ev_ctx = nullptr;
    if (ibv_get_cq_event(res.comp_channel, &ev_cq, &ev_ctx)) {
      std::fprintf(stderr, "async_wait_completion: get_cq_event error\n");
      return -1;
    }
    ibv_ack_cq_events(ev_cq, 1);
  }

  if (ibv_req_notify_cq(res.cq, 0)) {
    std::fprintf(stderr, "async_wait_completion: req_notify error\n");
    return -1;
  }

  ne = ibv_poll_cq(res.cq, max_wc, wc);
  if (ne < 0) {
    std::fprintf(stderr, "async_wait_completion: poll_cq error after event\n");
    return -1;
  }
  return ne;
}

void mr_destroy(WorkRequest &msg) {
  if (msg.sges) {
    for (int i = 0; i < msg.sge_count; ++i) {
      if (msg.sges[i].mr) {
        if (ibv_dereg_mr(msg.sges[i].mr)) {
          std::fprintf(stderr, "failed to deregister MR\n");
        }
        msg.sges[i].mr = nullptr;
      }
    }
  }
}

int qp_create(RdmaResources &res, int max_send_wr, int max_recv_wr,
              int max_send_sge, int max_recv_sge) {
  struct ibv_qp_init_attr qp_init_attr {};
  qp_init_attr.qp_type = IBV_QPT_RC;
  qp_init_attr.sq_sig_all = 0;
  qp_init_attr.send_cq = res.cq;
  qp_init_attr.recv_cq = res.cq;
  qp_init_attr.cap.max_send_wr = static_cast<uint32_t>(max_send_wr);
  qp_init_attr.cap.max_recv_wr = static_cast<uint32_t>(max_recv_wr);
  qp_init_attr.cap.max_send_sge = static_cast<uint32_t>(max_send_sge);
  qp_init_attr.cap.max_recv_sge = static_cast<uint32_t>(max_recv_sge);
  qp_init_attr.cap.max_inline_data = 64;

  res.qp = ibv_create_qp(res.pd, &qp_init_attr);
  if (!res.qp) {
    std::fprintf(stderr, "failed to create QP\n");
    return 1;
  }

  gettimeofday(&res.start_time, nullptr);
  res.is_alive = true;
  return 0;
}

void qp_destroy(RdmaResources &res) {
  if (res.qp) {
    if (ibv_destroy_qp(res.qp)) {
      std::fprintf(stderr, "failed to destroy QP\n");
    }
    res.qp = nullptr;
  }
  res.is_alive = false;
  res.start_time.tv_sec = 0;
  res.start_time.tv_usec = 0;
}

int context_init(RdmaResources &res, Config &config) {
  res.destroy();

  int num_devices = 0;
  struct ibv_device **dev_list = ibv_get_device_list(&num_devices);
  if (!dev_list) {
    std::fprintf(stderr, "failed to get IB devices list\n");
    return 1;
  }

  if (num_devices <= 0) {
    std::fprintf(stderr, "found %d device(s)\n", num_devices);
    ibv_free_device_list(dev_list);
    return 1;
  }
#ifdef SCP_DEBUG
  std::fprintf(stdout, "found %d device(s)\n", num_devices);
#endif

  struct ibv_device *ib_dev = nullptr;
  for (int i = 0; i < num_devices; ++i) {
    const char *name = ibv_get_device_name(dev_list[i]);
    if (config.dev_name.empty()) {
      config.dev_name = name;
      std::fprintf(stderr, "device not specified, using first one found: %s\n",
                   config.dev_name.c_str());
    }
    if (config.dev_name == name) {
      ib_dev = dev_list[i];
      break;
    }
  }

  if (!ib_dev) {
    std::fprintf(stderr, "IB device %s wasn't found\n",
                 config.dev_name.c_str());
    ibv_free_device_list(dev_list);
    return 1;
  }

  res.ib_ctx = ibv_open_device(ib_dev);
  ibv_free_device_list(dev_list);

  if (!res.ib_ctx) {
    std::fprintf(stderr, "failed to open device %s\n", config.dev_name.c_str());
    return 1;
  }

  if (ibv_query_port(res.ib_ctx, static_cast<uint8_t>(config.ib_port),
                     &res.port_attr)) {
    std::fprintf(stderr, "ibv_query_port on port %d failed\n", config.ib_port);
    res.destroy();
    return 1;
  }

  return 0;
}

int trans_init(RdmaResources &res, WorkRequest &msg, const Config &config) {
  if (mr_create(res, msg)) {
    std::fprintf(stderr, "mr_create failed register mr\n");
    return 1;
  }
  if (connect_qp(res, msg, config)) {
    std::fprintf(stderr, "failed to connect QPs\n");
    return 1;
  }
  return 0;
}

int trans_post(RdmaResources &res, const WorkRequest &msg) {
  if (post_send_wr(res, msg)) {
    std::fprintf(stderr, "failed to post SR\n");
    return 1;
  }
  return 0;
}

int trans_completion(RdmaResources &res) {
  if (poll_completion(res)) {
    std::fprintf(stderr, "poll completion failed\n");
    return 1;
  }
  return 0;
}

} // namespace rdma
