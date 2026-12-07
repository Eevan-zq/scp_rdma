#ifndef RDMA_TRANS_HPP_
#define RDMA_TRANS_HPP_

#include "../rdma_cdc/rdma_cdc.hpp"
#include "../rdma_resources.hpp"
#include <infiniband/verbs.h>
#include <sys/time.h>
#include <cstdint>
#include <memory>
#include <vector>

namespace rdma {

/* 建链初始协商包（交换缓冲长度与 QP 数量） */
struct __attribute__((packed)) HandshakeInit {
  uint64_t wr_len;
  uint32_t num_qps;
  uint32_t flags; /* bit 0: 是否显式指定 -q */
};

/* 建链时交换的内存区信息 */
struct __attribute__((packed)) CmMrData {
  uint32_t rkey;
  uint64_t addr;
  size_t len;
};

/* 建链时交换的全局连接信息（QP 号数组紧随其后交换） */
struct __attribute__((packed)) CmConDataBase {
  uint16_t lid;
  uint8_t gid[16];
  uint32_t num_qps;
  CmMrData mrs;
};

static_assert(sizeof(HandshakeInit) == 16, "HandshakeInit size mismatch");
static_assert(sizeof(CmMrData) == 20, "CmMrData size mismatch");
static_assert(sizeof(CmConDataBase) == 42, "CmConDataBase size mismatch");

/* RAII 管理的 RDMA 多 QP / CQ / PD / Device / CDC 资源句柄 */
class RdmaResources {
public:
  RdmaResources() = default;
  ~RdmaResources() { destroy(); }

  RdmaResources(const RdmaResources &) = delete;
  RdmaResources &operator=(const RdmaResources &) = delete;

  struct ibv_qp *qp(int qp_idx = 0) const {
    if (qp_idx < 0 || qp_idx >= static_cast<int>(qps.size())) {
      return nullptr;
    }
    return qps[static_cast<size_t>(qp_idx)];
  }

  CdcMessage *cdc_recv_buf_ptr(int recv_buf_id) const {
    int total_recv = num_qps * cdc_recv_slots_per_qp;
    if (!cdc_storage || recv_buf_id < 0 || recv_buf_id >= total_recv) {
      return nullptr;
    }
    return &cdc_storage[static_cast<size_t>(recv_buf_id)];
  }

  CdcMessage *cdc_send_buf_ptr(int qp_idx) const {
    if (!cdc_storage || qp_idx < 0 || qp_idx >= num_qps) {
      return nullptr;
    }
    size_t base = static_cast<size_t>(num_qps) *
                  static_cast<size_t>(cdc_recv_slots_per_qp);
    return &cdc_storage[base + static_cast<size_t>(qp_idx)];
  }

  int qp_index_from_wr_id(uint64_t wr_id) const {
    if (cdc_recv_slots_per_qp <= 0) {
      return -1;
    }
    return static_cast<int>(wr_id /
                            static_cast<uint64_t>(cdc_recv_slots_per_qp));
  }

  void destroy();

  bool is_alive = false;
  int sock = -1;
  struct timeval start_time {};
  struct ibv_device_attr device_attr {};
  struct ibv_port_attr port_attr {};
  struct ibv_context *ib_ctx = nullptr;
  struct ibv_pd *pd = nullptr;
  struct ibv_cq *cq = nullptr;

  std::vector<struct ibv_qp *> qps;
  int num_qps = 0;
  int cdc_recv_slots_per_qp = kDefaultCdcRecvSlots;
  std::vector<uint32_t> remote_qp_nums;

  struct ibv_mr *cdc_mr = nullptr;
  std::unique_ptr<CdcMessage[]> cdc_storage;

  std::unique_ptr<CmConDataBase> remote_props;

  struct ibv_comp_channel *comp_channel = nullptr;
  int epoll_fd = -1;
  bool async_mode = false;
};

int context_init(RdmaResources &res, Config &config);
int pd_create(RdmaResources &res);
int cq_create(RdmaResources &res, int cq_size);
int cq_create_async(RdmaResources &res, int cq_size);
int qp_create_all(RdmaResources &res, int num_qps, int max_send_wr,
                  int max_recv_wr, int max_send_sge, int max_recv_sge);

void qp_destroy_all(RdmaResources &res);
void cq_destroy(RdmaResources &res);
void pd_destroy(RdmaResources &res);
void mr_destroy(WorkRequest &msg);

int sock_established(RdmaResources &res, WorkRequest &msg, const Config &config);
int trans_init(RdmaResources &res, WorkRequest &msg, const Config &config);
int trans_post(RdmaResources &res, const WorkRequest &msg, int qp_idx = 0);
int trans_completion(RdmaResources &res);

int async_wait_completion(RdmaResources &res, struct ibv_wc *wc, int max_wc,
                          int timeout_ms);

} // namespace rdma

#endif // RDMA_TRANS_HPP_
