'use strict';

/* =====================================================================
 * Single-file offline STM32 DfuSe WebUSB flasher - page core
 *   - loads the inline base64 wasm (core.c) and exposes W
 *   - firmware loading / Intel HEX / raw BIN via wasm
 *   - DfuSe memory map + erase/write plan rendering
 *   - no USB calls here (see app_flash.js)
 * ===================================================================== */

const $ = (sel) => document.querySelector(sel);
const EMPTY = new Uint8Array(0);

const STATE_NAMES = {
  0: 'appIDLE', 1: 'appDETACH', 2: 'dfuIDLE', 3: 'dfuDOWNLOAD_SYNC', 4: 'dfuDNBUSY',
  5: 'dfuDOWNLOAD_IDLE', 6: 'dfuMANIFEST_SYNC', 7: 'dfuMANIFEST',
  8: 'dfuMANIFEST_WAIT_RESET', 9: 'dfuUPLOAD_IDLE', 10: 'dfuERROR',
};
const stateName = (s) => STATE_NAMES[s] || ('state' + s);
const hex8 = (n) => (n >>> 0).toString(16).toUpperCase().padStart(8, '0');
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

const APP = {
  firmware: null,   // { name, kind, base, size, sp, reset, vecOk, sha }
  file: null,       // { name, bytes: Uint8Array } last picked file
  map: null,        // { desc, source, fallback, segments: [{start,end,sector,flags}] }
  plan: null,       // { erases:[], blocks, lastLen, size }
  planError: null,
  device: null,
  ifaceNumber: 0,
  connected: false,
  connectedAt: 0,
  busy: false,
};

let WASM_BYTES = null;
let W = null;

function mem() { return new Uint8Array(W.memory.buffer); }

function wasmErr() {
  const p = W.get_error_ptr() >>> 0;
  const n = W.get_error_len() >>> 0;
  return new TextDecoder().decode(mem().subarray(p, p + n)) || 'unknown wasm error';
}

/* ------------------------------ logging ------------------------------ */

function log(msg, kind = 'info') {
  const box = $('#log');
  if (!box) return;
  const empty = $('#log-empty');
  if (empty) empty.hidden = true;
  const d = new Date();
  const ts = d.toLocaleTimeString('zh-CN', { hour12: false }) + '.' + String(d.getMilliseconds()).padStart(3, '0');
  const line = document.createElement('div');
  line.className = 'log-line ' + kind;
  const t = document.createElement('span');
  t.className = 'ts';
  t.textContent = ts;
  const m = document.createElement('span');
  m.className = 'msg';
  m.textContent = msg;
  line.append(t, m);
  box.appendChild(line);
  while (box.childElementCount > 3000) box.removeChild(box.firstElementChild);
  box.scrollTop = box.scrollHeight;
}

function clearLog() {
  const box = $('#log');
  if (box) box.replaceChildren();
  const empty = $('#log-empty');
  if (empty) empty.hidden = false;
}

function setProgress(frac, text) {
  const f = Math.max(0, Math.min(1, frac));
  const fill = $('#progress-fill');
  if (fill) fill.style.width = (f * 100).toFixed(1) + '%';
  if (text !== undefined) {
    const el = $('#progress-text');
    if (el) el.textContent = text;
  }
}

function setStatePill(text, cls = 'pill-muted') {
  const el = $('#state-pill');
  if (!el) return;
  el.textContent = text;
  el.className = 'pill ' + cls;
}

function showFwAlert(msg) {
  const el = $('#fw-alert');
  if (!el) return;
  if (!msg) { el.hidden = true; el.textContent = ''; return; }
  el.textContent = msg;
  el.hidden = false;
}

/* --------------------------- wasm bootstrap --------------------------- */

function parseBase(text) {
  let s = String(text || '').trim().replace(/[_\s]/g, '');
  if (!s) return null;
  let v;
  if (/^0x[0-9a-f]+$/i.test(s)) v = parseInt(s.slice(2), 16);
  else if (/^[0-9a-f]{8}$/i.test(s)) v = parseInt(s, 16);
  else if (/^\d+$/.test(s)) v = parseInt(s, 10);
  else if (/^[0-9a-f]{1,8}$/i.test(s)) v = parseInt(s, 16);
  else return null;
  if (!Number.isFinite(v) || v < 0 || v > 0xFFFFFFFF) return null;
  return v >>> 0;
}

function readSegments() {
  const n = W.get_segment_count() >>> 0;
  const out = [];
  for (let i = 0; i < n; i++) {
    out.push({
      start: W.get_segment_start(i) >>> 0,
      end: W.get_segment_end(i) >>> 0,
      sector: W.get_segment_sector_size(i) >>> 0,
      flags: W.get_segment_flags(i) >>> 0,
    });
  }
  return out;
}

const F411_DESC = '@Internal Flash   /0x08000000/04*016Kg,01*064Kg,03*128Kg';

function applyFallbackMap() {
  const enc = new TextEncoder().encode(F411_DESC);
  mem().set(enc, W.get_text_ptr() >>> 0);
  let segs;
  if (W.set_memory_map(enc.length) === 0) {
    segs = readSegments();
  } else {
    W.use_f411_map();
    segs = readSegments();
  }
  APP.map = {
    desc: F411_DESC,
    source: 'STM32F411 默认扇区表（设备未提供描述符）',
    fallback: true,
    segments: segs,
  };
}

/* Try a DfuSe descriptor string; accept only maps containing internal flash. */
function applyMapDesc(desc) {
  if (!desc || !desc.startsWith('@')) return false;
  const enc = new TextEncoder().encode(desc);
  if (!enc.length || enc.length >= (W.get_text_cap() >>> 0)) return false;
  mem().set(enc, W.get_text_ptr() >>> 0);
  if (W.set_memory_map(enc.length) !== 0) return false;
  const segs = readSegments();
  if (!segs.some((s) => s.start <= 0x08000000 && 0x08000000 < s.end)) return false;
  APP.map = { desc, source: '设备 DfuSe 描述符（alternate setting name）', fallback: false, segments: segs };
  return true;
}

async function initWasm() {
  const b64 = ($('#wasm-b64').textContent || '').replace(/\s+/g, '');
  const bin = atob(b64);
  const bytes = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
  WASM_BYTES = bytes;
  const mod = await WebAssembly.compile(bytes);
  const inst = await WebAssembly.instantiate(mod, {});
  W = inst.exports;
  for (const name of ['load_hex', 'load_bin', 'build_erase_plan', 'status_classify', 'verify_block', 'get_image_ptr']) {
    if (typeof W[name] !== 'function') throw new Error('WASM export missing: ' + name);
  }
  applyFallbackMap();
  const imports = WebAssembly.Module.imports(mod).length;
  const exportsN = WebAssembly.Module.exports(mod).length;
  const badge = $('#core-info');
  badge.textContent = `WASM ${bytes.length} B · ${exportsN} exports · ${imports} imports`;
  badge.className = 'pill ' + (imports === 0 ? 'pill-ok' : 'pill-warn');
  renderMemMap();
  renderFirmware();
  rebuildPlan();
}

/* --------------------------- firmware load --------------------------- */

async function handleFile(file) {
  if (!file || APP.busy) return;
  try {
    const buf = await file.arrayBuffer();
    APP.file = { name: file.name, bytes: new Uint8Array(buf) };
    await parseFirmware();
  } catch (err) {
    showFwAlert('读取文件失败: ' + (err && err.message ? err.message : err));
    log('读取文件失败: ' + (err && err.message ? err.message : err), 'error');
  }
}

async function parseFirmware() {
  if (!W || !APP.file) return;
  const { name, bytes } = APP.file;
  showFwAlert('');
  const fail = (msg) => {
    APP.firmware = null;
    APP.plan = null;
    APP.planError = null;
    showFwAlert(msg);
    log(`固件解析失败 (${name}): ${msg}`, 'error');
    renderFirmware();
    renderPlan();
    updateControls();
  };

  if (!bytes.length) return fail('文件为空');
  if (bytes.length > (W.get_input_cap() >>> 0)) {
    return fail(`文件 ${bytes.length} 字节，超过解析缓冲区上限 ${W.get_input_cap()} 字节`);
  }
  if (/\.dfu$/i.test(name)) return fail('不支持 .dfu 容器；请使用 .hex，或带正确起始地址的 raw .bin');

  let lead = 0;
  for (let i = 0; i < Math.min(bytes.length, 64); i++) {
    const c = bytes[i];
    if (c !== 0x20 && c !== 0x09 && c !== 0x0a && c !== 0x0d) { lead = c; break; }
  }
  const isHex = /\.hex$/i.test(name) || lead === 0x3a; // ':'

  const inPtr = W.get_input_ptr() >>> 0;
  mem().set(bytes, inPtr);

  let rc;
  if (isHex) {
    rc = W.load_hex(bytes.length);
  } else {
    const base = parseBase($('#base-input').value);
    if (base === null) return fail('BIN 起始地址无效；示例 0x08000000（FULL.bin）或 0x08020000（All-In-One_V5.bin）');
    rc = W.load_bin(bytes.length, base);
  }
  if (rc !== 0) return fail('解析失败: ' + wasmErr());

  const base = W.get_image_base() >>> 0;
  const size = W.get_image_size() >>> 0;
  const ptr = W.get_image_ptr() >>> 0;
  const image = mem().slice(ptr, ptr + size);
  const dv = new DataView(image.buffer, image.byteOffset, image.byteLength);
  const sp = size >= 4 ? dv.getUint32(0, true) : 0;
  const reset = size >= 8 ? dv.getUint32(4, true) : 0;
  const vecOk = size >= 8 &&
    sp >= 0x20000000 && sp <= 0x20020000 &&
    (reset & 1) === 1 && reset >= base && reset < base + size;

  let sha = '';
  try {
    if (window.crypto && crypto.subtle) {
      const digest = await crypto.subtle.digest('SHA-256', image);
      sha = Array.from(new Uint8Array(digest)).map((b) => b.toString(16).padStart(2, '0')).join('');
    }
  } catch (_) { /* non-secure context or unsupported */ }

  APP.firmware = { name, kind: isHex ? 'Intel HEX' : 'Raw BIN', base, size, sp, reset, vecOk, sha };
  APP.plan = null;
  APP.planError = null;
  log(`已加载 ${name}：${isHex ? 'Intel HEX' : 'Raw BIN'} → 0x${hex8(base)}..0x${hex8(base + size - 1)}，${size} 字节`, 'ok');
  if (!vecOk) log('警告：向量表看起来不像有效的 STM32 固件（SP 或 Reset 不在预期范围）。', 'warn');

  rebuildPlan();
  renderFirmware();
}

/* ------------------------------ planning ------------------------------ */

function rebuildPlan() {
  APP.plan = null;
  APP.planError = null;
  if (APP.firmware) {
    if (!APP.map) applyFallbackMap();
    if (W.build_erase_plan() !== 0) {
      APP.planError = wasmErr();
      log('擦写规划失败: ' + APP.planError, 'error');
    } else {
      const n = W.get_erase_count() >>> 0;
      const erases = [];
      for (let i = 0; i < n; i++) erases.push(W.get_erase_addr(i) >>> 0);
      const blocks = W.get_block_count() >>> 0;
      APP.plan = { erases, blocks, lastLen: W.get_block_len(blocks - 1) >>> 0, size: W.get_image_size() >>> 0 };
    }
  }
  renderPlan();
  updateControls();
}

/* ------------------------------ rendering ------------------------------ */

function renderFirmware() {
  const fw = APP.firmware;
  $('#fw-empty').hidden = !!fw;
  $('#fw-info').hidden = !fw;
  $('#base-input').disabled = APP.busy || !!(fw && fw.kind === 'Intel HEX');
  if (!fw) return;

  $('#fw-name').textContent = fw.name;
  $('#fw-kind').textContent = fw.kind;
  $('#fw-range').textContent = `0x${hex8(fw.base)} – 0x${hex8(fw.base + fw.size - 1)}`;
  $('#fw-size').textContent = `${fw.size} 字节 (0x${(fw.size >>> 0).toString(16).toUpperCase()})`;
  const vec = $('#fw-vector');
  vec.textContent = `SP=0x${hex8(fw.sp)}  Reset=0x${hex8(fw.reset)}`;
  const badge = document.createElement('span');
  badge.className = 'badge ' + (fw.vecOk ? 'badge-ok' : 'badge-warn');
  badge.textContent = fw.vecOk ? '向量表正常' : '向量表异常';
  vec.appendChild(badge);
  $('#fw-sha').textContent = fw.sha || '—（需要 HTTPS 或 localhost 安全上下文）';

  const warn = $('#fw-warn');
  if (fw.vecOk) { warn.hidden = true; warn.textContent = ''; }
  else {
    warn.hidden = false;
    warn.textContent = fw.size < 8
      ? '文件小于 8 字节，无法读取中断向量表；请确认选择的是完整固件。'
      : '向量表检查未通过：SP 应在 0x20000000–0x20020000，Reset 应为范围内且 Thumb 位为 1 的地址。仍可继续烧录，但请确认固件与设备匹配。';
  }
}

function renderMemMap() {
  const root = $('#mem-map');
  if (!root) return;
  root.replaceChildren();
  if (!APP.map) {
    const d = document.createElement('div');
    d.className = 'empty';
    d.textContent = '尚未加载内存映射';
    root.appendChild(d);
    return;
  }
  const meta = document.createElement('div');
  meta.className = 'map-meta';
  meta.textContent = '来源：' + APP.map.source;
  root.appendChild(meta);
  const desc = document.createElement('code');
  desc.className = 'map-desc';
  desc.textContent = APP.map.desc;
  root.appendChild(desc);

  const tbl = document.createElement('table');
  tbl.className = 'tbl';
  const thead = document.createElement('thead');
  const hr = document.createElement('tr');
  for (const h of ['地址范围', '扇区大小', '数量', '属性']) {
    const th = document.createElement('th');
    th.textContent = h;
    hr.appendChild(th);
  }
  thead.appendChild(hr);
  tbl.appendChild(thead);
  const tb = document.createElement('tbody');
  for (const s of APP.map.segments) {
    const tr = document.createElement('tr');
    const props = (s.flags & 1 ? 'R' : '-') + (s.flags & 2 ? 'E' : '-') + (s.flags & 4 ? 'W' : '-');
    const sizeTxt = s.sector >= 0x10000 && s.sector % 1024 === 0 ? `${s.sector / 1024} KiB` : `${s.sector} B`;
    const cells = [
      `0x${hex8(s.start)} – 0x${hex8(s.end - 1)}`,
      sizeTxt,
      String(Math.round((s.end - s.start) / s.sector)),
      props,
    ];
    for (const c of cells) {
      const td = document.createElement('td');
      td.textContent = c;
      tr.appendChild(td);
    }
    tb.appendChild(tr);
  }
  tbl.appendChild(tb);
  root.appendChild(tbl);
}

function renderPlan() {
  const box = $('#plan-box');
  if (!box) return;
  box.replaceChildren();
  if (!APP.firmware) {
    const d = document.createElement('div');
    d.className = 'muted';
    d.textContent = '加载固件后显示擦除与写入计划。';
    box.appendChild(d);
    return;
  }
  if (APP.planError) {
    const d = document.createElement('div');
    d.className = 'alert alert-error';
    d.style.marginTop = '0';
    d.textContent = '规划失败: ' + APP.planError;
    box.appendChild(d);
    return;
  }
  const p = APP.plan;
  if (!p) return;
  const eraseAll = $('#opt-eraseall') && $('#opt-eraseall').checked;

  const sum = document.createElement('div');
  sum.className = 'plan-summary';
  if (eraseAll) {
    sum.innerHTML = `整片擦除：<b>MASS_ERASE</b>（命令 <b>41</b>） · 写入 <b>${p.blocks}</b> 块 × 2048 B（末块 ${p.lastLen} B） · 校验 <b>${p.blocks}</b> 块`;
  } else {
    sum.innerHTML = `擦除 <b>${p.erases.length}</b> 个扇区 · 写入 <b>${p.blocks}</b> 块 × 2048 B（末块 ${p.lastLen} B） · 回读 <b>${p.blocks}</b> 块`;
  }
  box.appendChild(sum);

  const chips = document.createElement('div');
  chips.className = 'chips';
  for (const a of p.erases) {
    const c = document.createElement('span');
    c.className = 'chip' + (eraseAll ? ' muted' : '');
    c.textContent = '0x' + hex8(a);
    chips.appendChild(c);
  }
  box.appendChild(chips);

  if (eraseAll) {
    const note = document.createElement('div');
    note.className = 'plan-note';
    note.textContent = '整片擦除已启用：将发送单字节 41 命令，上面列出的扇区不会被逐个擦除。';
    box.appendChild(note);
  } else if (p.erases.length > 1) {
    const note = document.createElement('div');
    note.className = 'plan-note';
    note.style.color = 'var(--muted)';
    note.textContent = '擦除范围按 DfuSe 内存映射的扇区边界对齐（与 code4fukui/webdfu 的 erase() 一致）。';
    box.appendChild(note);
  }
}

function renderDevice() {
  $('#device-empty').hidden = APP.connected;
  $('#device-info').hidden = !APP.connected;
  if (APP.connected && APP.device) {
    const d = APP.device;
    $('#dev-name').textContent = `${d.productName || 'STM32 DFU'} · ${d.vendorId.toString(16).padStart(4, '0')}:${d.productId.toString(16).padStart(4, '0')}`;
    $('#dev-serial').textContent = d.serialNumber || '—';
    $('#dev-map-source').textContent = APP.map ? APP.map.source : '—';
  }
  renderMemMap();
}

function updateControls() {
  const busy = APP.busy;
  const fw = APP.firmware;
  const hexLoaded = !!(fw && fw.kind === 'Intel HEX');
  $('#file-input').disabled = busy;
  $('#base-input').disabled = busy || hexLoaded;
  $('#dropzone').classList.toggle('disabled', busy);
  $('#connect-btn').disabled = busy || APP.connected;
  $('#disconnect-btn').disabled = busy;
  $('#disconnect-btn').hidden = !APP.connected;
  $('#selftest-btn').disabled = busy;
  for (const id of ['#opt-verify', '#opt-start', '#opt-eraseall', '#opt-verbose']) {
    const el = $(id);
    if (el) el.disabled = busy;
  }
  $('#flash-btn').disabled = busy || !fw || !APP.connected || !APP.plan || !!APP.planError;
}

/* ------------------------------ WASM self test ------------------------------ */

function ihexRecord(type, addr, data) {
  const bytes = [data.length, (addr >> 8) & 0xff, addr & 0xff, type, ...data];
  let sum = 0;
  for (const b of bytes) sum = (sum + b) & 0xff;
  bytes.push(((0x100 - sum) & 0xff));
  return ':' + bytes.map((b) => b.toString(16).toUpperCase().padStart(2, '0')).join('') + '\r\n';
}

async function runSelfTest() {
  if (APP.busy) return;
  log('WASM 核心自检开始（独立实例，不影响当前固件/设备状态）', 'step');
  try {
    const { instance } = await WebAssembly.instantiate(WASM_BYTES, {});
    const w = instance.exports;
    const m = () => new Uint8Array(w.memory.buffer);
    const textDec = new TextDecoder();
    const wErr = () => textDec.decode(m().subarray(w.get_error_ptr(), w.get_error_ptr() + w.get_error_len()));
    let pass = 0;
    let total = 0;
    const ok = (cond, label, detail) => {
      total++;
      if (cond) { pass++; return; }
      log('  ✗ ' + label + (detail ? ' — ' + detail : ''), 'error');
    };

    const desc = '@Internal Flash   /0x08000000/04*016Kg,01*064Kg,03*128Kg';
    const enc = new TextEncoder().encode(desc);
    m().set(enc, w.get_text_ptr());
    ok(w.set_memory_map(enc.length) === 0 && w.get_segment_count() === 3, '解析 DfuSe 描述符', wErr());
    ok(w.get_segment_sector_size(0) === 0x4000 && w.get_segment_sector_size(1) === 0x10000 && w.get_segment_sector_size(2) === 0x20000 &&
       w.get_segment_start(2) === 0x08020000 && w.get_segment_end(2) === 0x08080000, '扇区布局 16K/64K/128K');

    const payload = [];
    for (let i = 0; i < 64; i++) payload.push((i * 7 + 3) & 0xff);
    const hex = ihexRecord(4, 0, [0x08, 0x02]) + ihexRecord(0, 0, payload) + ihexRecord(1, 0, []);
    const hb = new TextEncoder().encode(hex);
    m().set(hb, w.get_input_ptr());
    ok(w.load_hex(hb.length) === 0 && w.get_image_base() === 0x08020000 && w.get_image_size() === 64, '解析 Intel HEX', wErr());
    ok(w.build_erase_plan() === 0 && w.get_erase_count() === 1 && w.get_erase_addr(0) === 0x08020000 && w.get_block_count() === 1, '扇区擦除计划', wErr());
    ok(w.get_block_addr(0) === 0x08020000 && w.get_block_len(0) === 64, '写入块规划');

    const cp = w.get_cmd_ptr() >>> 0;
    ok(w.cmd_set_address(0x08020000) === 5 && [0x21, 0, 0, 2, 8].every((b, i) => m()[cp + i] === b), 'SET_ADDRESS 命令帧');
    ok(w.cmd_erase_sector(0x08010000) === 5 && [0x41, 0, 0, 1, 8].every((b, i) => m()[cp + i] === b), 'ERASE_SECTOR 命令帧');
    ok(w.cmd_erase_mass() === 1 && m()[cp] === 0x41, 'MASS_ERASE 命令帧');

    const ptr = w.get_image_ptr() >>> 0;
    const io = w.get_io_ptr() >>> 0;
    m().set(m().slice(ptr, ptr + 64), io);
    ok(w.verify_block(0, 64) === 0, '回读校验：一致');
    m()[io + 5] ^= 0xff;
    ok(w.verify_block(0, 64) === 6, '回读校验：检测出第 6 字节不一致');
    ok(w.verify_block(0, 63) === -1, '回读校验：拒绝短读');
    ok(w.status_classify(0, 2) === 0 && w.status_classify(0, 5) === 0 && w.status_classify(0, 6) === 0 && w.status_classify(0, 7) === 0 &&
       w.status_classify(0, 4) === 1 && w.status_classify(1, 2) === 2 && w.status_classify(0, 10) === 2, 'GETSTATUS 状态分类');

    ok(w.load_bin(4, 0x0807FFFE) !== 0, '越界 BIN 被拒绝', wErr());
    ok(w.use_f411_map() === 0 && w.get_segment_count() === 8, 'F411 备用扇区表');

    if (pass === total) log(`WASM 核心自检通过 (${pass}/${total})`, 'ok');
    else log(`WASM 核心自检失败 (${pass}/${total})`, 'error');
  } catch (err) {
    log('WASM 自检异常: ' + (err && err.message ? err.message : err), 'error');
  }
}
