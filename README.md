<div align="center">
  <img src="https://image.lceda.cn/oshwhub/pullImage/0e580e44d19e4c7e89ca3ab138ae9d1b.png" width="720" alt="VibeKey-F3 四大核心功能">
</div>

<h1 align="center">VibeKey-F3</h1>

<p align="center">
  <b>为 Vibe Coding 而生的手持蓝牙语音输入终端</b><br>
  <sub>语音输入 · 空中飞鼠 · 自定义快捷键 · Agent 状态灯</sub>
</p>

<p align="center">
  <a href="https://lii-x.github.io/VibeKey-F3/">官网 / 下载</a> ·
  <a href="https://lii-x.github.io/VibeKey-F3/web/vibekey-F3_web_config/index.html">在线配置</a> ·
  <a href="web/manual.pdf">使用说明</a> ·
  <a href="https://oshwhub.com/eda_awmitlqu/project_zcjkwmqp">立创开源硬件</a> ·
  <a href="https://github.com/lii-x/VibeKey-F3/releases">Releases</a>
</p>

---

## 目录

[为什么做这个](#为什么做这个) · [核心功能](#核心功能) · [硬件设计](#硬件设计) · [软件与配置](#软件与配置) · [烧录与复刻](#烧录与复刻) · [协议与许可](#协议与许可)

## 为什么做这个

AI 输出太快，打字跟不上；灵感刚冒头，打完第一行就凉了；Vibe Coding 任务停了，左手还在刷短视频。手机也能语音输入，但生活是生活，工作是工作——手机上的通知和短视频不够 Vibe。

VibeKey-F3 把输入从「操作」变成「表达」：按下语音键说话即可实时转文字；手腕一转控制光标；一键切换三台设备；用按键和编码器的单击 / 双击 / 长按组合把重复操作收进一颗键。名字里的 **Vibe**（氛围）+ **Key**（键盘）+ **Fusion**（融合）+ **3**（键盘、鼠标、麦克风三合一）就是它的定位。

## 核心功能

<div align="center">
  <img src="https://image.lceda.cn/oshwhub/pullImage/a3e5dd43741e4f59826de15ce28724af.png" width="720" alt="四大核心功能">
</div>

<p align="center"><sub>一颗顶三件，随身 AI 效率小工具</sub></p>

### 语音输入

> <div align="center">
> <img src="https://image.lceda.cn/oshwhub/pullImage/b2c078c28b95462f9f6980cc663df81b.png" width="460" alt="按下语音键，对着麦克风说话，即可实时转文字">
> </div>
>
> 按下语音键，对着麦克风说话，即可实时转文字 —— 支持微信输入法、豆包、千问等主流语音输入法。

### 蓝牙多设备切换

> <div align="center">
> <img src="https://image.lceda.cn/oshwhub/pullImage/3c7ba81d3d8947ce9f5480195fc03279.jpg" width="460" alt="蓝牙多设备切换，每个槽位按键独立配置存储">
> </div>
>
> 双模蓝牙直连三台设备，每个槽位按键独立配置存储。

### 自定义快捷键

> <div align="center">
> <img src="https://image.lceda.cn/oshwhub/pullImage/190767d22ddf464d9e3eece8b69d2c9c.jpg" width="460" alt="自由定制按键，常规模式 + 手势操作">
> </div>
>
> 支持自由定制按键：常规模式 + 手势操作，效率翻倍。

### 空中飞鼠

> <div align="center">
> <img src="https://image.lceda.cn/oshwhub/pullImage/04aa5a14d6b04abb928442e1ad12ece3.gif" width="460" alt="手腕轻一转，空中鼠标掌控光标">
> </div>
>
> 手腕轻一转，空中鼠标掌控光标。

### 摇一摇触发 AI

> <div align="center">
> <img src="https://image.lceda.cn/oshwhub/pullImage/ee3a5de11bd54a1db5c06c7965523e6a.gif" width="460" alt="手腕摇一摇，触发 AI 随时待命">
> </div>
>
> 手腕摇一摇，触发 AI 随时待命。

### Agent 状态灯

> <div align="center">
> <img src="https://image.lceda.cn/oshwhub/pullImage/1ff58233988d40abbb026b85f1766440.gif" width="460" alt="Agent 状态指示灯，多色可选">
> </div>
>
> Agent 状态指示灯，多色可选。当前适配 WorkBuddy，协议开放，欢迎二创其他 Agent。

### 语音实时转文字

> <div align="center">
> <img src="https://image.lceda.cn/oshwhub/pullImage/63f5f4d64e314a6793c4897ebf7270b8.gif" width="460" alt="开口即成稿，语音实时转文字">
> </div>
>
> 开口即成稿，语音实时转文字。

### 单击 / 双击 / 长按

> <div align="center">
> <img src="https://image.lceda.cn/oshwhub/pullImage/7bfe2259183b4be48d5b9ebf878cecf7.gif" width="460" alt="单击、双击、长按，一键容三值">
> </div>
>
> 单击、双击、长按，一键容三值。

### 其它特性

- **双模蓝牙 · 三设备切换**：BLE + 经典蓝牙 5.3，三个槽位独立配置与 BD_ADDR / IRK，配对互不串扰。
- **USB 音频模式（USB 麦克风）**：Type-C 直连电脑时免驱枚举为标准 UAC1 麦克风（单声道 48 kHz / 16 bit），与原有配置/OTA 串口组成复合设备。由上位机或网页配置页「运行状态 → USB 音频模式」开关启用，默认关闭；开启后按住 C1 说话，语音经 USB 送入电脑，主机未打开麦克风时不回退蓝牙；关闭时 USB 麦克风只输出静音，C1 沿用蓝牙语音。
- **低功耗与 OTA**：休眠约 56 μA，双模蓝牙连接约 1.4 mA，语音期间约 18 mA；支持 USB 与网页端 OTA 升级。

> [!NOTE]
> 供电提示：使用 400 mAh 锂电池与内部 Charger，电池电压低于 3.6 V 无法开机，因此电量低于 5% 会自动关机，避免过放。

## 硬件设计

<div align="center">
  <img src="https://image.lceda.cn/oshwhub/pullImage/2c42e3e3a0eb4ae1a1a5889d7376fd0e.png" width="720" alt="硬件框图">
</div>

<p align="center"><sub>硬件框图：SF32LB525UC6 集成充电管理、PMU、LDO、双模蓝牙与音频 Codec</sub></p>

| 部件 | 型号 | 说明 |
|---|---|---|
| 主控 | **SF32LB525UC6**（思澈 SiFli） | 超低功耗 AIoT MCU，集成充电管理、PMU、LDO、双模蓝牙 5.3 与音频 Codec |
| IMU | **LSM6DS3TR-C**（ST） | 3 轴加速度计 + 3 轴陀螺仪，用于空中飞鼠与摇一摇 |
| RGB | **WS2812C-2020-V6** | 2.0×2.0 mm 智能 RGB LED，3.3~5.3 V 宽压，待机 <1 μA |
| USB 转串口 | **CH343P**（WCH） | 带 EEPROM，最高 6 Mbps；配合 RTS 接电源开关实现自动烧录 |
| 编码器 | SIQ-02FVD3 | 正交解码，支持唤醒 |

选择 SF32 系列的原因：同时支持 BLE + 经典蓝牙双连接与蓝牙音频，且 SDK 开源、个人可购买；BLE + BT 双连接功耗低至 18 μA 量级。

<details>
<summary>展开查看 PCB 资源标注图</summary>

<div align="center">
  <img src="https://image.lceda.cn/oshwhub/pullImage/ed2625906a074c20876f34d2bf0bb07e.png" width="720" alt="PCB 资源标注图">
</div>

</details>

<table>
<tr><th width="300">板卡</th><th width="300">尺寸</th><th width="300">工艺</th></tr>
<tr><td>主板</td><td>64.5 × 21 mm</td><td>2 层，1.6 mm</td></tr>
<tr><td>副板（编码器）</td><td>14.1 × 16.5 mm</td><td>2 层，1.6 mm</td></tr>
<tr><td>烧录器</td><td>26.2 × 10.5 mm</td><td>2 层，1.6 mm</td></tr>
</table>

### 外观与结构

<div align="center">
  <img src="https://image.lceda.cn/oshwhub/pullImage/092d92dba0f34f64b39a330bf1203e13.jpg" width="720" alt="产品外观六视图">
</div>

<p align="center"><sub>产品外观六视图</sub></p>

外壳采用 SLA 立体光固化，材料参考 LEDO 6060/8228；另有背板、侧键、电源开关、灯条与编码器滚轮等打印件。原理图、PCB、BOM 与 3D 模型见[立创开源硬件工程](https://oshwhub.com/eda_awmitlqu/project_zcjkwmqp)，复刻成本参考约 ¥90。

## 软件与配置

<div align="center">
  <img src="https://image.lceda.cn/oshwhub/pullImage/efe7313cb06c4d8aa2c9fad3891d437e.png" width="720" alt="上位机与网页配置工具界面">
</div>

<p align="center"><sub>上位机与网页配置工具：按键配置、运行状态、OTA 升级与灯效</sub></p>

### 固件

基于 SiFli-SDK 开发，仓库内自带裁剪版 SDK。推荐用 VS Code 的 [CodeKit 插件](https://docs.sifli.com/projects/codekit/get-started/install.html)搭建环境，板卡选择 `sf32lb52-vibekey`（HCPU 目标为 `sf32lb52-vibekey_hcpu`）。上电后 bootloader 校验并跳转应用，应用完成外设与双模蓝牙初始化、与主机建立链路后进入事件循环；静默超过阈值沉入深度待机，任意按键唤醒。

### 上位机

Qt6 桌面端 VibeKey-F3 Studio（Windows / macOS），提供按键配置、运行状态监控、OTA 固件升级、灯效设置和固件更新提醒。

### 网页配置工具

基于 Web Serial API，无需安装驱动，用 Chrome / Edge 打开即可配置设备。注意 `file://` 下不可用，必须经 http(s) 访问。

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

<div align="center">
  <img src="https://image.lceda.cn/oshwhub/pullImage/5ab80e785116473097cc79a721b2cf65.jpg" width="720" alt="编码器组装流程">
</div>

<p align="center"><sub>编码器组装流程</sub></p>

详细图文步骤见仓库内[使用说明](web/manual.pdf)和立创开源硬件页的「复刻指南」。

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

## 协议与许可

项目整体遵循 **CC BY-NC-SA 4.0**（以立创开源硬件工程页面标注为准）。复刻前请自行验证电路可行性并判断项目是否适用；因复刻开源项目电路设计导致的任何直接或间接损害，本仓库不承担相关责任。

第 11 届立创电子设计大赛参赛项目。
