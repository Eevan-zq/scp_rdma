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

/* 建链时交换的内存区信息 */
struct __attribute__((packed)) CmMrData {
  uint32_t rkey;
  uint64_t addr;
  size_t len;
};

/* 建链时交换的 QP/GID/MR 信息 */
struct __attribute__((packed)) CmConDataEx {
  uint16_t lid;
  uint8_t gid[16];
  uint32_t qp_num;
  CmMrData mrs;
};

static_assert(sizeof(CmMrData) == 20,
              "CmMrData wire layout must match C cm_mr_data_t");
static_assert(sizeof(CmConDataEx) == 42,
              "CmConDataEx wire layout must match C cm_con_data_ex_t");

/* RAII 管理的 RDMA QP/CQ/PD/Device/CDC 资源句柄 */
class RdmaResources {
public:
  RdmaResources() = default;
  ~RdmaResources() { destroy(); }

  RdmaResources(const RdmaResources &) = delete;
  RdmaResources &operator=(const RdmaResources &) = delete;

  CdcMessage *acquire_cdc_post_buf();
  CdcMessage *consume_cdc_buf();
  void destroy();

  bool is_alive = false;
  int sock = -1;
  struct timeval start_time {};
  struct ibv_device_attr device_attr {};
  struct ibv_port_attr port_attr {};
  struct ibv_context *ib_ctx = nullptr;
  struct ibv_pd *pd = nullptr;
  struct ibv_cq *cq = nullptr;
  struct ibv_qp *qp = nullptr;

  struct ibv_mr *cdc_mr = nullptr;
  std::unique_ptr<CdcMessage[]> cdc_storage;
  CdcMessage *cdc_send_buf = nullptr;
  std::vector<CdcMessage *> cdc_recv_bufs;
  int cdc_recv_slots = 0;
  int cdc_recv_post_idx = 0;
  int cdc_recv_cons_idx = 0;
  CdcMessage *cdc_last_consumed = nullptr;

  std::unique_ptr<CmConDataEx> remote_props;

  struct ibv_comp_channel *comp_channel = nullptr;
  int epoll_fd = -1;
  bool async_mode = false;
};

int context_init(RdmaResources &res, Config &config);
int pd_create(RdmaResources &res);
int cq_create(RdmaResources &res, int cq_size);
int cq_create_async(RdmaResources &res, int cq_size);
int qp_create(RdmaResources &res, int max_send_wr, int max_recv_wr,
              int max_send_sge, int max_recv_sge);

void qp_destroy(RdmaResources &res);
void cq_destroy(RdmaResources &res);
void pd_destroy(RdmaResources &res);
void mr_destroy(WorkRequest &msg);

int sock_established(RdmaResources &res, WorkRequest &msg, const Config &config);
int trans_init(RdmaResources &res, WorkRequest &msg, const Config &config);
int trans_post(RdmaResources &res, const WorkRequest &msg);
int trans_completion(RdmaResources &res);

int async_wait_completion(RdmaResources &res, struct ibv_wc *wc, int max_wc,
                          int timeout_ms);

} // namespace rdma

#endif // RDMA_TRANS_HPP_
