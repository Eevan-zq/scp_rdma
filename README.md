# scp_rdma - SCP over RDMA

基于 RDMA（RoCE / InfiniBand / iWARP）的高性能跨节点文件与目录传输工具，面向智算集群场景下的大体积容器镜像、模型权重及混合代码目录传输优化。

## 简介

结合实际运维与智算集群使用场景，本项目采用 **OOB（TCP Socket）** 完成 RDMA 建链与内存信息交换，采用 **RDMA Write + CDC（Connection Data Control）** 控制消息完成数据到达同步与流控确认：

```text
【问题】
发送端: RDMA Write 直接写入接收端内存
        ↓
接收端: 无法直接感知远端 RDMA Write 何时完成！

【CDC 解决方案】
发送端: RDMA Write → 发送 CDC 信号 (post_send_cdc)
                           ↓
接收端: 收到 CDC → 确认数据已就绪，派发落盘处理
                   落盘完成 → 回发 ACK (server_is_confirmed)
                           ↓
发送端: 收到 ACK → 释放对应 slot 供后续块复用
```

项目目录结构：

- `scp_rdma/`：`scp_rdma` 主程序（命令行解析、发送端、接收端、Meson 构建与安装脚本）
- `rdma_trans_src/`：底层 RDMA 传输封装（Socket 建链与异步 CQ/epoll 完成通知、`rdma_cdc` 同步控制）

---

## 环境依赖与快速开始

### 1. 环境依赖

Ubuntu / Debian 系列系统需提前安装构建工具与 RDMA 开发库：

```bash
sudo apt-get update
sudo apt-get install -y meson ninja-build pkg-config libibverbs-dev librdmacm-dev
```

确认 RDMA 库可被 `pkg-config` 正常识别：

```bash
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
> 如需开启底层 RDMA 建链与逐包调试日志，可在配置时传入 `-Dc_args='-DSCP_DEBUG'`：
> ```bash
> meson setup build -Dc_args='-DSCP_DEBUG' && ninja -C build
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

升级旧版本前建议先备份现有可执行文件并停止运行中的服务端进程：

```bash
pkill -x scp_rdma || true
sudo cp -a /usr/local/bin/scp_rdma "/usr/local/bin/scp_rdma.$(date +%Y%m%d-%H%M%S)" 2>/dev/null || true
cd scp_rdma && bash install.sh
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

### 路径安全机制说明

由于 RDMA 直接写入接收端内存，为防止任意覆盖系统路径，程序在双端实现了相对路径隔离：

- 服务端通过 `-o <dir>` 指定接收根目录（不指定则保存在当前目录）。
- 客户端目标格式为 `<服务器IP>:<远程相对路径>`：
  - 若服务端 `-o /data/images-file/`，客户端指定 `192.168.1.100:/test/`，最终文件会落盘到 `/data/images-file/test/myfile.txt`。
  - 若客户端省略远程路径直接写 `192.168.1.100:`，则直接保存在服务端 `-o` 指定的根目录（如 `/data/images-file/myfile.txt`）。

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

当集群存在多张网卡或非默认 GID 时，可先查看设备信息再指定参数（双端 `-d` / `-p` / `-i` / `-g` 需匹配各自网卡环境）：

```bash
# 查看可用 RDMA 设备与 GID 索引
ibv_devinfo -l
show_gids

# 接收端（使用 mlx5_1、端口 2777、GID 索引 3、开启逐文件详细输出）
scp_rdma -s -d mlx5_1 -p 2777 -g 3 -v -o /data/recv

# 发送端
scp_rdma -r -d mlx5_1 -p 2777 -g 3 -v ./models/ 192.168.1.100:
```

### 4. 多进程 + 多网卡并行传输多个任务

当前单进程使用单张网卡与单 QP；若需同时利用多张 RDMA 网卡传输不同目录或镜像，可按不同网卡和端口起多个进程并行：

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
# 单文件校验（两端输出应一致）
sha256sum /data/images-file/sglang-v0.5.13.post1.tar.gz

# 整目录全部文件一致性校验（两端分别执行后比对总哈希与行数）
# 发送端：
cd /path/to/src_dir && find . -type f | sort | xargs sha256sum > /tmp/dir.sha256
wc -l /tmp/dir.sha256 && sha256sum /tmp/dir.sha256

# 接收端：
cd /tmp/dst_dir && find . -type f | sort | xargs sha256sum > /tmp/dir.sha256
wc -l /tmp/dir.sha256 && sha256sum /tmp/dir.sha256
```

### 运行效果示例

接收端：

<img width="798" height="278" alt="cb5329d3b6844c7009992c13071533ed" src="https://github.com/user-attachments/assets/856dbc54-20c7-4d56-b552-f174b11d0607" />

发送端：

<img width="1147" height="238" alt="cd28eadd48795d9b84ea08b55586fd7e" src="https://github.com/user-attachments/assets/26d44e03-087b-4b7a-ac25-4f0c6f353619" />

---

## 核心技术与性能表现

在保持 CLI 使用习惯兼容的前提下，当前版本针对大文件与混合目录做了以下优化与加固：

* **8-slot × 8MB 多缓冲流水线**：单次会话预分配 8 个 `8MB + 4KB` 对齐槽位（总计 64MB）并复用 MR，支持乱序 ACK 即时复用空闲 slot，降低流水线填充延迟与 NVMe 长尾抖动影响。
* **端到端自适应 `O_DIRECT` 零拷贝**：发送端通过单 SGE 保留 `SCP_DATA_OFFSET=4096` 对齐偏移，接收端同样启用 `O_DIRECT` + `fallocate` 预分配 + 结束 `ftruncate` 精确裁剪；小于 `64KB` 的小文件自动回退 Page Cache，兼顾大文件极限吞吐与海量小文件目录效率。
* **接收端 4 线程异步并发写盘**：主线程专注收割 RDMA CDC 与补充 RQ，后台 4 个写盘线程并发 `pwrite_full()` 喂满 NVMe 队列（QD=4），写盘完成后异步回发 ACK；任一线程 I/O 出错立即中止传输。
* **完整性与稳定性加固**：`pread_full()` / `pwrite_full()` 循环处理短读、partial write 与 `EINTR`；QP 开启无限 RNR 重试（`rnr_retry = 7`）并修正 IB `lid` 字节序（`ntohs`）；`SCP_MAX_FILENAME_LEN` 放宽至 `1024`。
* **热路径减负与单行精简进度条**：`post_send()` 消除每块 `malloc/free`，`rdma_async_wait_completion()` 非阻塞检查立即返回；默认关闭逐文件刷屏与内部调试日志，终端进度条固定单行节流刷新，目录递归传输保持整洁。

### 实测性能参考（RoCE 100GbE `mlx5_0` + 单块 NVMe `nvme1n1`）

| 测试场景 | 优化前（Buffered 写盘 / 4×16MB） | 优化后（双端 `O_DIRECT` + 4 线程写盘 / 8×8MB） | 备注 |
|---|---|---|---|
| 12.75 GB Docker 镜像 (`sglang-v0.5.13.post1.tar.gz`) | `6.56 s`（`1.94 GB/s`） | **`3.19 s`（`4.00 GB/s`）** | 提升 **+106%（>2× 提速）**，两端 `sha256sum` 一致 |
| 69.08 GB 混合目录（`7118` 文件、`510` 目录） | - | **`18.43 s`（`3.75 GB/s`）** | 包含数千个源码小文件与多个镜像 `.tar` |

### 架构与流水线示意图

```mermaid
sequenceDiagram
  participant S as 发送端(Sender)
  participant R as 接收端主线程(RDMA/CDC)
  participant W as 接收端写盘线程池(4 Threads)
  participant CQ as comp_channel + epoll

  Note over S,R: 阶段0：TCP 交换 QPN/RKey/Len，建立 RDMA 连接
  Note over S: 预分配 8 个 slot（8-slot pipeline），每个 slot = 4KB 头 + 8MB 数据
  Note over R: 预先 post 16 个 CDC RECV，形成 credits 窗口

  loop 每个数据块
    Note over S: 步骤1：获取任意空闲 slot[i]（支持乱序复用）
    S->>R: 步骤2：单 SGE RDMA Write（4KB 对齐）写入 slot[i]
    S->>R: 步骤3：发送 CDC Data Ready(slot_id=i)
    Note over R: 步骤4：补充 RQ 槽位，将 slot[i] 派发给写盘线程池
    R->>W: 步骤5：4 线程并行 O_DIRECT pwrite_full 落盘
    W->>S: 步骤6：写盘完成后回发 ACK(slot_id=i)
    CQ-->>S: 步骤7：CQ 事件(RECV ACK) 释放 slot[i]
  end
```

参数说明：

* 流水线结构：8 个 slot（`slot0~slot7`），每个 slot 为 `4KB 头部 + 8MB 数据块`（`SCP_DATA_OFFSET=4096`，`SCP_CHUNK_SIZE=8MB`），总会话内存 64MB。
* 自适应直接 I/O：文件大小 `>= 64KB`（`SCP_DIRECT_IO_THRESHOLD`）时双端启用 `O_DIRECT` + 接收端 `fallocate`/`ftruncate`；小于 `64KB` 或文件系统不支持 `O_DIRECT`（如 tmpfs）时自动走普通缓冲 I/O。
* 接收端并发写盘：`SCP_WRITER_THREADS = 4`，与 8-slot 流水线配合使 NVMe 维持满队列并发，避免单盘长尾延迟阻塞整条 RDMA 链路。
* 路径长度支持：`SCP_MAX_FILENAME_LEN = 1024`，适配深层目录递归传输。

---

## 注意事项

1. **双端版本保持一致**：由于双方需要对齐 `SCP_CHUNK_SIZE`、`SCP_DATA_OFFSET`、`SCP_MULTI_BUFFER_SLOTS` 与 `SCP_MAX_FILENAME_LEN` 等协议常量，更新代码后请在发送端和接收端同步重新编译。
2. **服务端单次运行机制**：当前版本没有内置常驻 systemd 服务，服务端 `-s` 在完成一次传输并收到结束确认后会自动退出，需按需手动启动或用脚本循环拉起。
3. **建链顺序**：需先在接收端启动 `scp_rdma -s ...`，再在发送端发起连接传输。
