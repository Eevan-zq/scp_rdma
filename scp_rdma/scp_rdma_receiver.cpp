/*
 * scp_rdma_receiver.cpp - SCP over RDMA 接收端实现 (C++17 / Multi-QP + O_DIRECT + 4线程异步写盘)
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "scp_rdma.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace scp {

namespace {

inline constexpr int kWriterThreads = 4;
inline constexpr size_t kWriterQueueCap =
    static_cast<size_t>(kMaxBufferSlots) * 2;

/* 完整写入所有字节，处理 EINTR 与 partial write */
ssize_t pwrite_full(int fd, const void *buf, size_t count, off_t offset) {
  size_t written = 0;
  while (written < count) {
    ssize_t n = ::pwrite(fd, static_cast<const char *>(buf) + written,
                         count - written, offset + static_cast<off_t>(written));
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (n == 0) {
      errno = EIO;
      return -1;
    }
    written += static_cast<size_t>(n);
  }
  return static_cast<ssize_t>(written);
}

struct WriteTask {
  int fd = -1;
  void *data_ptr = nullptr;
  size_t chunk_size = 0;
  uint64_t offset = 0;
  bool use_direct = false;
  int slot_id = 0;
  int qp_idx = 0;
  rdma::CdcMessage cdc_template{};
};

/* RAII 异步并发写盘线程池 */
class AsyncWriterPool {
public:
  explicit AsyncWriterPool(ScpSession &session) : ctx_(session) {
    threads_.reserve(kWriterThreads);
    for (int i = 0; i < kWriterThreads; ++i) {
      threads_.emplace_back(&AsyncWriterPool::worker_loop, this);
    }
  }

  ~AsyncWriterPool() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stop_ = true;
    }
    work_cv_.notify_all();
    for (auto &t : threads_) {
      if (t.joinable()) {
        t.join();
      }
    }
  }

  AsyncWriterPool(const AsyncWriterPool &) = delete;
  AsyncWriterPool &operator=(const AsyncWriterPool &) = delete;

  bool submit(const WriteTask &task) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (io_error_.load(std::memory_order_acquire) ||
        count_ >= kWriterQueueCap) {
      return false;
    }
    queue_[tail_] = task;
    tail_ = (tail_ + 1) % kWriterQueueCap;
    count_++;
    in_flight_++;
    work_cv_.notify_one();
    return true;
  }

  bool drain() {
    std::unique_lock<std::mutex> lock(mutex_);
    drain_cv_.wait(lock, [this]() { return in_flight_ == 0; });
    return !io_error_.load(std::memory_order_acquire);
  }

  bool has_error() const { return io_error_.load(std::memory_order_acquire); }

  std::mutex &send_mutex() { return send_mutex_; }

private:
  void worker_loop() {
    while (true) {
      WriteTask task;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        work_cv_.wait(lock, [this]() { return count_ > 0 || stop_; });
        if (count_ == 0 && stop_) {
          return;
        }
        task = queue_[head_];
        head_ = (head_ + 1) % kWriterQueueCap;
        count_--;
      }

      size_t write_len = task.chunk_size;
      if (task.use_direct && (write_len & 4095) != 0) {
        size_t aligned_len = (write_len + 4095) & ~static_cast<size_t>(4095);
        std::memset(static_cast<char *>(task.data_ptr) + write_len, 0,
                    aligned_len - write_len);
        write_len = aligned_len;
      }

      bool ok = true;
      if (pwrite_full(task.fd, task.data_ptr, write_len,
                      static_cast<off_t>(task.offset)) !=
          static_cast<ssize_t>(write_len)) {
        perror("pwrite");
        ok = false;
      }

      if (ok) {
        std::lock_guard<std::mutex> slock(send_mutex_);
        ctx_.stats.total_bytes += task.chunk_size;
        rdma::CdcMessage *cdc_signal = ctx_.res.cdc_send_buf_ptr(task.qp_idx);
        struct ibv_qp *target_qp = ctx_.res.qp(task.qp_idx);
        if (!cdc_signal || !target_qp) {
          std::fprintf(stderr, "Invalid qp_idx=%d while sending ACK\n",
                       task.qp_idx);
          ok = false;
        } else {
          std::memcpy(cdc_signal, &task.cdc_template, sizeof(*cdc_signal));
          cdc_signal->slot_id = static_cast<uint8_t>(task.slot_id);
          cdc_signal->signal_type = 1; /* ACK */
          cdc_signal->credits =
              static_cast<uint16_t>(ctx_.res.cdc_recv_slots_per_qp);
          cdc_signal->server_is_confirmed = 1;
#ifdef SCP_DEBUG
          std::fprintf(stderr, "[RECEIVER DEBUG] async send ACK slot=%d qp=%d\n",
                       task.slot_id, task.qp_idx);
#endif
          if (rdma::post_send_cdc(cdc_signal, target_qp, ctx_.res.cdc_mr)) {
            std::fprintf(stderr, "Failed to send ACK for slot %d on qp %d\n",
                         task.slot_id, task.qp_idx);
            ok = false;
          }
        }
      }

      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ok) {
          io_error_.store(true, std::memory_order_release);
        }
        in_flight_--;
        if (in_flight_ == 0) {
          drain_cv_.notify_all();
        }
      }
    }
  }

  ScpSession &ctx_;
  std::vector<std::thread> threads_;
  std::mutex mutex_;
  std::condition_variable work_cv_;
  std::condition_variable drain_cv_;
  std::mutex send_mutex_;

  std::array<WriteTask, kWriterQueueCap> queue_{};
  size_t head_ = 0;
  size_t tail_ = 0;
  size_t count_ = 0;
  size_t in_flight_ = 0;
  bool stop_ = false;
  std::atomic<bool> io_error_{false};
};

int receiver_wait_cdc(struct ibv_cq *cq, const AsyncWriterPool &pool,
                      uint64_t &out_wr_id) {
  struct ibv_wc wc {};
  while (true) {
    if (pool.has_error()) {
      std::fprintf(stderr,
                   "receiver_wait_cdc: aborting due to async write error\n");
      return -1;
    }
    int poll_result = ibv_poll_cq(cq, 1, &wc);
    if (poll_result < 0) {
      std::fprintf(stderr, "poll CQ failed in receiver_wait_cdc\n");
      return -1;
    }
    if (poll_result == 0) {
      continue;
    }
    if (wc.status != IBV_WC_SUCCESS) {
      std::fprintf(stderr, "bad cdc status: 0x%x, opcode: %d, wr_id=%llu\n",
                   wc.status, wc.opcode,
                   static_cast<unsigned long long>(wc.wr_id));
      return -1;
    }
    if (wc.opcode == IBV_WC_RECV) {
      out_wr_id = wc.wr_id;
#ifdef SCP_DEBUG
      std::fprintf(stderr, "receiver_wait_cdc: RECV wr_id=%llu\n",
                   static_cast<unsigned long long>(wc.wr_id));
#endif
      return 0;
    }
  }
}

int close_current_file(UniqueFd &fd, uint64_t file_size, bool use_direct) {
  if (!fd) {
    return 0;
  }
  int rc = 0;
  if (use_direct) {
    if (::ftruncate(fd.get(), static_cast<off_t>(file_size)) != 0) {
      perror("ftruncate");
      rc = -1;
    }
  }
  if (fd.close_checked() != 0) {
    perror("close");
    rc = -1;
  }
  return rc;
}

int mkdir_recursive(const char *path) {
  char tmp[kMaxPathLen];
  std::snprintf(tmp, sizeof(tmp), "%s", path);
  size_t len = std::strlen(tmp);
  if (len > 0 && tmp[len - 1] == '/') {
    tmp[len - 1] = '\0';
  }

  if (::mkdir(tmp, 0755) == 0 || errno == EEXIST) {
    return 0;
  }

  for (char *p = tmp + 1; *p; ++p) {
    if (*p == '/') {
      *p = '\0';
      if (::mkdir(tmp, 0755) && errno != EEXIST) {
        return -1;
      }
      *p = '/';
    }
  }
  if (::mkdir(tmp, 0755) && errno != EEXIST) {
    return -1;
  }
  return 0;
}

} // namespace

int ScpReceiver::prepare_receive_resources(rdma::WorkRequest &wr) {
  wr.wr_len = 0;
  if (rdma::sock_established(ctx_.res, wr, ctx_.rdma_config)) {
    return -1;
  }

  int target_slots = std::min(kMaxBufferSlots,
                              std::max(kDefaultBufferSlots,
                                       ctx_.res.num_qps * 2));
  if (ctx_.allocate_buffers(target_slots) != 0) {
    return -1;
  }

  int slots_per_qp = (target_slots + ctx_.res.num_qps - 1) / ctx_.res.num_qps;
  ctx_.res.cdc_recv_slots_per_qp =
      std::max(rdma::kMinCdcRecvSlotsPerQp, slots_per_qp * 2);

  wr.sges = &ctx_.session_sge;
  wr.sge_count = 1;
  wr.wr_len = ctx_.session_sge.buf_len;

  if (rdma::trans_init(ctx_.res, wr, ctx_.rdma_config)) {
    return -1;
  }
  return 0;
}

int ScpReceiver::run() {
  UniqueFd current_fd;
  uint64_t current_file_size = 0;
  bool current_use_direct = false;
  FileType meta_type = FileType::Regular;
  int run_rc = 0;
  char current_path[kMaxPathLen]{};
  char base_dir[kMaxPathLen]{};

  if (!ctx_.config.output_dir.empty()) {
    std::snprintf(base_dir, sizeof(base_dir), "%s",
                  ctx_.config.output_dir.c_str());
    mkdir_recursive(base_dir);
  } else {
    if (!::getcwd(base_dir, sizeof(base_dir))) {
      perror("getcwd");
      return -1;
    }
  }

  AsyncWriterPool writer_pool(ctx_);

  std::printf("Waiting for RDMA connection on port %u...\n", ctx_.config.port);

  while (true) {
    if (!ctx_.session_established) {
      rdma::WorkRequest msg{};
      if (prepare_receive_resources(msg)) {
        std::fprintf(stderr, "Failed to prepare receive resources\n");
        run_rc = -1;
        break;
      }
      ctx_.session_mr = ctx_.session_sge.mr;
      ctx_.session_established = true;
    }

    uint64_t wr_id = 0;
    if (receiver_wait_cdc(ctx_.res.cq, writer_pool, wr_id)) {
      std::fprintf(stderr, "CDC sync failed\n");
      run_rc = -1;
      break;
    }

    int recv_buf_id = static_cast<int>(wr_id);
    rdma::CdcMessage *rx_ptr = ctx_.res.cdc_recv_buf_ptr(recv_buf_id);
    int qp_idx = ctx_.res.qp_index_from_wr_id(wr_id);
    struct ibv_qp *target_qp = ctx_.res.qp(qp_idx);
    if (!rx_ptr || !target_qp) {
      std::fprintf(stderr, "CDC received with invalid wr_id=%llu\n",
                   static_cast<unsigned long long>(wr_id));
      run_rc = -1;
      break;
    }

    rdma::CdcMessage cdc_copy = *rx_ptr;
    int slot_id = cdc_copy.slot_id;
    if (slot_id < 0 || slot_id >= ctx_.num_slots) {
      std::fprintf(stderr, "Invalid slot_id=%d received (num_slots=%d)\n",
                   slot_id, ctx_.num_slots);
      run_rc = -1;
      break;
    }

    char *slot_base = static_cast<char *>(ctx_.session_buf) +
                      (static_cast<size_t>(slot_id) * kCombinedChunkSize);

#ifdef SCP_DEBUG
    std::fprintf(
        stderr,
        "[RECEIVER DEBUG] slot_id=%d, qp=%d, slot_base=%p, offset=%llu\n",
        slot_id, qp_idx, static_cast<void *>(slot_base),
        static_cast<unsigned long long>(static_cast<size_t>(slot_id) *
                                        kCombinedChunkSize));
#endif

    const auto *header = reinterpret_cast<const PacketHeader *>(slot_base);

#ifdef SCP_DEBUG
    std::fprintf(stderr,
                 "[RECEIVER DEBUG] header: magic=0x%x, cmd=%d, len=%u\n",
                 header->magic, header->cmd_type, header->payload_len);
#endif

    if (validate_header(header) != 0) {
      std::fprintf(stderr, "Header validation failed (slot %d)\n", slot_id);
      run_rc = -1;
      break;
    }

    auto cmd = static_cast<CmdType>(header->cmd_type);

    /* 快速路径：普通文件数据块 -> 立即补投当前 QP 的 recv 槽位并派发给写盘线程池 */
    if (cmd == CmdType::FileData && meta_type != FileType::Symlink) {
      if (!current_fd) {
        std::fprintf(stderr, "Error: received FILE_DATA without open file\n");
        run_rc = -1;
        break;
      }

      const auto *chunk_info = reinterpret_cast<const DataChunk *>(slot_base);
      if (chunk_info->chunk_size > kChunkSize) {
        std::fprintf(stderr, "Invalid chunk_size=%u (max=%zu)\n",
                     chunk_info->chunk_size, kChunkSize);
        run_rc = -1;
        break;
      }

      WriteTask task{};
      task.fd = current_fd.get();
      task.data_ptr = slot_base + kDataOffset;
      task.chunk_size = chunk_info->chunk_size;
      task.offset = chunk_info->offset;
      task.use_direct = current_use_direct;
      task.slot_id = slot_id;
      task.qp_idx = qp_idx;
      task.cdc_template = cdc_copy;

      if (rdma::post_receive_cdc_ex(rx_ptr, target_qp, ctx_.res.cdc_mr,
                                    wr_id)) {
        std::fprintf(stderr, "Failed to repost recv buffer (wr_id=%llu)\n",
                     static_cast<unsigned long long>(wr_id));
        run_rc = -1;
        break;
      }

      if (!writer_pool.submit(task)) {
        std::fprintf(stderr, "Failed to submit async write task (slot %d)\n",
                     slot_id);
        run_rc = -1;
        break;
      }
      continue;
    }

    /* 控制消息与符号链接路径：先排空在途异步写任务 */
    if (!writer_pool.drain()) {
      std::fprintf(stderr, "Async write error detected while draining\n");
      run_rc = -1;
      break;
    }

    bool is_end_packet = (cmd == CmdType::TransferEnd);

    if (cmd == CmdType::FileMeta) {
      const auto *meta = reinterpret_cast<const FileMeta *>(slot_base);
      meta_type = static_cast<FileType>(meta->file_type);

      if (close_current_file(current_fd, current_file_size,
                             current_use_direct) != 0) {
        run_rc = -1;
        break;
      }
      current_file_size = 0;
      current_use_direct = false;

      const char *fname = meta->file_name;
      while (*fname == '/')
        fname++;

      size_t blen = std::strlen(base_dir);
      while (blen > 0 && base_dir[blen - 1] == '/')
        blen--;

      std::snprintf(current_path, sizeof(current_path), "%.*s/%s",
                    static_cast<int>(blen), base_dir, fname);

      struct stat target_st {};
      if (::stat(current_path, &target_st) == 0 && S_ISDIR(target_st.st_mode)) {
        std::fprintf(stderr,
                     "Error: Target %s is a directory, cannot overwrite.\n",
                     current_path);
        run_rc = -1;
        break;
      }

      char *last_slash = std::strrchr(current_path, '/');
      if (last_slash) {
        *last_slash = '\0';
        mkdir_recursive(current_path);
        *last_slash = '/';
      }

      if (meta_type != FileType::Symlink) {
        current_file_size = meta->file_size;
        if (current_file_size >= kDirectIoThreshold) {
          current_fd.reset(::open(current_path,
                                  O_WRONLY | O_CREAT | O_TRUNC | O_DIRECT,
                                  meta->file_mode));
          if (current_fd) {
            current_use_direct = true;
          }
        }
        if (!current_fd) {
          current_fd.reset(::open(current_path, O_WRONLY | O_CREAT | O_TRUNC,
                                  meta->file_mode));
        }
        if (!current_fd) {
          perror("open failed");
          run_rc = -1;
          break;
        }
        if (current_file_size >= kDirectIoThreshold) {
          uint64_t alloc_size =
              current_use_direct
                  ? ((current_file_size + 4095) & ~static_cast<uint64_t>(4095))
                  : current_file_size;
          (void)::fallocate(current_fd.get(), 0, 0,
                            static_cast<off_t>(alloc_size));
        }
      }

      if (ctx_.config.verbose) {
        if (meta_type == FileType::Symlink) {
          std::printf("Receiving symlink: %s -> %s\n", fname, current_path);
        } else {
          std::printf("Receiving file: %s -> %s (%llu bytes, %s)\n", fname,
                      current_path,
                      static_cast<unsigned long long>(meta->file_size),
                      current_use_direct ? "O_DIRECT" : "buffered");
        }
      }
      if (meta_type != FileType::Symlink) {
        ctx_.stats.total_files++;
      }
    } else if (cmd == CmdType::FileData) {
      const auto *chunk_info = reinterpret_cast<const DataChunk *>(slot_base);
      const void *data_ptr = slot_base + kDataOffset;

      char link_target[kMaxPathLen];
      uint32_t len = chunk_info->chunk_size;
      if (len >= sizeof(link_target)) {
        len = static_cast<uint32_t>(sizeof(link_target) - 1);
      }

      std::memcpy(link_target, data_ptr, len);
      link_target[len] = '\0';

      ::unlink(current_path);
      if (::symlink(link_target, current_path)) {
        perror("symlink failed");
      } else {
        if (ctx_.config.verbose) {
          std::printf("Created symlink: %s -> %s\n", current_path, link_target);
        }
        ctx_.stats.total_symlinks++;
      }
    } else if (cmd == CmdType::DirEnter) {
      const auto *dir_info = reinterpret_cast<const DirInfo *>(slot_base);
      const char *dname = dir_info->dir_name;
      while (*dname == '/')
        dname++;

      size_t blen = std::strlen(base_dir);
      while (blen > 0 && base_dir[blen - 1] == '/')
        blen--;

      std::snprintf(current_path, sizeof(current_path), "%.*s/%s",
                    static_cast<int>(blen), base_dir, dname);

      mkdir_recursive(current_path);
      ctx_.stats.total_dirs++;
      if (ctx_.config.verbose) {
        std::printf("Created directory: %s\n", current_path);
      }
    } else if (cmd == CmdType::DirLeave) {
      if (ctx_.config.verbose) {
        std::printf("Leaving directory.\n");
      }
      if (close_current_file(current_fd, current_file_size,
                             current_use_direct) != 0) {
        run_rc = -1;
        break;
      }
      current_file_size = 0;
      current_use_direct = false;
    } else if (cmd == CmdType::TransferEnd) {
      if (close_current_file(current_fd, current_file_size,
                             current_use_direct) != 0) {
        run_rc = -1;
        break;
      }
      current_file_size = 0;
      current_use_direct = false;
      std::printf("Transfer completed successfully.\n");
    }

    if (!is_end_packet) {
      if (rdma::post_receive_cdc_ex(rx_ptr, target_qp, ctx_.res.cdc_mr,
                                    wr_id)) {
        std::fprintf(stderr, "Failed to repost next Data Ready receive\n");
        run_rc = -1;
        break;
      }
    }

    int ack_rc = 0;
    {
      std::lock_guard<std::mutex> slock(writer_pool.send_mutex());
      rdma::CdcMessage *cdc_signal = ctx_.res.cdc_send_buf_ptr(qp_idx);
      std::memcpy(cdc_signal, &cdc_copy, sizeof(*cdc_signal));
      cdc_signal->slot_id = static_cast<uint8_t>(slot_id);
      cdc_signal->signal_type = 1; /* ACK */
      cdc_signal->credits =
          static_cast<uint16_t>(ctx_.res.cdc_recv_slots_per_qp);
      cdc_signal->server_is_confirmed = 1;
#ifdef SCP_DEBUG
      std::fprintf(stderr, "[RECEIVER DEBUG] send ACK slot=%d qp=%d\n", slot_id,
                   qp_idx);
#endif
      ack_rc = rdma::post_send_cdc(cdc_signal, target_qp, ctx_.res.cdc_mr);
    }

    if (ack_rc) {
      std::fprintf(stderr, "Failed to send ACK\n");
      run_rc = -1;
      break;
    }

    if (is_end_packet) {
      break;
    }
  }

  if (!writer_pool.drain()) {
    run_rc = -1;
  }
  if (close_current_file(current_fd, current_file_size, current_use_direct) !=
      0) {
    run_rc = -1;
  }

  return run_rc;
}

} // namespace scp
