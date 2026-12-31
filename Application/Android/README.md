# VibeKey Android（v0.2.48）

面向手机的 VibeKey-F3 配套 App：通过现有 BLE 配置通道读写设备按键配置，把**标准 HID 键值**写入设备，并在手机端把按键映射为语音转文字等动作。支持 App 前台模式与无障碍全局模式（可在抖音、微信等第三方 App 的输入框内接收按键、显示识别浮层并写入文本）。

- 包名：`com.vibekey.f3`
- 最低系统：Android 8.0（API 26），目标 API 34
- 技术栈：Kotlin + ViewBinding + Material 3 + Coroutines/Flow；语音识别为“系统 SpeechRecognizer 优先 + 内置 Vosk 中文离线模型兜底”
- Debug APK 约 67 MB（其中 Vosk 离线中文模型压缩后约 40 MB，另含 `arm64-v8a` / `armeabi-v7a` 原生库）

## 功能

1. **设备连接**：扫描并连接 VibeKey-F3，读取型号、固件版本、电量与设备当前槽位（GATT 服务 `0xFF00`，写特征 `0xFF03`，通知特征 `0xFF04`）。
   - **Studio / 网页端同款操作条（v0.2.12，v0.2.19 精简为单行并对齐网页端新数据）**：白色描边面板第一行紧凑排列 `槽位 [蓝牙1 ▾]  休眠 [45 分钟 ▾]  模式 [双模 · BR/EDR 键鼠 ▾]`，下方为 `读取 / 写入 / 复制 / 恢复` 四个胶囊按钮。v0.2.20 起移除操作条底部“设备当前槽位：…”提示行，避免冗余文案。
     - **槽位（v0.2.19）**：弹窗单选 `蓝牙1 / 蓝牙2 / 蓝牙3 / USB`（USB 为网页端 12-21 新增的独立第 4 槽，对应协议 slot 3；设备 INFO 上报 4 时显示 USB 并自动切到该槽）。已连接且未修改时切槽自动回读该槽；若有未写入修改切槽先确认丢弃，未连接时切槽只切到本地映射视图。读取 / 写入 / 恢复 / 复制均支持 USB 槽。
     - **休眠**：读取配置后可改，选项与网页端一致：`45 分钟 / 1 小时 / 1.5 小时 / 2 小时 / 3 小时 / 永不`（值 45/60/90/120/180/0），写入 `sleepMin` 并标记待写入草稿；未读取时置灰显示默认 `45 分钟`（USB 槽读取后同样可改）。
     - **模式（v0.2.19 对齐网页端）**：读取配置后可改。两段式弹窗：第一步选蓝牙协议栈 `双模（BR/EDR + BLE） / 仅 BR/EDR / 仅 BLE`，第二步只列出当前协议栈支持的 HID 通道与模式（`BLE · 键鼠 / BLE · 触摸板 / BR/EDR · 键鼠 / BR/EDR · 触摸板`，按栈过滤），选择后一次性写入 `btEnFlags`、`hidTransport`、`hidMode`。闭合文案对齐网页端：`双模 · BLE 键鼠 · 麦克风`、`双模 · BR/EDR 触摸板 · 麦克风`、`仅 BR/EDR · 键鼠 · 麦克风`、`仅 BLE · 键鼠` 等（单行工具栏为防截断省略所有非纯 BLE 模式共有的「· 麦克风」后缀）；USB 槽固定显示 `USB 键鼠 + 麦克风` 且模式置灰不可选（与网页端 `usbSlotView` 一致）。蓝牙开关需重启设备生效，通道/模式按固件规则生效。
     - **读取 / 写入**：沿用原读取配置、写入并回读校验流程；文案改用 `蓝牙N` 槽位名。
     - **复制**：仅在已连接时可用；弹窗选择 `从 蓝牙X / USB 复制`（列出另外三个槽位），从设备读取源槽整份配置，按 Studio/web `COPY_KEEP_FIELDS` 规则合并：复制源槽的按键映射、模式、手势、底光 RGB、触摸板/空鼠等全部功能字段，**保留目标槽自己的 `sleepMin / btEnFlags / hidTransport / hidMode`**；合并结果作为当前槽的未写入草稿（不自动写设备，需再点“写入”），同时把本机 C1–C3 底光偏好同步为复制来的颜色；若当前有未写入修改会先确认覆盖。
     - **恢复**：仅在已连接时可用；二次确认后通过 `CMD_RESET` 立即重置当前槽位的设备默认配置，清空该槽本机 RGB 偏好，并自动重新读取刷新界面；失败时提示原因且不改界面状态。
2. **按键配置（对齐 VibeKey-F3 Studio / 网页端键位画布）**：
   - 读取 / 编辑 / 写入 3 个蓝牙板载槽位 + USB 槽（v0.2.19），支持识别设备当前槽位（1–3 显示蓝牙1–3，4 显示 USB）。
   - **EC 编码器弹窗对齐网页端 + 统一虚拟键盘（v0.2.17）**：`EC 编码器` 弹窗改为与网页端 `#editorModal` 相同的结构——标题行右侧「模式」下拉（常规模式 / 手势模式）；手势模式依次为 `常规滚动上 / 按压滚动上 / 按下（单击 / 双击 / 长按 三张手势卡，点卡片切换）+ 提示“点卡片选手势 · 单击/双击(窗 300ms)/长按(800ms)”+ 当前手势动作行 / 常规滚动下 / 按压滚动下`；常规模式为 `旋转 上 / 按下（动作）/ 旋转 下`，每行都是「分组标签 + 大类下拉 + 快捷键框或细分下拉」，底部保留“设置完成后请点击上方‘写入’按钮保存到当前蓝牙槽位”提示。所有编辑弹窗底部统一新增「虚拟键盘」，C/L 等键盘块的「手动」与键值框也可直接打开（预选当前块）：目标下拉可切换当前弹窗中显示的各键块；左手 / 右手切换修饰键条；修饰键位图 `LCtrl/LShift/LAlt/LWin` 与 `RCtrl/RShift/RAlt/RWin` 可单独或组合选中并即时写回，点击主键写入组合键，再点已选主键取消为主键（无修饰键时清为无动作 / 有修饰键时保留纯修饰键）；「清除」重置为无动作。HID 目录扩展为网页端完整标准键表（字母、数字、标点、方向键、导航区、F1–F12、修饰键），组合键按网页端格式显示为 `LCtrl+[`、`LCtrl+LShift+A` 等。
   - **卡片观感与居中弹窗（v0.2.16）**：区块卡片去掉系统默认的硬边投影，改为极细描边（`#ECEFF4`）+ API 28+ 低透明度柔和投影（`outlineAmbientShadowColor #0F000000` / `outlineSpotShadowColor #12000000`、海拔 6dp，观感对齐网页端 `q-card-shadow`）；按键摘要卡片改为扁平描边（海拔 0dp）；键位编辑面板不再从底部拉出，改为**屏幕居中的圆角卡片弹窗**（四周 20dp 圆角、左右 20dp 边距、50% 遮罩，对齐网页端 `editorModal`）。
   - **主界面卡片合并对齐网页端（v0.2.18，v0.2.19 精简）**：原「设备连接」与「按键与映射」两张卡片合并为一张「按键配置」卡片，内部顺序对齐网页端：顶栏（标题 + 状态圆点/状态文字 + 右侧绿色紧凑「连接设备」按钮）→ 连接后绿色设备胶囊 `型号 v固件 · 电量 N%` 与设备槽位/BLE MTU 一行 → 白描边操作条（槽位/休眠/模式单行 + 读取/写入/复制/恢复胶囊按钮）→ **紧凑三列虚线键位画布（v0.2.21 恢复虚线版并整体缩小）**。**v0.2.19 移除**未连接时的“上次连接的设备/点击连接设备”提示和配置摘要/「本地映射」徽章/“点按卡片或设备键帽编辑”提示，未连接时只保留顶栏与操作条；连接中/失败/已连接仍按需显示一行状态信息。状态圆点随连接状态变色（未连接/失败红、扫描/连接中琥珀、已连接绿）。
   - **按键与映射卡片（v0.2.14，v0.2.18 起并入「按键配置」主卡片）**：整块「按键与映射」放入与其他区块一致的 `MaterialCardView`（12dp 上边距、16dp 内边距、16sp 加粗标题），位于「设备连接」卡片正下方；画布虚线改为更细更浅（1dp、`#C5CCD3`、3.5dp/3dp 虚线）。
   - **编辑面板对齐网页端（v0.2.15）**：`模式` 下拉（常规模式 / 手势模式）在 C/L/EC 上**始终显示**，未读取设备配置时也可切换（保存在本机 `LocalModeStore`，卡片徽章与键位布局随之切换）；动作改为网页端同款两级下拉：大类 `键盘组合 / 鼠标 / 多媒体 / 触摸板手势（仅触摸板 HID 模式）/ 无动作`，二级为 `鼠标` 的 左键 / 右键 / 中键 / 滚轮上 / 滚轮下 / 空中鼠标（摇一摇除外）、`多媒体` 的音量+ / 音量- / 静音 / 播放暂停 / 下一曲 / 上一曲 / 停止、`触摸板手势` 的上滑 / 下滑 / 左滑 / 右滑 / 点击；`键盘组合` 为键值框 + 虚线「手动」，点键值框、「手动」或底部「虚拟键盘」都会打开虚拟键盘（见 v0.2.17 说明）。**「按键名称（仅保存在本机）」输入框已移除**，已有本机名称保持原值（`BindingStore` 保留 label 字段）。
   - **紧凑三列虚线画布（v0.2.21）**：按反馈恢复原版「设备居中 + 虚线曲线连接」结构——左列 `KEY L1/L2/L3 + 摇一摇`，右列 `KEY C1 / EC 编码器 / KEY C2 / KEY C3`，`KeyBoardLayout` 重新绘制卡片到设备键位的 1dp `#C5CCD3` 虚线曲线（3.5dp/3dp，无三角箭头）。在旧版基础上整体收紧：设备图由 80×220dp 缩至 64×177dp（中列 70dp），两侧卡片因此略宽；卡片圆角 10dp、内边距 7/6dp、标题 10.5sp、徽章 8sp、色块 10dp；键值块高 28dp（10.5sp），手势/EC 行高 24dp（8.5–9.5sp），卡片间距 6dp、行间距 3dp。EC 编码器在窄列中改为紧凑纵向行展示（正转 / 按压正转 / 按下[单击·双击·长按] / 按压反转 / 反转；常规模式为正转 / 按下 / 反转），`addEcTileRow` 已移除。v0.2.20 引入的浅色卡片/徽章/圆角键值块样式保留并缩小。
   - 设备图上的 C1–C3 键帽叠加 RGB 底光色块（未开启 / 未读取时为白色微光）；**直接点按键帽**也会打开对应编辑面板。点卡片本体或手势格同样打开编辑面板。
   - 卡片头部为标题 + 模式徽章（常规模式 / 手势模式；v0.2.15 起未读取时也按本机模式偏好显示，摇一摇未读取仍显示“未读取”），主体按当前键值显示 `左Alt / 鼠标 左键 / 音量+ / 触摸板 · 上滑 / 空中鼠标 / 未设置` 等摘要 + App 动作标签，手势模式显示 单击 / 双击 / 长按 三格；EC 卡片按 正转 / 按压正转 / 按下 / 按压反转 / 反转 展示，摇一摇显示 已开启 / 已关闭。
   - **C1–C3 卡片头部色块（v0.2.11，对齐网页端 `cCardRepeater`）**：三张 C 键卡片标题前始终显示 16dp 圆角 4dp 色块，边框 `#DDDDDD`。RGB 开启时用该键颜色以 35% 不透明度着色（`0x59RRGGBB`，呈现 Studio 同款浅色块）；RGB 关闭时显示 `#CCCCCC`。未读取设备配置时使用本机 RGB 偏好（默认开 / `#20A0FF` / 15%），在编辑面板保存底光后卡片色块即时刷新；已读取时使用设备配置里的 C 键主块 RGB（读取后保存底光草稿即时刷新）。
   - 页头 logo 与启动图标改为 Studio 同款蓝色圆角方块 `Vibe / Key-F3` 图标（`drawable-nodpi/ic_app_studio.png`）。
   - 点按卡片、手势格或设备键帽打开底部编辑面板（v0.2.9 起对齐 Studio / 上位机弹窗，v0.2.15 对齐网页端 `editorModal`）：标题 `KEY C1` + 关闭按钮；「模式」下拉（常规模式 / 手势模式）与右侧说明；动作行（大类下拉 + 键值框/「手动」 或 二级下拉）；底部固定「虚拟键盘 / 取消 / 保存」；C1–C3 **始终显示「RGB 底光」区**（v0.2.10 起未读取设备配置时也显示：开/关、8 个 Studio 预设色圆点、SV 取色区 + 色相条、十六进制色值、亮度滑块 0–30%）。**「按键名称（仅保存在本机）」输入框已移除**（v0.2.15，已有本机名称保持原值）；**「对应 App 动作」编辑区未在面板中提供**（已有本机动作保持不变，卡片上的动作标签仍显示；需要修改动作可用 PC 上位机 / 网页端）。
   - 编辑对象按模式显示（常规模式：主键或 EC 正转/按下/反转；手势模式：单击/双击/长按 或 EC 手势子动作），未读取时同样可切换模式并编辑对应对象。
   - 未读取设备配置时编辑的是**本机键值**（`KeyBinding.localAction/localModifier/localKeycode`，默认 C1=左Alt、C2=回车、C3=退格、L1=F1、L2=鼠标 左键、L3=鼠标 右键、EC 正转/反转=滚轮上/下、EC 按下单击=鼠标 中键等）；模式保存在 `LocalModeStore`；C 键底光保存在 `RgbStore`（按槽位 + C 键区分，默认开 / `#20A0FF` / 15%）。重新打开面板及重启 App 后保留；之后读取设备配置时，若本机 RGB 偏好与设备块不同，会显示本机颜色并作为待写入草稿，点「保存」后标记“有未写入修改”，可随「写入设备」写入。
   - 只有在真正改动时才产生待写入项：已读取时切换模式、改动作大类/细分键值（键盘组合 / 鼠标 / 多媒体 / 触摸板手势 / 空中鼠标 / 无动作）、改 C 键 RGB 底光（开 / 颜色 / 亮度，亮度按固件上限 30% 钳制并写入 C 键主块 `keys[i]`）才更新设备草稿，同时把新键值镜像到本机 `KeyBinding`；未读取时只更新本机键值 / 模式 / 底光，不会把设备配置标脏。校验与写入规则同步放宽 `AIRMOUSE` 到全部 C/L 键与手势（与网页端 12-21 元数据一致，摇一摇仍不允许）。
   - 写入前本地校验，写入后**强制回读并逐字段比对**，一致才清除未保存标记；失败或超时不会显示“已保存”，可重新读取。
   - **触摸板每卡参数与自定义轨迹（v0.2.39，对齐网页端 `js/20-touchpad.js`）**：读取配置时除 348B 主配置外，按卡循环发送 `CMD_TP_GET (0x09)` 取 7 张卡（C1/C2/C3/L1/L2/L3/EC）各 176B 独立 profile；旧固件不支持时自动用整槽公共参数兜底。写入时先按卡发送 `CMD_TP_SET (0x0A)`（`[card][176B]`，`magic=0xA5`，7 卡全部成功），再发送完整 494B `CMD_WRITE`（尾部 `payload[330..493]` 含自定义轨迹，低 MTU 时自动回退 330B 兼容帧）；回读同时校验每卡 profile。编辑弹窗选中触摸板手势后显示当前卡片独立参数（滑动行程 / 滑动时长 / 点击按压时长 + 恢复默认），选中「自定义轨迹」时出现录制区（按住绘制、松手重采样为 ≤40 点、4–100ms 间隔，支持回放/清除）。BLE 请求 MTU 提高到 517 以承载 502B 配置帧与 512B OTA 数据帧；复制槽位会一并读取并复制源槽 7 卡 profile。
3. **BLE 固件升级（v0.2.39，对齐网页端 `js/22-ota-ble.js`）**：主界面新增「固件升级」卡片，支持与网页端一致的两种固件来源（v0.2.40）：
   - **网络获取（默认）**：在线版本列表对齐网页端 `js/16-ota-net.js`——Gitee Releases 为主源、GitHub Releases 为备源，按版本号降序显示版本 / 文件名 / 日期 / 大小，可展开查看「更新说明」；点击版本行自动按 jsDelivr（`@main` / 版本 tag）→ GitHub raw → GitHub / Gitee 直链的多通道顺序下载并显示进度，下载后自动执行固件预检。支持点「刷新」重新拉取。下载/升级完成或失败后进度条自动隐藏（v0.2.41），切换固件来源或刷新列表时也会立即收起。v0.2.42 起键位摘要卡片改为纯白底 + 微弱投影（去掉外描边），卡片内部灰底信息块也去掉描边改为纯色填充；v0.2.43 调高键位卡片投影（6dp、环境光 #26000000 / 点光 #33000000）让白底上能看清柔和阴影；v0.2.44 改为键位卡片专用的四周外发光——外层 `bg_key_glow` 用同心低透明度圆角叠加形成小范围柔和外发光，卡片本身无描边、无系统方向投影；v0.2.45 按反馈把外发光减淡收小（3dp、3 层每层 #05000000，边缘叠加约 6%）；v0.2.46 再减淡到每层 #03000000（边缘约 3.5%）；v0.2.47 改为 `KeyGlowLayout` 软件层 `BlurMaskFilter` 平滑模糊外发光，解决分层叠加生硬的问题（3dp、约 3.5% 边缘强度连续渐隐）。v0.2.48 在线版本列表补上与网页端一致的三层缓存策略（`OtaReleaseCache`：30 分钟内直接吃本地缓存不发请求；成功写盘；失败时用最多 7 天旧缓存兜底），避免每次冷启动裸打 Gitee 匿名 API 导致配额耗尽（HTTP 403）；手动「刷新」强制拉取但 30 秒内防连点；失败文案区分 `HTTP 403 限流/配额受限`。
   - **本地文件**：通过系统文件选择器选择 `.bin` 固件（预检 ARMv7-M 向量表、型号标识 `VIBEKEYF3-FWIMG-7F3A9C21`、OTA 分区上限 0x580000），开始前确认；使用 GATT 服务 `0xFF10`（控制 `0xFF11` 通知+写、数据 `0xFF12` 无响应写），`START` 携带固件长度与 CRC32，按设备 ACK 的 `window_end` / `chunk_max` 信用窗口连续推流（支持 CREDIT/RESYNC/DONE/ERROR、空闲 8s 查询状态、重试与取消 ABORT）；完成后设备自动重启，App 自动重连并读取 INFO 校验版本，界面显示进度与结果。
4. **语音转文字**：
   - **豆包流式云端识别优先（v0.2.6）**：在「语音转文字」卡片右侧点「设置豆包」，填写火山引擎豆包语音的 **API Key**（新版控制台），或旧版控制台的 **App ID + Access Token**。使用 **豆包流式语音识别模型2.0**（资源 `volc.seedasr.sauc.duration`，WebSocket `wss://openspeech.bytedance.com/api/v3/sauc/bigmodel_async`）：按住说话时 `AudioRecord` 录 16 kHz / 16 bit 单声道 PCM，每 200 ms 一帧边录边传，识别文本**边说边出**（临时结果持续刷新），松手发送结束包后返回最终结果；标点/ITN 默认开启。
   - **为什么不是「大模型录音文件极速版识别」**：火山控制台「选择模型并开通」列表中通常没有「极速版」/`volc.bigasr.auc_turbo` 选项（部分账号未开放，实测返回 `45000030 requested resource not granted`）；列表里可见的是「豆包录音文件识别模型2.0」（标准版，只接受公网音频 URL，不适合 App 直接上传本地录音）和「豆包流式语音识别模型2.0」。因此 App 使用流式 2.0（同一 API Key 实测可用，无需额外改 URL 托管）。
   - **自动回退离线**：未配置 Key 时保持原逻辑；已配置但无网络、鉴权/资源未开通、额度或服务异常时，自动把**同一段已录音频**（内存中的 PCM）交给内置 Vosk 离线识别，无需重新说；界面引擎行会显示上次云端失败原因（如未开通流式模型 / 项目无权限）。
   - 未配置豆包 Key 时：优先使用系统 `SpeechRecognizer`（zh-CN、支持临时结果），并在 Android 12+ 显式发现已安装的标准 `RecognitionService` 作为候选；系统识别服务不存在、无法绑定或在开口前报网络/服务错误时，自动切到**内置 Vosk 离线中文识别**（`assets/model-cn`，模型 `vosk-model-small-cn-0.22`），全部在本机完成，不需要联网，不上传音频。
   - 识别结果实时显示在 App 内，可复制到剪贴板，再粘贴到其他输入框。
5. **前台按键触发**：VibeKey 发出的标准 HID 按键在 App 前台时由 `MainActivity.dispatchKeyEvent` 匹配本地映射并执行动作。
6. **无障碍全局模式**：开启“VibeKey 语音输入助手”后，无障碍服务通过 `onKeyEvent` 接收 VibeKey 按键，显示悬浮识别浮层，并通过 `ACTION_SET_TEXT` 写入当前焦点输入框；失败时回退为复制 + `ACTION_PASTE`，再失败则复制并提示手动粘贴。
   - **抖音自动找评论框（v0.2.7）**：识别完成时若当前没有可编辑输入框且前台是抖音，会自动在无障碍树里找评论入口（底栏“评论”图标或“留下你的友善评论吧”条，按文本/描述匹配）并点击打开评论面板，随后轮询等待输入框出现、点按聚焦并写入识别文本；找不到入口或输入框时仍走复制 + 提示粘贴兜底。
   - **发送 / 回车动作（v0.2.7）**：新增 App 动作「发送 / 回车」，可绑定到任意按键（HID 选 Enter 最自然）。按下后优先对当前聚焦/可找到的输入框执行 `ACTION_IME_ENTER`（API 30+），若不支持则查找并点击可见的“发送 / 发布 / 提交”按钮；无可用输入框或按钮时提示“未能发送”。也可以把某个回车键的 App 动作设为「仅设备输出」，让系统直接收到硬件 Enter（注意抖音评论框可能把它当换行）。
7. **麦克风前台服务**：`VoiceForegroundService` 显示常驻低优先级通知“VibeKey 语音输入待命”，保证应用在后台（如抖音前台）时仍具备麦克风采集资格。服务在 `MainActivity` 可见时启动。

## 默认映射

与固件 L2/L3 出厂键值一致，开箱即可用（无需先改设备配置）：

| 逻辑按键 | 设备出厂键值 | 标准 HID | App 动作 |
| --- | --- | --- | --- |
| C1 主键 | 左 Alt | modifier `0x04`，keycode `0x00` | **按住说话** |
| C2 主键 | Enter（`0x28`） | keycode `0x28`，Android `KEYCODE_ENTER` | 按住说话 |
| C3 主键 | Backspace（`0x2A`） | keycode `0x2A`，Android `KEYCODE_DEL` | 复制最新识别结果 |
| L1 主键 | 空中鼠标 | — | 无（仅设备输出） |

> - 物理 C1 的 App 动作默认就是“按住说话”：按下开始识别、松开结束。v0.2.1 会把旧版本遗留的 `C1=左 Alt + 仅设备输出` 自动迁移为“按住说话”。
> - 若把某按键改为右 Alt 等修饰键，也可在“编辑”中把对应 App 动作为“按住说话”。物理 C1 按下时固件会尝试预热 HFP 音频链路；手机只建立 BLE 连接时无影响，若同时配对了经典蓝牙/HFP，建议改用 C2 或侧键。
> - 固件动作类型为 `KEYBOARD` 且键值在标准目录内的绑定才会被 App 当作触发；鼠标、多媒体、空鼠、触摸板动作仍由设备直接输出。不同槽位的设备配置可能不同（例如槽位 1 当前可能把 C2/C3 配成触摸板手势），卡片会显示“与映射不一致，需编辑并写入”；C1 是左 Alt 且常规模式时无需改写即可触发。
> - 若设备上某个按键被改成标准目录之外的键值，App 无法为它匹配动作，需要改回列表内的键值。

## 使用步骤

1. 安装 APK 并打开 VibeKey，授予“附近设备”（Android 12+）或定位权限（Android 11 及以下）、麦克风权限；Android 13+ 建议同时允许通知，便于看到前台服务状态。
2. **让手机把 VibeKey 识别为系统键盘（关键步骤，只做一次）**：在手机系统“设置 → 蓝牙”中配对 VibeKey-F3（带键盘图标的条目），然后**点按该 VibeKey-F3 条目完成连接**，直到系统显示已连接。VibeKey 的键盘走 BLE HID（HOGP），必须由系统 `HidHostService` 建立后 Android 才能收到 Alt/Enter 等按键；App 内的 BLE 连接只负责读取/写入按键配置，不等同于键盘已接入。
   - 验证方法：回到 VibeKey，“权限与触发模式”里应显示“键盘输入：已检测到 VibeKey-F3 键盘。”；或执行 `adb shell dumpsys input | grep VibeKey` 能看到 `VibeKey-F3 Keyboard`。
   - 设备重启/切换槽位后蓝牙地址可能变化，系统会留下多个“VibeKey-F3”记录；重新点按最新的条目连接即可，旧记录可在蓝牙设置中取消配对清理。
3. 在 VibeKey 内点击“连接设备”：App 会先用手机已有的连接/配对记录直连，**不需要扫描**：
   - 正在与手机保持连接（`BluetoothManager.getConnectedDevices(GATT)` 可见，例如 HID 键盘已连接）的 VibeKey 会优先直接连接；
   - 否则自动使用上次成功连接的地址；
   - 没有记录时弹出已配对 VibeKey 列表（来自系统 `bondedDevices`，自动过滤 `00:00:00:00:*` 占位地址），点选即连；
   - 只有列表为空或点对话框里的“扫描附近设备”才会执行 5 秒 BLE 扫描；扫描结果会与已配对设备合并显示。
   - 注意：**BLE 外设在已连接（尤其是作为 HID 键盘连着手机）时通常停止广播，所以扫描扫不到是正常现象**，这也是默认不再强制扫描的原因。App 与系统 HID 键盘可以同时连接同一地址。
4. 在操作条选槽位（`蓝牙1/2/3`）并点击“读取”（未读取前只能编辑本地名称/映射/底光，不能改休眠、模式或写入设备，避免默认配置覆盖设备）；读取后可调整 `休眠`、`模式`。
5. 点按按键卡片、手势格或设备上的 C1–C3 键帽打开 Studio 风格底部编辑面板：可改模式（触发模式）、标准键值（点键值框 /「更改」）、C 键 RGB 底光与按键名称，点「保存」；App 动作编辑已暂时移出面板，已有绑定不受影响。
6. 点击“写入”，等待回读校验成功提示；需要把别的槽位的按键配置搬过来时点“复制”选 `从 蓝牙X 复制`（只载入草稿，不自动写设备，仍需点“写入”）；点“恢复”经确认后会立即重置当前槽位设备配置并重新读取。
7. App 前台时可点击“开始识别”，或直接按 VibeKey 的 C1（左 Alt）按住说话、松开结束。想用豆包云端识别：在「语音转文字」右侧点「设置豆包」，填入火山引擎豆包语音 API Key（使用「豆包流式语音识别模型2.0」，资源 `volc.seedasr.sauc.duration`；旧版控制台可填 App ID + Access Token），保存后下次识别即走云端流式识别、边说边出字；不填 Key、无网络或调用失败时自动回退离线识别。
8. 第三方 App（如抖音）：先在系统设置 → 无障碍中开启“VibeKey 语音输入助手”，再回到目标输入框，点击输入框使其获得焦点，按 VibeKey C1 按住说话，松开后识别文本会自动写入输入框（覆盖提示文字后追加，不会把占位提示当成已有内容），并在顶部浮层显示“已写入当前输入框”。
   - **抖音视频流页面不用先点输入框**：直接按住说话，松开后 App 自动点开评论入口、等待评论输入框出现并在里面写入文字（仅抖音前台生效，其他 App 没有输入框时仍复制并提示长按粘贴）。
   - **发送评论**：App 的「发送 / 回车」动作仍可用，但 v0.2.9 起编辑面板暂时移除了 App 动作设置；已有绑定保持原样，新绑定需等后续恢复入口或在 pc 上位机 / 网页端配置。默认 C2 主键是 Enter + 按住说话，按它只会说话不会发送。

## 权限说明

| 权限 | 用途 | 申请时机 |
| --- | --- | --- |
| `BLUETOOTH` / `BLUETOOTH_ADMIN`（≤ API 30） | 旧系统 BLE 扫描与连接 | 运行时 |
| `BLUETOOTH_SCAN`（`neverForLocation`）/ `BLUETOOTH_CONNECT`（API 31+） | 新系统 BLE 扫描与连接 | 运行时 |
| `ACCESS_FINE_LOCATION` / `ACCESS_COARSE_LOCATION`（≤ API 30） | 旧系统 BLE 扫描要求 | 运行时 |
| `RECORD_AUDIO` | 豆包云端识别 / 系统语音识别 / 离线 Vosk 采集手机麦克风 | 运行时 |
| `INTERNET` | 仅用于豆包云端语音识别：用户在 App 内配置 Key 后才向火山引擎上传本次录音 | 安装时声明（未配置 Key 不发起请求） |
| `FOREGROUND_SERVICE`、`FOREGROUND_SERVICE_MICROPHONE` | 后台录音前台服务（类型 microphone） | 安装时声明 |
| `POST_NOTIFICATIONS`（API 33+） | 显示“语音输入待命”前台服务通知 | 运行时（可选，拒绝不影响服务启动，但通知不可见） |
| 无障碍服务（`BIND_ACCESSIBILITY_SERVICE`） | 全局接收按键、悬浮窗、读取窗口内容并写入输入框（需 `canRequestFilterKeyEvents` + `canRetrieveWindowContent`） | 用户在系统设置手动开启 |

`INTERNET` 仅服务于豆包云端语音识别（未配置 Key 不会发起请求）；未申请 `SYSTEM_ALERT_WINDOW`。原始音频不落盘：离线识别完全本机完成；云端识别时音频仅在内存中上传到火山引擎用于本次识别，不保存原始音频。识别文本与 API Key 不写日志（release 构建；debug 构建的 `DebugReceiver` 仅用于 adb 调试，语音日志只记录字节数 / 状态码 / 错误码）。豆包凭证保存在应用私有 SharedPreferences（`vibekey_voice`）中。

## 工程结构

```
Android/
├── app/src/main/assets/model-cn/     # Vosk 中文小模型（~65 MB 未压缩，首用复制到应用专属目录）
├── app/src/main/java/com/vibekey/f3/
│   ├── MainActivity.kt              # 主界面：连接、槽位、键位摘要卡片/写入、语音结果
│   ├── core/model/                  # KeyConfig、逻辑按键目录（LogicalKeyCatalog）、
│   │                                # 物理键位分组（KeyGroupCatalog：C1–C3 / L1–L3 / EC / 摇一摇）
│   ├── core/model/SlotToolbar.kt    # 设备操作条纯逻辑：槽位名 / 休眠选项与标签 / 8 种模式组合与文案 / 槽位复制合并规则
│   ├── core/hid/HidCatalog.kt       # 标准 HID 目录（键值 ↔ Android KeyEvent）
│   ├── core/mapping/BindingStore.kt # 本地映射持久化（SharedPreferences）
│   ├── core/mapping/KeyEditSession.kt # 编辑面板草稿：按目标(主键/手势/EC子动作)追踪改动与待写入；C 键 RGB 底光（含未读取时的本机偏好 RgbSetting）
│   ├── core/mapping/RgbStore.kt     # C1–C3 底光本机偏好（按槽位保存，未读取配置时也可编辑并在读取后作为待写入草稿）
│   ├── ui/KeyBoardLayout.kt         # 键位画布：设备居中 + 左右卡片 + 虚线曲线连接（无三角箭头）
│   ├── ui/KeyBoardGeometry.kt       # 设备键帽/连线锚点比例（同网页端 KEYCAP_GEO）
│   ├── ui/KeycapOverlayView.kt      # C1–C3 键帽 RGB 色块叠加 + 键帽点按
│   ├── ui/KeyGroupEditSheet.kt      # Studio 风格底部编辑面板（模式下拉、键值弹窗、C 键 RGB 底光；App 动作区暂时移除）
│   ├── ui/HsvPickerView.kt          # RGB 底光取色器：SV 饱和/明度区 + 色相条（自绘 Canvas）
│   ├── core/protocol/               # CONF 帧协议、READ/WRITE 编解码、校验器
│   ├── core/ble/                    # BleTransport 接口与 Android BLE 实现
│   ├── core/device/DeviceRepository.kt  # 配置读取、编辑、写入与回读校验
│   ├── core/voice/                  # 语音：豆包流式云端 DoubaoStreamClient / VoiceSettings +
│   │                                # 系统 SpeechRecognizer + Vosk 离线引擎（含云端失败后同音频离线兜底）
│   ├── core/voice/DoubaoStreamClient.kt # 豆包流式语音识别模型2.0：WebSocket 二进制帧协议、200ms 分帧、临时/最终文本
│   ├── core/voice/DoubaoAsrClient.kt # 【备用】极速版 flash HTTP 客户端（当前账号未开通该资源，默认不使用；保留解析与单测）
│   ├── core/voice/VoiceSettings.kt  # 豆包 API Key / AppID + Access Token 本地保存
│   ├── trigger/TriggerRouter.kt     # 标准 HID → App 动作匹配
│   ├── voice/VoiceForegroundService.kt # 麦克风前台服务 + 常驻通知
│   └── accessibility/               # 无障碍服务、悬浮层、文本注入、抖音评论入口/发送启发式（AccessibilityHeuristics）
├── app/src/debug/                   # 仅 debug：DebugReceiver、亮屏标志（不进入 release）
└── app/src/test/java/com/vibekey/f3/ # JVM 单元测试（68 个）
```

## 协议要点

- 帧头 8 字节：`CONF_MAGIC`（`0x434F4E46`，小端）+ cmd + slot + data_len（u16 LE）；slot 在帧内为 `0..2`。
- READ（`0x01`）回包为 348 字节存储镜像（`KEYC` 魔数），旧固件短包按长度分段解析，缺失尾部保留默认值。
- WRITE（`0x02`）payload 为 330 字节紧凑结构（与 READ 偏移不同），帧长 338 字节；`hid_mode` 位于 payload 偏移 329。
- 配置结构版本固定为 3，不升级版本号。
- INFO 回包格式 `VibeKey-F3|版本|电量|槽位|...`，实机固件 1.3.40 还附加 `out=...`、`R0,S0,W0,C0,E0`、`H=S0;P3;` 等字段，当前解析只取前四段，其余忽略。
- 写入状态 0 表示成功，随后必须重新 READ 同一槽位并做语义比对。

## 构建与测试

环境：JDK 17、Android SDK Platform 34 / Build-Tools 34.0.0、Gradle 8.7。

```powershell
$env:JAVA_HOME='D:\AndroidToolchain\jdk17'
$env:ANDROID_HOME='D:\AndroidToolchain\android-sdk'
$env:ANDROID_SDK_ROOT=$env:ANDROID_HOME
Set-Location 'A:\VibeKey-F3\Application\Android'

# 构建 Debug APK
& 'D:\AndroidToolchain\gradle-8.7\bin\gradle.bat' assembleDebug --no-daemon

# 运行 JVM 单元测试
& 'D:\AndroidToolchain\gradle-8.7\bin\gradle.bat' testDebugUnitTest --no-daemon

# 运行 Lint
& 'D:\AndroidToolchain\gradle-8.7\bin\gradle.bat' lintDebug --no-daemon
```

APK 输出：`Application/Android/app/build/outputs/apk/debug/app-debug.apk`。

> - `gradlew.bat` 已生成，但当前环境访问 `services.gradle.org` 下载发行包会超时，因此本地验证统一使用已安装的 Gradle 8.7。`local.properties` 仅用于本机 SDK 路径，不应提交。
> - Vosk 依赖为 `com.alphacephei:vosk-android:0.3.75@aar` + `net.java.dev.jna:jna:5.18.1@aar`，模型来自 `vosk-model-small-cn-0.22`。
> - 调试构建包含 `DebugReceiver`（`src/debug`），可通过 `adb shell am broadcast -n com.vibekey.f3/.DebugReceiver -a <ACTION>` 驱动测试；release 构建不包含。除 `DEBUG_SCAN / DEBUG_CONNECT / DEBUG_VOICE_START / DEBUG_WRITE_TEST` 外，v0.2.1 新增 `DEBUG_KEY --ei keyCode 57 --ei action 0|1 [--ei deviceId 10]`（向 `TriggerRouter` 注入一次硬件按键输入）与 `DEBUG_RESULT --es text "..."`（直接投递一次最终识别结果，用于验证浮层与第三方输入框写入）。v0.2.3 新增 `DEBUG_FAKE_CONFIG [--ei slot 0] [--ez clear true]`：不连接硬件即向界面注入一份“已读取”的示例配置（C2/L1/EC 手势、L2/L3 鼠标块、RGB 色块、摇一摇已开启），用于验证已读取状态的卡片与编辑面板；`--ez clear true` 恢复“未读取”。v0.2.7 新增 `DEBUG_SEND_ENTER`（直接调用无障碍服务的「发送 / 回车」动作并打印结果，用于验证发送链路）。注意 Android 13 上通过 adb 向后台接收器发送隐式广播需要加 `-f 0x01000000`（例如 `am broadcast -a com.vibekey.f3.DEBUG_FAKE_CONFIG --ei slot 0 -f 0x01000000`），否则系统会报 `Background execution not allowed` 丢弃广播。

## 验证状态与已知风险（2026-12-20，小米 11 Ultra / M2102K1AC / Android 13 / MIUI 14 开发版 V14.0.23.5.8.DEV）

**v0.2.16（UI 优化：卡片阴影柔和化、键位编辑弹窗居中）**

- **改动**：`themes.xml` 的 `Widget.VibeKey.Card` 去掉系统硬边投影，改为 `#ECEFF4` 细描边；新增 `values-v28/themes.xml`（API 28+）把卡片海拔设为 6dp 并用低透明度环境光 / 点光颜色（`#0F000000` / `#12000000`）得到柔和投影；`Widget.VibeKey.SummaryCard` 改为海拔 0dp + 细描边；新增颜色 `vk_card_stroke`；`dialog_edit.xml` 去掉底部面板的拖拽条与 `bg_sheet` 背景，根 `ScrollView` 改为透明并加 20/24dp 外边距，内层容器使用新 `bg_dialog_card`（四周 20dp 圆角 + 细描边）；`KeyGroupEditSheet` 由 `BottomSheetDialog` 改为居中 `Dialog`（透明窗口、`MATCH_PARENT × WRAP_CONTENT`、重力居中、遮罩 0.5、点击外部可关闭）。
- **真机验证（小米 11 Ultra，versionCode 17 / 0.2.16 实拍截图 + UI 层级核对）**：主界面区块卡片阴影柔和、描边很淡，按键小卡片扁平无投影；KEY L2 弹窗居中显示（标题、副标题、模式行、`鼠标 / 左键`、取消 / 保存），KEY C1 弹窗（含 RGB 底光区）完整居中显示、无截断、无需滚动。
- **自动化**：`assembleDebug` 成功；`testDebugUnitTest` 82 个用例全部通过（本次未改逻辑）。

**v0.2.15（键位编辑面板对齐网页端：模式始终显示、两级动作下拉、移除按键名称）**

- **改动**：`dialog_edit.xml` 移除 `nameSection / etLabel`，把原「键值」行改为 `tvActionCategory`（100dp 大类下拉）+ `tvKeyBox` + `btnPickKey`（键盘组合）或 `tvActionSub`（鼠标 / 多媒体 / 触摸板手势细分下拉）；`KeyGroupEditSheet` 移除名称输入与 `commitLabel`，模式菜单不再要求已读取，新增大类 / 细分 PopupMenu（触摸板手势由 `hid_mode==1` 控制，摇一摇仅 键盘组合/多媒体/无动作）；`KeyEditSession` 重写 `KeyEditDraft` 为 `ActionCategory + hidId/airMouse/subKey` 状态（未改动不产生变更，未知键盘块原样保留），`KeyGroupEditSession` 支持 `localMode` 且 `visibleTargets(mode)` 统一按模式过滤；新增 `KeyActionCatalog`（鼠标/多媒体/触摸板选项表、大类白名单、`sameAction`）与 `LocalModeStore`；`BindingStore` 的 `KeyBinding` 增加本地键值字段 `localAction/localModifier/localKeycode`（JSON 兼容旧记录，默认 L2=鼠标左键、L3=鼠标右键等）；`MainActivity` 未读取时卡片改用本机键值 + 本机模式显示、已读取编辑同步镜像本机、重置清空本机模式、复制同步模式；`LogicalKeyCatalog` / `KeyConfigValidator` 允许全部 C/L 键与手势使用 `AIRMOUSE`（与网页端元数据一致）。
- **真机验证（小米 11 Ultra，versionCode 16 / 0.2.15 实拍截图 + UI 层级核对）**：
  - 未读取（本地映射）：卡片徽章全部显示模式（`KEY L1–L3 常规模式`、`KEY C1/C2 常规模式`、`EC 编码器 手势模式`，仅 `摇一摇` 为未读取）；键值按本机默认块显示：L1 `F1`、L2 `鼠标 左键`、L3 `鼠标 右键`、C1 `左Alt` + `点按说话`、EC `鼠标 滚轮上 / HID 0x50 / 鼠标 中键、未设置、未设置 / HID 0x4F / 鼠标 滚轮下`、C2 `回车`。
  - 点 KEY L2：面板为 `KEY L2`、`未读取设备配置 · 键值仅保存本机`、`模式 [常规模式 ▾]` + `按下即发 / 松开即发`、`[鼠标 ▾] [左键 ▾]`、`取消 / 保存`，**无「按键名称」输入框**；模式弹窗选 `手势模式` 后显示 单击/双击/长按 三目标卡（未设置）+ `[无动作 ▾]`，取消后未落盘；大类弹窗为 `键盘组合 / 鼠标 / 多媒体 / 无动作`（hid_mode=0 时不提供触摸板手势），细分弹窗为 `左键 / 右键 / 中键 / 滚轮上 / 滚轮下 / 空中鼠标`；选 `右键` 保存后卡片立即显示 `鼠标 右键`，再改回 `左键`。
  - `DEBUG_FAKE_CONFIG` 注入已读取配置后：L1 手势模式（F1/F2/F3）、L2 `鼠标 左键`、EC 手势模式；点 L1 面板显示 `保存后进入草稿，点击“写入”后生效`、模式 `手势模式` + 三手势目标卡、动作 `键盘组合` + `F1` + `更改`；把大类切到 `鼠标` 后面板变为 `[鼠标 ▾] [左键 ▾]`（取消未保存）；测试后已执行 `--ez clear true` 清除假配置。
- **自动化**：`assembleDebug` 成功；`testDebugUnitTest` **82 个用例全部通过**（新增 `KeyActionCatalogTest` 5 个、`KeyGroupEditSessionTest` 扩充到 18 个，更新 `KeyConfigValidatorTest` / `DeviceRepositoryTest` / `TriggerMatcherTest`）。

**v0.2.14（按键与映射加卡片 + 虚线更细更浅）**

- **改动**：`activity_main.xml` 将「按键与映射」整块包进 `MaterialCardView`（`layout_marginTop=12dp`，内层 `padding=16dp`，标题改为与其他卡片一致的 16sp 加粗，去掉原先为卡片外布局加的 4dp 左右内边距与 6dp 摘要上边距）；`KeyBoardLayout.kt` 连接虚线由 1.5dp / `#98A2AD` / 4dp-3dp 改为 1dp / `#C5CCD3` / 3.5dp-3dp，保持无箭头圆头虚线。
- **验证**：`assembleDebug` 成功；`testDebugUnitTest` 68 个用例全部通过（本次未改逻辑）；APK（versionCode 15 / 0.2.14）已安装到小米 11 Ultra 并截图核对。

**v0.2.13（按键与映射区块上移到设备连接卡片正下方）**

- **改动**：`activity_main.xml` 将原位于语音卡片之后的「按键与映射」整块（标题 + 本地映射徽章、摘要、提示、键位画布、底部说明）移动到「设备连接」卡片之后、「权限与触发模式」卡片之前，上边距从 18dp 调整为与其他区块一致的 12dp；其余 id、内容与逻辑不变。
- **页面顺序**：设备连接 → 按键与映射 → 权限与触发模式 → 语音转文字 → 页脚说明。
- **验证**：`assembleDebug` 成功；`testDebugUnitTest` 68 个用例全部通过（本次未改逻辑）；APK（versionCode 14 / 0.2.13）已安装到小米 11 Ultra，安装后手机处于锁屏未重新截图，布局顺序已通过 XML 行号核对。

**已在真机验证（v0.2.12 设备操作条：槽位 / 休眠 / 模式 / 读取 / 写入 / 复制 / 恢复）**

- **改动**：`activity_main.xml` 的设备连接卡片改为 Studio 风格操作条（`蓝牙1/2/3` 槽位下拉框、休眠下拉框、模式下拉框、`读取/写入/复制/恢复` 四个胶囊按钮，移除旧 `Spinner` 与“读取配置/写入设备”按钮）；`MainActivity` 新增槽位选择确认、休眠/模式单选弹窗、复制菜单与合并草稿、恢复确认 + `CMD_RESET` + 自动重读；`DeviceRepository` 新增 `unloadConfig()` 与 `replaceDraft()`；`RgbStore` 新增 `clearSlot()`；新增纯逻辑 `SlotToolbar`（槽位名、休眠标签、8 种模式标签/匹配、复制合并规则）与 `SlotToolbarTest`。界面文案中的槽位名统一为 `蓝牙N`。
- **真机验证（小米 11 Ultra，versionCode 13 / 0.2.12 实拍截图 + UI 层级核对）**：
  - 未读取（未连接）：`设备连接` 卡片显示 `槽位 [蓝牙1 ▾]`、`休眠 [45 分钟 ▾]`（灰置）、`模式 [BR/EDR + BLE · BR/EDR·键鼠 ▾]`（灰置）、四个胶囊按钮 `读取 / 写入 / 复制 / 恢复`（对应描边绿/绿/灰/橙），无换行、无截断、无重叠。
  - `DEBUG_FAKE_CONFIG --ei slot 0 -f 0x01000000` 注入已读取配置后：休眠/模式可点；点休眠弹窗（45 分钟 / 1 小时 / 1.5 小时 / 2 小时 / 3 小时 / 永不）选 `2 小时` → 下拉显示 `2 小时 ▾`；点模式弹窗（8 项组合）选 `仅 BLE · 触摸板` → 下拉显示 `仅 BLE · 触摸板 ▾`；切到按键区核对徽章为“有未写入修改”，摘要为“蓝牙1 · 已读取（348B） · 有未写入修改”。
  - 点槽位弹窗选 `蓝牙2`（当前有未写入修改）→ 弹出“切换到 蓝牙2 / 当前有未写入的修改，切换槽位会丢弃这些修改”确认框；取消后保持蓝牙1；清除假配置后恢复未读取状态（休眠/模式置灰、默认文案）。
  - 未连接设备，因此 **复制/恢复 的真实 BLE 读槽/CMD_RESET 流程未在硬件上实测**；合并规则（保留目标槽 sleep/bt/hid 字段、复制键位与 RGB、深拷贝）和模式/休眠文案已有 4 个单测覆盖，`DEBUG_CONNECT` 连接真机后可按菜单流程复测。
- **自动化**：`assembleDebug` 成功；`testDebugUnitTest` **68 个用例全部通过**（新增 `SlotToolbarTest` 4 个）。

**v0.2.11（KEY C1–C3 卡片头部补上网页端同款 RGB 色块）状态**

- **改动**：`MainActivity.renderSummaryCard` 对 C 键始终显示 `item_key_card.xml` 的 `viewColor`（尺寸由 12dp 改为 Studio 的 16dp、圆角 4dp、右边距 5dp）：已读取时取 `cfg.keys[i]` 的 `rgbEnabled / rgbColor`，未读取时取 `RgbStore` 本机偏好（默认开 / `#20A0FF` / 15%）；开启时色块用 `0x59000000 or rgb`（35% 亮度叠白底，等同网页端 `Qt.rgba(..., 0.35)`），关闭时 `#CCCCCC`，描边 `#DDDDDD`。保存底光后 `refreshConfigSection → renderKeyCards` 即时刷新色块。
- **自动化**：`assembleDebug` 成功；`testDebugUnitTest` **64 个用例全部通过**。
- **真机状态（versionCode 12 / 0.2.11 已安装到小米 11 Ultra）**：安装后手机处于锁屏（`NotificationShade` 遮挡），未能重新截到卡片色块实拍图；此前同版本渲染路径（卡片标题、RGB 底光与 `RgbStore` 偏好）已在 v0.2.10 真机验证，解锁打开 App 后 C1/C2/C3 卡片头应分别出现浅蓝色块（未读取默认 `#20A0FF`）。

**已在真机验证（v0.2.10 C 键 RGB 底光区未读取时也显示 + 本机底光偏好）**

- **修复**：v0.2.9 的 RGB 底光仅在已读取设备配置时显示，用户在「本地映射」状态打开 `KEY C1` 看不到底光。v0.2.10 改为 C1–C3 **始终显示 RGB 底光区**；`KeyGroupEditSession.supportsRgb` 对 C 键恒为 true，新增 `RgbSetting` 与 `RgbStore`（SharedPreferences `rgb_v1_<slot>_<c1..c3>`）；未读取时默认 开 / `#20A0FF` / 15%，保存写入本机偏好；已读取时若本机偏好与设备块不同，则以本机偏好显示并作为待写入草稿（`rgbDiffersFromDevice`），`保存` → `applyDeviceChanges` 写入 `cfg.keys[i]`。未读取时副标题显示“键值、名称与底光仅保存本机”。
- **真机验证（小米 11 Ultra，versionCode 11 / 0.2.10）**：
  - 未读取状态点 KEY C1：面板出现 RGB 底光区，默认 `#20A0FF` / 15% / 开；点橙色预设 → `#FF9500`，亮度滑块拖到 25%，保存；重新打开 KEY C1 仍显示 `#FF9500` / 25%（本机偏好已持久化）。
  - `DEBUG_FAKE_CONFIG --ei slot 0 -f 0x01000000` 注入已读取配置（设备 C1 底光为蓝色 `#2F80ED`）：打开 KEY C1 显示本机偏好 `#FF9500` / 25%，同时显示模式下拉；直接保存后主界面徽章变为「有未写入修改」，草稿将把本机底光写入设备。
  - 验证后已清除假配置，并移除测试写入的 `rgb_v1_0_c1` 偏好；重新启动后本地映射（C1 左Alt/点按说话、C2 回车/发送、C3 退格）保持不变，未读取 C1 面板恢复默认 `#20A0FF` / 15%。
- **自动化**：`assembleDebug` 成功；`testDebugUnitTest` **64 个用例全部通过**（`KeyGroupEditSessionTest` 更新 2 个 RGB 用例并新增 1 个本机偏好→已读取待写入用例）。

**已在真机验证（v0.2.9 Studio 风格精简编辑面板 + C 键 RGB 底光；App 动作区暂时移除）**

- **改动**：重写 `dialog_edit.xml` 与 `KeyGroupEditSheet.kt`：去掉大块 3 列 HID 网格、6 行 App 动作列表与长提示框；改为标题 `KEY C1`、模式下拉（常规模式 / 手势模式，右侧说明按下即发/松开即发等）、键值框 + 虚线「更改」按钮（点开独立「标准键值」弹窗）、C1–C3 的 RGB 底光区（v0.2.9 仅已读取时显示，v0.2.10 起未读取也始终显示；Studio 同款 8 色圆点 + `HsvPickerView` SV 取色区/色相条 + 16 进制色值 + 0–30% 亮度滑块）、按键名称输入、取消/保存。未读取时只编辑主键（EC 为按下）。新增 `HsvPickerView.kt`、`dialog_key_picker.xml` 及 `bg_dropdown / bg_key_box / bg_dashed_btn / bg_toggle_on / bg_toggle_off`；删除 `item_action_option.xml`。
- **RGB 草稿**：`KeyEditSession.kt` 新增 `supportsRgb / rgbEnabled / rgbColor / rgbBrightness / rgbChanged`，写入 C 键主块 `cfg.keys[i]`（不改键值/动作，亮度按 30% 上限钳制），纳入 `hasDeviceChanges`。
- **真机验证（小米 11 Ultra，versionCode 10 / 0.2.9 实拍截图 + UI 层级核对）**：
  - 未读取状态点 KEY C1 卡片：面板仅显示标题 `KEY C1` + 副标题、键值框（左Alt）+ 更改、按键名称、取消/保存；无 HID 网格、无 App 动作列表、无编辑对象 tabs；点「更改」弹出「标准键值」三列弹窗，当前键左Alt 绿色高亮，取消可关闭。
  - `DEBUG_FAKE_CONFIG` 注入已读取配置后点 KEY C1：显示 模式 `常规模式 ▾` + `按下即发 / 松开即发`、键值 `左Alt`、RGB 底光（开、8 个彩色预设圆点、SV 取色区 + 色相条、`#2F80ED`、亮度 15%）；点橙色预设后色值变为 `#FF9500`，亮度滑块调到 25%，保存后主界面徽章变为「有未写入修改」；模式下拉切到「手势模式」后出现 单击/双击/长按 对象选择（均未设置），RGB 区保留且色值/亮度保持；验证后已清除假配置恢复「本地映射」。
  - 测试期间发现并修复预设色透明问题（Kotlin 6 位十六进制字面量 `0xFF3B30` 的 alpha 为 0，已改为 `0xFFFF3B30.toInt()` 等不透明 ARGB）。
- **自动化**：`assembleDebug` 成功；`testDebugUnitTest` **63 个用例全部通过**（新增 `KeyGroupEditSessionTest` 2 个：C 键 RGB 改动只写主块且超上限钳制、非 C 键 / 未读取不可编辑 RGB）。

**已在真机验证（v0.2.8 键位画布去掉三角箭头，保留虚线）**

- **改动**：保留原设备渲染图、左右两列摘要卡片与卡片到设备的虚线曲线（内容不变），仅移除虚线末端的三角形箭头（`KeyBoardLayout` 不再绘制 arrow head）；绿色提示改为“点按卡片或设备键帽编辑”。
- **真机状态（小米 11 Ultra，versionCode 9 / 0.2.8 已安装）**：设备图片居中、左右两列卡片内容与之前一致已通过实拍截图核对；最终版在还原虚线绘制的基础上仅删除了三角箭头绘制（`KeyBoardLayout` 只保留 `drawPath` 虚线曲线），该版本安装后手机已锁屏，尚未二次截图确认，解锁打开 App 即可看到“保留虚线、无三角箭头”的最终效果。
- **自动化**：`assembleDebug` 成功；`testDebugUnitTest` **61 个用例全部通过**。

**v0.2.7（抖音自动找评论输入框 + 发送 / 回车动作）当前状态**

- **已实现**：识别结果到达且无可用输入框、前台为抖音时，自动点击评论入口 → 轮询等待可编辑输入框（最多约 2.4 秒）→ 点按聚焦并 `ACTION_SET_TEXT` 写入；新增 App 动作「发送 / 回车」（`ACTION_IME_ENTER` 优先，失败回退点击可见的“发送 / 发布 / 提交”按钮）；新增纯逻辑 `AccessibilityHeuristics` 及单测。
- **自动化**：`assembleDebug` 成功；`testDebugUnitTest` **61 个用例全部通过**（新增 `AccessibilityHeuristicsTest` 3 个 + `TriggerMatcherTest` 中 Enter→`SEND_ENTER` 匹配与 JSON 往返断言）。
- **真机安装**：APK（versionCode 8 / 0.2.7）已通过 `adb install -r` 安装到小米 11 Ultra（覆盖安装成功），无障碍服务随后自动重连（日志 `accessibility connected; fgsStarted=true`）。
- **待验证（真机被锁屏挡住）**：安装后手机处于锁屏界面（需指纹 / PIN 解锁），无法用 adb 进入抖音验证自动打开评论面板与写入、也无法验证真机发送结果；需要解锁后按下面步骤实测：① 抖音视频流页面直接 `DEBUG_RESULT --es text "测试评论"` 或按住说话，观察日志 `no editable input on Douyin; trying to open comment panel` → `click Douyin comment entry score=... ok=true` → `comment input found after ...ms; writing transcript` → `result inject outcome=Inserted(...)`；② 评论框有文字后执行 `DEBUG_SEND_ENTER`（或配置「发送 / 回车」键）验证评论是否发出。

**已在实网 / 真机验证（v0.2.6 豆包流式语音识别模型2.0）**

- **真实 Key 资源探测（PC 直连）**：用真实 API Key 对 WebSocket `wss://openspeech.bytedance.com/api/v3/sauc/bigmodel_async` 握手——`volc.seedasr.sauc.duration` 与 `volc.seedasr.sauc.concurrent` 均返回 **101 Switching Protocols**，`volc.bigasr.sauc.duration`（旧 1.0）返回 403；标准版 submit `volc.seedasr.auc` 返回 `20000000 OK`（但文档要求公网音频 URL，App 无法直接上传本地录音）。结论：该 Key 已具备「豆包流式语音识别模型2.0」权限，不需要「大模型录音文件极速版识别」(`volc.bigasr.auc_turbo`)。
- **流式协议实网识别（PC，中文 TTS 语音）**：按二进制协议（Full Client Request JSON + 200 ms Audio Only 帧 + 末尾负包）发送 4.68 秒「你好，这是一次语音识别测试，今天天气怎么样？」16 kHz 单声道 WAV，服务端逐帧返回逐步增长的识别文本（`flags=0001`），最后 `flags=0011` 的最后一包返回完整文本并带标点；验证了分帧、序号（从 2 开始）、结束包与结果解析。
- **真机流式链路（小米 11 Ultra，已保存真实 Key）**：`DEBUG_VOICE_START` → 0.5 秒内日志 `cloud stream: ready`（OkHttp WebSocket 握手 + 配置帧成功）→ 2.2 秒后 `DEBUG_VOICE_STOP` → `cloud stream: captured 69632 bytes, sending final frame` → `cloud stream: final textLength=0` → `Error(未识别到内容)`（测试时手机处于锁屏、未对人说话），无任何云端错误（说明真机握手/资源授权/协议均正常）。需要用户解锁对麦克风说话验证真实识别文本。
- **自动化**：`assembleDebug` 成功（新增 OkHttp 4.12.0 依赖）；`testDebugUnitTest` 57 个用例全部通过（新增 `DoubaoStreamProtocolTest` 5 个：配置 JSON、Full Client Request 头/长度、带序号音频帧与结束帧、服务端 partial/final/result 列表/空文本解析、错误帧与业务错误码）。

**已在实网验证（v0.2.5 豆包失败原因可视化）**

- **真实 Key 诊断**：用真实 API Key 直连 `openspeech.bytedance.com/api/v3/auc/bigmodel/recognize/flash`（静音 WAV 探针，不涉及用户录音）：该 Key 返回 **HTTP 403 / `X-Api-Status-Code: 45000030` / `[resource_id=volc.bigasr.auc_turbo] requested resource not granted`**；对照无效 UUID / 垃圾串返回 **HTTP 401 / `45000010` / `Invalid X-Api-Key`**。结论：Key 本身有效，是账号 / 项目没有开通「大模型录音文件极速版识别」（`volc.bigasr.auc_turbo`）或 Key 与已开通服务不在同一项目。
- **失败原因上屏**：`DoubaoAsrClient` 增加 `45000010`（API Key 无效）、`45000030`（未开通极速版识别或项目无权限）等文案映射；`VoiceSessionManager` 新增 `cloudError: StateFlow<String?>`，云端失败回退时界面引擎行显示“上次云端识别失败：豆包识别失败：未开通「大模型录音文件极速版识别」或 API Key 所属项目无权限（45000030）”，设置弹窗“当前状态”里也显示同一原因；保存 / 清除豆包配置或下次云端成功时自动清空。日志已确认新文案与流程（`cloud: failed (豆包识别失败：未开通「大模型录音文件极速版识别」或 API Key 所属项目无权限（45000030）); falling back to offline with same audio`）。
- **自动化**：`assembleDebug` 成功；`testDebugUnitTest` 52 个用例全部通过（`DoubaoAsrClientTest` 增补 `45000010` / `45000030` 映射断言）。

**已在真机验证（v0.2.4 豆包云端语音识别）**

- **设置入口**：真机核对「语音转文字」新增的识别引擎行与「设置豆包 / 修改设置」按钮；设置对话框（说明文字 + API Key + 旧版 App ID / Access Token + 当前状态 + 清除 / 取消 / 保存）显示正常。保存测试 Key 后引擎行变为“豆包云端（火山引擎 · API Key）”、按钮变“修改设置”，`run-as cat shared_prefs/vibekey_voice.xml` 仅写入 `doubao_api_key`；点「清除」后 prefs 变为空 `<map />`、按钮恢复“设置豆包”。
- **云端请求 + 同音频离线兜底**：用**无效测试 Key** 通过 `DEBUG_VOICE_START` / 1.8s / `DEBUG_VOICE_STOP` 走真实网络请求，日志依次为 `cloud: using Doubao ASR (API Key)` → `cloud: captured 57344 bytes, uploading` → `cloud: failed (豆包识别失败（45000010）); falling back to offline with same audio` → `offline: unpacking model for cloud fallback` → `offline: model ready for cloud fallback pcm (57344 bytes)` → 静音 PCM 识别为 `Error(未识别到内容)`；全程约 3.5 秒，未出现崩溃。注：45000010 为无效凭证返回的状态码（未在公开错误码表确认具体文案，仅记录在 logcat，不展示给用户）。
- **未配置 Key 的离线路径**：清除测试 Key 后再次 `DEBUG_VOICE_START/STOP`，日志为 `recognizer candidates: default=false` → `no system recognizer; using offline engine` → `offline: startListening` → `offline: final committed=0`，Vosk 正常启动与结束，无回归。
- **自动化**：`assembleDebug` 成功；`testDebugUnitTest` 52 个用例全部通过（新增 `DoubaoAsrClientTest` 6 个：WAV 头/长整型字段、请求 JSON（新/旧凭证 uid）、凭证有效性、成功响应解析（result.text / utterances 兜底）、401/业务状态码/空文本/非法 JSON 错误映射）。

**已在真机验证（v0.2.3 按键页改版）**

- **Studio 同款键位画布**：真机截图核对“未读取”与 `DEBUG_FAKE_CONFIG` 注入示例配置后的“已读取”两种状态——设备渲染图居中，左列 `KEY L1–L3` + `摇一摇`，右列 `KEY C1` / `EC 编码器` / `KEY C2` / `KEY C3`；7 条带箭头的虚线曲线从卡片侧边中点指向设备对应键位（L1–L3 左侧凸起、C1–C3 键帽右缘、EC 右缘），卡片文字无截断。已读取状态：C1/C2/C3 键帽叠加 RGB 蓝 / 绿 / 橙底光，C1 `左Alt · 按住说话`，C2 手势 `回车 / 退格 / Esc`，L1 手势 `F1 / F2 / F3`，L2/L3 `鼠标左键 / 右键`，EC 手势五段，摇一摇 `已开启 · F8`；未读取状态显示 `未读取` 徽章与本地映射。
- **键帽热点可点**：真机点按设备 C1 键帽打开 `编辑 KEY C1`（常规模式分段按钮 + 键帽 HID 网格）；点按 C2 键帽打开 `编辑 KEY C2`（手势模式选中 + 编辑对象三张手势摘要卡：单击 回车 / 双击 退格 / 长按 Esc）。底部编辑面板的编辑对象 chips、键帽 HID 选中态、App 动作卡片选中态、按键名称输入亦在真机核对。
- **页头 / 启动图标**：由锁头矢量图改为 Studio 同款蓝色圆角方块 `Vibe / Key-F3` 图标（`ic_app_studio.png`，按 Studio `appicon.png` 重绘为 512px 清晰版），真机页头截图核对清晰。
- **自动化**：`assembleDebug` 成功；`testDebugUnitTest` 46 个用例全部通过（新增 `KeyGroupEditSessionTest` 7 个：显示目标随模式/加载状态变化、未读取不写设备、只改名称不标脏、仅改 HID 不重写其他块、非键盘块配 App 动作强制写标准 HID、切换模式不改块、打开不保存不产生修改）。

**v0.2.38（协议核对：修复自定义轨迹校验，归一化异常字段）**
- 对照网页端 `js/00-original.js`、上位机 `workers/config_worker.py` / `native_config.cpp` 与固件 `dfu_device.c`：CONF 帧头（magic `0x434F4E46` LE + cmd + slot + len LE）、命令号（READ 0x01 / WRITE 0x02 / RESET 0x03 / INFO 0x05）、READ 348B 结构体偏移与 WRITE 330B 紧凑偏移均一致。
- 修复 `KeyConfigValidator` 触摸板手势码仍限制 1–5 导致「自定义轨迹」(6) 无法保存/写入的问题，现允许 1–6；补上 `air_mouse_mode/speed/dir`、`shake_sens` 范围校验。
- `KeyConfigCodec.parseRead` 对擦除态/越界值按固件与上位机默认值归一化（air_mouse_mode/speed 0–2→1，air_mouse_dir 0–3→0，shake_enabled 仅 1 才开，shake_sens 0–2→1），避免旧固件/擦除 flash 被当成「已开启摇一摇」或把脏值写回。
- 已知差异（BLE 通道设计使然）：Android 只发 330B WRITE 且不实现网页端新增的 `0x09 CMD_TP_GET` / `0x0A CMD_TP_SET` 每卡触摸板 profile 与 494B 尾部自定义轨迹（BLE READ 固件固定回 348B）；固件对 330B 写入保留这些字段不被覆盖，因此不会破坏网页端录制的轨迹/参数，但 Android 端暂无每卡触摸板参数与轨迹录制入口；RGB 实时预览 `0x06/0x07` 也未实现（颜色随「写入」下发）。
- `versionCode 39 / 0.2.38` 构建成功、单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra。

**v0.2.37（补齐空中鼠标设置与触摸板自定义轨迹选项，对齐网页端）**
- 编辑弹窗新增「空中鼠标」设置区（对齐网页端 `airMouseHTML`）：当前分组任一键块为「鼠标 → 空中鼠标」时显示，包含「空中鼠标触发方式」（单击切换 / 按住移动 / 短按/长按）与「灵敏度」（慢 / 中 / 快）三段按钮，选中态为浅绿底 + 绿边 + 绿字；手势模式选中「长按」且长按为空中鼠标时，触发方式固定显示「按住移动（长按激活）」，与网页端 `fixedHold` 一致。
- `KeyGroupEditSession` 记录 `airMouseMode` / `airMouseSpeed`，已读取配置时变更写入草稿并随「写入」下发；未读取时通过新增 `AirMouseStore` 按槽位保存本机偏好（复制槽位同步、恢复默认清空）。
- 触摸板手势补上网页端已有的「自定义轨迹」（code 6），其余鼠标 / 多媒体 / 触摸板选项逐项与网页端 `MOUSE_KEYS` / `MEDIA_KEYS` / `TP_GESTURES` 对齐。
- `versionCode 38 / 0.2.37` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra。

**v0.2.36（下拉弹层圆角收紧）**
- 自绘下拉弹层圆角 12dp→8dp，选项行圆角 8dp→6dp，居中对话框圆角 20dp→14dp，整体观感更利落。
- `versionCode 37 / 0.2.36` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra。

**v0.2.35（自绘下拉/选择弹层，替换系统默认 PopupMenu 与单选对话框）**
- 新增 `ui/OptionPicker.kt` 与 `bg_option_menu.xml` / `bg_option_row_selected.xml` / `bg_option_row_normal.xml` / `bg_dialog_sheet.xml`：对齐网页端 `.sel-pop` 白底圆角卡片 + 1dp 浅灰描边；选项为纯文本行，当前项浅绿底 `#E7F6EE` + 深绿加粗文字，其余深色文字、无系统单选圆圈/方形复选勾；禁用项降透明度。
- 主页操作条「槽位 / 休眠 / 模式（两段）/ 复制」由默认 `MaterialAlertDialogBuilder` 单选/列表对话框改为锚定在触发胶囊正下方的自绘下拉弹层，超出屏幕边缘自动收进 8dp 边距内，带阴影与 320dp 最大宽度。
- 键位编辑弹窗（`KeyGroupEditSheet`）的「模式 / 动作大类 / 二级动作 / 虚拟键盘目标」及 EC 行复用的下拉全部改用 `OptionPicker.showAnchored`，支持副标题（蓝牙协议栈说明）与禁用项（触摸板需触摸板模式、未知键值）。
- 「休眠」选项改为当前值高亮，副标题说明直接显示在弹层选项中；「模式」第二步继续复用同一弹层。
- `versionCode 36 / 0.2.35` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra（安装后设备处于 AOD 锁屏，未取得新界面截图）。

**v0.2.34（操作条按钮收矮，观感更紧凑）**
- 右上角「连接设备」按钮高度 36→30dp，左右内边距 14→12dp，字号 12.5→12sp，圆角 8→7dp（与下拉框一致）。
- 读取 / 写入 / 复制 / 恢复四个胶囊按钮高度 38→30dp，圆角 19→15dp，字号 13→12.5sp，按钮间距 6→5dp，操作条两行间距 10→8dp；整体与 26dp 下拉框比例更协调。
- `versionCode 35 / 0.2.34` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra（安装后设备处于 AOD 锁屏，未取得新界面截图）。

**v0.2.33（桌面名称加 -F3 + 空态去横线 + 标题随页面滚动）**
- `strings.xml` 的 `app_name` 改为 `VibeKey-F3`，桌面图标下方名称同步显示 `VibeKey-F3`。
- 未连接/未读取卡片的空态占位不再显示「—」横线，改为空白灰色内容块（保留 22dp 高度）。
- 顶部标题区（图标 + VibeKey-F3 + 副标题）移入 ScrollView 作为首个内容项，随整页一起滚动，修复滚动到一半时标题固定遮挡/切割键位卡片的问题。
- `versionCode 34 / 0.2.33` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra（安装后设备处于 AOD 锁屏，未取得新界面截图）。

**v0.2.32（未连接/未读取时键位卡片不再显示本地假数据）**
- `renderSummaryCard` 在 `cfg == null` 时不再使用本机草稿/默认值渲染：所有卡片（L1–L3、C1–C3、EC、摇一摇）徽章统一显示灰色「未读取」，内容区只显示一个灰色占位「—」（仍可点开编辑本机草稿）。
- 未读取时 C1–C3 标题色块统一为 `#CCCCCC`，产品图键帽叠加层不再绘制本地 RGB 色块（保持中性微光），避免把本机偏好当成设备数据展示。
- `versionCode 33 / 0.2.32` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra；真机截图核对：所有卡片为「未读取 / —」，键帽无假色块，标题为 VibeKey-F3。

**v0.2.31（标题文案调整 + 移除卡片动作标签与画布底部说明）**
- 顶部标题 `VibeKey` → `VibeKey-F3`，副标题去掉开头重复的 `F3 `，改为「手机端配置与语音工作台」。
- 常规模式键值块不再显示右侧 App 动作标签（如「点按说话」「发送」）；手势行/EC 手势格中的动作值保留。
- 删除键位画布下方「按键名称与 App 动作保存在本机；标准 HID 键值与触发模式写入设备…」整段说明。
- `versionCode 32 / 0.2.31` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra（安装后设备处于 AOD 锁屏，未取得新界面截图）。

**v0.2.30（移除两张卡片底部提示）**
- 移除按键卡片底部的「键值不一致 · 点按写入」和摇一摇卡片的「设备未开启摇一摇」两条 amber 提示（`MainActivity` 不再向卡片 footer 写入 warning）；键值不一致时动作文字仍以 amber 显示。
- `versionCode 31 / 0.2.30` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra（安装后设备处于 AOD 锁屏，未取得新界面截图）。

**v0.2.29（操作条下拉框加长 + 标签与选项字号统一）**
- 槽位 / 休眠 / 模式下拉框左右内边距由 7/6dp 调整为 10/8dp，矩形横向拉长一些、比例不再局促。
- 槽位 / 休眠 / 模式标签字号 10→11sp，与框内选项文字（11sp）一致。
- `versionCode 30 / 0.2.29` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra（安装后设备处于 AOD 锁屏，未取得新界面截图）。

**v0.2.28（倒三角缩小圆角化 + 工具栏三组左右对齐按钮行）**
- 下拉箭头由 9×5dp 直角三角缩为 7×4dp 圆角三角（三处圆角路径），`drawablePadding` 调为 5dp。
- 操作条三组控件（槽位 / 休眠 / 模式）改为独立横向编组，中间用等权占位撑开，使首组贴左、模式框贴右，整体左右边界与下方「读取 / 写入 / 复制 / 恢复」按钮行对齐。
- `versionCode 29 / 0.2.28` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra（安装后设备处于 AOD 锁屏，未取得新界面截图）。

**v0.2.27（操作条下拉框高度与三角箭头对齐网页端）**
- 槽位 / 休眠 / 模式下拉框高度 30→26dp，左右内边距收紧为 7dp/6dp，去掉文字里的 `▾` 字符，改用网页端同款绿色实心三角矢量图（`ic_dropdown_arrow.xml`，9×5dp，`#07C160`，drawablePadding 4dp）；USB 槽固定模式文本不显示箭头。
- `versionCode 28 / 0.2.27` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra（安装后设备处于 AOD 锁屏，未取得新界面截图）。

**v0.2.26（按反馈收紧操作条下拉框 + 左列上移）**
- `槽位 / 休眠 / 模式` 下拉框改为按文字自适应宽度（移除模式框的 `weight=1` 拉伸），高度 32→30dp、内边距与字号同步收紧（10/11sp），避免模式框右侧大片留白。
- 左列 `KEY L1–L3` 居中编组整体上移 14dp（`摇一摇` 仍贴底），更贴近设备键位高度。
- 真机截图核对：工具栏三个下拉框宽度贴合文案，产品图 C1–C3 键帽已显示黄/蓝 RGB 色块，左列位置正常。
- `versionCode 27 / 0.2.26` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra。

**v0.2.25（亮度拖动条对齐网页端 + L 列加宽 + 产品键帽 RGB 色块）**
- 新增 `BrightnessSliderView` 替换 Material `Slider`：10dp 圆角浅灰轨道、按比例用当前 RGB 颜色填充、18dp 白底圆钮 + 3dp 当前色描边，支持点击与拖动，外观对齐网页端 `.rgb-track/.rgb-fill/.rgb-knob`（量程仍沿用设备 0–30）。
- 左右列权重由 48/52 调整为 50/50，左侧 `KEY L1–L3` 卡片整体加宽约 4–5dp。
- 产品图 C1–C3 键帽叠加层在未读取设备配置时改用本机 `RgbStore` 底光偏好（与卡片色块同源），启用时以约 45% 不透明度绘制当前 RGB 色块，修复本地映射/未连接状态下产品图无色块的问题。
- `versionCode 26 / 0.2.25` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra（安装后设备处于 AOD 锁屏，未取得新界面截图）。

**v0.2.24（键位画布进一步对齐网页端：小圆角 + 左右等宽卡片）**
- 圆角对齐网页端：外层区块卡片 18→12dp，按键摘要卡 12→8dp，灰色键值块/EC 数值条/手势小卡 6→4dp，模式徽章 8→4dp。
- 列宽由 41/59 改为 48/52（与网页端左 232 / 右 252 近似等比），左侧 `KEY L1–L3` 卡片不再明显偏窄；左列三卡纵向间距 8dp、居中编组与设备图齐平，`摇一摇` 仍贴左下角；右侧卡片间距同为 8dp。
- 卡片标题恢复网页端冒号（`KEY L1:`、`KEY C1:`、`EC 编码器:`、`摇一摇:`）；模式徽章恢复网页端同款实心绿底白字（`#07C160`），未读取/关闭徽章仍为浅灰。
- `versionCode 25 / 0.2.24` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra。

**v0.2.23（左列卡片纵向居中 + 灰色内容块整体变矮）**
- 左列 `KEY L1/L2/L3` 改为独立编组、在画布内垂直居中（与居中的设备图大致齐平），`摇一摇` 仍钉在左下角；左列容器改为 `FrameLayout`，`addColumnCards` 支持「前几卡居中编组 + 末卡贴底」。
- 卡片内灰色内容块统一压矮：普通键值块 28→22dp（文字 10sp、上下 1dp 内边距），手势/EC 行 24→22dp（EC 行值条 22→20dp），EC 三格手势小卡 34→28dp。
- `versionCode 24 / 0.2.23` 构建成功、90 项单测通过、`lintDebug` 0 error，APK 已安装到小米 11 Ultra（安装后手机处于锁屏，未截图）。

**v0.2.22（左列间隙收紧 + EC 摘要卡对齐网页端）**
- 左列 `KEY L1/L2/L3` 不再用均分弹簧撑开（间隔固定 6dp，靠上紧凑排列），`摇一摇` 改为像网页端一样钉在画布左下角；左/右列宽度按网页端比例分为 41/59（右侧 EC 与 C 卡片更宽，减少截断）。
- EC 摘要卡按网页端 `js/11-cards.js` + `css/08-ec-icons.css` 重做：每行左侧为 12dp 动作图标（旋转 / 按压旋转 / 按压，取自网页端同款 PNG，上/压上镜像），右侧为独立灰色数值条；手势模式“按下”行改为三格横向小卡（单击 / 双击 / 长按），顺序为 正转 → 按压正转 → 按下三格 → 按压反转 → 反转；常规模式为 正转 → 按下 → 反转。新增 `item_ec_row.xml`、`item_ec_gesture_row.xml` 与 `drawable-nodpi/ec_ic_{rot,press,prot}.png`。
- `versionCode 23 / 0.2.22` 构建成功并安装到小米 11 Ultra；安装后手机在 AOD/锁屏，未取得真机截图。

**v0.2.21（恢复虚线三列画布 + 缩小设备图与卡片）**
- 按用户反馈撤回 v0.2.20 的「设备展示台 + 两列通栏」画布：恢复 `KeyBoardLayout` 三列画布与虚线曲线连接（左 L1–L3/摇一摇，右 C1/EC/C2/C3，无三角箭头），设备图 64×177dp（比旧版 80×220dp 更小），两侧卡片内边距/字号/键值块/手势行/EC 行整体收紧；EC 卡片改回紧凑纵向行。
- `versionCode 22 / 0.2.21` 构建成功并 `adb install -r` 安装到小米 11 Ultra；安装后手机处于 AOD/锁屏，尚未取得真机截图核对。

**v0.2.20（移除操作条槽位提示 + 移动端键位画布重做，已在 v0.2.21 撤回画布部分）**
- 删除 `tvActiveSlot`、`updateActiveSlotText` 及全部调用；操作条只保留单行槽位/休眠/模式和四个胶囊按钮。
- 画布去掉旧三列与交叉虚线，改为设备展示台（渐变 + 柔光圆环，设备键帽点按保留）+ 左右成对两列（L1–L3 / C1–C3）+ EC/摇一摇通栏；手势行纵向三行；EC 通栏瓦片重排；卡片、徽章、键值块改柔和浅色与统一圆角。`KeyBoardLayout.kt` 已删除。
- `versionCode 21 / 0.2.20` 构建成功，90 项单测全部通过，`lintDebug` 0 error；APK 已 `adb install -r` 安装到小米 11 Ultra。安装后手机处于数字密码锁屏，无法用 adb 解锁进入 App，故本版未取得真机截图核对；解锁打开 App 后即可看到新画布。

**已在真机验证（v0.2.19，小米 11 Ultra）**
- 未连接主界面实机截图核对：顶栏 `按键配置 ● 未连接 [连接设备]` 下方直接是单行操作条 `槽位 [蓝牙1 ▾] 休眠 [45 分钟 ▾] 模式 [双模 · BR/EDR 键鼠 ▾]` + 读取/写入/复制/恢复 + 槽位提示；原“上次连接的设备…”描述和“尚未读取/本地映射/点按卡片…”摘要块已移除，模式文案在单行内完整显示不再截断。
- `versionCode 20 / 0.2.19` 构建成功；单元测试新增 USB 槽解析（INFO slot=4）、Repository 槽位 3 读写、网页端 12-22 模式文案/蓝牙栈过滤/HID 二级选择，全部通过；`lintDebug` 无 error。
- 连接态与模式/槽位弹窗的真机点按受手机数字密码锁屏阻挡（测试中途锁屏且电量 1%），待解锁后补测；USB 槽真机读取与自动切槽逻辑已按网页端配置实现并覆盖单测。

**已在真机验证（v0.2.18，小米 11 Ultra）**
- **合并布局**：原「设备连接」「按键与映射」两卡合并为单张「按键配置」卡片，顶栏显示 `按键配置 ● 未连接 [连接设备]`，点击后真机直连成功（BLE · MTU 360，读取槽位 1 配置 348B）。
- **已连接态**：状态点变绿、状态文字「已连接」、按钮变「断开连接」；绿色设备胶囊显示 `VibeKey-F3 v1.3.88 · 电量 99%`，下方一行 `设备槽位：蓝牙1 · 连接：BLE · MTU 360`；操作条（槽位/休眠、模式、读取/写入/复制/恢复）与下方三列键位画布、摘要/「已读取」徽章在同一张卡片内连续排布，无重复标题卡片。
- `versionCode 19 / 0.2.18` 构建成功，87 项单测全部通过，`lintDebug` 无 error。

**已在真机验证（v0.2.17，小米 11 Ultra）**
- **EC 弹窗**：与网页端截图逐项核对——标题行「模式 手势模式 ▾」、五段分组（常规滚动上 / 按压滚动上 / 按下三手势卡 + 提示 + 动作行 / 常规滚动下 / 按压滚动下）、底部提示与「虚拟键盘 / 取消 / 保存」；切到常规模式显示 `旋转 上 / 按下（动作）/ 旋转 下`；点「双击」手势卡后卡片高亮、动作行前缀与虚拟键盘目标同步变为「双击」。
- **虚拟键盘**：从 EC 底部「虚拟键盘」打开，目标下拉列出 `常规滚动上 / 按压滚动上 / 单击(或当前手势) / 常规滚动下 / 按压滚动下`；在「常规滚动上」点 `LCtrl` → 该行立即变为 `键盘组合 · LCtrl`，再点 `C` → `LCtrl+C` 且修饰键/主键同时高亮；再点 `C` 取消主键保留 `LCtrl`；左右手切换显示 `RCtrl/RShift/RAlt/RWin` 且不清已选修饰位；「清除」后该行变为 `无动作`。C1 弹窗的「手动」打开虚拟键盘时目标预选 `KEY C1 · 主键` 且 `LAlt` 高亮。
- 87 项单测（含新增 HID 目录/组合键/虚拟键盘状态用例）全部通过，`lintDebug` 无 error；网页端 `js/17-vkbd.js`、`js/15-capture-edit.js` 语法检查通过且 `index.html` 已含 EC 弹窗与 `vkbd-fab` 虚拟键盘入口（本次未改网页端）。

**已在真机验证（v0.2.2）**

- **无需扫描直连（v0.2.2）**：手机 HID 键盘 `CA:01:33:D5:11:4E` 在线时点击“连接设备”，日志 `known: GATT connected=[CA:01:33:D5:11:4E]`，App 直接连接该地址，约 2.5 秒内完成 GATT 连接、MTU 360、INFO 与槽位 1 配置读取（348B），全程没有触发 `BLE startScan`；成功地址写入 `vibekey_ble` 的 `last_address/last_name`，供后续“上次使用”直连。仅存在已配对记录时，点“连接设备”会直接列出已配对设备供点选，而不是先扫 5 秒。

- **系统 HID 键盘接入**：在系统蓝牙设置中配对并点按 VibeKey-F3 后，`HidHostService` 连接成功（`CA:01:33:D5:11:4E: 2`），系统注册 `VibeKey-F3 Keyboard`、`VibeKey-F3 Consumer Control` 等输入设备；App 首页“键盘输入：已检测到 VibeKey-F3 键盘。”。
- **实体 Alt 键触发语音**：抖音前台时实际按下 VibeKey 物理 C1（左 Alt），无障碍 `onKeyEvent` 收到 `key=57 deviceName=VibeKey-F3 Keyboard handled=true`；按下即开始离线识别、松开结束，日志出现实时 `partial` 与最终 `Result`，顶部悬浮层显示“正在听… 松开结束”。
- **后台麦克风**：抖音前台时 `VoiceForegroundService` 保持 `isForeground=true`，实际按键语音采集未被静音，离线识别正常产出部分结果和最终结果。
- **第三方输入框写入**：抖音评论输入框（`CommentMentionEditText`，`app:id/eny`）获得焦点后，识别结果通过无障碍 `ACTION_SET_TEXT` 成功写入输入框，悬浮层显示“已写入当前输入框”。修复了两个问题：① 无障碍配置缺少 `canRetrieveWindowContent`，此前读不到窗口节点，总是退回“已复制”；② 空输入框把占位提示“留下你的友善评论吧”当作已有文本拼接，现通过 `isShowingHintText/hintText` 识别并避免拼接。
- **无焦点兜底（v0.2.2 行为，v0.2.7 起抖音前台会改为自动打开评论面板再写入，见上）**：抖音视频流页面没有可编辑焦点时，结果会复制到剪贴板并提示“未找到可编辑输入框，已复制，请长按输入框粘贴”。
- **BLE 配置通道**：直连、MTU 360、INFO、3 个槽位 READ、非当前槽位 WRITE+回读校验+还原均通过（v0.2.0 实测，v0.2.1 协议未改）。
- **离线语音**：系统无可用 `SpeechRecognizer`（小米组件缺失、Google 服务不可见且网络不通），自动切换 Vosk 离线中文模型；本机前台与抖音前台均能识别真实语音并返回结果。
- **自动化**：`assembleDebug` 成功；`testDebugUnitTest` 39 个用例全部通过；`lintDebug` 通过（0 errors，68 warnings，主要为硬编码文案与国际化提示）。

**尚未完成 / 已知风险**

- **真机对人说话的最终文本待用户实测**：流式协议已在 PC 用真实 Key + 中文 TTS 语音实测返回完整文本，真机也已确认 WebSocket 握手/配置/音频帧/结束包/最终响应链路正常（锁屏状态下静音得到 `final textLength=0`）；用户解锁后对手机说话即可验证 App 内的实时字幕与最终文字（以及额度扣减）。如真机报未开通流式模型，请到火山引擎控制台「选择模型并开通」中确认「豆包流式语音识别模型2.0」处于已开通状态，并确认与 API Key 同一项目。
- **当前只使用 `volc.seedasr.sauc.duration`（小时版）**：如账号只开通了并发版 `volc.seedasr.sauc.concurrent`，需要把 `DoubaoStreamClient` 的 `resourceId` 改为并发版（当前真机 Key 两个资源均可用，未做设置项开关）。若企业账号只开放了「大模型录音文件极速版识别」（`volc.bigasr.auc_turbo`），可改回 `DoubaoAsrClient` 的 flash 接口（代码与单测仍在）。
- **流式临时结果未做增量去重**：服务端 `result_type=full` 每次返回截至当前的完整文本，App 直接显示 `result.text`；未处理 `enable_nonstream` 二遍识别（最终包可能比临时结果多一词，属正常）。云端失败自动回退离线时界面文案为“<失败原因>\n已回退本地离线识别，请稍候…”，失败原因同时保留在引擎行与设置弹窗的“上次云端识别失败”。
- **v0.2.3 画布与编辑面板的完整硬件走查**：新画布与编辑面板已用 `DEBUG_FAKE_CONFIG` 注入示例配置在真机核对（见上），但尚未连接实体 VibeKey-F3 读取 / 写入后再走一遍；模式切换、编辑保存后标脏与“写入设备”按钮联动目前由 `KeyGroupEditSessionTest` 单测覆盖，BLE 读写协议本身沿用 v0.2.2 已验证代码、未改动。
- **一次完整的“实体键 + 输入框聚焦”联调**：实体 Alt 触发语音识别（抖音视频流页面）与“结果→评论框写入”（调试注入文本）两条链路已分别实测通过；还差在评论框聚焦状态下用实体 C1 按一次完成合并验证（逻辑上只会走已测通的同一路径）。
- **C1 的 HFP 预热**：固件在物理 C1 按下时会尝试建立/预热 HFP 音频链路；当前手机只与 VibeKey 建立了 BLE 连接，无经典 HFP 配对，实测不影响手机麦克风；若以后同时配对经典蓝牙/HFP，C1 可能抢占音频通道，此时建议把语音动作改到 C2 或侧键。
- **蓝牙地址轮换**：设备重启/切换槽位后会换蓝牙地址，系统会累积多个“VibeKey-F3”配对条目；需要用户在系统蓝牙设置中点按当前条目重新建立 HID 连接，App 能检测并提示未检测到键盘，但不会替用户自动配对/连接 HID。
- **离线识别准确率**：`vosk-model-small-cn-0.22` 为轻量模型，安静环境短句可用，嘈杂环境或长句准确率有限；且模型使 APK 增至约 67 MB，与最初“极轻量”目标有取舍。
- **其他键盘误触发**：当前所有硬件键盘的按键（`deviceId > 0`）都会参与映射匹配；若同时连接普通蓝牙键盘，其 Alt/Enter 也会触发语音，后续可按输入设备名（`VibeKey-F3 Keyboard`）进一步限定。
- **抖音自动评论入口依赖文本/描述匹配（v0.2.7）**：抖音不同版本的无障碍树可能变化（例如“评论”入口描述为空、或视频文案中恰好含“评论”），最坏情况会点到视频区域或找不到入口，此时自动回退复制提示；评论面板打开后若输入框节点延迟超过约 2.4 秒也会回退。发送动作优先 `ACTION_IME_ENTER`，部分 App 若返回成功但实际未发送（或把回车当换行），再按发送键/手动点发送按钮即可；`DEBUG_SEND_ENTER` 与真实抖音页面尚未在真机验证（锁屏）。
- **平台与构建**：Android 14 后台麦克风/前台服务限制、release 构建与签名未验证；`POST_NOTIFICATIONS` 未授权时前台服务通知可能不可见；界面硬编码文案未迁移到 `strings.xml`。
- 调试构建的 `DebugReceiver` 与 `DEBUG_RESULT` 仅存在于 debug 包，release 不包含；设备配置写入后已还原，未改动系统语音识别设置（`settings put secure` 仍指向小米原组件）。

## 后续可做

- 在评论框聚焦状态下用实体 C1 按一次做最终合并验证。
- 按输入设备名限定只响应 `VibeKey-F3 Keyboard`，避免其他蓝牙键盘误触发。
- 如需要后台自动拉起 HID 连接，可在 App 内引导用户到蓝牙设置或评估 `BluetoothHidHost` 连接 API 的可行性（需要系统权限，普通应用不可直接调用）。
- 若需要压缩体积：去掉 `armeabi-v7a`（仅保留 `arm64-v8a`）约可减少 9 MB，或替换为更小的流式中文模型；也可在首次使用时按需下载模型。
- 将界面硬编码文案迁移到 `strings.xml`，补齐多语言与无障碍标签。
- 签名 release 构建（开启混淆/资源压缩进一步减小 APK）与安装包体积核对。