'use strict';

/* =====================================================================
 * WebUSB transport + DfuSe flashing sequence
 *
 * Sequence (aligned with winusb_flasher.c and code4fukui/webdfu):
 *   ensureIdle (GETSTATUS / CLRSTATUS / ABORT)
 *   -> erase sectors from the wasm plan (or MASS_ERASE)
 *   -> for each <=2048-byte block: SET_ADDRESS, DNLOAD wValue=2, poll
 *   -> optional verify: ensureIdle, SET_ADDRESS base, ABORT, GETSTATUS,
 *      UPLOAD wValue=2.. and byte-exact compare in wasm
 *   -> optional start: ensureIdle, SET_ADDRESS base, zero-length DNLOAD
 *      wValue=0, one GETSTATUS
 *
 * WebUSB control requests use bmRequestType 0x21 (class/interface OUT)
 * and 0xA1 (class/interface IN), as decoded from WebUSB's requestType
 * "class" + recipient "interface".
 * ===================================================================== */

function verboseEnabled() {
  const el = $('#opt-verbose');
  return !!(el && el.checked);
}

function updateBrowserPill() {
  const el = $('#browser-pill');
  if (!el) return;
  if (location.protocol === 'file:') {
    el.textContent = '请用 http://localhost 打开（当前 file://）';
    el.className = 'pill pill-err';
    return;
  }
  if (!window.isSecureContext) {
    el.textContent = '需要 HTTPS 或 localhost';
    el.className = 'pill pill-err';
    return;
  }
  if (navigator.usb) {
    el.textContent = 'WebUSB 可用';
    el.className = 'pill pill-ok';
  } else {
    el.textContent = 'WebUSB 不可用 · 需桌面 Chromium';
    el.className = 'pill pill-err';
  }
}

async function connectDevice() {
  if (APP.busy) return;
  if (!navigator.usb) {
    log('当前环境没有 WebUSB：请使用桌面版 Chrome / Edge / Brave / Opera，并通过 HTTPS 或 http://localhost 打开页面。', 'error');
    return;
  }
  let device = null;
  try {
    log('请在弹出的浏览器设备列表中选择 STM32 BOOTLOADER (VID 0483 / PID DF11)...', 'info');
    device = await navigator.usb.requestDevice({ filters: [{ vendorId: 0x0483, productId: 0xdf11 }] });
    await openDevice(device);
  } catch (err) {
    const msg = err && err.message ? err.message : String(err);
    if (err && err.name === 'NotFoundError') {
      log('未选择设备（已取消，或没有匹配 0483:df11 的设备）。', 'warn');
    } else {
      log('连接失败: ' + msg, 'error');
      if (/claim|access|denied|security|not allowed|busy/i.test(msg + ' ' + (err && err.name || ''))) {
        log('提示：请关闭 dfu-util / STM32CubeProgrammer 等占用设备的程序；Windows 需要把 0483:df11 绑定到 WinUSB 驱动（可用 Zadig 或已安装的 libwdi WinUSB）。', 'warn');
      }
    }
    if (device) {
      if (APP.device === device) {
        APP.device = null;
        APP.connected = false;
        applyFallbackMap();
        renderDevice();
        rebuildPlan();
      }
      try { if (device.opened) await device.close(); } catch (_) { /* ignore */ }
    }
  }
}

async function openDevice(device) {
  if (device.opened) { try { await device.close(); } catch (_) { /* ignore */ } }
  log('正在打开 USB 设备…', 'info');
  await device.open();
  const cfgDesc = device.configuration
    ? ('configuration=' + device.configuration.configurationValue + '，interfaces=' + device.configuration.interfaces.length)
    : 'configuration=null';
  log('设备已打开：' + cfgDesc, 'info');

  let cfgValue = 1;
  if (device.configuration) cfgValue = device.configuration.configurationValue;
  else if (device.configurations && device.configurations.length) cfgValue = device.configurations[0].configurationValue;
  if (!device.configuration || device.configuration.configurationValue !== cfgValue) {
    log('选择 USB 配置 ' + cfgValue + '…', 'info');
    await device.selectConfiguration(cfgValue);
    log('USB 配置 ' + cfgValue + ' 已选中。', 'info');
  }

  const intf = device.configuration.interfaces.find((i) => i.interfaceNumber === 0) || device.configuration.interfaces[0];
  const intfNum = intf.interfaceNumber;
  log('认领接口 ' + intfNum + (intf.claimed ? '（已认领）…' : '…'), 'info');
  if (!intf.claimed) await device.claimInterface(intfNum);
  log('接口 ' + intfNum + ' 已认领。', 'ok');

  // The verified winusb_flasher.c never sends SET_INTERFACE: it just claims the
  // interface and talks to alternate 0, which is already active after
  // configuration.  Sending selectAlternateInterface(0) is redundant here and
  // on some STM32 ROM DFU + WinUSB setups it coincides with the device
  // re-enumerating.  Only switch if the current alternate is explicitly != 0.
  const intfNow = device.configuration.interfaces.find((i) => i.interfaceNumber === intfNum) || intf;
  const curAlt = intfNow.alternate ? intfNow.alternate.alternateSetting : 0;
  if (curAlt !== 0) {
    try {
      await device.selectAlternateInterface(intfNum, 0);
      log('接口 ' + intfNum + ' 已从 alternate ' + curAlt + ' 切换到 alternate 0。', 'info');
    } catch (err) {
      log('selectAlternateInterface(0) 警告: ' + (err && err.message ? err.message : err), 'warn');
    }
  } else {
    log('接口 ' + intfNum + ' 已处于 alternate 0，跳过 SET_INTERFACE。', 'info');
  }

  APP.device = device;
  APP.ifaceNumber = intfNum;
  APP.connected = true;

  // Collect DfuSe memory map descriptors only from the WebUSB alternate
  // interface names that the browser already parsed.  Do NOT manually probe
  // string descriptors 1..12 with standard GET_DESCRIPTOR requests here:
  // on STM32 ROM DFU + Chrome/Windows the alternate names often come back
  // empty, an unsupported string index STALLs the control endpoint, and that
  // sets the DFU state machine to dfuERROR (bStatus=0x0A, bState=10) - or can
  // even coincide with the device re-enumerating.  The F411 fallback table
  // matches the device exactly (4x16K + 1x64K + 3x128K) and is the same layout
  // the verified winusb_flasher uses.
  const candidates = [];
  for (const alt of (intfNow.alternates || [])) {
    if (alt.interfaceName && alt.interfaceName.startsWith('@')) candidates.push(alt.interfaceName);
  }

  let chosen = null;
  for (const c of [...new Set(candidates)]) {
    if (applyMapDesc(c)) { chosen = c; break; }
  }
  if (!chosen) {
    applyFallbackMap();
    log('WebUSB 未暴露 DfuSe 描述符（alternate 名称为空），使用 STM32F411 默认扇区表（4×16K + 1×64K + 3×128K，与 winusb_flasher 一致）。', 'info');
  } else {
    log('使用设备内存描述符: ' + chosen, 'info');
  }

  APP.connectedAt = Date.now();
  log('已连接: ' + (device.productName || 'STM32 DFU') + ' · 0483:df11 · 序列号 ' + (device.serialNumber || '—'), 'ok');
  renderDevice();
  rebuildPlan();
}

async function disconnectDevice() {
  if (APP.busy) return;
  const d = APP.device;
  APP.device = null;
  APP.connected = false;
  if (d) { try { await d.close(); } catch (_) { /* ignore */ } }
  applyFallbackMap();
  renderDevice();
  rebuildPlan();
  log('已断开设备，内存映射恢复为 STM32F411 默认表。', 'info');
}

function onUsbDisconnect(ev) {
  if (!APP.device || ev.device !== APP.device) return;
  APP.device = null;
  APP.connected = false;
  if (!APP.busy) {
    const after = APP.connectedAt ? ('（连接后约 ' + Math.max(0, Date.now() - APP.connectedAt) + ' ms）') : '';
    applyFallbackMap();
    renderDevice();
    rebuildPlan();
    log('USB 设备已断开' + after + '，内存映射恢复为 STM32F411 默认表。', 'warn');
  }
  // While busy, the pending transfer will reject and flash()'s finally
  // block refreshes the UI and restores the fallback map.
}

/* --------------------------- USB primitives --------------------------- */

async function ctrlOut(request, value, data) {
  if (!APP.device) throw new Error('USB 设备已断开');
  const res = await APP.device.controlTransferOut({
    requestType: 'class', recipient: 'interface', request, value, index: APP.ifaceNumber,
  }, data);
  if (res.status !== 'ok') throw new Error('controlTransferOut 状态 ' + res.status + ' (request=' + request + ', value=' + value + ')');
  return res.bytesWritten;
}

async function ctrlIn(request, value, length) {
  if (!APP.device) throw new Error('USB 设备已断开');
  const res = await APP.device.controlTransferIn({
    requestType: 'class', recipient: 'interface', request, value, index: APP.ifaceNumber,
  }, length);
  if (res.status !== 'ok' || !res.data) throw new Error('controlTransferIn 状态 ' + res.status + ' (request=' + request + ', value=' + value + ')');
  return res.data;
}

const DFU_DNLOAD = 1;
const DFU_UPLOAD = 2;
const DFU_GETSTATUS = 3;
const DFU_CLRSTATUS = 4;
const DFU_ABORT = 6;

async function getStatus() {
  const dv = await ctrlIn(DFU_GETSTATUS, 0, 6);
  if (dv.byteLength !== 6) throw new Error('GETSTATUS 返回 ' + dv.byteLength + ' 字节，预期 6');
  return {
    status: dv.getUint8(0),
    pollTimeout: dv.getUint8(1) | (dv.getUint8(2) << 8) | (dv.getUint8(3) << 16),
    state: dv.getUint8(4),
    iString: dv.getUint8(5),
  };
}

/* Mirror winusb_flasher ensure_idle(): 5 attempts of
 * GETSTATUS -> CLRSTATUS on dfuERROR, ABORT otherwise, return on dfuIDLE. */
async function ensureIdle() {
  let last = null;
  for (let attempt = 1; attempt <= 5; attempt++) {
    const st = await getStatus();
    last = st;
    if (verboseEnabled()) {
      log('  ensure_idle[' + attempt + ']: state=' + st.state + ' (' + stateName(st.state) + ') status=' + st.status + ' timeout=' + st.pollTimeout + 'ms', 'cmd');
    }
    if (st.state === 10) {
      await ctrlOut(DFU_CLRSTATUS, 0, EMPTY);
      continue;
    }
    if (st.state === 2) return st;
    await ctrlOut(DFU_ABORT, 0, EMPTY);
  }
  throw new Error('无法进入 dfuIDLE（最后 state=' + (last ? last.state : '?') + ' ' + stateName(last ? last.state : -1) + ', status=' + (last ? last.status : '?') + '）');
}

/* Poll GETSTATUS until wasm status_classify() says complete (0), throw on
 * error (2), sleep max(bwPollTimeout, 1) ms while busy (1). */
async function pollComplete(label, timeoutSec) {
  const deadline = performance.now() + timeoutSec * 1000;
  let polls = 0;
  for (;;) {
    const st = await getStatus();
    polls++;
    const cls = W.status_classify(st.status, st.state) >>> 0;
    if (cls === 0) {
      if (verboseEnabled()) log('  ' + label + ': 完成（' + polls + ' 次轮询, state=' + st.state + ' ' + stateName(st.state) + '）', 'cmd');
      return st;
    }
    if (cls === 2) {
      throw new Error(label + ': 设备错误 status=' + st.status + ' state=' + st.state + ' (' + stateName(st.state) + ')');
    }
    const now = performance.now();
    if (now >= deadline) {
      throw new Error(label + ': 超时（state=' + st.state + ' ' + stateName(st.state) + ', ' + polls + ' 次轮询）');
    }
    let wait = Math.max(st.pollTimeout || 0, 1);
    wait = Math.min(wait, Math.max(1, deadline - now));
    if (verboseEnabled()) log('  ' + label + ': busy state=' + st.state + '，等待 ' + wait + ' ms', 'cmd');
    await sleep(wait);
  }
}

/* Send a DfuSe special command (DNLOAD wValue=0) built by wasm, then poll. */
async function specialCommand(label, buildFn, timeoutSec = 90) {
  const len = buildFn() >>> 0;
  const ptr = W.get_cmd_ptr() >>> 0;
  const frame = mem().slice(ptr, ptr + len);
  if (verboseEnabled()) {
    log('→ ' + label + ': ' + Array.from(frame).map((b) => b.toString(16).padStart(2, '0')).join(' '), 'cmd');
  }
  await ctrlOut(DFU_DNLOAD, 0, frame);
  await pollComplete(label, timeoutSec);
}

/* --------------------------- readback verification --------------------------- */

async function verifyReadback(blockCount) {
  const base = W.get_image_base() >>> 0;
  log('回读校验: ensureIdle → SET_ADDRESS 0x' + hex8(base) + ' → ABORT', 'step');
  await ensureIdle();
  await specialCommand('SET_ADDRESS 0x' + hex8(base), () => W.cmd_set_address(base), 90);
  await ctrlOut(DFU_ABORT, 0, EMPTY);
  const st = await getStatus();
  if (verboseEnabled()) log('  校验前状态: state=' + st.state + ' (' + stateName(st.state) + ') status=' + st.status, 'cmd');
  if (st.state !== 2) await ensureIdle();

  const ioPtr = W.get_io_ptr() >>> 0;
  let done = 0;
  for (let i = 0; i < blockCount; i++) {
    const len = W.get_block_len(i) >>> 0;
    const wValue = 2 + i;
    if (wValue > 0xffff) throw new Error('块编号超出 DfuSe UPLOAD wValue 范围');
    const dv = await ctrlIn(DFU_UPLOAD, wValue, len);
    if (dv.byteLength !== len) {
      throw new Error('UPLOAD 第 ' + (i + 1) + ' 块返回 ' + dv.byteLength + ' 字节，预期 ' + len);
    }
    mem().set(new Uint8Array(dv.buffer, dv.byteOffset, dv.byteLength), ioPtr);
    const rc = W.verify_block(i, len) | 0;
    if (rc !== 0) {
      if (rc > 0) {
        throw new Error('回读不一致：偏移 0x' + hex8(base + i * 2048 + (rc - 1)) + '（第 ' + (i + 1) + ' 块第 ' + rc + ' 字节）');
      }
      throw new Error('回读校验内部错误 (code ' + rc + ')');
    }
    done += len;
    setProgress(0.86 + 0.12 * ((i + 1) / blockCount), '回读校验 ' + (i + 1) + '/' + blockCount + ' 块');
  }
  log('回读校验通过: ' + done + ' 字节与固件完全一致', 'ok');
  return done;
}

/* --------------------------- start / leave DFU --------------------------- */

async function startFirmware() {
  const base = W.get_image_base() >>> 0;
  log('启动固件: ensureIdle → SET_ADDRESS 0x' + hex8(base) + ' → 零长度 DNLOAD wValue=0', 'step');
  await ensureIdle();
  await specialCommand('SET_ADDRESS 0x' + hex8(base), () => W.cmd_set_address(base), 90);
  await ctrlOut(DFU_DNLOAD, 0, EMPTY);
  try {
    const st = await getStatus();
    log('启动完成: status=' + st.status + ' state=' + st.state + ' (' + stateName(st.state) + ')', 'ok');
  } catch (_) {
    log('设备已复位/断开（启动后的正常现象）', 'info');
  }
}

/* --------------------------- main flash flow --------------------------- */

async function flash() {
  if (APP.busy || !W) return;
  if (!APP.firmware || !APP.plan || !APP.connected || !APP.device) return;

  const fw = APP.firmware;
  const p = APP.plan;
  const eraseAll = $('#opt-eraseall').checked;
  const doVerify = $('#opt-verify').checked;
  const doStart = $('#opt-start').checked;

  APP.busy = true;
  updateControls();
  setProgress(0, '准备中…');
  setStatePill('准备', 'pill-info');
  log('===== 开始烧录 ' + fw.name + '（' + fw.size + ' 字节 @ 0x' + hex8(fw.base) + '）=====', 'step');

  try {
    setStatePill('进入 IDLE', 'pill-info');
    await ensureIdle();
    log('设备已处于 dfuIDLE', 'ok');

    if (eraseAll) {
      setStatePill('整片擦除', 'pill-info');
      log('整片擦除 (MASS_ERASE 0x41)...', 'step');
      setProgress(0.02, '整片擦除中…');
      await specialCommand('MASS_ERASE', () => W.cmd_erase_mass(), 120);
      setProgress(0.2, '整片擦除完成');
      log('整片擦除完成', 'ok');
    } else {
      const n = p.erases.length;
      setStatePill('擦除扇区', 'pill-info');
      log('擦除 ' + n + ' 个扇区...', 'step');
      for (let i = 0; i < n; i++) {
        const addr = p.erases[i] >>> 0;
        setProgress(0.02 + 0.18 * (i / n), '擦除扇区 ' + (i + 1) + '/' + n + ' (0x' + hex8(addr) + ')');
        await specialCommand('ERASE_PAGE 0x' + hex8(addr), () => W.cmd_erase_sector(addr), 90);
        log('  ✓ 擦除 0x' + hex8(addr) + '（' + (i + 1) + '/' + n + '）', 'ok');
      }
      setProgress(0.2, '擦除完成（' + n + ' 个扇区）');
      log('已擦除 ' + n + ' 个扇区', 'ok');
    }

    setStatePill('写入中', 'pill-info');
    const total = p.blocks;
    log('写入 ' + total + ' 块（2048 B/块，末块 ' + p.lastLen + ' B）...', 'step');
    for (let i = 0; i < total; i++) {
      const addr = W.get_block_addr(i) >>> 0;
      const len = W.get_block_len(i) >>> 0;
      const ptr = W.get_block_ptr(i) >>> 0;
      await specialCommand('SET_ADDRESS 0x' + hex8(addr), () => W.cmd_set_address(addr), 90);
      const chunk = mem().slice(ptr, ptr + len);
      await ctrlOut(DFU_DNLOAD, 2, chunk);
      await pollComplete('DNLOAD #' + (i + 1) + ' (0x' + hex8(addr) + ', ' + len + ' B)', 30);
      setProgress(0.2 + 0.65 * ((i + 1) / total), '写入 ' + (i + 1) + '/' + total + ' 块 · 0x' + hex8(addr) + ' · ' + len + ' B');
      if (verboseEnabled() || (i + 1) === total || (i % 16) === 0) {
        log('  写入 0x' + hex8(addr) + '..0x' + hex8(addr + len - 1) + '（' + (i + 1) + '/' + total + '）', 'cmd');
      }
    }
    log('写入完成: ' + fw.size + ' 字节', 'ok');

    if (doVerify) {
      setStatePill('回读校验', 'pill-info');
      setProgress(0.86, '回读校验中…');
      await verifyReadback(total);
      setProgress(0.98, '回读校验通过');
    } else {
      log('回读校验: 已跳过（等价于 --no-verify）', 'warn');
    }

    if (doStart) {
      setStatePill('启动固件', 'pill-info');
      setProgress(0.99, '启动固件…');
      await startFirmware();
    } else {
      log('启动固件: 已跳过（等价于 --no-start）', 'warn');
    }

    setProgress(1, '完成');
    setStatePill('完成', 'pill-ok');
    log('===== 全部完成：固件已写入并校验 =====', 'ok');
  } catch (err) {
    const msg = err && err.message ? err.message : String(err);
    log('烧录失败: ' + msg, 'error');
    if (err && err.name === 'NotFoundError') {
      log('设备已断开：可能已复位或退出 DFU。若固件没有运行，请重新进入 DFU 模式后再烧录。', 'warn');
    } else {
      log('提示：若出现 transfer error / stall（类似 dfu-util 的 LIBUSB_ERROR_PIPE），请让板子重新进入 ROM DFU 模式后重试；仍失败可改用已验证的 winusb_flasher.exe。', 'warn');
    }
    setStatePill('失败', 'pill-err');
    setProgress(0, '失败 — 见日志');
  } finally {
    APP.busy = false;
    if (!APP.connected) {
      applyFallbackMap();
      renderDevice();
      rebuildPlan();
    }
    updateControls();
  }
}

/* --------------------------- wiring / init --------------------------- */

function wireEvents() {
  const dz = $('#dropzone');
  const fi = $('#file-input');

  fi.addEventListener('change', async (e) => {
    const f = e.target.files && e.target.files[0];
    e.target.value = '';
    if (f) await handleFile(f);
  });

  dz.addEventListener('click', () => { if (!APP.busy) fi.click(); });
  dz.addEventListener('keydown', (e) => {
    if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); if (!APP.busy) fi.click(); }
  });
  for (const ev of ['dragenter', 'dragover']) {
    dz.addEventListener(ev, (e) => {
      e.preventDefault(); e.stopPropagation();
      if (!APP.busy) dz.classList.add('drag');
    });
  }
  for (const ev of ['dragleave', 'dragend']) {
    dz.addEventListener(ev, (e) => {
      e.preventDefault(); e.stopPropagation();
      dz.classList.remove('drag');
    });
  }
  dz.addEventListener('drop', async (e) => {
    e.preventDefault(); e.stopPropagation();
    dz.classList.remove('drag');
    const f = e.dataTransfer && e.dataTransfer.files && e.dataTransfer.files[0];
    if (f && !APP.busy) await handleFile(f);
  });
  window.addEventListener('dragover', (e) => e.preventDefault());
  window.addEventListener('drop', (e) => e.preventDefault());

  const baseInput = $('#base-input');
  baseInput.addEventListener('change', async () => {
    if (APP.busy || !APP.file) return;
    if (APP.firmware && APP.firmware.kind === 'Intel HEX') return;
    await parseFirmware();
  });
  baseInput.addEventListener('keydown', async (e) => {
    if (e.key === 'Enter') { e.preventDefault(); baseInput.blur(); baseInput.dispatchEvent(new Event('change')); }
  });

  $('#connect-btn').addEventListener('click', connectDevice);
  $('#disconnect-btn').addEventListener('click', disconnectDevice);
  $('#flash-btn').addEventListener('click', flash);
  $('#log-clear').addEventListener('click', clearLog);
  $('#selftest-btn').addEventListener('click', runSelfTest);
  $('#opt-eraseall').addEventListener('change', renderPlan);

  if (navigator.usb) navigator.usb.addEventListener('disconnect', onUsbDisconnect);
}

async function init() {
  updateBrowserPill();
  wireEvents();
  renderMemMap();
  renderPlan();
  renderFirmware();
  renderDevice();
  updateControls();
  try {
    await initWasm();
    log('页面就绪：WASM 核心已加载，0 个外部请求。', 'ok');
    if (location.protocol === 'file:') {
      log('警告：当前是 file:// 直接打开。WebUSB 在 file:// 下不稳定（可能出现连接后立即断开），请在项目目录运行 python -m http.server 8000，再打开 http://localhost:8000/web_flasher.html。', 'warn');
    }
    log('先加载 .hex / .bin，再点击「连接 STM32 DFU 设备」；不接设备可点「WASM 自检」。', 'info');
  } catch (err) {
    const badge = $('#core-info');
    badge.textContent = 'WASM 初始化失败';
    badge.className = 'pill pill-err';
    log('WASM 初始化失败: ' + (err && err.message ? err.message : err), 'error');
  }
}

if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', init);
else init();
