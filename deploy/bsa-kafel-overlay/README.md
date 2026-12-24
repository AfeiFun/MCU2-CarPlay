# 蓝牙沙箱补丁（仅无线 CarPlay 需要）

无线 CarPlay 要先通过蓝牙和 iPhone 握手，再切到 Wi-Fi。车机的蓝牙服务 `bsa_server` 支持所需的数据通道，但原厂沙箱规则 `/etc/kafel/bsa_server.kafel` 没有放行建立该通道要用的两个系统调用，所以握手无法进行。

`bsa-dg-overlay.sh` 在车上读取原厂规则，生成一份补丁副本，临时盖在原文件上，然后重启蓝牙服务。**`bsa_server` 程序本身不会被修改。**

## 改了什么

只有两处：

```diff
-fcntl { cmd == F_GETFD || cmd == F_SETFL },
+fcntl { cmd == F_GETFD || cmd == F_SETFL || cmd == F_GETFL },
+dup,
```

本仓库不附带原厂规则全文，补丁总是由车上的原文件现场生成。

## 什么时候运行

不需要手动运行。在“投屏设置 → 连接方式”选了“优先有线”后，`carplayd` 首次使用蓝牙前会自动执行 `apply`。保持“仅有线”就不会执行。

## 使用前要知道的问题

- **降低了防护**：在补丁生效期间，`bsa_server` 的沙箱比原厂宽松。
- **蓝牙会断开一次**：应用和撤销都会重启 `bsa_server`，正在进行的通话或蓝牙音乐可能中断。请停车后再首次开启无线。
- **切回“仅有线”不会自动撤销**：需要运行 `revert`，或重启车机。
- **没有自动回滚**：补丁在应用前会做编译检查，不通过就不应用；但如果应用后 `bsa_server` 起不来，车机蓝牙会一直不可用，直到运行 `revert` 或重启车机。
- **固件可能不兼容**：只在一个固件版本上验证过。原厂规则的写法变了，脚本会报错退出，无线不可用。

## 手动命令

在车机上以 root 运行：

```sh
cd /home/thirdparty/carplay/scripts
sh bsa-dg-overlay.sh status    # 是否生效
sh bsa-dg-overlay.sh revert    # 撤销补丁，恢复原厂规则
sh bsa-dg-overlay.sh apply     # 手动应用
sh bsa-dg-overlay.sh verify    # 用 strace 检查 F_GETFL 是否放行
```

撤销前请先把连接方式改回“仅有线”或停止 `carplayd`，否则正在使用的无线连接会中断。

## 原理

- 根分区是只读 squashfs。脚本用 `mount --bind` 覆盖文件路径，不写入磁盘上的系统分区。
- `minijail0` 在 `bsa_server` 启动时按路径读取规则，所以重启该服务后补丁生效。
- 这份规则只有 `bsa_server` 使用，不影响其他服务。
- 副本放在内存文件系统 `/run`，重启车机后消失。
