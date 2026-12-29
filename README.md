# ohos-miro-dsu

在 **Redmi K80 Pro（miro / SM8750 / Adreno 830 / Android 17）** 上，用 DSU（动态系统）把 **OpenHarmony 用户态**跑起来的最小工程。

DSU 只换 `/system`，内核仍是 miro 原厂 6.6.30。因此本工程的原则是：

> **不碰内核，只用内核已经给的东西** —— `/dev/binder`、`/dev/ashmem`、`/dev/dri/card0`（dpu1）、`/dev/input/event*`。

## 已核实的静态事实

| 项 | 鸿蒙用户态（ohos-r359.erofs） | miro 内核（6.6.30 源码树） |
| --- | --- | --- |
| binder | 需要 `/dev/binder`（`libdbinder.z.so`） | `CONFIG_ANDROID_BINDER_IPC=y` `BINDERFS=y` |
| 共享内存 | 需要 `/dev/ashmem`（31 处引用） | `CONFIG_ASHMEM=y` |
| 文件系统 | 需要 `/dev/fuse` | `CONFIG_FUSE_FS=y` |
| 显示 | 无 hdf/devhost；`libcomposer → libdisplay_composer_hdi_impl_1.5 → libhdi` proxy | `DRM=y` + `drivers/gpu/drm/msm/disp/dpu1` |
| GPU | RS 自带 `libEGL/libGLESv3/libvulkan` 后端 | `drivers/gpu/drm/msm/adreno`；**全树无 kgsl** |
| 触摸 | 无 `/dev/input` 引用 → 需直读 evdev | evdev 通用 |

两个关键结论：

1. **显示必须自己写一个「显示 HDI 服务」直连 DRM/KMS**，不能再指望 HDF。这正是 `probe/drm_probe` 要验证的第一步。
2. **不能用 K40S 那套「厂商 EGL + kgsl」**：miro 内核没有 kgsl。miro 的正解是 DRM render node + Mesa Turnip（iGSI 已在 Adreno 830 上跑通 Turnip），OH 的 RS 自带 Vulkan 后端。

## 目录

```
probe/drm_probe.c         DRM/KMS 探测 + 上屏色块测试（不依赖 libdrm，纯 ioctl）
preflight/check_system.py 鸿蒙 system 镜像离线预检：关键进程/库 + 内核接口引用 + DT_NEEDED 闭包
.github/workflows/build.yml CI 交叉编译 aarch64 静态二进制，产物为 artifact
```

## 编译

CI（推荐）：push 后到 Actions 下载 artifact `drm_probe-aarch64`。

本地：

```bash
PATH=<交叉工具链>/bin:$PATH make
```

手工等价命令：

```bash
aarch64-linux-gnu-gcc -O2 -static -Iinclude -o out/drm_probe probe/drm_probe.c
```

## 用法（进 DSU 的鸿蒙 system 里跑）

```bash
drm_probe --list                        # 只枚举，不写屏
drm_probe --card 0 --mode 1920x1080     # 分配 dumb buffer 并 SETCRTC，画色块 3 秒
drm_probe --card 0 --dump /data/local/tmp/drm.txt
```

注意：`SETCRTC` 需要 **DRM master**，也就是必须由以 root 启动的进程执行（DSU 里我们的 init 就是 PID 1，满足）。输出统一为 `PASS/INFO/FAIL` 行，最后一行 `RESULT <失败数>`，方便脚本判成败。

## 预检

```bash
python3 preflight/check_system.py <解包后的 system 目录> --json out/preflight.json
```

检查：

- 关键进程是否齐（`init`、`samgr`、`hilogd`、`render_service`、`appspawn`）；
- 每个 ELF 的 DT_NEEDED 是否在镜像内闭合（缺库 = 起不来）；
- 被引用的 `/dev/*` 是否落在 miro 内核已知能力内，清单外的逐条 WARN 报出。

对 `ohos-r359.erofs` 的实测结果（563 个 ELF / 531 个库名）：DT_NEEDED **全部闭合**；缺 `system/bin/init`（该版镜像的 init 在 ramdisk 里）；`/dev` 引用 37 种，超出 miro 能力的是 `hisi_perf_ctrl`、`ffts_sched`、`dma_reclaim`、`fbex_cmd`、`fbex_uece`、`ttyC` 等华为私有节点——这些库打不开设备时通常降级，不会直接崩，但要盯 hilog。

## 路线

| 阶段 | 内容 | 状态 |
| --- | --- | --- |
| L0 | OH init + samgr + hilogd 在 miro 内核上起来（无屏） | 待做 |
| L0.5 | 显示 HDI 服务直连 dpu1 出画面 | `drm_probe` 为第一步 |
| L1 | ArkUI 首帧（RS 走 Vulkan/Turnip） | 待做 |
| L2 | 触摸直读 evdev | 待做 |
| L3 | 音频 | 待做 |
