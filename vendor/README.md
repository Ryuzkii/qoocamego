# 官方基线固件

`update_v3.0.17.ego` 是 QooCam EGO 官方 v3.0.17 固件，未做任何修改。

SHA-256

`text
b090e6d24a623b83ddf8821a09f8a876d1038a12ff64ca70f2ddbf6e3ca44ea1  update_v3.0.17.ego
`

四个内部分区的原始校验值。

| 分区 | 偏移 | 大小 | CRC32 | SHA-256 |
| --- | --- | --- | --- | --- |
| `u-boot` | `0x4a0` | `0x3e69c` | `0xa4bb70bb` | `c3ec318fc0c4dc990edb20b68614fb7c80a3fd56fdfac1fa981a4d30895330a7` |
| `kernel` | `0x3eb3c` | `0x24f6a4` | `0x79e04a74` | `306c9f982508c09f34a175272670314c3ba0eb1563f4103f50d372fb679deb37` |
| `rootfs` | `0x28e1e0` | `0x59124c` | `0xd3c0ced8` | `d213d0b5f5a2600efa11456f1a9135abe1af984d40d65529ed5b8f1e62d3f80c` |
| `custom` | `0x81f42c` | `0x30cd000` | `0xcba4c65e` | `94ad08b5fc2de371b551fad306a82b4b055a4035b4d23b35a1dea8bbc9b3daca` |

构建脚本每次都会重新校验该基线和全部四个分区。
