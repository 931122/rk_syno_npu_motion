# rk_syno_npu_motion (`ss_mpp_motiond`)

[![Telegram 交流群](https://img.shields.io/badge/Telegram-%E4%BA%A4%E6%B5%81%E7%BE%A4-26A5E4?logo=telegram&logoColor=white)](https://t.me/+VMPeOCvi7Q1hMTk1)

面向 Rockchip RK3566 / RK3568（如 OEC-Turbo 等）DSM 移植版的 **Surveillance Station 硬件解码 + RKNPU 智能动作检测引擎**。

直接挂载群晖 Surveillance Station 现有 SysV 共享内存视频流（**零二次拉流**），使用 Rockchip MPP 硬件解码 HEVC (H.265) / H.264，结合 RK3566/RK3568 内置 NPU（YOLOv5s INT8）实时识别人/车/宠物，并将事件原生回写至 Surveillance Station 9.3+ 的**事件中心（带缩略图）**与**监控中心时间轴**。

> 本项目不修改任何 Surveillance Station 二进制文件，不绕过任何授权机制。

## 安装方式

### 方式一：DSM 7 套件中心 SPK 安装（推荐，含 Web 配置与状态面板）

从 [GitHub Releases](https://github.com/931122/rk_syno_npu_motion/releases/latest) 下载 `RKNPUMotion-aarch64-*.spk`，打开 DSM **套件中心 → 手动安装** 上传即可：

- 在套件中心直接**启动 / 停用 / 升级 / 卸载**，点击桌面图标 **「RK NPU 监控检测」**（复用 DSM 5000/5001 端口，自动走 DSM 管理员登录态、HTTPS 与反向代理，无需开新端口）；
- 网页界面支持实时可视化调整所有参数并**秒级热重载**（`SIGHUP` + 配置文件监听）：
  - 启用/暂停总开关、检测后端（`auto` / `rknn` / `diff`）、目标识别类别勾选（人/车/宠物/全类别/自定义）；
  - RGA2 硬件加速开关、帧差预过滤开关、帧差采样间隔（`diff_interval_ms`）、NPU 推理间隔（`npu_interval_ms`）、亮度阈值；
  - 跟随群晖原生灵敏度/阈值/40×30 蓝框，或手动覆盖全局置信度 / 帧差比例 / NMS；
  - 事件时长、冷却时间、RecLog 写回延迟、1 秒实时状态更新（每路摄像头帧率/耗时/命中记录、NPU 频率温度与实时日志）；
  - **按摄像头独立 NPU 纳管策略**（跟随群晖 / 强制开启 / 强制停用）：支持对 H.265 等在群晖网页仅显示「停用」的摄像头一键强制由 RKNPU 接管检测并回写事件中心与时间轴。
- **权限说明**：
  - 使用新版 [`rk_syno_pack`](https://github.com/931122/rk_syno_pack) 镜像已自动预置最小权限封装（`/usr/local/libexec/rk-npu-motion-ctl` + `/etc/sudoers.d/rk-npu-motion`），安装 SPK 后**零命令行开箱即用**；
  - 旧系统首次安装 SPK 后，打开桌面应用会自动提示执行一次初始化命令（SSH 或 DSM 任务计划以 root 运行一次，运行后检测进程会自动降权至非 root 的 `SurveillanceStation` 用户并清理旧版脚本钩子）：

```sh
sudo sh /var/packages/RKNPUMotion/target/bin/rk-npu-motion-setup.sh
```

### 方式二：命令行一键安装（无 SPK 轻量模式）

在 DSM SSH 终端执行以下命令即可自动下载最新 GitHub Release 预编译包（已包含 `ss_mpp_motiond`、打过 DMA 缓存补丁的 `librockchip_mpp.so`、`librknnrt.so`、`yolov5s-640-640.rknn` 模型与 `systemd` 套件钩子）并自动生效：

```sh
curl -fsSL https://raw.githubusercontent.com/931122/rk_syno_npu_motion/main/install.sh | sudo sh
```

如果访问 GitHub 较慢，可通过 `GH_PROXY` 指定加速前缀：

```sh
curl -fsSL https://ghfast.top/https://raw.githubusercontent.com/931122/rk_syno_npu_motion/main/install.sh | sudo GH_PROXY=https://ghfast.top/ sh
```

指定安装某个版本或安装后暂不自动重启套件：

```sh
curl -fsSL https://raw.githubusercontent.com/931122/rk_syno_npu_motion/main/install.sh | sudo VERSION=v1.2.0 sh
curl -fsSL https://raw.githubusercontent.com/931122/rk_syno_npu_motion/main/install.sh | sudo sh -s -- install --no-restart
```

安装完成后，在 Surveillance Station 网页中打开目标摄像头的 **编辑 → 事件检测 → 动作**，将检测来源设为 **按 Surveillance Station**，按需调整灵敏度、阈值和蓝色检测框即可（10 秒内热生效，无需重启）。

### 一键卸载

仅移除钩子（保留 `/usr/local/ss_mpp_motiond`）：

```sh
curl -fsSL https://raw.githubusercontent.com/931122/rk_syno_npu_motion/main/install.sh | sudo sh -s -- uninstall
```

彻底删除钩子、二进制、模型与日志：

```sh
curl -fsSL https://raw.githubusercontent.com/931122/rk_syno_npu_motion/main/install.sh | sudo sh -s -- uninstall --purge
```

## 工作流架构（v1.1.0 全硬件 DMA-BUF 零拷贝流水线）

```text
Surveillance Station system.db (原生摄像头 / 动作检测配置)
  + Surveillance Station SysV SHM (常驻只读槽位映射池，零二次拉流、零轮询 shmat/shmdt)
  -> Rockchip MPP 硬件解码 (HEVC / H.264，优先 dma_heap+dma32 <4GB 缓冲，0 CPU 软解)
  -> Stage 1: RGA2 硬件降采样亮度帧差 (默认每 200ms 缩至 160×90~256×144 Y400 cached 缓冲 + 预计算 ROI 掩码，静止画面 NPU 0%)
  -> Stage 2: RGA2 硬件 NV12->RGB888 Letterbox -> RKNN DMA-BUF 零拷贝直达 NPU (YOLOv5s INT8，冷却期自动跳过冗余推理)
  -> 原生事件回写:
       1. /volume1/@surveillance/event_center.db (SS 9.3+ 「事件」应用，秒级可见)
       2. /volume1/surveillance/@DetectionEvent/Motion/<cam_id>-<bucket> (RGA2 硬件缩放 320×180 JPEG 缩略图)
       3. /volume1/@surveillance/detection_event.db (兼容 SS 9.1/9.2)
       4. @SSRECMETA/RecLog/<base> (动态识别 7/8 字节步长，监控中心时间轴橙色标记)
```

> **向后兼容**：若运行在未开启 `/dev/rga` (`multi_rga`) 或 `/dev/dma_heap/*-dma32` 的旧内核上，程序会自动无缝回退至优化后的 CPU 预处理与帧差路径（也可用 `--no-rga` 手动切换）。

## 核心特性

- **零业务参数，完全走群晖原生网页配置（默认 `--auto` 模式）**：
  - 自动读取 `/var/packages/SurveillanceStation/target/system.db` 中的 `camera` 与 `camdetsetting`（`type=1`）。
  - 每 5 秒自动同步：仅对「已启用 + 事件检测来源 = **按 Surveillance Station**（`det_src=1`）」的摄像头派生独立 worker；在网页停用或改为「按摄像机」时自动回收进程。
  - 通过 `/proc/<cpid>/cmdline`（`sscamerad -c <cam_id>`）自动绑定每路 SHM 流与摄像头 ID，支持多路摄像头自动托管。
  - 每 10 秒热重载网页改动，无需重启：
    - **灵敏度 `sensitivity` (1–99)** → RKNPU 置信度阈值 `0.80 - 0.005 * s`（如 `90` → `0.35`，`50` → `0.55`）；
    - **阈值 `threshold` (1–99)** → 帧差预筛面积比例 `max(2, t * 3 / 10)`‰；
    - **40×30 检测区域网格** → 预计算采样掩码，同时作用于帧差预筛像素与 NPU 目标检测框。
- **零外部库依赖的 RGA2 + RKNN 零拷贝加速（v1.1.0 新增）**：
  - 直接封装 Rockchip `multi_rga` (`/dev/rga`) 内核 ioctl，无需额外捆绑 `librga.so`；
  - MPP 解码帧（`dma_heap+dma32`）→ RGA2 硬件缩放/CSC/Letterbox → `system-uncached-dma32` → `rknn_create_mem_from_fd` + `rknn_set_io_mem` 全程零拷贝直达 NPU；
  - 帧差预筛与 320×180 事件缩略图同样卸载至 RGA2，彻底消灭 ARM64 CPU 读取 write-combine DMA 内存的停顿；
  - 冷却期（`--cooldown`，默认 30s）内自动跳过必然丢弃的冗余 NPU 推理与缩略图编码，防止单路持续触发挤占多路 NPU 算力；
  - 支持 `--diff-interval-ms N`（默认 `200`，即 5Hz 帧差）与 `--no-rga` 参数。
- **低写放大与长期稳态运行优化（v1.3.2–v1.3.4）**：
  - **动态 SHM 槽位热重挂与超长 GOP 容错**：当 Surveillance Station 码率突增动态重建单个 SHM 槽位时秒级热重挂（0 僵尸 SHM 泄漏），兼容 H.265+ 极小静止 P 帧与超长关键帧间隔；
  - **`tmpfs` 内存态状态同步（削减 ~88% 系统盘写 IOPS）**：高频刷新的 `cam*.stat`、`status.json`、`pid` 与重试队列统一落入 `/run/rk-npu-motion`（`tmpfs`），`/var/log/surveillance/ss_mpp_motiond.status.json` 自动建立兼容软链，避免每秒唤醒系统盘；
  - **在线无损日志轮转**：守护进程既支持启动时轮转，也支持长期运行期间满 4 MiB 在线截断归档至 `.old`，长期运行不爆盘。
- **支持 HEVC (H.265) / H.264 自动切换**：自动探测 Annex-B NAL 头初始化对应 MPP 硬解器，解决群晖默认 H.264 扩展包无法软件检测 H.265 摄像头的问题。
- **附带 Rockchip MPP DMA 缓存一致性补丁**：详见 [patches/mpp-drm-uncached-fallback.patch](patches/mpp-drm-uncached-fallback.patch)，解决无 `/dev/dma_heap/system-uncached` 的 Linux 5.10 内核上 `rkvdec2` 反复 `force_dequeue` / `cru reset` 的问题（Release 预编译包中的 `librockchip_mpp.so` 已内置该补丁）。

## 实机性能对比（RK3566 OEC-Turbo 4G，2304×1296 2K HEVC）

### 单路优化前后对比

| 指标 | v1.0.0（CPU 预处理 + 逐帧帧差） | v1.1.0（RGA2 + Zero-Copy + 常驻 SHM） | 提升 |
| :--- | :---: | :---: | :---: |
| 图像预处理耗时 (`pre_ms`) | 130 – 150 ms | **5.6 – 5.9 ms** | **快 24×** |
| 单次推理总耗时 (`pre + npu`) | 185 – 210 ms | **58 – 65 ms** | **快 3.1×** |
| 单路 Worker CPU 占用（单核 %） | 29.1% | **4.1% – 4.9%** | **降低 ~85%** |
| 单路常驻内存（RSS） | ~60 MiB | **~28 – 31 MiB** | **降低 ~50%** |
| 静态画面误触率 | 偶有像素噪点抖动 | **RGA2 硬件平均降采样，噪点归零** | 更稳更准 |

### 8 路 2K H.265 实机全并发压测（RK3566 OEC-Turbo 4G）

在 OEC-Turbo 实机同时运行 **8 路 `2304×1296` H.265 20fps** 实时硬解 + RGA2 硬件帧差，且其中 7 路强制关闭预过滤/冷却持续每 500ms 跑全图 YOLOv5s 推理：

- **解码吞吐**：8 路全部满帧 ~20 FPS 解码（合计 ~160 FPS 2K HEVC），**0 次 `rkvdec2` reset，0 条 RGA 报错**；
- **CPU 占用**：8 路合计仅 **~35% 单核**（4 核整机 CPU 利用率 **< 9%**）；
- **NPU 负载**：仅用到 **600 MHz @ 68%**（最高可睿频至 900 MHz，仍有充足余量）；
- **内存与 CMA**：每路 RSS ~28.5 MiB、CMA 消耗 **0 MB**（全部走 `dma32` 通用内存池，剩余可用内存 > 2.6 GiB）；
- **温度**：SoC 温度仅 **~42°C**。
- **推荐承载规模**：日常带帧差预过滤模式下，RK3566 可轻松承载 **6–8 路 2K（或 1 路 4K + 4–6 路 2K）** 全天候 AI 动作检测。

## 常用排查命令

查看自动发现的 SHM 视频流、摄像头与原生检测配置：

```sh
sudo /usr/local/ss_mpp_motiond/ss_mpp_motiond --list-groups
```

查看实时运行日志：

```sh
tail -f /var/log/surveillance/ss_mpp_motiond.log
```

## 时间轴延迟说明

- **「事件」应用（Event Center）**：识别到目标后**立即写入** `event_center.db` 与缩略图，刷新即见。
- **「监控中心」时间轴橙条**：Surveillance Station 的 `sscamerad` 大约每 5 分钟批量刷盘一次 `@SSRECMETA/RecLog/<base>`；`ss_mpp_motiond` 会在其刷盘后 15 秒内自动补写动作检测标记，避免被 `sscamerad` 覆写。

## 从源码编译（进阶）

需准备 `aarch64-linux-gnu-gcc`、Rockchip MPP 头文件与库（建议应用 `patches/mpp-drm-uncached-fallback.patch` 后编译）以及 RKNN Toolkit2 的 `rknn_api.h`：

```sh
make MPP_PREFIX=/path/to/mpp/usr RKNN_INC=/path/to/rknn-sdk/include
```

如需离线安装，将编译产物及 `lib/`、`models/` 放入目录后执行 `sudo ./install.sh install` 即可。

## 交流与反馈

- Telegram 交流群：<https://t.me/+VMPeOCvi7Q1hMTk1>
