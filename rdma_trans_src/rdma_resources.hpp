#ifndef RDMA_RESOURCES_HPP_
#define RDMA_RESOURCES_HPP_

#include <infiniband/verbs.h>
#include <cstddef>
#include <cstdint>
#include <string>

namespace rdma {

/* QP / CQ 参数 */
inline constexpr int kQpMaxSendWr = 512;
inline constexpr int kQpMaxRecvWr = 64;
inline constexpr int kQpMaxSendSge = 16;
inline constexpr int kQpMaxRecvSge = 16;

/* ibv_wc 批量轮询上限 */
inline constexpr int kQpMaxPollWc = 64;

/* CQ 容量 */
inline constexpr int kCqMaxSize = ((kQpMaxSendWr + kQpMaxRecvWr) * 3 / 2);

/* 同步 poll_cq 超时时间 (ms) */
inline constexpr unsigned long kMaxPollCqTimeoutMs = 2000;

/* CDC 预分配接收槽位数 */
inline constexpr int kCdcRecvSlots = 16;

/* 同步模式 */
enum class SyncMode : int {
  None = 0, /* 无同步，仅使用 RDMA Write */
  Cdc = 1,  /* 使用 CDC 同步 (Write + Send) */
  Imme = 2  /* 使用 Write with Immediate 同步 */
};

/* RDMA 操作类型 */
enum class OpType : int {
  Send = 0,
  Read = 1,
  Write = 2,
  WriteWithImm = 3
};

/* RDMA 传输配置 */
struct Config {
  std::string dev_name;
  std::string server_name;
  uint32_t tcp_port = 1777;
  int ib_port = 1;
  int gid_idx = 3;
  int traffic_class = 0;
  bool use_rdma_cm = false;
  SyncMode sync_mode = SyncMode::Cdc;
};

/* 分散/聚集条目 */
struct Sge {
  void *buf = nullptr;
  size_t buf_len = 0;
  struct ibv_mr *mr = nullptr;
};

/* RDMA 工作请求描述 */
struct WorkRequest {
  OpType op_type = OpType::Write;
  Sge *sges = nullptr;
  int sge_count = 0;
  size_t wr_len = 0;
  uint32_t imm_data = 0;
  uint64_t remote_offset = 0;
};

} // namespace rdma

#endif // RDMA_RESOURCES_HPP_
