# scp_rdma (C++17 / Multi-QP) - SCP over RDMA

基于 **C++17** 与 RDMA（RoCE / InfiniBand / iWARP）的高性能跨节点文件与目录传输工具，支持 **Multi-QP 多队列并行（`-q`）**，面向智算集群场景下的大体积容器镜像、模型权重及混合代码目录传输优化。

## 简介

本项目在保持极简命令行体验的基础上，采用现代 **C++17** 与 **RAII** 架构实现：
- 使用 **RAII**（`ScpSession`、`RdmaResources`、`UniqueFd`、`AsyncWriterPool`）安全管理内存、文件描述符、多 QP/CQ/PD/MR 与写盘线程池生命周期；
- 支持 **Multi-QP（1~16 个并行 RC QP）** 与双端自动协商，同一文件的数据块自动条带化分发至多个 QP，并在单 QP 内部严格保证 RDMA Write 与 CDC 信号顺序；
- 使用标准库 `<thread>` / `<mutex>` / `<condition_variable>` / `<atomic>` / `<chrono>`，无多余外部依赖。

项目目录结构：

- `scp_rdma/`：`scp_rdma` 主程序（`ScpSession`、`ScpSender`、`ScpReceiver`、CLI 入口、Meson 构建与安装脚本）
- `rdma_trans_src/`：底层 RDMA 传输封装（Socket OOB 建链与多 QP 协商、共享 CQ/epoll 异步完成通知、`rdma_cdc` 同步控制）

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
| `-q <num>` | 双端 | 并行 QP 数量（范围 `1-16`，支持仅单端指定并自动协商） | `1` |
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

### 2. Multi-QP 多队列并行传输（`-q <num>`）

建链阶段双端会自动协商 QP 数量：
- 仅在发送端（或仅在接收端）指定 `-q 4` 时，对端自动跟随使用 `4` 个 QP；
- 双端同时指定不同值时，自动取 `min(client_qps, server_qps)`。

```bash
# 接收端（不传 -q 也可自动跟随发送端，或双端同时传 -q 4）
scp_rdma -s -o /data/images-file/

# 发送端：启用 4 个并行 QP 传输大文件或大目录
scp_rdma -q 4 ./sglang-v0.5.13.post1.tar.gz 192.168.1.100:
scp_rdma -q 4 -r /path/to/dataset/ 192.168.1.100:
```

> 建议：在 100GbE + 多路径 RoCE ECMP 或 200G/400G 网络下推荐 `-q 2` ~ `-q 8`；在单块 NVMe 写盘受限（~3.7 GB/s）环境下，`-q 1` 与 `-q 4` 速度均已接近磁盘上限。

### 3. 目录递归传输与软链接处理

```bash
# 接收端
scp_rdma -s -o /tmp

# 发送端：递归传输目录（默认保留软链接）
scp_rdma -r /path/to/dataset/ 192.168.1.100:

# 发送端：递归传输目录，并将软链接替换为实际目标文件
scp_rdma -r -n /path/to/dataset/ 192.168.1.100:/dataset_copy/
```

### 4. 指定网卡、端口、GID 索引与详细日志

```bash
# 查看可用 RDMA 设备与 GID 索引
ibv_devinfo -l
show_gids

# 接收端
scp_rdma -s -d mlx5_1 -p 2777 -g 3 -v -o /data/recv

# 发送端
scp_rdma -r -d mlx5_1 -p 2777 -g 3 -q 4 -v ./models/ 192.168.1.100:
```

### 5. 多进程 + 多网卡并行传输多个任务

```bash
# 接收端
scp_rdma -s -d mlx5_0 -p 1777 -o /data/part1 &
scp_rdma -s -d mlx5_1 -p 1778 -o /data/part2 &

# 发送端
scp_rdma -d mlx5_0 -p 1777 ./image_a.tar.gz 192.168.1.100: &
scp_rdma -d mlx5_1 -p 1778 ./image_b.tar.gz 192.168.1.100: &
```

### 6. 传输完成后的完整性校验

```bash
# 单文件校验
sha256sum /data/images-file/sglang-v0.5.13.post1.tar.gz

# 整目录全部文件一致性校验（两端分别执行后比对总哈希与行数）
cd /path/to/dir && find . -type f | sort | xargs sha256sum > /tmp/dir.sha256
wc -l /tmp/dir.sha256 && sha256sum /tmp/dir.sha256
```

---

## 核心架构特性与实测参考

* **C++17 RAII 资源安全模型**：`RdmaResources`、`ScpSession`、`UniqueFd` 与 `AsyncWriterPool` 自动管理生命周期并严格保证销毁顺序（先注销 MR / 释放内存，再销毁所有 QP/CQ/PD 与设备上下文）。
* **Multi-QP 条带化与动态 CDC 接收环**：每个 QP 按 `max(4, ceil(num_slots / num_qps) * 2)` 精确分配独立 CDC 接收槽位（`-q 1/2/4` 总接收槽位恒为 16）与发送槽位，通过 `wr_id` 精确定位来源 QP 并原位补投；建链完成执行 TCP 屏障同步确保所有 QP 进入 RTS 后再收发数据。
* **动态多缓冲流水线（8~32 slots × 4MB）**：`num_slots = clamp(num_qps * 2, 8, 32)`（默认 32MB，`-q 16` 自动扩至 128MB），支持乱序 ACK 即时复用空闲 slot。
* **端到端自适应 `O_DIRECT` 零拷贝**：发送端单 SGE 保留 `kDataOffset = 4096` 对齐偏移，接收端启用 `O_DIRECT` + `fallocate` + `ftruncate`；小于 `64KB` 的小文件自动走 Page Cache。
* **接收端 4 线程异步并发写盘**：`std::thread` 线程池并发执行 `pwrite_full()` 喂满 NVMe 队列深度，写完通过对应 QP 异步回发 ACK，任一线程出错通过 `std::atomic<bool>` 立即唤醒主线程中止。
* **稳定性与精简终端输出**：`pread_full()`/`pwrite_full()` 处理短读与 partial write，`rnr_retry = 7`，`ntohs(lid)` 修正，单行紧凑进度条 + 默认精简汇总输出。

### 实测性能参考（RoCE 100GbE `mlx5_0` + 单块 NVMe `nvme1n1`）

| 测试场景 | `-q 1`（4MB/slot） | `-q 2`（4MB/slot） | 备注 |
|---|---|---|---|
| 12.75 GB Docker 镜像 (`sglang-v0.5.13.post1.tar.gz`) | **`3.30 s`** (`3.86 GB/s`) | **`3.44 s`** (`3.70 GB/s`) | 两端 `sha256sum` 一致 |
| 69.08 GB 混合目录（`7118` 文件、`510` 目录） | **`19.09 s`** (`3.62 GB/s`) | **`19.00 s`** (`3.64 GB/s`) | 涵盖数千个源码小文件与多个镜像 `.tar` |

> 注：将块大小编译为 `8MB/slot` 时 `-q 2` 实测为 `3.24 s (3.94 GB/s)` / `18.55 s (3.72 GB/s)`；默认采用 `4MB/slot` 可将常驻钉住内存减半（默认 `32MB`），在单盘 NVMe 写瓶颈下保持接近硬件极限的吞吐。

---

## 注意事项

1. **双端同步更新**：Multi-QP 版本更新了建链握手结构，请确保发送端与接收端同时重新编译更新。
2. **更新编译需重建 `build/`**：若此前用旧 C 版本构建过，请先执行 `rm -rf build && meson setup build && ninja -C build`。
