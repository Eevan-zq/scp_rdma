/*
 * scp_rdma.hpp - SCP over RDMA 公共头文件 (C++17 / Multi-QP)
 */

#ifndef SCP_RDMA_HPP_
#define SCP_RDMA_HPP_

#include "../rdma_trans_src/rdma_cdc/rdma_cdc.hpp"
#include "../rdma_trans_src/rdma_resources.hpp"
#include "../rdma_trans_src/rdma_socket/rdma_trans.hpp"
#include "scp_rdma_protocol.hpp"

#include <sys/stat.h>
#include <unistd.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace scp {

/* 默认配置 */
inline constexpr uint32_t kDefaultPort = 1777;
inline constexpr int kDefaultIbPort = 1;
inline constexpr int kDefaultGidIdx = 3;
inline constexpr int kDefaultNumQps = 1;
inline constexpr int kMaxQps = rdma::kMaxQps;
inline constexpr const char *kDefaultDevName = "mlx5_0";

/* 进度回调函数类型 */
using ProgressCallback = std::function<void(const std::string &filename,
                                            uint64_t transferred, uint64_t total)>;

/* Move-only POSIX 文件描述符 RAII 封装 */
class UniqueFd {
public:
  UniqueFd() = default;
  explicit UniqueFd(int fd) : fd_(fd) {}
  ~UniqueFd() { reset(); }

  UniqueFd(const UniqueFd &) = delete;
  UniqueFd &operator=(const UniqueFd &) = delete;

  UniqueFd(UniqueFd &&other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
  UniqueFd &operator=(UniqueFd &&other) noexcept {
    if (this != &other) {
      reset();
      fd_ = other.fd_;
      other.fd_ = -1;
    }
    return *this;
  }

  int get() const { return fd_; }
  explicit operator bool() const { return fd_ >= 0; }

  int close_checked() {
    if (fd_ < 0) {
      return 0;
    }
    int rc = ::close(fd_);
    fd_ = -1;
    return rc;
  }

  void reset(int new_fd = -1) {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = new_fd;
  }

private:
  int fd_ = -1;
};

/* scp_rdma 配置结构 */
struct ScpConfig {
  std::string dev_name = kDefaultDevName;
  std::string server_addr;
  std::string output_dir;
  uint32_t port = kDefaultPort;
  int ib_port = kDefaultIbPort;
  int gid_idx = kDefaultGidIdx;
  int num_qps = kDefaultNumQps;
  bool num_qps_explicit = false;
  bool recursive = false;
  bool verbose = false;
  bool is_server = false;
  bool no_link = false; /* true: 跟随软链接 (stat); false: 保留软链接 (lstat) */
  ProgressCallback progress_cb;
};

/* 传输统计信息 */
struct ScpStats {
  uint64_t total_bytes = 0;
  uint32_t total_files = 0;
  uint32_t total_dirs = 0;
  uint32_t total_symlinks = 0;
};

/* 持久 RDMA 会话上下文 (RAII 管理多 QP、动态多缓冲槽位、MR 与传输资源) */
class ScpSession {
public:
  ScpSession() = default;
  ~ScpSession() { destroy(); }

  ScpSession(const ScpSession &) = delete;
  ScpSession &operator=(const ScpSession &) = delete;

  int init(const ScpConfig &cfg);
  int allocate_buffers(int target_slots);
  void destroy();

  ScpConfig config;
  rdma::Config rdma_config;
  rdma::RdmaResources res;
  State state = State::Idle;

  ScpStats stats;

  bool session_established = false;
  int num_slots = kDefaultBufferSlots;
  void *session_buf = nullptr;
  struct ibv_mr *session_mr = nullptr;
  rdma::Sge session_sge{};

  std::array<char *, kMaxBufferSlots> slot_buf{};
  std::array<struct ibv_mr *, kMaxBufferSlots> slot_mr{};
  std::array<bool, kMaxBufferSlots> slot_free{};
  int current_slot = 0;
  int pending_acks = 0;
  bool dual_buffer_enabled = true;

private:
  bool initialized_ = false;
};

/* 发送端实现 */
class ScpSender {
public:
  explicit ScpSender(ScpSession &session) : ctx_(session) {}

  int run(const std::string &local_path, const std::string &remote_path);

private:
  int ensure_session_established();
  int send_file(const std::string &local_path, const std::string &remote_path);
  int send_directory(const std::string &local_path,
                     const std::string &remote_path);
  int send_symlink(const std::string &local_path,
                   const std::string &remote_path, const struct stat &st);

  int send_sync(rdma::WorkRequest &wr);
  int prepare_transfer_resources(rdma::WorkRequest &wr);

  int handle_ack_recv(uint64_t wr_id);
  int harvest_completions(bool blocking);
  int wait_for_rdma_write_completion();
  int wait_for_slot(int slot_id);
  int acquire_free_slot();
  int drain_pending_acks();

  ScpSession &ctx_;
};

/* 接收端实现 */
class ScpReceiver {
public:
  explicit ScpReceiver(ScpSession &session) : ctx_(session) {}

  int run();

private:
  int prepare_receive_resources(rdma::WorkRequest &wr);

  ScpSession &ctx_;
};

/* 工具函数 */
std::string format_size(uint64_t bytes);
void default_progress(const std::string &filename, uint64_t transferred,
                      uint64_t total);

} // namespace scp

#endif // SCP_RDMA_HPP_
