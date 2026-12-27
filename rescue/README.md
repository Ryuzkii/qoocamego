# QooCam EGO 免拆机救砖卡

本目录提供一套可直接复制到 SD 卡根目录的救砖文件，以及自动制作卡片的脚本。救砖卡会修复本工程排查和恢复过程中确认的三种故障。

- NAND `rootfs` 尾部没有零填充，而内核会扫描完整 7 MiB initrd 窗口。
- NAND `ENV0` 的 `bootcmd` 只读取 6 MiB rootfs。
- `ubi2` 中的 `customer` 卷缺失或损坏，需要按原厂行为恢复为 403 个 LEB。

整个救砖过程不需要拆机，不需要 UART，也不需要联系厂家。

## 文件说明

| 文件 | 用途 |
| --- | --- |
| `sd-files/UBOOT` | 将启动流程直接转到 `sdstar` 的 U-Boot 镜像 |
| `sd-files/update.eagle` | 相机实际 ENV 中 `SdUpgradeImage` 指向的恢复包 |
| `sd-files/SigmastarUpgradeSD.bin` | 默认恢复包名称，也是主文件名的兼容副本 |
| `sd-files/CUSTOM.BIN` | 官方 v3.0.17 `custom` UBIFS 镜像 |
| `sd-files/ROOTFS700.BIN` | 原厂 rootfs 加零填充到完整 7 MiB |
| `sd-files/ENV0NEW.BIN` | 修正 rootfs 读取长度后的 128 KiB ENV 镜像 |
| `sd-files/SHA256SUMS` | 复制到卡上的文件校验值 |
| `recovery-script.txt` | 恢复包开头的 U-Boot 命令脚本，供人工核对 |

其余同内容的文件名是为了兼容不同启动路径和原厂脚本中的删除列表。

## 制作 SD 卡

准备一张无重要数据的 SD 卡，并先卸载它。以下操作会清空整张卡。

`bash
sudo ./rescue/prepare_sd.sh --yes /dev/sdX
`

把 `/dev/sdX` 换成实际的整卡设备名，不要写成分区名。脚本会拒绝 NVMe、loop 设备、已挂载设备和过小的卡。

如果手工制作，卡必须满足以下条件。

1. MBR 分区表。
2. 第一分区为 FAT32，类型 `0x0c`。
3. 第一分区启动标志为 `0x80`。
4. 把 `rescue/sd-files` 中的全部文件放在 FAT32 分区根目录。
5. 在卡根目录执行 `sha256sum -c SHA256SUMS` 并通过。

启动标志不能写成 `0x01`，也不能使用 exFAT。早期实测中不正确的启动标志会导致启动器静默跳过卡。

## 实机操作

1. 长按相机电源键约 10 秒，确认屏幕完全熄灭。
2. 拔掉相机 USB 线，把救砖卡完全插入相机。
3. 短按电源键开机。
4. 屏幕应出现进度条。U-Boot 先写入 7 MiB rootfs 和 ENV0，然后加载诊断内核与 initramfs。
5. initramfs 会验证 rootfs 与 ENV0 回读，随后按原厂行为重建 `ubi2/customer` 为 `51171328` 字节并写入官方 `custom` 镜像。
6. 整个过程可能需要 5 到 10 分钟。期间不要断电，不要拔卡，直到相机自动关机。
7. 相机关机后取出卡，再执行一次不插卡开机。相机应进入正常系统。

## 成功判定

把卡插回电脑，读取根目录的 `RESCUE-LOG.TXT`。成功时至少应满足以下条件。

- 文件中包含 `RESCUE_STATUS=PASS`。
- `cmp ENV0 rc=0`。
- `cmp ROOTFS rc=0`。
- `customer_bytes=51171328`。
- `start.sh` 与 `kandao_init.sh` 权限为 `755`。
- `eagle`、`cardv`、`kd_configable_startup.sh` 权限为 `775`。
- 四个关键文件的 SHA-256 与本卡 `CUSTOM.BIN` 中官方文件一致。

卡根目录还会生成 `VERIFY-ENV0.BIN` 和 `VERIFY-ROOTFS.BIN`。在电脑上比较时，它们应与 `ENV0NEW.BIN` 和 `ROOTFS700.BIN` 逐字节相同。

## 失败时

如果仍停在 Logo，先把卡插回电脑并保存 `RESCUE-LOG.TXT`、`VERIFY-ENV0.BIN` 和 `VERIFY-ROOTFS.BIN`。救砖包已经删除卡根目录的 `UBOOT` 和恢复包文件，防止下次开机重复刷写。需要重试时，重新运行 `rescue/prepare_sd.sh` 或重新复制全部 `sd-files` 文件。

## 写入范围与安全边界

救砖包写入以下位置。

- NAND `0x380000` 的 128 KiB `ENV0`。
- NAND `0xdc0000` 的 7 MiB `rootfs`。
- `ubi2` 中编号 0 的 `customer` 卷。

救砖包不会写入 `UBOOT0`、`UBOOT1`、`KERNEL`、`ubi0` 或 `ubi1`。

## 与修改版固件的关系

原厂 `custom` 镜像和修改版固件都使用 403 个 LEB。本救砖包保持原厂行为，把 `customer` 卷重建为 `403` 个 LEB，容量为 `51171328` 字节。

完成救砖并正常开机后，可以安装 `firmware/update_debug_v3.0.17.6.ego`。该固件的 `custom` 镜像使用相同的 403 个 LEB，不需要扩大 `customer` 卷。

## 验证依据

U-Boot 阶段使用与 v14 实机成功版本相同的 rootfs、ENV0、内核加载地址和 initramfs 窗口。initramfs 阶段使用与 v15 实机成功版本相同的 UBI 节点创建、卷更新和回读校验方法。

本仓库把两个阶段合并为一次操作，并保持原厂 403 LEB 的 `customer` 卷大小。组合包已通过离线结构、权限、校验和与启动脚本校验。由于组合包尚未再次写入本机相机，首次使用前请完整保留 `RESCUE-LOG.TXT` 与回读文件。
