/*
 * rdma_cdc.hpp - Connection Data Control (CDC) 同步原语
 * 用于在 RDMA Write 后通知对端数据已就绪并回传 ACK/credits
 */

#ifndef RDMA_CDC_HPP_
#define RDMA_CDC_HPP_

#include "../rdma_resources.hpp"
#include <cstdint>

namespace rdma {

struct CdcMessage {
  uint8_t client_is_write;     /* 1 = 发送端已发起写入 */
  uint8_t server_is_confirmed; /* 1 = 接收端已确认处理 */
  uint32_t qp_num;
  uint8_t slot_id;     /* 当前使用的槽位 ID */
  uint8_t signal_type; /* 0 = DATA_READY, 1 = ACK */
  uint16_t credits;    /* peer CDC RECV credits */
  struct ibv_mr *mr;
};

static_assert(sizeof(CdcMessage) == 24,
              "CdcMessage wire layout must match C rdma_cdc_t");

int post_receive_cdc(void *cdc_addr, struct ibv_qp *qp, struct ibv_mr *mr);

int post_receive_cdc_ex(void *cdc_addr, struct ibv_qp *qp, struct ibv_mr *mr,
                        uint64_t wr_id);

int post_send_cdc(void *cdc_addr, struct ibv_qp *qp, struct ibv_mr *mr);

int cdc_completion(struct ibv_cq *cq);

} // namespace rdma

#endif // RDMA_CDC_HPP_
