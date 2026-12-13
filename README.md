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
