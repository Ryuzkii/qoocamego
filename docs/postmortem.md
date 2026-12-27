# 第二次固件构建变砖复盘

## 结论

第一次构建的固件可以正常启动。第二次为了重新发布而重建固件时，解包原厂 `custom` UBIFS 的命令没有加 `-k`，导致原厂已有文件全部按默认权限 `0644` 写出。

打包脚本只给新增和修改的文件显式执行了 `chmod`，没有恢复原厂已有的可执行文件权限。最终固件中的 `/customer/start.sh`、`/customer/kandao_init.sh`、`/customer/bin/eagle` 和 `/customer/bin/cardv` 都失去了执行权限。

相机启动到 `/bootconfig/demo.sh` 后调用 `/customer/start.sh`，因为权限不足失败。后续 UI、USB 调试、Wi-Fi 和录像程序都没有启动，屏幕停在 Logo。

## 为什么第一次构建没有问题

第一次构建使用 Antigravity 会话内自定义的 UBIFS 解析器解包。该解析器写出普通文件时执行了 `chmod(mode & 0o777)`，因此保留了原厂权限。

原厂镜像中的关键权限为以下数值。

| 文件 | 权限 |
| --- | --- |
| `start.sh` | `755` |
| `kandao_init.sh` | `755` |
| `bin/eagle` | `775` |
| `bin/cardv` | `775` |
| `bin/kd_configable_startup.sh` | `775` |
| `bin/eagle_usb.sh` | `775` |

## 为什么打包后检查没有发现

第二次构建执行了以下解包命令。

`bash
ubireader_extract_files -o /fw/custom /fw/custom.bin
`

当时用于复查权限的另一条解包命令同样漏掉了 `-k`。工具会把解包结果重新写成 `0644`，所以复查时看到的是再次剥掉权限后的结果，不能反推出原始镜像中的 mode。

另外，SODK 头 CRC、四个分区 CRC 和 UBIFS 结构都有效。原打包脚本只检查了分区 CRC 和文件哈希，没有从最终 `.ego` 反解并检查 inode mode，因此错误固件通过了当时的结构检查。

## 故障恢复过程中确认的额外 NAND 状态

相机实际 NAND 转储进一步确认，修复不能只替换 `custom`。

- `rootfs` 的有效原厂数据为 `0x59124c` 字节，后部需要补零到完整 `0x700000` 窗口。
- 实际 ENV0 的 `bootcmd` 用 `0x600000` 读取 rootfs，需要改为 `0x700000`。
- 旧版恢复脚本重建的 `ubi2/customer` 卷为原厂 403 个 LEB。默认参数打包的修改版镜像一度达到 404 个 LEB，现在构建时使用 `mkfs.ubifs -x lzo -j 4MiB` 把镜像压回 403 个 LEB。

原厂 `UBOOT0`、`UBOOT1`、`KERNEL` 和 `ubi1` 均保持完整。

## 现在的防回归措施

1. Docker 内以 root 运行 `ubireader_extract_files -k`，并立即断言关键原厂权限。
2. 打包前记录原厂 `custom` 的完整条目类型、mode、符号链接目标和内容哈希。
3. 修改 `kandao_init.sh`、`eagle_usb.sh` 与 `rcInsDriver.sh` 后，断言所有原厂条目的权限和类型均未变化。
4. 为最终 `custom` 生成完整清单，包含 211 个条目。
5. 构建完成后从最终 `.ego` 重新提取 `custom`，再逐项比较清单，任何权限或哈希变化都会使构建失败。
6. 修改版和救砖包都使用原厂 403 个 LEB，构建会在镜像超过 403 个 LEB 时直接失败。
7. 救砖包把 `customer` 卷设置为 403 个 LEB，并在相机内再次验证关键文件权限和 SHA-256。
