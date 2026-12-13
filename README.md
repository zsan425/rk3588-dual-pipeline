# rk3588-dual-pipeline

Orange Pi 5 (RK3588S, Ubuntu 22.04 aarch64, Linux 5.10-rockchip) 低延迟双分支相机管线：

- **采集源**：免驱 USB UVC 摄像头（原生 Linux V4L2 `ioctl` + `MMAP`），前期先用合成 `NV12` 帧打通编解码基线
- **核心调度**：自研 C++17 固定帧池（引用计数归还）+ 双分支有界队列
  - **录像分支（连续优先）**：RGA 格式对齐 → Rockchip MPP H.264 硬件编码落盘
  - **推理分支（时效优先）**：RGA 缩放/转码 → RKNN NPU 推理（满队丢旧帧，慢推理不拖垮录像）
- **核心验证**：每帧 5 点单调时钟打点、主动拖慢推理的故障注入对照、录像零缺口与推理帧龄 P99 统计

## 目录规划

- `src/`：C++17 源码（`capture/`、`core/`、`codec/`、`infer/`、`bench/`）
- `scripts/`：板端预检、同步打包、离线构建与压测脚本
- `docs/`：架构图、帧所有权时序图与板端实测数据记录

## 阶段验收记录

### Day 1（2026-12-13）：RK3588 MPP H.264 硬件编码基线打通

- **运行环境**：Orange Pi 5 8GB（RK3588S, Ubuntu 22.04 aarch64, `Linux 5.10.0-1012-rockchip`），非 root 用户（`video` 组）直通 `/dev/mpp_service` 与 `/dev/dma_heap/system-dma32`。
- **关键实现**：`src/codec/mpp_h264_encoder.{hpp,cpp}`（RAII 封装，`MPP_BUFFER_TYPE_DMA_HEAP | MPP_BUFFER_FLAGS_CACHABLE | MPP_BUFFER_FLAGS_DMA32`，`1920x1080` NV12 对齐 `hor_stride=1920, ver_stride=1088`，CPU 写入前后显式 `mpp_buffer_sync_begin/end`）。
- **板端实测（90 帧 1080p@30fps 合成 NV12，CBR 4 Mbps，GOP=30）**：
  - 编码帧数：`90`（IDR 帧：`3`），码流大小 `68,750 bytes`；
  - 硬件编码延迟：`min=4.02 ms` / `avg=4.04 ms` / `P50=4.04 ms` / `P95=4.05 ms` / `P99=4.11 ms` / `max=4.54 ms`（编码单段理论吞吐 `247.24 fps`）；
  - 宿主机 `ffprobe` + `ffplay` 校验通过：`h264 (High), yuv420p, 1920x1080, nb_read_frames=90`，移动彩条与白块无错行绿边。

### Day 2（2026-12-13）：固定 DMA32 帧池 + 双分支有界队列与三组 A/B/C 拥塞对照

- **核心模块**：
  - `src/core/frame_pool.{hpp,cpp}`：开机预分配固定数量 DMA32 `MppBuffer` 帧槽，通过 `std::shared_ptr<FrameSlot>` 自定义删除器（持 `weak_ptr<FramePool>` 防析构悬空）实现双分支零拷贝共享与引用归零自动回收；
  - `src/core/bounded_queue.hpp`：录像支路采用 `PushWait` 保连续，推理支路采用 `PushDropOldest` 顶掉未消费旧帧（被顶出句柄移至锁外析构，避免与帧池锁嵌套）；
  - `src/day2_dual_branch_bench.cpp`：30fps 精准节拍（`clock_nanosleep TIMER_ABSTIME`）+ 真 RK3588 MPP 1080p 硬编 + 80ms 模拟慢推理 + 首尾行帧号水印撕裂检测。
- **板端三组同负载实测对照（1080p@30fps × 5s = 150 帧，慢推理注入 80 ms/帧）**：

| 实验配置 | 录像成帧数 | 帧池耗尽/错过 | 录像跳号 | 推理处理 / 顶旧帧 | 推理帧龄 P50 / P99 | 撕裂读 / 槽守恒 |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **A：单线程串行耦合** (`serial`) | 59 / 150 (`11.71 fps`) | 错过 90 帧 | 严重断帧 | 59 / 0 | `85.40 / 85.55 ms` | 0 / 守恒 |
| **B：错误双分支配大队列** (`pool=6, inf_q=5`) | 67 / 150 | **83 次帧池耗尽** | **82** | 62 / `dropped_old=0` | **`464.41 / 482.79 ms`** | 0 / 67=67 PASS |
| **C：正确双分支隔离** (`pool=6, rec_q=3, inf_q=1`) | **150 / 150** (`30 fps`) | **0** | **0** | 62 / `dropped_old=87` | **`97.04 / 113.94 ms`** | 0 / 150=150 PASS |

- **实证结论**：
  - 实验 B 证明“仅开多线程 + 固定帧池”不够：当 `inf_q_cap (5) + 1 (in-flight) == pool_size (6)` 时，慢推理占满全部帧槽导致采集侧 `TryAcquire` 饿死（录像掉帧 55%），同时 5 帧排队使推理帧龄飙至 `482.79 ms`（理论 `6 × 80 ms`）；
  - 实验 C 将推理队列限容至 `1`（`DropOldest`）后，推理支路槽位占用硬上限封死在 `2`（剩 `4` 槽供采集+录像），录像恢复 `150/150` 零跳号（端到端 `P99=5.96 ms`），推理帧龄 `P99` 下降 `76.4%` 至 `113.94 ms`（贴合理论下限 `80 + 33.3 = 113.3 ms`），零撕裂且帧池借还 `150=150` 守恒。


