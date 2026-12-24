/* ===== 下拉弹层皮肤 (仅网页端) =====
   问题: <select> 的**闭合框**能用 CSS 美化(已有 .ed-sel 那套), 但**展开的选项列表**
   是操作系统/浏览器自绘的原生弹层, CSS 完全够不着 —— 用户看到的就是系统默认的
   灰白列表, 与上位机 QML 的观感对不上(用户反馈「下拉框还是默认的, 不好看」)。

   做法: 保留原生 <select> 作为**唯一数据源**(值、change 事件、disabled、布局全不动),
   只拦截它的 mousedown, 阻止系统弹层, 改由我们自己按 QML 规格画一个列表。
   选完写回 sel.selectedIndex 并派发冒泡的 change —— 页面上所有
   onchange="setModeValue(...)" / onchange="setBlockAction(...)" 一行都不用改。

   为什么不做成"自定义控件替换原生 select":
   弹窗内下拉的宽度/伸缩全靠 CSS 选择器(.ed-sel min-width、.ed-act-sel flex:0 0 100px、
   .form-group > select flex:1 …), 换成 div 就得把每条选择器重写一遍并处理直接子代
   选择器失效, 收益为零、风险很大。保留原生元素则布局原封不动。

   QML 规格 (Main.qml 2986-3045 / 3191-3244):
     弹层 y = 控件高 + 4 / 左右同宽 / padding 3 / radius 8 / 白底 / 边 #e0e0e0
     选项行 高 26(模式行) 或 30 / radius 6 / 文字左内边距 6 / 10pt
       当前项 底 #e6f5ec 字 #07c160   hover 底 #f4f9f6 字 #333   其余 透明底 #333

   12-20 二级菜单(网页端):
     带 data-submenu-src="<隐藏select的id>" 的下拉(目前是「蓝牙」btModeSel → hidComboSel),
     悬停/键盘高亮某个父选项时, 在父弹层右侧再展开一层 .sel-pop 二级菜单, 列出该父选项下
     可用的子项(按父选项值过滤: 蓝牙值 bit0=BR/EDR bit1=BLE, HID 值 bit1=通道)。
     点子项 = 一次选定父项+子项(applyBtHidSelection); 点父项本身仍只改父项(旧行为)。
     键盘: →/Enter 进入二级菜单, ←/Esc 退回, ↑↓ 选择, Enter 确认。 */
const SP_EDGE = 8;          // 弹层与视口边缘的最小间距
const SP_MAX_H = 264;       // 弹层最大高(超出内部滚动)。QML 不滚是因为桌面弹窗够高,
                            // 网页端动作类别/摇一摇等选项多时必须能滚

let _spSel = null;          // 当前打开弹层的原生 select
let _spHl = -1;             // 键盘高亮的选项下标
let _spSubFor = -1;         // 二级菜单当前对应的父选项下标 (-1 = 未展开)
let _spSubItems = [];       // 二级菜单项: [{ vi, value, text, tip }]  vi = 数据源 select 的 option 下标
let _spSubIn = false;       // 键盘光标是否已进入二级菜单
let _spSubHl = -1;          // 二级菜单键盘高亮下标

function spEsc(s) {
  return String(s).replace(/&/g, '&amp;').replace(/</g, '&lt;')
    .replace(/>/g, '&gt;').replace(/"/g, '&quot;');
}
/* 12-21: 带 data-autowidth 的下拉按「当前选中文字」测宽，而不是按最长选项撑开；
   右侧 padding-right 已留给箭头，不会和文字重叠。 */
let _spMeasureCtx = null;
function spFitSelect(sel) {
  if (!sel || !sel.matches || !sel.matches('select[data-autowidth]')) return;
  const opt = sel.options[sel.selectedIndex];
  if (!opt) return;
  const cs = getComputedStyle(sel);
  if (!_spMeasureCtx) _spMeasureCtx = document.createElement('canvas').getContext('2d');
  _spMeasureCtx.font = (cs.fontWeight || '400') + ' ' + (cs.fontSize || '12px') + ' ' + (cs.fontFamily || 'sans-serif');
  const tw = _spMeasureCtx.measureText(opt.textContent || '').width;
  const padL = parseFloat(cs.paddingLeft) || 0;
  const padR = parseFloat(cs.paddingRight) || 0;
  const bd = (parseFloat(cs.borderLeftWidth) || 0) + (parseFloat(cs.borderRightWidth) || 0);
  sel.style.width = Math.ceil(tw + padL + padR + bd + 1) + 'px';
}
function spFitAll() {
  document.querySelectorAll('select[data-autowidth]').forEach(spFitSelect);
}
function spPopupEl() {
  let p = document.getElementById('selPopup');
  if (!p) {
    p = document.createElement('div');
    p.className = 'sel-pop';
    p.id = 'selPopup';
    document.body.appendChild(p);
  }
  return p;
}
function spSubEl() {
  let p = document.getElementById('selPopupSub');
  if (!p) {
    p = document.createElement('div');
    p.className = 'sel-pop sel-pop-sub';
    p.id = 'selPopupSub';
    document.body.appendChild(p);
  }
  return p;
}
function spIsOpen(sel) { return !!_spSel && (!sel || _spSel === sel); }

/* ===== 12-20: 二级菜单数据 ===== */
/* 该下拉配置了二级菜单则返回其数据源 select, 否则 null */
function spSubSrc(sel) {
  const id = sel && sel.dataset ? sel.dataset.submenuSrc : '';
  return id ? document.getElementById(id) : null;
}
/* 按父选项(蓝牙模式)筛选可用的 HID 子项。
   蓝牙值: 1=仅 BR/EDR, 2=仅 BLE, 3=两者都开(bit0=BR/EDR, bit1=BLE);
   HID 值: 通道*2+模式, 通道 1=BR/EDR 0=BLE (bit1=通道)。 */
function spSubItemsFor(sel, pi) {
  const src = spSubSrc(sel);
  const opt = sel.options[pi];
  if (!src || !opt) return [];
  const mode = parseInt(opt.value, 10) || 3;
  const classicOn = (mode & 1) !== 0, bleOn = (mode & 2) !== 0;
  const out = [];
  [...src.options].forEach((o, vi) => {
    const v = parseInt(o.value, 10) || 0;
    const isClassic = ((v >> 1) & 1) === 1;
    if (isClassic ? !classicOn : !bleOn) return;
    out.push({ vi, value: v, text: o.textContent, tip: o.getAttribute('data-tip') || '' });
  });
  return out;
}
/* 12-23: 二级菜单当前项（通道*2+模式）按父级蓝牙模式做有效通道换算：
   仅 BR/EDR / 仅 BLE 时，即使数据库里的 hid_transport 还是旧值，
   也要按当前唯一可用通道高亮对应「键鼠/触摸板」项，避免二级菜单没有任何选中项。 */
function spSubEffectiveValue(sel, pi, src) {
  if (!src) return -1;
  const hv = parseInt(src.value, 10);
  if (isNaN(hv)) return -1;
  const mode = (sel && sel.options[pi]) ? (parseInt(sel.options[pi].value, 10) || 3) : 3;
  const classicOn = (mode & 1) !== 0, bleOn = (mode & 2) !== 0;
  let t = (hv >> 1) & 1;
  if (t === 1 && !classicOn && bleOn) t = 0;
  else if (t === 0 && !bleOn && classicOn) t = 1;
  return t * 2 + (hv & 1);
}
function spSubHide() {
  const p = document.getElementById('selPopupSub');
  if (p) p.classList.remove('show');
  _spSubFor = -1; _spSubItems = []; _spSubIn = false; _spSubHl = -1;
}
function spSubPaint() {
  const p = document.getElementById('selPopupSub');
  if (!p) return;
  [...p.children].forEach((el, i) => {
    el.classList.toggle('kbd', _spSubIn && i === _spSubHl);
  });
  if (_spSubIn) {
    const cur = p.children[_spSubHl];
    if (cur && cur.scrollIntoView) cur.scrollIntoView({ block: 'nearest' });
  }
}
/* 在父弹层右侧展开二级菜单(右侧放不下则翻到左侧; 纵向与悬停的父选项对齐并收敛在视口内) */
function spSubShow(sel, pi) {
  const items = spSubItemsFor(sel, pi);
  const pop = document.getElementById('selPopup');
  const parentOpt = pop && pop.children[pi];
  if (!pop || !parentOpt || items.length === 0) { spSubHide(); return; }
  const src = spSubSrc(sel);
  const curVal = spSubEffectiveValue(sel, pi, src);
  const sub = spSubEl();
  _spSubFor = pi; _spSubItems = items; _spSubIn = false; _spSubHl = -1;
  sub.innerHTML = items.map((o, i) => {
    const cur = o.value === curVal;
    return `<div class="sel-opt${cur ? ' cur' : ''}" data-si="${i}" data-opt-tip="${spEsc(o.tip)}">`
      + `<span class="sel-opt-t">${spEsc(o.text)}</span></div>`;
  }).join('');
  sub.classList.add('show');
  sub.style.left = '0px';
  sub.style.top = '0px';
  const pr = pop.getBoundingClientRect();
  const or = parentOpt.getBoundingClientRect();
  const sw = sub.offsetWidth, sh = sub.offsetHeight;
  let left = pr.right + 4;
  if (left + sw > window.innerWidth - SP_EDGE) left = pr.left - sw - 4;
  if (left < SP_EDGE) left = SP_EDGE;
  let top = or.top - 3;                       // 与悬停的父选项首行对齐(弹层内边距 3)
  if (top + sh > window.innerHeight - SP_EDGE) top = window.innerHeight - SP_EDGE - sh;
  if (top < SP_EDGE) top = SP_EDGE;
  sub.style.left = Math.round(left) + 'px';
  sub.style.top = Math.round(top) + 'px';
}
/* 键盘进入二级菜单: 光标落在当前生效的 HID 项上(没有就第一项) */
function spSubEnter() {
  if (!_spSubItems.length) return;
  const src = spSubSrc(_spSel);
  const curVal = spSubEffectiveValue(_spSel, _spSubFor, src);
  let k = _spSubItems.findIndex(o => o.value === curVal);
  if (k < 0) k = 0;
  _spSubIn = true; _spSubHl = k;
  spSubPaint();
  spSubTip();
}
function spSubTip() {
  const p = document.getElementById('selPopupSub');
  const el = p && _spSubIn ? p.children[_spSubHl] : null;
  if (el) spShowTip(el); else spHideTip();
}

function spOpen(sel) {
  if (!sel || sel.disabled || sel.options.length === 0) return;
  spSubHide();
  spHideTip();
  /* 换了一个下拉打开: 先把上一个弹层/二级菜单收起来, 避免二级菜单残留 */
  const oldPop = document.getElementById('selPopup');
  if (oldPop) oldPop.classList.remove('show');
  const pop = spPopupEl();
  _spSel = sel;
  _spHl = sel.selectedIndex >= 0 ? sel.selectedIndex : 0;
  pop.innerHTML = [...sel.options].map((o, i) => {
    const tip = o.dataset && o.dataset.tip ? o.dataset.tip : (o.getAttribute('data-tip') || '');
    /* 12-21: 选项可能带「基础文案 · HID」合成后缀(闭合框显示用)，弹层里只用基础文案 data-base */
    const label = (o.dataset && o.dataset.base) ? o.dataset.base : o.textContent;
    return `<div class="sel-opt${o.disabled ? ' dis' : ''}" data-i="${i}" data-opt-tip="${spEsc(tip)}">`
      + `<span class="sel-opt-t">${spEsc(label)}</span>`
      + (tip ? '<span class="sel-opt-more" aria-hidden="true">›</span>' : '') + '</div>';
  }).join('');
  spPaintHl();
  /* 先 show 再量尺寸: 未显示的元素 offsetWidth 为 0, 没法定宽与判方向。
     同时把 left/top 归零, 避免用上一次的位置量出错误的可用空间。 */
  pop.classList.add('show');
  pop.style.left = '0px';
  pop.style.top = '0px';
  spFitSelect(sel);
  const r = sel.getBoundingClientRect();
  pop.style.minWidth = Math.round(r.width) + 'px';
  /* 弹层行高跟控件走: QML 模式行高 26(2956) / 动作大类行高 30(3074、3178)。
     不按控件高度选行高的话, 高的下拉会弹出矮行, 看着"贴不到一起"。 */
  pop.dataset.tall = r.height >= 30 ? '1' : '0';
  const pw = pop.offsetWidth, ph = pop.offsetHeight;
  let left = r.left;
  if (left + pw > window.innerWidth - SP_EDGE) left = window.innerWidth - SP_EDGE - pw;
  if (left < SP_EDGE) left = SP_EDGE;
  let top = r.bottom + 4;                                   // QML: y = height + 4
  if (top + ph > window.innerHeight - SP_EDGE && r.top - 4 - ph > SP_EDGE) {
    top = r.top - 4 - ph;                                   // 下方放不下就翻到上方
  }
  pop.style.left = Math.round(left) + 'px';
  pop.style.top = Math.round(top) + 'px';
  /* 位置定好后重绘一次: 普通下拉显示当前项提示气泡, 带二级菜单的下拉展开二级菜单 */
  spPaintHl();
}

/* 12-19: 选项说明气泡 —— 悬停/键盘高亮带 data-tip 的选项时显示在弹层右侧
   (右侧放不下则自动翻到左侧，垂直跟随高亮项并收敛在视口内)。
   12-20: 按选项所在弹层(#selPopup / #selPopupSub)定位, 二级菜单项的气泡显示在二级菜单右侧。 */
function spTipEl() {
  let t = document.getElementById('selPopupTip');
  if (!t) {
    t = document.createElement('div');
    t.className = 'sel-tip';
    t.id = 'selPopupTip';
    t.setAttribute('role', 'tooltip');
    document.body.appendChild(t);
  }
  return t;
}
function spHideTip() {
  const t = document.getElementById('selPopupTip');
  if (t) t.classList.remove('show');
}
function spShowTip(opt) {
  const tipText = opt && opt.dataset ? (opt.dataset.optTip || '') : '';
  if (!tipText) { spHideTip(); return; }
  const panel = (opt.parentNode && opt.parentNode.classList && opt.parentNode.classList.contains('sel-pop'))
    ? opt.parentNode : document.getElementById('selPopup');
  const tip = spTipEl();
  tip.textContent = tipText;
  tip.classList.add('show');
  const pr = (panel || opt).getBoundingClientRect();
  const or = opt.getBoundingClientRect();
  const tw = tip.offsetWidth, th = tip.offsetHeight;
  const gap = 8, edge = 8;
  let left = pr.right + gap;
  if (left + tw > window.innerWidth - edge) left = pr.left - tw - gap;
  if (left < edge) left = Math.min(window.innerWidth - edge - tw, pr.left);
  let top = or.top + (or.height - th) / 2;
  top = Math.max(edge, Math.min(window.innerHeight - edge - th, top));
  tip.style.left = Math.max(edge, Math.round(left)) + 'px';
  tip.style.top = Math.round(top) + 'px';
}
function spPaintHl() {
  const pop = document.getElementById('selPopup');
  if (!pop || !_spSel) return;
  [...pop.children].forEach((el, i) => {
    el.classList.toggle('hl', i === _spHl);
  });
  const cur = pop.children[_spHl];
  if (cur && cur.scrollIntoView) cur.scrollIntoView({ block: 'nearest' });
  if (!pop.classList.contains('show')) return;
  if (spSubSrc(_spSel)) {
    /* 12-20: 带二级菜单的下拉 —— 右侧展示二级菜单, 不再弹提示气泡(目录已被二级菜单占用) */
    spHideTip();
    spSubShow(_spSel, _spHl);
  } else {
    spShowTip(cur);
  }
}
function spClose() {
  const pop = document.getElementById('selPopup');
  if (pop) pop.classList.remove('show');
  spHideTip();
  spSubHide();
  _spSel = null;
  _spHl = -1;
}
function spCommit(i) {
  const sel = _spSel;
  if (!sel) return;
  const opt = sel.options[i];
  if (!opt || opt.disabled) return;
  /* 先收起再派发 change。
     顺序有讲究: change 会触发 setModeValue -> renderKeys -> renderModal, 把弹窗 DOM
     整个换掉; 若此时弹层还开着, 它就会指向一个已被销毁的 select。先收最干净,
     也保证 handler 万一抛错时弹层不会留在屏幕上。
     sel 已经拿在手里, spClose 把 _spSel 置空不影响下面这一句。 */
  spClose();
  sel.selectedIndex = i;
  spFitSelect(sel);
  sel.dispatchEvent(new Event('change', { bubbles: true }));
}
/* 12-20: 二级菜单选中 —— 一次提交「蓝牙模式 + HID」。
   优先走 applyBtHidSelection(00-original.js): 原子更新且不产生中间"自动切换"提示;
   兜底(理论上不会走到): 依次回写父下拉与数据源下拉并派发 change, 与旧行为一致。 */
function spCommitSub(si) {
  const sel = _spSel;
  const item = _spSubItems[si];
  const pi = _spSubFor;
  if (!sel || !item || pi < 0 || !sel.options[pi]) return;
  const btVal = parseInt(sel.options[pi].value, 10);
  const src = spSubSrc(sel);
  spClose();
  if (typeof applyBtHidSelection === 'function') {
    applyBtHidSelection(btVal, item.value);
    return;
  }
  if (sel.selectedIndex !== pi) {
    sel.selectedIndex = pi;
    sel.dispatchEvent(new Event('change', { bubbles: true }));
  }
  if (src) {
    src.selectedIndex = item.vi;
    src.dispatchEvent(new Event('change', { bubbles: true }));
  }
}
/* 鼠标: 拦截原生弹层。用 mousedown 而非 click —— Chrome/Edge/Firefox 都是在
   mousedown 阶段展开系统下拉, preventDefault 才能拦住, click 阶段已经晚了。
   12-21: 新版 Chromium 在部分环境(Windows/触摸板/WebView)下指针按下阶段就弹原生
   下拉, 仅拦 mousedown 拦不住 → 再在 pointerdown 捕获阶段拦一次, 并用 _spPtrHandled
   防 pointerdown 与随后的 mousedown 重复触发关闭。 */
let _spPtrHandled = null;
/* 12-21: select 已设 pointer-events:none, 事件目标不再是 select 本身, 改用坐标命中可见 select */
function spSelectAtPoint(x, y) {
  const list = document.querySelectorAll('select');
  for (let i = 0; i < list.length; i++) {
    const s = list[i];
    const r = s.getBoundingClientRect();
    if (r.width <= 0 || r.height <= 0) continue;
    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) return s;
  }
  return null;
}
/* 12-21: 点击 <label for="xxx"> 文字等同点击对应下拉（与点控件本体完全一致），
   直接在 pointerdown/mousedown 命中 label, 不依赖浏览器是否派发 click。 */
function spSelFromLabel(t) {
  const lb = t && t.closest ? t.closest('label[for]') : null;
  if (!lb) return null;
  const sel = document.getElementById(lb.getAttribute('for') || lb.htmlFor || '');
  return (sel && sel.tagName === 'SELECT') ? sel : null;
}
document.addEventListener('pointerdown', (e) => {
  if (e.button !== undefined && e.button !== 0) return;
  const t = e.target;
  if (t && t.closest && t.closest('.sel-pop')) return;    // 点自绘弹层内部不按坐标误命中底层 select
  const sel = spSelFromLabel(t) || (t && t.closest && t.closest('select')) || spSelectAtPoint(e.clientX, e.clientY);
  if (!sel || sel.disabled) return;
  e.preventDefault();
  _spPtrHandled = sel;
  if (spIsOpen(sel)) spClose(); else spOpen(sel);
}, true);
document.addEventListener('mousedown', (e) => {
  const t = e.target;
  /* 弹层内部点击不做坐标命中(下面 .sel-opt 分支负责提交), 但绝不能提前 return 把选项点击吞掉 */
  const inPop = t && t.closest && t.closest('.sel-pop');
  const sel = inPop ? null : (spSelFromLabel(t) || (t && t.closest && t.closest('select')) || spSelectAtPoint(e.clientX, e.clientY));
  if (sel) {
    if (sel.disabled) return;
    e.preventDefault();                      // 挡住系统弹层(同时会挡掉聚焦, 无妨)
    if (_spPtrHandled === sel) { _spPtrHandled = null; return; }   // pointerdown 已处理, 防重复切换
    if (spIsOpen(sel)) spClose(); else spOpen(sel);
    return;
  }
  if (!t || !t.closest) return;
  const opt = t.closest('.sel-opt');
  if (opt) {
    e.preventDefault();
    if (opt.parentNode && opt.parentNode.id === 'selPopupSub') {
      if (_spSel) spCommitSub(Number(opt.dataset.si));
      return;
    }
    spCommit(Number(opt.dataset.i));
    return;
  }
  if (t.closest('#selPopupSub')) { e.preventDefault(); return; }   // 点在二级菜单内边距上: 不收起
  if (t.closest('#selPopup')) { e.preventDefault(); return; }      // 点在主弹层内边距上: 不收起
  if (_spSel) spClose();                     // 点其它任何地方都收起
}, true);
/* 悬停: 同步键盘高亮位 + 二级菜单/提示气泡。
   12-20: 父选项悬停 → 展开/刷新其二级菜单; 二级菜单项悬停 → 显示该项说明气泡。
   注意: 鼠标从父选项移向右侧二级菜单会经过 4px 间隙(事件目标是 body), 这里对"非选项"
   只隐藏气泡、不收起二级菜单, 否则菜单在鼠标跨过间隙时就消失, 根本点不到。 */
document.addEventListener('mousemove', (e) => {
  if (!_spSel || !e.target || !e.target.closest) return;
  const opt = e.target.closest('.sel-opt');
  if (!opt || !opt.parentNode) { spHideTip(); return; }
  if (opt.parentNode.id === 'selPopupSub') {
    if (_spSubIn) { _spSubIn = false; _spSubHl = -1; spSubPaint(); }
    spShowTip(opt);
    return;
  }
  if (opt.parentNode.id !== 'selPopup') { spHideTip(); return; }
  const i = Number(opt.dataset.i);
  if (i !== _spHl || _spSubIn) {
    _spHl = i;
    spPaintHl();
  } else if (spSubSrc(_spSel)) {
    spHideTip();
    if (_spSubFor !== i) spSubShow(_spSel, i);
  } else {
    spShowTip(opt);
  }
}, true);

/* 键盘: 原生 select 的键盘行为会直接改值并回车提交, 与我们自绘弹层冲突, 故全部接管。
   捕获阶段 + stopPropagation: Esc 必须只关弹层, 不能顺带把整个编辑弹窗关掉
   (closeEditor 也在 document 上监听 Escape)。 */
document.addEventListener('keydown', (e) => {
  const sel = _spSel;
  const onSelect = e.target && e.target.tagName === 'SELECT';
  if (!sel && !onSelect) return;
  const target = sel || e.target;
  if (onSelect && !sel) {
    if (['ArrowDown', 'ArrowUp', ' ', 'Enter'].includes(e.key)) {
      e.preventDefault(); e.stopPropagation();
      spOpen(target);
      return;
    }
    return;
  }
  /* 12-20: 键盘光标在二级菜单内(方向键选项, Enter 选定蓝牙+HID, ←/Esc 退回父级) */
  if (_spSubIn && _spSubItems.length) {
    switch (e.key) {
      case 'Escape':
      case 'ArrowLeft':
        e.preventDefault(); e.stopPropagation();
        _spSubIn = false; _spSubHl = -1; spSubPaint(); spSubTip(); break;
      case 'ArrowDown':
        e.preventDefault(); e.stopPropagation();
        _spSubHl = Math.min(_spSubHl + 1, _spSubItems.length - 1); spSubPaint(); spSubTip(); break;
      case 'ArrowUp':
        e.preventDefault(); e.stopPropagation();
        _spSubHl = Math.max(_spSubHl - 1, 0); spSubPaint(); spSubTip(); break;
      case 'Home':
        e.preventDefault(); e.stopPropagation(); _spSubHl = 0; spSubPaint(); spSubTip(); break;
      case 'End':
        e.preventDefault(); e.stopPropagation(); _spSubHl = _spSubItems.length - 1; spSubPaint(); spSubTip(); break;
      case 'Enter':
      case ' ':
        e.preventDefault(); e.stopPropagation(); spCommitSub(_spSubHl); break;
      case 'Tab':
        spClose(); break;                      // 不拦截, 让焦点正常走
      default: break;
    }
    return;
  }
  switch (e.key) {
    case 'Escape':
      e.preventDefault(); e.stopPropagation(); spClose(); break;
    case 'ArrowDown':
      e.preventDefault(); e.stopPropagation();
      _spHl = Math.min(_spHl + 1, target.options.length - 1); spPaintHl(); break;
    case 'ArrowUp':
      e.preventDefault(); e.stopPropagation();
      _spHl = Math.max(_spHl - 1, 0); spPaintHl(); break;
    case 'Home':
      e.preventDefault(); e.stopPropagation(); _spHl = 0; spPaintHl(); break;
    case 'End':
      e.preventDefault(); e.stopPropagation(); _spHl = target.options.length - 1; spPaintHl(); break;
    case 'ArrowRight':
      if (_spSubItems.length) {               // 12-20: 进入右侧二级菜单
        e.preventDefault(); e.stopPropagation();
        spSubEnter();
      }
      break;
    case 'Enter':
    case ' ':
      e.preventDefault(); e.stopPropagation(); spCommit(_spHl); break;
    case 'Tab':
      spClose(); break;                      // 不拦截, 让焦点正常走
    default: break;
  }
}, true);

/* 滚动/缩放后弹层会与控件错位(弹层是 fixed 定位, 不随容器滚)。直接收起最稳。
   滚动不冒泡, 但捕获阶段能在 document 上收到。 */
/* 12-21: 点击 <label for="xxx"> 文字——按下阶段已经打开自绘弹层, 这里只阻止浏览器默认的
   原生 select 激活, 不再重复切换开关。 */
document.addEventListener('click', (e) => {
  const sel = spSelFromLabel(e.target);
  if (sel) e.preventDefault();
}, true);

window.addEventListener('scroll', () => { if (_spSel) spClose(); }, true);
window.addEventListener('resize', () => { if (_spSel) spClose(); });
window.addEventListener('load', () => {
  spFitAll();
  /* 字体异步就绪后再测一次，避免宽度偏窄/偏宽 */
  if (document.fonts && document.fonts.ready) document.fonts.ready.then(spFitAll);
});
document.addEventListener('change', (e) => {
  if (e.target && e.target.matches && e.target.matches('select[data-autowidth]')) spFitSelect(e.target);
}, true);
/* 程序化回写(连上设备/切槽/更新模式)不会触发 change: 监听 option 文本变化 + 定时兜底 */
new MutationObserver(() => spFitAll()).observe(document.documentElement, { subtree: true, childList: true, characterData: true });
setTimeout(spFitAll, 300);