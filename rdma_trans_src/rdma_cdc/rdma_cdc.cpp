#include "rdma_cdc.hpp"
#include <cstdio>
#include <cstring>

namespace rdma {

int post_receive_cdc(void *cdc_addr, struct ibv_qp *qp, struct ibv_mr *mr) {
  struct ibv_sge sge {};
  sge.addr = reinterpret_cast<uintptr_t>(cdc_addr);
  sge.length = sizeof(CdcMessage);
  sge.lkey = mr->lkey;

  struct ibv_recv_wr rr {};
  rr.next = nullptr;
  rr.wr_id = 0;
  rr.sg_list = &sge;
  rr.num_sge = 1;

  struct ibv_recv_wr *bad_wr = nullptr;
  int rc = ibv_post_recv(qp, &rr, &bad_wr);
  if (rc) {
    std::fprintf(stderr, "rdma_cdc: failed to post RR\n");
  }
#ifdef SCP_DEBUG
  else {
    std::fprintf(stdout, "rdma_cdc: Receive Request was posted\n");
  }
#endif
  return rc;
}

int post_receive_cdc_ex(void *cdc_addr, struct ibv_qp *qp, struct ibv_mr *mr,
                        uint64_t wr_id) {
  struct ibv_sge sge {};
  sge.addr = reinterpret_cast<uintptr_t>(cdc_addr);
  sge.length = sizeof(CdcMessage);
  sge.lkey = mr->lkey;

  struct ibv_recv_wr rr {};
  rr.next = nullptr;
  rr.wr_id = wr_id;
  rr.sg_list = &sge;
  rr.num_sge = 1;

  struct ibv_recv_wr *bad_wr = nullptr;
  int rc = ibv_post_recv(qp, &rr, &bad_wr);
  if (rc) {
    std::fprintf(stderr, "rdma_cdc_ex: failed to post RR (wr_id=%llu)\n",
                 static_cast<unsigned long long>(wr_id));
  }
  return rc;
}

int post_send_cdc(void *cdc_addr, struct ibv_qp *qp, struct ibv_mr *mr) {
  struct ibv_sge sge {};
  sge.addr = reinterpret_cast<uintptr_t>(cdc_addr);
  sge.length = sizeof(CdcMessage);
  sge.lkey = mr->lkey;

  struct ibv_send_wr sr {};
  sr.next = nullptr;
  sr.wr_id = 0;
  sr.sg_list = &sge;
  sr.num_sge = 1;
  sr.opcode = IBV_WR_SEND;
  sr.send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE;

  struct ibv_send_wr *bad_wr = nullptr;
  int rc = ibv_post_send(qp, &sr, &bad_wr);
  if (rc) {
    std::fprintf(stderr, "failed to post SR\n");
  }
#ifdef SCP_DEBUG
  else {
    std::fprintf(stdout, "rdma_cdc: Send Request was posted\n");
  }
#endif
  return rc;
}

int cdc_completion(struct ibv_cq *cq) {
  struct ibv_wc wc {};
  while (true) {
    int poll_result = ibv_poll_cq(cq, 1, &wc);
    if (poll_result < 0) {
      std::fprintf(stderr, "poll CQ failed in cdc_completion\n");
      return 1;
    }
    if (poll_result == 0) {
      continue;
    }
    if (wc.status != IBV_WC_SUCCESS) {
      std::fprintf(stderr, "bad cdc status: 0x%x, opcode: %d\n", wc.status,
                   wc.opcode);
      return 1;
    }
    if (wc.opcode == IBV_WC_RECV) {
#ifdef SCP_DEBUG
      std::fprintf(stderr, "cdc_completion: RECV wr_id=%llu\n",
                   static_cast<unsigned long long>(wc.wr_id));
#endif
      return 0;
    }
  }
}

} // namespace rdma
