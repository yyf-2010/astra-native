"use strict";
const $ = id => document.getElementById(id);
const canvas = $("game"), ctx = canvas.getContext("2d", {alpha:false});
const token = document.querySelector('meta[name="astra-token"]').content;
async function post(path, body = {}, keepalive = false) {
  const response = await fetch("/api/" + path, {
    method:"POST", mode:"same-origin", redirect:"error", cache:"no-store",
    headers:{"Content-Type":"application/json", "X-Astra-Token":token},
    body:JSON.stringify(body), keepalive, signal:AbortSignal.timeout(3000)
  });
  if (!response.ok) throw new Error("HTTP " + response.status);
  return response;
}

function log(text, error = false) {
  const list = $("events");
  const follow = list.scrollHeight - list.scrollTop - list.clientHeight < 28;
  const row = document.createElement("div");
  row.textContent = text;
  if (error) row.className = "error";
  list.append(row);
  if (list.childElementCount > 200) list.firstChild.remove();
  if (follow) list.scrollTop = list.scrollHeight;
}

let state = {}, active = false, drawn = false, generation = 0, releasing = false;
let menu = false, pending = false, menuTimer, selected = 0, slotUntil = 0;
const locked = () => document.pointerLockElement === canvas;
const playing = () => active && drawn && !document.hidden && !$("keys").open;
const world = () => playing() && !menu && !pending;
const controls = ["inventory","camera","swap","map"];

function render() {
  $("start").disabled = !state.ready || releasing;
  $("start").hidden = !drawn && active;
  $("release").hidden = !active;
  $("cover").hidden = drawn;
  $("cacheHint").hidden = !state.cache_mib;
  if (state.cache_mib) $("cacheHint").textContent =
    `扩展缓存会在预览时额外占用最多 ${state.cache_mib} MiB 内存，停止预览后释放。`;
  $("message").disabled = !state.online;
  $("send").disabled = !state.online || sending;
  for (const name of controls) {
    $(name).disabled = !playing() || pending || (menu && name !== "inventory");
  }
  canvas.classList.toggle("menu", menu);
  $("hint").textContent = !active ? "等待开启预览" : !drawn ? "正在读取画面" :
    pending ? "正在切换物品栏" : menu ? "左键拿放 · 右键拆分 · Shift + 点击快速移动" :
    locked() ? "鼠标已锁定 · Esc 释放鼠标" : "点击画面锁定鼠标 · 滚轮切换快捷栏";
}

async function poll() {
  try {
    const next = await (await post("state")).json();
    state = next;
    $("status").textContent = ({play:"在线", starting:"启动中", ended:"已结束", login:"登录中", configuration:"配置中"})[next.status] || next.status || (next.online ? "在线" : "离线");
    $("status").classList.toggle("online", !!next.online);
    for (const text of next.events || []) if (typeof text === "string") log(text);
    if (Number.isInteger(next.slot) && next.slot >= 0 && next.slot < 9 && performance.now() >= slotUntil)
      selected = next.slot;
    if (menu !== !!next.menu) {
      reset();
      menu = !!next.menu;
      pending = active;
      clearTimeout(menuTimer);
      menuTimer = null;
      updateGuide();
    }
    if (!next.ready && active) stop("客户端尚未就绪");
  } catch {
    state = {};
    $("status").textContent = "本地服务不可用";
    $("status").classList.remove("online");
    if (active) stop("无法读取本地状态");
  }
  render();
  setTimeout(poll, document.hidden ? 2500 : active ? 220 : 1000);
}

// Convert explicitly from little endian. The native frame already contains all HUD layers.
let pixels, menuRevision = -1;
function draw(buffer, width) {
  const height = width * 3 / 4;
  if (![240,480,960].includes(width) || buffer.byteLength !== width * height * 2)
    throw new Error("画面尺寸不匹配");
  if (pixels?.width !== width) {
    canvas.width = width;
    canvas.height = height;
    pixels = ctx.createImageData(width, height);
    $("size").textContent = width + " × " + height;
  }
  const src = new Uint8Array(buffer), dst = pixels.data;
  for (let i = 0, j = 0; i < src.length; i += 2) {
    const v = src[i] | src[i+1] << 8;
    const r = v >> 11, g = v >> 5 & 63, b = v & 31;
    dst[j++] = r << 3 | r >> 2;
    dst[j++] = g << 2 | g >> 4;
    dst[j++] = b << 3 | b >> 2;
    dst[j++] = 255;
  }
  ctx.putImageData(pixels, 0, 0);
}

async function preview(id) {
  let count = 0, since = performance.now(), failures = 0, empty = 0;
  while (id === generation) {
    const start = performance.now(), before = menu;
    try {
      const width = Number($("resolution").value);
      const frame = await post("frame", {width});
      const bytes = await frame.arrayBuffer();
      if (id !== generation) return;
      if (frame.status === 204) {
        if (++empty >= 40) return stop("当前分辨率暂无画面，请尝试降低分辨率");
        await new Promise(resolve => setTimeout(resolve, 120));
        continue;
      }
      empty = 0;
      if (before === menu) {
        menuRevision = Number(frame.headers.get("X-Menu-Revision") ?? -1);
        draw(bytes, Number(frame.headers.get("X-Width") || width));
        failures = 0;
        if (!drawn || (pending && !menuTimer)) {
          drawn = true;
          if (!menuTimer) pending = false;
          render();
        }
        count++;
      }
      const elapsed = performance.now() - since;
      if (elapsed >= 1000) {
        $("fps").textContent = Math.round(count * 1000 / elapsed) + " FPS";
        count = 0;
        since = performance.now();
      }
    } catch {
      if (id !== generation) return;
      if (++failures >= 3) return stop("无法获取画面，请检查分辨率后重试");
    }
    await new Promise(resolve => setTimeout(resolve, failures ? 350 : Math.max(0, 1000 / Number($("rate").value) - (performance.now() - start))));
  }
}
$("start").onclick = () => {
  if (active || releasing || !state.ready) return;
  active = true;
  $("title").textContent = "正在开启预览";
  $("detail").textContent = "等待首帧…";
  render();
  canvas.focus({preventScroll:true});
  preview(++generation);
};

async function stop(reason = "预览已关闭") {
  if (!active) return;
  generation++;
  active = drawn = pending = false;
  releasing = true;
  clearTimeout(menuTimer);
  menuTimer = null;
  reset();
  ctx.clearRect(0,0,canvas.width,canvas.height);
  pixels = null;
  $("title").textContent = reason;
  $("detail").textContent = "仅在开启预览时请求画面，停止后会话保持在线。";
  $("size").textContent = "";
  $("fps").textContent = "— FPS";
  render();
  try { await post("release", {}, true); }
  catch { log("未能确认预览已释放。", true); }
  releasing = false;
  render();
}
$("release").onclick = () => stop();
window.addEventListener("pagehide", () => stop());
document.addEventListener("visibilitychange", () => { if (document.hidden) stop(); });

// Preserve discrete edges in order. Coalesce look and hover samples between sends.
const held = new Map(), taps = new Map(), queue = [];
let dx = 0, dy = 0, hover, down, busy = false, wheel = 0, lastWheel = 0;
function input(slot = -1, action = 0, point = [-1,-1,-1], pulse = 0) {
  if (!active || !drawn) return;
  let mask = pulse;
  for (const value of held.values()) mask |= value;
  const fields = [mask, Math.max(-2400, Math.min(2400, dx)),
    Math.max(-1200, Math.min(1200, dy)), slot, action, ...point];
  dx = dy = 0;
  hover = null;
  if (queue.length >= 32) return stop("输入响应超时");
  queue.push({fields, revision:menuRevision});
  flush();
}
async function flush() {
  if (busy) return;
  busy = true;
  while (queue.length) {
    const id = generation;
    const {fields,revision} = queue.shift();
    try {
      if (fields[7] >= 2) await post("quick", {x:fields[5], y:fields[6], button:fields[7], revision});
      else await post("input", {fields});
    }
    catch (error) {
      if (fields[7] >= 2 && ["HTTP 400","HTTP 409"].includes(error.message)) {
        log("窗口已变化，请核对物品后再操作。", true);
        continue;
      }
      if (id === generation) {
        log("输入未确认，已停止控制。", true);
        stop();
      }
    }
  }
  busy = false;
}
// When R follows a click, finish sending it before toggling the menu.
function reset({preserve = false} = {}) {
  const moving = held.size || (!preserve && queue.length);
  held.clear();
  taps.clear();
  if (!preserve) queue.length = 0;
  hover = down = null;
  dx = dy = wheel = 0;
  if (moving) input();
  if (locked()) document.exitPointerLock();
}
function release(code) {
  if (held.delete(code)) input();
}
setInterval(() => {
  if (playing() && !busy && (dx || dy || hover)) input(-1, 0, hover || undefined);
}, 25);
setInterval(() => { if (world() && held.size && !busy) input(); }, 120);
window.addEventListener("blur", reset);

const defaults = {
  forward:["前进","KeyW",1], back:["后退","KeyS",2], left:["左移","KeyA",4], right:["右移","KeyD",8],
  jump:["跳跃","Space",16], sneak:["潜行","ShiftLeft",32], sprint:["冲刺","ControlLeft",64],
  inventory:["物品栏","KeyR"], camera:["视角","F5"], swap:["交换双手","KeyF",2048],
  offhand:["使用副手","KeyG",4096], map:["地图","KeyM"], chat:["聊天","KeyT"], command:["指令","Slash"]
};
const initial = Object.fromEntries(Object.entries(defaults).map(([name, data]) => [name, data[1]]));
const valid = code => /^(Key[A-Z]|Space|ShiftLeft|ControlLeft|F5|Slash|Arrow(Left|Right|Up|Down)|Comma|Period)$/.test(code);
let bindings = {...initial}, editing = "";
try {
  const saved = JSON.parse(localStorage.getItem("astra.native.keys"));
  const values = Object.keys(initial).map(name => saved?.[name]);
  if (values.every(valid) && new Set(values).size === values.length)
    for (const name in initial) bindings[name] = saved[name];
} catch { /* Storage may be disabled. */ }
const label = name => ({
  Space:"空格", ShiftLeft:"Shift", ControlLeft:"Ctrl", Slash:"/", Comma:",", Period:".",
  ArrowUp:"↑", ArrowDown:"↓", ArrowLeft:"←", ArrowRight:"→"
}[bindings[name]] || bindings[name].replace(/^Key/,""));
function updateGuide() {
  const rows = menu ? [
    ["拿放 / 拆分","左键 / 右键"], ["快速移动","Shift + 点击"], ["查看物品","悬停 / 滑动"],
    ["右键操作","触屏长按"], ["关闭物品栏",label("inventory") + " / Esc"]
  ] : [
    ["移动",["forward","left","back","right"].map(label).join("  ")],
    ["跳跃 / 潜行 / 冲刺",["jump","sneak","sprint"].map(label).join(" / ")],
    ["攻击 / 使用 / 选取","左键 / 右键 / 中键"], ["快捷栏","1–9 / 滚轮"], ["释放鼠标","Esc"]
  ];
  $("guide").replaceChildren();
  for (const [title, value] of rows) {
    const dt = document.createElement("dt"), dd = document.createElement("dd");
    dt.textContent = title;
    dd.textContent = value;
    $("guide").append(dt,dd);
  }
  for (const name of controls) $(name).querySelector("kbd").textContent = label(name);
  $("chatKeys").textContent = label("chat") + " 聊天   " + label("command") + " 指令";
}
function showBindings() {
  $("bindings").replaceChildren();
  $("note").textContent = editing ? "按下新键，Esc 取消。数字键保留给快捷栏。" : "点击要修改的操作，再按下新键。";
  for (const name in defaults) {
    const button = document.createElement("button"), key = document.createElement("kbd");
    button.textContent = defaults[name][0];
    key.textContent = editing === name ? "…" : label(name);
    button.setAttribute("aria-pressed", editing === name);
    button.append(key);
    button.onclick = () => { editing = name; showBindings(); };
    $("bindings").append(button);
  }
}
function save() {
  editing = "";
  showBindings();
  updateGuide();
  try { localStorage.setItem("astra.native.keys", JSON.stringify(bindings)); }
  catch { $("note").textContent = "按键已更新，仅本次有效。"; }
}
$("settings").onclick = () => {
  reset();
  editing = "";
  showBindings();
  $("keys").showModal();
  render();
};
$("restore").onclick = () => { bindings = {...initial}; save(); };
$("close").onclick = () => $("keys").close();
$("keys").onclose = render;

function selectSlot(index) {
  selected = index;
  slotUntil = performance.now() + 600;
  input(index);
}
function action(name) {
  if (!playing() || pending) return;
  if (name === "inventory") {
    reset({preserve:true});
    pending = true;
    menuTimer = setTimeout(() => { pending = false; menuTimer = null; render(); }, 1800);
    input(-1, 1);
    render();
  } else if (!menu) {
    if (name === "camera" || name === "map") input(-1, name === "camera" ? 2 : 3);
    else if (name === "swap") { input(-1,0,undefined,2048); input(); }
  }
}
for (const name of controls) $(name).onclick = () => { canvas.focus(); action(name); };
window.addEventListener("keydown", e => {
  const code = e.code.replace(/^(Shift|Control)Right$/, "$1Left");
  if ($("keys").open) {
    if (!editing) return;
    e.preventDefault();
    if (code === "Escape") { editing = ""; showBindings(); return; }
    if (!valid(code)) { $("note").textContent = "请使用字母、方向键、空格、Shift、Ctrl、F5 或 / , ."; return; }
    const conflict = Object.keys(bindings).find(k => k !== editing && bindings[k] === code);
    if (conflict) { $("note").textContent = "该键已用于" + defaults[conflict][0]; return; }
    bindings[editing] = code;
    save();
    return;
  }
  if (e.target === $("message")) {
    if (code === "Escape") { e.preventDefault(); canvas.focus(); }
    return;
  }
  if (e.target instanceof HTMLButtonElement && (code === "Space" || code === "Enter")) return;
  if (e.metaKey || e.altKey || e.isComposing || e.target.tagName === "SELECT") return;
  const name = Object.keys(bindings).find(k => bindings[k] === code);
  if ((name === "chat" || name === "command") && state.online && !menu) {
    e.preventDefault();
    if (name === "command" && !$("message").value) $("message").value = "/";
    $("message").focus();
    return;
  }
  if (!playing() || pending) return;
  if (name === "inventory" || (menu && code === "Escape")) {
    e.preventDefault();
    if (!e.repeat) action("inventory");
    return;
  }
  if (menu) return;
  if (code === "Escape") return reset();
  if (/^(Digit|Numpad)[1-9]$/.test(code)) {
    e.preventDefault();
    if (!e.repeat) selectSlot(Number(code.slice(-1))-1);
    return;
  }
  if (name === "camera" || name === "map") {
    e.preventDefault();
    if (!e.repeat) action(name);
    return;
  }
  let bit = defaults[name]?.[2];
  if (code === "Enter" && state.stats?.dead && e.target === canvas) bit = 1024;
  if (!bit) return;
  e.preventDefault();
  if (e.repeat || held.has(e.code)) return;
  let pulse = 0;
  if (name === "forward" || name === "jump") {
    const now = performance.now();
    if (now - taps.get(name) < 300) {
      taps.delete(name);
      if (name === "forward") bit |= 64;
      else pulse = 512;
    } else taps.set(name, now);
  }
  held.set(e.code, bit);
  input(-1,0,undefined,pulse);
});
window.addEventListener("keyup", e => release(e.code));

function point(e) {
  const box = canvas.getBoundingClientRect();
  const x = Math.floor((e.clientX - box.left) * 240 / box.width);
  const y = Math.floor((e.clientY - box.top) * 180 / box.height);
  return x >= 0 && x < 240 && y >= 0 && y < 180 ? [x,y] : null;
}
function bar([x,y]) {
  if (y < 160 || state.stats?.dead || state.stats?.map) return null;
  if (y === 160 || y === 179) return -2;
  if (x < 25) return x >= 2 && x < 23 ? -1 : -2;
  return x < 232 && (x-25)%23 < 22 ? Math.floor((x-25)/23) : -2;
}
function lockError() { log("鼠标未锁定，请再次点击画面。", true); }
document.addEventListener("pointerlockchange", () => {
  if (!locked() && !pending) reset();
  if (locked() && !world()) document.exitPointerLock();
  render();
});
document.addEventListener("pointerlockerror", lockError);
document.addEventListener("mousemove", e => {
  if (!world() || !locked()) return;
  dx += Math.round(e.movementX);
  dy += Math.round(e.movementY);
});
canvas.oncontextmenu = e => e.preventDefault();
canvas.onmousedown = e => {
  const bit = [128,32768,256][e.button];
  if (!locked() || !world() || !bit) return;
  e.preventDefault();
  held.set("mouse" + e.button, bit);
  input();
};
window.addEventListener("mouseup", e => release("mouse" + e.button));
canvas.onpointerdown = e => {
  if (!playing() || locked() || pending || down || ![0,2].includes(e.button)) return;
  const p = point(e);
  if (!p) return;
  e.preventDefault();
  canvas.focus({preventScroll:true});
  canvas.setPointerCapture(e.pointerId);
  down = {id:e.pointerId, x:e.clientX, y:e.clientY, time:performance.now(),
    quick:e.shiftKey, right:e.button === 2, slot:bar(p), moved:false};
};
canvas.onpointermove = e => {
  if (!playing() || locked() || pending) return;
  if (down && Math.hypot(e.clientX-down.x, e.clientY-down.y) > (e.pointerType === "touch" ? 10 : 4))
    down.moved = true;
  const p = point(e);
  if (menu && p) hover = [...p,-1];
};
canvas.onpointercancel = canvas.onlostpointercapture = () => { down = null; };
canvas.onpointerup = e => {
  if (down?.id !== e.pointerId) return;
  const press = down, p = point(e);
  down = null;
  if (!p || press.moved || pending || !playing()) return;
  if (menu) {
    const right = press.right || (e.pointerType === "touch" && performance.now()-press.time > 500);
    input(-1,0,[...p, Number(right) + (press.quick ? 2 : 0)]);
  } else if (press.slot !== null) {
    if (press.right || press.slot !== bar(p)) return;
    if (press.slot >= 0) selectSlot(press.slot);
    if (press.slot === -1) { input(-1,0,undefined,4096); input(); }
  } else if (press.right) {
    input(-1,0,undefined,256);
    input();
  } else if (e.pointerType === "mouse") {
    if (!canvas.requestPointerLock) return lockError();
    canvas.requestPointerLock()?.catch(() => {}); // pointerlockerror reports failure.
  }
};
canvas.addEventListener("wheel", e => {
  if (!locked() || !world() || e.metaKey || e.ctrlKey || e.altKey) return;
  const delta = e.deltaY || (e.shiftKey && e.deltaX);
  if (!delta) return;
  e.preventDefault();
  const now = performance.now();
  if (now - lastWheel > 180 || Math.sign(wheel) !== Math.sign(delta)) wheel = 0;
  lastWheel = now;
  if (e.deltaMode || Math.abs(delta) >= 32) wheel = 0;
  else {
    wheel += delta;
    if (Math.abs(wheel) < 32) return;
    wheel -= 32 * Math.sign(delta);
  }
  selectSlot((selected + Math.sign(delta) + 9)%9);
}, {passive:false});

let sending = false;
$("message").onfocus = reset;
$("resolution").onfocus = reset;
$("resolution").onchange = () => canvas.focus({preventScroll:true});
$("form").onsubmit = async e => {
  e.preventDefault();
  const field = $("message"), text = field.value;
  if (!text.trim() || sending || !state.online) return;
  sending = true;
  render();
  try {
    await post("chat", {text});
    if (field.value === text) {
      field.value = "";
      if (playing() && (document.activeElement === field || document.activeElement === $("send")))
        canvas.focus({preventScroll:true});
    }
  } catch {
    log(text.trimStart().startsWith("/") ? "指令未确认，请检查服务支持或指令格式。" : "消息未确认，请检查连接或内容。", true);
  } finally {
    sending = false;
    render();
  }
};
updateGuide();
render();
poll();
