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

#include <algorithm>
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

int negotiate_handshake_init(RdmaResources &res, WorkRequest &msg,
                             const Config &config) {
  int local_qps = std::clamp(config.num_qps, 1, kMaxQps);
  bool local_explicit = config.num_qps_explicit;
  bool is_server = config.server_name.empty();

  HandshakeInit local_init{};
  local_init.wr_len = htonll(msg.wr_len);
  local_init.num_qps = htonl(static_cast<uint32_t>(local_qps));
  local_init.flags = htonl(local_explicit ? 1u : 0u);

  HandshakeInit remote_init{};
  if (sock_sync_data(res.sock, static_cast<int>(sizeof(HandshakeInit)),
                     reinterpret_cast<const char *>(&local_init),
                     reinterpret_cast<char *>(&remote_init)) != 0) {
    std::fprintf(stderr, "Failed to exchange handshake init\n");
    return -1;
  }

  int peer_qps =
      std::clamp(static_cast<int>(ntohl(remote_init.num_qps)), 1, kMaxQps);
  bool peer_explicit = (ntohl(remote_init.flags) & 1u) != 0;

  int client_qps = is_server ? peer_qps : local_qps;
  int server_qps = is_server ? local_qps : peer_qps;
  bool client_explicit = is_server ? peer_explicit : local_explicit;
  bool server_explicit = is_server ? local_explicit : peer_explicit;

  int effective = 1;
  if (client_explicit && !server_explicit) {
    effective = client_qps;
  } else if (!client_explicit && server_explicit) {
    effective = server_qps;
  } else {
    effective = std::min(client_qps, server_qps);
  }
  res.num_qps = std::clamp(effective, 1, kMaxQps);

  if (msg.wr_len == 0) {
    msg.wr_len = ntohll(remote_init.wr_len);
  }

#ifdef SCP_DEBUG
  std::fprintf(stdout,
               "Negotiated QPs=%d (client=%d explicit=%d, server=%d explicit=%d)\n",
               res.num_qps, client_qps, client_explicit ? 1 : 0, server_qps,
               server_explicit ? 1 : 0);
#endif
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

int post_send_wr(RdmaResources &res, const WorkRequest &msg, int qp_idx) {
  struct ibv_qp *target_qp = res.qp(qp_idx);
  if (!target_qp) {
    std::fprintf(stderr, "invalid qp_idx=%d in post_send_wr\n", qp_idx);
    return 1;
  }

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
  int rc = ibv_post_send(target_qp, &sr, &bad_wr);
  if (rc) {
    std::fprintf(stderr, "failed to post SR on qp %d\n", qp_idx);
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
    int active_qps = res.num_qps > 0 ? res.num_qps : 1;
    if (res.cdc_recv_slots_per_qp < kMinCdcRecvSlotsPerQp) {
      res.cdc_recv_slots_per_qp = kDefaultCdcRecvSlots;
    }
    size_t total_slots =
        static_cast<size_t>(active_qps) *
        static_cast<size_t>(res.cdc_recv_slots_per_qp + 1);
    auto storage = std::make_unique<CdcMessage[]>(total_slots);
    std::memset(storage.get(), 0, sizeof(CdcMessage) * total_slots);

    size_t total_size = sizeof(CdcMessage) * total_slots;
    res.cdc_mr = ibv_reg_mr(res.pd, storage.get(), total_size, mr_flags);
    if (!res.cdc_mr) {
      std::fprintf(stderr, "CDC: Failed to register MR for CDC message\n");
      return 1;
    }
    res.cdc_storage = std::move(storage);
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

int connect_qps(RdmaResources &res, const WorkRequest &msg,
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

  CmConDataBase local_con_data{};
  CmConDataBase tmp_con_data{};
  local_con_data.mrs.addr =
      htonll(reinterpret_cast<uintptr_t>(msg.sges[0].buf));
  local_con_data.mrs.rkey = htonl(msg.sges[0].mr->rkey);
  local_con_data.mrs.len = htonll(msg.wr_len);
  local_con_data.num_qps = htonl(static_cast<uint32_t>(res.num_qps));
  local_con_data.lid = htons(res.port_attr.lid);
  std::memcpy(local_con_data.gid, &my_gid, 16);

  if (sock_sync_data(res.sock, static_cast<int>(sizeof(CmConDataBase)),
                     reinterpret_cast<const char *>(&local_con_data),
                     reinterpret_cast<char *>(&tmp_con_data)) < 0) {
    std::fprintf(stderr, "failed to exchange connection data between sides\n");
    return 1;
  }

  auto remote_con_data = std::make_unique<CmConDataBase>();
  remote_con_data->mrs.addr = ntohll(tmp_con_data.mrs.addr);
  remote_con_data->mrs.rkey = ntohl(tmp_con_data.mrs.rkey);
  remote_con_data->mrs.len = ntohll(tmp_con_data.mrs.len);
  remote_con_data->num_qps = ntohl(tmp_con_data.num_qps);
  remote_con_data->lid = ntohs(tmp_con_data.lid);
  std::memcpy(remote_con_data->gid, tmp_con_data.gid, 16);

  if (static_cast<int>(remote_con_data->num_qps) != res.num_qps) {
    std::fprintf(stderr, "QP count mismatch during connect: local=%d remote=%u\n",
                 res.num_qps, remote_con_data->num_qps);
    return 1;
  }

  res.remote_props = std::move(remote_con_data);

  std::vector<uint32_t> local_qp_nums(static_cast<size_t>(res.num_qps));
  std::vector<uint32_t> tmp_qp_nums(static_cast<size_t>(res.num_qps));
  for (int q = 0; q < res.num_qps; ++q) {
    local_qp_nums[static_cast<size_t>(q)] =
        htonl(res.qps[static_cast<size_t>(q)]->qp_num);
  }

  int qpn_bytes = static_cast<int>(static_cast<size_t>(res.num_qps) *
                                   sizeof(uint32_t));
  if (sock_sync_data(res.sock, qpn_bytes,
                     reinterpret_cast<const char *>(local_qp_nums.data()),
                     reinterpret_cast<char *>(tmp_qp_nums.data())) < 0) {
    std::fprintf(stderr, "failed to exchange QPN list between sides\n");
    return 1;
  }

  res.remote_qp_nums.resize(static_cast<size_t>(res.num_qps));
  for (int q = 0; q < res.num_qps; ++q) {
    res.remote_qp_nums[static_cast<size_t>(q)] =
        ntohl(tmp_qp_nums[static_cast<size_t>(q)]);
  }

  for (int q = 0; q < res.num_qps; ++q) {
    struct ibv_qp *qp_handle = res.qps[static_cast<size_t>(q)];
    struct ibv_qp_attr query_attr {};
    struct ibv_qp_init_attr init_attr {};
    int rc = ibv_query_qp(qp_handle, &query_attr, IBV_QP_STATE, &init_attr);
    if (rc != 0 || query_attr.qp_state != IBV_QPS_RESET) {
      std::fprintf(stderr, "QP %d not in RESET state\n", q);
      return 1;
    }

    if (modify_qp_to_init(qp_handle, config)) {
      std::fprintf(stderr, "change QP %d state to INIT failed\n", q);
      return 1;
    }

    if (config.sync_mode == SyncMode::Cdc) {
      for (int j = 0; j < res.cdc_recv_slots_per_qp; ++j) {
        int id = q * res.cdc_recv_slots_per_qp + j;
        CdcMessage *buf = res.cdc_recv_buf_ptr(id);
        if (!buf ||
            post_receive_cdc_ex(buf, qp_handle, res.cdc_mr,
                                static_cast<uint64_t>(id))) {
          std::fprintf(stderr,
                       "in connect_qps: post_receive_cdc_ex failed (qp=%d slot=%d)\n",
                       q, j);
          return 1;
        }
      }
    }

    if (modify_qp_to_rtr(qp_handle, res.remote_qp_nums[static_cast<size_t>(q)],
                         res.remote_props->lid, res.remote_props->gid,
                         config)) {
      std::fprintf(stderr, "failed to modify QP %d state to RTR\n", q);
      return 1;
    }

    if (modify_qp_to_rts(qp_handle)) {
      std::fprintf(stderr, "failed to modify QP %d state to RTS\n", q);
      return 1;
    }
  }

  /* 建链屏障：确保双端所有 QP 均已进入 RTS 且预发布满 RR 后再开始收发 */
  char ready_tx = 'R';
  char ready_rx = 0;
  if (sock_sync_data(res.sock, 1, &ready_tx, &ready_rx) < 0 ||
      ready_rx != 'R') {
    std::fprintf(stderr, "failed post-RTS TCP barrier\n");
    return 1;
  }

  return 0;
}

} // namespace

void RdmaResources::destroy() {
  if (cdc_mr) {
    ibv_dereg_mr(cdc_mr);
    cdc_mr = nullptr;
  }
  cdc_storage.reset();

  qp_destroy_all(*this);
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
  remote_qp_nums.clear();
  remote_props.reset();
  num_qps = 0;
  cdc_recv_slots_per_qp = kDefaultCdcRecvSlots;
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

  if (negotiate_handshake_init(res, msg, config) != 0) {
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

  res.cq = ibv_create_cq(res.ib_ctx, cq_size, nullptr, res.comp_channel, 0);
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

int qp_create_all(RdmaResources &res, int num_qps, int max_send_wr,
                  int max_recv_wr, int max_send_sge, int max_recv_sge) {
  qp_destroy_all(res);
  res.num_qps = std::clamp(num_qps, 1, kMaxQps);
  res.qps.resize(static_cast<size_t>(res.num_qps), nullptr);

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

  for (int q = 0; q < res.num_qps; ++q) {
    res.qps[static_cast<size_t>(q)] = ibv_create_qp(res.pd, &qp_init_attr);
    if (!res.qps[static_cast<size_t>(q)]) {
      std::fprintf(stderr, "failed to create QP %d/%d\n", q + 1, res.num_qps);
      qp_destroy_all(res);
      return 1;
    }
  }

  gettimeofday(&res.start_time, nullptr);
  res.is_alive = true;
  return 0;
}

void qp_destroy_all(RdmaResources &res) {
  for (auto *&qp_handle : res.qps) {
    if (qp_handle) {
      if (ibv_destroy_qp(qp_handle)) {
        std::fprintf(stderr, "failed to destroy QP\n");
      }
      qp_handle = nullptr;
    }
  }
  res.qps.clear();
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
  int target_qps = res.num_qps > 0 ? res.num_qps : config.num_qps;
  if (!res.is_alive || static_cast<int>(res.qps.size()) != target_qps) {
    if (qp_create_all(res, target_qps, kQpMaxSendWr, kQpMaxRecvWr,
                      kQpMaxSendSge, kQpMaxRecvSge)) {
      return 1;
    }
  }
  if (mr_create(res, msg)) {
    std::fprintf(stderr, "mr_create failed register mr\n");
    return 1;
  }
  if (connect_qps(res, msg, config)) {
    std::fprintf(stderr, "failed to connect QPs\n");
    return 1;
  }
  return 0;
}

int trans_post(RdmaResources &res, const WorkRequest &msg, int qp_idx) {
  if (post_send_wr(res, msg, qp_idx)) {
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
