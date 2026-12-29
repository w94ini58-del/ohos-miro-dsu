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

1. **显示必须自己写一个「显示 HDI 服务」直连 DRM/KMS**，不能再指望 HDF。`probe/drm_probe` 就是这一步的验证器。
2. **不能用 K40S 那套「厂商 EGL + kgsl」**：miro 内核没有 kgsl。miro 的正解是 DRM render node + Mesa Turnip（iGSI 已在 Adreno 830 上跑通 Turnip），OH 的 RS 自带 Vulkan 后端。

## 目录

```
probe/env_probe.c         一条命令验完 binder/ashmem/drm/evdev/fuse/dmabuf heap（进 DSU 先跑这个）
probe/drm_probe.c         DRM/KMS 探测 + SETCRTC 上屏色块（不依赖 libdrm，纯 ioctl）
preflight/check_system.py 鸿蒙 system 镜像离线预检：关键进程/库 + 内核接口引用 + DT_NEEDED 闭包
tools/oh-ns-launch.c      给鸿蒙 rootfs 开 PID/mount namespace，在里面以 PID 1 exec 它的 init
tools/mk-dsu-system.sh    把鸿蒙 rootfs 打成 DSU 能吃的 /system ext4 镜像
.github/workflows/build.yml CI 交叉编译 aarch64 静态二进制，产物为 artifact
```

## 编译

CI（推荐）：push 后到 Actions 下载 artifact `probe-aarch64`。

本地：

```bash
PATH=<交叉工具链>/bin:$PATH make     # 产出 out/drm_probe、out/env_probe、out/oh-ns-launch
```

## 用法

**先跑环境探针**（几分钟内就知道这台机器到底能不能承载鸿蒙用户态）：

```bash
adb push out/env_probe /data/local/tmp/ && adb shell /data/local/tmp/env_probe
env_probe --quiet          # 只打印 FAIL
```

判读：`/dev/binder` 的 `protocol_version`（AOSP 是 8）、`/dev/ashmem` 能否 `SET_SIZE`、`/dev/dri/card0` 能否 `GETRESOURCES`、`/dev/input` 里有没有触摸节点。任一项 FAIL 就不用往下走。

**再跑显示探针**（需要 root：`SETCRTC` 要 DRM master）：

```bash
drm_probe --list                        # 只枚举，不写屏
drm_probe --card 0 --mode 1920x1080     # 分配 dumb buffer 并 SETCRTC，画色块 3 秒
```

输出统一 `PASS/INFO/FAIL` 行，最后一行 `RESULT <失败数>`，方便脚本判成败；退出前会把原 CRTC 状态还原。

## 预检

```bash
python3 preflight/check_system.py <解包后的 system 目录> --json out/preflight.json
```

对 `ohos-r359.erofs` 的实测结果（563 个 ELF / 531 个库名）：DT_NEEDED **全部闭合**；缺 `system/bin/init`（该版镜像的 init 在 ramdisk 里，做 DSU 必须补进 `/system/bin`）；`/dev` 引用 37 种，超出 miro 能力的是 `hisi_perf_ctrl`、`ffts_sched`、`dma_reclaim`、`fbex_cmd`、`fbex_uece`、`ttyC` 等华为私有节点。其中 `ffts_sched` 最要紧：`libffrt` 在用它，而 `samgr` 依赖 `libffrt`。

## init 执行链取证：为什么不能把鸿蒙 init 放进 /system/bin

从真机将要跑的那份 Android init 二进制（iGSI `/system/bin/init`，2.6 MB）里直接取到的字符串：

```
selinux_setup        second_stage        subcontext        ueventd
/system/bin/init     /system/etc/selinux/plat_sepolicy.cil
                     /vendor/etc/selinux/plat_sepolicy_vers.txt
                     restorecon failed of /system/bin/init
```

对应 AOSP 的链路是：

```
/init（ramdisk，first stage）
  → execv("/system/bin/init", "selinux_setup")
      → 读 /system/etc/selinux 策略、setenforce
  → execv("/system/bin/init", "second_stage")   ← 在这里解析 init.rc
```

结论：**`/system/bin/init` 必须是认得 `selinux_setup` / `second_stage` 这两个阶段参数的 Android init**。把鸿蒙 init 直接顶到这个位置，它会被当成「selinux_setup 阶段」调用，参数和语义全错，走不到鸿蒙自己的 init.cfg。所以「换掉 /system 让鸿蒙当根系统」这条路，要么写 Android init 的替身壳，要么不进 /system。

## 当前采用：宿主不动，鸿蒙进 namespace（`tools/oh-ns-launch`）

宿主用一份能在这台机子上真起来的 Android system（iGSI：test-keys + permissive，SELinux 不拦），鸿蒙 rootfs 放 `/data/ohos`，用 `oh-ns-launch` 给它开 PID/mount namespace：

```bash
oh-ns-launch /data/ohos                    # 默认启动 /system/bin/init
oh-ns-launch /data/ohos /system/bin/init --log
```

做的事：`unshare(CLONE_NEWNS|NEWPID|NEWIPC|NEWUTS)` → 把宿主 `/dev` `/sys` bind 进去、新挂 `/proc`、tmpfs `/tmp` → `chroot(/data/ohos)` → `execv("/system/bin/init")`。

好处：

- 鸿蒙 init 在自己的 PID namespace 里就是 **PID 1**，孤儿进程回收、`SIGCHLD` 语义正常，不需要去抢宿主 PID 1
- `/dev/binder`、`/dev/dma_heap`、`/dev/dri/*` 都是宿主内核给的真节点，直接可见
- 宿主分区一个字节都没改，重启即回安卓；迭代成本 = 一次 adb push
- 鸿蒙 rootfs 保持原样（`/system`、`/vendor`、`/lib64` 符号链接布局都不动），不用扁平化

## DSU system 镜像工具（备选路线）

```bash
bash tools/mk-dsu-system.sh <解包的 ohos rootfs> <iGSI.img> <输出.img>
```

四步：把 `rootfs/system/*` 扁平化到镜像根 → 从 iGSI 的 `/system/etc/selinux` 取 Android 兼容策略（`plat_sepolicy.cil` 等）并列放进去 → `chown 0:0`（需要免密 sudo，`mke2fs -E root_owner` 在 e2fsprogs 1.46 不存在）→ `mke2fs -d` 打 ext4，再 `e2fsck -fn` + `debugfs stat` 抽查属主。

产出实测：3.1 G，`/bin/init` 851904 B 0:0、`/etc/init.cfg` 10553 B 0:0、`/etc/selinux/plat_sepolicy.cil` 3441569 B 0:0。**镜像本身没做过上机验证**，而且按上面的执行链结论，这条路还需要一个 Android init 壳才走得通。

## 路线

| 阶段 | 内容 | 状态 |
| --- | --- | --- |
| L0 | OH init + samgr + hilogd 在 miro 内核上起来（无屏） | `oh-ns-launch` + `/data/ohos`，待上机 |
| L0.5 | 显示 HDI 服务直连 dpu1 出画面 | `drm_probe` 为第一步 |
| L1 | ArkUI 首帧（RS 走 Vulkan/Turnip） | 待做 |
| L2 | 触摸直读 evdev | 待做 |
| L3 | 音频 | 待做 |
