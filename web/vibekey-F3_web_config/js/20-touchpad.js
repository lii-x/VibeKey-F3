/* ===== 12-19 触摸板模拟(刷抖音等短视频): 参数卡片 =====
   动作类型 touchpad(5) + keycode 手势码(1上滑 2下滑 3左滑 4右滑 5点击 6自定义轨迹);
   整槽共用一套参数(tp_*), 存于配置结构体尾部 @332..347, 范围/默认值与固件 key_config.h 一致。 */
/* 12-21: 精简 UI —— 只保留最常调的三项(行程/时长/点击时长);
   起点位置、帧间隔、手势冷却、按下保持改为内部固定默认值(仍在 TP_PARAMS 里供钳制/写入/恢复默认) */
const TP_PARAMS = [
  { key: 'tp_travel_pct',  label: '滑动行程',     min: 10, max: 80,   def: 45,  unit: '%' },
  { key: 'tp_start_pct',   label: '起点位置',     min: 50, max: 90,   def: 75,  unit: '%', show: false },
  { key: 'tp_step_ms',     label: '帧间隔',       min: 4,  max: 50,   def: 10,  unit: 'ms', show: false },
  { key: 'tp_duration_ms', label: '滑动时长',     min: 60, max: 1000, def: 200, unit: 'ms' },
  { key: 'tp_tap_ms',      label: '点击按压时长', min: 20, max: 400,  def: 60,  unit: 'ms' },
  { key: 'tp_cooldown_ms', label: '手势冷却',     min: 0,  max: 2000, def: 120, unit: 'ms', show: false },
  { key: 'tp_hold_ms',     label: '按下保持',     min: 0,  max: 200,  def: 20,  unit: 'ms', show: false },
];
function tpParamDef(key) { return TP_PARAMS.find(p => p.key === key); }
/* 12-21 v2: 每张按键卡片独立参数 profile —— 0=C1 1=C2 2=C3 3=L1 4=L2 5=L3 6=EC
   12-28: 扩展 7..14 = EC 各动作块独立自定义轨迹卡(参数仍共用 6=EC):
     7 常规滚动上/旋转上  8 按压滚动上  9 按下(常规)
     10 按压滚动下        11 常规滚动下 12 按下·单击 13 按下·双击 14 按下·长按 */
const TP_CARD_LABELS = ['C1', 'C2', 'C3', 'L1', 'L2', 'L3', 'EC'];
const TP_CARD_COUNT = 15;
const TP_EC_SLOTS = {
  cw: 7, cw_press: 8, press: 9, ccw_press: 10, ccw: 11,
  tap: 12, dbl: 13, lng: 14,
};
function tpCardOfTarget(t) {
  if (!t) return 0;
  if (t.kind === 'C') return t.idx | 0;
  if (t.kind === 'L') return 3 + (t.idx | 0);
  if (t.kind === 'EC') return 6;
  return 0;
}
function tpCurrentCard() {
  if (!_modalPath || typeof resolveTarget !== 'function') return 0;
  return tpCardOfTarget(resolveTarget(_modalPath));
}
function tpProfileDefaults() {
  return { tp_enabled: 1, tp_travel_pct: 45, tp_start_pct: 75, tp_step_ms: 10,
           tp_duration_ms: 200, tp_tap_ms: 60, tp_cooldown_ms: 120, tp_hold_ms: 20,
           tp_custom_count: 0, tp_custom_interval_ms: 10, tp_custom_pts: [] };
}
function tpCloneProfile(src) {
  const d = tpProfileDefaults();
  const p = Object.assign(d, src && typeof src === 'object' ? src : {});
  p.tp_custom_pts = Array.isArray(p.tp_custom_pts) ? p.tp_custom_pts.slice() : [];
  p.tp_custom_count = Math.min(Math.max(p.tp_custom_count | 0, 0), 40, Math.floor(p.tp_custom_pts.length / 2));
  return p;
}
function ensureTpProfiles() {
  if (!Array.isArray(config.tp_profiles)) config.tp_profiles = [];
  for (let i = 0; i < 7; i++) {
    if (!config.tp_profiles[i] || typeof config.tp_profiles[i] !== 'object')
      config.tp_profiles[i] = tpProfileDefaults();
  }
  /* 旧固件/旧缓存只有 7 张卡: EC 各动作块先沿用 6=EC 的共享轨迹 */
  for (let i = 7; i < TP_CARD_COUNT; i++) {
    if (!config.tp_profiles[i] || typeof config.tp_profiles[i] !== 'object')
      config.tp_profiles[i] = tpCloneProfile(config.tp_profiles[6]);
  }
  while (config.tp_profiles.length < TP_CARD_COUNT) config.tp_profiles.push(tpProfileDefaults());
}
function tpProfileForCard(card) {
  card = Math.max(0, Math.min(TP_CARD_COUNT - 1, card | 0));
  ensureTpProfiles();
  const q = config.tp_profiles[card];
  if (!Array.isArray(q.tp_custom_pts)) q.tp_custom_pts = [];
  return q;
}
function tpCurrentProfile() { return tpProfileForCard(tpCurrentCard()); }
function tpClamp(key, v) {
  const d = tpParamDef(key);
  if (!d) return 0;
  let n = parseInt(v, 10);
  if (!isFinite(n)) n = d.def;
  return Math.max(d.min, Math.min(d.max, n));
}
// 当前弹窗【当前模式实际生效】的键里是否有任一块用了 touchpad 动作：
//   常规模式只看本体块(keys.i / l_key.i), 手势模式只看三个手势块 —— 否则常规模式里
//   残留的 touchpad 动作会让手势模式(哪怕三个手势都是无动作)也误显示触摸板参数卡片。
//   EC: 旋转/组合块两种模式都生效; 按下单击/双击/长按按 ec_press_mode 决定是否生效。
function tpUsedInTarget(t) {
  if (!t) return false;
  const gesture = (typeof isGesture === 'function') ? isGesture(t) : false;
  let paths = [];
  if (t.kind === 'C') {
    paths = gesture ? ['c_tap.' + t.idx, 'c_dbl.' + t.idx, 'c_lng.' + t.idx]
                    : ['keys.' + t.idx];
  } else if (t.kind === 'L') {
    paths = gesture ? ['l_tap.' + t.idx, 'l_dbl.' + t.idx, 'l_lng.' + t.idx]
                    : ['l_key.' + t.idx];
  } else if (t.kind === 'EC') {
    /* 手势模式：常规滚动/按压滚动 + 按下三手势；常规模式：按压滚动上/下不显示也不生效，
       只看旋转上/下 + 按下(常规)，避免残留 touchpad 让参数卡片误显示（对齐上位机）。 */
    if (gesture) {
      paths = ['ec_cw', 'ec_ccw', 'ec_cw_press', 'ec_ccw_press',
               'ec_press_tap', 'ec_press_dbl', 'ec_press_lng'];
    } else {
      paths = ['ec_cw', 'ec_ccw', 'ec_press'];
    }
  }
  return paths.some(p => { const k = getBlock(p); return k && k.action === 'touchpad'; });
}
/* 12-21: 去掉「启用触摸板手势」开关 —— 选了触摸板手势动作即视为开启, 写入时始终置 1 */
function setTpParam(key, v) {
  const d = tpParamDef(key);
  if (!d) return;
  const p = tpCurrentProfile();
  p[key] = tpClamp(key, v);
  paintTpUi();
}
function paintTpUi() {
  const body = document.getElementById('editorModalBody');
  if (!body || !body.querySelector('#tpParams')) return;
  const p = tpCurrentProfile();
  TP_PARAMS.forEach(d => {
    const v = tpClamp(d.key, p[d.key]);
    const el = body.querySelector('#tp_' + d.key);
    if (el && document.activeElement !== el) el.value = v;
    const lab = body.querySelector('#tpv_' + d.key);
    if (lab) lab.textContent = v + d.unit;
  });
}
/* 12-20: 恢复默认 —— 总开关 + 全部滑条参数回到与固件 key_config.h 一致的默认值 */
function resetTpDefaults() {
  const p = tpCurrentProfile();
  p.tp_enabled = 1;
  TP_PARAMS.forEach(d => { p[d.key] = d.def; });
  paintTpUi();
  toast('本卡片触摸板参数已恢复默认值', 'info');
}
function tpIsCustomBlock(k) {
  return !!(k && k.action === 'touchpad' && (k.keycode | 0) === 6);
}
/* 12-28: EC 当前生效的块里，每个「触摸板手势·自定义轨迹」块各返回一个独立录制框；
   其余卡片仍是当前编辑键块选中自定义时显示 1 个。 */
function tpCustomSlots() {
  if (!_modalPath || typeof resolveTarget !== 'function') return [];
  const t = resolveTarget(_modalPath);
  if (!t) return [];
  if (t.kind === 'EC') {
    const ges = (typeof isGesture === 'function') ? isGesture(t) : false;
    const list = [];
    const add = (path, slot, label) => {
      if (tpIsCustomBlock(getBlock(path))) list.push({ slot, label });
    };
    if (ges) {
      add('ec_cw', TP_EC_SLOTS.cw, '常规滚动上');
      add('ec_cw_press', TP_EC_SLOTS.cw_press, '按压滚动上');
      add('ec_press_tap', TP_EC_SLOTS.tap, '按下·单击');
      add('ec_press_dbl', TP_EC_SLOTS.dbl, '按下·双击');
      add('ec_press_lng', TP_EC_SLOTS.lng, '按下·长按');
      add('ec_ccw_press', TP_EC_SLOTS.ccw_press, '按压滚动下');
      add('ec_ccw', TP_EC_SLOTS.ccw, '常规滚动下');
    } else {
      add('ec_cw', TP_EC_SLOTS.cw, '旋转 上');
      add('ec_press', TP_EC_SLOTS.press, '按下');
      add('ec_ccw', TP_EC_SLOTS.ccw, '旋转 下');
    }
    return list;
  }
  const path = ((typeof isGesture === 'function') && isGesture(t)) ? t.ges[_ges] : t.reg;
  if (tpIsCustomBlock(path ? getBlock(path) : null))
    return [{ slot: tpCardOfTarget(t), label: '' }];
  return [];
}
function tpCustomSelected() {
  return tpCustomSlots().length > 0;
}
function touchpadParamsHTML() {
  const prof = tpCurrentProfile();
  const cardLabel = TP_CARD_LABELS[tpCurrentCard()] || '';
  const rows = TP_PARAMS.filter(d => d.show !== false).map(d => {
    const v = tpClamp(d.key, prof[d.key]);
    return `<div class="ed-row sh-row tp-row">
      <span class="sh-label">${d.label}</span>
      <input type="range" class="tp-range" id="tp_${d.key}" min="${d.min}" max="${d.max}" step="1"
             value="${v}" oninput="setTpParam('${d.key}', this.value)">
      <span class="tp-val" id="tpv_${d.key}">${v}${d.unit}</span>
    </div>`;
  }).join('');
  const slots = tpCustomSlots();
  const records = slots.map(s => {
    const title = s.label ? `自定义轨迹（${s.label}）` : '自定义轨迹（按住鼠标绘制）';
    return `<div class="ed-sec tp-record-sec" id="tpRecordSec_${s.slot}">
      <div class="sh-label sh-label-block">${title}</div>
      <div class="tp-pad-wrap"><canvas id="tpPad_${s.slot}" class="tp-pad" data-slot="${s.slot}" width="240" height="240"></canvas></div>
      <div class="tp-pad-bar">
        <span class="tp-pad-info" id="tpPadInfo_${s.slot}">未录制</span>
        <button type="button" class="tp-reset" id="tpPadClear_${s.slot}" onclick="clearTpRecord(${s.slot})">清除</button>
        <button type="button" class="tp-reset" id="tpPadPlay_${s.slot}" onclick="playTpRecord(${s.slot})">预览回放</button>
      </div>
    </div>`;
  }).join('');
  return `<div class="ed-sec" id="tpParams">
    <div class="ed-row sh-row">
      <span class="sh-label">触摸板参数（${cardLabel} 独立）</span>
      <span class="ed-flex"></span>
      <button type="button" class="tp-reset" onclick="resetTpDefaults()" title="将触摸板参数恢复为默认值（仅改当前编辑内容，点「完成」后再「写入」保存）">恢复默认</button>
    </div>
    ${rows}
  </div>` + records;
}

/* ===== 12-21: 自定义轨迹录制框（12-28: 支持多框，每个 slot 独立） =====
   鼠标按住拖动 → 采集轨迹点(时间戳) → 按固定间隔重采样为 ≤40 点(x,y 0..32767)
   存入 config.tp_profiles[slot].tp_custom_*; 写入配置即落盘固件。 */
const TP_CUSTOM_MAX = 40;
const TP_PAD_PAD = 10;              // 画布内边距(视觉安全边)
let _tpPadDrags = {};               // slot -> { pts:[{t,x,y}] }
let _tpPadPlays = {};               // slot -> { raf, dot }

function tpPadCanvas(slot) { return document.getElementById('tpPad_' + slot); }
function tpPadPointFromEvent(cv, e) {
  const r = cv.getBoundingClientRect();
  const px = Math.max(0, Math.min(r.width, e.clientX - r.left));
  const py = Math.max(0, Math.min(r.height, e.clientY - r.top));
  const nx = (px - TP_PAD_PAD) / Math.max(1, r.width - TP_PAD_PAD * 2);
  const ny = (py - TP_PAD_PAD) / Math.max(1, r.height - TP_PAD_PAD * 2);
  const cx = Math.max(0, Math.min(1, nx)), cy = Math.max(0, Math.min(1, ny));
  return { x: Math.round(cx * 32767), y: Math.round(cy * 32767) };
}
function tpPadDraw(slot, extraDot) {
  const cv = tpPadCanvas(slot);
  if (!cv) return;
  const ctx = cv.getContext('2d');
  const W = cv.width, H = cv.height;
  const pad = TP_PAD_PAD * (W / Math.max(1, cv.getBoundingClientRect().width || W));
  const mapX = x => pad + (x / 32767) * (W - pad * 2);
  const mapY = y => pad + (y / 32767) * (H - pad * 2);
  ctx.clearRect(0, 0, W, H);
  ctx.fillStyle = '#f2f3f5';
  ctx.beginPath();
  if (ctx.roundRect) ctx.roundRect(0, 0, W, H, 10); else ctx.rect(0, 0, W, H);
  ctx.fill();
  ctx.strokeStyle = '#e3e6e8'; ctx.lineWidth = 1;
  ctx.beginPath();
  if (ctx.roundRect) ctx.roundRect(0.5, 0.5, W - 1, H - 1, 10); else ctx.rect(0.5, 0.5, W - 1, H - 1);
  ctx.stroke();
  const prof = tpProfileForCard(slot);
  const pts = (Array.isArray(prof.tp_custom_pts) ? prof.tp_custom_pts : []);
  const cnt = Math.min((prof.tp_custom_count | 0), Math.floor(pts.length / 2));
  if (cnt > 0) {
    ctx.strokeStyle = '#07c160'; ctx.lineWidth = 2.5; ctx.lineJoin = 'round'; ctx.lineCap = 'round';
    ctx.beginPath();
    ctx.moveTo(mapX(pts[0]), mapY(pts[1]));
    for (let i = 1; i < cnt; i++) ctx.lineTo(mapX(pts[i * 2]), mapY(pts[i * 2 + 1]));
    ctx.stroke();
    const sx = mapX(pts[0]), sy = mapY(pts[1]);
    const ex = mapX(pts[(cnt - 1) * 2]), ey = mapY(pts[(cnt - 1) * 2 + 1]);
    ctx.fillStyle = '#07c160';
    ctx.beginPath(); ctx.arc(sx, sy, 4, 0, Math.PI * 2); ctx.fill();
    ctx.fillStyle = '#ffffff'; ctx.strokeStyle = '#07c160'; ctx.lineWidth = 2;
    ctx.beginPath(); ctx.arc(ex, ey, 4, 0, Math.PI * 2); ctx.fill(); ctx.stroke();
  }
  /* 12-21: 拖动录制过程中实时画出整条线(不再只显示一个跟随点) */
  const drag = _tpPadDrags[slot];
  if (drag && drag.pts.length) {
    const raw = drag.pts;
    if (raw.length > 1) {
      ctx.strokeStyle = '#07c160'; ctx.lineWidth = 3; ctx.lineJoin = 'round'; ctx.lineCap = 'round';
      ctx.beginPath();
      ctx.moveTo(mapX(raw[0].x), mapY(raw[0].y));
      for (let i = 1; i < raw.length; i++) ctx.lineTo(mapX(raw[i].x), mapY(raw[i].y));
      ctx.stroke();
    }
    const a = raw[0], b = raw[raw.length - 1];
    ctx.fillStyle = '#07c160';
    ctx.beginPath(); ctx.arc(mapX(a.x), mapY(a.y), 4, 0, Math.PI * 2); ctx.fill();
    ctx.fillStyle = '#e6f5ec'; ctx.strokeStyle = '#07c160'; ctx.lineWidth = 2;
    ctx.beginPath(); ctx.arc(mapX(b.x), mapY(b.y), 5, 0, Math.PI * 2); ctx.fill(); ctx.stroke();
  } else if (extraDot) {
    /* 12-21: 预览游标 —— 橙色大圆点 + 扩散光圈, 无论轨迹长短都看得出在回放 */
    const cx = mapX(extraDot.x), cy = mapY(extraDot.y);
    const t = performance.now() / 1000;
    const ring = 8 + (t * 18 % 12);
    ctx.strokeStyle = 'rgba(255,138,0,.45)'; ctx.lineWidth = 2;
    ctx.beginPath(); ctx.arc(cx, cy, ring, 0, Math.PI * 2); ctx.stroke();
    ctx.fillStyle = '#ff8a00';
    ctx.beginPath(); ctx.arc(cx, cy, 7, 0, Math.PI * 2); ctx.fill();
    ctx.strokeStyle = '#ffffff'; ctx.lineWidth = 2;
    ctx.beginPath(); ctx.arc(cx, cy, 7, 0, Math.PI * 2); ctx.stroke();
  }
}
function tpPadSetInfo(slot, txt) {
  const el = document.getElementById('tpPadInfo_' + slot);
  if (el) el.textContent = txt;
}
function tpPadRefreshInfo(slot) {
  const prof = tpProfileForCard(slot);
  const cnt = Math.min((prof.tp_custom_count | 0), TP_CUSTOM_MAX);
  const iv = parseInt(prof.tp_custom_interval_ms, 10) || 10;
  tpPadSetInfo(slot, cnt > 0 ? (cnt + ' 点 · ' + iv + 'ms/点 · ' + ((cnt - 1) * iv) + 'ms') : '未录制');
  tpPadDraw(slot);
}
function tpPadStopPlay(slot) {
  const pl = _tpPadPlays[slot];
  if (pl && pl.raf) { cancelAnimationFrame(pl.raf); }
  delete _tpPadPlays[slot];
}
function initTpPad() {
  _tpPadDrags = {};
  Object.keys(_tpPadPlays).forEach(slot => tpPadStopPlay(slot));
  _tpPadPlays = {};
  const slots = tpCustomSlots();
  slots.forEach(s => {
    const slot = s.slot;
    const cv = tpPadCanvas(slot);
    if (!cv) return;
    cv.style.touchAction = 'none';
    const down = e => {
      e.preventDefault();
      if (cv.setPointerCapture) { try { cv.setPointerCapture(e.pointerId); } catch (_) {} }
      tpPadStopPlay(slot);
      const p = tpPadPointFromEvent(cv, e);
      _tpPadDrags[slot] = { pts: [{ t: performance.now(), x: p.x, y: p.y }] };
      tpPadSetInfo(slot, '录制中...');
      tpPadDraw(slot, p);
    };
    const move = e => {
      const drag = _tpPadDrags[slot];
      if (!drag) return;
      const p = tpPadPointFromEvent(cv, e);
      const last = drag.pts[drag.pts.length - 1];
      if (Math.abs(p.x - last.x) + Math.abs(p.y - last.y) < 60) return;   // 像素级去抖
      drag.pts.push({ t: performance.now(), x: p.x, y: p.y });
      tpPadSetInfo(slot, '录制中 · ' + drag.pts.length + ' 点');
      tpPadDraw(slot, p);
    };
    const up = e => {
      const drag = _tpPadDrags[slot];
      if (!drag) return;
      delete _tpPadDrags[slot];
      try { if (cv.hasPointerCapture && cv.hasPointerCapture(e.pointerId)) cv.releasePointerCapture(e.pointerId); } catch (_) {}
      tpPadFinishRecord(slot, drag.pts);
    };
    cv.addEventListener('pointerdown', down);
    cv.addEventListener('pointermove', move);
    cv.addEventListener('pointerup', up);
    cv.addEventListener('pointercancel', up);
    tpPadRefreshInfo(slot);
  });
}
function tpPadFinishRecord(slot, raw) {
  if (!raw || !raw.length) { tpPadRefreshInfo(slot); return; }
  const t0 = raw[0].t, tEnd = raw[raw.length - 1].t;
  const dur = tEnd - t0;
  let iv = Math.ceil(dur / Math.max(1, TP_CUSTOM_MAX - 1));
  iv = Math.max(4, Math.min(100, iv || 4));
  const n = Math.max(1, Math.min(TP_CUSTOM_MAX, Math.floor(dur / iv) + 1));
  const flat = [];
  let j = 0;
  for (let i = 0; i < n; i++) {
    /* 12-21 修复: raw 的 t 是 performance.now() 绝对时间戳, 必须与 t0 相加后再比较,
       之前直接用相对时间 i*iv 比较导致 j 永远停在 0、所有点都折叠成起点 */
    const tAbs = t0 + Math.min(dur, i * iv);
    while (j < raw.length - 2 && raw[j + 1].t < tAbs) j++;
    const a = raw[j], b = raw[Math.min(raw.length - 1, j + 1)];
    const span = b.t - a.t;
    const k = span > 0 ? Math.max(0, Math.min(1, (tAbs - a.t) / span)) : 1;
    flat.push(Math.round(a.x + (b.x - a.x) * k), Math.round(a.y + (b.y - a.y) * k));
  }
  const prof = tpProfileForCard(slot);
  prof.tp_custom_pts = flat;
  prof.tp_custom_count = n;
  prof.tp_custom_interval_ms = iv;
  tpPadRefreshInfo(slot);
  toast('已录制自定义轨迹（' + n + ' 点 / ' + iv + 'ms）', 'success');
}
function clearTpRecord(slot) {
  const prof = tpProfileForCard(slot);
  prof.tp_custom_pts = [];
  prof.tp_custom_count = 0;
  tpPadStopPlay(slot);
  tpPadRefreshInfo(slot);
  toast('已清除本块自定义轨迹', 'info');
}
function playTpRecord(slot) {
  const prof = tpProfileForCard(slot);
  const pts = Array.isArray(prof.tp_custom_pts) ? prof.tp_custom_pts : [];
  const cnt = Math.min((prof.tp_custom_count | 0), Math.floor(pts.length / 2));
  if (cnt < 1) { toast('还没有录制轨迹，先在框内按住鼠标画一条', 'info'); return; }
  tpPadStopPlay(slot);
  const iv = Math.max(4, parseInt(prof.tp_custom_interval_ms, 10) || 10);
  /* 12-21: 回放时长拉长(至少 1.2s, 轨迹本身过短时也能看清), 用 rAF 连续移动橙色游标 */
  const recMs = Math.max(0, (cnt - 1) * iv);
  const total = Math.max(1200, Math.min(4000, recMs * 2.5));
  const t0 = performance.now();
  tpPadSetInfo(slot, '回放中... ' + cnt + ' 点 / ' + recMs + 'ms');
  const state = { raf: null };
  _tpPadPlays[slot] = state;
  function frame(now) {
    if (_tpPadPlays[slot] !== state) return;
    const k = Math.min(1, (now - t0) / total);
    const pos = k * (cnt - 1);
    const i0 = Math.floor(pos), i1 = Math.min(cnt - 1, i0 + 1), f = pos - i0;
    const x = pts[i0 * 2] + (pts[i1 * 2] - pts[i0 * 2]) * f;
    const y = pts[i0 * 2 + 1] + (pts[i1 * 2 + 1] - pts[i0 * 2 + 1]) * f;
    tpPadDraw(slot, { x, y });
    if (k < 1) {
      state.raf = requestAnimationFrame(frame);
    } else {
      delete _tpPadPlays[slot];
      tpPadDraw(slot);
      tpPadRefreshInfo(slot);
    }
  }
  state.raf = requestAnimationFrame(frame);
}