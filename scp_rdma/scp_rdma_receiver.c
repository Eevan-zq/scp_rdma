/*
 * scp_rdma_receiver.c - SCP over RDMA 接收端实现 (O_DIRECT + 异步并发写盘版)
 */

#define _GNU_SOURCE /* O_DIRECT 与 fallocate 需要此宏 */

#include "scp_rdma.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SCP_WRITER_THREADS 4
#define SCP_WRITER_QUEUE_CAP (DUAL_BUFFER_SLOTS * 2)

/* 内部辅助：完整写入所有字节，处理 EINTR 和 partial write */
static ssize_t pwrite_full(int fd, const void *buf, size_t count,
                           off_t offset) {
  size_t written = 0;
  while (written < count) {
    ssize_t n = pwrite(fd, (const char *)buf + written, count - written,
                       offset + (off_t)written);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (n == 0) {
      errno = EIO;
      return -1;
    }
    written += (size_t)n;
  }
  return (ssize_t)written;
}

/* ==================== 异步并发写盘线程池 ==================== */

typedef struct {
  int fd;
  void *data_ptr;
  size_t chunk_size;
  uint64_t offset;
  bool use_direct;
  int slot_id;
  rdma_cdc_t cdc_template;
} scp_write_task_t;

typedef struct {
  scp_rdma_context_t *ctx;
  pthread_t threads[SCP_WRITER_THREADS];
  int thread_count;

  pthread_mutex_t mutex;
  pthread_cond_t work_cond;
  pthread_cond_t drain_cond;
  pthread_mutex_t send_mutex;

  scp_write_task_t queue[SCP_WRITER_QUEUE_CAP];
  int head;
  int tail;
  int count;
  int in_flight;
  bool stop;
  volatile bool io_error;
} scp_writer_pool_t;

static void *writer_worker(void *arg) {
  scp_writer_pool_t *pool = (scp_writer_pool_t *)arg;

  while (1) {
    scp_write_task_t task;
    pthread_mutex_lock(&pool->mutex);
    while (pool->count == 0 && !pool->stop) {
      pthread_cond_wait(&pool->work_cond, &pool->mutex);
    }
    if (pool->count == 0 && pool->stop) {
      pthread_mutex_unlock(&pool->mutex);
      break;
    }
    task = pool->queue[pool->head];
    pool->head = (pool->head + 1) % SCP_WRITER_QUEUE_CAP;
    pool->count--;
    pthread_mutex_unlock(&pool->mutex);

    size_t write_len = task.chunk_size;
    if (task.use_direct && (write_len & 4095) != 0) {
      /* 最后一个非 4KB 对齐尾块：补零对齐至 4KB 走 O_DIRECT，关闭前 ftruncate 裁回精确大小 */
      size_t aligned_len = (write_len + 4095) & ~(size_t)4095;
      memset((char *)task.data_ptr + write_len, 0, aligned_len - write_len);
      write_len = aligned_len;
    }

    bool ok = true;
    if (pwrite_full(task.fd, task.data_ptr, write_len, (off_t)task.offset) !=
        (ssize_t)write_len) {
      perror("pwrite");
      ok = false;
    }

    if (ok) {
      pthread_mutex_lock(&pool->send_mutex);
      pool->ctx->total_bytes += task.chunk_size;
      rdma_cdc_t *cdc_signal = pool->ctx->res.cdc_send_buf;
      memcpy(cdc_signal, &task.cdc_template, sizeof(*cdc_signal));
      cdc_signal->slot_id = (uint8_t)task.slot_id;
      cdc_signal->signal_type = 1; /* ACK */
      cdc_signal->credits = (uint16_t)pool->ctx->local_credits;
      cdc_signal->server_is_confirmed = 1;
#ifdef SCP_DEBUG
      fprintf(stderr, "[RECEIVER DEBUG] async send ACK slot=%d\n",
              task.slot_id);
#endif
      if (post_send_cdc(pool->ctx->res.cdc_send_buf, pool->ctx->res.qp,
                        pool->ctx->res.cdc_mr)) {
        fprintf(stderr, "Failed to send ACK for slot %d\n", task.slot_id);
        ok = false;
      }
      pthread_mutex_unlock(&pool->send_mutex);
    }

    pthread_mutex_lock(&pool->mutex);
    if (!ok) {
      pool->io_error = true;
    }
    pool->in_flight--;
    if (pool->in_flight == 0) {
      pthread_cond_signal(&pool->drain_cond);
    }
    pthread_mutex_unlock(&pool->mutex);
  }
  return NULL;
}

static int writer_pool_init(scp_writer_pool_t *pool, scp_rdma_context_t *ctx) {
  memset(pool, 0, sizeof(*pool));
  pool->ctx = ctx;
  pthread_mutex_init(&pool->mutex, NULL);
  pthread_cond_init(&pool->work_cond, NULL);
  pthread_cond_init(&pool->drain_cond, NULL);
  pthread_mutex_init(&pool->send_mutex, NULL);

  for (int i = 0; i < SCP_WRITER_THREADS; i++) {
    if (pthread_create(&pool->threads[i], NULL, writer_worker, pool) != 0) {
      perror("pthread_create");
      pthread_mutex_lock(&pool->mutex);
      pool->stop = true;
      pthread_cond_broadcast(&pool->work_cond);
      pthread_mutex_unlock(&pool->mutex);
      for (int j = 0; j < i; j++) {
        pthread_join(pool->threads[j], NULL);
      }
      pthread_mutex_destroy(&pool->send_mutex);
      pthread_cond_destroy(&pool->drain_cond);
      pthread_cond_destroy(&pool->work_cond);
      pthread_mutex_destroy(&pool->mutex);
      return -1;
    }
    pool->thread_count++;
  }
  return 0;
}

static int writer_pool_submit(scp_writer_pool_t *pool,
                              const scp_write_task_t *task) {
  pthread_mutex_lock(&pool->mutex);
  if (pool->io_error || pool->count >= SCP_WRITER_QUEUE_CAP) {
    pthread_mutex_unlock(&pool->mutex);
    return -1;
  }
  pool->queue[pool->tail] = *task;
  pool->tail = (pool->tail + 1) % SCP_WRITER_QUEUE_CAP;
  pool->count++;
  pool->in_flight++;
  pthread_cond_signal(&pool->work_cond);
  pthread_mutex_unlock(&pool->mutex);
  return 0;
}

static int writer_pool_drain(scp_writer_pool_t *pool) {
  pthread_mutex_lock(&pool->mutex);
  while (pool->in_flight > 0) {
    pthread_cond_wait(&pool->drain_cond, &pool->mutex);
  }
  bool err = pool->io_error;
  pthread_mutex_unlock(&pool->mutex);
  return err ? -1 : 0;
}

static void writer_pool_destroy(scp_writer_pool_t *pool) {
  pthread_mutex_lock(&pool->mutex);
  pool->stop = true;
  pthread_cond_broadcast(&pool->work_cond);
  pthread_mutex_unlock(&pool->mutex);

  for (int i = 0; i < pool->thread_count; i++) {
    pthread_join(pool->threads[i], NULL);
  }
  pool->thread_count = 0;
  pthread_mutex_destroy(&pool->send_mutex);
  pthread_cond_destroy(&pool->drain_cond);
  pthread_cond_destroy(&pool->work_cond);
  pthread_mutex_destroy(&pool->mutex);
}

/* 等待接收端 CDC RECV 完成，同时在后台写盘出错时立即唤醒退出 */
static int receiver_wait_cdc(struct ibv_cq *cq, scp_writer_pool_t *pool) {
  struct ibv_wc wc;
  while (1) {
    if (pool->io_error) {
      fprintf(stderr, "receiver_wait_cdc: aborting due to async write error\n");
      return -1;
    }
    int poll_result = ibv_poll_cq(cq, 1, &wc);
    if (poll_result < 0) {
      fprintf(stderr, "poll CQ failed in receiver_wait_cdc\n");
      return -1;
    }
    if (poll_result == 0) {
      continue;
    }
    if (wc.status != IBV_WC_SUCCESS) {
      fprintf(stderr, "bad cdc status: 0x%x, opcode: %d\n", wc.status,
              wc.opcode);
      return -1;
    }
    if (wc.opcode == IBV_WC_RECV) {
#ifdef SCP_DEBUG
      fprintf(stderr, "receiver_wait_cdc: RECV wr_id=%lu\n", wc.wr_id);
#endif
      return 0;
    }
  }
}

/* 关闭当前文件：若使用 O_DIRECT，先 ftruncate 裁剪尾部 4KB 对齐填充字节 */
static int close_current_file(int *fd_ptr, uint64_t file_size,
                              bool use_direct) {
  if (*fd_ptr < 0) {
    return 0;
  }
  int rc = 0;
  if (use_direct) {
    if (ftruncate(*fd_ptr, (off_t)file_size) != 0) {
      perror("ftruncate");
      rc = -1;
    }
  }
  if (close(*fd_ptr) != 0) {
    perror("close");
    rc = -1;
  }
  *fd_ptr = -1;
  return rc;
}

/* 内部辅助：递归创建目录 */
/* 修复：移除末尾斜杠处理，防止死循环 */
static int scp_mkdir_recursive(const char *path) {
  char tmp[SCP_MAX_PATH_LEN];
  char *p = NULL;
  size_t len;

  snprintf(tmp, sizeof(tmp), "%s", path);
  len = strlen(tmp);
  if (len > 0 && tmp[len - 1] == '/')
    tmp[len - 1] = 0;

  /* 优化：先尝试直接创建，成功则无需遍历 */
  if (mkdir(tmp, 0755) == 0 || errno == EEXIST) {
    return 0;
  }

  for (p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = 0;
      /* 只有不存在时才根据 errno 判断是否真的失败 */
      if (mkdir(tmp, 0755) && errno != EEXIST) {
        return -1;
      }
      *p = '/';
    }
  }
  if (mkdir(tmp, 0755) && errno != EEXIST) {
    return -1;
  }
  return 0;
}

static int scp_prepare_receive_resources(scp_rdma_context_t *ctx,
                                         rdma_trans_wr_t *wr) {
  /* Server 端需要循环处理请求 */
  if (!ctx->res.is_alive) {
    if (qp_create(&ctx->res, QP_MAX_SEND_WR, QP_MAX_RECV_WR, QP_MAX_SEND_SGE,
                  QP_MAX_RECV_SGE)) {
      return -1;
    }
  }

  /* 关键修正：在调用 sock_established 之前，必须确保 wr_len 为 0 */
  /* 这样 server 端才会真正从 TCP 接收 client 发送的握手长度 */
  wr->wr_len = 0;

  /* sock_established 会等待 client 发送长度并准备本地缓存 */
  if (sock_established(&ctx->res, wr, &ctx->rdma_config)) {
    return -1;
  }

  /* rdma_trans_init 负责注册 MR 和连接 QP */
  if (rdma_trans_init(&ctx->res, wr, &ctx->rdma_config)) {
    return -1;
  }

  return 0;
}

int scp_receiver_run(scp_rdma_context_t *ctx, scp_result_t *result) {
  (void)result; /* 标记为未使用 */
  int current_fd = -1;
  uint64_t current_file_size = 0;
  bool current_use_direct = false;
  int meta_type = SCP_FILE_REGULAR; /* 记录当前文件类型 */
  int run_rc = 0;
  char current_path[SCP_MAX_PATH_LEN] = {0};
  char base_dir[SCP_MAX_PATH_LEN] = {0};

  if (ctx->config.output_dir) {
    strncpy(base_dir, ctx->config.output_dir, sizeof(base_dir) - 1);
    scp_mkdir_recursive(base_dir);
  } else {
    if (!getcwd(base_dir, sizeof(base_dir))) {
      perror("getcwd");
      return -1;
    }
  }

  scp_writer_pool_t writer_pool;
  if (writer_pool_init(&writer_pool, ctx) != 0) {
    fprintf(stderr, "Failed to initialize async writer pool\n");
    return -1;
  }

  printf("Waiting for RDMA connection on port %u...\n", ctx->config.port);

  while (1) {
    rdma_trans_wr_t msg = {0};

    /* 1. 准备接收资源 */
    if (!ctx->session_established) {
      /* 重要：在第一次握手前指定会话缓冲区，诱导 mr_create 使用它而不是 malloc
       */
      msg.sge_count = 1;
      msg.sges = ctx->session_sge;

      if (scp_prepare_receive_resources(ctx, &msg)) {
        fprintf(stderr, "Failed to prepare receive resources\n");
        run_rc = -1;
        break;
      }
      /* 捕获注册后的 MR 以便后续复用 */
      ctx->session_mr = ctx->session_sge->mr;
      ctx->session_established = true;

      /* 初始化：预先填充 CDC 接收窗口 */
      int extra = ctx->res.cdc_recv_slots > 0 ? ctx->res.cdc_recv_slots - 1 : 0;
      for (int i = 0; i < extra; ++i) {
        rdma_cdc_t *buf = rdma_cdc_acquire_post_buf(&ctx->res);
        if (!buf || post_receive_cdc(buf, ctx->res.qp, ctx->res.cdc_mr)) {
          fprintf(stderr, "Failed to extend CDC receive window\n");
          extra = -1;
          break;
        }
      }
      if (extra == -1) {
        run_rc = -1;
        break;
      }
      ctx->local_credits = ctx->res.cdc_recv_slots;
    }

    /* 2. 等待同步信号，表示数据已写入完成 (Data Ready) */
    if (receiver_wait_cdc(ctx->res.cq, &writer_pool)) {
      fprintf(stderr, "CDC sync failed\n");
      run_rc = -1;
      break;
    }
    pthread_mutex_lock(&writer_pool.send_mutex);
    if (ctx->local_credits > 0) {
      ctx->local_credits--;
    }
    pthread_mutex_unlock(&writer_pool.send_mutex);

    /* 3. 解析 slot_id 以确定数据位置 */
    rdma_cdc_t *cdc_recv = rdma_cdc_consume_buf(&ctx->res);
    if (!cdc_recv) {
      fprintf(stderr, "CDC consume failed\n");
      run_rc = -1;
      break;
    }
    int slot_id = cdc_recv->slot_id;
    if (slot_id < 0 || slot_id >= DUAL_BUFFER_SLOTS) {
      fprintf(stderr, "Invalid slot_id=%d received\n", slot_id);
      run_rc = -1;
      break;
    }
    char *slot_base =
        (char *)ctx->session_buf + ((size_t)slot_id * SCP_COMBINED_CHUNK_SIZE);

#ifdef SCP_DEBUG
    fprintf(stderr,
            "[RECEIVER DEBUG] slot_id=%d, slot_base=%p, session_buf=%p, "
            "offset=%llu\n",
            slot_id, (void *)slot_base, (void *)ctx->session_buf,
            (unsigned long long)((size_t)slot_id * SCP_COMBINED_CHUNK_SIZE));
#endif

    /* 4. 解析协议头 (数据在对应 slot 的缓冲区中) */
    scp_packet_header_t *header = (scp_packet_header_t *)slot_base;

#ifdef SCP_DEBUG
    fprintf(stderr, "[RECEIVER DEBUG] header: magic=0x%x, cmd=%d, len=%u\n",
            header->magic, header->cmd_type, header->payload_len);
#endif

    if (scp_validate_header(header) != 0) {
      fprintf(stderr, "Header validation failed (slot %d)\n", slot_id);
      run_rc = -1;
      break;
    }

    /* 5. 快速路径：普通文件数据块 -> 异步派发给写盘线程池，主线程立即继续收下一个 slot */
    if (header->cmd_type == SCP_CMD_FILE_DATA &&
        meta_type != SCP_FILE_SYMLINK) {
      if (current_fd < 0) {
        fprintf(stderr, "Error: received FILE_DATA without open file\n");
        run_rc = -1;
        break;
      }

      scp_data_chunk_t *chunk_info = (scp_data_chunk_t *)slot_base;
      if (chunk_info->chunk_size > SCP_CHUNK_SIZE) {
        fprintf(stderr, "Invalid chunk_size=%u (max=%u)\n",
                chunk_info->chunk_size, (unsigned)SCP_CHUNK_SIZE);
        run_rc = -1;
        break;
      }

      scp_write_task_t task;
      task.fd = current_fd;
      task.data_ptr = slot_base + SCP_DATA_OFFSET;
      task.chunk_size = chunk_info->chunk_size;
      task.offset = chunk_info->offset;
      task.use_direct = current_use_direct;
      task.slot_id = slot_id;
      memcpy(&task.cdc_template, cdc_recv, sizeof(task.cdc_template));

      /* 在派发写任务（后续由 worker 发 ACK）之前，先补充 RQ 接收槽位 */
      rdma_cdc_t *next_buf = rdma_cdc_acquire_post_buf(&ctx->res);
      if (!next_buf ||
          post_receive_cdc(next_buf, ctx->res.qp, ctx->res.cdc_mr)) {
        fprintf(stderr, "Failed to post next Data Ready receive\n");
        run_rc = -1;
        break;
      }
      pthread_mutex_lock(&writer_pool.send_mutex);
      ctx->local_credits++;
      pthread_mutex_unlock(&writer_pool.send_mutex);

      if (writer_pool_submit(&writer_pool, &task) != 0) {
        fprintf(stderr, "Failed to submit async write task (slot %d)\n",
                slot_id);
        run_rc = -1;
        break;
      }
      continue;
    }

    /* 控制消息与符号链接路径：先等所有在途异步写盘全部落盘完成 */
    if (writer_pool_drain(&writer_pool) != 0) {
      fprintf(stderr, "Async write error detected while draining\n");
      run_rc = -1;
      break;
    }

    bool is_end_packet = (header->cmd_type == SCP_CMD_TRANSFER_END);

    if (header->cmd_type == SCP_CMD_FILE_META) {
      scp_file_meta_t *meta = (scp_file_meta_t *)slot_base;
      meta_type = meta->file_type;

      /* 先关闭上一个文件并裁剪 O_DIRECT 尾部填充 */
      if (close_current_file(&current_fd, current_file_size,
                             current_use_direct) != 0) {
        run_rc = -1;
        break;
      }
      current_file_size = 0;
      current_use_direct = false;

      /* 关键修正：处理文件名开头的斜杠，防止生成的路径出现 // */
      const char *fname = meta->file_name;
      while (*fname == '/')
        fname++;

      size_t blen = strlen(base_dir);
      while (blen > 0 && base_dir[blen - 1] == '/')
        blen--;

      snprintf(current_path, sizeof(current_path), "%.*s/%s", (int)blen,
               base_dir, fname);

      struct stat target_st;
      if (stat(current_path, &target_st) == 0 && S_ISDIR(target_st.st_mode)) {
        fprintf(stderr, "Error: Target %s is a directory, cannot overwrite.\n",
                current_path);
        run_rc = -1;
        break;
      } else {
        char *last_slash = strrchr(current_path, '/');
        if (last_slash) {
          *last_slash = '\0';
          scp_mkdir_recursive(current_path);
          *last_slash = '/';
        }

        if (meta_type != SCP_FILE_SYMLINK) {
          current_file_size = meta->file_size;
          if (current_file_size >= SCP_DIRECT_IO_THRESHOLD) {
            current_fd =
                open(current_path, O_WRONLY | O_CREAT | O_TRUNC | O_DIRECT,
                     meta->file_mode);
            if (current_fd >= 0) {
              current_use_direct = true;
            }
          }
          if (current_fd < 0) {
            /* 小文件 (<64KB) 或文件系统不支持 O_DIRECT（如 tmpfs）时走普通写 */
            current_fd = open(current_path, O_WRONLY | O_CREAT | O_TRUNC,
                              meta->file_mode);
          }
          if (current_fd < 0) {
            perror("open failed");
            run_rc = -1;
            break;
          }
          if (current_file_size >= SCP_DIRECT_IO_THRESHOLD) {
            /* 预分配文件空间并设置 i_size，避免多线程并发写盘争用 inode 锁 */
            uint64_t alloc_size =
                current_use_direct
                    ? ((current_file_size + 4095) & ~(uint64_t)4095)
                    : current_file_size;
            (void)fallocate(current_fd, 0, 0, (off_t)alloc_size);
          }
        }

        if (ctx->config.verbose) {
          if (meta_type == SCP_FILE_SYMLINK) {
            printf("Receiving symlink: %s -> %s\n", fname, current_path);
          } else {
            printf("Receiving file: %s -> %s (%llu bytes, %s)\n", fname,
                   current_path, (unsigned long long)meta->file_size,
                   current_use_direct ? "O_DIRECT" : "buffered");
          }
        }
        if (meta_type != SCP_FILE_SYMLINK) {
          ctx->total_files++;
        }
      }
    } else if (header->cmd_type == SCP_CMD_FILE_DATA) {
      /* 符号链接数据 (目标路径，统一位于 SCP_DATA_OFFSET 偏移处) */
      scp_data_chunk_t *chunk_info = (scp_data_chunk_t *)slot_base;
      void *data_ptr = slot_base + SCP_DATA_OFFSET;

      char link_target[SCP_MAX_PATH_LEN];
      uint32_t len = chunk_info->chunk_size;
      if (len >= sizeof(link_target))
        len = sizeof(link_target) - 1;

      memcpy(link_target, data_ptr, len);
      link_target[len] = '\0';

      unlink(current_path);

      if (symlink(link_target, current_path)) {
        perror("symlink failed");
      } else {
        if (ctx->config.verbose) {
          printf("Created symlink: %s -> %s\n", current_path, link_target);
        }
        ctx->total_symlinks++;
      }
    } else if (header->cmd_type == SCP_CMD_DIR_ENTER) {
      scp_dir_info_t *dir_info = (scp_dir_info_t *)slot_base;

      const char *dname = dir_info->dir_name;
      while (*dname == '/')
        dname++;

      size_t blen = strlen(base_dir);
      while (blen > 0 && base_dir[blen - 1] == '/')
        blen--;

      snprintf(current_path, sizeof(current_path), "%.*s/%s", (int)blen,
               base_dir, dname);

      scp_mkdir_recursive(current_path);
      ctx->total_dirs++;
      if (ctx->config.verbose)
        printf("Created directory: %s\n", current_path);
    } else if (header->cmd_type == SCP_CMD_DIR_LEAVE) {
      if (ctx->config.verbose)
        printf("Leaving directory.\n");
      if (close_current_file(&current_fd, current_file_size,
                             current_use_direct) != 0) {
        run_rc = -1;
        break;
      }
      current_file_size = 0;
      current_use_direct = false;
    } else if (header->cmd_type == SCP_CMD_TRANSFER_END) {
      if (close_current_file(&current_fd, current_file_size,
                             current_use_direct) != 0) {
        run_rc = -1;
        break;
      }
      current_file_size = 0;
      current_use_direct = false;
      printf("Transfer completed successfully.\n");
    }

    /* 控制消息处理完成后补充下一轮 RQ 接收槽位并回发 ACK */
    if (!is_end_packet) {
      rdma_cdc_t *next_buf = rdma_cdc_acquire_post_buf(&ctx->res);
      if (!next_buf) {
        fprintf(stderr, "Failed to allocate CDC receive buffer\n");
        run_rc = -1;
        break;
      }
      if (post_receive_cdc(next_buf, ctx->res.qp, ctx->res.cdc_mr)) {
        fprintf(stderr, "Failed to post next Data Ready receive\n");
        run_rc = -1;
        break;
      }
      pthread_mutex_lock(&writer_pool.send_mutex);
      ctx->local_credits++;
      pthread_mutex_unlock(&writer_pool.send_mutex);
    }

    pthread_mutex_lock(&writer_pool.send_mutex);
    rdma_cdc_t *cdc_signal = ctx->res.cdc_send_buf;
    memcpy(cdc_signal, cdc_recv, sizeof(*cdc_signal));
    cdc_signal->slot_id = (uint8_t)slot_id;
    cdc_signal->signal_type = 1; /* ACK */
    cdc_signal->credits = (uint16_t)ctx->local_credits;
    cdc_signal->server_is_confirmed = 1;
#ifdef SCP_DEBUG
    fprintf(stderr, "[RECEIVER DEBUG] send ACK slot=%d\n", slot_id);
#endif
    int ack_rc =
        post_send_cdc(ctx->res.cdc_send_buf, ctx->res.qp, ctx->res.cdc_mr);
    pthread_mutex_unlock(&writer_pool.send_mutex);

    if (ack_rc) {
      fprintf(stderr, "Failed to send ACK\n");
      run_rc = -1;
      break;
    }

    if (is_end_packet) {
      break;
    }
  }

  /* 退出前确保所有后台写盘线程完成并清理资源 */
  if (writer_pool_drain(&writer_pool) != 0) {
    run_rc = -1;
  }
  if (close_current_file(&current_fd, current_file_size, current_use_direct) !=
      0) {
    run_rc = -1;
  }
  writer_pool_destroy(&writer_pool);

  return run_rc;
}

void scp_rdma_destroy(scp_rdma_context_t *ctx) {
#ifdef SCP_DEBUG
  fprintf(stderr, "[DESTROY DEBUG] Starting cleanup...\n");
#endif

  /* 清理多缓冲资源 - 注意：slot_buf 是 session_buf 的偏移，不能单独 free */
  for (int i = 0; i < DUAL_BUFFER_SLOTS; i++) {
    /* 只有当 slot_mr 独立注册时才注销 */
    if (ctx->slot_mr[i] && ctx->slot_mr[i] != ctx->session_mr) {
#ifdef SCP_DEBUG
      fprintf(stderr, "[DESTROY DEBUG] Deregistering slot_mr[%d]...\n", i);
#endif
      ibv_dereg_mr(ctx->slot_mr[i]);
    }
    ctx->slot_mr[i] = NULL;

    /* 检查 slot_buf 是否是 session_buf 的偏移 */
    if (ctx->slot_buf[i] && ctx->session_buf) {
      char *session_start = (char *)ctx->session_buf;
      char *session_end = session_start + SCP_DUAL_BUFFER_TOTAL_SIZE;
      char *slot_ptr = (char *)ctx->slot_buf[i];

      if (slot_ptr < session_start || slot_ptr >= session_end) {
#ifdef SCP_DEBUG
        fprintf(stderr, "[DESTROY DEBUG] Freeing independent slot_buf[%d]...\n",
                i);
#endif
        free(ctx->slot_buf[i]);
      }
#ifdef SCP_DEBUG
      else {
        fprintf(
            stderr,
            "[DESTROY DEBUG] slot_buf[%d] is session_buf offset, skip free\n",
            i);
      }
#endif
    }
    ctx->slot_buf[i] = NULL;
  }

  if (ctx->session_mr) {
#ifdef SCP_DEBUG
    fprintf(stderr, "[DESTROY DEBUG] Deregistering session_mr...\n");
#endif
    ibv_dereg_mr(ctx->session_mr);
    ctx->session_mr = NULL;
  }
  if (ctx->session_buf) {
#ifdef SCP_DEBUG
    fprintf(stderr, "[DESTROY DEBUG] Freeing session_buf...\n");
#endif
    free(ctx->session_buf);
    ctx->session_buf = NULL;
  }
  if (ctx->session_sge) {
#ifdef SCP_DEBUG
    fprintf(stderr, "[DESTROY DEBUG] Freeing session_sge...\n");
#endif
    free(ctx->session_sge);
    ctx->session_sge = NULL;
  }

  if (ctx->res.cdc_mr) {
#ifdef SCP_DEBUG
    fprintf(stderr, "[DESTROY DEBUG] Deregistering cdc_mr...\n");
#endif
    ibv_dereg_mr(ctx->res.cdc_mr);
    ctx->res.cdc_mr = NULL;
  }

#ifdef SCP_DEBUG
  fprintf(stderr, "[DESTROY DEBUG] Destroying QP...\n");
#endif
  qp_destroy(&ctx->res);

#ifdef SCP_DEBUG
  fprintf(stderr, "[DESTROY DEBUG] Destroying CQ...\n");
#endif
  cq_destroy(&ctx->res);

#ifdef SCP_DEBUG
  fprintf(stderr, "[DESTROY DEBUG] Destroying PD...\n");
#endif
  pd_destroy(&ctx->res);

  if (ctx->res.ib_ctx) {
#ifdef SCP_DEBUG
    fprintf(stderr, "[DESTROY DEBUG] Closing IB device...\n");
#endif
    ibv_close_device(ctx->res.ib_ctx);
    ctx->res.ib_ctx = NULL;
  }
  if (ctx->res.sock >= 0) {
#ifdef SCP_DEBUG
    fprintf(stderr, "[DESTROY DEBUG] Closing socket...\n");
#endif
    close(ctx->res.sock);
    ctx->res.sock = -1;
  }
#ifdef SCP_DEBUG
  fprintf(stderr, "[DESTROY DEBUG] Cleanup complete.\n");
#endif
}
