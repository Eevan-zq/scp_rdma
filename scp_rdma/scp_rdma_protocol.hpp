/*
 * scp_rdma_protocol.hpp - SCP over RDMA 传输协议定义 (C++17)
 */

#ifndef SCP_RDMA_PROTOCOL_HPP_
#define SCP_RDMA_PROTOCOL_HPP_

#include <cstddef>
#include <cstdint>

namespace scp {

/* 最大文件名/相对路径长度 */
inline constexpr size_t kMaxFilenameLen = 1024;

/* 最大路径长度 */
inline constexpr size_t kMaxPathLen = 4096;

/* O_DIRECT 自适应阈值 (< 64KB 走 Page Cache，避免大量小文件刷盘开销) */
inline constexpr uint64_t kDirectIoThreshold = 64ULL * 1024ULL;

/* 单次传输的最大数据块大小：8MB x 8 slots = 64MB */
inline constexpr size_t kChunkSize = 8ULL * 1024ULL * 1024ULL;

/* slot 内数据区的 4KB 对齐偏移，使发送端和接收端都能零拷贝 O_DIRECT DMA */
inline constexpr size_t kDataOffset = 4096;

/* 合并缓冲区大小 (4KB 的整数倍) */
inline constexpr size_t kCombinedChunkSize = kChunkSize + kDataOffset;

/* 多缓冲槽位数与总会话缓冲大小 */
inline constexpr int kMultiBufferSlots = 8;
inline constexpr size_t kMultiBufferTotalSize =
    kCombinedChunkSize * static_cast<size_t>(kMultiBufferSlots);

/* 协议魔数与版本号 */
inline constexpr uint32_t kProtocolMagic = 0x53435052u; /* "SCPR" */
inline constexpr uint8_t kProtocolVersion = 1;

enum class CmdType : uint8_t {
  None = 0,
  FileMeta = 1,
  FileData = 2,
  DirEnter = 3,
  DirLeave = 4,
  TransferEnd = 5,
  Error = 6,
  Ack = 7
};

enum class FileType : uint8_t {
  Regular = 0,
  Directory = 1,
  Symlink = 2
};

enum class State : uint8_t {
  Idle = 0,
  Connecting = 1,
  Ready = 2,
  Sending = 3,
  Receiving = 4,
  Completed = 5,
  Error = 6
};

struct __attribute__((packed)) PacketHeader {
  uint32_t magic;
  uint8_t version;
  uint8_t cmd_type;
  uint16_t flags;
  uint32_t payload_len;
  uint32_t seq_num;
};

struct __attribute__((packed)) FileMeta {
  PacketHeader header;
  char file_name[kMaxFilenameLen];
  uint64_t file_size;
  uint32_t file_mode;
  uint8_t file_type;
  uint8_t reserved[3];
  uint32_t total_chunks;
  uint64_t mtime;
};

struct __attribute__((packed)) DataChunk {
  PacketHeader header;
  uint32_t chunk_index;
  uint32_t chunk_size;
  uint64_t offset;
  uint32_t checksum;
};

struct __attribute__((packed)) DirInfo {
  PacketHeader header;
  char dir_name[kMaxFilenameLen];
  uint32_t dir_mode;
  uint32_t num_entries;
};

struct __attribute__((packed)) ErrorMsg {
  PacketHeader header;
  int32_t error_code;
  char error_msg[256];
};

struct __attribute__((packed)) TransferEnd {
  PacketHeader header;
  uint64_t total_bytes;
  uint32_t total_files;
  uint32_t total_dirs;
  uint32_t status;
};

static_assert(sizeof(PacketHeader) == 16, "PacketHeader size mismatch");
static_assert(sizeof(FileMeta) == 1068, "FileMeta size mismatch");
static_assert(sizeof(DataChunk) == 36, "DataChunk size mismatch");
static_assert(sizeof(DirInfo) == 1048, "DirInfo size mismatch");
static_assert(sizeof(ErrorMsg) == 276, "ErrorMsg size mismatch");
static_assert(sizeof(TransferEnd) == 36, "TransferEnd size mismatch");

inline void init_packet_header(PacketHeader *header, CmdType cmd_type,
                               uint32_t payload_len) {
  header->magic = kProtocolMagic;
  header->version = kProtocolVersion;
  header->cmd_type = static_cast<uint8_t>(cmd_type);
  header->flags = 0;
  header->payload_len = payload_len;
  header->seq_num = 0;
}

inline int validate_header(const PacketHeader *header) {
  if (header->magic != kProtocolMagic) {
    return -1;
  }
  if (header->version != kProtocolVersion) {
    return -2;
  }
  return 0;
}

inline uint32_t calc_checksum(const void *data, size_t len) {
  const auto *p = static_cast<const uint8_t *>(data);
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; ++i) {
    crc ^= p[i];
    for (int j = 0; j < 8; ++j) {
      crc = (crc >> 1) ^ (0xEDB88320u & (~(crc & 1u) + 1u));
    }
  }
  return ~crc;
}

} // namespace scp

#endif // SCP_RDMA_PROTOCOL_HPP_
