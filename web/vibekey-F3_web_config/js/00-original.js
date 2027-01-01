// ============================================================
// 协议常量 (与 config_worker.py / 固件一致)
//  08-27: 新增槽位字段(buf[5]=0~2) + 休眠时间(sleep_min)
//  08-31: 新增设备信息握手 CMD_QUERY(0x05)
// ============================================================
const CONF_MAGIC = 0x434F4E46;  // 'CONF'
const KEYC_MAGIC = 0x4B455943;  // 'KEYC'
const CMD_READ   = 0x01;
const CMD_WRITE  = 0x02;
const CMD_RESET  = 0x03;
const CMD_QUERY  = 0x05;        // 设备信息握手: 返回 "VibeKey-F3|版本|电量|槽位\n"
const CMD_RGB    = 0x06;
const CMD_TP_GET = 0x09;        // 12-21 v2: 读某卡独立触摸板 profile (payload=[card], 回 176B)
const CMD_TP_SET = 0x0A;        // 12-21 v2: 写某卡独立触摸板 profile (payload=[card][176B], 回状态 1B)
const CMD_LED    = 0x04;      // LED 灯效下发 (USB 通道, payload=1字节状态)

// 12-21: C1-C3 / L1-L3 常规键与手势均允许 airmouse(用户要求: 与 L1/EC 对齐)；
//   C/L 手势里的 airmouse = 每触发切换一次空中鼠标开关(固件 air_mouse_key_toggle)。
const ACTIONS = { 0: 'none', 1: 'keyboard', 2: 'mouse', 3: 'multimedia', 4: 'airmouse', 5: 'touchpad' };
const ACTION_IDS = { 'none': 0, 'keyboard': 1, 'mouse': 2, 'multimedia': 3, 'airmouse': 4, 'touchpad': 5 };

// 12-19: 新增 touchpad(5) —— 触摸板模拟(HID 触摸屏手势注入, 刷短视频等场景用)。
//   keycode = 手势码: 1=上滑 2=下滑 3=左滑 4=右滑 5=点击; 整槽参数在配置尾部 @332..347(tp_*)。
const TP_GESTURES = [
  { value: 1, text: '上滑' }, { value: 2, text: '下滑' },
  { value: 3, text: '左滑' }, { value: 4, text: '右滑' },
  { value: 5, text: '点击' }, { value: 6, text: '自定义轨迹' },
];
function tpGestureText(code) {
  const g = TP_GESTURES.find(x => x.value === code);
  return g ? g.text : ('未知手势(' + code + ')');
}

// 09-27: 键块元数据 —— 驱动"通用键块渲染器"，避免为 17 个键块各写一套 UI。
//   path   : config 内的取值路径(数组用 .0/.1/.2)
//   label  : 界面标题
//   allow  : 允许的动作类型(决定动作下拉的选项)
//   rgb    : 是否有 RGB 底光硬件(仅 C1-C3 有; 其余字段存而不用, 固件忽略)
//   capture: 是否提供"按键捕获"按钮
const KEY_BLOCKS = [
  // ---- C 键：主键(常规模式) + 手势三件套 ----
  { path: 'keys.0', label: 'KEY C1 主键（常规模式）', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: true,  capture: true },
  { path: 'keys.1', label: 'KEY C2 主键（常规模式）', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: true,  capture: true },
  { path: 'keys.2', label: 'KEY C3 主键（常规模式）', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: true,  capture: true },
  { path: 'c_tap.0', label: 'C1 手势·单击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'c_dbl.0', label: 'C1 手势·双击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'c_lng.0', label: 'C1 手势·长按', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'c_tap.1', label: 'C2 手势·单击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'c_dbl.1', label: 'C2 手势·双击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'c_lng.1', label: 'C2 手势·长按', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'c_tap.2', label: 'C3 手势·单击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'c_dbl.2', label: 'C3 手势·双击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'c_lng.2', label: 'C3 手势·长按', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  // ---- L 键：常规键 + 手势三件套(12-21 起 L1/L2/L3 均允许 airmouse) ----
  { path: 'l_key.0', label: 'KEY L1 主键（常规模式）', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'l_key.1', label: 'KEY L2 主键（常规模式）', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'l_key.2', label: 'KEY L3 主键（常规模式）', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'l_tap.0', label: 'L1 手势·单击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'l_dbl.0', label: 'L1 手势·双击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'l_lng.0', label: 'L1 手势·长按', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'l_tap.1', label: 'L2 手势·单击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'l_dbl.1', label: 'L2 手势·双击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'l_lng.1', label: 'L2 手势·长按', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'l_tap.2', label: 'L3 手势·单击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'l_dbl.2', label: 'L3 手势·双击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'l_lng.2', label: 'L3 手势·长按', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  // ---- EC 编码器(旋转是离散步进, 无手势概念; 按下支持模式) ----
  { path: 'ec_cw',    label: 'EC 正转一步', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  // 10-05: 按压滚动上/下 —— 手势模式下「按住旋钮旋转」。此前只有 config/读写/摘要卡,
  //   漏了这里的元数据 ⇒ 弹窗里那两行拿不到 label 与 allow(会显示成裸 path + 空动作下拉)。
  { path: 'ec_cw_press',  label: 'EC 按压滚动上', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'ec_press', label: 'EC 按下（常规模式）', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'ec_ccw',   label: 'EC 反转一步', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'ec_ccw_press', label: 'EC 按压滚动下', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'ec_press_tap', label: 'EC 按下·手势单击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'ec_press_dbl', label: 'EC 按下·手势双击', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  { path: 'ec_press_lng', label: 'EC 按下·手势长按', allow: ['none','keyboard','mouse','multimedia','touchpad','airmouse'], rgb: false, capture: true },
  // ---- 摇一摇 ----
  { path: 'shake_key', label: '摇一摇触发键', allow: ['none','keyboard','multimedia'], rgb: false, capture: true },
];

// 各功能区包含的键块(用于分区渲染)
const KEY_GROUPS = [
  { title: 'KEY C1 / C2 / C3（主键 · 三手势）', modeKey: 'c_mode', modePaths: ['c_mode.0','c_mode.1','c_mode.2'],
    modeLabels: ['C1 模式','C2 模式','C3 模式'],
    blocks: ['keys.0','c_tap.0','c_dbl.0','c_lng.0',
             'keys.1','c_tap.1','c_dbl.1','c_lng.1',
             'keys.2','c_tap.2','c_dbl.2','c_lng.2'] },
  { title: 'KEY L1 / L2 / L3（主键 · 三手势）', modeKey: 'l_mode', modePaths: ['l_mode.0','l_mode.1','l_mode.2'],
    modeLabels: ['L1 模式','L2 模式','L3 模式'],
    blocks: ['l_key.0','l_tap.0','l_dbl.0','l_lng.0',
             'l_key.1','l_tap.1','l_dbl.1','l_lng.1',
             'l_key.2','l_tap.2','l_dbl.2','l_lng.2'] },
  // 10-05: 新增 ec_cw_press / ec_ccw_press（按压滚动，手势模式下按住旋钮旋转）；
  //   gestureOnlyBlocks = 仅在手势模式(ec_press_mode==1)下渲染 —— 它们在常规模式下不生效，
  //   一直显示会让用户"配了没反应"（与上位机的显隐规则保持一致）。
  { title: 'EC 编码器（正转 / 按压滚动 / 按下 / 反转）', modeKey: 'ec_press_mode', modePaths: ['ec_press_mode'],
    modeLabels: ['EC 按下模式'],
    gestureOnlyBlocks: ['ec_cw_press','ec_ccw_press'],
    blocks: ['ec_cw','ec_cw_press','ec_press','ec_ccw','ec_ccw_press',
             'ec_press_tap','ec_press_dbl','ec_press_lng'] },
  { title: '摇一摇（Shake）', modeKey: null, modePaths: [], modeLabels: [],
    blocks: ['shake_key'] },
];

// 08-27: 与上位机 UI 命名对齐 (底层协议名仍为 KEY3/4/5)
const KEY_NAMES = ['KEY C1', 'KEY C2', 'KEY C3'];

// 修饰键位图
const MODIFIERS = [
  { bit: 0x01, label: 'LCtrl', name: '左 Ctrl' },
  { bit: 0x02, label: 'LShift', name: '左 Shift' },
  { bit: 0x04, label: 'LAlt', name: '左 Alt' },
  { bit: 0x08, label: 'LWin', name: '左 Win' },
  { bit: 0x10, label: 'RCtrl', name: '右 Ctrl' },
  { bit: 0x20, label: 'RShift', name: '右 Shift' },
  { bit: 0x40, label: 'RAlt', name: '右 Alt' },
  { bit: 0x80, label: 'RWin', name: '右 Win' },
];

// HID 键码表 (键码与 KeyConfigManager.cpp 一致)
// 12-09: 方向键的显示名改成箭头(原来是 Right/Left/Down/Up 英文, 用户要求用箭头)。
//        这张表只影响**显示**(webFormatShortcut / 卡片摘要 / 键码下拉), 键码本身没动;
//        虚拟键盘的键帽表 VKBD_ROWS 早就是 ←↑↓→, 两边现在一致。
const HID_KEYS = [
  { text: '无', value: 0 },
  { text: 'A', value: 4 }, { text: 'B', value: 5 }, { text: 'C', value: 6 },
  { text: 'D', value: 7 }, { text: 'E', value: 8 }, { text: 'F', value: 9 },
  { text: 'G', value: 10 }, { text: 'H', value: 11 }, { text: 'I', value: 12 },
  { text: 'J', value: 13 }, { text: 'K', value: 14 }, { text: 'L', value: 15 },
  { text: 'M', value: 16 }, { text: 'N', value: 17 }, { text: 'O', value: 18 },
  { text: 'P', value: 19 }, { text: 'Q', value: 20 }, { text: 'R', value: 21 },
  { text: 'S', value: 22 }, { text: 'T', value: 23 }, { text: 'U', value: 24 },
  { text: 'V', value: 25 }, { text: 'W', value: 26 }, { text: 'X', value: 27 },
  { text: 'Y', value: 28 }, { text: 'Z', value: 29 },
  { text: '1', value: 30 }, { text: '2', value: 31 }, { text: '3', value: 32 },
  { text: '4', value: 33 }, { text: '5', value: 34 }, { text: '6', value: 35 },
  { text: '7', value: 36 }, { text: '8', value: 37 }, { text: '9', value: 38 },
  { text: '0', value: 39 },
  { text: 'Enter', value: 40 }, { text: 'Esc', value: 41 },
  { text: 'Backspace', value: 42 }, { text: 'Tab', value: 43 },
  { text: 'Space', value: 44 }, { text: '-', value: 45 }, { text: '=', value: 46 },
  { text: '[', value: 47 }, { text: ']', value: 48 }, { text: '\\', value: 49 },
  { text: ';', value: 51 }, { text: "'", value: 52 }, { text: '`', value: 53 },
  { text: ',', value: 54 }, { text: '.', value: 55 }, { text: '/', value: 56 },
  { text: 'CapsLock', value: 57 },
  { text: 'F1', value: 58 }, { text: 'F2', value: 59 }, { text: 'F3', value: 60 },
  { text: 'F4', value: 61 }, { text: 'F5', value: 62 }, { text: 'F6', value: 63 },
  { text: 'F7', value: 64 }, { text: 'F8', value: 65 }, { text: 'F9', value: 66 },
  { text: 'F10', value: 67 }, { text: 'F11', value: 68 }, { text: 'F12', value: 69 },
  { text: 'PrintScreen', value: 70 }, { text: 'ScrollLock', value: 71 },
  { text: 'Pause', value: 72 }, { text: 'Insert', value: 73 }, { text: 'Home', value: 74 },
  { text: 'PageUp', value: 75 }, { text: 'Delete', value: 76 }, { text: 'End', value: 77 },
  { text: 'PageDown', value: 78 }, { text: '→', value: 79 }, { text: '←', value: 80 },
  { text: '↓', value: 81 }, { text: '↑', value: 82 },
];

// 多媒体键码 (常用)
/* ⚠️ 这张表必须与【桌面版 Main.qml 的 mmModel】和【固件 consumer 描述符】三处一致。
 *
 * 11-10 修订：原来这里多列了「浏览器主页 0x8A / 邮件 0x8A / 搜索 0xE6」——
 *   ① 主页和邮件填的是**同一个值** 0x8A（0x8A 实际是 AL Email Reader，即"邮件"），
 *      选哪个都触发同一个动作；
 *   ② 真正的"主页/搜索"是 0x223 / 0x221（AC Home / AC Search），**超出 8 位**，
 *      而配置帧里 keycode 只有 1 字节，装不下 ⇒ 选了也发不出去。
 *   ⇒ 统一收敛成这 7 个 8 位标准用法（与桌面版完全一致），不再提供发不出去的选项。 */
const MEDIA_KEYS = [
  { text: '音量+', value: 0xE9 }, { text: '音量-', value: 0xEA },
  { text: '静音', value: 0xE2 }, { text: '播放/暂停', value: 0xCD },
  { text: '下一曲', value: 0xB5 }, { text: '上一曲', value: 0xB6 },
  { text: '停止', value: 0xB7 },
];

// 鼠标键码
// 键值必须与固件一致: Firmware/src/main.c:1749-1751
//   EC_KC_WHEEL_UP=0x05 / EC_KC_WHEEL_DOWN=0x06
// (QML Main.qml:466-486 同样按 1/2/4/5/6 映射)。曾误用 USB HID 标准的 8/16,
//  导致设备里的 5/6 在下拉里找不到对应项 -> 细分显示空白。
const MOUSE_KEYS = [
  { text: '左键', value: 1 }, { text: '右键', value: 2 },
  { text: '中键', value: 4 }, { text: '滚轮上', value: 5 },
  { text: '滚轮下', value: 6 },
];

// 08-27: 自动休眠档位 (0=永不)
const SLEEP_OPTIONS = [45, 60, 90, 120, 180, 0];

// ============================================================
// 主题切换 (深色 / 浅色 / 跟随系统)
// ============================================================
const THEME_KEY = 'vibekey-theme';
/* 01-01: 主题按钮改为纯图标(无文字, 现位于侧边栏底部「更多」上方), 这里只保留模式名用于悬停提示 */
const THEME_NAMES = { dark: '深色', light: '浅色', auto: '跟随系统' };
const THEME_NEXT = { dark: 'light', light: 'auto', auto: 'dark' };

function applyTheme(theme) {
  const root = document.documentElement;
  if (theme === 'auto') {
    root.dataset.theme = window.matchMedia('(prefers-color-scheme: dark)').matches ? 'dark' : 'light';
  } else {
    root.dataset.theme = theme;
  }
  const btn = document.getElementById('themeBtn');
  if (btn) {
    /* data-mode 控制显示哪枚图标(深色=月亮 / 浅色=太阳 / 跟随系统=显示器);
       data-tip 供统一 .vk-tip 气泡显示当前模式与点击切换提示, 同时同步 aria-label */
    const name = THEME_NAMES[theme] || THEME_NAMES.auto;
    btn.dataset.mode = theme;
    btn.setAttribute('data-tip', '当前：' + name + '，点击切换主题');
    btn.setAttribute('aria-label', '切换主题（当前：' + name + '）');
  }
}

function cycleTheme() {
  const current = localStorage.getItem(THEME_KEY) || 'auto';
  const next = THEME_NEXT[current] || 'dark';
  localStorage.setItem(THEME_KEY, next);
  applyTheme(next);
}

// 跟随系统模式下, 系统主题变化时自动切换
window.matchMedia('(prefers-color-scheme: dark)').addEventListener('change', () => {
  if ((localStorage.getItem(THEME_KEY) || 'auto') === 'auto') applyTheme('auto');
});

// ============================================================
// 状态
// ============================================================
let port = null;
let reader = null;
let writer = null;
let keepReading = false;
let isBusy = false;
let rxBuffer = new Uint8Array(0);  // 全局接收缓冲区
let rxResolve = null;               // 等待数据的 Promise resolver

// 12-21: 当前编辑槽位 0~3 (0~2=蓝牙1~3, 3=USB 独立第 4 槽，固件已独立存储)
let currentSlot = 0;
// 12-21: USB 槽视图 = 当前选中的是第 4 槽（与固件 slot 3 一一对应）
var usbSlotView = false;
var usbSlotLastMode = 0;
/* 槽位显示名：0~2 → 蓝牙1~3，3 → USB */
function slotName(i) {
  return (i === 3) ? 'USB' : ('蓝牙' + (i + 1));
}
// 08-31: 设备信息 (握手查询得到)
let deviceInfo = { name: '', version: '', battery: -1, slot: -1 };
// 设备上次上报的活跃蓝牙槽位。用于检测"设备端真正切换槽位"(相对上次上报发生变化)，
// 避免轮询把用户手动选择的编辑槽位弹回 (09-01 修复: 手动选槽被 5s 轮询覆盖)。
let lastReportedDeviceSlot = -1;

// 12-03: 三个槽位的配置快照，供「复制」用。
//   from='device'  = 刚从设备读回 / 刚写入生效的内容
//   from='session' = 切槽前留下的编辑内容（可能还没写入）
//   null           = 本次会话没碰过这个槽（复制时只能现场读设备）
// 为什么要它: setSlot() 切槽会立刻 readConfig()（丢弃未保存的编辑），
//   没有快照的话「在槽1 改完 → 切到槽2 → 想复制槽1」就复制不到刚改的东西。
// 为什么"切槽前"的快照总比设备内容新: 用户刚看过/改过它，时间上更近，取新的更符合直觉。
let slotCache = [null, null, null, null];

/* 深拷贝配置（纯数据对象，JSON 足够；不用 structuredClone 是为了兼容旧浏览器） */
function cloneConfig(c) {
  return JSON.parse(JSON.stringify(c));
}


// ============================================================
// 配置数据结构（09-27 扩展：完整对齐固件 key_config_storage_t，sizeof 304）
//
// 9 字节键块（与固件 key_config_t 一一对应）：
//   { action_type, modifier, keycode, reserved, rgb_en, r, g, b, bri }
// 键块的三种用途：
//   · 常规键（按下/松开直通）：keys[](C1-C3) / l_key[](L1-L3) / ec_cw / ec_press / ec_ccw
//   · 手势键（该键"模式"选"手势"时生效）：*_tap(单击) / *_dbl(双击) / *_lng(长按)
//   · 摇一摇快捷键：shake_key
// ⚠️ 只有 C1-C3 有 RGB 底光硬件；其余键块的 rgb_* 字段固件存而不用。
// ⚠️ 每个键由 KEY_BLOCKS 的 path 定位（数组形式用 '数组名.下标'，如 'c_dbl.0'）。
// ============================================================
// 10-05: 新增可选参数 modifier（默认 0，向后兼容所有旧调用）。
// 用途：EC 按压滚动默认是 LCtrl+[ / LCtrl+]，需要带修饰键，而原签名只能给 action/keycode。
function mkKey(name, action, keycode, rgb, modifier) {
  return {
    name: name || '',
    action: action || 'none',
    modifier: modifier || 0,
    keycode: keycode || 0,
    rgb_enabled: !!rgb,
    rgb_color: 0x20A0FF,
    rgb_brightness: 15,
  };
}

function mkTpDefaultProfile() {
  return { tp_enabled: 1, tp_travel_pct: 45, tp_start_pct: 75, tp_step_ms: 10,
           tp_duration_ms: 200, tp_tap_ms: 60, tp_cooldown_ms: 120, tp_hold_ms: 20,
           tp_custom_count: 0, tp_custom_interval_ms: 10, tp_custom_pts: [] };
}
let config = {
  // ---- 头部 ----
  air_mouse_mode: 1,     // 0=单击切换 1=按住移动 2=短按/长按
  air_mouse_speed: 1,    // 0=慢 1=中 2=快
  air_mouse_dir: 0,      // 0=0° 1=90° 2=180° 3=270°
  sleep_min: 45,         // 0=永不; 45~240 合法
  // ---- 摇一摇 ----
  shake_enabled: 0,
  shake_sens: 1,         // 0=轻 1=适中 2=用力
  shake_key: mkKey('摇一摇', 'none', 0, false),
  // ---- C1 / C2 / C3 ----
  keys: [
    mkKey('KEY C1', 'keyboard', 0, true),
    mkKey('KEY C2', 'keyboard', 0, true),
    mkKey('KEY C3', 'keyboard', 0, true),
  ],
  c_mode: [0, 0, 0],                             // 0=常规(直通) 1=手势
  c_tap: [mkKey(), mkKey(), mkKey()],            // 手势·单击(独立存储)
  c_dbl: [mkKey(), mkKey(), mkKey()],            // 手势·双击
  c_lng: [mkKey(), mkKey(), mkKey()],            // 手势·长按
  // ---- L1 / L2 / L3 ----
  l_mode: [0, 0, 0],
  l_key: [
    mkKey('KEY L1', 'airmouse', 0, false),       // 历史默认: L1=空中鼠标开关
    mkKey('KEY L2', 'mouse', 1, false),          // 历史默认: L2=鼠标左键(按住保持)
    mkKey('KEY L3', 'mouse', 2, false),          // 历史默认: L3=鼠标右键
  ],
  l_tap: [mkKey(), mkKey(), mkKey()],
  l_dbl: [mkKey(), mkKey(), mkKey()],
  l_lng: [mkKey(), mkKey(), mkKey()],
  // ---- EC 编码器（10-05: 默认值对齐固件 key_config.c 的出厂默认）----
  //   ⚠️ 原为正转/反转 = none（无动作），与固件的"滚轮上/下"不一致 —— 若"未读取就写入"
  //      会把设备的正转/反转写成无动作。现统一为固件默认值。
  ec_cw:    mkKey('EC 正转', 'mouse', 5, false),          // 固件: MOUSE 0x05 滚轮上
  ec_press: mkKey('EC 按下', 'mouse', 4, false),          // 中键
  ec_ccw:   mkKey('EC 反转', 'mouse', 6, false),          // 固件: MOUSE 0x06 滚轮下
  ec_press_mode: 1,                                      // 1=手势（固件默认）
  ec_press_tap: mkKey('EC 按下·单击', 'mouse', 4, false),  // 手势单击=中键（与常规体验一致）
  ec_press_dbl: mkKey('EC 按下·双击', 'none', 0, false),
  ec_press_lng: mkKey('EC 按下·长按', 'none', 0, false),
  // ---- 10-05 新增：EC 按压滚动（手势模式下按住旋钮旋转）----
  //   固件默认 = KEYBOARD + modifier 0x01(LCtrl) + keycode 0x2F('[') / 0x30(']')
  ec_cw_press:  mkKey('EC 按压滚动上', 'keyboard', 0x2F, false, 0x01),
  ec_ccw_press: mkKey('EC 按压滚动下', 'keyboard', 0x30, false, 0x01),
  // ---- 诊断: 本次 READ 回包实际长度(用于判断固件新旧, 不参与写入) ----
  raw_len: 0,
  /* 11-25: 每槽独立的蓝牙开关与 HID 通道（默认与固件兜底一致） */
  hid_transport: 1,     /* 0=BLE 1=BR/EDR */
  bt_en_flags: 3,       /* bit0=BR/EDR bit1=BLE */
  /* 12-19: 触摸板模拟参数(整槽共用, 默认/范围与固件 key_config.h 一致) */
  /* 12-19: HID 模式(每槽): 0=键鼠模式(默认, 无触摸集合) 1=触摸板模式(含 Touch Screen) */
  hid_mode: 0,
  tp_enabled: 1,
  tp_travel_pct: 45,
  tp_start_pct: 75,
  tp_step_ms: 10,
  tp_duration_ms: 200,
  tp_tap_ms: 60,
  tp_cooldown_ms: 120,
  tp_hold_ms: 20,
  /* 12-21: 自定义轨迹(每槽独立, 与固件结构体 @348..511 对应) */
  tp_custom_count: 0,
  tp_custom_interval_ms: 10,
  tp_custom_pts: [],   /* 扁平数组 [x0,y0,x1,y1,...], 0..32767 */
  /* 12-21 v2: 每张按键卡片独立的触摸板参数 profile (0=C1 1=C2 2=C3 3=L1 4=L2 5=L3 6=EC)
     —— 与固件 key_config_tp_profile_t(176B) 对应, 通过 CMD_TP_GET/SET(0x09/0x0A) 读写 */
  /* 12-28: 0..6 卡片参数/轨迹, 7..14 EC 各动作块独立自定义轨迹卡(参数仍共用 6=EC) */
  tp_profiles: Array.from({length: 15}, mkTpDefaultProfile),
};

// ---- 路径访问工具（'c_dbl.0' → config.c_dbl[0]）----
function getBlock(path) {
  const parts = String(path).split('.');
  let o = config;
  for (const p of parts) { if (o == null) return null; o = o[p]; }
  return o;
}
function setBlock(path, val) {
  const parts = String(path).split('.');
  let o = config;
  for (let i = 0; i < parts.length - 1; i++) { o = o[parts[i]]; if (o == null) return; }
  o[parts[parts.length - 1]] = val;
}
function getMeta(path) { return KEY_BLOCKS.find(b => b.path === path) || { label: path, allow: [], rgb: false, capture: false }; }

let capturingPath = '';   // 09-27: 路径式捕获（'' 表示当前未在捕获；原 capturingIndex 已废弃）
let captureMods = 0;

// ============================================================
// 日志 & Toast
// ============================================================
function log(msg, type = '') {
  const panel = document.getElementById('logPanel');
  const time = new Date().toLocaleTimeString('zh-CN', { hour12: false });
  const line = document.createElement('div');
  line.className = 'log-line ' + type;
  line.innerHTML = `<span class="log-time">[${time}]</span>${msg}`;
  panel.appendChild(line);
  panel.scrollTop = panel.scrollHeight;
}

/* 12-21: 清空通信日志 */
function clearCommLog() {
  const panel = document.getElementById('logPanel');
  if (panel) panel.innerHTML = '';
}

function toast(msg, type = 'info') {
  const el = document.getElementById('toast');
  el.textContent = msg;
  el.className = 'toast ' + type + ' show';
  setTimeout(() => el.classList.remove('show'), 3000);
}

// ============================================================
// 槽位 & 休眠 (08-27)
// ============================================================
/* 固件版本门控：USB 独立槽位与蓝牙 BLE OTA 需 >= 2.0.0（与上位机一致） */
function vkCurFwVersion() {
  return (deviceInfo && deviceInfo.version) || (typeof otaFwVersion === 'string' ? otaFwVersion : '') || '';
}
function vkFwVersionAtLeast(v, major, minor, patch) {
  if (!v) return false;
  const m = String(v).match(/(\d+)\.(\d+)(?:\.(\d+))?/);
  if (!m) return false;
  const a = parseInt(m[1], 10), b = parseInt(m[2], 10), c = parseInt(m[3] || '0', 10);
  return a > major || (a === major && (b > minor || (b === minor && c >= patch)));
}
function vkUsbSlotSupported() {
  return vkFwVersionAtLeast(vkCurFwVersion(), 2, 0, 0);
}

/* 12-31: 旧固件配置写入兼容。
 * 固件接收配置帧的缓冲上限 CONF_PKT_MAX 随版本演进（超长帧会被静默丢弃、不回包，
 * 网页端于是报 “设备拒绝配置 (resp[0]=-1)”）：
 *   v1.4.5+          : CONF_PKT_MAX=512 -> payload 494（含触摸板自定义轨迹）
 *   v1.3.40 ~ 1.4.4  : CONF_PKT_MAX=384 -> payload 330（含触摸板模拟参数 + HID 模式）
 *   < v1.3.40        : CONF_PKT_MAX=336 -> payload 317（含 HID 通道 + 蓝牙开关）
 * 固件对 WRITE 是按 data_len 分段判读的，发短包即安全降级（新字段保持设备现值）。 */
var VK_WRITE_PAYLOAD_LADDER = [494, 330, 317];
var vkWritePayloadMax = 0;   // 最近一次成功写入的 payload 长度（重新连接/升级后清零）
function vkTpProfilesSupported() {
  const v = vkCurFwVersion();
  if (!v) return true;       // 版本未知先按支持处理，读不到会自动回退
  return vkFwVersionAtLeast(v, 1, 4, 5);   // 每卡独立触摸板参数 v1.4.5 引入
}
function vkWritePayloadForVersion() {
  const v = vkCurFwVersion();
  if (!v) return VK_WRITE_PAYLOAD_LADDER[0];   // 版本未知先发全量，失败自动降级
  if (vkFwVersionAtLeast(v, 1, 4, 5)) return 494;
  if (vkFwVersionAtLeast(v, 1, 3, 40)) return 330;
  return 317;
}

/* 12-21: 槽位下拉的「USB」(value=3) = 纯界面视图（只查看/改配置），不写 0x08、不重启设备；
   选蓝牙槽 0/1/2 = 切回蓝牙槽位视图并回读该槽配置（设备处于 USB 模式时也可直接改配置，不动设备模式）。
   设备真实模式由固件开机判定（插着 USB → USB 麦克风模式，没插 → 蓝牙模式）。 */
function setSlot(idx, silent) {
  /* 12-21: 0~3 都是真实槽位（3=USB 独立第 4 槽，固件按 slot=3 独立读写）；
     固件 < 2.0.0 无第 4 槽，USB 入口隐藏并拒绝选择 */
  if (idx === 3 && !vkUsbSlotSupported()) idx = 0;
  if (idx < 0 || idx > 3) idx = 0;
  if (currentSlot === idx) {
    usbSlotView = (idx === 3);
    updateSlotUI();
    return;
  }
  /* 11-?? 切走前先把当前编辑内容存快照 —— 下面这句 readConfig() 会把编辑区
     整个换成新槽的内容，不存就再也拿不到了（"改完槽1 切到槽2 复制槽1"会复制到旧值）。 */
  if (slotCache[currentSlot]) {
    slotCache[currentSlot] = { cfg: cloneConfig(config), from: 'session' };
  }
  currentSlot = idx;
  usbSlotView = (idx === 3);
  updateSlotUI();
  log('已切换到 ' + slotName(idx) + ' 槽位', 'info');
  // 切槽即读取该槽配置(丢弃当前未保存的编辑内容), 与上位机 setSlot 一致
  if (!silent) readConfig();
}

function updateSlotUI() {
  /* 12-20: 槽位改为下拉(#slotSel) —— 这里只回写选中值, 切槽动作由 onchange 触发
     12-21: 0~2=蓝牙1~3, 3=USB 独立槽；固件 < 2.0.0 时隐藏 USB 选项 */
  const sel = document.getElementById('slotSel');
  if (!sel) return;
  const usbOk = vkUsbSlotSupported();
  const usbOpt = sel.querySelector('option[value="3"]');
  if (usbOpt) {
    usbOpt.hidden = !usbOk;
    usbOpt.disabled = !usbOk;
    usbOpt.style.display = usbOk ? '' : 'none';
  }
  if (!usbOk && currentSlot === 3) currentSlot = 0;
  const tip = usbOk ? '选择要配置的槽位（蓝牙 1~3 / USB）' : '选择要配置的槽位（蓝牙 1~3）';
  sel.setAttribute('data-tip', tip);
  const lab = document.querySelector('label[for="slotSel"]');
  if (lab) lab.setAttribute('data-tip', tip);
  sel.value = String(currentSlot);
  usbSlotView = (currentSlot === 3);
}

function setSleepMin() {
  config.sleep_min = parseInt(document.getElementById('sleepMin').value);
  if (isNaN(config.sleep_min)) config.sleep_min = 0;
  log('休眠时间: ' + sleepLabel(config.sleep_min) + ' (写入后生效)', 'info');
}

function sleepLabel(min) {
  if (min <= 0) return '永不';
  if (min % 60 === 0) return (min / 60) + ' 小时';
  if (min === 90) return '1.5 小时';
  return min + ' 分钟';
}

function updateSleepUI() {
  const sel = document.getElementById('sleepMin');
  sel.value = String(config.sleep_min);
}

// ============================================================
// Web Serial 连接
// ============================================================

let manualConnecting = false;    // 用户手动连接进行中: 自动连接让出串口, 避免同端口被重复 open
let autoConnecting = false;      // autoConnectUsb 正在打开/校验端口
let lastSerialOpenError = null;  // openSerialPort 最近一次失败原因(用于日志/区分「已打开」)
let otaAbortPromise = null;      // 取消 OTA 时挂起的 writer.abort()

// 打开一个 SerialPort (设置波特率/DTR/RTS + 等待就绪 + 清空输入缓冲区), 成功返回 true
async function openSerialPort(p) {
  lastSerialOpenError = null;
  try {
    await p.open({ baudRate: 115200, dataBits: 8, stopBits: 1, parity: 'none' });
    try { await p.setSignals({ dataTerminalReady: true, requestToSend: true }); } catch (e) { /* 部分设备不需要 */ }
    await sleep(400);
    // 清空输入缓冲区
    try {
      const dr = p.readable.getReader();
      while (true) {
        const { value, done } = await Promise.race([
          dr.read(),
          new Promise(res => setTimeout(() => res({ value: undefined, done: true }), 150))
        ]);
        if (done || !value) break;
      }
      dr.releaseLock();
    } catch (e) { /* ignore */ }
    return true;
  } catch (e) {
    lastSerialOpenError = e;
    return false;
  }
}

// 尽量把串口关干净: close 可能因流刚释放/仍短暂锁定而失败, 重试几次; 已关闭视为成功
async function closePortSafely(p) {
  if (!p) return true;
  for (let i = 0; i < 3; i++) {
    try {
      await p.close();
      return true;
    } catch (e) {
      if (e && e.name === 'InvalidStateError' && /already closed/i.test(e.message || '')) return true;
      if (i < 2) await sleep(60);
    }
  }
  return false;
}

// 端口打开后的通用后续: 更新 UI + 启动读循环 + 握手查询 + 读取当前槽配置
async function onPortOpened() {
  vkWritePayloadMax = 0;   // 12-31: 新会话重新按固件版本选写入包长
  document.getElementById('statusDot').classList.add('connected');
  document.getElementById('statusText').textContent = '已连接';
  document.getElementById('connectBtn').style.display = 'none';
  document.getElementById('connMenuBtn').style.display = 'none';
  document.getElementById('disconnectBtn').style.display = 'inline-flex';
  if (typeof setKeyCardsVisible === 'function') setKeyCardsVisible(true);   // 12-20: 已连接 → 显示左右摘要卡片
  setControlsBusy(false);
  updateLedChannel();
  updateOtaControls();
  keepReading = true;
  readLoop();
  const info = await sendQuery();
  if (info && info.name) {
    applyDeviceInfo(info, false);
    if (info.slot >= 1 && info.slot <= 4) {
      currentSlot = info.slot - 1;
      usbSlotView = (currentSlot === 3);
      updateSlotUI();
      lastReportedDeviceSlot = info.slot;
      log('设备当前槽位: ' + slotName(currentSlot), 'info');
    }
    if (otaCancelReconnectPending) {
      otaCancelReconnectPending = false;
      setOtaStatus('传输已取消，设备已回退旧固件，可重新开始升级');
    }
  }
  setTimeout(readConfig, 300);
  /* 12-20: 配置读完后刷新一次 USB 音频模式开关（之后随 5 秒轮询更新） */
  setTimeout(() => { if (typeof usbAudioPoll === 'function') usbAudioPoll(); }, 1600);
}

// 向指定端口发握手查询, 验证是否为 VibeKey-F3 设备 (用于自动连接时的设备识别)
async function verifyVibeKey(p) {
  try {
    const savedBuf = rxBuffer;
    rxBuffer = new Uint8Array(0);
    const q = buildHeader(CMD_QUERY, 0, 0);
    const w = p.writable.getWriter();
    try {
      await w.write(q);
    } finally {
      try { w.releaseLock(); } catch (e) {}
    }
    /* 用户开始手动连接时立刻结束校验, 尽快让出串口 */
    const line = await otaReadLine(1500, p, () => manualConnecting);
    rxBuffer = savedBuf;
    const info = parseDeviceInfo(line);
    return !!(info.name && info.name.toLowerCase().includes('vibekey'));
  } catch (e) {
    return false;
  }
}

// 自动识别并连接已授权的 USB 设备 (页面加载 / 热插拔时调用)
async function autoConnectUsb() {
  if (port || isBusy || otaTransferring || capturingPath || manualConnecting || autoConnecting) return;
  autoConnecting = true;
  try {
    const ports = await navigator.serial.getPorts();
    for (const p of ports) {
      if (port || manualConnecting) break;
      if (!(await openSerialPort(p))) continue;
      /* open 期间用户点了手动连接: 不校验, 立刻关闭让出串口 */
      if (manualConnecting || port) {
        await closePortSafely(p);
        break;
      }
      // 验证是否为 VibeKey-F3, 不是则关闭继续试下一个
      const ok = await verifyVibeKey(p);
      if (!ok || manualConnecting || port) {
        await closePortSafely(p);
        if (manualConnecting) break;
        continue;
      }
      port = p;
      log('自动连接到已授权 USB 设备', 'success');
      toast('已自动连接设备', 'success');
      await onPortOpened();
      return;
    }
  } catch (e) { /* 静默, 等用户手动连接 */ }
  finally { autoConnecting = false; }
}

async function connectDevice() {
  if (!('serial' in navigator)) {
    toast('当前浏览器不支持 Web Serial API，请使用 Chrome 或 Edge', 'error');
    log('浏览器不支持 Web Serial API', 'error');
    return;
  }
  manualConnecting = true;
  try {
    if (port) { toast('设备已连接', 'info'); return; }
    /* 等正在进行的自动探测让出串口(手动连接会通知它尽快结束), 避免同一端口被本页自动连接
       先打开后, 这里再 open 抛 "port is already open" 被误报成「被其他程序占用」 */
    const deadline = Date.now() + 1500;
    while (autoConnecting && Date.now() < deadline) await sleep(30);
    if (port) { toast('设备已连接', 'info'); return; }
    // 不过滤 VID，列出所有可用串口（VibeKey-F3 用 MCU 自带 CDC ACM，VID 不固定）
    port = await navigator.serial.requestPort();
    if (!(await openSerialPort(port))) {
      const oe = lastSerialOpenError;
      log('串口 open 失败: ' + (oe ? (oe.name + ' - ' + oe.message) : '未知原因'), 'error');
      if (oe && oe.name === 'InvalidStateError') {
        throw new Error('串口仍被本页占用，请稍等片刻或刷新页面后重试');
      }
      throw new Error('无法打开串口（可能被其他程序占用）');
    }
    log('串口已打开: 115200 8N1, DTR/RTS=ON', 'success');
    toast('设备连接成功', 'success');
    await onPortOpened();
  } catch (e) {
    port = null;
    if (e.name === 'NotFoundError') {
      log('用户取消了设备选择', 'warn');
    } else if (e.name === 'NetworkError') {
      log('串口被占用，请关闭桌面版 VibeKey Studio 后重试', 'error');
      toast('串口被占用，请先关闭桌面版 Studio', 'error');
    } else {
      log('连接失败: ' + e.name + ' - ' + e.message, 'error');
      toast('连接失败: ' + e.message, 'error');
    }
    log('排查: 1)确认设备已插USB  2)关闭桌面版Studio释放串口  3)设备管理器确认COM口存在  4)用Chrome/Edge浏览器', 'warn');
  } finally {
    manualConnecting = false;
  }
}

async function disconnectDevice() {
  keepReading = false;
  rxBuffer = new Uint8Array(0);
  if (rxResolve) { rxResolve(); rxResolve = null; }
  const oldReader = reader;
  reader = null;
  if (oldReader) { try { await oldReader.cancel(); } catch(e){} }
  /* 等取消 OTA 时挂起的 writer.abort() 收尾, 避免关端口时流还在 erroring 状态 */
  if (otaAbortPromise) {
    try { await Promise.race([otaAbortPromise.catch(() => {}), sleep(500)]); } catch(e){}
    otaAbortPromise = null;
  }
  const p = port;
  port = null;   // 先置空: 后续 await 期间轮询/自动连接不会再碰旧端口
  if (p) {
    try { await p.setSignals({ dataTerminalReady: false, requestToSend: false }); } catch(e){}
    /* 12-23: 以前的 close() 失败被静默吞掉, port 却已置 null -> 浏览器一直握着串口直到刷新页面,
       再次连接就会报「无法打开串口（可能被其他程序占用）」。这里重试并留日志。 */
    if (!(await closePortSafely(p))) log('关闭串口失败，端口可能仍被占用', 'error');
  }
  vkWritePayloadMax = 0;   // 12-31: 换设备/重连后重新探测旧固件写入包长
  deviceInfo = { name: '', version: '', battery: -1, slot: -1 };
  lastReportedDeviceSlot = -1;
  { const _devInfo = document.getElementById('deviceInfo');
    if (_devInfo) { _devInfo.style.display = 'none'; _devInfo.textContent = ''; } }
  log('已断开连接', 'warn');
  toast('已断开', 'info');

  document.getElementById('statusDot').classList.remove('connected');
  document.getElementById('statusText').textContent = '未连接';
  document.getElementById('connectBtn').style.display = 'inline-flex';
  document.getElementById('connMenuBtn').style.display = 'inline-flex';
  document.getElementById('disconnectBtn').style.display = 'none';
  setControlsBusy(true);
  if (typeof setKeyCardsVisible === 'function') setKeyCardsVisible(false);  // 12-20: 已断开 → 隐藏摘要卡片
  if (typeof closeEditor === 'function') closeEditor();                      // 12-22: 断开同时关闭按键编辑弹窗
  if (typeof usbAudioOnDisconnected === 'function') usbAudioOnDisconnected();
  updateLedChannel();
  updateOtaControls();
}

// 持续读取循环：所有收到的数据放入 rxBuffer，通知等待者
async function readLoop() {
  while (keepReading && port && port.readable) {
    try {
      reader = port.readable.getReader();
      const { value, done } = await reader.read();
      reader.releaseLock();
      if (done) break;
      if (value && value.length > 0) {
        /* ★ 11-24 串口日志模式：设备此时推的是纯文本，直接渲染，
         * 不进 rxBuffer（否则会污染请求-应答的长度匹配）。 */
        if (srLogOn) {
          srLogAppend(srLogDecoder.decode(value, { stream: true }));
          continue;
        }
        // 追加到缓冲区
        const newBuf = new Uint8Array(rxBuffer.length + value.length);
        newBuf.set(rxBuffer, 0);
        newBuf.set(value, rxBuffer.length);
        rxBuffer = newBuf;
        log('← 收到数据: ' + bytesToHex(value) + ' (缓冲区共 ' + rxBuffer.length + ' 字节)', 'info');
        // 通知等待者
        if (rxResolve) {
          const r = rxResolve;
          rxResolve = null;
          r();
        }
      }
    } catch (e) {
      if (keepReading) {
        log('读取循环错误: ' + e.message, 'error');
        // 设备意外断开，自动更新 UI 状态
        keepReading = false;
        /* 断开时同步退出日志模式，否则重连后仍会按文本解析 */
        if (srLogOn) {
          srLogOn = false;
          const b = document.getElementById('srLogToggleBtn');
          if (b) b.textContent = '开始';
        }
        port = null;
        /* 12-22: 设备意外断开时同样隐藏设备信息胶囊(VibeKey-F3 vX.Y · 电量)并清掉残留信息，
           避免标题栏显示「已断开」旁边还挂着绿色的设备/电量胶囊 */
        deviceInfo = { name: '', version: '', battery: -1, slot: -1 };
        lastReportedDeviceSlot = -1;
        const _devInfo = document.getElementById('deviceInfo');
        if (_devInfo) { _devInfo.style.display = 'none'; _devInfo.textContent = ''; }
        const _connMenuBtn = document.getElementById('connMenuBtn');
        if (_connMenuBtn) _connMenuBtn.style.display = 'inline-flex';
        document.getElementById('statusDot').classList.remove('connected');
        document.getElementById('statusText').textContent = '已断开';
        document.getElementById('connectBtn').style.display = 'inline-flex';
        document.getElementById('disconnectBtn').style.display = 'none';
        setControlsBusy(true);
        if (typeof setKeyCardsVisible === 'function') setKeyCardsVisible(false);  // 12-20: 设备意外断开 → 隐藏摘要卡片
        if (typeof closeEditor === 'function') closeEditor();                      // 12-22: 断开同时关闭按键编辑弹窗
        if (typeof usbAudioOnDisconnected === 'function') usbAudioOnDisconnected();
        updateLedChannel();
        updateOtaControls();
        toast('设备已断开', 'error');
      }
      break;
    }
  }
}

// 等待缓冲区中有至少 n 字节，或超时
function waitForBytes(n, timeout) {
  return new Promise((resolve) => {
    const deadline = Date.now() + timeout;
    let settled = false;
    let timer = null;
    const check = () => {
      if (settled) return;
      if (rxBuffer.length >= n) {
        settled = true;
        if (timer) clearTimeout(timer);
        if (rxResolve === check) rxResolve = null;
        resolve(true);
      } else if (Date.now() >= deadline) {
        settled = true;
        if (rxResolve === check) rxResolve = null;
        resolve(false);
      } else {
        rxResolve = check;
      }
    };
    timer = setTimeout(() => { if (!settled) check(); }, timeout);
    check();
  });
}

// 09-27: 变长响应专用等待器
//   背景: READ 回包长度随固件版本演进(38 → 52 → 68 → 104 → 160 → 164 → 192 → 276 → 304),
//   用固定 expectLen 会在旧固件上白等满整个超时。这里改成
//   "至少收到 minLen 字节、且此后静默 quietMs 无新增" 即认为收完。
//   返回 true 表示至少收到了 minLen 字节; 调用方应按 rxBuffer 实际长度解析(降级兼容)。
function waitForBytesQuiet(minLen, quietMs = 220, timeout = 3000) {
  return new Promise((resolve) => {
    const deadline = Date.now() + timeout;
    let settled = false;
    let lastLen = -1;
    let lastChange = Date.now();
    let timer = null;

    const poll = () => {
      if (settled) return;
      const now = Date.now();
      if (rxBuffer.length !== lastLen) { lastLen = rxBuffer.length; lastChange = now; }
      const done = (rxBuffer.length >= minLen) && ((now - lastChange) >= quietMs);
      if (done || now >= deadline) {
        settled = true;
        if (timer) clearInterval(timer);
        resolve(rxBuffer.length >= minLen);
        return;
      }
      if (rxBuffer.length < minLen && now >= deadline) {
        settled = true;
        if (timer) clearInterval(timer);
        resolve(false);
      }
    };
    timer = setInterval(poll, 25);
    poll();
  });
}

// 等待缓冲区内出现换行(设备信息握手回包为文本行)
function waitForLine(timeout) {
  return new Promise((resolve) => {
    const deadline = Date.now() + timeout;
    let settled = false;
    let timer = null;
    const check = () => {
      if (settled) return;
      if (rxBuffer.indexOf(0x0A) >= 0) {
        settled = true;
        if (timer) clearTimeout(timer);
        if (rxResolve === check) rxResolve = null;
        resolve(true);
      } else if (Date.now() >= deadline) {
        settled = true;
        if (rxResolve === check) rxResolve = null;
        resolve(false);
      } else {
        rxResolve = check;
      }
    };
    timer = setTimeout(() => { if (!settled) check(); }, timeout);
    check();
  });
}

// ============================================================
// 串口写入与失效自愈（11-25）
// ------------------------------------------------------------
// 背景：某些主机（不供电的测试台）在设备侧完全正常的情况下**不再下发 OUT 数据**，
//       设备日志显示 out 计数停住、IN 端点空闲。
// 关键现象：Chrome 的 writer.write() 在这种"半死管道"上**依然 resolve** ——
//       数据进了内核缓冲就返回，页面无从知道它没真的发出去。
// 因此页面必须自己判断"发了但没人回"，并主动重开端口（close + 重新 open），
//       让内核丢弃旧句柄上的残留缓冲、重建管道。
// ============================================================
let serialFailStreak = 0;
let serialRecovering = false;

async function serialWrite(bytes) {
  if (!port || !port.writable) throw new Error('串口不可写');
  const w = port.writable.getWriter();
  try {
    await w.write(bytes);
  } finally {
    /* 必须 finally：write 抛异常时不释放锁，后续 getWriter() 会一直失败
       （表现为"发不出也收不到"，且错误信息很隐蔽） */
    try { w.releaseLock(); } catch (e) {}
  }
}

async function serialRecover(reason) {
  if (serialRecovering || !port) return;
  serialRecovering = true;
  serialFailStreak = 0;
  log('串口疑似失效（' + reason + '），正在重开端口…', 'warn');
  const p = port;
  port = null;
  keepReading = false;
  /* 12-11/01-01: 先取消读循环并 releaseLock, 再 close; 否则 readable 仍锁着 close 必失败,
     端口句柄留在浏览器里, 重开时表现成「无法打开串口」直到刷新页面 */
  if (rxResolve) { rxResolve(); rxResolve = null; }
  const oldReader = reader;
  reader = null;
  if (oldReader) { try { await oldReader.cancel(); } catch (e) {} }
  await closePortSafely(p);
  await new Promise(r => setTimeout(r, 300));
  serialRecovering = false;
  keepReading = true;
  autoConnectUsb();          /* 会重新 getPorts → open → verify */
}

// 从 rxBuffer 提取一行并移除
function extractLine() {
  const idx = rxBuffer.indexOf(0x0A);
  if (idx < 0) return null;
  const line = Array.from(rxBuffer.slice(0, idx)).map(b => String.fromCharCode(b)).join('').trim();
  rxBuffer = rxBuffer.slice(idx + 1);
  return line;
}

// ============================================================
// 底层通信
// ============================================================
// 08-27: buf[5] 携带槽位(0~2=槽1~3); 设备信息查询槽位为 0
function buildHeader(cmd, payloadLen, slot) {
  const buf = new ArrayBuffer(8);
  const dv = new DataView(buf);
  dv.setUint32(0, CONF_MAGIC, true);  // LE
  dv.setUint8(4, cmd);
  dv.setUint8(5, slot || 0);
  dv.setUint16(6, payloadLen, true);  // LE
  return new Uint8Array(buf);
}

async function sendAndReceive(data, expectLen = 16, timeout = 3000) {
  if (!port || !port.writable) throw new Error('设备未连接');

  // 清空接收缓冲区
  rxBuffer = new Uint8Array(0);

  // 发送（11-25: 走 serialWrite，异常也必定释放锁）
  await serialWrite(data);
  log('→ 发送: ' + bytesToHex(data), 'info');

  // 等待响应
  const got = await waitForBytes(expectLen, timeout);
  if (!got && rxBuffer.length === 0) {
    log('未收到响应 (超时 ' + timeout + 'ms)', 'error');
    return new Uint8Array(0);
  }

  // 从缓冲区取出 expectLen 字节（如果数据更多，保留多余的）
  const take = Math.min(expectLen, rxBuffer.length);
  const resp = rxBuffer.slice(0, take);
  rxBuffer = rxBuffer.slice(take);
  log('← 响应: ' + bytesToHex(resp) + ' (' + resp.length + ' bytes)', 'success');
  return resp;
}

/* 12-31: 配置写入（自动兼容旧固件包长上限）。
 * 返回 { ok, len, resp }：ok=true 时 len 为实际被设备接受的 payload 字节数。
 *  - 设备明确回状态字节（如 0x01：安全模式 / OTA 中 / 拒绝）→ 不降级，直接失败；
 *  - 完全无响应 → 多半是旧固件 CONF_PKT_MAX 较小把超长帧静默丢弃，按阶梯降级重试。 */
async function sendConfigWriteCompat(payload, slot) {
  const ladder = VK_WRITE_PAYLOAD_LADDER;
  let startLen = vkWritePayloadMax || vkWritePayloadForVersion();
  let idx = ladder.indexOf(startLen);
  if (idx < 0) idx = 0;
  let lastResp = new Uint8Array(0);
  for (let i = idx; i < ladder.length; i++) {
    const len = Math.min(ladder[i], payload.length);
    if (i > idx || len < payload.length) {
      log('· 写入兼容模式: 发送 ' + len + ' 字节 payload（固件版本 ' +
          (vkCurFwVersion() || '未知') + '）', 'info');
    }
    const part = payload.slice(0, len);
    const header = buildHeader(CMD_WRITE, part.length, slot);
    const data = new Uint8Array(header.length + part.length);
    data.set(header, 0);
    data.set(part, header.length);
    const resp = await sendAndReceive(data, 1);
    if (resp.length >= 1 && resp[0] === 0x00) {
      vkWritePayloadMax = len;
      return { ok: true, len: len, resp: resp };
    }
    lastResp = resp;
    if (resp.length >= 1) {
      /* 有状态字节 = 设备明确拒绝，不是包长问题，降级也没用 */
      return { ok: false, len: len, resp: resp };
    }
    if (i + 1 < ladder.length) {
      log('· 设备未响应 ' + len + ' 字节写入帧（旧固件包长上限？），降级到 ' + ladder[i + 1] + ' 字节重试...', 'info');
    }
  }
  return { ok: false, len: 0, resp: lastResp };
}

// 08-31: 设备信息握手 (cmd 0x05)。返回 "VibeKey-F3|版本|电量|槽位\n" 文本行
async function sendQuery() {
  if (!port || !port.writable) return null;
  try {
    rxBuffer = new Uint8Array(0);
    const q = buildHeader(CMD_QUERY, 0, 0);
    await serialWrite(q);                 /* 11-25: 统一写入，异常必定释放锁 */
    log('→ 查询设备信息: ' + bytesToHex(q), 'info');
    const got = await waitForLine(1500);
    if (!got) {
      log('设备未响应信息查询', 'warn');
      serialFailStreak++;                 /* 连续无响应 → 交给看门狗重开端口 */
      if (serialFailStreak >= 3) serialRecover('信息查询连续无响应');
      return null;
    }
    serialFailStreak = 0;
    const line = extractLine();
    log('← 设备信息: ' + line, 'success');
    return parseDeviceInfo(line);
  } catch (e) {
    log('设备信息查询失败: ' + e.message, 'warn');
    return null;
  }
}

function parseDeviceInfo(line) {
  const parts = line.split('|');
  const info = {
    name: parts[0] || '',
    version: parts.length > 1 ? parts[1] : '',
    battery: -1,
    slot: -1,
  };
  if (parts.length > 2) {
    const b = parseInt(parts[2]);
    info.battery = (b >= 0 && b <= 100) ? b : -1;
  }
  if (parts.length > 3) {
    const s = parseInt(parts[3]);
    info.slot = (s >= 1 && s <= 4) ? s : -1;
  }
  return info;
}

function applyDeviceInfo(info, syncSlot) {
  deviceInfo = info;
  /* 11-22: 把设备固件版本喂给 OTA 模块 —— 与上位机 PortDetector.deviceVersion 同源。
     不接的话 otaFwVersion 恒为空: "发现新固件"横幅永远不出现、在线列表头和设备行
     都显示不出 "vX.Y.Z"。每次刷新设备信息都同步一次(版本可能因 OTA 而变)。 */
  if (typeof otaSetFwVersion === 'function') otaSetFwVersion(info.version || '');
  const el = document.getElementById('deviceInfo');
  if (info.name) {
    let txt = info.name;
    if (info.version) txt += ' v' + info.version;
    if (info.battery >= 0 && info.battery <= 100) txt += ' · 电量 ' + info.battery + '%';
    el.textContent = txt;
    el.style.display = 'inline';
  } else {
    el.textContent = '';
    el.style.display = 'none';
  }
  // 设备端切换蓝牙槽位 -> 同步更新编辑槽位并重新读取。
  // 09-01 修复: 仅当设备上报的槽位【相对上次上报发生变化】(即设备端真切了槽)才跟随;
  // 否则轮询会持续用设备当前活跃槽位覆盖用户手动选择的编辑槽位, 导致"点槽2又弹回槽1"。
  if (syncSlot && info.slot >= 1 && info.slot <= 4) {
    if (lastReportedDeviceSlot !== -1 && lastReportedDeviceSlot !== info.slot) {
      /* 旧固件无 USB 槽：即使上报 4 也不切到被隐藏的 USB 视图 */
      if (info.slot - 1 === 3 && !vkUsbSlotSupported()) {
        log('当前固件版本低于 2.0.0，不支持 USB 独立槽位，忽略槽位同步', 'info');
      } else {
        log('检测到设备切换到 ' + slotName(info.slot - 1) + ' 槽位，自动同步', 'info');
        setSlot(info.slot - 1);
      }
    }
    lastReportedDeviceSlot = info.slot;
  }
  if (typeof updateSlotUI === 'function') updateSlotUI();
}

// 08-31: 周期轮询设备信息(电量/槽位)，上位机由 PortDetector 每 1.5s 轮询；
// 网页版 5s 一次，读/写进行中自动跳过，避免抢占串口
// ============================================================
// 串口日志（设备控制台经 USB 转发，CONF_CMD_LOG = 0x07）
// ------------------------------------------------------------
// 设备侧把 rt_kprintf 镜像进环形缓冲，收到本命令后开始往 CDC IN 推纯文本。
// 由于共用同一条串口，采用【互斥模式】：开日志期间暂停一切查询，
// 收到的字节一律按 UTF-8 文本渲染。
// ============================================================
const CMD_LOG = 0x07;
let srLogOn = false;
const srLogDecoder = new TextDecoder('utf-8');
const SRL0G_MAX = 200000;   /* 文本上限，超出截断，避免长时间挂着吃内存 */

function clearSerialLog() {
  const el = document.getElementById('srLog');
  if (el) el.textContent = '';
}

function srLogAppend(text) {
  const el = document.getElementById('srLog');
  if (!el || !text) return;
  el.textContent += text;
  if (el.textContent.length > SRL0G_MAX)
    el.textContent = el.textContent.slice(-SRL0G_MAX / 2);
  el.scrollTop = el.scrollHeight;
}

async function srLogSendCmd(enable) {
  const hdr = buildHeader(CMD_LOG, 1, 0);
  const pkt = new Uint8Array(hdr.length + 1);
  pkt.set(hdr, 0);
  pkt[hdr.length] = enable ? 1 : 0;
  writer = port.writable.getWriter();
  await writer.write(pkt);
  writer.releaseLock();
}

async function toggleSerialLog() {
  const btn = document.getElementById('srLogToggleBtn');
  if (!port || !port.writable) { toast('请先连接设备', 'error'); return; }

  if (!srLogOn) {
    try {
      rxBuffer = new Uint8Array(0);
      await srLogSendCmd(true);
      await waitForBytes(2, 1500);          // 设备回 2 字节 code
      rxBuffer = new Uint8Array(0);
      srLogDecoder.decode(new Uint8Array(0));   /* 复位解码器状态 */
      srLogOn = true;
      if (btn) { btn.textContent = '停止'; btn.classList.add('active'); }
      srLogAppend('[已开启] 日志经 USB 转发中…\n');
    } catch (e) {
      toast('开启失败: ' + e.message, 'error');
    }
  } else {
    srLogOn = false;                        // 先退出文本模式，再发命令
    if (btn) { btn.textContent = '开始'; btn.classList.remove('active'); }
    srLogAppend('\n[已停止]\n');
    try {
      await srLogSendCmd(false);
      await new Promise(r => setTimeout(r, 120));
      rxBuffer = new Uint8Array(0);         // 丢掉尾部残留
    } catch (e) { /* 断开时忽略 */ }
  }
}

async function pollDeviceInfo() {
  /* 日志模式下绝不能再发查询 —— 会和日志文本混在一起 */
  if (isBusy || capturingPath || otaTransferring || srLogOn || !port) return;
  const info = await sendQuery();
  if (!info || !info.name) return;
  applyDeviceInfo(info, true);
  /* 12-20: 复用 5 秒轮询，读取设备级 USB 音频模式开关状态（不额外增加串口占用） */
  if (typeof usbAudioPoll === 'function') usbAudioPoll();
}

function bytesToHex(bytes) {
  return Array.from(bytes).map(b => b.toString(16).padStart(2, '0').toUpperCase()).join(' ');
}

function sleep(ms) { return new Promise(r => setTimeout(r, ms)); }

// ============================================================
// 配置读写 (08-27: 全部带槽位 + 休眠时间)
// ============================================================
// 09-27: 9 字节键块解析（READ 回包是结构体内存布局，off 为结构体内绝对偏移）
//   布局: [action_type][modifier][keycode][reserved][rgb_en][r][g][b][bri]
function parseKeyBlock(dv, off) {
  return {
    name: '',
    action: ACTIONS[dv.getUint8(off)] || 'none',
    modifier: dv.getUint8(off + 1),
    keycode: dv.getUint8(off + 2),
    rgb_enabled: dv.getUint8(off + 4) !== 0,
    rgb_color: (dv.getUint8(off + 5) << 16) | (dv.getUint8(off + 6) << 8) | dv.getUint8(off + 7),
    rgb_brightness: dv.getUint8(off + 8),
  };
}

// 09-27: 只发送、不等待（配合 waitForBytesQuiet 处理变长响应）
async function sendRaw(data) {
  if (!port || !port.writable) throw new Error('设备未连接');
  rxBuffer = new Uint8Array(0);
  await serialWrite(data);        /* 11-25: 唯一写入口，异常必释放锁 */
  log('→ 发送: ' + bytesToHex(data), 'info');
}

// 09-27: 把键块序列化成 9 字节（WRITE payload 用，紧凑布局）
function putKeyBlock(u8, off, k) {
  u8[off]     = ACTION_IDS[k.action] || 0;
  u8[off + 1] = k.modifier & 0xFF;
  u8[off + 2] = k.keycode & 0xFF;
  u8[off + 3] = 0;                                  // reserved
  u8[off + 4] = k.rgb_enabled ? 1 : 0;
  u8[off + 5] = (k.rgb_color >> 16) & 0xFF;
  u8[off + 6] = (k.rgb_color >> 8) & 0xFF;
  u8[off + 7] = k.rgb_color & 0xFF;
  u8[off + 8] = k.rgb_brightness & 0xFF;
}

/* 12-03: 收包独立成函数 —— 协议里槽位是**参数**(buildHeader 的第三字节)，与"正在编辑
   哪个槽"无关，所以「复制槽位」可以直接读别的槽，不用切槽、也不用改固件。
   错误处理与原 readConfig 完全一致(空响应计自愈、校验魔数)。 */
async function readSlotPacket(slotIdx) {
  // 09-27: 固件 sizeof 已到 304；旧固件可能只回 38/52/68/104/160/164/192/276。
  // 用"静默判定"收包，再按**实际长度**分段解析 —— 未覆盖的字段保持原值(平滑降级)。
  await sendRaw(buildHeader(CMD_READ, 0, slotIdx));
  await waitForBytesQuiet(8, 220, 3000);
  const resp = rxBuffer.slice();
  rxBuffer = new Uint8Array(0);

  if (resp.length < 8) {
    /* 11-25: 空响应也算一次失效，连续 3 次交给自愈（见 serialRecover） */
    serialFailStreak++;
    if (serialFailStreak >= 3) serialRecover('读取配置无响应');
    throw new Error('响应太短 (' + resp.length + ' 字节)');
  }
  const magic = new DataView(resp.buffer, resp.byteOffset, resp.byteLength).getUint32(0, true);
  if (magic !== KEYC_MAGIC) throw new Error('响应魔数错误: 0x' + magic.toString(16));
  return resp;
}

/* 12-03: 回包解析（就地写进 out）。从 readConfig 里抽出来的原因：复制槽位要解析
   **另一个槽**的回包，解析逻辑若写两份，日后加字段必然只改一处 —— 静默错位。
   out 里没有被回包覆盖的字段保持原值 ⇒ 旧固件短包平滑降级。
   ⚠️ 函数体内 `config` 是 out 的局部别名（下面这行），不是全局 config ——
      为了照搬原有 90 行字段赋值、不改字段名，减少出错面。返回回包长度。 */
function parseKeyConfig(resp, out) {
  const config = out;
    const dv = new DataView(resp.buffer, resp.byteOffset, resp.byteLength);
    const len = resp.length;
    config.raw_len = len;
    const has = (n) => len >= n;                       // 分段判定
    const rd = (off) => ({ ...parseKeyBlock(dv, off), name: '' });

    // ---- 头部 ----
    const numKeys = Math.min(dv.getUint8(5) || 3, 3);
    config.air_mouse_mode  = dv.getUint8(6);
    config.air_mouse_speed = dv.getUint8(7);

    // ---- C1/C2/C3 主键 @8 / 17 / 26 ----
    for (let i = 0; i < numKeys; i++) {
      const b = rd(8 + i * 9);
      b.name = KEY_NAMES[i];
      config.keys[i] = b;
    }
    // ---- 尾部公共区 ----
    if (has(38)) {                                     // 36: sleep_min(LE16)
      const sm = dv.getUint16(36, true);
      config.sleep_min = (sm === 0xFFFF) ? 45 : sm;
    }
    if (has(39)) config.air_mouse_dir = dv.getUint8(38);
    if (has(41)) { config.shake_enabled = dv.getUint8(39); config.shake_sens = dv.getUint8(40); }
    if (has(50)) config.shake_key = rd(41);
    // ---- L2 @50 / L3 @59 / L1 @68（顺序如此，见 key_config.h）----
    if (has(59)) config.l_key[1] = rd(50);
    if (has(68)) config.l_key[2] = rd(59);
    if (has(77)) config.l_key[0] = rd(68);
    // ---- EC 正转 @77 / 按下 @86 / 反转 @95 ----
    if (has(86))  config.ec_cw    = rd(77);
    if (has(95))  config.ec_press = rd(86);
    if (has(104)) config.ec_ccw   = rd(95);
    // ---- C 键双击/长按 @104..157 ----
    if (has(113)) config.c_dbl[0] = rd(104);
    if (has(122)) config.c_lng[0] = rd(113);
    if (has(131)) config.c_dbl[1] = rd(122);
    if (has(140)) config.c_lng[1] = rd(131);
    if (has(149)) config.c_dbl[2] = rd(140);
    if (has(158)) config.c_lng[2] = rd(149);
    // ---- C 键模式 @160..162 ----
    if (has(161)) config.c_mode[0] = dv.getUint8(160);
    if (has(162)) config.c_mode[1] = dv.getUint8(161);
    if (has(163)) config.c_mode[2] = dv.getUint8(162);
    // ---- C 手势单击 @164 / 173 / 182 ----
    if (has(173)) config.c_tap[0] = rd(164);
    if (has(182)) config.c_tap[1] = rd(173);
    if (has(191)) config.c_tap[2] = rd(182);
    // ---- L 键模式 @192..194 ----
    if (has(193)) config.l_mode[0] = dv.getUint8(192);
    if (has(194)) config.l_mode[1] = dv.getUint8(193);
    if (has(195)) config.l_mode[2] = dv.getUint8(194);
    // ---- L 键双击/长按 @195..248 ----
    if (has(204)) config.l_dbl[0] = rd(195);
    if (has(213)) config.l_lng[0] = rd(204);
    if (has(222)) config.l_dbl[1] = rd(213);
    if (has(231)) config.l_lng[1] = rd(222);
    if (has(240)) config.l_dbl[2] = rd(231);
    if (has(249)) config.l_lng[2] = rd(240);
    // ---- L 手势单击 @249 / 258 / 267 ----
    if (has(258)) config.l_tap[0] = rd(249);
    if (has(267)) config.l_tap[1] = rd(258);
    if (has(276)) config.l_tap[2] = rd(267);
    // ---- EC 按下：模式 @276 + 双击@277/长按@286/单击@295 ----
    if (has(277)) config.ec_press_mode = dv.getUint8(276);
    if (has(286)) config.ec_press_dbl = rd(277);
    if (has(295)) config.ec_press_lng = rd(286);
    if (has(304)) config.ec_press_tap = rd(295);
    // ---- 10-05 新增：EC 按压滚动 @304 / @313 ----
    //   旧固件回包不到这个长度 ⇒ has() 为假 ⇒ 保持 config 里的默认值（与上位机同策略）
    if (has(313)) config.ec_cw_press  = rd(304);
    if (has(322)) config.ec_ccw_press = rd(313);
    // ---- 11-25: HID 通道 @324, 蓝牙开关 @328（回包 332B 的新固件才有）----
    if (has(325)) {
        const t = dv.getUint8(324);
        config.hid_transport = (t === 0) ? 0 : 1;
    }
    if (has(329)) {
        const f = dv.getUint8(328);
        /* 0xFF(擦除态)/越界按全开处理，与固件侧兜底一致 */
        config.bt_en_flags = (f <= 3) ? f : 3;
    }
    // ---- 12-19: 触摸板模拟参数 @332..347 (回包 348B 的新固件才有; 旧固件保持默认) ----
    const rng = (v, lo, hi, def) => (v >= lo && v <= hi) ? v : def;
    if (has(333)) config.tp_enabled = (dv.getUint8(332) === 0) ? 0 : 1;
    if (has(334)) config.tp_travel_pct  = rng(dv.getUint8(333), 10, 80, 45);
    if (has(335)) config.tp_start_pct   = rng(dv.getUint8(334), 50, 90, 75);
    if (has(336)) config.tp_step_ms     = rng(dv.getUint8(335), 4, 50, 10);
    if (has(338)) config.tp_duration_ms = rng(dv.getUint16(336, true), 60, 1000, 200);
    if (has(340)) config.tp_tap_ms      = rng(dv.getUint16(338, true), 20, 400, 60);
    if (has(342)) config.tp_cooldown_ms = rng(dv.getUint16(340, true), 0, 2000, 120);
    if (has(344)) config.tp_hold_ms     = rng(dv.getUint16(342, true), 0, 200, 20);
    // 12-19: HID 模式 @344 (原 reserved pad[0]; 0xFF 擦除态/非 1 均按键鼠模式 0，与固件兜底一致)
    if (has(345)) config.hid_mode = (dv.getUint8(344) === 1) ? 1 : 0;
    // ---- 12-21: 触摸板自定义轨迹 @348..511 (回包 512B 的新固件才有) ----
    if (has(349)) {
        const cnt = dv.getUint8(348);
        config.tp_custom_count = (cnt <= 40) ? cnt : 0;
    }
    if (has(350)) config.tp_custom_interval_ms = rng(dv.getUint8(349), 4, 100, 10);
    if (has(512)) {
        const pts = [];
        for (let i = 0; i < config.tp_custom_count * 2; i++) pts.push(dv.getUint16(352 + i * 2, true));
        config.tp_custom_pts = pts;
    } else if (config.tp_custom_count === 0) {
        config.tp_custom_pts = [];
    }
    return len;
}

/* ===== 12-21 v2: 每卡独立触摸板 profile 解析 / 读写 =====
 * profile 176B 内存布局(与固件 key_tp_profile_t 一致):
 *   [0]enabled [1]travel [2]start [3]step [4..5]duration [6..7]tap [8..9]cooldown [10..11]hold
 *   [12]count [13]interval [14]magic(0xA5) [15]pad [16..175]pts 40×2 uint16 LE */
function parseTpProfile(dv, o) {
  const rng = (v, lo, hi, def) => (v >= lo && v <= hi) ? v : def;
  const cntRaw = dv.getUint8(o + 12);
  const cnt = (cntRaw <= 40) ? cntRaw : 0;
  const pts = [];
  for (let i = 0; i < cnt * 2; i++) pts.push(dv.getUint16(o + 16 + i * 2, true));
  return {
    tp_enabled: (dv.getUint8(o + 0) === 0) ? 0 : 1,
    tp_travel_pct: rng(dv.getUint8(o + 1), 10, 80, 45),
    tp_start_pct: rng(dv.getUint8(o + 2), 50, 90, 75),
    tp_step_ms: rng(dv.getUint8(o + 3), 4, 50, 10),
    tp_duration_ms: rng(dv.getUint16(o + 4, true), 60, 1000, 200),
    tp_tap_ms: rng(dv.getUint16(o + 6, true), 20, 400, 60),
    tp_cooldown_ms: rng(dv.getUint16(o + 8, true), 0, 2000, 120),
    tp_hold_ms: rng(dv.getUint16(o + 10, true), 0, 200, 20),
    tp_custom_count: cnt,
    tp_custom_interval_ms: rng(dv.getUint8(o + 13), 4, 100, 10),
    tp_custom_pts: pts,
  };
}
/* 旧固件/旧槽没有独立 profile -> 用旧整槽字段填满 15 张卡(平滑降级; 7..14 先沿用 EC 共享轨迹) */
function syncLegacyTpToProfiles(cfg) {
  const base = mkTpDefaultProfile();
  ['tp_enabled','tp_travel_pct','tp_start_pct','tp_step_ms','tp_duration_ms','tp_tap_ms',
   'tp_cooldown_ms','tp_hold_ms','tp_custom_count','tp_custom_interval_ms'].forEach(k => {
     if (cfg[k] !== undefined) base[k] = cfg[k];
  });
  base.tp_custom_pts = Array.isArray(cfg.tp_custom_pts) ? cfg.tp_custom_pts.slice() : [];
  cfg.tp_profiles = Array.from({length: 15}, () => JSON.parse(JSON.stringify(base)));
}
async function readTpProfilesForSlot(slotIdx, outCfg) {
  if (!Array.isArray(outCfg.tp_profiles) || outCfg.tp_profiles.length < 7)
    outCfg.tp_profiles = Array.from({length: 15}, mkTpDefaultProfile);
  const got = [];
  for (let card = 0; card < 15; card++) {
    const h = buildHeader(CMD_TP_GET, 1, slotIdx);
    const data = new Uint8Array(h.length + 1);
    data.set(h, 0); data[h.length] = card;
    rxBuffer = new Uint8Array(0);
    await serialWrite(data);
    await waitForBytesQuiet(176, 120, 600);
    const resp = rxBuffer.slice();
    rxBuffer = new Uint8Array(0);
    if (resp.length < 176) {
      if (card < 7) return false;     // 主 7 张卡都没读全
      break;                         // 旧固件不支持 7..14：保留主 7 张
    }
    const dv = new DataView(resp.buffer, resp.byteOffset, resp.byteLength);
    got.push(parseTpProfile(dv, 0));
  }
  if (got.length < 7) return false;
  while (got.length < 15) got.push(JSON.parse(JSON.stringify(got[6])));
  outCfg.tp_profiles = got;
  return true;
}
async function writeTpProfiles(slotIdx) {
  const profs = Array.isArray(config.tp_profiles) ? config.tp_profiles : [];
  const nCards = Math.min(Math.max(profs.length, 7), 15);
  for (let card = 0; card < nCards; card++) {
    let p = profs[card] || mkTpDefaultProfile();
    /* 12-28: EC 各动作块轨迹卡(7..14)的参数统一取 6=EC 卡，只带各自自定义轨迹 */
    if (card >= 7) {
      const ec = profs[6] || mkTpDefaultProfile();
      p = Object.assign({}, ec, {
        tp_custom_count: p.tp_custom_count,
        tp_custom_interval_ms: p.tp_custom_interval_ms,
        tp_custom_pts: p.tp_custom_pts,
      });
    }
    const payload = new Uint8Array(177);
    payload[0] = card;
    payload[1] = 1;                                              // enabled 恒 1
    payload[2] = tpClamp('tp_travel_pct', p.tp_travel_pct) & 0xFF;
    payload[3] = tpClamp('tp_start_pct', p.tp_start_pct) & 0xFF;
    payload[4] = tpClamp('tp_step_ms', p.tp_step_ms) & 0xFF;
    { const v = tpClamp('tp_duration_ms', p.tp_duration_ms); payload[5] = v & 0xFF; payload[6] = (v >> 8) & 0xFF; }
    { const v = tpClamp('tp_tap_ms', p.tp_tap_ms); payload[7] = v & 0xFF; payload[8] = (v >> 8) & 0xFF; }
    { const v = tpClamp('tp_cooldown_ms', p.tp_cooldown_ms); payload[9] = v & 0xFF; payload[10] = (v >> 8) & 0xFF; }
    { const v = tpClamp('tp_hold_ms', p.tp_hold_ms); payload[11] = v & 0xFF; payload[12] = (v >> 8) & 0xFF; }
    const pts = Array.isArray(p.tp_custom_pts) ? p.tp_custom_pts : [];
    const cnt = Math.min(Math.max(p.tp_custom_count | 0, 0), 40, Math.floor(pts.length / 2));
    let iv = parseInt(p.tp_custom_interval_ms, 10);
    if (!isFinite(iv) || iv < 4 || iv > 100) iv = 10;
    payload[13] = cnt;
    payload[14] = iv;
    payload[15] = 0xA5;                                          // magic: 表示该卡已独立写入
    payload[16] = 0;
    for (let i = 0; i < cnt; i++) {
      const x = Math.max(0, Math.min(32767, parseInt(pts[i * 2], 10) || 0));
      const y = Math.max(0, Math.min(32767, parseInt(pts[i * 2 + 1], 10) || 0));
      payload[17 + i * 4]     = x & 0xFF;
      payload[17 + i * 4 + 1] = (x >> 8) & 0xFF;
      payload[17 + i * 4 + 2] = y & 0xFF;
      payload[17 + i * 4 + 3] = (y >> 8) & 0xFF;
    }
    const header = buildHeader(CMD_TP_SET, payload.length, slotIdx);
    const data = new Uint8Array(header.length + payload.length);
    data.set(header, 0); data.set(payload, header.length);
    const resp = await sendAndReceive(data, 1, 1500);
    if (resp.length < 1) {
      if (card >= 7) break;             // 旧固件不支持扩展卡号：跳过剩余 EC 分块轨迹
      return false;                     // 旧固件不认 0x0A -> 跳过独立参数, 后面仍按旧格式写
    }
    if (resp[0] !== 0x00) {
      if (card >= 7) break;             // 旧固件拒绝扩展卡号：保留主 7 张已写入结果
      throw new Error('触摸板参数写入被拒绝 (卡片 ' + card + ', resp[0]=' + resp[0] + ')');
    }
  }
  return true;
}

/* 12-03: config → 界面控件（读取、复制槽位共用；原来这段散在 readConfig 尾部） */
function applyConfigToUI() {
    // ---- 同步头部/摇一摇的 UI 控件（键块由 renderKeys 统一渲染）----
    const _amMode = document.getElementById('airMouseMode'); if (_amMode) _amMode.value = config.air_mouse_mode;
    const _amSpeed = document.getElementById('airMouseSpeed'); if (_amSpeed) _amSpeed.value = config.air_mouse_speed;
    const elDir = document.getElementById('airMouseDir');
    if (elDir) elDir.value = String(config.air_mouse_dir);
    const elShkEn = document.getElementById('shakeEnabled');
    if (elShkEn) elShkEn.value = String(config.shake_enabled ? 1 : 0);
    const elShkSens = document.getElementById('shakeSens');
    if (elShkSens) elShkSens.value = String(config.shake_sens);
    updateSleepUI();
    /* 12-19 界面联动: 读到"HID 通道指向已关闭协议栈"的矛盾配置(旧配置/别处写入)时，按实际可用的通道对齐 */
    if (normalizeHidTransport()) {
      log('· HID 通道按蓝牙开关自动对齐为 ' + (config.hid_transport === 0 ? 'BLE' : 'BR/EDR') +
          '（所选通道对应的蓝牙已关闭）', 'info');
    }
    updateBtHidUI();

    renderKeys();
}

async function readConfig() {
  if (isBusy) { toast('正在处理中...', 'info'); return; }
  isBusy = true;
  setControlsBusy(true);
  log('→ 读取配置 (' + slotName(currentSlot) + ' 槽位)...', 'info');

  try {
    const resp = await readSlotPacket(currentSlot);
    const len = parseKeyConfig(resp, config);
    let tpProfOk = false;
    if (vkTpProfilesSupported()) {
      try { tpProfOk = await readTpProfilesForSlot(currentSlot, config); } catch (_) { tpProfOk = false; }
    }
    if (!tpProfOk) syncLegacyTpToProfiles(config);   // 旧固件无每卡独立参数 -> 用旧整槽字段兜底
    applyConfigToUI();

    /* 12-03: 每个槽留一份快照，供「复制」用（连上设备后没切回来的槽也能复制） */
    slotCache[currentSlot] = { cfg: cloneConfig(config), from: 'device' };

    /* 11-25 诊断：把设备回的原始字节打出来（含长度），确认到底是没写进去还是解析错位 */
    const dv = new DataView(resp.buffer, resp.byteOffset, resp.byteLength);
    log('· READ len=' + len + ' raw[324]=' +
        (len >= 325 ? '0x' + dv.getUint8(324).toString(16) : 'N/A') +
        ' raw[328]=' + (len >= 329 ? '0x' + dv.getUint8(328).toString(16) : 'N/A') +
        ' tp_en=' + (len >= 333 ? String(dv.getUint8(332)) : 'N/A'), 'info');

    const numKeys = Math.min(dv.getUint8(5) || 3, 3);
    log('✓ 配置读取成功 (' + slotName(currentSlot) + ', 回包 ' + len + 'B' +
        (len >= 304 ? ' 完整协议' : ' 旧固件/部分字段') + ', ' + numKeys + ' 键, 空中鼠标 mode=' +
        config.air_mouse_mode + ' speed=' + config.air_mouse_speed + ' dir=' + config.air_mouse_dir +
        ', 休眠=' + sleepLabel(config.sleep_min) + ')', 'success');
    toast('配置读取成功', 'success');
  } catch (e) {
    log('✗ 读取失败: ' + e.message, 'error');
    toast('读取失败: ' + e.message, 'error');
  } finally {
    isBusy = false;
    setControlsBusy(false);
  }
}

// ============================================================
// 12-03 槽位复制（把 A 槽的按键/功能配置搬到当前槽）
//   协议里槽位只是 buildHeader 的一个参数，所以"读 A / 写 B"根本不需要切换设备槽位，
//   也不需要固件新增命令（固件内 memcpy 复制是后续可选项）。
//   数据来源优先级: 本会话快照（可能含未写入的编辑） > 现场读设备 > 提示未连接。
//   ⚠️ 刻意**不**复制 sleep_min / bt_en_flags / hid_transport：这三项描述的是
//      "这个槽怎么连、怎么省电"，不是"键怎么工作"。抄过去会让两个槽变成同一套
//      协议组合，反而引发配对问题。而槽位的蓝牙身份（self_addr/IRK/linkkey）
//      存在 bt_slot 里、本来就不在 key_config 内，复制天然碰不到它。
// ============================================================
const COPY_KEEP_FIELDS = ['sleep_min', 'bt_en_flags', 'hid_transport', 'hid_mode', 'raw_len'];

function toggleCopyMenu(e) {
  if (e) e.stopPropagation();
  const d = document.getElementById('copyDropdown');
  if (!d) return;
  if (d.classList.contains('open')) { d.classList.remove('open'); return; }
  buildCopyMenu();
  d.classList.add('open');
}

function closeCopyMenu() {
  const d = document.getElementById('copyDropdown');
  if (d) d.classList.remove('open');
}

/* 菜单项按当前槽动态生成：只列另外两个槽，并标出数据来源与可用性 */
function buildCopyMenu() {
  const d = document.getElementById('copyDropdown');
  if (!d) return;
  d.innerHTML = '';
  for (let i = 0; i < 4; i++) {
    if (i === currentSlot) continue;
    const cached = slotCache[i];
    const b = document.createElement('button');
    b.type = 'button';
    b.className = 'copy-item';
    b.disabled = !cached && !port;
    const t = document.createElement('span');
    t.className = 'cm-t';
    t.textContent = '从 ' + slotName(i) + ' 复制';
    b.appendChild(t);
    b.onclick = () => copyConfigFromSlot(i);
    d.appendChild(b);
  }
}

/* 把源槽配置载入当前编辑区（不自动写入，等用户点「写入」） */
async function copyConfigFromSlot(srcIdx) {
  closeCopyMenu();
  if (srcIdx === currentSlot) return;
  if (isBusy) { toast('正在处理中...', 'info'); return; }
  const srcName = slotName(srcIdx);
  const dstName = slotName(currentSlot);

  let entry = slotCache[srcIdx];

  /* 没有快照 → 现场读源槽（槽位是协议参数，不影响当前编辑槽位） */
  if (!entry) {
    if (!port) { toast('未连接设备，且本会话没读过 ' + srcName + ' 的配置', 'info'); return; }
    isBusy = true;
    setControlsBusy(true);
    try {
      log('→ 读取 ' + srcName + ' 配置（用于复制）...', 'info');
      const resp = await readSlotPacket(srcIdx);
      /* 以当前 config 为底解析：回包里没有的字段（旧固件短包）保持当前槽原值 */
      const tmp = cloneConfig(config);
      parseKeyConfig(resp, tmp);
      let pOk = false;
      try { pOk = await readTpProfilesForSlot(srcIdx, tmp); } catch (_) { pOk = false; }
      if (!pOk) syncLegacyTpToProfiles(tmp);
      entry = { cfg: tmp, from: 'device' };
      slotCache[srcIdx] = entry;
    } catch (e) {
      log('✗ 读取 ' + srcName + ' 失败: ' + e.message, 'error');
      toast('读取 ' + srcName + ' 失败: ' + e.message, 'error');
      return;
    } finally {
      isBusy = false;
      setControlsBusy(false);
    }
  }

  /* 合并：整体替换，再把"属于这个槽自己的连接属性"换回来 */
  const kept = {};
  COPY_KEEP_FIELDS.forEach(k => { kept[k] = config[k]; });
  Object.assign(config, cloneConfig(entry.cfg), kept);
  applyConfigToUI();

  const srcDesc = (entry.from === 'session') ? '（含本会话未写入的改动）' : '';
  log('✓ 已从 ' + srcName + ' 载入配置' + srcDesc + ' → 当前编辑区。' +
      '尚未写入：点「写入」才会保存到 ' + dstName + '。', 'success');
  toast('已从 ' + srcName + ' 载入，点「写入」生效', 'success');
}

document.addEventListener('click', (e) => {
  if (!e.target.closest || !e.target.closest('.copy-menu')) closeCopyMenu();
});

// ============================================================
// 11-25 蓝牙开关 / HID 通道（每槽独立，随「写入」下发）
// 12-19 优化: 胶囊按钮组 -> 紧凑下拉（select），状态同步与数据流不变
// ============================================================
function bthidBtns() {
  return {
    btMode:   document.getElementById('btModeSel'),
    hidCombo: document.getElementById('hidComboSel'),
  };
}

/* 11-26: 测试版恢复蓝牙开关（正式版/上位机不提供，固件按槽读取） */
function updateBtHidUI() {
  const b = bthidBtns();
  const classicOn = (config.bt_en_flags & 1) !== 0;
  const bleOn     = (config.bt_en_flags & 2) !== 0;
  /* 12-20: 「模式」单选（原「蓝牙」下拉 + 运行状态页「USB 音频模式」开关合并）：
     值 1=仅 BR/EDR 2=仅 BLE 3=两者都开（槽位 bt_en_flags，写入+重启生效）；
     12-21: USB 麦克风选项已移到「槽位」下拉的 USB 项（见 setSlot/updateSlotUI），
     「模式」下拉只保留 3 个蓝牙选项。 */
  if (b.btMode) {
    const v = config.bt_en_flags & 3 || 3;
    /* 12-21: 闭合框里同时显示 HID 二级选择结果（同上位机）：
       如「仅 BLE · 键鼠」「BR/EDR + BLE · BLE·触摸板」；弹层选项仍显示基础文案(data-base) */
    [...b.btMode.options].forEach(o => {
      if (o.dataset.base === undefined) o.dataset.base = o.textContent.trim();
      o.textContent = o.dataset.base;
    });
    const mBase = ((config.hid_mode | 0) === 1) ? '触摸板' : '键鼠';
    /* 12-21: 双模时给键鼠标明 HID 走哪个通道(BLE/BR/EDR) */
    const m = (v === 3) ? (((config.hid_transport | 0) === 0 ? 'BLE ' : 'BR/EDR ') + mBase) : mBase;
    b.btMode.value = String(v);
    const curOpt = b.btMode.options[b.btMode.selectedIndex];
    /* 12-21: 槽位=USB 视图时通道只有 USB，模式框固定显示「USB HID + 麦克风」且不可展开蓝牙选项；
      闭合框精简为「双模 · 键鼠/触摸板」/「仅 BLE · …」/「仅 BR/EDR · …」(通道细节留给弹层选项) */
    const inMic = usbSlotView;
    const baseShow = (v === 3) ? '双模' : (v === 1 ? '仅 BR/EDR' : (curOpt && curOpt.dataset.base ? curOpt.dataset.base : ''));
    /* 12-21: 只要模式含 BR/EDR(bit0) 就带上"麦克风"标记 */
    if (curOpt && curOpt.dataset.base) {
      /* 12-22: 闭合框不加后缀；悬停气泡里说明「重启后生效」 */
      const closedText = inMic ? 'USB 键鼠 + 麦克风' : (baseShow + ' · ' + m + ((v & 1) ? ' · 麦克风' : ''));
      curOpt.textContent = closedText;
      /* 12-22: 鼠标悬停模式框时弹出白底提示气泡（.vk-tip 通用 data-tip 机制） */
      if (inMic) b.btMode.removeAttribute('data-tip');
      else b.btMode.setAttribute('data-tip', '当前：' + closedText + '（切换后需写入并重启生效）');
    }
    b.btMode.disabled = !port || inMic;
    b.btMode.classList.toggle('usb-only', inMic);
  }
  /* HID 合并下拉: 值 = 通道*2 + 模式。对应蓝牙协议栈关闭的选项置灰不可选 */
  if (b.hidCombo) {
    const t = (config.hid_transport === 1) ? 1 : 0;
    const m = ((config.hid_mode | 0) === 1) ? 1 : 0;
    b.hidCombo.value = String(t * 2 + m);
    b.hidCombo.disabled = !port;
    const opts = b.hidCombo.options;
    if (opts[0]) opts[0].disabled = !bleOn || !port;
    if (opts[1]) opts[1].disabled = !bleOn || !port;
    if (opts[2]) opts[2].disabled = !classicOn || !port;
    if (opts[3]) opts[3].disabled = !classicOn || !port;
  }
}

/* 12-19 界面联动: HID 通道必须落在还开着的蓝牙协议栈上。
   只开 BLE（关 BR/EDR）时 HID 只能是 BLE；只开经典（关 BLE）时 HID 只能是 BR/EDR。
   发生自动切换返回 true，调用方决定如何提示/记日志。 */
function normalizeHidTransport() {
  const classicOn = (config.bt_en_flags & 1) !== 0;
  const bleOn     = (config.bt_en_flags & 2) !== 0;
  if (config.hid_transport === 1 && !classicOn && bleOn) { config.hid_transport = 0; return true; }
  if (config.hid_transport === 0 && !bleOn && classicOn) { config.hid_transport = 1; return true; }
  return false;
}

/* 11-26 旧胶囊按钮入口（保留供旧逻辑/外部调用），改为直接设定位掩码 */
function toggleBtFlag(bit) {
  setBtMode((config.bt_en_flags & bit) ? (config.bt_en_flags & ~bit) : (config.bt_en_flags | bit));
}

/* 12-19 优化: 蓝牙下拉设置（1=仅 BR/EDR 2=仅 BLE 3=两者都开；0 非法）
   12-20: 下拉已改名「模式」；12-21: 第 4 项「USB 麦克风」移到「槽位」下拉的 USB 项
   （见 setSlot → usbAudioSelectMic()/usbAudioLeaveMic()），这里只处理蓝牙协议栈组合。 */
function setBtMode(v) {
  if (!(v >= 1 && v <= 3)) { updateBtHidUI(); return; }
  if (v === (config.bt_en_flags & 3)) {
    updateBtHidUI();
    return;
  }
  config.bt_en_flags = v;
  /* 关掉某个协议栈后, 若 HID 通道正指向它 → 自动切到另一个还开着的通道 */
  if (normalizeHidTransport()) {
    const hidName = (config.hid_transport === 0) ? 'BLE' : 'BR/EDR';
    log('HID 通道自动切到 ' + hidName + '（原通道对应的蓝牙已关闭）', 'info');
    toast('HID 通道已自动切换到 ' + hidName, 'info');
  }
  updateBtHidUI();
  log('蓝牙开关: BR/EDR=' + ((config.bt_en_flags & 1) ? '开' : '关') +
      ' BLE=' + ((config.bt_en_flags & 2) ? '开' : '关') + '（写入后生效，重启设备）', 'info');
}

/* 12-19 优化: HID 合并下拉 —— 值 = 通道*2 + 模式:
   0 BLE·键鼠 1 BLE·触摸板 2 BR/EDR·键鼠 3 BR/EDR·触摸板。
   通道仍写入 hid_transport(写入后立即生效)，模式仍写入 hid_mode(断开重连/重启生效)。 */
function setHidCombo(v) {
  if (!(v >= 0 && v <= 3)) { updateBtHidUI(); return; }
  const t = (v >> 1) & 1;          /* 0=BLE 1=BR/EDR */
  const m = v & 1;                 /* 0=键鼠 1=触摸板 */
  if (t === 1 && !(config.bt_en_flags & 1)) {
    toast('BR/EDR 经典蓝牙已关闭，HID 只能用 BLE', 'error');
    updateBtHidUI();
    return;
  }
  if (t === 0 && !(config.bt_en_flags & 2)) {
    toast('BLE 已关闭，HID 只能用 BR/EDR', 'error');
    updateBtHidUI();
    return;
  }
  config.hid_transport = t;
  config.hid_mode = m;
  updateBtHidUI();
  log('HID: ' + (t === 0 ? 'BLE' : 'BR/EDR') + ' · ' + (m === 1 ? '触摸板模式' : '键鼠模式')
      + '（通道写入后立即生效；模式/描述符需断开重连或重启设备生效）', 'info');
}

/* 12-20: 二级菜单(网页端「蓝牙」下拉 → 悬停展开 HID 项)一次选定「蓝牙模式 + HID」。
   等价于先 setBtMode 再 setHidCombo, 但作为一次操作提交:
   不会出现"HID 通道自动切到 xxx"的中间提示(用户已经在二级菜单里明确选了 HID)。
   参数: btVal = 1 仅 BR/EDR / 2 仅 BLE / 3 两者都开; hidVal = 通道*2 + 模式 (同 hidComboSel)。 */
function applyBtHidSelection(btVal, hidVal) {
  if (!(btVal >= 1 && btVal <= 3)) return;
  const t = (hidVal >> 1) & 1;          /* 0=BLE 1=BR/EDR */
  const m = hidVal & 1;                 /* 0=键鼠 1=触摸板 */
  if ((t === 1 && !(btVal & 1)) || (t === 0 && !(btVal & 2))) return;   /* 对应协议栈没开, 不可选 */
  const btChanged = btVal !== (config.bt_en_flags & 3);
  const hidChanged = (config.hid_transport !== t) || ((config.hid_mode | 0) !== m);
  if (!btChanged && !hidChanged) {
    /* 12-21: 退出 USB 麦克风模式由「槽位」下拉负责（选回蓝牙槽），这里只改槽位配置 */
    updateBtHidUI();
    return;
  }
  config.bt_en_flags = btVal;
  config.hid_transport = t;
  config.hid_mode = m;
  updateBtHidUI();
  if (btChanged) {
    log('蓝牙开关: BR/EDR=' + ((btVal & 1) ? '开' : '关') + ' BLE=' + ((btVal & 2) ? '开' : '关')
        + '（写入后生效，重启设备）', 'info');
  }
  if (hidChanged) {
    log('HID: ' + (t === 0 ? 'BLE' : 'BR/EDR') + ' · ' + (m === 1 ? '触摸板模式' : '键鼠模式')
        + '（通道写入后立即生效；模式/描述符需断开重连或重启设备生效）', 'info');
  }
}

/* 12-19: HID 模式(每槽): 0=键鼠模式(默认) 1=触摸板模式。
   两种模式对应两套 HID 描述符(键鼠模式不含 Touch Screen 集合，安卓不再忽略鼠标)；
   主机在连接时读取描述符，所以写入配置后需断开重连或重启设备生效。 */
function setHidMode(v) {
  config.hid_mode = (v === 1) ? 1 : 0;
  updateBtHidUI();
  log('HID 模式: ' + (config.hid_mode === 1 ? '触摸板模式（手势可用，安卓忽略鼠标）' : '键鼠模式（键鼠/多媒体正常）')
      + '（写入后断开重连或重启设备生效）', 'info');
}

function setHidTransport(v) {
  /* 通道对应的协议栈关着时不允许选（下拉禁用 + 这里兜底拦截） */
  if (v === 1 && !(config.bt_en_flags & 1)) {
    toast('BR/EDR 经典蓝牙已关闭，HID 通道只能用 BLE', 'error');
    updateBtHidUI();
    return;
  }
  if (v === 0 && !(config.bt_en_flags & 2)) {
    toast('BLE 已关闭，HID 通道只能用 BR/EDR', 'error');
    updateBtHidUI();
    return;
  }
  config.hid_transport = (v === 0) ? 0 : 1;
  updateBtHidUI();
  log('HID 通道: ' + (config.hid_transport === 0 ? 'BLE' : 'BR/EDR') + '（写入后立即生效）', 'info');
}

// ============================================================
// 12-19 悬停提示气泡（对齐上位机自绘气泡 btFlagTip；替代浏览器原生 title 的"白底黑框"样式）
//   所有带 data-tip 的控件共用一个 .vk-tip 气泡: 文案取 data-tip, 显示在控件正上方居中,
//   左右钳制在视口内, 顶部放不下时翻到控件下方。
//   当前接入: 蓝牙开关 BR/EDR / BLE 胶囊、操作条「复制」按钮。
//   说明: 这些按钮在未连接时是 disabled 的, 浏览器不会给 disabled 按钮派发
//   mouseenter/mouseleave ⇒ 在 document 上监听 mousemove 并按坐标命中 [data-tip],
//   禁用/可用两种状态下悬停都能正常弹出。
// ============================================================
(function initTooltips() {
  const tip = document.createElement('div');
  tip.className = 'vk-tip';
  tip.setAttribute('role', 'tooltip');
  document.body.appendChild(tip);
  let cur = null;

  function hit(x, y) {
    /* 12-21: 排除 .seg-btn —— 空中鼠标触发方式按钮已由 12-modal-render.js 的白色 .seg-tip 负责, 避免同时弹两个气泡 */
    const list = document.querySelectorAll('[data-tip]:not(.seg-btn)');
    for (const el of list) {
      const r = el.getBoundingClientRect();
      if (r.width && r.height && x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) return el;
    }
    return null;
  }
  function show(el) {
    cur = el;
    tip.textContent = el.getAttribute('data-tip') || '';
    /* 12-23: 所有 .vk-tip 已统一为白底卡片气泡（不再有深色黑底样式） */
    tip.classList.add('show');
    /* 01-01: 左侧 60px 侧边栏的图标（logo/按键配置/运行状态/固件升级/更多）提示改到
       图标右侧、与图标垂直居中，样式与上位机 logoTip 一致（白底小卡、无投影、右侧定位）：
       图标紧贴视口左缘，若沿用下方"正上方居中"会被视口钳到 x=4 盖住侧边栏/相邻图标。
       left = 图标右缘 + 10px，对应上位机 mapToItem(width + 10, height / 2)；
       小卡尺寸类 .vk-tip-side 需在量 offsetWidth/Height 之前加上，否则量到的是大卡尺寸。 */
    const side = el.closest ? el.closest('.sidebar') : null;
    tip.classList.toggle('vk-tip-side', !!side);
    const r = el.getBoundingClientRect();
    const w = tip.offsetWidth, h = tip.offsetHeight;
    if (side) {
      let left = r.right + 10;
      let top = r.top + r.height / 2 - h / 2;
      top = Math.max(4, Math.min(top, window.innerHeight - h - 4));
      if (left + w > window.innerWidth - 4) left = Math.max(4, window.innerWidth - w - 4);
      tip.style.left = left + 'px';
      tip.style.top = top + 'px';
      return;
    }
    /* 与上位机一致: 控件正上方居中, 超出视口左右边缘时钳制 */
    let left = r.left + r.width / 2 - w / 2;
    left = Math.max(4, Math.min(left, window.innerWidth - w - 4));
    let top = r.top - 6 - h;
    if (top < 4) top = r.bottom + 6;   // 顶部空间不够时翻到控件下方
    tip.style.left = left + 'px';
    tip.style.top = top + 'px';
  }
  function hide() {
    cur = null;
    tip.classList.remove('show');
  }
  /* 当前悬停元素是否位于某个已展开的自定义下拉弹层上（下拉/其 label） */
  function isOpenSelectHost(el) {
    if (typeof spIsOpen !== 'function' || !spIsOpen()) return false;
    if (el.tagName === 'SELECT') return true;
    if (el.tagName === 'LABEL') {
      var f = el.getAttribute('for');
      var sel = f ? document.getElementById(f) : null;
      return !!(sel && sel.tagName === 'SELECT');
    }
    return false;
  }
  document.addEventListener('mousemove', (e) => {
    const el = hit(e.clientX, e.clientY);
    /* 「复制」的下拉菜单展开期间不再弹气泡, 避免盖住菜单或来回闪；
       12-22: 下拉展开自定义弹层时也不弹悬停气泡，避免和选项提示叠在一起
       12-23: 槽位/休眠/模式三个下拉统一处理（spIsOpen() 无参=任意下拉弹层已打开） */
    if (!el || (el.id === 'copyBtn' && document.querySelector('#copyDropdown.open'))
        || isOpenSelectHost(el)) {
      if (cur) hide();
      return;
    }
    if (el !== cur) show(el);
  });
  /* 按下即收起: 例如点「复制」后下方会弹出槽位菜单, 气泡不该继续挂在上方 */
  document.addEventListener('mousedown', hide, true);
  document.addEventListener('touchstart', hide, { capture: true, passive: true });
  /* 滚动/缩放窗口时直接收起, 避免气泡悬在原位 */
  window.addEventListener('scroll', hide, true);
  window.addEventListener('resize', hide);
})();

async function writeConfig() {
  if (isBusy) { toast('正在处理中...', 'info'); return; }
  isBusy = true;
  setControlsBusy(true);
  log('→ 写入配置 (' + slotName(currentSlot) + ' 槽位)...', 'info');

  try {
    /* 12-21 v2: 先下发 7 张卡各自的触摸板 profile(SET 只更新内存), 随后 CMD_WRITE 统一保存
     * 12-31: 每卡独立参数是 v1.4.5 新增，旧固件直接跳过（省掉无意义的 1.5s 超时等待） */
    if (vkTpProfilesSupported()) {
      const tpProfOk = await writeTpProfiles(currentSlot);
      if (!tpProfOk) log('· 固件不支持每卡独立触摸板参数(旧版本), 本次只写旧整槽字段', 'info');
    } else {
      log('· 固件 v' + vkCurFwVersion() + ' 不支持每卡独立触摸板参数，跳过该步（按旧整槽字段写入）', 'info');
    }
    // 10-05: 完整 payload = 315 字节（原 297 + EC 按压滚动两键 9+9）。
    //   紧凑布局，无 padding，payload 索引 + 8 = buf 索引。
    //   固件按 data_len 分段判读 ⇒ 新固件发短包安全；但旧固件接收缓冲上限(CONF_PKT_MAX)
    //   较小，超长帧会被静默丢弃（见 sendConfigWriteCompat 的版本选择 + 降级阶梯）。
    /* 11-25: 315 -> 317：尾部追加 hid_transport(315) 与 bt_en_flags(316)。 */
    /* 12-19 兜底: 绝不把矛盾组合(HID 通道指向已关闭的协议栈)写进设备 */
    if (normalizeHidTransport()) updateBtHidUI();
    const payload = new Uint8Array(494);   // 12-21: 330 -> 494, 尾部追加触摸板自定义轨迹(330..493)
    payload[0] = config.air_mouse_mode & 0xFF;
    payload[1] = config.air_mouse_speed & 0xFF;

    // C1/C2/C3 主键 @2/11/20
    for (let i = 0; i < 3; i++) putKeyBlock(payload, 2 + i * 9, config.keys[i]);

    // 29: sleep_min(LE16)。0=永不; 45~240 合法; <45 钳制到 45
    let sm = config.sleep_min;
    if (isNaN(sm) || sm < 0) sm = 0;
    if (sm > 240) sm = 240;
    if (sm > 0 && sm < 45) sm = 45;
    payload[29] = sm & 0xFF;
    payload[30] = (sm >> 8) & 0xFF;

    // 31..42: 方向 / 摇一摇(开关·灵敏度·触发键)
    payload[31] = config.air_mouse_dir & 0xFF;
    payload[32] = config.shake_enabled ? 1 : 0;
    payload[33] = config.shake_sens & 0xFF;
    putKeyBlock(payload, 34, config.shake_key);

    // 43..96: L2 / L3 / L1 / EC正转 / EC按下 / EC反转
    putKeyBlock(payload, 43, config.l_key[1]);
    putKeyBlock(payload, 52, config.l_key[2]);
    putKeyBlock(payload, 61, config.l_key[0]);
    putKeyBlock(payload, 70, config.ec_cw);
    putKeyBlock(payload, 79, config.ec_press);
    putKeyBlock(payload, 88, config.ec_ccw);

    // 97..150: C1/C2/C3 的双击、长按
    putKeyBlock(payload,  97, config.c_dbl[0]);
    putKeyBlock(payload, 106, config.c_lng[0]);
    putKeyBlock(payload, 115, config.c_dbl[1]);
    putKeyBlock(payload, 124, config.c_lng[1]);
    putKeyBlock(payload, 133, config.c_dbl[2]);
    putKeyBlock(payload, 142, config.c_lng[2]);

    // 151..152 占位(reserved_tail) | 153..155 C 键模式 | 156 占位
    payload[153] = config.c_mode[0] & 0xFF;
    payload[154] = config.c_mode[1] & 0xFF;
    payload[155] = config.c_mode[2] & 0xFF;

    // 157..183: C 手势单击 | 184 占位
    putKeyBlock(payload, 157, config.c_tap[0]);
    putKeyBlock(payload, 166, config.c_tap[1]);
    putKeyBlock(payload, 175, config.c_tap[2]);

    // 185..187: L 键模式
    payload[185] = config.l_mode[0] & 0xFF;
    payload[186] = config.l_mode[1] & 0xFF;
    payload[187] = config.l_mode[2] & 0xFF;

    // 188..241: L1/L2/L3 双击、长按
    putKeyBlock(payload, 188, config.l_dbl[0]);
    putKeyBlock(payload, 197, config.l_lng[0]);
    putKeyBlock(payload, 206, config.l_dbl[1]);
    putKeyBlock(payload, 215, config.l_lng[1]);
    putKeyBlock(payload, 224, config.l_dbl[2]);
    putKeyBlock(payload, 233, config.l_lng[2]);

    // 242..268: L 手势单击
    putKeyBlock(payload, 242, config.l_tap[0]);
    putKeyBlock(payload, 251, config.l_tap[1]);
    putKeyBlock(payload, 260, config.l_tap[2]);

    // 269: EC 按下模式 | 270..296: EC 按下 双击/长按/单击
    payload[269] = config.ec_press_mode & 0xFF;
    putKeyBlock(payload, 270, config.ec_press_dbl);
    putKeyBlock(payload, 279, config.ec_press_lng);
    putKeyBlock(payload, 288, config.ec_press_tap);

    // 297..305 / 306..314: EC 按压滚动（10-05 新增，对应固件结构体 @304 / @313）
    putKeyBlock(payload, 297, config.ec_cw_press);
    putKeyBlock(payload, 306, config.ec_ccw_press);

    // 315: HID 通道（0=BLE 1=BR/EDR）  316: 蓝牙开关位（bit0 经典 bit1 BLE）
    payload[315] = config.hid_transport & 0xFF;
    /* 11-26 测试版恢复「蓝牙」开关：按界面状态下发 bit0=经典 bit1=BLE */
    payload[316] = config.bt_en_flags & 0xFF;
    // 317..328: 12-19 触摸板模拟参数(紧凑无 padding, 与固件 dfu_device.c data_len>=329 分支一致)
    payload[317] = 1;   // 12-21: 选了触摸板手势即启用(开关已从 UI 去掉), 固定写 1
    payload[318] = tpClamp('tp_travel_pct', config.tp_travel_pct) & 0xFF;
    payload[319] = tpClamp('tp_start_pct', config.tp_start_pct) & 0xFF;
    payload[320] = tpClamp('tp_step_ms', config.tp_step_ms) & 0xFF;
    { const v = tpClamp('tp_duration_ms', config.tp_duration_ms);
      payload[321] = v & 0xFF; payload[322] = (v >> 8) & 0xFF; }
    { const v = tpClamp('tp_tap_ms', config.tp_tap_ms);
      payload[323] = v & 0xFF; payload[324] = (v >> 8) & 0xFF; }
    { const v = tpClamp('tp_cooldown_ms', config.tp_cooldown_ms);
      payload[325] = v & 0xFF; payload[326] = (v >> 8) & 0xFF; }
    { const v = tpClamp('tp_hold_ms', config.tp_hold_ms);
      payload[327] = v & 0xFF; payload[328] = (v >> 8) & 0xFF; }
    // 329: 12-19 HID 模式(0=键鼠模式 1=触摸板模式, 固件结构体 @344 / payload[329])
    // 主机在连接时读取 HID 描述符 ⇒ 写入后需断开重连或重启设备生效
    payload[329] = (config.hid_mode === 1) ? 1 : 0;
    // 330..493: 12-21 触摸板自定义轨迹(与固件 dfu_device.c data_len>=494 分支一致)
    {
        let pts = Array.isArray(config.tp_custom_pts) ? config.tp_custom_pts : [];
        let cnt = Math.min(Math.max((config.tp_custom_count | 0), 0), 40, Math.floor(pts.length / 2));
        let iv = parseInt(config.tp_custom_interval_ms, 10);
        if (!isFinite(iv) || iv < 4 || iv > 100) iv = 10;
        payload[330] = cnt;
        payload[331] = iv;
        payload[332] = 0; payload[333] = 0;
        for (let i = 0; i < cnt; i++) {
            const x = Math.max(0, Math.min(32767, parseInt(pts[i * 2], 10) || 0));
            const y = Math.max(0, Math.min(32767, parseInt(pts[i * 2 + 1], 10) || 0));
            payload[334 + i * 4]     = x & 0xFF;
            payload[334 + i * 4 + 1] = (x >> 8) & 0xFF;
            payload[334 + i * 4 + 2] = y & 0xFF;
            payload[334 + i * 4 + 3] = (y >> 8) & 0xFF;
        }
    }
    /* 11-25 诊断：打印 payload 尾部（[313..316],[329]），确认 hid_transport / bt_en_flags / hid_mode 真的发出去了 */
    log('· payload len=' + payload.length + ' tail=' +
        [payload[313], payload[314], payload[315], payload[316], payload[329]]
          .map(v => v.toString(16).padStart(2, '0')).join(' '), 'info');

    /* 12-31: 按固件包长上限自动裁剪 payload（旧固件超长帧会静默丢弃），不再直接写死 494 */
    const w = await sendConfigWriteCompat(payload, currentSlot);
    if (w.ok) {
      const compat = w.len < payload.length;
      log('✓ 配置写入成功 (' + slotName(currentSlot) + ' 槽位' +
          (compat ? '，旧固件兼容模式 ' + w.len + 'B' : '') + ')', 'success');
      toast(compat ? '写入成功（旧固件兼容模式）' : '写入成功', 'success');
      if (compat) {
        log('· 当前固件不支持的尾部新字段（触摸板参数/自定义轨迹等）本次未下发，设备保持原值', 'info');
      }
      /* 12-03: 写入成功后该槽的设备内容 = 内存里的 config，快照同步（复制时用它） */
      slotCache[currentSlot] = { cfg: cloneConfig(config), from: 'device' };
    } else {
      const code = w.resp.length >= 1 ? w.resp[0] : -1;
      throw new Error('设备拒绝配置 (resp[0]=' + code +
          (code === -1 ? '，设备无响应，请确认固件版本/连接正常' : '') + ')');
    }
  } catch (e) {
    log('✗ 写入失败: ' + e.message, 'error');
    toast('写入失败: ' + e.message, 'error');
  } finally {
    isBusy = false;
    setControlsBusy(false);
  }
}

async function resetConfig() {
  if (isBusy) { toast('正在处理中...', 'info'); return; }
  if (!confirm('确定要恢复' + slotName(currentSlot) + ' 槽位的默认配置吗？当前所有改键设置将被清除。')) return;

  isBusy = true;
  setControlsBusy(true);
  log('→ 恢复默认配置 (' + slotName(currentSlot) + ' 槽位)...', 'info');

  try {
    const header = buildHeader(CMD_RESET, 0, currentSlot);
    const resp = await sendAndReceive(header, 1);  // 设备返回 1 字节状态码
    if (resp.length >= 1 && resp[0] === 0x00) {
      log('✓ 已恢复默认配置 (' + slotName(currentSlot) + ' 槽位)', 'success');
      toast('已恢复默认', 'success');
      /* 恢复默认时一并把拖动过的摘要卡片复位（复用右上角同名逻辑） */
      if (typeof resetAllCardPos === 'function') resetAllCardPos();
      setTimeout(readConfig, 300);
    } else {
      throw new Error('设备拒绝重置');
    }
  } catch (e) {
    log('✗ 恢复默认失败: ' + e.message, 'error');
    toast('恢复失败: ' + e.message, 'error');
  } finally {
    isBusy = false;
    setControlsBusy(false);
  }
}

async function previewRgb(keyIndex) {
  if (!port || isBusy) return;
  const k = config.keys[keyIndex];
  try {
    const payload = new Uint8Array(6);
    payload[0] = keyIndex;
    payload[1] = k.rgb_enabled ? 1 : 0;
    payload[2] = (k.rgb_color >> 16) & 0xFF;
    payload[3] = (k.rgb_color >> 8) & 0xFF;
    payload[4] = k.rgb_color & 0xFF;
    payload[5] = k.rgb_brightness;

    const header = buildHeader(CMD_RGB, payload.length, 0);
    const data = new Uint8Array(header.length + payload.length);
    data.set(header, 0);
    data.set(payload, header.length);

    // 预览不阻塞主流程，fire-and-forget
    if (port.writable) {
      const w = port.writable.getWriter();
      await w.write(data);
      w.releaseLock();
    }
  } catch (e) { /* 预览失败静默 */ }
}

function setControlsBusy(busy) {
  ['readBtn', 'writeBtn', 'resetBtn'].forEach(id => {
    document.getElementById(id).disabled = busy || !port;
  });
  const slotSelEl = document.getElementById('slotSel');
  if (slotSelEl) slotSelEl.disabled = busy || !port;
  document.getElementById('sleepMin').disabled = busy || !port;
  /* 12-03: 复制按钮 —— 连着设备，或本会话读过别的槽（有快照）时都可用 */
  const copyBtnEl = document.getElementById('copyBtn');
  if (copyBtnEl) {
    const hasOtherCache = slotCache.some((c, i) => c && i !== currentSlot);
    copyBtnEl.disabled = busy || (!port && !hasOtherCache);
  }
  /* 11-25: 蓝牙/HID 两块卡片的按钮跟随连接状态 */
  if (typeof updateBtHidUI === 'function') updateBtHidUI();
}

// ============================================================
// 灯效测试 (手动测试 LED) —— 与上位机 LightMonitor 一致
//   通道优先级: 蓝牙(BLE) > USB > 无设备
//   BLE: 服务 0xFF00 / 特征 0xFF01, 写 1 字节状态 (ble_led_worker.py)
//   USB: CMD_LED(0x04) + 1 字节状态 (config_worker.py conf_led)
//   状态: 0=关灯 1=黄灯 2=绿灯 3=红灯
// ============================================================
const LED_SVC_UUID   = '0000ff00-0000-1000-8000-00805f9b34fb';
const LED_CHAR_UUID  = '0000ff01-0000-1000-8000-00805f9b34fb';
const BATT_SVC_UUID  = '0000180f-0000-1000-8000-00805f9b34fb';
const BATT_CHAR_UUID = '00002a19-0000-1000-8000-00805f9b34fb';

let bleDevice = null;
let bleLedChar = null;
let bleBattery = -1;

function ledChannel() {
  if (bleDevice && bleDevice.gatt && bleDevice.gatt.connected && bleLedChar) return 'ble';
  if (port) return 'usb';
  return 'none';
}

function updateLedChannel() {
  const ch = ledChannel();
  const badge = document.getElementById('ledChannel');
  /* ★ 10-06: 「连接蓝牙」按钮已按用户要求从页面移除 ⇒ 这里必须 null 保护。
     本函数在页面加载时(以及每次通道变化时)都会跑, 直接写 btn.textContent 会抛
     TypeError 并中断调用方。按钮不在了, BLE 分支只更新徽章/电量即可。 */
  const btn = document.getElementById('bleLedBtn');
  const batt = document.getElementById('ledBattery');
  if (!badge) return;
  if (ch === 'ble') {
    badge.textContent = '通道：蓝牙';
    badge.className = 'channel-badge ble';
    if (btn) btn.textContent = '断开蓝牙';
    if (batt) batt.textContent = (bleBattery >= 0 && bleBattery <= 100) ? '电量 ' + bleBattery + '%' : '';
  } else if (ch === 'usb') {
    badge.textContent = '通道：USB';
    badge.className = 'channel-badge usb';
    if (btn) btn.textContent = '连接蓝牙';
    if (batt) batt.textContent = '';
  } else {
    badge.textContent = '通道：无设备';
    badge.className = 'channel-badge none';
    if (btn) btn.textContent = '连接蓝牙';
    if (batt) batt.textContent = '';
  }
}

async function toggleBleLed() {
  if (bleDevice && bleDevice.gatt && bleDevice.gatt.connected) {
    disconnectBleLed();
  } else {
    await connectBleLed();
  }
}

async function connectBleLed() {
  if (!('bluetooth' in navigator)) {
    toast('当前浏览器不支持 Web Bluetooth，请用 Chrome / Edge', 'error');
    log('浏览器不支持 Web Bluetooth API', 'error');
    return;
  }
  try {
    log('请求配对 VibeKey-F3 蓝牙设备...', 'info');
    bleDevice = await navigator.bluetooth.requestDevice({
      // 不用 services 过滤: VibeKey-F3 不在广播里带 0xFF00, 会导致 Chrome "找不到兼容设备"。
      // acceptAllDevices 显示所有附近设备, 用户手动选 VibeKey-F3; optionalServices 声明后续要访问的服务。
      acceptAllDevices: true,
      optionalServices: [0xff00, 0x180f],
    });
    log('已选择设备: ' + (bleDevice.name || 'VibeKey-F3'), 'success');
    const server = await bleDevice.gatt.connect();
    log('GATT 已连接，发现 LED 服务 (0xFF00)...', 'info');
    let svc;
    try {
      svc = await server.getPrimaryService(0xff00);
    } catch (_) {
      throw new Error('该设备不支持 VibeKey LED 服务 (0xFF00)，请确认选择的是 VibeKey-F3 设备，或设备固件已支持 LED 服务');
    }
    bleLedChar = await svc.getCharacteristic(0xff01);
    log('LED 特征已就绪 (0xFF01)', 'success');
    // 读取电量 (Battery Service 0x180F / 0x2A19)，失败静默
    try {
      const bs = await server.getPrimaryService(0x180f);
      const bc = await bs.getCharacteristic(0x2a19);
      const val = await bc.readValue();
      bleBattery = val.getUint8(0);
    } catch (e) {
      bleBattery = -1;
    }
    bleDevice.addEventListener('gattserverdisconnected', () => {
      bleLedChar = null;
      bleBattery = -1;
      log('蓝牙已断开 (GATT 断开)', 'warn');
      updateLedChannel();
    });
    updateLedChannel();
    toast('蓝牙 LED 服务已连接', 'success');
  } catch (e) {
    if (e.name === 'NotFoundError') {
      log('用户取消了蓝牙配对', 'warn');
    } else {
      log('蓝牙连接失败: ' + e.name + ' - ' + e.message, 'error');
      toast('蓝牙连接失败: ' + e.message, 'error');
    }
    bleDevice = null;
    bleLedChar = null;
    bleBattery = -1;
    updateLedChannel();
  }
}

function disconnectBleLed() {
  try {
    if (bleDevice && bleDevice.gatt && bleDevice.gatt.connected) bleDevice.gatt.disconnect();
  } catch (e) { /* ignore */ }
  bleLedChar = null;
  bleDevice = null;
  bleBattery = -1;
  log('蓝牙已断开', 'warn');
  updateLedChannel();
}

// USB 通道: CMD_LED(0x04), 帧头 slot=0 len=1 + 1 字节状态
async function sendLedUsb(state) {
  const header = buildHeader(CMD_LED, 1, 0);
  const data = new Uint8Array(9);
  data.set(header, 0);
  data[8] = state;
  const resp = await sendAndReceive(data, 1);
  return resp.length >= 1 && resp[0] === 0x00;
}

// BLE 通道: 写 1 字节到 0xFF01 (优先 with-response, 失败回退 without-response)
async function sendLedBle(state) {
  if (!bleLedChar) return false;
  const buf = new Uint8Array([state]);
  try {
    await bleLedChar.writeValue(buf);
    return true;
  } catch (e) {
    try {
      await bleLedChar.writeValueWithoutResponse(buf);
      return true;
    } catch (e2) {
      return false;
    }
  }
}

async function sendLed(state) {
  // 4=蓝灯: 固件 10-21 新增状态(LED_STATE_BLUE, 借 LED1/PA5), 与上位机 sendState(4) 对齐。
  const names = { 0: '关灯', 1: '黄灯', 2: '绿灯', 3: '红灯', 4: '蓝灯' };
  const ch = ledChannel();
  if (ch === 'ble') {
    const ok = await sendLedBle(state);
    if (ok) { log('✓ LED 手动测试: ' + names[state] + ' (蓝牙)', 'success'); toast(names[state], 'success'); }
    else { log('✗ LED 下发失败 (蓝牙)', 'error'); toast('蓝牙 LED 下发失败', 'error'); }
  } else if (ch === 'usb') {
    if (isBusy) { toast('正在处理中...', 'info'); return; }
    isBusy = true;
    setControlsBusy(true);
    try {
      const ok = await sendLedUsb(state);
      if (ok) { log('✓ LED 手动测试: ' + names[state] + ' (USB)', 'success'); toast(names[state], 'success'); }
      else { log('✗ LED 下发失败 (USB)', 'error'); toast('USB LED 下发失败', 'error'); }
    } catch (e) {
      log('✗ LED 下发异常: ' + e.message, 'error');
      toast('LED 下发异常', 'error');
    } finally {
      isBusy = false;
      setControlsBusy(false);
    }
  } else {
    log('LED 手动测试失败: 无可用通道', 'warn');
    toast('无可用通道：请连接 USB 或先连接蓝牙', 'warn');
  }
}

// ============================================================
// 固件升级 (OTA) —— 与上位机 ota_worker.py 完全对齐 (USB 串口)
//   帧: [OTA_MAGIC(0x4F544100) LE + 固件长度 LE] + 固件体 + CRC32(LE)
//   预检: 分区上限 / ARMv7-M 向量表 / 内嵌型号标识
//   升级后: 重握手验证版本 (设备会重启 + USB 重新枚举)
// ============================================================
const OTA_MAGIC = 0x4F544100;
const OTA_REGION_LIMIT = 0x12C00000 - 0x12680000;  // 0x580000
const FW_MODEL_TAG = 'VIBEKEYF3-FWIMG-7F3A9C21';

let otaFirmware = null;       // { name, data:Uint8Array, size, __local, handle }
let otaFileHandle = null;     // 12-22: 本地固件的 FileSystemFileHandle（相当于"文件路径"引用，点升级时重新 getFile 读取最新内容）
let otaTransferring = false;
let otaAbort = false;
let otaWriter = null;         // 12-23: 当前正在写的串口 writer，用于「取消」时 abort 掉挂起的 write，避免卡在「正在取消...」
let otaCancelReconnectPending = false;  // 01-01: 取消 OTA 后等待重连, 重连成功时刷新取消状态文案
let otaProgress = 0;
let otaTransferStart = 0;     // 12-21: 传输开始时间戳(ms), 用于显示已用/剩余时间
let otaElapsedSec = 0;        // 12-23: 本次传输已用时(秒)，停表后冻结
let otaElapsedTimer = null;   // 12-21: 传输计时刷新定时器

// 标准 CRC32 (zlib 兼容, 反射多项式 0xEDB88320)
const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320 ^ (c >>> 1)) : (c >>> 1);
    t[n] = c >>> 0;
  }
  return t;
})();

function crc32(data) {
  let c = 0xFFFFFFFF;
  for (let i = 0; i < data.length; i++) {
    c = CRC_TABLE[(c ^ data[i]) & 0xFF] ^ (c >>> 8);
  }
  return (c ^ 0xFFFFFFFF) >>> 0;
}

// ARMv7-M 向量表预检 (与 ota_worker.py is_valid_fw_image 一致)
function isFwValidImage(data) {
  if (data.length < 8) return false;
  const dv = new DataView(data.buffer, data.byteOffset, data.byteLength);
  const sp = dv.getUint32(0, true);      // 初始 MSP 应在 RAM 区
  if (!(sp >= 0x20000000 && sp < 0x30000000)) return false;
  const reset = (dv.getUint32(4, true) & ~1) >>> 0;  // Reset 向量应指向 Flash XIP + Thumb
  return reset >= 0x12000000 && reset <= 0x13FFFFFF;
}

// 固件内嵌型号标识
function containsModelTag(data) {
  const tag = new TextEncoder().encode(FW_MODEL_TAG);
  const limit = data.length - tag.length;
  for (let i = 0; i <= limit; i++) {
    let match = true;
    for (let j = 0; j < tag.length; j++) {
      if (data[i + j] !== tag[j]) { match = false; break; }
    }
    if (match) return true;
  }
  return false;
}

/* 12-22: 从 FileSystemFileHandle 读取固件并走统一预检链路（选择时预检一次；点升级时再读一次拿最新编译结果）。
   kind 用文件最初通过 pick 选择的句柄名；刷新后仍保留 __local 以便区分本地/网络来源。 */
async function loadOtaFromHandle(handle, srcLabel) {
  const f = await handle.getFile();
  const data = new Uint8Array(await f.arrayBuffer());
  if (typeof otaApplyFirmware === 'function') otaApplyFirmware(f.name, data, srcLabel);
  else {
    otaFirmware = { name: f.name, data: data, size: data.length };
    document.getElementById('otaFileName').textContent = f.name + ' (' + data.length + ' 字节)';
    setOtaStatus('已' + (srcLabel || '选择') + '固件: ' + f.name);
    updateOtaControls();
  }
  otaFirmware.__local = true;
  otaFirmware.handle = handle;
  otaFirmware.size = data.length;
  otaFileHandle = handle;
  /* 恢复正常固件显示后清掉占位态绑定过的点击重试处理 */
  { const _box = document.getElementById('otaFileName');
    if (_box) { _box.onclick = null; _box.style.cursor = ''; _box.title = ''; } }
  otaSaveHandleToDb(handle);   // 12-23: 持久化文件句柄，下次打开/刷新自动记住上次选择
}

/* ===== 12-23: 本地固件句柄持久化 (IndexedDB) =====
   FileSystemFileHandle 不能存 localStorage；存 IndexedDB 后刷新/重开页面可恢复，
   不需要每次重新「浏览」选择；若浏览器要求重新授权，点「开始升级」时会自动请求。 */
const OTA_HANDLE_DB = 'vibekey-fs';
const OTA_HANDLE_STORE = 'handles';
const OTA_HANDLE_KEY = 'ota-firmware';
function otaOpenHandleDb() {
  return new Promise((resolve, reject) => {
    if (!window.indexedDB) { reject(new Error('IndexedDB unavailable')); return; }
    const rq = indexedDB.open(OTA_HANDLE_DB, 1);
    rq.onupgradeneeded = () => {
      if (!rq.result.objectStoreNames.contains(OTA_HANDLE_STORE)) rq.result.createObjectStore(OTA_HANDLE_STORE);
    };
    rq.onsuccess = () => resolve(rq.result);
    rq.onerror = () => reject(rq.error || new Error('IndexedDB open failed'));
  });
}
async function otaSaveHandleToDb(handle) {
  try {
    const db = await otaOpenHandleDb();
    await new Promise((resolve, reject) => {
      const tx = db.transaction(OTA_HANDLE_STORE, 'readwrite');
      tx.objectStore(OTA_HANDLE_STORE).put(handle, OTA_HANDLE_KEY);
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error);
    });
    db.close();
  } catch (e) {
    log('保存本地固件位置失败: ' + (e && e.message ? e.message : e), 'warn');
  }
}
async function otaLoadHandleFromDb() {
  try {
    const db = await otaOpenHandleDb();
    const handle = await new Promise((resolve, reject) => {
      const tx = db.transaction(OTA_HANDLE_STORE, 'readonly');
      const rq = tx.objectStore(OTA_HANDLE_STORE).get(OTA_HANDLE_KEY);
      rq.onsuccess = () => resolve(rq.result || null);
      rq.onerror = () => reject(rq.error);
    });
    db.close();
    return handle;
  } catch (_) {
    return null;
  }
}
/* 页面加载时恢复上次选择的本地固件 */
async function restoreOtaHandle() {
  if (otaFirmware) return;             // 已有固件(下载/手动选择)时不覆盖
  if (typeof window.showOpenFilePicker !== 'function') return;
  const handle = await otaLoadHandleFromDb();
  if (!handle || typeof handle.getFile !== 'function') return;
  let perm = 'granted';
  try {
    if (typeof handle.queryPermission === 'function') perm = await handle.queryPermission({ mode: 'read' });
  } catch (_) { /* ignore */ }
  if (perm === 'granted') {
    try {
      await loadOtaFromHandle(handle, '恢复上次');
      log('已恢复上次选择的固件: ' + otaFirmware.name + ' (' + otaFirmware.size + ' 字节)', 'info');
      return;
    } catch (e) {
      log('恢复上次固件读取失败: ' + (e && e.message ? e.message : e), 'warn');
    }
  }
  /* 权限待授权(或读取失败)：先记住文件名并允许点升级时再请求授权/读取 */
  otaFileHandle = handle;
  otaFirmware = { name: handle.name || 'main.bin', data: null, size: 0, __local: true, handle: handle, __needsPerm: true };
  const box = document.getElementById('otaFileName');
  if (box) {
    /* 12-23: 未授权时文件名框保持默认灰色提示，不显示“上次选择……”占位文案；
       记住的句柄仍保留，点「开始升级」时会自动请求权限并读取最新文件 */
    box.textContent = '选择固件文件 - 点击浏览选择 .bin 文件';
    box.classList.remove('picked');
    box.style.cursor = '';
    box.title = '';
    box.onclick = null;
  }
  /* 12-23: 不再在状态栏显示「已记住上次固件…」提示（用户要求去掉该文案）；
     句柄仍保留，点「开始升级」会自动请求权限并读取最新文件 */
  updateOtaControls();
}
if (document.readyState === 'loading') {
  document.addEventListener('DOMContentLoaded', () => { restoreOtaHandle(); });
} else {
  setTimeout(() => { restoreOtaHandle(); }, 0);
}

/* 12-22: 「浏览」入口 —— 优先用 showOpenFilePicker 拿可重读的文件句柄(Chrome/Edge 桌面版)；
   在升级时能再次 getFile() 读到重新编译后的最新 main.bin。不支持的浏览器回退到旧的 input[type=file] 快照。 */
async function pickOtaFirmware() {
  if (typeof window.showOpenFilePicker === 'function') {
    try {
      const opts = {
        multiple: false,
        types: [{ description: '固件文件 (.bin)', accept: { 'application/octet-stream': ['.bin'] } }],
      };
      /* 12-23: 选择框默认定位到上次 main.bin 所在目录（有记住的句柄时），不用每次重新翻目录 */
      const lastHandle = (otaFirmware && otaFirmware.handle) || otaFileHandle || await otaLoadHandleFromDb();
      if (lastHandle) {
        try { opts.startIn = lastHandle; } catch (_) { delete opts.startIn; }
      }
      const handles = await window.showOpenFilePicker(opts);
      if (!handles || !handles[0]) return;
      await loadOtaFromHandle(handles[0], '选择');
      return;
    } catch (e) {
      if (e && e.name === 'AbortError') return;   // 用户取消选择
      log('文件句柄选择失败，回退 input[type=file]: ' + (e && e.message ? e.message : e), 'warn');
    }
  }
  const inp = document.getElementById('otaFileInput');
  if (inp) { inp.value = ''; inp.click(); }
}

function selectFirmwareFile(input) {
  const f = input.files && input.files[0];
  if (!f) return;
  otaFileHandle = null;   // 旧浏览器无 FileSystemFileHandle，只能保留当前快照
  const reader = new FileReader();
  reader.onload = () => {
    const data = new Uint8Array(reader.result);
    // 预检 + 状态提示统一走 otaApplyFirmware(16-ota-net.js), 与网络下载共用一条链路。
    // __local 标记来源, 供「已选固件」行区分显示。
    otaFirmware = { name: f.name, data: data, size: data.length, __local: true };
    if (typeof otaApplyFirmware === 'function') otaApplyFirmware(f.name, data, '选择');
    else {
      document.getElementById('otaFileName').textContent = f.name + ' (' + data.length + ' 字节)';
      setOtaStatus('已选择固件: ' + f.name);
      updateOtaControls();
    }
    otaFirmware.__local = true;   // otaApplyFirmware 会重建对象，重新打上本地标记
  };
  reader.readAsArrayBuffer(f);
}

function setOtaStatus(msg, isError) {
  const el = document.getElementById('otaStatus');
  el.textContent = msg;
  el.className = 'ota-status' + (isError ? ' err' : '');
}

/* 12-21: OTA 传输计时 —— 秒数转 mm:ss */
function fmtOtaDuration(sec) {
  sec = Math.max(0, Math.floor(sec));
  const m = Math.floor(sec / 60), s = sec % 60;
  return String(m).padStart(2, '0') + ':' + String(s).padStart(2, '0');
}

/* 01-01: 状态行右侧只显示传输用时(纯时间, 去掉「已用时」前缀, 靠右);
   进度百分比移到进度条右上方(#otaProgressPct, 与预检元信息同一行)。
   网络下载固件也复用 otaProgress 进度条，但没有传输用时 —— 仅在升级传输中或本次升级完成(100%)时显示 */
function otaRenderTransferInfo() {
  const info = document.getElementById('otaTransferInfo');
  if (!info) return;
  const pctEl = document.getElementById('otaProgressPct');
  const finished = !otaTransferring && otaProgress >= 100 && otaElapsedSec > 0;
  const show = otaTransferring || finished;
  if (!show) {
    info.style.display = 'none'; info.textContent = '';
    if (pctEl) { pctEl.style.display = 'none'; pctEl.textContent = ''; }
    return;
  }
  const running = !!(otaTransferring && otaTransferStart);
  const elapsed = running ? (Date.now() - otaTransferStart) / 1000 : (typeof otaElapsedSec === 'number' ? otaElapsedSec : 0);
  const pct = Math.max(0, Math.min(100, Math.floor(otaProgress || 0)));
  info.textContent = fmtOtaDuration(elapsed);
  info.style.display = '';
  if (pctEl) { pctEl.textContent = pct + '%'; pctEl.style.display = ''; }
}

/* 传输过程中定时刷新右侧用时（不显示剩余时间） */
function otaRenderTransferStatus() {
  if (!otaTransferring || !otaTransferStart) return;
  otaElapsedSec = (Date.now() - otaTransferStart) / 1000;
  otaRenderTransferInfo();
}

function otaStartTransferTimer() {
  otaStopTransferTimer();
  otaElapsedSec = 0;
  otaTransferStart = Date.now();
  setOtaStatus('正在传输固件...');
  otaRenderTransferInfo();
  otaElapsedTimer = setInterval(otaRenderTransferStatus, 200);
}

function otaStopTransferTimer() {
  /* 停表时冻结已用时，供结束/验证阶段的「用时 mm:ss」继续显示 */
  if (otaTransferStart) otaElapsedSec = (Date.now() - otaTransferStart) / 1000;
  if (otaElapsedTimer) { clearInterval(otaElapsedTimer); otaElapsedTimer = null; }
  otaTransferStart = 0;
  otaRenderTransferInfo();
}

function updateOtaUI() {
  const bar = document.getElementById('otaProgressBar');
  if (bar) bar.style.width = otaProgress + '%';
  const wrap = document.getElementById('otaProgressWrap');
  if (wrap) wrap.style.display = (otaProgress > 0 || otaTransferring) ? '' : 'none';
  otaRenderTransferInfo();
}

function updateOtaControls() {
  const btn = document.getElementById('otaBtn');
  if (otaTransferring) {
    btn.textContent = '取消';
    btn.className = 'btn btn-danger';
    btn.disabled = false;
  } else {
    btn.textContent = '开始升级';
    btn.className = 'btn btn-success';
    /* 12-23: 通道感知（对齐 QML）—— USB 需已连 USB 串口；蓝牙 BLE 需已通过蓝牙连接（Web Bluetooth） */
    const ch = (typeof otaChannelEffective === 'function') ? otaChannelEffective() : 'usb';
    const ready = (ch === 'usb')
      ? !!(port && !port.__ble)
      : (!!(port && port.__ble) && (typeof otaWebBleSupported !== 'function' || otaWebBleSupported()));
    const verOk = ch !== 'ble'
      || (typeof otaBleVersionSupported === 'function' && otaBleVersionSupported());
    btn.disabled = !(otaFirmware && ready && verOk);
  }
  if (typeof paintOtaDev === 'function') paintOtaDev();
}

/* 12-23: 可被「取消」立即打断的等待（OTA 等待重启/复验时不用干等 5s/35s） */
async function otaSleep(ms) {
  const end = Date.now() + ms;
  while (Date.now() < end) {
    if (otaAbort) throw new Error('CANCELLED');
    await sleep(Math.min(100, Math.max(0, end - Date.now())));
  }
  if (otaAbort) throw new Error('CANCELLED');
}

// 设备重启后重连 USB 串口并握手验证版本; 返回新版本字符串或 null
// 09-01 修复: 设备 USB 重新枚举后旧 SerialPort 对象失效, 除了重开旧端口,
//   还通过 navigator.serial.getPorts() 查找重新枚举的新端口并连接。
async function otaReopenAndVerify() {
  let newPort = null;
  for (let i = 0; i < 35 && !otaAbort; i++) {
    // 1) 尝试重开旧 port (某些系统/浏览器下重新枚举后旧对象仍可用)
    if (port) {
      try { try { await port.close(); } catch (e) {} } catch (e) {}
      if (await openSerialPort(port)) { newPort = port; break; }
    }
    // 2) 旧 port 不可用, 从 getPorts() 找重新枚举的新 port
    try {
      const ports = await navigator.serial.getPorts();
      for (const p of ports) {
        if (p === port) continue;   // 跳过已试过的旧对象
        if (await openSerialPort(p)) { newPort = p; break; }
      }
      if (newPort) break;
    } catch (e) { /* getPorts 暂不可用, 等下一轮 */ }
    await otaSleep(1000);
  }
  if (!newPort) return null;
  if (newPort !== port) {
    port = newPort;
    log('OTA 后设备重新枚举，已连接新串口', 'info');
  }
  // 握手验证版本
  try {
    rxBuffer = new Uint8Array(0);
    const q = buildHeader(CMD_QUERY, 0, 0);
    const w = port.writable.getWriter();
    await w.write(q);
    w.releaseLock();
    const line = await otaReadLine(2000);
    const info = parseDeviceInfo(line);
    return info.version || null;
  } catch (e) {
    return null;
  }
}

// 从串口读取一行(带超时), 用于 OTA 验证握手 / 自动连接设备验证
async function otaReadLine(timeout, p, shouldStop) {
  const target = p || port;
  if (!target || !target.readable) return '';
  const reader = target.readable.getReader();
  const decoder = new TextDecoder();
  let buf = '';
  const deadline = Date.now() + timeout;
  try {
    while (Date.now() < deadline) {
      if (shouldStop && shouldStop()) break;
      const remaining = deadline - Date.now();
      if (remaining <= 0) break;
      const { value, done } = await Promise.race([
        reader.read(),
        new Promise(res => setTimeout(() => res({ value: undefined, done: true }), Math.min(200, remaining)))
      ]);
      if (done) break;
      if (value) {
        buf += decoder.decode(value, { stream: true });
        if (buf.includes('\n')) break;
      }
    }
  } finally {
    reader.releaseLock();
  }
  const nl = buf.indexOf('\n');
  if (nl >= 0) buf = buf.slice(0, nl);
  return buf.trim();
}

async function startOta() {
  if (otaTransferring) { cancelOta(); return; }
  if (!otaFirmware) { toast('请先选择固件文件', 'warn'); return; }
  /* 12-23: 升级通道（对齐 QML otaChannelEffective: 自动=USB 优先，只连蓝牙走蓝牙） */
  const ch = (typeof otaChannelEffective === 'function') ? otaChannelEffective() : 'usb';
  if (ch === 'usb') {
    if (!port || !port.writable || port.__ble) { toast('请先通过 USB 连接设备', 'warn'); return; }
  } else {
    if (!('bluetooth' in navigator)) { toast('当前浏览器不支持 Web Bluetooth，无法蓝牙升级，请用 Chrome / Edge', 'error'); return; }
    if (!window.isSecureContext) { toast('蓝牙升级需要 HTTPS 环境（本地请用 localhost）', 'error'); return; }
    if (!(port && port.__ble)) { toast('请先通过「连接设备 → 蓝牙」连接 VibeKey-F3', 'warn'); return; }
    if (typeof otaBleVersionSupported !== 'function' || !otaBleVersionSupported()) {
      const msg = '蓝牙 BLE 升级需要设备固件版本 2.0.0 及以上，请改用 USB 串口升级';
      setOtaStatus(msg, true);
      toast(msg, 'warn');
      return;
    }
  }

  /* 12-22: 同桌面端 —— 本地固件在点击升级时重新从磁盘读取一次，
     这样选完文件后再重新编译 main.bin 也能自动用上最新固件（改前是选择时的内存快照）。 */
  if (otaFirmware.__local && otaFirmware.handle && typeof otaFirmware.handle.getFile === 'function') {
    try {
      /* 12-23: 刷新/重开后恢复的句柄可能处于 prompt 状态，借本次点击手势请求读权限 */
      const h = otaFirmware.handle;
      let perm = 'granted';
      if (typeof h.queryPermission === 'function') perm = await h.queryPermission({ mode: 'read' });
      if (perm !== 'granted' && typeof h.requestPermission === 'function') {
        perm = await h.requestPermission({ mode: 'read' });
      }
      if (perm !== 'granted') throw new Error('未授权读取本地固件');
      await loadOtaFromHandle(h, '读取最新');
      log('已从本地重新读取最新固件: ' + otaFirmware.name + ' (' + otaFirmware.size + ' 字节)', 'info');
    } catch (e) {
      setOtaStatus('重新读取本地固件失败，请重新点「浏览」选择文件', true);
      toast('重新读取固件失败: ' + (e && e.message ? e.message : e), 'error');
      return;
    }
  }
  const fw = otaFirmware.data;
  // PC 端预检
  if (fw.length + 8 + 4 > OTA_REGION_LIMIT) {
    setOtaStatus('固件过大，超过 OTA 分区上限', true);
    toast('固件过大，无法升级', 'error');
    return;
  }
  if (!isFwValidImage(fw)) {
    setOtaStatus('所选文件不是有效的固件镜像（向量表校验失败），请选择正确的 .bin 固件', true);
    toast('无效固件：向量表校验失败', 'error');
    return;
  }
  if (!containsModelTag(fw)) {
    setOtaStatus('固件文件不含本设备型号标识，可能不是 VibeKey-F3 固件', true);
    toast('非 VibeKey-F3 固件', 'error');
    return;
  }
  /* 12-23: 蓝牙 BLE 通道 —— 独立走 GATT 0xFF10 协议（见 22-ota-ble.js），
     不进下面 USB 串口分支（帧格式/流程完全不同） */
  if (ch === 'ble') { await startOtaBle(fw); return; }

  otaTransferring = true;
  otaAbort = false;
  otaAbortPromise = null;
  otaCancelReconnectPending = false;
  otaProgress = 0;
  otaElapsedSec = 0;   // 12-23: 新一轮传输清零用时（右侧信息由 otaStartTransferTimer 开始计时）
  isBusy = true;                 // 阻塞配置读写/LED-USB, 避免并发抢占串口
  setOtaStatus('正在启动升级...');
  updateOtaUI();
  updateOtaControls();
  setControlsBusy(true);

  // 停止读循环与设备信息轮询, 避免 CONF 查询包混入固件流导致设备端 CRC 校验失败
  keepReading = false;
  if (rxResolve) { rxResolve(); rxResolve = null; }
  if (reader) { try { await reader.cancel(); } catch (e) { /* ignore */ } }

  let otaSucceeded = false;
  let otaCancelled = false;
  try {
    const oldVersion = deviceInfo.version || null;

    // 帧头: OTA_MAGIC + 固件长度 (LE, 不含 CRC)
    const header = new ArrayBuffer(8);
    const hdv = new DataView(header);
    hdv.setUint32(0, OTA_MAGIC, true);
    hdv.setUint32(4, fw.length, true);

    // payload = 固件体 + CRC32(LE)
    const crc = crc32(fw);
    const payload = new Uint8Array(fw.length + 4);
    payload.set(fw, 0);
    const cdv = new DataView(payload.buffer);
    cdv.setUint32(fw.length, crc, true);

    /* ★ 11-22: 起始包必须是「头 + 首段固件体」拼成的一次 write —— 对齐上位机
       ota_worker.py 的 11-17 修复, 不要退回"单独发 8 字节头"。
       原因: 设备端 USB CDC 对这种"裸 8 字节短包"会重复投递, 固件流凭空多出 8 字节
       （实测 recv 恒比 total 多 8）, 尾部 CRC 因此取错位置 → 必然 mismatch → 回退旧固件,
       表现为"升级未生效: 设备版本未变化"。拼进 512 字节包后, 设备在同一个包里就能
       正确剥离 8 字节头（dfu_device.c: q_write(buf + 8, nbytes - 8)）。
       ⚠️ 后续分块仍是整 512 字节(不是 504), 与上位机循环一致。 */
    const CHUNK = 512;
    const firstLen = Math.min(CHUNK - 8, payload.length);
    const firstPkt = new Uint8Array(8 + firstLen);
    firstPkt.set(new Uint8Array(header), 0);
    firstPkt.set(payload.subarray(0, firstLen), 8);

    otaStartTransferTimer();        // 12-21: 「正在传输固件... 已用 xx:xx 剩余约 xx:xx」
    if (otaAbort) throw new Error('CANCELLED');
    let w = port.writable.getWriter();
    otaWriter = w;
    try {
      await w.write(firstPkt);      // 头 + 首段合并写出(不可拆成两次!)
    } catch (we) {
      if (otaAbort) throw new Error('CANCELLED');
      throw we;
    } finally {
      try { w.releaseLock(); } catch (_) {}
      if (otaWriter === w) otaWriter = null;
    }

    let sent = firstLen;
    while (sent < payload.length) {
      if (otaAbort) throw new Error('CANCELLED');
      const end = Math.min(sent + CHUNK, payload.length);
      const chunk = payload.subarray(sent, end);
      w = port.writable.getWriter();
      otaWriter = w;
      try {
        await w.write(chunk);
      } catch (we) {
        if (otaAbort) throw new Error('CANCELLED');
        throw we;
      } finally {
        try { w.releaseLock(); } catch (_) {}
        if (otaWriter === w) otaWriter = null;
      }
      if (otaAbort) throw new Error('CANCELLED');
      sent = end;
      otaProgress = Math.floor(sent * 100 / payload.length);
      updateOtaUI();
    }

    otaStopTransferTimer();
    setOtaStatus('固件已发送(含CRC)，等待设备重启...');
    await otaSleep(5000);   // 等待 reboot + USB 重新枚举（可被取消立即打断）

    // 重新握手验证
    setOtaStatus('验证设备是否重新上线...');
    let newVersion = await otaReopenAndVerify();
    if (otaAbort) throw new Error('CANCELLED');
    /* 12-20: 设备写完 1MB + CRC + 重启 + 重新枚举可能比 5s 慢；若此刻设备还在 OTA 态/
     * 旧固件上, 重开串口会立刻成功并回旧版本号 —— 以前直接判"升级未生效"并恢复 5s 轮询,
     * 而设备此时仍在 OTA 态, 会把轮询的 CONF 查询包当 stray 丢弃(日志
     * "dropped stray CONF packet (len=8)")且永远等不齐固件。这里版本未变时多等两轮复验,
     * 给设备留足收尾/重启时间。 */
    for (let retry = 0; retry < 3 && !otaAbort; retry++) {
      if (newVersion && (!oldVersion || newVersion !== oldVersion)) break;
      if (newVersion === null) break;   // 35s 内都没上线: 真失败, 不再空等
      await otaSleep(2000);
      newVersion = await otaReopenAndVerify();
      if (otaAbort) throw new Error('CANCELLED');
    }
    if (newVersion === null) {
      throw new Error('升级可能失败：升级后设备未重新上线，请检查设备，如升级后出现异常可长按滚轮中键+电源开机后侧边黄灯闪烁进入安全模式进行升级');
    }
    if (oldVersion && oldVersion === newVersion) {
      throw new Error('升级未生效：设备版本未变化（固件校验可能失败），请重试');
    }
    otaSucceeded = true;
    otaProgress = 100;
    updateOtaUI();
    setOtaStatus('升级完成，设备版本 ' + newVersion);
    toast('固件升级完成', 'success');
  } catch (e) {
    if (otaAbort || e.message === 'CANCELLED') {
      otaCancelled = true;
      otaCancelReconnectPending = true;
      setOtaStatus('传输已取消（设备将回退旧固件，请稍候重新连接设备）');
      toast('已取消升级', 'info');
    } else {
      const detail = e && e.message ? e.message : '未知错误';
      // 12-06: 安全模式提示本身已带"升级可能失败"，别再套一层"升级失败："前缀。
      const full = detail.indexOf('升级可能失败：') === 0 ? detail : '升级失败：' + detail;
      setOtaStatus(full, true);
      toast(full, 'error');
    }
  } finally {
    otaStopTransferTimer();
    otaTransferring = false;
    otaAbort = false;
    if (!otaSucceeded) otaProgress = 0;
    updateOtaUI();
    updateOtaControls();
    if (otaCancelled) {
      /* 12-23: 取消后不再复用半路中断的串口流（abort 后的 writable 已不可写，
         继续 sendQuery 会再次卡住）。直接断开并复位界面，设备回退旧固件后重新「连接设备」即可。
         01-01: 保持 isBusy=true 直到端口关闭完成, 避免 5s 轮询在这期间抢锁导致 close 失败。 */
      otaWriter = null;
      await disconnectDevice();
      isBusy = false;
    } else {
      isBusy = false;
      setControlsBusy(false);
      // 恢复连接: 重新启动读循环与轮询, 刷新设备信息
      if (port && port.readable) {
        keepReading = true;
        readLoop();
      }
      updateLedChannel();
      const info = await sendQuery();
      if (info && info.name) {
        applyDeviceInfo(info, false);
        // OTA 后设备重启, 重新建立槽位基线, 避免旧基线误判"设备切槽"
        lastReportedDeviceSlot = (info.slot >= 1 && info.slot <= 4) ? info.slot : -1;
      }
    }
  }
}

function cancelOta() {
  if (!otaTransferring) return;
  otaAbort = true;
  otaStopTransferTimer();     // 12-21: 停掉计时刷新, 避免覆盖「正在取消...」
  setOtaStatus('正在取消...');
  /* 12-23: 立即 abort 挂起的串口 write —— 设备刷 Flash 时浏览器写缓冲可能阻塞很久，
     只靠 otaAbort 标志要等当前 write 返回，表现就是卡「正在取消...」很久。 */
  const w = otaWriter;
  otaWriter = null;
  if (w && typeof w.abort === 'function') {
    try {
      otaAbortPromise = Promise.resolve(w.abort(new Error('CANCELLED'))).catch(() => {});
    } catch (_) { otaAbortPromise = null; }
  }
}

// ============================================================
// UI 渲染
// ============================================================
// ============================================================
// 通用键块渲染（09-27）
//   17 个键块共用一套渲染逻辑，全部由 KEY_BLOCKS / KEY_GROUPS 的 path 驱动。
//   捕获状态用 capturingPath（字符串路径）而非下标，从而支持任意键块。
// ============================================================
function renderKeys() {
  const host = document.getElementById('keysGrid');
  if (!host) return;
  host.innerHTML = '';
  KEY_GROUPS.forEach(g => host.appendChild(buildGroup(g)));
}

function buildGroup(g) {
  const wrap = document.createElement('div');
  wrap.className = 'key-group';

  let html = `<div class="group-title">${g.title}</div>`;

  // 模式选择器：常规(按下/松开直通) 还是 手势(单击/双击/长按)
  if (g.modePaths && g.modePaths.length) {
    html += '<div class="mode-row">';
    g.modePaths.forEach((p, i) => {
      const v = parseInt(getBlock(p)) || 0;
      html += `<div class="mode-item">
        <span class="mode-label">${g.modeLabels[i]}</span>
        <select onchange="setModeValue('${p}', this.value)">
          <option value="0" ${v === 0 ? 'selected' : ''}>常规（按下 / 松开直通）</option>
          <option value="1" ${v === 1 ? 'selected' : ''}>手势（单击 / 双击 / 长按）</option>
        </select>
      </div>`;
    });
    html += '</div>';
  }

  html += '<div class="keys-grid inner">';
  // 10-05: gestureOnlyBlocks —— 列在其中的块仅在手势模式(modeKey 值为 1)时渲染。
  //   没有该字段的组不受影响（_modeOk 对 modeKey 为 null 的组恒真）。
  const _modeOk = !g.modeKey || (parseInt(getBlock(g.modeKey)) === 1);
  g.blocks.forEach(p => {
    if (!_modeOk && (g.gestureOnlyBlocks || []).includes(p)) return;
    html += buildBlockCard(p);
  });
  html += '</div>';

  wrap.innerHTML = html;
  return wrap;
}

function buildBlockCard(path) {
  const k = getBlock(path);
  if (!k) return '';
  const meta = getMeta(path);
  const colorHex = '#' + (k.rgb_color >>> 0).toString(16).padStart(6, '0');
  const previewBg = k.rgb_enabled ? colorHex : '#000';
  const isCap = (capturingPath === path);
  const show = (a) => (k.action === a ? '' : 'display:none');

  let html = `<div class="key-card${isCap ? ' capturing-card' : ''}">
    <div class="key-card-header"><div class="key-name">`;
  if (meta.rgb) html += `<span class="key-preview" style="background:${previewBg};"></span>`;
  html += `${meta.label}<span class="badge badge-${k.action}">${actionLabel(k.action)}</span>
    </div></div>`;

  // 动作类型（选项由该键允许的动作集决定）
  html += `<div class="form-group"><label>动作类型</label>
    <select onchange="setBlockAction('${path}', this.value)">` +
    actionOptionsHtml(meta.allow, k.action) + `</select></div>`;

  // 修饰键（仅键盘）
  html += `<div class="form-group" style="${show('keyboard')}">
    <label>修饰键 (可多选)</label><div class="modifiers">` +
    MODIFIERS.map(m => `<div class="mod-check ${(k.modifier & m.bit) ? 'active' : ''}"
        onclick="toggleBlockModifier('${path}', ${m.bit}, this)">
        <input type="checkbox" ${(k.modifier & m.bit) ? 'checked' : ''}><span>${m.label}</span>
      </div>`).join('') +
    `</div></div>`;

  // HID 键码 + 按键捕获（仅键盘）
  html += `<div class="form-group" style="${show('keyboard')}">
    <label>HID 键码</label><div class="form-row">
      <select onchange="setBlockKeycode('${path}', parseInt(this.value))">` +
    HID_KEYS.map(h => `<option value="${h.value}" ${k.keycode === h.value ? 'selected' : ''}>${h.text} (0x${h.value.toString(16).toUpperCase().padStart(2, '0')})</option>`).join('') +
    `</select></div>` +
    (meta.capture ? `<button class="capture-btn ${isCap ? 'capturing' : ''}" onclick="startCapture('${path}')">
        ${isCap ? '请按下目标按键... (点击取消)' : '按键捕获 (点击后按键盘)'}</button>` : '') +
    `</div>`;

  // 鼠标键
  html += `<div class="form-group" style="${show('mouse')}">
    <label>鼠标按键</label>
    <select onchange="setBlockKeycode('${path}', parseInt(this.value))">` +
    MOUSE_KEYS.map(m => `<option value="${m.value}" ${k.keycode === m.value ? 'selected' : ''}>${m.text}</option>`).join('') +
    `</select></div>`;

  // 多媒体键
  html += `<div class="form-group" style="${show('multimedia')}">
    <label>多媒体功能</label>
    <select onchange="setBlockKeycode('${path}', parseInt(this.value))">` +
    MEDIA_KEYS.map(m => `<option value="${m.value}" ${k.keycode === m.value ? 'selected' : ''}>${m.text} (0x${m.value.toString(16).toUpperCase()})</option>`).join('') +
    `</select></div>`;

  // 触摸板手势细分由 qmlifyBlockEditors 统一生成 .ed-sub 下拉（fillActSub）：这里不再保留旧静态 .form-group，
  // 否则弹窗里会叠出重复的「触摸板手势」下拉（对齐上位机仅保留一个细分下拉）。
  // 空中鼠标开关：无键码
  if (k.action === 'airmouse') {
    html += `<div class="hint" style="margin-top:6px;">空中鼠标开关：无需键码，具体触发行为由“空中鼠标触发方式”决定</div>`;
  }

  // RGB 底光（仅 C1-C3 有硬件；其余键块该字段固件存而不用）
  if (meta.rgb) {
    html += `<div class="rgb-section"><div class="rgb-row">
      <span style="font-size:12px;color:var(--text-dim);">RGB 底光</span>
      <div class="toggle ${k.rgb_enabled ? 'on' : ''}" onclick="toggleBlockRgb('${path}', this)"></div>
      <div class="color-picker-wrap">
        <input type="color" value="${colorHex}" onchange="setBlockRgbColor('${path}', this.value)" ${k.rgb_enabled ? '' : 'disabled'}>
      </div>
      <input type="range" min="0" max="100" value="${k.rgb_brightness}"
        oninput="setBlockRgbBrightness('${path}', this.value, this)" ${k.rgb_enabled ? '' : 'disabled'}>
      <span class="brightness-val">${k.rgb_brightness}%</span>
    </div><div class="hint">调整颜色/亮度时实时预览到设备，点击"写入配置"后保存</div></div>`;
  }

  html += `</div>`;
  return html;
}

// 按 allow 列表生成动作下拉项
function actionOptionsHtml(allow, cur) {
  const LABEL = {
    none: '无 (禁用)', keyboard: '键盘按键', mouse: '鼠标按键',
    multimedia: '多媒体键', airmouse: '空中鼠标开关', touchpad: '触摸板手势',
  };
  const list = (allow && allow.length) ? allow : ['none', 'keyboard', 'mouse', 'multimedia'];
  return list.map(a => `<option value="${a}" ${cur === a ? 'selected' : ''}>${LABEL[a] || a}</option>`).join('');
}

function actionLabel(a) {
  return { none: '禁用', keyboard: '键盘', mouse: '鼠标', multimedia: '多媒体', airmouse: '空中鼠标', touchpad: '触摸板' }[a] || a;
}

// ============================================================
// 路径式编辑操作（09-27）
//   全部以 KEY_BLOCKS 的 path 为键（如 'keys.0' / 'c_dbl.1' / 'c1_lng'），
//   从而 17 个键块共用同一套 setter，无需为每个键单独写函数。
// ============================================================
function setBlockAction(path, action) {
  const k = getBlock(path);
  if (!k) return;
  k.action = action;
  if (action === 'mouse') k.keycode = 1;                 // 默认鼠标左键
  else if (action === 'multimedia') k.keycode = 0xE9;    // 默认音量+
  else if (action === 'touchpad') { k.modifier = 0; config.tp_enabled = 1; if (!(k.keycode >= 1 && k.keycode <= 6)) k.keycode = 1; }  // 默认上滑; 12-21 选触摸板手势即启用
  else if (action === 'none' || action === 'airmouse') { k.modifier = 0; k.keycode = 0; }
  renderKeys();
}

function toggleBlockModifier(path, bit, el) {
  const k = getBlock(path);
  if (!k) return;
  if (k.modifier & bit) { k.modifier &= ~bit; el.classList.remove('active'); }
  else { k.modifier |= bit; el.classList.add('active'); }
}

function setBlockKeycode(path, val) {
  const k = getBlock(path);
  if (k) k.keycode = (parseInt(val) || 0) & 0xFF;
}

function toggleBlockRgb(path, el) {
  const k = getBlock(path);
  if (!k) return;
  k.rgb_enabled = !k.rgb_enabled;
  el.classList.toggle('on', k.rgb_enabled);
  renderKeys();                                          // 重新渲染以更新 disabled 状态
  if (k.rgb_enabled) previewRgbPath(path);
}

function setBlockRgbColor(path, hex) {
  const k = getBlock(path);
  if (!k) return;
  const r = parseInt(hex.slice(1, 3), 16);
  const g = parseInt(hex.slice(3, 5), 16);
  const b = parseInt(hex.slice(5, 7), 16);
  k.rgb_color = (r << 16) | (g << 8) | b;
  previewRgbPath(path);
}

function setBlockRgbBrightness(path, val, el) {
  const k = getBlock(path);
  if (!k) return;
  k.rgb_brightness = parseInt(val) || 0;
  if (el && el.nextElementSibling) el.nextElementSibling.textContent = k.rgb_brightness + '%';
  previewRgbPath(path);
}

// 仅有 RGB 硬件的键块（C1-C3）才走实时预览，其余键块该字段固件存而不用
const BLOCK_RGB_INDEX = { 'keys.0': 0, 'keys.1': 1, 'keys.2': 2 };
function previewRgbPath(path) {
  const i = BLOCK_RGB_INDEX[path];
  if (i !== undefined) previewRgb(i);
}

// 模式值（C / L / EC按下：0=常规直通 1=手势）
function setModeValue(path, val) {
  setBlock(path, parseInt(val) || 0);
  // 10-05: 模式切换会影响"仅手势模式显示"的块（KEY_BLOCKS.gestureOnlyBlocks，
  //   目前是 EC 的按压滚动两键），必须重渲染才能让它们出现/消失。
  //   与上方"重新渲染以更新 disabled 状态"的做法一致。
  renderKeys();
}

function updateAirMouse() {
  const em = document.getElementById('airMouseMode');
  const es = document.getElementById('airMouseSpeed');
  const ed = document.getElementById('airMouseDir');
  if (em) config.air_mouse_mode = parseInt(em.value) || 0;
  if (es) config.air_mouse_speed = parseInt(es.value) || 0;
  if (ed) config.air_mouse_dir = parseInt(ed.value) || 0;
}

// 摇一摇：开关 + 灵敏度（触发键走 shake_key 键块）
function updateShake() {
  const en = document.getElementById('shakeEnabled');
  const se = document.getElementById('shakeSens');
  if (en) config.shake_enabled = parseInt(en.value) || 0;
  if (se) config.shake_sens = parseInt(se.value) || 0;
}

// ============================================================
// 按键捕获（路径版：任意键块都可捕获）
// ============================================================
// 10-05: 新增「先按主键、再按修饰键」的组合键捕获。
// 起因: Ctrl+Space 是 Windows 输入法切换热键, keydown **根本不会到达网页**
//       (浏览器/系统层就被吃掉), 所以"按住 Ctrl 再按空格"这条路在网页端怎么都
//       抓不到 → 用户反馈"按 Ctrl+空格设置不了"。
//
// 捕获有三种结束方式, 互不干扰:
//   ① 修饰键 -> 主键: 按下主键时立即组合提交(零等待, 原来的主流用法)
//   ② 主键单独按: **按下时先"暂存"不提交**, 松开后再等 CAP_RELEASE_GRACE_MS;
//      期间若按下修饰键 -> 升级为「修饰键 + 主键」并立即收尾; 没人按修饰键就按
//      主键本身提交(空格->松开 = 空格)。这样"按了空格什么都不想要"不会被
//      1.2s 的升级窗口拖住, 也不会弹两次 toast。
//   ③ 只按一个修饰键: keyup 时提交"纯修饰键"(见 15-capture-edit.js)
//   ④ 只按 Win 键: keyup 可能根本到不了页面, 靠 keydown 后的计时器收尾(见下面 CAP_MOD_TIMEOUT_MS)
const CAP_RELEASE_GRACE_MS = 500;   // 主键松开后, 仍可按修饰键升级的宽限窗口
let stagedKey = null;          // 暂存中的主键: { path, hid, label, code }
let stageTimer = 0;

function _clearStageTimer() {
  if (stageTimer) { clearTimeout(stageTimer); stageTimer = 0; }
}

/* 12-09: 只按下修饰键(尤其 Win)时的收尾计时器。
   现象: 点快捷键框后单按一次 Win 键, 页面永远停在"捕获中", 设不上 Win。
   原因: 原实现只在 keyup 里提交「纯修饰键」(见 15-capture-edit.js), 但 Windows 是
        在 Win 键**松开**时弹出开始菜单 —— 焦点被抢走, keyup 往往到不了页面。
        实测在线键盘测试站能"抓到 Win", 靠的是只在 keydown 上做反馈; 我们这边必须收尾。
   做法: 修饰键 keydown 时起 500ms 计时, 到点若还没有主键就按「纯修饰键」提交。
        与上位机同一套语义(KeyConfigManager::m_modifierTimer 也是 500ms)。 */
const CAP_MOD_TIMEOUT_MS = 500;
let capModTimer = 0;
function _clearCapModTimer() {
  if (capModTimer) { clearTimeout(capModTimer); capModTimer = 0; }
}
function _armCapModTimer() {
  _clearCapModTimer();
  capModTimer = setTimeout(() => {
    capModTimer = 0;
    // 期间已结束捕获、或已暂存主键 -> 交给那两条路径收尾, 别抢
    if (!capturingPath || (stagedKey && stagedKey.path === capturingPath)) return;
    if (typeof commitModifierOnlyCapture === 'function') commitModifierOnlyCapture(0, null);
  }, CAP_MOD_TIMEOUT_MS);
}

function _commitStaged() {
  const s = stagedKey;
  stagedKey = null;
  _clearStageTimer();
  if (!s || capturingPath !== s.path) return;
  commitCapture(captureMods, s.hid, s.label);
}

function startCapture(path) {
  if (capturingPath === path) { cancelCapture(); return; }
  capturingPath = path;
  captureMods = 0;
  stagedKey = null;
  _clearStageTimer();
  _clearCapModTimer();
  renderKeys();
  log('开始捕获「' + getMeta(path).label + '」的按键（可先按主键，再按修饰键组成组合键）...', 'info');
}

function cancelCapture() {
  capturingPath = '';
  captureMods = 0;
  stagedKey = null;
  _clearStageTimer();
  _clearCapModTimer();
  renderKeys();
}

/* 提交「修饰键 + 主键」到正在捕获的键块, 并结束捕获(只弹一次 toast)。 */
function commitCapture(mod, hid, keyLabel) {
  const path = capturingPath;
  const k = getBlock(path);
  if (!k) { cancelCapture(); return; }
  const label = getMeta(path).label;
  k.action = 'keyboard';
  k.modifier = mod & 0xff;
  k.keycode = hid;
  const pretty = webFormatShortcut(k.modifier, k.keycode) || keyLabel;
  log('✓ 捕获「' + label + '」: mod=0x' + k.modifier.toString(16) + ' keycode=' + hid + ' → ' + pretty, 'success');
  toast('捕获成功: ' + pretty, 'success');
  refreshSummaries();
  paintShortcutBoxes();
  paintGestureCards();
  cancelCapture();
}

const CAP_MOD_MAP = {
  'ControlLeft': 0x01, 'ControlRight': 0x10,
  'ShiftLeft': 0x02, 'ShiftRight': 0x20,
  'AltLeft': 0x04, 'AltRight': 0x40,
  'MetaLeft': 0x08, 'MetaRight': 0x80,
};

/* 12-09: 从事件自带的修饰状态还原 modifier 位(位序同 QML: 01/10 Ctrl, 02/20 Shift,
   04/40 Alt, 08/80 Win)。
   起因: 含 Win 的组合键里, Win 的 keydown/keyup 经常根本到不了页面 —— Windows 把
   系统键吞在 shell 里(按住 Win 再按有系统响应的键时, 浏览器得不到该键事件)。
   于是 captureMods 会缺 0x08, 抓 Ctrl+Win+方向键只能得到 Ctrl+方向键。
   这里以 e.ctrlKey/metaKey 等为准: 左右位优先沿用 captureMods 里已记录的,
   没记录到的按"左"补(和上位机 WH_KEYBOARD_LL 钩子的判定一致)。
   注: 主键事件本身被系统吞掉时(如 Win+← 的 Aero Snap)任何前端手段都拿不到,
   那种组合只能走弹窗里的「手动设置」拼出来。 */
function modsFromEvent(e) {
  let m = 0;
  const add = (on, lhs, rhs) => { if (on) m |= (captureMods & (lhs | rhs)) || lhs; };
  add(e.ctrlKey, 0x01, 0x10);
  add(e.shiftKey, 0x02, 0x20);
  add(e.altKey, 0x04, 0x40);
  add(e.metaKey, 0x08, 0x80);
  return m & 0xff;
}

// 全局键盘监听用于捕获
document.addEventListener('keydown', (e) => {
  if (!capturingPath) return;
  e.preventDefault();
  e.stopPropagation();

  // 修饰键
  if (CAP_MOD_MAP[e.code]) {
    captureMods |= CAP_MOD_MAP[e.code];
    // 12-09: 同一事件里已带 metaKey/ctrlKey 等状态, 一并补齐(防止某个修饰键的
    //        keydown 被系统吞掉导致少位)
    captureMods |= modsFromEvent(e);
    // 暂存了主键 => 组装成组合键并立即收尾(支持"按住主键再按 Alt"和"松开主键再按 Alt"两种顺序)
    if (stagedKey && stagedKey.path === capturingPath) { _clearCapModTimer(); _commitStaged(); return; }
    // 只按下修饰键: 挂一个 500ms 收尾计时(单按 Win 时 keyup 可能永远不来)
    _armCapModTimer();
    return;
  }

  // 普通键
  _clearCapModTimer();     // 有主键了, 纯修饰键收尾作废
  const hid = jsKeyToHid(e);
  if (hid < 0) return;
  // 12-09: 修饰位改用「事件自带状态」为准 —— 既补回 Win 键丢失的位, 也顺手清掉
  //        keyup 没收到造成的残留位(老实现会把残留的 Ctrl 带到下一个单键上)
  const mod = modsFromEvent(e);
  captureMods = mod;
  if (mod) {                          // ① 先修饰键后主键: 立即组合提交
    commitCapture(mod, hid, e.key);
  } else {                            // ② 单独主键: 先暂存, 松开(或宽限期到)才提交
    stagedKey = { path: capturingPath, hid, label: e.key, code: e.code };
    renderKeys();
    paintShortcutBoxes();
    log('已暂存主键「' + e.key + '」：直接松开 = 只设这个键；松开前/后再按一个修饰键 = 组成组合键');
  }
}, true);

document.addEventListener('keyup', (e) => {
  if (!capturingPath) return;
  // 主键松开 -> 开一个宽限窗口: 期间按修饰键就升级为组合键, 否则按主键本身提交
  if (stagedKey && stagedKey.code === e.code) {
    _clearStageTimer();
    stageTimer = setTimeout(_commitStaged, CAP_RELEASE_GRACE_MS);
    return;
  }
  // 修饰键: 暂存主键期间不清位(否则主键会被当纯修饰键提交/丢掉)
  if (CAP_MOD_MAP[e.code]) {
    if (stagedKey && stagedKey.path === capturingPath) return;
    captureMods &= ~CAP_MOD_MAP[e.code];
  }
}, true);

function jsKeyToHid(e) {
  // 字母 A-Z
  if (e.code.startsWith('Key')) {
    return e.code.charCodeAt(3) - 'A'.charCodeAt(0) + 4;
  }
  // 数字 0-9
  if (e.code.startsWith('Digit')) {
    const n = parseInt(e.code.slice(5));
    return n === 0 ? 39 : n + 29;
  }
  // F1-F12
  if (e.code.startsWith('F') && /^F\d+$/.test(e.code)) {
    const n = parseInt(e.code.slice(1));
    if (n >= 1 && n <= 12) return n + 57;
  }
  // 其他常用键
  const map = {
    'Enter': 40, 'NumpadEnter': 40, 'Escape': 41,
    'Backspace': 42, 'Tab': 43, 'Space': 44,
    'Minus': 45, 'Equal': 46, 'BracketLeft': 47,
    'BracketRight': 48, 'Backslash': 49, 'Semicolon': 51,
    'Quote': 52, 'Backquote': 53, 'Comma': 54,
    'Period': 55, 'Slash': 56, 'CapsLock': 57,
    'PrintScreen': 70, 'ScrollLock': 71, 'Pause': 72,
    'Insert': 73, 'Home': 74, 'PageUp': 75,
    'Delete': 76, 'End': 77, 'PageDown': 78,
    'ArrowRight': 79, 'ArrowLeft': 80, 'ArrowDown': 81, 'ArrowUp': 82,
    'Numpad0': 98, 'Numpad1': 89, 'Numpad2': 90, 'Numpad3': 91,
    'Numpad4': 92, 'Numpad5': 93, 'Numpad6': 94, 'Numpad7': 95,
    'Numpad8': 96, 'Numpad9': 97,
  };
  return map[e.code] ?? -1;
}

// ============================================================
// 初始化
// ============================================================
window.addEventListener('load', () => {
  // 初始化主题按钮 (head 内联脚本已提前设置 data-theme 防闪烁)
  applyTheme(localStorage.getItem(THEME_KEY) || 'auto');
  renderKeys();
  updateSlotUI();
  updateSleepUI();
  updateBtHidUI();   /* 12-20: 初始化蓝牙/HID 下拉的显示值(未读取前与默认配置一致, 二级菜单高亮不错位) */
  updateOtaUI();
  updateOtaControls();
  log('VibeKey-F3 已就绪 (C/L/EC 三手势 · 摇一摇 · 空中鼠标 · 槽位 · 休眠 · LED · OTA)', 'success');
  log('[自愈] 串口断线自动重连已启用 (build 1125-2)', 'info');
  if (!('serial' in navigator)) {
    log('警告: 当前浏览器不支持 Web Serial API', 'error');
    toast('请使用 Chrome 或 Edge 浏览器', 'error');
  }
  // 09-01: 自动识别并连接已授权的 USB 设备; 热插拔时也自动连接
  if ('serial' in navigator) {
    autoConnectUsb();
    navigator.serial.addEventListener('connect', () => {
      if (!port && !otaTransferring) autoConnectUsb();
    });
  }
  // 08-31: 周期轮询设备信息(电量/槽位同步)
  setInterval(pollDeviceInfo, 5000);

  /* ★★ 11-25 周期性"确保连接"（对齐客户端行为）。
   * 客户端（Qt/pyserial）是**短连接 + 不断重试打开端口**：每次配置操作
   * 开→写→读→关，失败就再试。网页端原来只在页面加载和 USB 插拔事件时尝试，
   * 一旦读取循环报错把 port 置空，而设备在系统层面并没有断开（不会触发
   * connect 事件），页面就永久停在"设备未连接"——自愈计数也永远到不了 3。
   * 这里每 3 秒兜底重连一次，等价于客户端的重试 */
  setInterval(() => {
    if (!port && !isBusy && !otaTransferring && !capturingPath && !serialRecovering)
      autoConnectUsb();
  }, 3000);
});

