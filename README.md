# VibeKey-F3

> 为 Vibe Coding 而生的手持蓝牙语音输入终端：语音输入、空中飞鼠、自定义快捷键、Agent 状态灯，四合一装进掌心大小的设备。

![VibeKey-F3](web/assets/img/product.png)

[官网 / 下载](https://lii-x.github.io/VibeKey-F3/) · [在线配置工具](https://lii-x.github.io/VibeKey-F3/web/vibekey-F3_web_config/index.html) · [使用说明](web/manual.pdf) · [立创开源硬件工程](https://oshwhub.com/eda_awmitlqu/project_zcjkwmqp) · [Releases](https://github.com/lii-x/VibeKey-F3/releases)

## 为什么做这个

AI 输出太快，打字跟不上；灵感刚冒头，打完第一行就凉了；Vibe Coding 任务停了，左手还在刷短视频。手机也能语音输入，但生活是生活，工作是工作——手机上的通知和短视频不够 Vibe。

VibeKey-F3 把输入从「操作」变成「表达」：按下语音键说话即可实时转文字；手腕一转控制光标；一键切换三台设备；用按键和编码器的单击 / 双击 / 长按组合把重复操作收进一颗键。

名字里的 **Vibe**（氛围）+ **Key**（键盘）+ **Fusion**（融合）+ **3**（键盘、鼠标、麦克风三合一）就是它的定位。

## 核心功能

- **语音输入**：HFP/SCO 麦克风链路，配合微信输入法、豆包、千问、闪电说、Typeless、Typeoff 等主流语音输入法，开口即成稿。
- **双模蓝牙 · 三设备切换**：BLE + 经典蓝牙 5.3，三个槽位各自独立配置与存储；每槽独立 BD_ADDR / IRK，配对互不串扰。
- **自定义快捷键**：三颗键 + 编码器滚轮，支持常规模式与单击 / 双击 / 长按手势；每个槽位的键位配置独立保存。
- **空中飞鼠**：LSM6DS3TR-C 六轴 IMU，手腕轻转控制光标；摇一摇可触发 AI 助手。
- **Agent 状态灯**：4 颗 GPIO 状态灯 + 3 颗 WS2812B 按键底光，可显示黄 / 绿 / 红 / 蓝等状态；当前适配 WorkBuddy，协议开放，欢迎二创其他 Agent。
- **低功耗与 OTA**：休眠约 56 μA，双模蓝牙连接约 1.4 mA，语音期间约 18 mA；支持 USB 与网页端 OTA 升级。

400 mAh 锂电池。使用内部 Charger，电池电压低于 3.6 V 无法开机，因此电量低于 5% 会自动关机，避免过放。

## 硬件

| 部件 | 型号 | 说明 |
|---|---|---|
| 主控 | **SF32LB525UC6**（思澈 SiFli） | 超低功耗 AIoT MCU，集成充电管理、PMU、LDO、双模蓝牙 5.3 与音频 Codec |
| IMU | **LSM6DS3TR-C**（ST） | 3 轴加速度计 + 3 轴陀螺仪，用于空中飞鼠与摇一摇 |
| RGB | **WS2812C-2020-V6** | 2.0×2.0 mm 智能 RGB LED，3.3~5.3 V 宽压，待机 <1 μA |
| USB 转串口 | **CH343P**（WCH） | 带 EEPROM，最高 6 Mbps；配合 RTS 接电源开关实现自动烧录 |
| 编码器 | SIQ-02FVD3 | 正交解码，支持唤醒 |

选择 SF32 系列的原因：同时支持 BLE + 经典蓝牙双连接与蓝牙音频，且 SDK 开源、个人可购买；BLE + BT 双连接功耗低至 18 μA 量级。

PCB 均为 2 层、1.6 mm 板厚：

| 板 | 尺寸 |
|---|---|
| 主板 | 64.5 × 21 mm |
| 副板（编码器） | 14.1 × 16.5 mm |
| 烧录器 | 26.2 × 10.5 mm |

外壳采用 SLA 立体光固化，材料参考 LEDO 6060/8228；外壳 15.6 × 24.5 × 72.5 mm，另有背板、侧键、电源开关、灯条与编码器滚轮等打印件。原理图、PCB、BOM 与 3D 模型见[立创开源硬件工程](https://oshwhub.com/eda_awmitlqu/project_zcjkwmqp)，复刻成本参考约 ¥90。

## 仓库结构

```
Firmware/      固件源码、板级配置、bootloader、工程内裁剪版 SiFli-SDK
  src/         应用层：主循环 / 电源 / 蓝牙 / HID / 键配置 / 三槽切换 / IMU / RGB / OTA
  boards/      sf32lb52-vibekey 板级配置
  sdk/         工程内裁剪版 SiFli-SDK（基于 v2.5.2）
Application/   Qt6 上位机 VibeKey-F3 Studio（Windows / macOS）+ Python workers
web/           官网首页、网页配置工具、使用说明 PDF 与静态资源
Structure/     外壳 / 背板 / 按键 / 滚轮等 SolidWorks 源文件与 STL
releases/      已发布固件镜像与烧录包
tools/         发版辅助脚本
diagnostics/   调试记录
```

## 软件

**固件**：基于 SiFli-SDK 开发，仓库内自带裁剪版 SDK。推荐用 VS Code 的 [CodeKit 插件](https://docs.sifli.com/projects/codekit/get-started/install.html)搭建环境，板卡选择 `sf32lb52-vibekey`（HCPU 目标为 `sf32lb52-vibekey_hcpu`）。上电后 bootloader 校验并跳转应用，应用完成外设与双模蓝牙初始化、与主机建立链路后进入事件循环；静默超过阈值沉入深度待机，任意按键唤醒。

**上位机**：Qt6 桌面端，提供按键配置、运行状态监控、OTA 固件升级、灯效设置和固件更新提醒；支持 Windows 与 macOS。

**网页配置工具**：基于 Web Serial API，无需安装驱动，用 Chrome / Edge 打开即可配置设备。注意 `file://` 下不可用，必须经 http(s) 访问。

### LED 控制接口（供二创）

蓝牙名称 `VibeKey-F3`，GATT 服务 UUID `0xFF00`，特征 `0xFF01`（Write）。向该特征写入 **1 字节**状态码：

| 值 | 效果 |
|---|---|
| `0x00` | 全灭 |
| `0x01` | 黄灯常亮 |
| `0x02` | 绿灯常亮 |
| `0x03` | 红灯常亮 |
| `0x04` | 蓝灯常亮（固件 1.1.4+） |

写多字节时只认首字节，其余丢弃；其他取值或空包无效。回执走 `0xFF04` Notify，需先订阅其 CCCD。按键底光的任意 RGB 颜色另有 `0xFF03` 配置通道，详见 `Firmware/src/ble_led_service.c` 与 `Firmware/src/dfu_device.c`。

## 烧录与复刻

1. 阅读[立创开源硬件工程](https://oshwhub.com/eda_awmitlqu/project_zcjkwmqp)的原理图、BOM 和 3D 模型，确认材料与下单信息。
2. 下单 PCB（2 层 / 1.6 mm）与外壳（SLA）；外壳壁厚局部低于 1 mm，嘉立创 3D 打印审核时选择「接受风险」即可。
3. 焊接 PCB，建议焊好后立即烧录再装配。若已焊电池，请先关闭电源开关。
4. 安装 [sftool-gui](https://github.com/openSiFli/sftool-gui/releases/latest)，从 [Releases](https://github.com/lii-x/VibeKey-F3/releases) 下载最新固件包；烧录器按丝印对齐，首次烧录可用 `Firmware/project/full_ota_setup.bat`（bootloader + app + OTA seed）。
5. 上电测试鼠标、按键、编码器与灯光，确认正常后再进行最终装配。

详细图文步骤见仓库内[使用说明](web/manual.pdf)和立创开源硬件页的「复刻指南」。

## 协议与许可

项目整体遵循 **CC BY-NC-SA 4.0**（以立创开源硬件工程页面标注为准）。复刻前请自行验证电路可行性并判断项目是否适用；因复刻开源项目电路设计导致的任何直接或间接损害，本仓库不承担相关责任。

第 11 届立创电子设计大赛参赛项目。
