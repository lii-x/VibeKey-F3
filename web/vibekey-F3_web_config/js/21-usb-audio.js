/* ============================================================================
 * 21-usb-audio.js —— 网页端「USB 麦克风模式」状态探测（12-21 起固件已提供独立 USB 槽）
 *
 * 12-21: USB 为固件独立第 4 配置槽（slot 索引 3，独立 Flash 页 0x1232D000）：
 *   · 槽位下拉选「USB」= 选中第 4 槽，走 setSlot(3)，按 CONF READ/WRITE/RESET slot=3
 *     读写该槽配置（与蓝牙1~3 完全一致的流程），不会写其他蓝牙槽
 *   · 设备真实模式由固件开机按 USB(VBUS) 是否插入决定；USB 麦克风模式下固件 INFO
 *     上报槽位 4，上位机按上报槽位自动切到「USB」槽，蓝牙模式下上报 1~3 切到蓝牙槽
 *   · USB 模式本身仍由固件设备级 0x08 保存（本模块保留只读探测 + USB 音频状态渲染）
 *
 * 协议：CONF_CMD_DEV_SETTINGS = 0x08（设备级设置，不随蓝牙槽位）
 *   请求帧 = 现有 CONF 头(8B) + 可选 1B 模式(0=关 1=开)
 *   响应 8B：[0]=版本(1) [1]=caps [2]=当前模式 [3]=结果(0 成功 1 非法 2 保存失败)
 *   caps: bit0 支持开关, bit1 USB 已枚举配置, bit2 主机已开流(alt1),
 *         bit3 蓝牙通话音占用, bit4 上次按键未送达, bit5 C1 按下, bit6 采集中, bit7 测试音
 *
 * 旧固件不认 0x08 → 请求超时 → 「USB 麦克风」选项置灰并提示先升级固件（30 秒后才重试探测，避免刷日志）。
 * ========================================================================== */
const CMD_DEV_SETTINGS = 0x08;

const USB_AUDIO_CAP_SUPPORTED   = 0x01;
const USB_AUDIO_CAP_USB_READY   = 0x02;
const USB_AUDIO_CAP_STREAM_ON   = 0x04;
const USB_AUDIO_CAP_SCO_ACTIVE  = 0x08;
const USB_AUDIO_CAP_KEY_NOT_RDY = 0x10;
const USB_AUDIO_CAP_TONE_ON     = 0x80;

/* ⚠️ 这里用 var 不用 let：00-original.js 在脚本加载期就会调 updateBtHidUI()
   → usbAudioIsMicMode()/usbAudioUiSupported()；let 在这之前访问会掉进 TDZ 抛 ReferenceError */
var usbAudioState = {
  connected: false,
  supported: false,
  version: 0,
  caps: 0,
  mode: 0,
};
var usbAudioReqBusy = false;
var usbAudioProbeAfter = 0;

/* 是否正处「USB 麦克风」模式（下拉显示 4） */
function usbAudioIsMicMode() {
  return !!(usbAudioState && usbAudioState.connected && usbAudioState.supported && usbAudioState.mode === 1);
}
/* 固件是否支持 0x08（已探测成功；旧固件为 false） */
function usbAudioUiSupported() {
  return !!(usbAudioState && usbAudioState.connected && usbAudioState.supported);
}

function usbAudioBuildFrame(modeOrNull) {
  const payload = (modeOrNull === null || modeOrNull === undefined)
    ? new Uint8Array(0)
    : new Uint8Array([modeOrNull & 0xFF]);
  const hdr = buildHeader(CMD_DEV_SETTINGS, payload.length, 0);
  const frame = new Uint8Array(hdr.length + payload.length);
  frame.set(hdr, 0);
  frame.set(payload, hdr.length);
  return frame;
}

async function usbAudioRequest(modeOrNull, timeoutMs = 1500) {
  const frame = usbAudioBuildFrame(modeOrNull);
  const resp = await sendAndReceive(frame, 8, timeoutMs);
  if (!resp || resp.length < 4)
    return null;
  /* 回包不是 0x08 的 8B 结构（例如旧固件把未知命令当噪声/回 1B 错误）时判为不支持 */
  if (resp[0] < 1 || resp[0] > 1)
    return null;
  return {
    version: resp[0],
    caps: resp[1],
    mode: resp[2] === 1 ? 1 : 0,
    result: resp[3],
  };
}

/* 12-20: 面板已删 —— 状态变化联动「槽位」下拉（USB/蓝牙N）与「模式」下拉显示值 */
function usbAudioRender() {
  if (typeof updateBtHidUI === 'function') updateBtHidUI();
  if (typeof updateSlotUI === 'function') updateSlotUI();
}

function usbAudioApplyResponse(r) {
  usbAudioState.connected = true;
  usbAudioState.version = r.version;
  usbAudioState.caps = r.caps;
  usbAudioState.mode = r.mode;
  usbAudioState.supported = (r.version >= 1) && ((r.caps & USB_AUDIO_CAP_SUPPORTED) !== 0);
  /* 12-21: 不再仅凭 USB 模式改视图 —— 槽位以固件 INFO 上报(slot 1~3 / 4)为准，
     由 applyDeviceInfo/onPortOpened 同步切到对应真实槽位；这里只刷新显示。 */
  usbSlotLastMode = usbAudioState.mode;
  usbAudioRender();
}

function usbAudioOnDisconnected() {
  usbAudioState = { connected: false, supported: false, version: 0, caps: 0, mode: 0 };
  usbAudioProbeAfter = 0;
  usbSlotLastMode = 0;
  usbAudioRender();
}

/* 由 pollDeviceInfo 每 5 秒调用；不打断其它配置操作/串口日志/OTA */
async function usbAudioPoll() {
  if (!port || !port.writable) return;
  if (usbAudioReqBusy) return;
  if (typeof isBusy !== 'undefined' && isBusy) return;
  if (typeof capturingPath !== 'undefined' && capturingPath) return;
  if (typeof otaTransferring !== 'undefined' && otaTransferring) return;
  if (typeof srLogOn !== 'undefined' && srLogOn) return;
  if (Date.now() < usbAudioProbeAfter) return;

  usbAudioReqBusy = true;
  try {
    const r = await usbAudioRequest(null, 1200);
    if (!r) {
      /* 旧固件不支持 0x08：置灰，30 秒内不再探测 */
      usbAudioState.connected = true;
      usbAudioState.supported = false;
      usbAudioProbeAfter = Date.now() + 30000;
      usbAudioRender();
      return;
    }
    usbAudioApplyResponse(r);
  } catch (e) {
    /* 连接抖动等：保持上次状态，不弹错 */
  } finally {
    usbAudioReqBusy = false;
  }
}

/* 写 0x08（want: 0=关 1=开）。选「USB 麦克风」/ 切回蓝牙项 都走这里 */
async function usbAudioWriteMode(want) {
  usbAudioReqBusy = true;
  if (typeof isBusy !== 'undefined') isBusy = true;
  try {
    const r = await usbAudioRequest(want, 2000);
    if (!r) {
      toast('设备未响应，请重新连接后再试', 'error');
      return false;
    }
    if (r.result !== 0) {
      toast(r.result === 1 ? '参数非法，设置未改变' : '保存失败，设置未改变', 'error');
      usbAudioApplyResponse(r);
      return false;
    }
    usbAudioApplyResponse(r);
    toast(r.mode ? '已切换为 USB 麦克风模式' : '已切换为蓝牙模式', 'success');
    log('槽位/模式 -> ' + (r.mode ? 'USB 麦克风（USB 音频模式开启）' : '蓝牙（USB 麦克风已关闭，设备重启回蓝牙模式）') +
        '（caps=0x' + r.caps.toString(16) + '）', 'info');
    return true;
  } catch (e) {
    toast('设置失败：' + e.message, 'error');
    log('USB 麦克风模式设置失败: ' + e.message, 'error');
    return false;
  } finally {
    usbAudioReqBusy = false;
    if (typeof isBusy !== 'undefined') isBusy = false;
    usbAudioRender();
  }
}

/* 「槽位」下拉选了「USB」(value=3)：写 0x08=1（设备级，立即生效） */
async function usbAudioSelectMic() {
  if (!port || !port.writable || usbAudioReqBusy) { updateSlotUI(); return; }
  if (typeof isBusy !== 'undefined' && isBusy) { toast('正在处理中...', 'info'); updateSlotUI(); return; }
  if (typeof vkUsbSlotSupported === 'function' && !vkUsbSlotSupported()) {
    toast('USB 槽位需要设备固件版本 2.0.0 及以上，请先升级固件', 'warn');
    updateSlotUI();
    return;
  }

  /* 刚连上还没轮到 1.6s 那次 poll 时按下拉：先现场补探一次，避免把"还没探测"误报成"旧固件" */
  if (!usbAudioUiSupported() && !usbAudioProbeAfter && !(usbAudioState.connected && !usbAudioState.supported)) {
    usbAudioReqBusy = true;
    try {
      const r = await usbAudioRequest(null, 1200);
      if (r) {
        usbAudioApplyResponse(r);
      } else {
        usbAudioState.connected = true;
        usbAudioState.supported = false;
        usbAudioProbeAfter = Date.now() + 30000;
        usbAudioRender();
      }
    } catch (e) { /* ignore */ }
    finally { usbAudioReqBusy = false; }
  }

  if (!usbAudioUiSupported()) {
    toast('当前固件不支持 USB 麦克风模式，请先升级固件', 'warn');
    updateSlotUI();
    return;
  }
  if (usbAudioState.mode === 1) { updateSlotUI(); return; }
  await usbAudioWriteMode(1);
}

/* 「槽位」下拉从「USB」切回任一蓝牙槽：写 0x08=0（设备重启回蓝牙模式） */
async function usbAudioLeaveMic() {
  if (!port || !port.writable || usbAudioReqBusy) { updateSlotUI(); return; }
  if (!usbAudioUiSupported() || usbAudioState.mode !== 1) { updateSlotUI(); return; }
  await usbAudioWriteMode(0);
}