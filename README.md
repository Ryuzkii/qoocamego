# QooCam EGO 自包含固件与救砖工程

本仓库包含 QooCam EGO `v3.0.17` 的完整开发源码、官方基线固件、交叉编译环境、成品修改版固件，以及一套可直接制作成 SD 卡的免拆机救砖文件。

## 成品位置

| 路径 | 内容 |
| --- | --- |
| `firmware/update_debug_v3.0.17.6.ego` | 可直接用于相机升级的修改版固件 |
| `firmware/libegomod_eagle.so` | ARMv7 预览、对焦、缩放与分辨率菜单模块 |
| `firmware/libegomod_cardv.so` | ARMv7 录像、UVC 与省电模块 |
| `firmware/SHA256SUMS` | 成品固件与动态库校验值 |
| `rescue/sd-files/` | 完整救砖 SD 卡根目录文件 |
| `rescue/prepare_sd.sh` | 自动格式化、写入并回读校验 SD 卡 |
| `rescue/README.md` | 救砖卡制作与实机操作说明 |
| `vendor/update_v3.0.17.ego` | 未修改的官方 v3.0.17 基线固件 |
| `docs/postmortem.md` | 第二次构建变砖根因与防回归措施 |

## 已实现功能

1. 手动对焦无级调节，范围为 `80 mm` 到 `5000 mm`，使用光学屈光度曲线。
2. 拍摄预览支持双指放大、缩小和拖动，最高 `4x`。
3. 相册预览支持双指放大、缩小和拖动，最高 `8x`。
4. 设置菜单新增录像分辨率和帧率预设。
   - 原厂默认，`3840x1080 @ 60fps`
   - `1080P 60`
   - `1080P 30`
   - `720P 120`，`2560x720 @ 120fps`
   - `720P 60`
   - `540P 120`，`1920x540 @ 120fps`
   - `360P 120`，`1280x360 @ 120fps`
5. UVC 网络摄像头支持多种分辨率和帧率。
   - `3840x1080`
   - `2560x720`
   - `1920x540`
   - `1280x360`
   - 支持 `30`、`60`、`120fps`
   - 通过标准 UVC Camera Terminal 的 Focus Absolute 暴露 `V4L2_CID_FOCUS_ABSOLUTE`，范围为 `80` 到 `5000 mm`，每步 `1 mm`，并同步驱动左右 VCM
   - 主机端可直接用 `v4l2-ctl -d /dev/video4 --list-ctrls` 查看，并通过 `v4l2-ctl -d /dev/video4 --set-ctrl focus_absolute=300` 调节
6. 修复 USB gadget 绑定状态误判，并在切换 MJPEG/H.264 时完整重建 UVC configfs。
7. 增加待机省电逻辑，包括 IMU、音频、传感器帧率、背光和 CPU 动态调节。
8. UVC 结束后自动恢复普通预览，避免 120fps 的 mode 6 管线残留在 USB 空闲状态。
9. 重构 `eagle` 定时刷新与重绘路径，降低主线程空闲占用。
   - RTC 日期范围保护从每 `500 ms` 检查一次降为每 `60 s` 一次，首次检查仍正常执行。
   - 电池与存储轮询从每 `500 ms` 一次降为每 `2 s` 一次。
   - 顶栏电池状态未变化时，跳过 `setProperty()` 和 `QWidget::update()`，避免无效重绘。
   - 实机热加载对比中，`eagle` 主线程空闲占用由约 `7.8%` 单核降至约 `0.4%` 单核。

## 本次提交产物的 SHA-256

最终数值以 `firmware/SHA256SUMS` 与 `rescue/sd-files/SHA256SUMS` 为准。

```text
01d110a6d4ad3ae39e4d066299d9b2618755044d6fc3633370f4a58ac40eb2df  firmware/update_debug_v3.0.17.6.ego
5e0899dadbc19c1731cdb320a8fcaf15d3a3a38dc8a07b38997e9274d9994fa8  rescue/sd-files/SigmastarUpgradeSD.bin
2a7e27c643df31dcd76e243008fc9845a1fc68a8f6d54fa0fdd1646228f42d26  rescue/sd-files/UBOOT
```

## customer 卷容量

原厂 `custom` 镜像使用 `403` 个 LEB。修改版固件通过 `mkfs.ubifs -x lzo -j 4MiB` 保持全部 LZO 压缩，并把镜像同样控制在 `403` 个 LEB，大小为 `51171328` 字节。

救砖脚本按原厂行为把 `ubi2/customer` 卷重建为 `51171328` 字节，也就是 `403` 个 LEB。修改版固件不需要扩容 `customer` 卷，也不再改变救砖脚本的卷大小。

## 制作救砖卡

准备一张无重要数据的 SD 卡。以下命令会清空整张卡，并只对明确指定的 SD 或 USB 块设备生效。

`bash
sudo ./rescue/prepare_sd.sh --yes /dev/sdX
`

脚本会完成以下操作。

1. 校验 `rescue/sd-files` 内全部文件的 SHA-256。
2. 写入 MBR 分区表，把第一分区设置为可启动标志 `0x80` 和 FAT32 类型 `0x0c`。
3. 格式化 FAT32 分区，卷标为 `EGORECOVER`。
4. 复制全部救砖文件，并再次从卡上回读校验。

也可以手工制作。分区必须是 MBR 活动 FAT32 分区，类型 `0x0c`，启动标志必须是 `0x80`。把 `rescue/sd-files/` 中所有文件复制到卡根目录即可。详细步骤见 [rescue/README.md](rescue/README.md)。

## 救砖操作

1. 长按相机电源键约 10 秒，确认屏幕完全熄灭，并断开 USB。
2. 插入制作好的救砖卡，短按电源键开机。
3. 屏幕会显示进度条。U-Boot 阶段完成后会进入诊断 Linux，继续写入 `ubi2/customer`。
4. 等待相机自动关机。整个过程可能需要 5 到 10 分钟，期间不要拔卡或断电。
5. 自动关机后取出 SD 卡，不插卡正常开机。
6. 重新把卡插入电脑，检查根目录的 `RESCUE-LOG.TXT` 是否包含 `RESCUE_STATUS=PASS`。

救砖包只写入以下 NAND 区域。

- `ENV0`，把 `bootcmd` 的 rootfs 读取长度从 `0x600000` 修正为 `0x700000`。
- `rootfs`，写入零填充到完整 7 MiB 的原厂 initramfs。
- `ubi2/customer`，按原厂行为重建 403 LEB 卷并写入原厂 `custom` 镜像。

救砖包不会写入 `UBOOT0`、`UBOOT1`、`KERNEL`、`ubi0` 或 `ubi1`。

## 安装修改版固件

1. 相机可正常开机，`ubi2/customer` 卷为 `403` 个 LEB。若相机曾被错误固件或恢复脚本损坏，应先完成上面的救砖流程。
2. 把 `firmware/update_debug_v3.0.17.6.ego` 复制到相机可读取的存储卡根目录。
3. 使用相机原有升级入口开始升级，过程中保持供电，不要拔卡。
4. 升级完成后，相机应正常进入系统。设置菜单应出现录像分辨率与帧率选项，支持预览和相册双指缩放，并支持无级手动对焦。

## SD 卡根目录开关

以下文件均为空文件，放在 SD 卡根目录即可生效。

| 文件名 | 作用 |
| --- | --- |
| `egomod_disable` | 绕过全部修改，以原厂模式启动 |
| `egomod_nodiag` | 关闭后台诊断日志 |
| `egomod_usb_normal` | 保持正常 USB 与 UVC 模式，关闭 RNDIS 调试网卡 |

## 从源码重建

构建只需要 Linux、Docker 和 Bash。编译器、ARM binutils、相机 glibc 匹配测试环境、UBI 工具、Python `ubi_reader` 与 QEMU 都已在 `docker/Dockerfile` 中声明。

`bash
./scripts/build.sh
`

完整构建会执行以下检查。

1. 校验官方 `vendor/update_v3.0.17.ego` 的 SHA-256 与四个分区 CRC32。
2. 以 root 运行 `ubireader_extract_files -k` 解包原厂 `custom`，保留原始权限。
3. 使用相机 rootfs 内的 glibc 2.30 库交叉编译两个 ARMv7 动态库。
4. 检查动态库所需 GLIBC 版本不得高于 2.30。
5. 在 ARMv7 QEMU 中运行 Thumb-2 Hook、屈光度曲线与 `dlopen(RTLD_NOW)` 测试。
6. 使用 `-x lzo -j 4MiB` 打包 403 LEB 的修改版 `custom` UBIFS，并生成 SODK 固件。
7. 校验 `cardv` 与 `eagle` 中 Hook 目标符号地址和固定 Thumb thunk 字节。
8. 从最终 `.ego` 反向提取 `custom`，逐个比较全部 211 个条目的类型、权限、大小、哈希和符号链接目标。
9. 生成并校验单次完成的 SD 救砖包、U-Boot、ENV0、7 MiB rootfs、原厂 custom 和全部校验文件。

`/data/egomod.conf` 还可微调 `eagle_date_check_ms`、`eagle_battery_poll_ms` 和 `eagle_battery_dedupe`。默认值分别为 `60000`、`2000` 和 `1`。

## 仓库结构

`text
.
├── deploy/                  运行配置与诊断脚本
├── docker/                  固定依赖的交叉编译容器
├── docs/                    事故复盘与维护说明
├── firmware/                可直接使用的修改版固件与动态库
├── rescue/                  救砖卡文件、制作脚本和操作说明
├── scripts/                 提取、构建、打包、校验与救砖生成脚本
├── src/                     全部 C 源码与 SigmaStar ABI 头文件
├── tests/                   ARMv7 QEMU 单元测试
└── vendor/                  官方 v3.0.17 基线固件
`

## 变砖根因与防回归

第二次构建时，解包命令漏掉了 `-k`，导致原厂 `/customer/start.sh`、`kandao_init.sh`、`eagle` 和 `cardv` 的可执行权限丢失。重启后 Linux 无法执行 `/customer/start.sh`，屏幕停在 Logo。

现在构建流程强制以 root 使用 `-k`，并在打包前后逐项比较完整权限清单。详细调查经过见 [docs/postmortem.md](docs/postmortem.md)。
