# scp_rdma (C++17) - SCP over RDMA

基于 **C++17** 与 RDMA（RoCE / InfiniBand / iWARP）的高性能跨节点文件与目录传输工具，面向智算集群场景下的大体积容器镜像、模型权重及混合代码目录传输优化。

## 简介

本项目在保持与原 C 版**100% 协议线格式与 CLI 兼容**的基础上，全面重构为现代 **C++17** 实现：
- 使用 **RAII**（`ScpSession`、`RdmaResources`、`UniqueFd`、`AsyncWriterPool`）安全管理内存、文件描述符、QP/CQ/PD/MR 与写盘线程池生命周期；
- 使用标准库 `<thread>` / `<mutex>` / `<condition_variable>` / `<atomic>` / `<chrono>`，消除手动资源泄漏风险；
- 编译期 `static_assert` 校验所有 RDMA 建链与协议头结构体布局，可直接与 C 版互通。

项目目录结构：

- `scp_rdma/`：`scp_rdma` 主程序（`ScpSession`、`ScpSender`、`ScpReceiver`、CLI 入口、Meson 构建与安装脚本）
- `rdma_trans_src/`：底层 RDMA 传输封装（Socket OOB 建链与异步 CQ/epoll 完成通知、`rdma_cdc` 同步控制）

---

## 环境依赖与快速开始

### 1. 环境依赖

Ubuntu / Debian 系列系统需提前安装 C++17 编译器（GCC 7+ / Clang 5+）、构建工具与 RDMA 开发库：

```bash
sudo apt-get update
sudo apt-get install -y g++ meson ninja-build pkg-config libibverbs-dev librdmacm-dev
```

确认编译器与 RDMA 库正常识别：

```bash
g++ --version
pkg-config --modversion libibverbs librdmacm
```

### 2. 编译（不安装到系统）

```bash
cd scp_rdma
meson setup build
ninja -C build

# 查看帮助
./build/scp_rdma -h
```

后续更新源码后重新编译：

```bash
cd scp_rdma
ninja -C build
```

> 若修改了协议头或 `meson.build` 配置，建议清理后重新配置编译：
> ```bash
> cd scp_rdma
> rm -rf build && meson setup build && ninja -C build
> ```
> 如需开启底层 RDMA 建链与逐包调试日志，可在配置时传入 `-Dcpp_args='-DSCP_DEBUG'`：
> ```bash
> meson setup build -Dcpp_args='-DSCP_DEBUG' && ninja -C build
> ```

### 3. 安装与卸载

使用 `scp_rdma/install.sh` 一键编译安装到 `/usr/local/bin/scp_rdma`：

```bash
cd scp_rdma
bash install.sh
```

安装到自定义路径（如 `$HOME/.local`）：

```bash
cd scp_rdma
bash install.sh --prefix="$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
```

卸载：

```bash
cd scp_rdma
bash install.sh uninstall
# 若安装在自定义路径：
# bash install.sh uninstall --prefix="$HOME/.local"
```

---

## 命令行选项

| 选项 | 适用端 | 说明 | 默认值 |
|---|---|---|---|
| `-d <dev>` | 双端 | 指定 RDMA 设备名（可通过 `ibv_devinfo` 查看） | `mlx5_0` |
| `-p <port>` | 双端 | 建链用 TCP 端口号 | `1777` |
| `-i <port>` | 双端 | InfiniBand / RoCE 物理端口号 | `1` |
| `-g <idx>` | 双端 | GID 索引（RoCE 环境可通过 `show_gids` 查看） | `3` |
| `-v` | 双端 | 开启详细输出（逐文件、逐目录打印传输详情） | 关闭 |
| `-h` | 双端 | 显示命令行帮助 | - |
| `-r` | 客户端 | 递归传输整个目录（含子目录） | 关闭 |
| `-n`（兼容 `-l`） | 客户端 | 跟随软链接（传输目标文件本体，而非保留软链接） | 关闭（保留软链接） |
| `-s` | 服务端 | 以服务端（接收端）模式运行 | 关闭 |
| `-o <dir>` | 服务端 | 指定接收文件保存的根目录 | 当前工作目录 |

---

## 使用方法与常见示例

### 1. 单文件传输（如 Docker 镜像、模型权重）

```bash
# 接收端（先启动）
scp_rdma -s -o /data/images-file/

# 发送端（后启动）
scp_rdma ./sglang-v0.5.13.post1.tar.gz 192.168.1.100:
```

### 2. 目录递归传输与软链接处理

```bash
# 接收端
scp_rdma -s -o /tmp

# 发送端：递归传输目录（默认保留软链接）
scp_rdma -r /path/to/dataset/ 192.168.1.100:

# 发送端：递归传输目录，并将软链接替换为实际目标文件
scp_rdma -r -n /path/to/dataset/ 192.168.1.100:/dataset_copy/
```

### 3. 指定网卡、端口、GID 索引与详细日志

```bash
# 查看可用 RDMA 设备与 GID 索引
ibv_devinfo -l
show_gids

# 接收端
scp_rdma -s -d mlx5_1 -p 2777 -g 3 -v -o /data/recv

# 发送端
scp_rdma -r -d mlx5_1 -p 2777 -g 3 -v ./models/ 192.168.1.100:
```

### 4. 多进程 + 多网卡并行传输多个任务

```bash
# 接收端
scp_rdma -s -d mlx5_0 -p 1777 -o /data/part1 &
scp_rdma -s -d mlx5_1 -p 1778 -o /data/part2 &

# 发送端
scp_rdma -d mlx5_0 -p 1777 ./image_a.tar.gz 192.168.1.100: &
scp_rdma -d mlx5_1 -p 1778 ./image_b.tar.gz 192.168.1.100: &
```

### 5. 传输完成后的完整性校验

```bash
# 单文件校验
sha256sum /data/images-file/sglang-v0.5.13.post1.tar.gz

# 整目录全部文件一致性校验（两端分别执行后比对总哈希与行数）
cd /path/to/dir && find . -type f | sort | xargs sha256sum > /tmp/dir.sha256
wc -l /tmp/dir.sha256 && sha256sum /tmp/dir.sha256
```

---

## 核心架构特性

* **C++17 RAII 资源安全模型**：`RdmaResources`、`ScpSession`、`UniqueFd` 与 `AsyncWriterPool` 自动管理生命周期并严格保证销毁顺序（先注销 MR / 释放内存，再销毁 QP/CQ/PD 与设备上下文）。
* **8-slot × 8MB 多缓冲流水线**：单次会话预分配 8 个 `8MB + 4KB` 对齐槽位（总计 64MB）并复用 MR，支持乱序 ACK 即时复用空闲 slot。
* **端到端自适应 `O_DIRECT` 零拷贝**：发送端单 SGE 保留 `kDataOffset = 4096` 对齐偏移，接收端启用 `O_DIRECT` + `fallocate` + `ftruncate`；小于 `64KB` 的小文件自动走 Page Cache。
* **接收端 4 线程异步并发写盘**：`std::thread` 线程池并发执行 `pwrite_full()` 喂满 NVMe 队列深度，写完异步回发 ACK，任一线程出错通过 `std::atomic<bool>` 立即唤醒主线程中止。
* **稳定性与精简终端输出**：`pread_full()`/`pwrite_full()` 处理短读与 partial write，`rnr_retry = 7`，`ntohs(lid)` 修正，单行紧凑进度条 + 默认精简汇总输出。
