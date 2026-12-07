/*
 * scp_rdma_main.cpp - SCP over RDMA 主程序入口 (C++17 / Multi-QP)
 */

#include "scp_rdma.hpp"

#include <getopt.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace scp {

std::string format_size(uint64_t bytes) {
  char buf[64];
  if (bytes >= (1024ULL * 1024ULL * 1024ULL)) {
    std::snprintf(buf, sizeof(buf), "%.2f GB",
                  static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
  } else if (bytes >= (1024ULL * 1024ULL)) {
    std::snprintf(buf, sizeof(buf), "%.2f MB",
                  static_cast<double>(bytes) / (1024.0 * 1024.0));
  } else if (bytes >= 1024ULL) {
    std::snprintf(buf, sizeof(buf), "%.1f KB",
                  static_cast<double>(bytes) / 1024.0);
  } else {
    std::snprintf(buf, sizeof(buf), "%llu B",
                  static_cast<unsigned long long>(bytes));
  }
  return std::string(buf);
}

void default_progress(const std::string &filename, uint64_t transferred,
                      uint64_t total) {
  using clock = std::chrono::steady_clock;
  static clock::time_point last_print{};
  static bool has_printed = false;

  auto now = clock::now();
  bool is_large_done = (total >= kChunkSize && transferred >= total);
  double since_last =
      has_printed ? std::chrono::duration<double>(now - last_print).count()
                  : 1.0;

  if (!is_large_done && has_printed && since_last < 0.2) {
    return;
  }
  last_print = now;
  has_printed = true;

  float percent =
      (total > 0) ? static_cast<float>(transferred) * 100.0f /
                        static_cast<float>(total)
                  : 100.0f;
  if (percent > 100.0f) {
    percent = 100.0f;
  }
  int filled = static_cast<int>(percent / 5.0f);
  if (filled < 0)
    filled = 0;
  if (filled > 20)
    filled = 20;

  auto slash_pos = filename.find_last_of('/');
  std::string base =
      (slash_pos == std::string::npos) ? filename : filename.substr(slash_pos + 1);

  std::string done_str = format_size(transferred);
  std::string total_str = format_size(total);

  std::printf("\r\033[2K[%-20.*s] %5.1f%% (%s/%s) %.28s", filled,
              "====================", percent, done_str.c_str(),
              total_str.c_str(), base.c_str());
  std::fflush(stdout);
}

} // namespace scp

namespace {

void print_usage(const char *progname) {
  std::printf("Usage: %s [OPTIONS] SOURCE DEST\n", progname);
  std::printf("       %s -s [OPTIONS]\n\n", progname);
  std::printf("General Options:\n");
  std::printf("  -d <dev>    RDMA device name (default: %s)\n",
              scp::kDefaultDevName);
  std::printf("  -p <port>   TCP port for connection (default: %u)\n",
              scp::kDefaultPort);
  std::printf("  -i <port>   IB port (default: %d)\n", scp::kDefaultIbPort);
  std::printf("  -g <idx>    GID index (default: %d)\n", scp::kDefaultGidIdx);
  std::printf("  -q <num>    Number of QPs (1-%d, default: %d)\n",
              scp::kMaxQps, scp::kDefaultNumQps);
  std::printf("  -v          Verbose output\n");
  std::printf("  -h          Show this help\n\n");
  std::printf("Client Mode Options:\n");
  std::printf("  -r          Recursive directory transfer\n");
  std::printf("  -n          Follow symlinks (transfer target file instead of "
              "link)\n\n");
  std::printf("Server Mode Options:\n");
  std::printf("  -s          Run in server mode\n");
  std::printf("  -o <dir>    Output directory for received files\n\n");
}

} // namespace

int main(int argc, char *argv[]) {
  using clock = std::chrono::steady_clock;
  auto app_start = clock::now();

  scp::ScpConfig cfg;
  cfg.progress_cb = scp::default_progress;

  int opt;
  while ((opt = getopt(argc, argv, "d:p:i:g:q:vhsro:nl")) != -1) {
    switch (opt) {
    case 'd':
      cfg.dev_name = optarg;
      break;
    case 'p':
      cfg.port = static_cast<uint32_t>(std::atoi(optarg));
      break;
    case 'i':
      cfg.ib_port = std::atoi(optarg);
      break;
    case 'g':
      cfg.gid_idx = std::atoi(optarg);
      break;
    case 'q': {
      char *endptr = nullptr;
      long val = std::strtol(optarg, &endptr, 10);
      if (*optarg == '\0' || (endptr && *endptr != '\0') || val < 1 ||
          val > scp::kMaxQps) {
        std::fprintf(stderr,
                     "Error: invalid -q value '%s' (must be 1-%d)\n", optarg,
                     scp::kMaxQps);
        return 1;
      }
      cfg.num_qps = static_cast<int>(val);
      cfg.num_qps_explicit = true;
      break;
    }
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

  scp::ScpSession session;

  if (cfg.is_server) {
    if (session.init(cfg) != 0) {
      return 1;
    }
    scp::ScpReceiver receiver(session);
    int rx_rc = receiver.run();
    int active_qps = session.res.num_qps > 0 ? session.res.num_qps : cfg.num_qps;
    if (rx_rc == 0) {
      std::string total_sz = scp::format_size(session.stats.total_bytes);
      std::printf(
          "Total Files: %u, Total Dirs: %u, Total Symlinks: %u, Total Data: "
          "%llu bytes (%s), QPs: %d\n",
          session.stats.total_files, session.stats.total_dirs,
          session.stats.total_symlinks,
          static_cast<unsigned long long>(session.stats.total_bytes),
          total_sz.c_str(), active_qps);
    }
    session.destroy();
    auto app_end = clock::now();
    double wall = std::chrono::duration<double>(app_end - app_start).count();
    std::printf("Total wall time (from start): %.2f seconds.\n", wall);
    return (rx_rc == 0) ? 0 : 1;
  }

  if (optind + 1 >= argc) {
    std::fprintf(stderr,
                 "Error: SOURCE and DEST must be specified in client mode\n");
    print_usage(argv[0]);
    return 1;
  }

  std::string local_path = argv[optind];
  std::string dest_str = argv[optind + 1];

  auto colon_pos = dest_str.find(':');
  if (colon_pos == std::string::npos) {
    std::fprintf(stderr, "Error: DEST should be in format ip:path\n");
    return 1;
  }
  cfg.server_addr = dest_str.substr(0, colon_pos);
  std::string remote_path = dest_str.substr(colon_pos + 1);

  std::string final_remote_path;
  if (remote_path.empty() || remote_path.back() == '/' ||
      remote_path == ".") {
    auto slash_pos = local_path.find_last_of('/');
    std::string base_name = (slash_pos == std::string::npos)
                                ? local_path
                                : local_path.substr(slash_pos + 1);
    while (!remote_path.empty() && remote_path.back() == '/') {
      remote_path.pop_back();
    }
    final_remote_path = remote_path + "/" + base_name;
  } else {
    final_remote_path = remote_path;
  }

  if (session.init(cfg) != 0) {
    return 1;
  }

  std::printf("Starting transfer from %s to %s:%s\n", local_path.c_str(),
              cfg.server_addr.c_str(), final_remote_path.c_str());
  auto start_ts = clock::now();

  scp::ScpSender sender(session);
  int tx_rc = sender.run(local_path, final_remote_path);
  int active_qps = session.res.num_qps > 0 ? session.res.num_qps : cfg.num_qps;
  if (tx_rc == 0) {
    auto end_ts = clock::now();
    double elapsed = std::chrono::duration<double>(end_ts - start_ts).count();
    double speed_gb =
        (elapsed > 0.0)
            ? (static_cast<double>(session.stats.total_bytes) / 1e9 / elapsed)
            : 0.0;
    std::string total_sz = scp::format_size(session.stats.total_bytes);
    std::printf("\nTransmission finished in %.2f seconds (%.2f GB/s, QPs: %d).\n",
                elapsed, speed_gb, active_qps);
    std::printf(
        "Total Files: %u, Total Dirs: %u, Total Symlinks: %u, Total Data: "
        "%llu bytes (%s)\n",
        session.stats.total_files, session.stats.total_dirs,
        session.stats.total_symlinks,
        static_cast<unsigned long long>(session.stats.total_bytes),
        total_sz.c_str());
  } else {
    std::fprintf(stderr, "\nTransmission failed!\n");
  }

  session.destroy();
  auto app_end = clock::now();
  double wall = std::chrono::duration<double>(app_end - app_start).count();
  std::printf("Total wall time (from start): %.2f seconds.\n", wall);

  return (tx_rc == 0) ? 0 : 1;
}
