/* ===== 弹窗骨架: 模式行 / 动作大类两级 / 手势区 / 弹窗开合 =====
   从 assemble_index.py 的内嵌字符串拆出(2026-10-03)。目的: 让这些逻辑成为可独立
   编辑/语法高亮/逐文件 node --check 的 .js，而不是 1200 行 Python 字符串。
   拼接顺序 = 文件名序号，勿调整。 */
// ============================================================
// Studio 同款：点击 Summary 卡片 -> 弹出该分组编辑器 (替代整页冗长编辑器)
//   · 复用原 buildGroup / buildBlockCard 渲染逻辑，保证与固件数据模型一致
//   · 空中鼠标设置并入 L 分组弹窗；摇一摇设置并入 Shake 分组弹窗
// ============================================================
/* 12-22: 手势模式「长按=空中鼠标」时触发方式固定为按住语义(长按激活=按下，松开关闭)，
   不再显示三选一，只展示固定说明；其它场景仍可配置 air_mouse_mode */
function airMouseHTML(fixedHold) {
  const trigger = fixedHold
    ? `<div class="seg seg-fill">
      <button type="button" class="seg-btn active" data-tip="长按触发：长按到 800ms 激活，按住移动，松开即停">按住移动（长按激活）</button>
    </div>`
    : `<div class="seg seg-fill">
      <button class="seg-btn" data-air-mode="0" onclick="setAirMouseMode(0)" data-tip="单击切换：按一下开始/停止">单击切换</button>
      <button class="seg-btn" data-air-mode="1" onclick="setAirMouseMode(1)" data-tip="按住移动：按住移动，松开即停">按住移动</button>
      <button class="seg-btn" data-air-mode="2" onclick="setAirMouseMode(2)" data-tip="短按/长按：按下开始；短按保持，再短按关闭；长按持续按住，松开结束">短按/长按</button>
    </div>`;
  return `
  <div class="ed-sec">
    <div class="sh-label sh-label-block">空中鼠标触发方式</div>
    ${trigger}
  </div>
  <div class="ed-sec">
    <div class="sh-label sh-label-block">灵敏度</div>
    <div class="seg seg-fill">
      <button class="seg-btn" data-air-speed="0" onclick="setAirMouseSpeed(0)">慢</button>
      <button class="seg-btn" data-air-speed="1" onclick="setAirMouseSpeed(1)">中</button>
      <button class="seg-btn" data-air-speed="2" onclick="setAirMouseSpeed(2)">快</button>
    </div>
  </div>`;
}

// 12-21: 自绘悬停气泡(不用浏览器原生 title 提示) —— 悬停带 data-tip 的分段按钮时
// 显示在按钮下方居中的深色气泡, 自动避让视口边缘。样式见 css/07-select-popup.css .seg-tip
(function initSegTip() {
  let tip = null;
  function ensureTip() {
    if (!tip) {
      tip = document.createElement('div');
      tip.className = 'seg-tip';
      tip.id = 'segTip';
      tip.setAttribute('role', 'tooltip');
      document.body.appendChild(tip);
    }
    return tip;
  }
  function hideTip() { if (tip) tip.classList.remove('show'); }
  function showTip(btn) {
    const msg = btn.dataset ? btn.dataset.tip : '';
    if (!msg) { hideTip(); return; }
    const t = ensureTip();
    t.textContent = msg;
    t.classList.add('show');
    const r = btn.getBoundingClientRect();
    const tw = t.offsetWidth, th = t.offsetHeight;
    const edge = 8;
    let left = r.left + (r.width - tw) / 2;
    left = Math.max(edge, Math.min(window.innerWidth - edge - tw, left));
    let top = r.bottom + 6;
    if (top + th > window.innerHeight - edge) top = r.top - th - 6;
    t.style.left = Math.round(left) + 'px';
    t.style.top = Math.round(top) + 'px';
  }
  document.addEventListener('mouseover', e => {
    const btn = e.target && e.target.closest ? e.target.closest('.seg-btn[data-tip]') : null;
    if (btn) showTip(btn); else hideTip();
  });
  document.addEventListener('mouseout', e => {
    const btn = e.target && e.target.closest ? e.target.closest('.seg-btn[data-tip]') : null;
    if (btn && !(e.relatedTarget && btn.contains(e.relatedTarget))) hideTip();
  });
  document.addEventListener('click', hideTip);
  window.addEventListener('scroll', hideTip, true);
})();

// 空中鼠标设置: 分段按钮 -> 写 config (对齐 QML 4327-4362 的 setAirMouseMode / setAirMouseSpeed)
function setAirMouseMode(v) { config.air_mouse_mode = v; refreshSummaries(); paintAirMouseUi(); }
function setAirMouseSpeed(v) { config.air_mouse_speed = v; refreshSummaries(); paintAirMouseUi(); }
function paintAirMouseUi() {
  // 12-22: 按 data-air-mode / data-air-speed 定位(长按固定触发方式时少了三个触发按钮，不能再按全局下标)
  document.querySelectorAll('#editorModalBody [data-air-mode]').forEach(el => {
    el.classList.toggle('active', (parseInt(config.air_mouse_mode) || 0) === parseInt(el.dataset.airMode, 10));
  });
  document.querySelectorAll('#editorModalBody [data-air-speed]').forEach(el => {
    el.classList.toggle('active', (parseInt(config.air_mouse_speed) || 0) === parseInt(el.dataset.airSpeed, 10));
  });
}

const SHAKE_HTML = `
  <div class="ed-sec">
    <p class="sh-desc">快速晃动设备即可触发一次指定快捷键，例如翻页 / 切换静音 / 呼出工具。</p>
    <div class="ed-row sh-row">
      <span class="sh-label">启用摇一摇</span>
      <span class="ed-flex"></span>
      <button type="button" class="rgb-switch" id="shakeSwitch" onclick="toggleShakeEnabled()"><span>关</span></button>
    </div>
  </div>
  <div class="ed-sec">
    <div class="sh-label sh-label-block">灵敏度</div>
    <div class="seg seg-fill">
      <button class="seg-btn" onclick="setShakeSens(0)">轻</button>
      <button class="seg-btn" onclick="setShakeSens(1)">中</button>
      <button class="seg-btn" onclick="setShakeSens(2)">强</button>
    </div>
    <p class="hint sh-hint">轻：轻微晃动即触发，易误触<br>中：常规晃动触发<br>强：明显甩动才触发，最不易误触</p>
  </div>
  <div class="ed-sec">
    <div class="ed-kb sh-kb" id="shakeKbBox" onclick="toggleShakeCapture()">
      <span class="sh-kb-label">触发快捷键：</span><span class="ed-kb-text" id="shakeKbText">未设置</span>
    </div>
  </div>`;
