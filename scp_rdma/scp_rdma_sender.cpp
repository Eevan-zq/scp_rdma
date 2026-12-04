/*
 * scp_rdma_sender.cpp - SCP over RDMA 发送端实现 (C++17 / 8-slot O_DIRECT 流水线)
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "scp_rdma.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace scp {

namespace {

/* 完整读取 count 字节，处理 EINTR 与短读（兼容 O_DIRECT 4KB 对齐） */
ssize_t pread_full(int fd, void *buf, size_t count, off_t offset,
                   bool &use_direct_io) {
  size_t total = 0;
  while (total < count) {
    size_t remain = count - total;
    size_t req_len = remain;
    if (use_direct_io) {
      req_len = (remain + 4095) & ~static_cast<size_t>(4095);
    }

    ssize_t n =
        ::pread(fd, static_cast<char *>(buf) + total, req_len,
                offset + static_cast<off_t>(total));
    if (n < 0) {
      if (errno == EINTR)
        continue;
      if (use_direct_io && errno == EINVAL) {
        int flags = ::fcntl(fd, F_GETFL);
        if (flags >= 0 && ::fcntl(fd, F_SETFL, flags & ~O_DIRECT) == 0) {
          use_direct_io = false;
          continue;
        }
      }
      return -1;
    }
    if (n == 0) {
      break;
    }

    if (static_cast<size_t>(n) > remain) {
      n = static_cast<ssize_t>(remain);
    }
    total += static_cast<size_t>(n);

    if (use_direct_io && total < count && (total & 4095) != 0) {
      int flags = ::fcntl(fd, F_GETFL);
      if (flags < 0 || ::fcntl(fd, F_SETFL, flags & ~O_DIRECT) != 0) {
        return -1;
      }
      use_direct_io = false;
    }
  }
  return static_cast<ssize_t>(total);
}

} // namespace

int ScpSession::init(const ScpConfig &cfg) {
  destroy();

  config = cfg;
  stats = ScpStats{};
  state = State::Idle;
  session_established = false;
  current_slot = 0;
  pending_acks = 0;
  local_credits = 0;
  dual_buffer_enabled = true;

  rdma_config = rdma::Config{};
  rdma_config.dev_name = cfg.dev_name;
  rdma_config.server_name = cfg.server_addr;
  rdma_config.tcp_port = cfg.port;
  rdma_config.ib_port = cfg.ib_port;
  rdma_config.gid_idx = cfg.gid_idx;
  rdma_config.sync_mode = rdma::SyncMode::Cdc;
  rdma_config.use_rdma_cm = false;

  if (rdma::context_init(res, rdma_config)) {
    return -1;
  }
  if (rdma::pd_create(res)) {
    return -1;
  }
  if (rdma::cq_create_async(res, rdma::kCqMaxSize)) {
    return -1;
  }
  if (rdma::qp_create(res, rdma::kQpMaxSendWr, rdma::kQpMaxRecvWr,
                      rdma::kQpMaxSendSge, rdma::kQpMaxRecvSge)) {
    return -1;
  }

  /* 显式 4KB 页对齐分配 8-slot 流水线会话缓冲区 */
  void *aligned_buf = nullptr;
  if (::posix_memalign(&aligned_buf, 4096, kMultiBufferTotalSize) != 0 ||
      !aligned_buf) {
    std::fprintf(stderr, "Failed to allocate aligned session buffer\n");
    return -1;
  }
  session_buf = aligned_buf;
  std::memset(session_buf, 0, kMultiBufferTotalSize);

  session_sge = rdma::Sge{};
  session_sge.buf = session_buf;
  session_sge.buf_len = kMultiBufferTotalSize;

  for (int i = 0; i < kMultiBufferSlots; ++i) {
    slot_buf[static_cast<size_t>(i)] =
        static_cast<char *>(session_buf) +
        static_cast<size_t>(i) * kCombinedChunkSize;
    slot_free[static_cast<size_t>(i)] = true;
    slot_mr[static_cast<size_t>(i)] = nullptr;
  }

  state = State::Ready;
  initialized_ = true;
  return 0;
}

void ScpSession::destroy() {
  if (!initialized_ && !session_buf && !session_mr && !res.ib_ctx &&
      res.sock < 0) {
    return;
  }

#ifdef SCP_DEBUG
  std::fprintf(stderr, "[DESTROY DEBUG] Starting cleanup...\n");
#endif

  for (int i = 0; i < kMultiBufferSlots; ++i) {
    auto idx = static_cast<size_t>(i);
    if (slot_mr[idx] && slot_mr[idx] != session_mr) {
#ifdef SCP_DEBUG
      std::fprintf(stderr, "[DESTROY DEBUG] Deregistering slot_mr[%d]...\n", i);
#endif
      ibv_dereg_mr(slot_mr[idx]);
    }
    slot_mr[idx] = nullptr;
    slot_buf[idx] = nullptr;
    slot_free[idx] = true;
  }

  if (session_mr) {
#ifdef SCP_DEBUG
    std::fprintf(stderr, "[DESTROY DEBUG] Deregistering session_mr...\n");
#endif
    ibv_dereg_mr(session_mr);
    session_mr = nullptr;
    session_sge.mr = nullptr;
  }

  if (session_buf) {
#ifdef SCP_DEBUG
    std::fprintf(stderr, "[DESTROY DEBUG] Freeing session_buf...\n");
#endif
    std::free(session_buf);
    session_buf = nullptr;
    session_sge.buf = nullptr;
    session_sge.buf_len = 0;
  }

  res.destroy();
  session_established = false;
  initialized_ = false;

#ifdef SCP_DEBUG
  std::fprintf(stderr, "[DESTROY DEBUG] Cleanup complete.\n");
#endif
}

void ScpSender::handle_ack_recv(uint64_t wr_id) {
  rdma::CdcMessage *cdc = ctx_.res.consume_cdc_buf();
  int slot_id = cdc ? static_cast<int>(cdc->slot_id) : static_cast<int>(wr_id);

  if (slot_id >= 0 && slot_id < kMultiBufferSlots) {
    auto idx = static_cast<size_t>(slot_id);
#ifdef SCP_DEBUG
    std::fprintf(stderr, "[SENDER DEBUG] ACK received slot=%d pending_before=%d\n",
                 slot_id, ctx_.pending_acks);
#endif
    if (!ctx_.slot_free[idx]) {
      ctx_.slot_free[idx] = true;
      ctx_.pending_acks--;
    }
#ifdef SCP_DEBUG
    else {
      std::fprintf(stderr, "[SENDER DEBUG] ACK slot=%d already free (dup)\n",
                   slot_id);
    }
    std::fprintf(stderr, "[SENDER DEBUG] slot=%d freed pending_after=%d\n",
                 slot_id, ctx_.pending_acks);
#endif
  } else {
    std::fprintf(stderr,
                 "[SENDER DEBUG] ACK with invalid slot_id=%d (wr_id=%llu)\n",
                 slot_id, static_cast<unsigned long long>(wr_id));
  }
}

int ScpSender::harvest_completions(bool blocking) {
  std::array<struct ibv_wc, 32> wc{};
  int timeout_ms = blocking ? 100 : 0;

  int ne = rdma::async_wait_completion(ctx_.res, wc.data(),
                                       static_cast<int>(wc.size()), timeout_ms);
  if (ne < 0) {
    std::fprintf(stderr, "async-pipeline: completion error\n");
    return -1;
  }

  int harvested = 0;
  int errors = 0;

  for (int i = 0; i < ne; ++i) {
    if (wc[static_cast<size_t>(i)].status != IBV_WC_SUCCESS) {
      std::fprintf(stderr,
                   "async-pipeline: WC error status=0x%x, opcode=%d, wr_id=%llu\n",
                   wc[static_cast<size_t>(i)].status,
                   wc[static_cast<size_t>(i)].opcode,
                   static_cast<unsigned long long>(
                       wc[static_cast<size_t>(i)].wr_id));
      errors++;
      continue;
    }

    switch (wc[static_cast<size_t>(i)].opcode) {
    case IBV_WC_RDMA_WRITE:
      break;
    case IBV_WC_RECV:
      handle_ack_recv(wc[static_cast<size_t>(i)].wr_id);
      harvested++;
      break;
    case IBV_WC_SEND:
      break;
    default:
      break;
    }
  }

  if (errors > 0) {
    std::fprintf(stderr, "async-pipeline: %d WC errors detected, aborting\n",
                 errors);
    return -1;
  }
  return harvested;
}

int ScpSender::wait_for_rdma_write_completion() {
  std::array<struct ibv_wc, 16> wc{};

  while (true) {
    int ne = rdma::async_wait_completion(ctx_.res, wc.data(),
                                         static_cast<int>(wc.size()), 100);
    if (ne < 0) {
      std::fprintf(stderr, "sync-write: completion error\n");
      return -1;
    }
    if (ne == 0) {
      continue;
    }

    bool write_done = false;
    for (int i = 0; i < ne; ++i) {
      const auto &cqe = wc[static_cast<size_t>(i)];
      if (cqe.status != IBV_WC_SUCCESS) {
        std::fprintf(stderr,
                     "sync-write: WC error status=0x%x, opcode=%d, wr_id=%llu\n",
                     cqe.status, cqe.opcode,
                     static_cast<unsigned long long>(cqe.wr_id));
        return -1;
      }

      switch (cqe.opcode) {
      case IBV_WC_RDMA_WRITE:
        write_done = true;
        break;
      case IBV_WC_RECV:
        handle_ack_recv(cqe.wr_id);
        break;
      case IBV_WC_SEND:
        break;
      default:
        break;
      }
    }

    if (write_done) {
      return 0;
    }
  }
}

int ScpSender::wait_for_slot(int slot_id) {
  while (!ctx_.slot_free[static_cast<size_t>(slot_id)]) {
    if (harvest_completions(true) < 0) {
      return -1;
    }
  }
  return 0;
}

int ScpSender::acquire_free_slot() {
  while (true) {
    for (int k = 0; k < kMultiBufferSlots; ++k) {
      int candidate = (ctx_.current_slot + k) % kMultiBufferSlots;
      if (ctx_.slot_free[static_cast<size_t>(candidate)]) {
        ctx_.current_slot = (candidate + 1) % kMultiBufferSlots;
        return candidate;
      }
    }
    if (harvest_completions(true) < 0) {
      return -1;
    }
  }
}

int ScpSender::drain_pending_acks() {
  while (ctx_.pending_acks > 0) {
    if (harvest_completions(true) < 0) {
      return -1;
    }
  }
  return 0;
}

int ScpSender::send_sync(rdma::WorkRequest &wr) {
  if (wait_for_slot(0) < 0) {
    return -1;
  }

  rdma::CdcMessage *ack_buf = ctx_.res.acquire_cdc_post_buf();
  if (!ack_buf ||
      rdma::post_receive_cdc_ex(ack_buf, ctx_.res.qp, ctx_.res.cdc_mr, 0)) {
    std::fprintf(stderr, "Failed to post ACK receive\n");
    return -1;
  }
#ifdef SCP_DEBUG
  std::fprintf(stderr, "[SENDER DEBUG] sync: post_recv_ack slot=0\n");
#endif

  if (rdma::trans_post(ctx_.res, wr)) {
    std::fprintf(stderr, "Failed to post RDMA WR\n");
    return -1;
  }

  if (wait_for_rdma_write_completion()) {
    std::fprintf(stderr, "Failed to get RDMA completion\n");
    return -1;
  }

  ctx_.slot_free[0] = false;
  ctx_.pending_acks++;
  rdma::CdcMessage *cdc = ctx_.res.cdc_send_buf;
  std::memset(cdc, 0, sizeof(*cdc));
  cdc->slot_id = 0;
  cdc->signal_type = 0; /* DATA_READY */
  cdc->client_is_write = 1;

#ifdef SCP_DEBUG
  std::fprintf(stderr, "[SENDER DEBUG] send sync DATA_READY slot=0\n");
#endif
  if (rdma::post_send_cdc(ctx_.res.cdc_send_buf, ctx_.res.qp,
                          ctx_.res.cdc_mr)) {
    std::fprintf(stderr, "Failed to post CDC sync\n");
    ctx_.slot_free[0] = true;
    ctx_.pending_acks--;
    return -1;
  }

  if (wait_for_slot(0) < 0) {
    return -1;
  }
#ifdef SCP_DEBUG
  std::fprintf(stderr, "[SENDER DEBUG] sync: ACK received slot=0\n");
#endif
  return 0;
}

int ScpSender::prepare_transfer_resources(rdma::WorkRequest &wr) {
  wr.wr_len = kMultiBufferTotalSize;

  if (rdma::sock_established(ctx_.res, wr, ctx_.rdma_config)) {
    return -1;
  }
  if (rdma::trans_init(ctx_.res, wr, ctx_.rdma_config)) {
    return -1;
  }
  return 0;
}

int ScpSender::send_symlink(const std::string &local_path,
                            const std::string &remote_path,
                            const struct stat &st) {
  char link_target[kMaxPathLen];
  ssize_t len =
      ::readlink(local_path.c_str(), link_target, sizeof(link_target) - 1);
  if (len < 0) {
    perror("readlink");
    return -1;
  }
  link_target[len] = '\0';

  auto *meta = static_cast<FileMeta *>(ctx_.session_buf);
  std::memset(meta, 0, sizeof(FileMeta));
  init_packet_header(&meta->header, CmdType::FileMeta,
                     sizeof(FileMeta) - sizeof(PacketHeader));
  std::snprintf(meta->file_name, sizeof(meta->file_name), "%s",
                remote_path.c_str());
  meta->file_size = static_cast<uint64_t>(len);
  meta->file_mode = st.st_mode;
  meta->file_type = static_cast<uint8_t>(FileType::Symlink);
  meta->total_chunks = 1;

  rdma::WorkRequest wr_meta{};
  wr_meta.op_type = rdma::OpType::Write;
  wr_meta.sges = &ctx_.session_sge;
  wr_meta.sge_count = 1;
  wr_meta.wr_len = sizeof(FileMeta);

  if (!ctx_.session_established) {
    if (prepare_transfer_resources(wr_meta)) {
      return -1;
    }
    ctx_.session_mr = ctx_.session_sge.mr;
    ctx_.session_established = true;
  }

  ctx_.session_sge.buf = ctx_.session_buf;
  ctx_.session_sge.buf_len = sizeof(FileMeta);
  if (send_sync(wr_meta)) {
    return -1;
  }

  constexpr int slot = 0;
  char *slot_base = ctx_.slot_buf[slot];
  auto *data_header = reinterpret_cast<DataChunk *>(slot_base);
  char *data_ptr = slot_base + kDataOffset;

  std::memset(data_header, 0, sizeof(DataChunk));
  init_packet_header(
      &data_header->header, CmdType::FileData,
      static_cast<uint32_t>(static_cast<size_t>(len) + sizeof(DataChunk) -
                            sizeof(PacketHeader)));
  data_header->chunk_index = 0;
  data_header->chunk_size = static_cast<uint32_t>(len);
  data_header->offset = 0;

  std::memcpy(data_ptr, link_target, static_cast<size_t>(len));

  rdma::WorkRequest wr_data{};
  wr_data.op_type = rdma::OpType::Write;
  wr_data.sges = &ctx_.session_sge;
  wr_data.sge_count = 1;
  wr_data.wr_len = kDataOffset + static_cast<size_t>(len);
  wr_data.remote_offset = static_cast<uint64_t>(slot) * kCombinedChunkSize;

  ctx_.session_sge.buf = slot_base;
  ctx_.session_sge.buf_len = wr_data.wr_len;

  if (send_sync(wr_data)) {
    return -1;
  }

  ctx_.stats.total_symlinks++;
  return 0;
}

int ScpSender::send_file(const std::string &local_path,
                         const std::string &remote_path) {
  struct stat st {};
  if (::stat(local_path.c_str(), &st)) {
    perror("stat");
    return -1;
  }

  bool use_direct_io = false;
  UniqueFd fd;
  if (static_cast<uint64_t>(st.st_size) >= kDirectIoThreshold) {
    fd.reset(::open(local_path.c_str(), O_RDONLY | O_DIRECT));
    if (fd) {
      use_direct_io = true;
    }
  }
  if (!fd) {
    fd.reset(::open(local_path.c_str(), O_RDONLY));
    if (!fd) {
      perror("open");
      return -1;
    }
  }

  auto *meta = static_cast<FileMeta *>(ctx_.session_buf);
  std::memset(meta, 0, sizeof(FileMeta));
  init_packet_header(&meta->header, CmdType::FileMeta,
                     sizeof(FileMeta) - sizeof(PacketHeader));
  std::snprintf(meta->file_name, sizeof(meta->file_name), "%s",
                remote_path.c_str());
  meta->file_size = static_cast<uint64_t>(st.st_size);
  meta->file_mode = st.st_mode;
  meta->file_type = static_cast<uint8_t>(FileType::Regular);
  meta->total_chunks = static_cast<uint32_t>(
      (meta->file_size + kChunkSize - 1) / kChunkSize);

  rdma::WorkRequest wr_meta{};
  wr_meta.op_type = rdma::OpType::Write;
  wr_meta.sges = &ctx_.session_sge;
  wr_meta.sge_count = 1;
  wr_meta.wr_len = sizeof(FileMeta);

  if (!ctx_.session_established) {
    if (prepare_transfer_resources(wr_meta)) {
      return -1;
    }
    ctx_.session_mr = ctx_.session_sge.mr;
    ctx_.session_established = true;
  }

  ctx_.session_sge.buf = ctx_.session_buf;
  ctx_.session_sge.buf_len = sizeof(FileMeta);
  if (send_sync(wr_meta)) {
    return -1;
  }

  uint32_t total_chunks = meta->total_chunks;
  uint64_t file_size = meta->file_size;
  uint64_t offset = 0;

  ctx_.current_slot = 0;
  ctx_.pending_acks = 0;
  ctx_.slot_free.fill(true);

  for (uint32_t i = 0; i < total_chunks; ++i) {
    int slot = acquire_free_slot();
    if (slot < 0) {
      std::fprintf(stderr, "dual-buffer: acquire_free_slot failed\n");
      return -1;
    }

    char *slot_base = ctx_.slot_buf[static_cast<size_t>(slot)];
    char *data_ptr = slot_base + kDataOffset;

    size_t to_read = kChunkSize;
    if (offset + to_read > file_size) {
      to_read = static_cast<size_t>(file_size - offset);
    }

    ssize_t n = pread_full(fd.get(), data_ptr, to_read,
                           static_cast<off_t>(offset), use_direct_io);
    if (n != static_cast<ssize_t>(to_read)) {
      std::fprintf(
          stderr,
          "Failed to read chunk %u (offset=%llu, expected=%zu, got=%zd): %s\n",
          i, static_cast<unsigned long long>(offset), to_read, n,
          (n < 0) ? std::strerror(errno) : "unexpected EOF");
      return -1;
    }

    auto *data_header = reinterpret_cast<DataChunk *>(slot_base);
    std::memset(data_header, 0, sizeof(DataChunk));
    init_packet_header(
        &data_header->header, CmdType::FileData,
        static_cast<uint32_t>(static_cast<size_t>(n) + sizeof(DataChunk) -
                              sizeof(PacketHeader)));
    data_header->chunk_index = i;
    data_header->chunk_size = static_cast<uint32_t>(n);
    data_header->offset = offset;

#ifdef SCP_DEBUG
    std::fprintf(stderr, "[SENDER DEBUG] post_recv_ack slot=%d\n", slot);
#endif
    rdma::CdcMessage *ack_buf = ctx_.res.acquire_cdc_post_buf();
    if (!ack_buf ||
        rdma::post_receive_cdc_ex(ack_buf, ctx_.res.qp, ctx_.res.cdc_mr,
                                  static_cast<uint64_t>(slot))) {
      std::fprintf(stderr,
                   "dual-buffer: failed to post ACK receive for slot %d\n",
                   slot);
      return -1;
    }

    rdma::Sge data_sge{};
    data_sge.buf = slot_base;
    data_sge.buf_len = kDataOffset + static_cast<size_t>(n);
    data_sge.mr = ctx_.session_mr;

    uint64_t remote_slot_offset =
        static_cast<uint64_t>(slot) * kCombinedChunkSize;

    rdma::WorkRequest wr_data{};
    wr_data.op_type = rdma::OpType::Write;
    wr_data.sges = &data_sge;
    wr_data.sge_count = 1;
    wr_data.wr_len = kDataOffset + static_cast<size_t>(n);
    wr_data.remote_offset = remote_slot_offset;

    if (rdma::trans_post(ctx_.res, wr_data)) {
      std::fprintf(stderr, "dual-buffer: failed to post RDMA WR slot %d\n",
                   slot);
      return -1;
    }

#ifdef SCP_DEBUG
    std::fprintf(
        stderr,
        "[SENDER DEBUG] chunk %u: slot=%d, local=%p, remote_offset=%llu, "
        "size=%zd\n",
        i, slot, static_cast<void *>(slot_base),
        static_cast<unsigned long long>(remote_slot_offset), n);
#endif

    rdma::CdcMessage *cdc = ctx_.res.cdc_send_buf;
    std::memset(cdc, 0, sizeof(*cdc));
    cdc->slot_id = static_cast<uint8_t>(slot);
    cdc->signal_type = 0; /* DATA_READY */
    cdc->client_is_write = 1;

#ifdef SCP_DEBUG
    std::fprintf(stderr, "[SENDER DEBUG] send DATA_READY slot=%d\n", slot);
#endif
    if (rdma::post_send_cdc(ctx_.res.cdc_send_buf, ctx_.res.qp,
                            ctx_.res.cdc_mr)) {
      std::fprintf(stderr, "dual-buffer: failed to post CDC slot %d\n", slot);
      return -1;
    }

    ctx_.slot_free[static_cast<size_t>(slot)] = false;
    ctx_.pending_acks++;

    offset += static_cast<uint64_t>(n);
    ctx_.stats.total_bytes += static_cast<uint64_t>(n);
    if (ctx_.config.progress_cb) {
      ctx_.config.progress_cb(local_path, offset, file_size);
    }

    if (harvest_completions(false) < 0) {
      std::fprintf(stderr, "dual-buffer: harvest_completions failed\n");
      return -1;
    }
  }

  if (drain_pending_acks() < 0) {
    std::fprintf(stderr, "dual-buffer: drain_pending_acks failed\n");
    return -1;
  }

  ctx_.stats.total_files++;
  return 0;
}

int ScpSender::send_directory(const std::string &local_path,
                              const std::string &remote_path) {
  struct DirCloser {
    void operator()(DIR *d) const {
      if (d) {
        ::closedir(d);
      }
    }
  };
  std::unique_ptr<DIR, DirCloser> dir(::opendir(local_path.c_str()));
  if (!dir) {
    perror("opendir");
    return -1;
  }

  auto *heap_dir = static_cast<DirInfo *>(ctx_.session_buf);
  std::memset(heap_dir, 0, sizeof(DirInfo));
  init_packet_header(&heap_dir->header, CmdType::DirEnter,
                     sizeof(DirInfo) - sizeof(PacketHeader));
  std::snprintf(heap_dir->dir_name, sizeof(heap_dir->dir_name), "%s",
                remote_path.c_str());

  rdma::WorkRequest wr_dir{};
  wr_dir.op_type = rdma::OpType::Write;
  wr_dir.sges = &ctx_.session_sge;
  wr_dir.sge_count = 1;
  wr_dir.wr_len = sizeof(DirInfo);

  if (!ctx_.session_established) {
    if (prepare_transfer_resources(wr_dir)) {
      return -1;
    }
    ctx_.session_mr = ctx_.session_sge.mr;
    ctx_.session_established = true;
  }

  ctx_.session_sge.buf = ctx_.session_buf;
  ctx_.session_sge.buf_len = sizeof(DirInfo);
  if (send_sync(wr_dir)) {
    std::fprintf(stderr, "Failed to send DIR_ENTER command\n");
    return -1;
  }

  struct dirent *entry = nullptr;
  while ((entry = ::readdir(dir.get())) != nullptr) {
    if (std::strcmp(entry->d_name, ".") == 0 ||
        std::strcmp(entry->d_name, "..") == 0) {
      continue;
    }

    std::string sub_local = local_path + "/" + entry->d_name;
    std::string sub_remote = remote_path + "/" + entry->d_name;

    struct stat st {};
    int stat_ret = ctx_.config.no_link ? ::stat(sub_local.c_str(), &st)
                                       : ::lstat(sub_local.c_str(), &st);
    if (stat_ret != 0) {
      continue;
    }

    if (S_ISDIR(st.st_mode)) {
      if (ctx_.config.recursive) {
        if (send_directory(sub_local, sub_remote)) {
          return -1;
        }
      }
    } else if (S_ISLNK(st.st_mode)) {
      if (send_symlink(sub_local, sub_remote, st)) {
        return -1;
      }
    } else {
      if (send_file(sub_local, sub_remote)) {
        return -1;
      }
    }
  }

  ctx_.stats.total_dirs++;

  auto *heap_leave = static_cast<DirInfo *>(ctx_.session_buf);
  std::memset(heap_leave, 0, sizeof(DirInfo));
  init_packet_header(&heap_leave->header, CmdType::DirLeave, 0);

  ctx_.session_sge.buf = ctx_.session_buf;
  ctx_.session_sge.buf_len = sizeof(PacketHeader);
  rdma::WorkRequest wr_leave{};
  wr_leave.op_type = rdma::OpType::Write;
  wr_leave.sges = &ctx_.session_sge;
  wr_leave.sge_count = 1;
  wr_leave.wr_len = sizeof(PacketHeader);

  if (send_sync(wr_leave)) {
    std::fprintf(stderr, "Failed to send DIR_LEAVE command\n");
    return -1;
  }
  return 0;
}

int ScpSender::run(const std::string &local_path,
                   const std::string &remote_path) {
  struct stat st {};
  int stat_ret = ctx_.config.no_link ? ::stat(local_path.c_str(), &st)
                                     : ::lstat(local_path.c_str(), &st);
  if (stat_ret != 0) {
    perror("stat");
    return -1;
  }

  int ret = 0;
  if (S_ISDIR(st.st_mode)) {
    ret = send_directory(local_path, remote_path);
  } else if (S_ISLNK(st.st_mode)) {
    ret = send_symlink(local_path, remote_path, st);
  } else {
    ret = send_file(local_path, remote_path);
  }

  if (ret != 0) {
    std::fprintf(stderr, "Transfer failed, aborting\n");
    return ret;
  }

  auto *heap_end = static_cast<TransferEnd *>(ctx_.session_buf);
  std::memset(heap_end, 0, sizeof(TransferEnd));
  init_packet_header(&heap_end->header, CmdType::TransferEnd,
                     sizeof(TransferEnd) - sizeof(PacketHeader));

  ctx_.session_sge.buf = ctx_.session_buf;
  ctx_.session_sge.buf_len = sizeof(TransferEnd);
  rdma::WorkRequest wr_end{};
  wr_end.op_type = rdma::OpType::Write;
  wr_end.sges = &ctx_.session_sge;
  wr_end.sge_count = 1;
  wr_end.wr_len = sizeof(TransferEnd);

  if (ctx_.session_established) {
    if (send_sync(wr_end)) {
      return -1;
    }
  }
  return 0;
}

} // namespace scp
