/*
 * scp_rdma_main.c - SCP over RDMA 主程序入口
 */

#include "scp_rdma.h"
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double timespec_diff_sec(const struct timespec *start,
                                const struct timespec *end) {
  return (double)(end->tv_sec - start->tv_sec) +
         (double)(end->tv_nsec - start->tv_nsec) / 1e9;
}

void scp_rdma_default_config(scp_rdma_config_t *cfg) {
  memset(cfg, 0, sizeof(scp_rdma_config_t));
  cfg->dev_name = SCP_DEFAULT_DEV_NAME;
  cfg->port = SCP_DEFAULT_PORT;
  cfg->ib_port = SCP_DEFAULT_IB_PORT;
  cfg->gid_idx = SCP_DEFAULT_GID_IDX;
  cfg->recursive = false;
  cfg->verbose = false;
  cfg->is_server = false;
  cfg->no_link = false; /* 默认：lstat (保留软连接) */
  cfg->progress_cb = scp_default_progress;
}

char *scp_format_size(uint64_t bytes, char *buf, size_t buflen) {
  if (bytes >= (1024ULL * 1024ULL * 1024ULL)) {
    snprintf(buf, buflen, "%.2f GB",
             (double)bytes / (1024.0 * 1024.0 * 1024.0));
  } else if (bytes >= (1024ULL * 1024ULL)) {
    snprintf(buf, buflen, "%.2f MB", (double)bytes / (1024.0 * 1024.0));
  } else if (bytes >= 1024ULL) {
    snprintf(buf, buflen, "%.1f KB", (double)bytes / 1024.0);
  } else {
    snprintf(buf, buflen, "%llu B", (unsigned long long)bytes);
  }
  return buf;
}

void scp_default_progress(const char *filename, uint64_t transferred,
                          uint64_t total) {
  static struct timespec last_print = {0, 0};
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);

  /* 单行刷新节流（200ms）：仅大文件到达 100% 时立即刷新，避免目录传输满屏刷行 */
  bool is_large_done = (total >= SCP_CHUNK_SIZE && transferred >= total);
  if (!is_large_done && last_print.tv_sec != 0 &&
      timespec_diff_sec(&last_print, &now) < 0.2) {
    return;
  }
  last_print = now;

  float percent = (total > 0) ? (float)transferred * 100.0f / (float)total : 100.0f;
  if (percent > 100.0f)
    percent = 100.0f;
  int filled = (int)(percent / 5.0f); /* 20 格紧凑进度条，单行不折行 */
  if (filled < 0)
    filled = 0;
  if (filled > 20)
    filled = 20;

  const char *base = strrchr(filename, '/');
  base = base ? (base + 1) : filename;

  char done_buf[32];
  char total_buf[32];
  scp_format_size(transferred, done_buf, sizeof(done_buf));
  scp_format_size(total, total_buf, sizeof(total_buf));

  printf("\r\033[2K[%-20.*s] %5.1f%% (%s/%s) %.28s", filled,
         "====================", percent, done_buf, total_buf, base);
  fflush(stdout);
}

static void print_usage(const char *progname) {
  printf("Usage: %s [OPTIONS] SOURCE DEST\n", progname);
  printf("       %s -s [OPTIONS]\n\n", progname);
  printf("General Options:\n");
  printf("  -d <dev>    RDMA device name (e.g., mlx5_0)\n");
  printf("  -p <port>   TCP port for connection (default: %d)\n",
         SCP_DEFAULT_PORT);
  printf("  -i <port>   IB port (default: %d)\n", SCP_DEFAULT_IB_PORT);
  printf("  -g <idx>    GID index (default: %d)\n", SCP_DEFAULT_GID_IDX);
  printf("  -v          Verbose output\n");
  printf("  -h          Show this help\n\n");
  printf("Client Mode Options:\n");
  printf("  -r          Recursive directory transfer\n");
  printf("  -n          Follow symlinks (transfer target file instead of "
         "link)\n\n");
  printf("Server Mode Options:\n");
  printf("  -s          Run in server mode\n");
  printf("  -o <dir>    Output directory for received files\n\n");
}

int main(int argc, char *argv[]) {
  struct timespec app_start;
  clock_gettime(CLOCK_MONOTONIC, &app_start);

  scp_rdma_config_t cfg;
  scp_rdma_default_config(&cfg);

  int opt;
  while ((opt = getopt(argc, argv, "d:p:i:g:vhsro:nl")) != -1) {
    switch (opt) {
    case 'd':
      cfg.dev_name = optarg;
      break;
    case 'p':
      cfg.port = atoi(optarg);
      break;
    case 'i':
      cfg.ib_port = atoi(optarg);
      break;
    case 'g':
      cfg.gid_idx = atoi(optarg);
      break;
    case 'v':
      cfg.verbose = true;
      break;
    case 's':
      cfg.is_server = true;
      break;
    case 'r':
      cfg.recursive = true;
      break;
    case 'o':
      cfg.output_dir = optarg;
      break;
    case 'n':
    case 'l':
      cfg.no_link = true;
      break;
    case 'h':
      print_usage(argv[0]);
      return 0;
    default:
      print_usage(argv[0]);
      return 1;
    }
  }

  scp_rdma_context_t ctx;

  if (cfg.is_server) {
    if (scp_rdma_init(&ctx, &cfg))
      return 1;
    int rx_rc = scp_receiver_run(&ctx, NULL);
    if (rx_rc == 0) {
      char total_sz[32];
      scp_format_size(ctx.total_bytes, total_sz, sizeof(total_sz));
      printf("Total Files: %u, Total Dirs: %u, Total Symlinks: %u, Total Data: "
             "%llu bytes (%s)\n",
             ctx.total_files, ctx.total_dirs, ctx.total_symlinks,
             (unsigned long long)ctx.total_bytes, total_sz);
    }
    scp_rdma_destroy(&ctx);
    {
      struct timespec app_end;
      clock_gettime(CLOCK_MONOTONIC, &app_end);
      printf("Total wall time (from start): %.2f seconds.\n",
             timespec_diff_sec(&app_start, &app_end));
    }
  } else {
    if (optind + 1 >= argc) {
      fprintf(stderr,
              "Error: SOURCE and DEST must be specified in client mode\n");
      print_usage(argv[0]);
      return 1;
    }

    char *local_path = argv[optind];
    char *dest_str = argv[optind + 1];

    /* 解析 DEST 格式: [ip]:[remote_path] */
    char *colon = strchr(dest_str, ':');
    if (!colon) {
      fprintf(stderr, "Error: DEST should be in format ip:path\n");
      return 1;
    }
    *colon = '\0';
    cfg.server_addr = dest_str;
    char *remote_path = colon + 1;

    /* 如果 remote_path 是目录或以 / 结尾，追加本地文件名 */
    char final_remote_path[SCP_MAX_PATH_LEN];
    size_t rlen = strlen(remote_path);
    if (rlen == 0 || remote_path[rlen - 1] == '/' ||
        strcmp(remote_path, ".") == 0) {
      const char *base_name = strrchr(local_path, '/');
      if (base_name)
        base_name++;
      else
        base_name = local_path;

      while (rlen > 0 && remote_path[rlen - 1] == '/')
        rlen--;
      snprintf(final_remote_path, sizeof(final_remote_path), "%.*s/%s",
               (int)rlen, remote_path, base_name);
    } else {
      strncpy(final_remote_path, remote_path, sizeof(final_remote_path) - 1);
    }

    if (scp_rdma_init(&ctx, &cfg))
      return 1;

    printf("Starting transfer from %s to %s:%s\n", local_path, cfg.server_addr,
           final_remote_path);
    struct timespec start_ts;
    struct timespec end_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);

    if (scp_sender_run(&ctx, local_path, final_remote_path, NULL) == 0) {
      clock_gettime(CLOCK_MONOTONIC, &end_ts);
      double elapsed = (double)(end_ts.tv_sec - start_ts.tv_sec) +
                       (double)(end_ts.tv_nsec - start_ts.tv_nsec) / 1e9;
      double speed_gb =
          (elapsed > 0.0) ? ((double)ctx.total_bytes / 1e9 / elapsed) : 0.0;
      char total_sz[32];
      scp_format_size(ctx.total_bytes, total_sz, sizeof(total_sz));
      printf("\nTransmission finished in %.2f seconds (%.2f GB/s).\n", elapsed,
             speed_gb);
      printf("Total Files: %u, Total Dirs: %u, Total Symlinks: %u, Total Data: "
             "%llu bytes (%s)\n",
             ctx.total_files, ctx.total_dirs, ctx.total_symlinks,
             (unsigned long long)ctx.total_bytes, total_sz);
    } else {
      fprintf(stderr, "\nTransmission failed!\n");
    }

    scp_rdma_destroy(&ctx);
    {
      struct timespec app_end;
      clock_gettime(CLOCK_MONOTONIC, &app_end);
      printf("Total wall time (from start): %.2f seconds.\n",
             timespec_diff_sec(&app_start, &app_end));
    }
  }

  return 0;
}

