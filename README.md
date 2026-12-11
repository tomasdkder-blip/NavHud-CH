# navHUD · 横屏 HUD 增强版

**A DIY navigation heads-up display for Android + ESP32-C3.**

把手机上的导航信息通过 BLE 送到一块独立的屏幕，骑行/开车时不必一直低头看手机。本项目是 [Shr-c0de/navHUD](https://github.com/Shr-c0de/navHUD) 的**横屏衍生版本**，针对 ESP32-C3 + CYD 彩色 TFT 做了大量重写与增强。

> ⚠️ 这是一个业余 DIY 项目，仅供学习与实验。驾驶时请始终把注意力放在道路上，遵守当地交通法规，切勿在行驶中操作设备。本项目不是安全认证的车规级设备，也不能替代手机上的导航。

---

## 关于来源（请务必阅读）

本项目**衍生自** [Shr-c0de/navHUD](https://github.com/Shr-c0de/navHUD)，作者 **Shr-c0de**。原始项目从 128×64 单色 OLED 起步，本版本在其思路基础上做了独立重写与扩展，主要包括：

- 将显示目标从单色 OLED 迁移到 **ESP32-C3 + CYD 彩色 TFT（320×240 横屏）**；
- 重写固件渲染层：中文点阵字库、任意像素缩放、页面状态机、分区差量刷新；
- 扩展 BLE 协议：导航、时间、主题、媒体控制多类指令，128 字节分包重组；
- 新增巡航页 / 引导页双布局、300 米门控与转向锁存、实时车速与道路名、日夜主题；
- 增加待机页与音乐控制页等 UI。

**授权状态说明（重要）：** 经核查，上游仓库 `Shr-c0de/navHUD` **未附带任何开源许可证文件**（GitHub 显示 `license: null`）。因此本项目保留原作者署名与仓库链接以示来源与尊重；对于上游原始代码的再分发授权，建议直接联系原作者确认。本仓库作者新增与修改的部分按下方 [许可证](#许可证) 授权。

---

## 功能特性

- **转向导航显示**：巡航页显示当前道路、车速、下一路口距离与进入道路，并在距离行末给出转向标签；接近路口切换为大箭头引导页。
- **300 米门控 + 转向锁存**：远处不打断巡航，进入 300 米才切引导；红绿灯"直行"不冲掉转向，过弯后复位。
- **日夜主题**：配色随手机主题自动切换（白天深蓝底、夜间高对比配色）。
- **时间同步**：手机每分钟向屏幕同步时钟，居中大字号显示。
- **音乐控制**：横滑进入音乐页，三个线框按钮控制手机播放（上一首 / 下一首 / 播放暂停）。
- **防闪烁**：数字与距离分档节流 + 固件分区差量刷新，只重绘变化区域。
- **BLE 分包**：自定义文本协议，128 字节分包传输，固件端重组。

## 界面预览

| 巡航页（夜间） | 巡航页（白天） |
|:---:|:---:|
| ![巡航页夜间](docs/images/界面_巡航页_夜间.png) | ![巡航页白天](docs/images/界面_巡航页_白天.png) |

| 引导页（夜间） | 引导页（白天） |
|:---:|:---:|
| ![引导页夜间](docs/images/界面_引导页_夜间.png) | ![引导页白天](docs/images/界面_引导页_白天.png) |

<details>
<summary>更多页面：待机页 / 音乐页 / 真机实拍</summary>

| 待机页 | 音乐页 |
|:---:|:---:|
| ![待机页](docs/images/界面_待机页_夜间.png) | ![音乐页](docs/images/界面_音乐页_夜间.png) |

![真机巡航页](docs/images/真机_巡航页_夜间.jpg)

</details>

> 说明：界面图为按固件真实主题配色绘制的示意图，真机照片为开发过程中的实拍。

## 工作原理

1. 手机端 App 获取导航信息（本项目开源包为 **BLE 演示版**，使用模拟数据，开箱即用、无需密钥）；
2. App 把数据打包成自定义文本指令，经 BLE 分包发送；
3. ESP32 接收并重组分包，解析指令；
4. 固件按页面状态渲染到 TFT 屏幕，仅刷新变化区域。

真正的实时导航版本需要自行接入第三方导航 SDK 并申请自己的 Key；开源包**不含**任何第三方导航 SDK 代码、API Key 或个人密钥。

## 硬件

- ESP32-C3 开发板
- CYD（Cheap Yellow Display）彩色 TFT，320×240，横屏使用
- USB 供电或合适的电池供电方案
- 带 BLE 的安卓手机

> 若使用改装电池供电的 CYD，请务必核对充电、保护与稳压电路后再接电池。

## 快速开始

### 1. 烧录固件

**方式 A — 直接烧录现成固件（最简单）：**

用 [esptool](https://github.com/espressif/esptool) 把合并固件烧到 `0x0`：

```bash
esptool.py --chip esp32c3 write_flash 0x0 navHUD_ESP32C3_合并固件.bin
```

**方式 B — 从源码编译：**

```bash
cd src/firmware
python -m platformio run -e c3 -t upload --upload-port COM3
```

> 端口 `COM3` 按实际情况修改。需要 Python + PlatformIO；固件补丁脚本位于 `patches/`，编译时会自动应用，请勿删除。

### 2. 运行 App

1. 安装 `navHUD_BLE演示版_demo.apk`；
2. 给屏幕供电，允许 App 的蓝牙与定位权限；
3. App 自动连接名为 `navHUD` 的蓝牙设备；
4. 连接后即可把模拟导航数据推到屏幕上查看效果。

源码用 Android Studio 打开 `src/app/navHUD` 即可编译（需 Android SDK + JDK 21）。

## BLE 通信协议

| 参数 | 值 |
|---|---|
| 广播名称 | `navHUD` |
| Service UUID | `4fafc201-1fb5-459e-8fcc-c2d9c331914b` |
| Write UUID | `beb5483e-abe1-4688-b7f5-ea07361b26a8` |
| Notify UUID | `beb5483e-abe1-4688-b7f5-ea07361b26a9` |

分包格式：`[index][total][payload]`，每包 128 字节。

| 指令 | 格式 | 说明 |
|---|---|---|
| 导航数据 | `NH2\|code\|dist\|road\|bottom\|mode\|speed\n` | code=转向码，dist=距离，road=当前道路，bottom=下一路段，mode=0巡航/1引导，speed=车速 |
| 主题 | `NHT\|0/1\n` | 0=白天，1=夜间 |
| 时间 | `NHM\|HH:MM\n` | 手机同步时钟 |
| 媒体键 | `NHC\|P/N/B\n` | 上一首 / 下一首 / 播放暂停 |

## 目录结构

```text
.
├── README.md                        ← 本文件
├── LICENSE                          ← 许可证
├── docs/
│   ├── 开发纪实.md                   ← 开发过程手记
│   └── images/                      ← 配图（界面图 + 真机实拍）
├── navHUD_BLE演示版_demo.apk          ← 演示版 App
├── navHUD_ESP32C3_合并固件.bin         ← 合并固件（烧录到 0x0）
└── src/
    ├── firmware/                    ← ESP32 固件源码
    └── app/navHUD/                  ← 安卓 BLE 演示版源码
```

## 许可证

本仓库中由本仓库作者**新增或修改**的原创内容，采用 **MIT License** 授权，详见 [LICENSE](LICENSE)。你可以自由使用、复制、修改、合并、发布、分发，唯需保留版权声明与许可声明。

**但请注意来源与授权边界：**

- 本项目衍生自 [Shr-c0de/navHUD](https://github.com/Shr-c0de/navHUD)（作者 Shr-c0de），已在上文保留署名与链接；
- 上游原始部分**未附带开源许可证**，其再分发授权请与原作者确认，本仓库的 MIT 声明不覆盖上游原始代码；
- 本项目使用的第三方库（TFT_eSPI、Adafruit GFX、ArduinoJson 等）及任何自行接入的导航 SDK，各自遵循其原始许可证。

按 MIT 惯例，"按原样"提供，不作任何明示或暗示的担保。

## 致谢

- **Shr-c0de** —— 原始 navHUD 项目作者，本项目在其基础上衍生。
- 开源社区 —— TFT_eSPI、Adafruit GFX、ArduinoJson、PlatformIO、esptool 等项目的维护者。

---

*本项目为个人业余作品，不含任何商业导航服务的 Key 或签名密钥，请自行合规申请所需服务。*
