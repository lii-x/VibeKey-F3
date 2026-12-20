/* ===== 12-19 触摸板模拟(刷抖音等短视频): 参数卡片 =====
   动作类型 touchpad(5) + keycode 手势码(1上滑 2下滑 3左滑 4右滑 5点击);
   整槽共用一套参数(tp_*), 存于配置结构体尾部 @332..347, 范围/默认值与固件 key_config.h 一致。 */
const TP_PARAMS = [
  { key: 'tp_travel_pct',  label: '滑动行程',     min: 10, max: 80,   def: 45,  unit: '%' },
  { key: 'tp_start_pct',   label: '起点位置',     min: 50, max: 90,   def: 75,  unit: '%' },
  { key: 'tp_step_ms',     label: '帧间隔',       min: 4,  max: 50,   def: 10,  unit: 'ms' },
  { key: 'tp_duration_ms', label: '滑动时长',     min: 60, max: 1000, def: 200, unit: 'ms' },
  { key: 'tp_tap_ms',      label: '点击按压时长', min: 20, max: 400,  def: 60,  unit: 'ms' },
  { key: 'tp_cooldown_ms', label: '手势冷却',     min: 0,  max: 2000, def: 120, unit: 'ms' },
  { key: 'tp_hold_ms',     label: '按下保持',     min: 0,  max: 200,  def: 20,  unit: 'ms' },
];
function tpParamDef(key) { return TP_PARAMS.find(p => p.key === key); }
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
    const rot = ['ec_cw', 'ec_ccw', 'ec_cw_press', 'ec_ccw_press'];
    paths = gesture ? rot.concat(['ec_press_tap', 'ec_press_dbl', 'ec_press_lng'])
                    : rot.concat(['ec_press']);
  }
  return paths.some(p => { const k = getBlock(p); return k && k.action === 'touchpad'; });
}
function setTpEnabled(on) {
  config.tp_enabled = on ? 1 : 0;
  paintTpUi();
}
function setTpParam(key, v) {
  const d = tpParamDef(key);
  if (!d) return;
  config[key] = tpClamp(key, v);
  paintTpUi();
}
function paintTpUi() {
  const body = document.getElementById('editorModalBody');
  if (!body || !body.querySelector('#tpParams')) return;
  const sw = body.querySelector('#tpEnabledSwitch');
  if (sw) { const on = config.tp_enabled !== 0; sw.classList.toggle('on', on); sw.firstElementChild.textContent = on ? '开' : '关'; }
  TP_PARAMS.forEach(d => {
    const v = tpClamp(d.key, config[d.key]);
    const el = body.querySelector('#tp_' + d.key);
    if (el && document.activeElement !== el) el.value = v;
    const lab = body.querySelector('#tpv_' + d.key);
    if (lab) lab.textContent = v + d.unit;
  });
}
/* 12-20: 恢复默认 —— 总开关 + 全部滑条参数回到与固件 key_config.h 一致的默认值 */
function resetTpDefaults() {
  config.tp_enabled = 1;
  TP_PARAMS.forEach(d => { config[d.key] = d.def; });
  paintTpUi();
  toast('触摸板参数已恢复默认值', 'info');
}
function touchpadParamsHTML() {
  const rows = TP_PARAMS.map(d => {
    const v = tpClamp(d.key, config[d.key]);
    return `<div class="ed-row sh-row tp-row">
      <span class="sh-label">${d.label}</span>
      <input type="range" class="tp-range" id="tp_${d.key}" min="${d.min}" max="${d.max}" step="1"
             value="${v}" oninput="setTpParam('${d.key}', this.value)">
      <span class="tp-val" id="tpv_${d.key}">${v}${d.unit}</span>
    </div>`;
  }).join('');
  return `<div class="ed-sec" id="tpParams">
    <div class="sh-label sh-label-block">触摸板模拟参数（整槽共用）</div>
    <div class="ed-row sh-row">
      <span class="sh-label">启用触摸板手势</span>
      <button type="button" class="tp-reset" onclick="resetTpDefaults()" title="将触摸板开关和全部参数恢复为默认值（仅改当前编辑内容，点「完成」后再「写入」保存）">恢复默认</button>
      <span class="ed-flex"></span>
      <button type="button" class="rgb-switch" id="tpEnabledSwitch" onclick="setTpEnabled(!(config.tp_enabled !== 0))"><span>开</span></button>
    </div>
    ${rows}
    <p class="hint sh-hint">上滑=手指从屏幕下方滑向上方（刷抖音切下一个视频）；下滑/左滑/右滑同理；点击=屏幕中央点一下（暂停/播放）。行程/起点为屏幕百分比，越界值写入时自动夹紧。⚠️ 需先在主界面「HID 模式」选「触摸板」并写入，断开重连/重启后生效（键鼠模式下触摸手势不可用）。</p>
  </div>`;
}
