# MCU2-CarPlay

在 Tesla Model 3 的 Intel MCU2 车机上直接运行的 CarPlay 接收端。iPhone 插上车内 USB 口即可使用，不需要外接盒子，也不经过浏览器；另有可选的无线连接。

[English summary](#english-summary)

| 等待页 | 投屏设置 |
|---|---|
| ![等待页](assets/screenshots/waiting.png) | ![投屏设置](assets/screenshots/settings.png) |

> [!WARNING]
> 这是个人实验项目，与 Apple、Tesla 无关，未经任何认证。它以 root 身份运行在车机上，可能影响中控、蓝牙和音频，也可能影响保修。请只在停车时安装和调试，风险自负。

## 开始之前

缺少任何一项都无法使用：

1. **Intel MCU2 车机**，并且**已经有 root 权限和 SSH 登录**。本项目不提供获取 root 的方法。
2. **MFi 证书和私钥**，需要自备，见[下文](#mfi-证书)。
3. 一台 **Ubuntu 24.04 x86_64** 电脑，用于编译和安装。

目前只在以下环境验证过，其他车型、固件和地区未知：

| 项目 | 版本 |
|---|---|
| 车机 | Tesla Model 3，MCU2（Intel Atom A3950） |
| 固件 | 中国区 `2026.26.200.11` |
| 车机运行库 | glibc 2.41、FFmpeg 6（libavcodec 60） |

菜单图标目前只在中国区显示。其他地区需要修改 `webapp/tesla.carplay/webapp.json` 里的 `regions`，未经测试。车机升级固件后，本程序可能失效。

## 功能

- 有线 CarPlay（默认），以及可选的无线 CarPlay（实验性）
- H.264 / H.265 硬件解码，最高 60 帧，支持卡片和最大化显示
- 触控、音乐、通话和 Siri 麦克风
- 左侧原厂媒体卡片显示歌名和封面，方向盘可切歌
- 车机应用菜单中的独立图标，以及中文设置界面

## 安装

### 1. 编译

```bash
sudo apt install build-essential cmake pkg-config rsync openssh-client \
  libssl-dev libasound2-dev libopus-dev libavcodec-dev libavutil-dev libswresample-dev \
  libva-dev libx11-dev libxext-dev libegl-dev libgles-dev libfreetype-dev fonts-noto-cjk

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure   # 可选，不需要证书和车机
```

程序动态链接车机自带的库，因此编译环境的 FFmpeg 主版本要与车机一致（6.x），glibc 不能比车机新。不要加 `-march=native`。

### 2. 放入 MFi 证书 <a id="mfi-证书"></a>

iPhone 只连接能出示有效 MFi 配件证书、并能用对应私钥签名的设备。把两个文件放到仓库根目录下：

```text
identity/offline-mfi/certificate.p7b   # 配件证书（DER）
identity/offline-mfi/identity.pk8      # 对应的 EC P-256 私钥（PKCS#8）
```

**本仓库不附带证书，也不分发证书。** 文件名、格式和目录都与 [DashPlay](https://github.com/yizhixiaoheigou/DashPlay) 相同：如果你已经在用 DashPlay，把它的 `identity/offline-mfi/` 目录复制过来即可。DashPlay 仓库本身同样不包含证书，关于证书的说明请看它的 README。

缺少证书时，安装脚本和主程序都会直接报错退出。`identity/` 已加入 `.gitignore`，请不要提交或公开私钥。

### 3. 传到车机

```bash
./deploy/install-to-car.sh root@<车机地址>
```

需要 SSH 密钥登录。也可以填 `~/.ssh/config` 里的主机名。脚本把主程序、证书、图标和车机端脚本传到 `/home/thirdparty/carplay/`，校验后替换旧版本，**不会启动任何东西**。车机走移动网络、速度很慢时，可以限速避免断线，例如 `BWLIMIT=40`（KB/s）。

### 4. 启动

在车机上以 root 运行：

```sh
sh /home/thirdparty/carplay/scripts/start-carplay.sh
```

首次启动会自动把 CarPlay 图标注册到应用菜单，**中控屏会黑屏约 10 秒**，请停车操作。然后：

1. 在车机应用菜单打开 CarPlay。
2. 用数据线把 iPhone 接到车内前排 USB 口。
3. 在 iPhone 上点“信任”，之后不用再点。

**车机重启后需要再运行一次启动脚本**，图标会重新注册。配对记录和设置都会保留。

## 无线 CarPlay（实验性）

默认是“仅有线”，不会使用车机的蓝牙和 Wi-Fi。要用无线：

1. 停车，打开“投屏设置 → 连接方式”，选“优先有线”并保存。
2. 按界面提示点“添加”，再点“开始”。
3. 在 iPhone 的蓝牙设置里点车名，核对配对码。

以后没插线时会自动无线连接，插线时优先用有线。

**首次使用蓝牙前，程序会自动给车机的蓝牙沙箱打补丁**，你不需要手动运行脚本，但要知道：

- 车机蓝牙会断开一次，正在进行的通话或蓝牙音乐可能中断；
- 补丁生效期间，原厂蓝牙服务的沙箱防护会放宽；
- 切回“仅有线”不会自动撤销补丁；
- 没有自动回滚。如果蓝牙一直不可用，请按下文撤销，或重启车机。

补丁的具体内容和原理见 [deploy/bsa-kafel-overlay/README.md](deploy/bsa-kafel-overlay/README.md)。

无线运行时还会开一个 5GHz 热点，并在该热点网卡上添加几条防火墙放行规则，正常停止时会清理。

已在车上验证无线的画面、触控和音乐；通话、Siri、有线与无线来回切换、手机离开车辆后的断开处理，还没有充分验证。

## 停止与恢复原厂

以下命令都在车机上以 root 运行：

```sh
cd /home/thirdparty/carplay/scripts

sh stop-carplay.sh                  # 停止程序，保留图标
sh stop-carplay.sh --umount-icon    # 停止程序并移除图标，中控屏会黑屏约 10 秒
sh bsa-dg-overlay.sh revert         # 撤销蓝牙补丁（用过无线才需要）
```

完全卸载：执行后两条命令，再删除 `/home/thirdparty/carplay/`（其中有证书、配对记录和设置）。

程序不写入车机系统分区。图标和蓝牙补丁都是临时覆盖，重启车机后自动消失。

## 常见问题

**应用菜单里没有 CarPlay**
运行 `sh start-carplay.sh --refresh-icon` 重新注册。非中国区请先看上文的 `regions` 说明。

**报错 `No usable MFi credentials`**
证书缺失，或两个文件的格式不对，见[放入 MFi 证书](#mfi-证书)。

**插线后没有反应**
确认数据线支持数据传输，解锁 iPhone 并留意“信任”弹窗，再重新插拔一次。

**图标打开后画面异常、没有声音或无线连不上**
默认只记录警告和错误。用调试模式启动可以看到详细过程：

```sh
sh start-carplay.sh --debug
tail -f /run/thirdparty/carplay/carplayd.log
```

日志不记录手机名称、序列号、蓝牙地址、热点名称和歌曲信息。提交 issue 时请附上车型、固件版本、有线还是无线，以及这段日志。

**新版本有问题，想退回上一版**
安装脚本会把上一版保留在 `/home/thirdparty/carplay/previous/`，把其中的 `bin/` 和 `scripts/` 复制回上一级目录，再重新启动。

## 安全说明

- 程序以 root 运行，会访问 USB、触控、音频、蓝牙和 Wi-Fi。
- AirPlay 配对码是固定的 `3939`；Lockdown 的 TLS 连接不校验对端证书。
- 证书、配对密钥和蓝牙密钥以明文保存在 `/home/thirdparty/carplay/`，私钥和配对文件仅 root 可读。
- **不要**改动程序去探测车内的 Delphi USB 设备（`2996:*`）：越界的描述符请求会让车内 USB Hub 复位。也不要反复复位 USB 口，车机会弹出 USB 设备故障提示。

## 目录

```text
src/          主程序：usb、net、apple（iAP2/Lockdown）、airplay、wireless、video、audio、input、ui、tesla
tests/        离线测试
deploy/       安装、启动、停止、图标注册和蓝牙补丁脚本
webapp/       车机应用菜单的图标与配置
assets/       界面图片
third_party/  lwIP 2.2.0（只含编译所需文件）
```

## 许可证

[GPL-3.0](LICENSE)。来源与致谢见 [NOTICE.md](NOTICE.md)。

## English summary

A native CarPlay receiver that runs directly on the Tesla Model 3 Intel MCU2 head unit: wired by default, optional experimental wireless. No external box and no browser streaming.

- **Requirements:** root and SSH access to the car (not covered here), your own MFi accessory certificate and private key (not included), and Ubuntu 24.04 to build. Tested only on Chinese firmware `2026.26.200.11`; the menu icon is limited to the `CN` region in `webapp.json`.
- **Install:** build with CMake, put `certificate.p7b` and `identity.pk8` in `identity/offline-mfi/`, run `./deploy/install-to-car.sh root@<car>`, then run `start-carplay.sh` on the car. Run it again after every reboot of the head unit.
- **Wireless** relaxes the seccomp sandbox of the car's Bluetooth service at runtime. The patch is applied automatically when wireless is enabled, has no automatic rollback, and is undone by `bsa-dg-overlay.sh revert` or a reboot.
- Personal experiment, not affiliated with Apple or Tesla. Use at your own risk, and only while parked.
