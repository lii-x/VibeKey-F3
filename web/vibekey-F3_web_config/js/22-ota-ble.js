/* ===== 蓝牙 OTA (BLE OTA over GATT 0xFF10, 12-23) =====
   对齐上位机 OtaManager 的 ble 通道 / native_ble.cpp 的 otaBleUpgrade 以及 tools/ble_ota_test.py，
   协议见 Firmware/src/ble_ota_service.h:
     服务 0xFF10:
       0xFF11 控制 (WRITE_REQ + notify): [0x01 START][u32 body_size][u32 body_crc32] / [0x02 ABORT] / [0x03 GET_STATE]
       0xFF12 数据 (WRITE_COMMAND):      [u32 offset][payload] (offset = 固件流 body+末尾4B CRC 内偏移)
     设备 notify:
       0x81 ACK    [status][u32 off][u32 window_end][u16 chunk_max]
       0x82 CREDIT [u32 acked][u32 window_end][u8 state]
       0x83 RESYNC [u32 expected]
       0x84 DONE   [status]
       0x8F ERROR  [code]
   信用窗口: 只允许发 offset < window_end(acked + 64KB)；设备每落盘一块回 CREDIT。
   流程: START -> 按信用窗口推流 -> DONE -> 设备复位 -> 重连通过 0xFF00 读 INFO 校验版本。

   与上位机的差异（Web Bluetooth 限制，均有对应处理）:
     1. Web Bluetooth 规范限制单次 writeValueWithoutResponse 的值最长 512 字节（ATT 属性上限）；
        固件在 MTU=527 时给的 chunk_max=520，帧 = 4B offset + payload 会超限，因此 payload 再截到 508。
     2. 不扫描设备（网页端已经通过「连接设备 → 蓝牙」建立好 0xFF00 连接），直接复用同一 GATT 链路访问 0xFF10；
        所以 14-ble.js 的 requestDevice optionalServices 里必须带 0xFF10。
     3. 0xFF10 服务要求加密链路（固件 PERM(SVC_AUTH, UNAUTH)）：未配对/未加密时写 START 会被拒，
        报错里给出「先在系统蓝牙里配对 VibeKey-F3」的提示（同 tools/ble_ota_test.py 的 hint）。
     4. 固件校验通过后自行 NVIC_SystemReset，旧 GATT 链路断开；此时由 window._vkOtaBleLinkLost 通知
        14-ble.js 的断线处理让路，等设备重新上线后用同一个 BluetoothDevice.gatt.connect() 重连。 */

const OTA_BLE_SVC_UUID  = 0xff10;
const OTA_BLE_CTRL_UUID = 0xff11;
const OTA_BLE_DATA_UUID = 0xff12;
const OTA_BLE_CMD_START = 0x01, OTA_BLE_CMD_ABORT = 0x02, OTA_BLE_CMD_GET_STATE = 0x03;
const OTA_BLE_EVT_ACK = 0x81, OTA_BLE_EVT_CREDIT = 0x82, OTA_BLE_EVT_RESYNC = 0x83,
      OTA_BLE_EVT_DONE = 0x84, OTA_BLE_EVT_ERROR = 0x8F;
const OTA_BLE_CHUNK_MAX = 508;     /* 512B 属性上限 - 4B offset（见文件头说明 ①） */

/* ---------- 通道选择 (对齐 QML Main.qml 的 otaLinkMode: 0=自动 1=USB 串口 2=蓝牙 BLE) ---------- */
let otaLinkMode = 0;
let bleOtaActive = false;          /* 蓝牙 OTA 进行中：14-ble.js 的断线处理据此让路 */
window._vkOtaBleLinkLost = function () { return bleOtaActive; };
let otaBleDev = null;              /* 本次 OTA 使用的 BluetoothDevice（= bleDev） */
let otaBleCtrl = null, otaBleData = null;
let otaBleEvents = [];
let otaBleEvtWake = null;          /* 有新通知/超时唤醒等待者 */

function otaWebBleSupported() {
  return ('bluetooth' in navigator) && window.isSecureContext;
}
function otaUsbConnected() { return !!(port && !port.__ble); }
function otaBleConnected() { return !!(port && port.__ble); }
/* 自动: USB 已连接走 USB（优）；否则只连蓝牙时走蓝牙（与 QML otaChannelEffective 一致） */
function otaChannelEffective() {
  if (otaLinkMode === 1) return 'usb';
  if (otaLinkMode === 2) return 'ble';
  return otaUsbConnected() ? 'usb' : 'ble';
}
function otaChannelLabel() { return otaChannelEffective() === 'usb' ? 'USB 串口' : '蓝牙 BLE'; }
function otaChannelTransportReady() {
  return otaChannelEffective() === 'usb' ? otaUsbConnected() : otaBleConnected();
}
/* 蓝牙 BLE OTA 需设备固件 >= 2.0.0（与上位机一致，旧固件只能 USB 串口升级） */
function otaBleVersionSupported() {
  return (typeof vkFwVersionAtLeast === 'function' && typeof vkCurFwVersion === 'function')
    ? vkFwVersionAtLeast(vkCurFwVersion(), 2, 0, 0) : false;
}
function otaChannelUnsupported() {
  return otaChannelEffective() === 'ble' && !otaBleVersionSupported();
}
function otaChannelReady() {
  return otaChannelTransportReady() && !otaChannelUnsupported()
    && (otaChannelEffective() !== 'ble' || otaWebBleSupported());
}

function setOtaLinkMode(m) {
  if (otaTransferring) return;     /* 传输中不允许切通道（同 QML: 按钮 enabled: !otaManager.transferring） */
  if (m === 2 && typeof vkCurFwVersion === 'function' && vkCurFwVersion() !== ''
      && !otaBleVersionSupported()) {
    toast('蓝牙 BLE 升级需要设备固件版本 2.0.0 及以上，请改用 USB 串口升级', 'warn');
  }
  otaLinkMode = m;
  if (typeof updateOtaControls === 'function') updateOtaControls();
  else if (typeof paintOtaDev === 'function') paintOtaDev();
}

/* 重画通道条（由 paintOtaDev 顺带调用，连接/断开/OTA 结束都会走到） */
function paintOtaChannel() {
  const map = [['otaChAuto', 0], ['otaChUsb', 1], ['otaChBle', 2]];
  map.forEach(function (it) {
    const el = document.getElementById(it[0]);
    if (!el) return;
    el.classList.toggle('active', otaLinkMode === it[1]);
    el.classList.toggle('off', otaTransferring);
  });
  const cur = document.getElementById('otaChCur');
  const warn = document.getElementById('otaChWarn');
  const ch = otaChannelEffective();
  const transportReady = ch === 'usb' ? otaUsbConnected() : otaBleConnected();
  const browserOk = ch !== 'ble' || otaWebBleSupported();
  const verOk = ch !== 'ble' || otaBleVersionSupported();
  const ready = transportReady && browserOk && verOk;
  const bleBtn = document.getElementById('otaChBle');
  if (bleBtn) {
    const bleVerOk = vkCurFwVersion() === '' || otaBleVersionSupported();
    bleBtn.classList.toggle('off', !otaWebBleSupported() || !bleVerOk);
  }
  if (cur) {
    let suffix = '';
    if (!transportReady) suffix = '（未连接）';
    else if (!browserOk) suffix = '（浏览器不支持）';
    else if (!verOk) suffix = '（需固件 ≥ 2.0.0）';
    cur.textContent = '当前：' + otaChannelLabel() + suffix;
    cur.classList.toggle('warn', !ready);
  }
  if (warn) {
    if (ready) {
      warn.style.display = 'none';
    } else {
      warn.style.display = '';
      warn.textContent = !browserOk
        ? '当前浏览器不支持 Web Bluetooth，无法通过蓝牙升级（请用 Chrome / Edge，HTTPS 或 localhost 打开）'
        : (transportReady && !verOk)
          ? '当前通道不可用：蓝牙 BLE 升级需要设备固件版本 2.0.0 及以上，请改用 USB 串口升级。'
          : '当前通道不可用：USB 需插线并被浏览器识别为串口设备；蓝牙需先通过「连接设备 → 蓝牙」连接 VibeKey-F3（固件 2.0.0 及以上）。';
    }
  }
}

/* ---------- 协议工具 ---------- */
function otaBleErrName(code) {
  const m = {
    0x00: 'OK', 0x01: '设备忙(可能正在 USB 升级或会话未结束)', 0x02: '固件大小非法',
    0x03: '设备电量过低(需 >=20%)', 0x04: '链路未加密', 0x05: '设备 flash 擦写失败',
    0x06: 'CRC 校验失败', 0x07: '固件型号不匹配', 0x08: '设备空闲超时，会话已回收',
    0x09: '蓝牙 ATT MTU 过小', 0x0A: '数据流协议错误',
  };
  return m[code] || ('错误码 0x' + (Number(code) || 0).toString(16).padStart(2, '0'));
}
function otaBleWriteErrHint(e) {
  const t = String((e && e.message) || e || '').toLowerCase();
  if (t.indexOf('not permitted') >= 0 || t.indexOf('not authorized') >= 0 ||
      t.indexOf('auth') >= 0 || t.indexOf('encrypt') >= 0 || t.indexOf('gatt operation') >= 0 ||
      t.indexOf('access denied') >= 0) {
    return '（蓝牙 OTA 服务要求已配对加密的链路：请先在系统蓝牙设置中配对/连接 VibeKey-F3 后重试）';
  }
  return '';
}
function otaBleParseEvent(b) {
  if (!b || !b.length) return null;
  const tag = b[0];
  const dv = new DataView(b.buffer, b.byteOffset, b.byteLength);
  if (tag === OTA_BLE_EVT_ACK && b.length >= 12)
    return { type: 'ACK', status: b[1], windowEnd: dv.getUint32(6, true), chunkMax: dv.getUint16(10, true) };
  if (tag === OTA_BLE_EVT_CREDIT && b.length >= 10)
    return { type: 'CREDIT', acked: dv.getUint32(1, true), windowEnd: dv.getUint32(5, true), state: b[9] };
  if (tag === OTA_BLE_EVT_RESYNC && b.length >= 5)
    return { type: 'RESYNC', expected: dv.getUint32(1, true) };
  if (tag === OTA_BLE_EVT_DONE && b.length >= 2)
    return { type: 'DONE', status: b[1] };
  if (tag === OTA_BLE_EVT_ERROR && b.length >= 2)
    return { type: 'ERROR', code: b[1] };
  return null;
}
function otaBleOnNotify(ev) {
  try {
    const v = ev.target.value;
    const b = new Uint8Array(v.buffer, v.byteOffset, v.byteLength);
    const e = otaBleParseEvent(b);
    if (e) otaBleEvents.push(e);
    if (otaBleEvtWake) { const w = otaBleEvtWake; otaBleEvtWake = null; w(); }
  } catch (_) { /* ignore */ }
}
function otaBleWaitEvent(timeoutMs) {
  if (otaBleEvents.length) return Promise.resolve(otaBleEvents.shift());
  return new Promise(function (resolve) {
    let done = false;
    const finish = function (v) {
      if (done) return;
      done = true;
      clearTimeout(timer);
      if (otaBleEvtWake === wake) otaBleEvtWake = null;
      resolve(v);
    };
    const wake = function () { finish(otaBleEvents.shift() || null); };
    const timer = setTimeout(function () { finish(null); }, Math.max(0, timeoutMs));
    otaBleEvtWake = wake;
  });
}
async function otaBleWriteCtrl(bytes) {
  if (!otaBleCtrl) throw new Error('蓝牙 OTA 控制特征未就绪');
  if (otaBleCtrl.writeValueWithResponse) return otaBleCtrl.writeValueWithResponse(bytes);
  return otaBleCtrl.writeValue(bytes);
}
async function otaBleWriteData(bytes) {
  if (!otaBleData) throw new Error('蓝牙 OTA 数据特征未就绪');
  if (otaBleData.writeValueWithoutResponse) return otaBleData.writeValueWithoutResponse(bytes);
  return otaBleData.writeValue(bytes);
}

/* ---------- 重连 / 恢复配置通道 ---------- */
async function otaBleConnectWithTimeout(dev, ms) {
  return Promise.race([
    dev.gatt.connect(),
    new Promise(function (_, rej) { setTimeout(function () { rej(new Error('蓝牙重连超时')); }, ms); }),
  ]);
}
/* 在已连接的 server 上经 0xFF00/0xFF03 发一次 INFO(0x05) 等一行回包（读新版本号） */
async function otaBleQueryInfoLine(server, timeoutMs) {
  const svc = await server.getPrimaryService(BLE_SVC_UUID);
  const tx = await svc.getCharacteristic(bleUuid16(BLE_TX_UUID));
  const rx = await svc.getCharacteristic(bleUuid16(BLE_RX_UUID));
  await rx.startNotifications();
  const dec = new TextDecoder();
  let buf = '';
  const onVal = function (ev) {
    const v = ev.target.value;
    buf += dec.decode(new Uint8Array(v.buffer, v.byteOffset, v.byteLength));
  };
  rx.addEventListener('characteristicvaluechanged', onVal);
  try {
    const q = buildHeader(CMD_QUERY, 0, 0);
    if (tx.writeValueWithResponse) await tx.writeValueWithResponse(q); else await tx.writeValue(q);
    const deadline = Date.now() + (timeoutMs || 2500);
    while (Date.now() < deadline && buf.indexOf('\n') < 0 && !otaAbort) await sleep(50);
  } finally {
    try { rx.removeEventListener('characteristicvaluechanged', onVal); } catch (_) {}
  }
  const nl = buf.indexOf('\n');
  return (nl >= 0 ? buf.slice(0, nl) : buf).trim();
}

/* 设备复位后：重连 -> 读 INFO 确认新版本 -> 把 0xFF00 配置通道挂回来并恢复页面连接态。
   最多等 60s（与上位机 otaBleUpgrade 的验证窗口一致）。返回 parseDeviceInfo 结果或 null。 */
async function otaBleReconnectAndResume() {
  const deadline = Date.now() + 60000;
  while (Date.now() < deadline && !otaAbort) {
    await otaSleep(600);
    if (otaAbort) break;
    const dev = otaBleDev || bleDev;
    if (!dev || !dev.gatt) break;
    try {
      if (!dev.gatt.connected) await otaBleConnectWithTimeout(dev, 8000);
      const server = dev.gatt;
      const line = await otaBleQueryInfoLine(server, 2500);
      const info = line ? parseDeviceInfo(line) : null;
      if (!info || !info.name) throw new Error('INFO 无回包');
      if (otaAbort) break;
      /* 确认设备已回到固件：把配置通道 0xFF00 挂回来（等价 connectDeviceBle 的连接后半段） */
      bleDev = dev;
      await bleAttachConfigService(server);
      document.getElementById('statusDot').classList.add('connected');
      document.getElementById('statusText').textContent = '已连接';
      document.getElementById('connectBtn').style.display = 'none';
      document.getElementById('connMenuBtn').style.display = 'none';
      document.getElementById('disconnectBtn').style.display = 'inline-flex';
      if (typeof setKeyCardsVisible === 'function') setKeyCardsVisible(true);
      setControlsBusy(false);
      keepReading = true;
      readLoop();
      applyDeviceInfo(info, false);
      const st = (info.slot >= 1 && info.slot <= 4) ? info.slot : -1;
      if (st >= 1) {
        currentSlot = st - 1;
        usbSlotView = (st === 4);
        updateSlotUI();
        lastReportedDeviceSlot = st;
      }
      updateOtaControls();
      setTimeout(readConfig, 300);
      setTimeout(function () { if (typeof usbAudioPoll === 'function') usbAudioPoll(); }, 1600);
      return info;
    } catch (e) {
      try { if (dev.gatt.connected) dev.gatt.disconnect(); } catch (_) {}
    }
  }
  return null;
}

/* 蓝牙 OTA 失败/取消时把蓝牙连接态清干净（等同普通断线的 UI 复位，但不弹「已断开」toast） */
function otaBleDropConnection() {
  try { if (bleDev && bleDev.gatt && bleDev.gatt.connected) bleDev.gatt.disconnect(); } catch (_) {}
  if (!(port && port.__ble)) return;
  keepReading = false;
  rxBuffer = new Uint8Array(0);
  if (rxResolve) { rxResolve(); rxResolve = null; }
  port = null;
  deviceInfo = { name: '', version: '', battery: -1, slot: -1 };
  lastReportedDeviceSlot = -1;
  const _devInfo = document.getElementById('deviceInfo');
  if (_devInfo) { _devInfo.style.display = 'none'; _devInfo.textContent = ''; }
  document.getElementById('statusDot').classList.remove('connected');
  document.getElementById('statusText').textContent = '未连接';
  document.getElementById('connectBtn').style.display = 'inline-flex';
  document.getElementById('connMenuBtn').style.display = 'inline-flex';
  document.getElementById('disconnectBtn').style.display = 'none';
  setControlsBusy(true);
  if (typeof setKeyCardsVisible === 'function') setKeyCardsVisible(false);
  if (typeof closeEditor === 'function') closeEditor();
  if (typeof usbAudioOnDisconnected === 'function') usbAudioOnDisconnected();
  updateLedChannel();
}

/* ---------- 蓝牙 OTA 主流程（startOta 在通道=蓝牙 BLE 时调用；固件预检已在 startOta 完成） ---------- */
async function startOtaBle(fw) {
  const oldVersion = (deviceInfo && deviceInfo.version) || (typeof otaFwVersion === 'string' ? otaFwVersion : '') || '';

  otaTransferring = true;
  otaAbort = false;
  otaProgress = 0;
  otaElapsedSec = 0;   // 12-23: 新一轮传输清零用时（同 USB 通道）
  isBusy = true;
  bleOtaActive = true;
  otaBleEvents = [];
  otaBleEvtWake = null;
  otaBleCtrl = null;
  otaBleData = null;
  otaBleDev = bleDev;

  setOtaStatus('正在启动蓝牙升级...');
  updateOtaUI();
  updateOtaControls();
  setControlsBusy(true);

  /* 暂停 0xFF00 配置读循环（同 USB 通道停轮询），避免与 OTA 抢链路/带宽 */
  keepReading = false;
  if (rxResolve) { rxResolve(); rxResolve = null; }
  if (reader) { try { await reader.cancel(); } catch (e) { /* ignore */ } }

  let succeeded = false, cancelled = false;
  try {
    const dev = otaBleDev;
    if (!dev || !otaBleConnected() || !dev.gatt) {
      throw new Error('蓝牙未连接：请先通过「连接设备 → 蓝牙」连接 VibeKey-F3，再开始蓝牙升级');
    }
    if (!dev.gatt.connected) await otaBleConnectWithTimeout(dev, 8000);
    const server = dev.gatt;

    /* 定位 0xFF10 服务（刚连上时 GATT 服务发现偶发为空，重试几次） */
    let svc = null, lastSvcErr = null;
    for (let attempt = 0; attempt < 8 && !svc; attempt++) {
      try { svc = await server.getPrimaryService(OTA_BLE_SVC_UUID); }
      catch (e) {
        lastSvcErr = e;
        if (e && (e.name === 'SecurityError' || e.name === 'NotAllowedError')) break;
        await otaSleep(250);
      }
    }
    if (!svc) {
      if (lastSvcErr && (lastSvcErr.name === 'SecurityError' || lastSvcErr.name === 'NotAllowedError'))
        throw new Error('当前蓝牙连接未授权 OTA 服务(0xFF10)：请点「断开」后重新通过「连接设备 → 蓝牙」连接一次');
      throw new Error('设备没有蓝牙 OTA 服务 0xFF10（固件需 >= 2.0.0）');
    }
    otaBleCtrl = await svc.getCharacteristic(bleUuid16(OTA_BLE_CTRL_UUID));
    otaBleData = await svc.getCharacteristic(bleUuid16(OTA_BLE_DATA_UUID));
    await otaBleCtrl.startNotifications();
    otaBleCtrl.addEventListener('characteristicvaluechanged', otaBleOnNotify);

    /* 固件流 = body + 末尾 4B CRC32 小端（与 USB/上位机一致） */
    const bodyCrc = crc32(fw);
    const stream = new Uint8Array(fw.length + 4);
    stream.set(fw, 0);
    new DataView(stream.buffer).setUint32(fw.length, bodyCrc, true);
    const total = stream.length;

    /* START: [0x01][u32 body_size][u32 body_crc32] */
    const start = new Uint8Array(9);
    const sdv = new DataView(start.buffer);
    start[0] = OTA_BLE_CMD_START;
    sdv.setUint32(1, fw.length, true);
    sdv.setUint32(5, bodyCrc, true);
    try {
      await otaBleWriteCtrl(start);
    } catch (e) {
      throw new Error('写 START 失败: ' + (e && e.message ? e.message : e) + otaBleWriteErrHint(e));
    }

    /* 等 ACK / ERROR（6 秒，同上位机/测试脚本） */
    let ack = null;
    const ackDeadline = Date.now() + 6000;
    while (!ack) {
      if (otaAbort) throw new Error('CANCELLED');
      const left = ackDeadline - Date.now();
      if (left <= 0) throw new Error('6 秒内没收到 START 的 ACK/ERROR（请确认蓝牙链路已加密且设备固件 >= 2.0.0）');
      const ev = await otaBleWaitEvent(Math.min(left, 300));
      if (!ev) continue;
      if (ev.type === 'ERROR') throw new Error('START 被拒绝: ' + otaBleErrName(ev.code) + otaBleWriteErrHint({ message: ev.code === 0x04 ? 'encrypt' : '' }));
      if (ev.type === 'ACK') {
        if (ev.status !== 0) throw new Error('START 被拒绝: ' + otaBleErrName(ev.status));
        ack = ev;
      }
    }
    let chunk = Math.min(ack.chunkMax & ~3, OTA_BLE_CHUNK_MAX);
    if (chunk < 4) chunk = 4;
    let windowEnd = ack.windowEnd;
    log('[OTA-BLE] START 已确认: chunk=' + chunk + ' window_end=' + windowEnd + ', 流大小 ' + total + ' 字节', 'info');

    /* ---- 推送主循环：只发 offset < windowEnd 的数据，边发边消费通知 ---- */
    let off = 0;
    let doneStatus = null;
    let sendErr = null;
    let getStateSent = false;
    let noProgressSince = Date.now();
    let lastUiAt = 0;
    const applyEv = function (e) {
      if (!e) return;
      if (e.type === 'CREDIT') {
        windowEnd = e.windowEnd;
        if (e.state === 0 && off < total) sendErr = '设备会话已结束(蓝牙 OTA 被设备终止)';
      } else if (e.type === 'RESYNC') {
        if (e.expected < off) off = e.expected;
      } else if (e.type === 'DONE') {
        doneStatus = e.status;
      } else if (e.type === 'ERROR') {
        sendErr = '设备报错: ' + otaBleErrName(e.code);
      }
    };
    const drain = function () { while (otaBleEvents.length) applyEv(otaBleEvents.shift()); };

    otaStartTransferTimer();
    while (doneStatus === null && !sendErr) {
      if (otaAbort) throw new Error('CANCELLED');
      drain();
      while (off < total && off < windowEnd && doneStatus === null && !sendErr) {
        if (otaAbort) throw new Error('CANCELLED');
        const plen = Math.min(chunk, total - off, windowEnd - off);
        const frame = new Uint8Array(4 + plen);
        new DataView(frame.buffer).setUint32(0, off, true);
        frame.set(stream.subarray(off, off + plen), 4);
        let ok = false, lastE = null;
        for (let t = 0; t < 5 && !ok; t++) {
          try { await otaBleWriteData(frame); ok = true; }
          catch (e) {
            lastE = e;
            if (otaAbort) throw new Error('CANCELLED');
            await sleep(10);
          }
        }
        if (!ok)
          throw new Error('蓝牙数据写入失败 (off=' + off + '/' + total + '): ' +
            (lastE && lastE.message ? lastE.message : lastE) + otaBleWriteErrHint(lastE));
        off += plen;
        noProgressSince = Date.now();
        getStateSent = false;
        drain();
        const now = Date.now();
        if (now - lastUiAt >= 120 || off >= total) {
          lastUiAt = now;
          otaProgress = Math.min(99, Math.floor(off * 100 / total));
          updateOtaUI();
        }
      }
      if (doneStatus !== null || sendErr) break;
      /* 等下一批通知(信用/完成/错误) */
      const ev = await otaBleWaitEvent(400);
      if (ev) { applyEv(ev); drain(); continue; }
      /* 无新事件：先 GET_STATE 探状态，30 秒仍无进展才中止（同上位机） */
      const idle = Date.now() - noProgressSince;
      if (idle > 8000 && !getStateSent) {
        getStateSent = true;
        try { await otaBleWriteCtrl(new Uint8Array([OTA_BLE_CMD_GET_STATE])); } catch (_) {}
      }
      if (idle > 30000) throw new Error('蓝牙 OTA 长时间无进展（30 秒），已中止');
    }
    otaStopTransferTimer();
    if (sendErr) throw new Error(sendErr);
    if (doneStatus !== 0)
      throw new Error('设备校验失败(DONE status=' + doneStatus + ')，固件未生效: ' + otaBleErrName(doneStatus));

    otaProgress = 99;
    updateOtaUI();
    setOtaStatus('固件已发送(含CRC)，等待设备重启...');
    try { otaBleCtrl.removeEventListener('characteristicvaluechanged', otaBleOnNotify); } catch (_) {}
    otaBleCtrl = null; otaBleData = null;
    /* 释放 OTA 链路（设备校验通过后自行复位） */
    try { if (dev.gatt.connected) dev.gatt.disconnect(); } catch (_) {}
    await otaSleep(600);

    /* ---- 验证：等设备复位后重新上线，重连读 INFO 校验版本 ---- */
    setOtaStatus('验证设备是否重新上线...');
    const info = await otaBleReconnectAndResume();
    if (otaAbort) throw new Error('CANCELLED');
    if (!info)
      throw new Error('升级可能失败：升级后设备未重新上线，请检查设备，如升级后出现异常可长按滚轮中键+电源开机后侧边黄灯闪烁进入安全模式进行升级');
    const newVersion = info.version || '';
    if (oldVersion && newVersion && oldVersion === newVersion)
      throw new Error('升级未生效：设备版本未变化（固件校验可能失败），请重试');

    succeeded = true;
    otaProgress = 100;
    updateOtaUI();
    setOtaStatus('升级完成，设备版本 ' + newVersion);
    toast('固件升级完成', 'success');
  } catch (e) {
    if (otaAbort || (e && e.message === 'CANCELLED')) {
      cancelled = true;
      setOtaStatus('传输已取消（设备将回退旧固件，请稍候重新连接设备）');
      toast('已取消升级', 'info');
      /* 尽力通知设备中止会话（链路已断则忽略） */
      try { if (otaBleCtrl) await otaBleWriteCtrl(new Uint8Array([OTA_BLE_CMD_ABORT])); } catch (_) {}
    } else {
      const detail = e && e.message ? e.message : '未知错误';
      const full = detail.indexOf('升级可能失败：') === 0 ? detail : '升级失败：' + detail;
      setOtaStatus(full, true);
      toast(full, 'error');
    }
  } finally {
    otaStopTransferTimer();
    try { if (otaBleCtrl) otaBleCtrl.removeEventListener('characteristicvaluechanged', otaBleOnNotify); } catch (_) {}
    otaBleCtrl = null; otaBleData = null; otaBleEvents = [];
    bleOtaActive = false;
    if (cancelled || !succeeded) otaBleDropConnection();
    if (!succeeded) otaProgress = 0;
    otaTransferring = false;
    otaAbort = false;
    isBusy = false;
    updateOtaUI();
    updateOtaControls();
  }
}