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

