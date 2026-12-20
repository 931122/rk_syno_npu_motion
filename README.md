# rk_syno_npu_motion (`ss_mpp_motiond`)

面向 Rockchip RK3566 / RK3568（如 OEC-Turbo 等）DSM 移植版的 **Surveillance Station 硬件解码 + RKNPU 智能动作检测引擎**。

直接挂载群晖 Surveillance Station 现有 SysV 共享内存视频流（**零二次拉流**），使用 Rockchip MPP 硬件解码 HEVC (H.265) / H.264，结合 RK3566/RK3568 内置 NPU（YOLOv5s INT8）实时识别人/车/宠物，并将事件原生回写至 Surveillance Station 9.3+ 的**事件中心（带缩略图）**与**监控中心时间轴**。

> 本项目不修改任何 Surveillance Station 二进制文件，不绕过任何授权机制。

## 一键安装（推荐）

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
curl -fsSL https://raw.githubusercontent.com/931122/rk_syno_npu_motion/main/install.sh | sudo VERSION=v1.0.0 sh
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

## 工作流架构

```text
Surveillance Station system.db (原生摄像头 / 动作检测配置)
  + Surveillance Station SysV SHM (通过 /proc/<cpid>/cmdline 自动绑定 cam_id，零二次拉流)
  -> Rockchip MPP 硬件解码 (自动识别 HEVC / H.264，使用真实帧长，0 CPU 软解)
  -> Stage 1: 亮度帧差预筛 (遵循网页 40×30 蓝框检测区，静止画面 NPU 占用 0%)
  -> Stage 2: RKNPU YOLOv5s INT8 推理 (person / vehicle / pet，单帧 ~60-85 ms)
  -> 原生事件回写:
       1. /volume1/@surveillance/event_center.db (SS 9.3+ 「事件」应用，秒级可见)
       2. /volume1/surveillance/@DetectionEvent/Motion/<cam_id>-<bucket> (320×180 JPEG 缩略图)
       3. /volume1/@surveillance/detection_event.db (兼容 SS 9.1/9.2)
       4. @SSRECMETA/RecLog/<base> (动态识别 7/8 字节步长，监控中心时间轴橙色标记)
```

## 核心特性

- **零业务参数，完全走群晖原生网页配置（默认 `--auto` 模式）**：
  - 自动读取 `/var/packages/SurveillanceStation/target/system.db` 中的 `camera` 与 `camdetsetting`（`type=1`）。
  - 每 5 秒自动同步：仅对「已启用 + 事件检测来源 = **按 Surveillance Station**（`det_src=1`）」的摄像头派生独立 worker；在网页停用或改为「按摄像机」时自动回收进程。
  - 通过 `/proc/<cpid>/cmdline`（`sscamerad -c <cam_id>`）自动绑定每路 SHM 流与摄像头 ID，支持多路摄像头自动托管。
  - 每 10 秒热重载网页改动，无需重启：
    - **灵敏度 `sensitivity` (1–99)** → RKNPU 置信度阈值 `0.80 - 0.005 * s`（如 `90` → `0.35`，`50` → `0.55`）；
    - **阈值 `threshold` (1–99)** → 帧差预筛面积比例 `max(2, t * 3 / 10)`‰；
    - **40×30 检测区域网格** → 同时作用于帧差预筛像素与 NPU 目标检测框。
- **不新增独立 systemd 服务（套件 Drop-in 钩子）**：
  - 通过 `/etc/systemd/system/pkgctl-SurveillanceStation.service.d/ss-mpp-motiond.conf` 挂载到套件原有服务（兼容 DSM `systemd 219` `Type=oneshot`），随 Surveillance Station 套件同启同停，套件升级不覆盖。
- **支持 HEVC (H.265) / H.264 自动切换**：自动探测 Annex-B NAL 头初始化对应 MPP 硬解器，解决群晖默认 H.264 扩展包无法软件检测 H.265 摄像头的问题。
- **附带 Rockchip MPP DMA 缓存一致性补丁**：详见 [patches/mpp-drm-uncached-fallback.patch](patches/mpp-drm-uncached-fallback.patch)，解决无 `/dev/dma_heap/system-uncached` 的 Linux 5.10 内核上 `rkvdec2` 反复 `force_dequeue` / `cru reset` 的问题（Release 预编译包中的 `librockchip_mpp.so` 已内置该补丁）。

## 实机参考指标（RK3566 OEC-Turbo 4G，2304×1296 HEVC）

- 单帧 NPU 推理：60–85 ms（INT8 YOLOv5s `640×640`）
- 4 核整机 CPU 占用：约 6%–7.5%
- 常驻内存（RSS）：约 50–65 MB
- 连续运行 7+ 小时无崩溃，事件列表与时间轴橙色标记均正常显示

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
