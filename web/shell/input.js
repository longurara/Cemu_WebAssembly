// Keyboard, mouse & HTML5 Gamepad -> emulated Wii U controllers (Controllers 1..8).
// The wasm side binds every button id N on player P to virtual key VK_BASE + P * VK_STRIDE + N
// (web/src/main_web.cpp), so remapping and 8-player multiplayer work cleanly without rewriting XML profiles.
import { t } from "./i18n.js";

const VK_BASE = 0x1000;
const VK_STRIDE = 0x40;
export const MAX_PLAYERS = 8;

// VPADController button ids (shared canonical offsets across all emulated controller types)
export const BTN = {
  A: 1, B: 2, X: 3, Y: 4, L: 5, R: 6, ZL: 7, ZR: 8, Plus: 9, Minus: 10,
  Up: 11, Down: 12, Left: 13, Right: 14, StickL: 15, StickR: 16,
  LUp: 17, LDown: 18, LLeft: 19, LRight: 20, RUp: 21, RDown: 22, RLeft: 23, RRight: 24,
  Mic: 25, Screen: 26, Home: 27,
};

export const CTRL_TYPES = ["none", "gamepad", "pro", "classic", "wiimote"];
export const CTRL_TYPE_CODE = { none: 0, gamepad: 1, pro: 2, classic: 3, wiimote: 4 };

// layout of the input settings window: [group label key, [[label (literal or i18n key), id], ...]]
export const LAYOUT = [
  ["in.buttons", [["A", BTN.A], ["B", BTN.B], ["X", BTN.X], ["Y", BTN.Y], ["L", BTN.L], ["R", BTN.R], ["ZL", BTN.ZL], ["ZR", BTN.ZR], ["+", BTN.Plus], ["−", BTN.Minus], ["in.mic", BTN.Mic], ["in.screen", BTN.Screen], ["in.home", BTN.Home]]],
  ["in.dpad", [["in.up", BTN.Up], ["in.down", BTN.Down], ["in.left", BTN.Left], ["in.right", BTN.Right]]],
  ["in.lstick", [["in.up", BTN.LUp], ["in.down", BTN.LDown], ["in.left", BTN.LLeft], ["in.right", BTN.LRight], ["in.press", BTN.StickL]]],
  ["in.rstick", [["in.up", BTN.RUp], ["in.down", BTN.RDown], ["in.left", BTN.RLeft], ["in.right", BTN.RRight], ["in.press", BTN.StickR]]],
];

export function layoutForType(type) {
  if (type === "pro") {
    return [
      ["in.buttons", [["A", BTN.A], ["B", BTN.B], ["X", BTN.X], ["Y", BTN.Y], ["L", BTN.L], ["R", BTN.R], ["ZL", BTN.ZL], ["ZR", BTN.ZR], ["+", BTN.Plus], ["−", BTN.Minus], ["in.home", BTN.Home]]],
      ["in.dpad", [["in.up", BTN.Up], ["in.down", BTN.Down], ["in.left", BTN.Left], ["in.right", BTN.Right]]],
      ["in.lstick", [["in.up", BTN.LUp], ["in.down", BTN.LDown], ["in.left", BTN.LLeft], ["in.right", BTN.LRight], ["in.press", BTN.StickL]]],
      ["in.rstick", [["in.up", BTN.RUp], ["in.down", BTN.RDown], ["in.left", BTN.RLeft], ["in.right", BTN.RRight], ["in.press", BTN.StickR]]],
    ];
  }
  if (type === "classic") {
    return [
      ["in.buttons", [["A", BTN.A], ["B", BTN.B], ["X", BTN.X], ["Y", BTN.Y], ["L", BTN.L], ["R", BTN.R], ["ZL", BTN.ZL], ["ZR", BTN.ZR], ["+", BTN.Plus], ["−", BTN.Minus], ["in.home", BTN.Home]]],
      ["in.dpad", [["in.up", BTN.Up], ["in.down", BTN.Down], ["in.left", BTN.Left], ["in.right", BTN.Right]]],
      ["in.lstick", [["in.up", BTN.LUp], ["in.down", BTN.LDown], ["in.left", BTN.LLeft], ["in.right", BTN.LRight]]],
      ["in.rstick", [["in.up", BTN.RUp], ["in.down", BTN.RDown], ["in.left", BTN.RLeft], ["in.right", BTN.RRight]]],
    ];
  }
  if (type === "wiimote") {
    return [
      ["in.buttons", [["A", BTN.A], ["B", BTN.B], ["1", BTN.Y], ["2", BTN.X], ["Z (Nunchuk)", BTN.ZL], ["C (Nunchuk)", BTN.L], ["+", BTN.Plus], ["−", BTN.Minus], ["in.home", BTN.Home]]],
      ["in.dpad", [["in.up", BTN.Up], ["in.down", BTN.Down], ["in.left", BTN.Left], ["in.right", BTN.Right]]],
      ["in.nunchuk", [["in.up", BTN.LUp], ["in.down", BTN.LDown], ["in.left", BTN.LLeft], ["in.right", BTN.LRight]]],
    ];
  }
  return LAYOUT;
}

const DEFAULT_MAP = {
  [BTN.A]: "KeyX", [BTN.B]: "KeyZ", [BTN.X]: "KeyS", [BTN.Y]: "KeyA",
  [BTN.L]: "KeyQ", [BTN.R]: "KeyE", [BTN.ZL]: "Digit1", [BTN.ZR]: "Digit3",
  [BTN.Plus]: "Enter", [BTN.Minus]: "Backspace", [BTN.Mic]: "KeyM", [BTN.Screen]: "Tab", [BTN.Home]: "Home",
  [BTN.Up]: "KeyT", [BTN.Down]: "KeyG", [BTN.Left]: "KeyF", [BTN.Right]: "KeyH",
  [BTN.LUp]: "ArrowUp", [BTN.LDown]: "ArrowDown", [BTN.LLeft]: "ArrowLeft", [BTN.LRight]: "ArrowRight", [BTN.StickL]: "KeyV",
  [BTN.RUp]: "KeyI", [BTN.RDown]: "KeyK", [BTN.RLeft]: "KeyJ", [BTN.RRight]: "KeyL", [BTN.StickR]: "KeyN",
};

export const DEFAULT_GP_MAP = {
  [BTN.A]: "GP_B1", [BTN.B]: "GP_B0", [BTN.X]: "GP_B3", [BTN.Y]: "GP_B2",
  [BTN.L]: "GP_B4", [BTN.R]: "GP_B5", [BTN.ZL]: "GP_B6", [BTN.ZR]: "GP_B7",
  [BTN.Plus]: "GP_B9", [BTN.Minus]: "GP_B8", [BTN.Home]: "GP_B16",
  [BTN.Up]: "GP_B12", [BTN.Down]: "GP_B13", [BTN.Left]: "GP_B14", [BTN.Right]: "GP_B15",
  [BTN.StickL]: "GP_B10", [BTN.StickR]: "GP_B11",
  [BTN.LUp]: "GP_AX1-", [BTN.LDown]: "GP_AX1+", [BTN.LLeft]: "GP_AX0-", [BTN.LRight]: "GP_AX0+",
  [BTN.RUp]: "GP_AX3-", [BTN.RDown]: "GP_AX3+", [BTN.RLeft]: "GP_AX2-", [BTN.RRight]: "GP_AX2+",
};

export function defaultProfile() {
  return {
    map: { ...DEFAULT_MAP },
    gpMap: { ...DEFAULT_GP_MAP },
    mouseLook: false,
    sensitivity: 50,
    invertY: false,
    touch: true,
    gyro: true,
    toggleScreen: false, // VPAD: pressing Screen toggles instead of hold
    deadzone: 15, // legacy/left stick deadzone %
    range: 100,   // legacy/left stick range %
    deadzoneL: 15,
    rangeL: 100,
    deadzoneR: 15,
    rangeR: 100,
    deadzoneTrigger: 10,
    rangeTrigger: 100,
    rumble: true,
    rumbleStrength: 70, // 0..100
    swapAB: false,
    wiimoteMotionPlus: true,
    wiimoteNunchuk: false,
    wiimoteIrMouse: true,
    packetDelay: 0, // ms
    calOffset: { lx: 0, ly: 0, rx: 0, ry: 0 },
  };
}

export function defaultControllers(legacyType = "gamepad") {
  const out = [];
  for (let i = 0; i < MAX_PLAYERS; i++) {
    out.push({
      type: i === 0 ? (legacyType === "pro" ? "pro" : "gamepad") : "none",
      api: i === 0 ? "both" : "gamepad",
      gamepadIndex: i < 4 ? i : 0,
      extraDevices: [], // [{ api: "kbm"|"gamepad", gamepadIndex: number }]
      profile: "default",
    });
  }
  return out;
}

const GP_BTN_NAMES = {
  0: "GP A/✕", 1: "GP B/○", 2: "GP X/□", 3: "GP Y/△",
  4: "GP LB/L1", 5: "GP RB/R1", 6: "GP LT/L2", 7: "GP RT/R2",
  8: "GP Back/−", 9: "GP Start/+", 10: "GP L3", 11: "GP R3",
  12: "GP D-Up", 13: "GP D-Down", 14: "GP D-Left", 15: "GP D-Right", 16: "GP Guide",
};
const GP_AX_NAMES = {
  "0-": "L-Stick ←", "0+": "L-Stick →", "1-": "L-Stick ↑", "1+": "L-Stick ↓",
  "2-": "R-Stick ←", "2+": "R-Stick →", "3-": "R-Stick ↑", "3+": "R-Stick ↓",
};

export function codeName(code) {
  if (!code) return "";
  let m;
  if ((m = code.match(/^GP_B(\d+)$/))) return GP_BTN_NAMES[+m[1]] || `GP Btn ${m[1]}`;
  if ((m = code.match(/^GP_AX(\d+[+-])$/))) return GP_AX_NAMES[m[1]] || `GP Axis ${m[1]}`;
  if ((m = code.match(/^Mouse(\d)$/))) return t("key.mouse" + m[1]);
  if (code === "WheelUp") return t("key.wheelUp");
  if (code === "WheelDown") return t("key.wheelDown");
  if ((m = code.match(/^Key([A-Z])$/))) return m[1];
  if ((m = code.match(/^Digit(\d)$/))) return m[1];
  if ((m = code.match(/^Numpad(.+)$/))) return "Num " + m[1];
  const arrows = { ArrowUp: "↑", ArrowDown: "↓", ArrowLeft: "←", ArrowRight: "→" };
  if (arrows[code]) return arrows[code];
  if (code === "Space") return t("key.space");
  return code.replace(/(Left|Right)$/, " $1").replace(/^Shift|^Control|^Alt|^Meta/, (s) => ({ Control: "Ctrl" }[s] || s));
}

// ---------- profiles & controller slots (localStorage) ----------

const STORE = "cemu.input.profiles";
const ACTIVE = "cemu.input.active";
const SLOTS_STORE = "cemu.input.controllers";

export function loadProfiles() {
  let all = {};
  try {
    all = JSON.parse(localStorage.getItem(STORE) || "{}");
  } catch {}
  if (!all.default) all.default = defaultProfile();
  for (const k in all) {
    const def = defaultProfile();
    const raw = all[k] || {};
    all[k] = {
      ...def,
      ...raw,
      deadzoneL: raw.deadzoneL ?? raw.deadzone ?? def.deadzoneL,
      rangeL: raw.rangeL ?? raw.range ?? def.rangeL,
      deadzoneR: raw.deadzoneR ?? raw.deadzone ?? def.deadzoneR,
      rangeR: raw.rangeR ?? raw.range ?? def.rangeR,
      calOffset: { ...def.calOffset, ...(raw.calOffset || {}) },
      map: { ...raw.map },
      gpMap: raw.gpMap ? { ...raw.gpMap } : { ...DEFAULT_GP_MAP },
    };
  }
  return all;
}

export function saveProfiles(all) {
  localStorage.setItem(STORE, JSON.stringify(all));
}

export function loadControllers(legacyType = "gamepad") {
  const def = defaultControllers(legacyType);
  try {
    const raw = JSON.parse(localStorage.getItem(SLOTS_STORE) || "null");
    if (Array.isArray(raw) && raw.length >= 1) {
      return def.map((d, i) => {
        const c = raw[i];
        if (!c) return d;
        return {
          ...d,
          ...c,
          type: CTRL_TYPES.includes(c?.type) ? c.type : d.type,
          api: ["kbm", "gamepad", "both"].includes(c?.api) ? c.api : d.api,
          gamepadIndex: Number.isInteger(c?.gamepadIndex) ? c.gamepadIndex : d.gamepadIndex,
          extraDevices: Array.isArray(c?.extraDevices) ? c.extraDevices : [],
          profile: c?.profile || "default",
        };
      });
    }
  } catch {}
  return def;
}

export function saveControllers(slots) {
  localStorage.setItem(SLOTS_STORE, JSON.stringify(slots));
}

export const getActiveName = () => localStorage.getItem(ACTIVE) || "default";
export const setActiveName = (n) => localStorage.setItem(ACTIVE, n);

export function listConnectedGamepads() {
  if (!navigator.getGamepads) return [];
  const pads = navigator.getGamepads();
  const out = [];
  for (let i = 0; i < pads.length; i++) {
    if (pads[i] && pads[i].connected) {
      out.push({
        index: i,
        id: pads[i].id,
        buttons: pads[i].buttons.length,
        axes: pads[i].axes.length,
        hasHaptics: !!pads[i].vibrationActuator?.playEffect,
      });
    }
  }
  return out;
}

export function wiimoteExtMaskForProfile(p) {
  let mask = 0;
  if (p?.wiimoteMotionPlus !== false) mask |= 1;
  if (p?.wiimoteNunchuk) mask |= 2;
  return mask;
}

// ---------- runtime mapper ----------

export class InputMapper {
  constructor() {
    this.module = null;
    this.canvas = null;
    this.padCanvas = null;
    this.profiles = loadProfiles();
    this.profile = this.profiles[getActiveName()] || defaultProfile();
    this.controllers = loadControllers();
    this.pressed = new Set();
    this.buttonState = new Map();
    this.analogSent = new Map();
    this.capture = null;
    this.captureBaseline = null;
    this.look = { dx: 0, dy: 0, x: 0, y: 0 };
    this.onlyGamepad = false;
    this.screenToggled = false;
    this._prevScreenKeyDown = false;
    this.touching = false;
    this.padTouching = false;
    this.gyroDragging = false;
    this.padGyroDragging = false;
    this._suppressCtxMenu = false;
    this._lastRumbleTick = 0;
    this._lastGpHotkeys = new Set();
    this.onPointerLockChange = null;
    this.onCaptureCancel = null;
    this.onGamepadChange = null;
    this.onControllerHotkey = null;
    this._bindGlobal();
    requestAnimationFrame(() => this._tick());
  }

  setProfile(p) {
    this.profile = p;
    this.profiles = loadProfiles();
    this.releaseAll();
  }

  setControllers(slots, profilesObj = null) {
    this.controllers = slots;
    if (profilesObj) this.profiles = profilesObj;
    else this.profiles = loadProfiles();
    const p0 = this.profiles[slots[0]?.profile] || this.profile;
    this.profile = p0;
    this.syncWiimoteExts();
    this.releaseAll();
  }

  syncWiimoteExts() {
    if (!this.module?._cemu_web_set_wiimote_ext) return;
    for (let i = 0; i < this.controllers.length; i++) {
      if (this.controllers[i]?.type === "wiimote") {
        this.module._cemu_web_set_wiimote_ext(i, wiimoteExtMaskForProfile(this._profileFor(i)));
      }
    }
  }

  _profileFor(slotIdx) {
    const slot = this.controllers[slotIdx];
    return (slot && this.profiles[slot.profile]) || this.profile || defaultProfile();
  }

  attach(module, canvas, padCanvas = null) {
    this.module = module;
    this.canvas = canvas;
    canvas.addEventListener("mousedown", (e) => this._canvasMouse(e, true));
    canvas.addEventListener("mousemove", (e) => this._canvasMove(e));
    canvas.addEventListener("contextmenu", (e) => e.preventDefault());
    if (padCanvas) this.attachPadCanvas(padCanvas);
    this.syncWiimoteExts();
    this._syncScreen();
  }

  attachPadCanvas(padCanvas) {
    if (!padCanvas || this.padCanvas === padCanvas) return;
    this.padCanvas = padCanvas;
    padCanvas.addEventListener("mousedown", (e) => {
      if (this.capture || !this.module) return;
      const [x, y] = this._padPos(e);
      if (e.button === 0) {
        this.module._cemu_web_set_pad_mouse?.(x, y, 1);
        this.padTouching = true;
        e.preventDefault();
      } else if (e.button === 2 && this._gyroEnabled()) {
        this.module._cemu_web_set_pad_mouse_right?.(x, y, 1);
        this.padGyroDragging = true;
        e.preventDefault();
      }
    });
    padCanvas.addEventListener("mousemove", (e) => {
      if (!this.module) return;
      const [x, y] = this._padPos(e);
      if (this.padTouching) this.module._cemu_web_set_pad_mouse?.(x, y, 1);
      if (this.padGyroDragging) this.module._cemu_web_set_pad_mouse_right?.(x, y, 1);
    });
    padCanvas.addEventListener("contextmenu", (e) => e.preventDefault());
  }

  setOnlyGamepad(on) {
    this.onlyGamepad = !!on;
    this.screenToggled = false;
    this._syncScreen();
  }

  _vk(playerIdx, id) {
    return VK_BASE + playerIdx * VK_STRIDE + id;
  }

  _syncScreen() {
    const p0 = this._profileFor(0);
    const code = p0.map[BTN.Screen];
    const held = !!(code && this.pressed.has(code));
    if (p0.toggleScreen) {
      if (held && !this._prevScreenKeyDown) this.screenToggled = !this.screenToggled;
      this._prevScreenKeyDown = held;
      this._sendVk(this._vk(0, BTN.Screen), this.onlyGamepad !== this.screenToggled);
    } else {
      this._prevScreenKeyDown = held;
      this._sendVk(this._vk(0, BTN.Screen), (this.onlyGamepad !== this.screenToggled) !== held);
    }
  }

  get mouseLocked() {
    return this.canvas && document.pointerLockElement === this.canvas;
  }

  _slotUsesKbm(slot) {
    if (!slot || slot.type === "none") return false;
    if (slot.api === "kbm" || slot.api === "both") return true;
    return (slot.extraDevices || []).some((d) => d.api === "kbm");
  }

  _slotGamepadIndices(slot, slotIdx, activePads) {
    const out = [];
    const add = (idx) => { if (Number.isInteger(idx) && !out.includes(idx)) out.push(idx); };
    if (slot.api === "gamepad" || slot.api === "both") add(slot.gamepadIndex);
    for (const d of slot.extraDevices || []) {
      if (d.api === "gamepad") add(d.gamepadIndex);
    }
    if (!out.length && slotIdx === 0 && (slot.api === "gamepad" || slot.api === "both") && activePads.length) {
      add(activePads[0].index);
    }
    return out;
  }

  _kbmSlotIndices() {
    const out = [];
    for (let i = 0; i < MAX_PLAYERS; i++) {
      if (this._slotUsesKbm(this.controllers[i])) out.push(i);
    }
    return out;
  }

  _idsFor(code, slotIdx = 0) {
    const p = this._profileFor(slotIdx);
    const out = [];
    for (const [id, c] of Object.entries(p.map)) if (c === code) out.push(+id);
    return out;
  }

  isBound(code) {
    for (const i of this._kbmSlotIndices()) if (this._idsFor(code, i).length > 0) return true;
    return false;
  }

  _sendVk(vk, down) {
    if (this.buttonState.get(vk) === down) return;
    this.buttonState.set(vk, down);
    this.module?._cemu_web_set_key(vk, down ? 1 : 0);
  }

  _sendAnalogVk(vk, val) {
    const prev = this.analogSent.get(vk) || 0;
    if (Math.abs(val - prev) < 0.01) return;
    this.analogSent.set(vk, val);
    this.module?._cemu_web_set_analog(vk, val);
  }

  setVirtualButton(id, down) {
    if (!this.module) return;
    if (id === BTN.Screen) {
      if (down) {
        this.screenToggled = !this.screenToggled;
        this._syncScreen();
      }
      return;
    }
    this._sendVk(this._vk(0, id), !!down);
  }

  setVirtualStick(side, dx, dy) {
    if (!this.module) return;
    const dz = 0.12;
    const apply = (v) => (v > dz ? Math.min(1, (v - dz) / (1 - dz)) : 0);
    const up = side === "L" ? BTN.LUp : BTN.RUp;
    const dn = side === "L" ? BTN.LDown : BTN.RDown;
    const lt = side === "L" ? BTN.LLeft : BTN.RLeft;
    const rt = side === "L" ? BTN.LRight : BTN.RRight;
    this._sendAnalogVk(this._vk(0, up), apply(-dy));
    this._sendAnalogVk(this._vk(0, dn), apply(dy));
    this._sendAnalogVk(this._vk(0, lt), apply(-dx));
    this._sendAnalogVk(this._vk(0, rt), apply(dx));
  }

  _updateKbm(code) {
    for (const slotIdx of this._kbmSlotIndices()) {
      const p = this._profileFor(slotIdx);
      for (const id of this._idsFor(code, slotIdx)) {
        if (slotIdx === 0 && id === BTN.Screen) {
          this._syncScreen();
        } else {
          const c = p.map[id];
          this._sendVk(this._vk(slotIdx, id), this.pressed.has(c));
        }
      }
    }
  }

  input(code, down) {
    if (this.capture) {
      if (down) {
        const cb = this.capture;
        this.capture = null;
        this.captureBaseline = null;
        cb(code);
      }
      return true;
    }
    if (!this.module) return false;
    if (down) this.pressed.add(code);
    else this.pressed.delete(code);
    // Sync platform modifier/Tab keys for Cemu core checks
    if (code === "Tab") this.module._cemu_web_set_platform_key?.(0x09, down ? 1 : 0);
    if (code === "ControlLeft") this.module._cemu_web_set_platform_key?.(0x11, down ? 1 : 0);
    const bound = this.isBound(code);
    if (bound) this._updateKbm(code);
    return bound;
  }

  releaseAll() {
    this.pressed.clear();
    this.buttonState.clear();
    this.analogSent.clear();
    this.look = { dx: 0, dy: 0, x: 0, y: 0 };
    this.touching = false;
    this.padTouching = false;
    this.gyroDragging = false;
    this.padGyroDragging = false;
    this.module?._cemu_web_release_all();
    if (this.onlyGamepad || this.screenToggled) this._syncScreen();
  }

  // ---------- mouse & Wiimote IR ----------

  _canvasPos(e) {
    const r = this.canvas.getBoundingClientRect();
    const cw = this.canvas.width || 1280;
    const ch = this.canvas.height || 720;
    const fill = getComputedStyle(this.canvas).objectFit === "fill";
    let w = r.width, h = r.height, ox = 0, oy = 0;
    if (!fill) {
      const s = Math.min(r.width / cw, r.height / ch);
      w = cw * s;
      h = ch * s;
      ox = (r.width - w) / 2;
      oy = (r.height - h) / 2;
    }
    const x = Math.round(((e.clientX - r.left - ox) / Math.max(1, w)) * cw);
    const y = Math.round(((e.clientY - r.top - oy) / Math.max(1, h)) * ch);
    return [Math.max(0, Math.min(cw - 1, x)), Math.max(0, Math.min(ch - 1, y))];
  }

  _padPos(e) {
    const r = this.padCanvas.getBoundingClientRect();
    const pw = this.padCanvas.width || 854;
    const ph = this.padCanvas.height || 480;
    const x = Math.round(((e.clientX - r.left) / Math.max(1, r.width)) * pw);
    const y = Math.round(((e.clientY - r.top) / Math.max(1, r.height)) * ph);
    return [Math.max(0, Math.min(pw - 1, x)), Math.max(0, Math.min(ph - 1, y))];
  }

  _touchEnabled() {
    const p = this._profileFor(0);
    return p.touch && !this.isBound("Mouse0") && !this.mouseLocked;
  }

  _gyroEnabled() {
    const p = this._profileFor(0);
    return p.gyro !== false && !this.isBound("Mouse2") && !this.mouseLocked;
  }

  _updateWiimoteIrFromMouse(e) {
    if (!this.module?._cemu_web_set_wpad_ir || !this.canvas) return;
    const r = this.canvas.getBoundingClientRect();
    if (r.width < 4 || r.height < 4) return;
    const nx = Math.max(-1, Math.min(1, ((e.clientX - r.left) / r.width) * 2 - 1));
    const ny = Math.max(-1, Math.min(1, ((e.clientY - r.top) / r.height) * 2 - 1));
    for (let i = 0; i < MAX_PLAYERS; i++) {
      if (this.controllers[i]?.type === "wiimote" && this._profileFor(i).wiimoteIrMouse !== false) {
        this.module._cemu_web_set_wpad_ir(i, nx, ny, 1);
      }
    }
  }

  _canvasMouse(e, down) {
    if (this.capture || !this.module) return;
    const p = this._profileFor(0);
    if (down && p.mouseLook && !this.mouseLocked && e.button === 0) {
      this.canvas.requestPointerLock?.();
      e.preventDefault();
      return;
    }
    if (e.button === 0 && this._touchEnabled()) {
      const [x, y] = this._canvasPos(e);
      this.module._cemu_web_set_mouse(x, y, down ? 1 : 0);
      this.touching = down;
    }
    if (e.button === 2 && this._gyroEnabled()) {
      const [x, y] = this._canvasPos(e);
      this.module._cemu_web_set_mouse_right(x, y, down ? 1 : 0);
      this.gyroDragging = down;
      if (down) e.preventDefault();
    }
  }

  _canvasMove(e) {
    if (this.touching && this.module) {
      const [x, y] = this._canvasPos(e);
      this.module._cemu_web_set_mouse(x, y, 1);
    }
    this._updateWiimoteIrFromMouse(e);
  }

  _bindGlobal() {
    window.addEventListener("mousedown", (e) => {
      const code = "Mouse" + e.button;
      if (this.capture) {
        if (!e.target.closest?.(".bind.waiting")) {
          this.capture = null;
          this.captureBaseline = null;
          this.onCaptureCancel?.();
          return;
        }
        e.preventDefault();
        this.input(code, true);
        return;
      }
      if (e.target !== this.canvas) return;
      if (this.input(code, true)) e.preventDefault();
    });
    window.addEventListener("mouseup", (e) => {
      if (this.touching && e.button === 0 && this.module) {
        this.touching = false;
        const [x, y] = this.canvas ? this._canvasPos(e) : [0, 0];
        this.module._cemu_web_set_mouse(x, y, 0);
      }
      if (this.padTouching && e.button === 0 && this.module) {
        this.padTouching = false;
        const [x, y] = this.padCanvas ? this._padPos(e) : [0, 0];
        this.module._cemu_web_set_pad_mouse?.(x, y, 0);
      }
      if (this.gyroDragging && e.button === 2 && this.module) {
        this.gyroDragging = false;
        this._suppressCtxMenu = true;
        setTimeout(() => (this._suppressCtxMenu = false), 0);
        const [x, y] = this.canvas ? this._canvasPos(e) : [640, 360];
        this.module._cemu_web_set_mouse_right(x, y, 0);
      }
      if (this.padGyroDragging && e.button === 2 && this.module) {
        this.padGyroDragging = false;
        this._suppressCtxMenu = true;
        setTimeout(() => (this._suppressCtxMenu = false), 0);
        const [x, y] = this.padCanvas ? this._padPos(e) : [427, 240];
        this.module._cemu_web_set_pad_mouse_right?.(x, y, 0);
      }
      this.input("Mouse" + e.button, false);
    });
    window.addEventListener("contextmenu", (e) => {
      if (this.gyroDragging || this.padGyroDragging || this._suppressCtxMenu) e.preventDefault();
    });
    window.addEventListener(
      "wheel",
      (e) => {
        if (!this.capture && e.target !== this.canvas && !this.gyroDragging && !this.padGyroDragging) return;
        const code = e.deltaY < 0 ? "WheelUp" : "WheelDown";
        if (this.capture) {
          e.preventDefault();
          this.input(code, true);
          return;
        }
        if ((this.gyroDragging || this.padGyroDragging) && this.module && !this.isBound(code)) {
          e.preventDefault();
          this.module._cemu_web_add_mouse_wheel(e.deltaY < 0 ? 1 : -1);
          return;
        }
        if (e.target !== this.canvas || !this.isBound(code)) return;
        e.preventDefault();
        this.input(code, true);
        clearTimeout(this["_wheel" + code]);
        this["_wheel" + code] = setTimeout(() => this.input(code, false), 120);
      },
      { passive: false }
    );
    window.addEventListener("mousemove", (e) => {
      if (this.gyroDragging && this.module && this.canvas) {
        const [x, y] = this._canvasPos(e);
        this.module._cemu_web_set_mouse_right(x, y, 1);
      }
      if (this.padTouching && this.module && this.padCanvas) {
        const [x, y] = this._padPos(e);
        this.module._cemu_web_set_pad_mouse?.(x, y, 1);
      }
      if (this.padGyroDragging && this.module && this.padCanvas) {
        const [x, y] = this._padPos(e);
        this.module._cemu_web_set_pad_mouse_right?.(x, y, 1);
      }
      if (!this.mouseLocked) return;
      this.look.dx += e.movementX;
      this.look.dy += e.movementY;
    });
    document.addEventListener("pointerlockchange", () => {
      if (!this.mouseLocked) this._setLook(0, 0);
      this.onPointerLockChange?.(this.mouseLocked);
    });
    window.addEventListener("blur", () => this.releaseAll());
    window.addEventListener("gamepadconnected", (e) => this.onGamepadChange?.(e.gamepad, true));
    window.addEventListener("gamepaddisconnected", (e) => this.onGamepadChange?.(e.gamepad, false));
  }

  _setLook(x, y) {
    const v = { [BTN.RRight]: Math.max(0, x), [BTN.RLeft]: Math.max(0, -x), [BTN.RDown]: Math.max(0, y), [BTN.RUp]: Math.max(0, -y) };
    for (const id in v) this._sendAnalogVk(this._vk(0, +id), v[id]);
  }

  // ---------- Calibration & Test Rumble ----------

  calibrateSlot(slotIdx) {
    const slot = this.controllers[slotIdx];
    const p = this._profileFor(slotIdx);
    const st = this.getGamepadLiveState(slot?.gamepadIndex ?? 0, true);
    if (!st) return false;
    p.calOffset = { lx: st.lx, ly: st.ly, rx: st.rx, ry: st.ry };
    return true;
  }

  testRumble(slotIdx) {
    if (!navigator.getGamepads) return false;
    const slot = this.controllers[slotIdx];
    const p = this._profileFor(slotIdx);
    const pads = navigator.getGamepads();
    const gp = pads[slot?.gamepadIndex ?? 0] || [...pads].find((x) => x && x.connected);
    if (!gp?.vibrationActuator?.playEffect) return false;
    const strength = Math.max(0, Math.min(1, (p.rumbleStrength ?? 70) / 100));
    gp.vibrationActuator.playEffect("dual-rumble", {
      startDelay: 0,
      duration: 350,
      weakMagnitude: strength * 0.8,
      strongMagnitude: strength,
    }).catch(() => {});
    return true;
  }

  // ---------- HTML5 Gamepad polling ----------

  _readGpCode(gp, code, dzL, rngL, dzR, rngR, dzT, rngT, cal) {
    if (!gp || !code) return 0;
    let m;
    if ((m = code.match(/^GP_B(\d+)$/))) {
      const idx = +m[1];
      const b = gp.buttons[idx];
      if (!b) return 0;
      if (idx === 6 || idx === 7) {
        const raw = b.value || (b.pressed ? 1 : 0);
        if (raw <= dzT) return 0;
        return Math.min(1, ((raw - dzT) / Math.max(0.05, 1 - dzT)) * rngT);
      }
      return b.pressed ? 1 : (b.value > 0.35 ? b.value : 0);
    }
    if ((m = code.match(/^GP_AX(\d+)([+-])$/))) {
      const axIdx = +m[1];
      const bias = axIdx === 0 ? (cal?.lx || 0) : axIdx === 1 ? (cal?.ly || 0) : axIdx === 2 ? (cal?.rx || 0) : axIdx === 3 ? (cal?.ry || 0) : 0;
      const isRight = axIdx === 2 || axIdx === 3;
      const dz = isRight ? dzR : dzL;
      const rng = isRight ? rngR : rngL;
      const raw = (gp.axes[axIdx] || 0) - bias;
      const signed = m[2] === "+" ? raw : -raw;
      if (signed <= dz) return 0;
      return Math.min(1, ((signed - dz) / Math.max(0.05, 1 - dz)) * rng);
    }
    return 0;
  }

  _pollGamepadCapture(pads) {
    if (!this.capture || !pads) return;
    for (let pi = 0; pi < pads.length; pi++) {
      const gp = pads[pi];
      if (!gp || !gp.connected) continue;
      for (let bi = 0; bi < gp.buttons.length; bi++) {
        const down = gp.buttons[bi].pressed || gp.buttons[bi].value > 0.5;
        const key = `${pi}:B${bi}`;
        if (down && !this.captureBaseline?.has(key)) {
          const cb = this.capture;
          this.capture = null;
          this.captureBaseline = null;
          cb("GP_B" + bi);
          return;
        }
      }
      for (let ai = 0; ai < gp.axes.length; ai++) {
        const v = gp.axes[ai] || 0;
        if (Math.abs(v) > 0.65) {
          const dir = v > 0 ? "+" : "-";
          const key = `${pi}:A${ai}${dir}`;
          if (!this.captureBaseline?.has(key)) {
            const cb = this.capture;
            this.capture = null;
            this.captureBaseline = null;
            cb(`GP_AX${ai}${dir}`);
            return;
          }
        }
      }
    }
  }

  _pollGamepads(now) {
    if (!navigator.getGamepads) return;
    const pads = navigator.getGamepads();
    if (this.capture) {
      this._pollGamepadCapture(pads);
      return;
    }
    const activePads = [];
    for (let i = 0; i < pads.length; i++) if (pads[i] && pads[i].connected) activePads.push(pads[i]);
    if (!activePads.length) return;

    // Controller Hotkeys (edge-triggered across primary pad)
    if (this.onControllerHotkey) {
      const gp0 = activePads[0];
      const downNow = new Set();
      for (let bi = 0; bi < gp0.buttons.length; bi++) {
        if (gp0.buttons[bi].pressed || gp0.buttons[bi].value > 0.5) downNow.add("GP_B" + bi);
      }
      for (const code of downNow) {
        if (!this._lastGpHotkeys.has(code)) this.onControllerHotkey(code, downNow);
      }
      this._lastGpHotkeys = downNow;
    }

    if (!this.module) return;

    const doRumble = now - this._lastRumbleTick > 80;
    if (doRumble) this._lastRumbleTick = now;

    for (let slotIdx = 0; slotIdx < MAX_PLAYERS; slotIdx++) {
      const slot = this.controllers[slotIdx];
      if (!slot || slot.type === "none") continue;
      const gpIndices = this._slotGamepadIndices(slot, slotIdx, activePads);
      const slotPads = gpIndices.map((idx) => pads[idx]).filter((g) => g && g.connected);
      if (!slotPads.length) continue;

      const p = this._profileFor(slotIdx);
      const dzL = Math.max(0.01, Math.min(0.6, (p.deadzoneL ?? p.deadzone ?? 15) / 100));
      const rngL = Math.max(0.5, Math.min(1.5, (p.rangeL ?? p.range ?? 100) / 100));
      const dzR = Math.max(0.01, Math.min(0.6, (p.deadzoneR ?? p.deadzone ?? 15) / 100));
      const rngR = Math.max(0.5, Math.min(1.5, (p.rangeR ?? p.range ?? 100) / 100));
      const dzT = Math.max(0.0, Math.min(0.6, (p.deadzoneTrigger ?? 10) / 100));
      const rngT = Math.max(0.5, Math.min(1.5, (p.rangeTrigger ?? 100) / 100));
      const kbmActive = this._slotUsesKbm(slot);
      const gpMap = p.gpMap || DEFAULT_GP_MAP;

      for (let id = 1; id <= BTN.Home; id++) {
        if (id === BTN.Screen) continue;
        let srcId = id;
        if (p.swapAB) {
          if (id === BTN.A) srcId = BTN.B;
          else if (id === BTN.B) srcId = BTN.A;
          else if (id === BTN.X) srcId = BTN.Y;
          else if (id === BTN.Y) srcId = BTN.X;
        }
        const gpCode = gpMap[srcId];
        let val = 0;
        for (const gp of slotPads) {
          val = Math.max(val, this._readGpCode(gp, gpCode, dzL, rngL, dzR, rngR, dzT, rngT, p.calOffset));
        }
        const vk = this._vk(slotIdx, id);
        const kbmCode = kbmActive ? p.map[id] : null;
        const kbmDown = !!(kbmCode && this.pressed.has(kbmCode));
        const isStick = id >= BTN.LUp && id <= BTN.RRight;
        if (isStick) {
          if (slotIdx === 0 && this.mouseLocked && id >= BTN.RUp && id <= BTN.RRight && val === 0) continue;
          this._sendAnalogVk(vk, val);
          this._sendVk(vk, kbmDown);
        } else {
          this._sendVk(vk, val > 0.35 || kbmDown);
        }
      }

      if (doRumble && p.rumble !== false) {
        const rumbling = this.module._cemu_web_get_rumble?.(slotIdx);
        if (rumbling) {
          const str = Math.max(0, Math.min(1, (p.rumbleStrength ?? 70) / 100));
          for (const gp of slotPads) {
            if (gp.vibrationActuator?.playEffect) {
              gp.vibrationActuator.playEffect("dual-rumble", {
                startDelay: 0,
                duration: 120,
                weakMagnitude: str * 0.65,
                strongMagnitude: str,
              }).catch(() => {});
            }
          }
        }
      }
    }
  }

  getGamepadLiveState(gamepadIndex, raw = false) {
    if (!navigator.getGamepads) return null;
    const pads = navigator.getGamepads();
    const gp = pads[gamepadIndex];
    if (!gp || !gp.connected) return null;
    const cal = raw ? null : this.profile?.calOffset;
    return {
      id: gp.id,
      lx: (gp.axes[0] || 0) - (cal?.lx || 0),
      ly: (gp.axes[1] || 0) - (cal?.ly || 0),
      rx: (gp.axes[2] || 0) - (cal?.rx || 0),
      ry: (gp.axes[3] || 0) - (cal?.ry || 0),
      lt: gp.buttons[6]?.value || 0,
      rt: gp.buttons[7]?.value || 0,
      pressed: gp.buttons.map((b, i) => (b.pressed || b.value > 0.4 ? i : -1)).filter((i) => i >= 0),
    };
  }

  _tick(now = performance.now()) {
    requestAnimationFrame((ts) => this._tick(ts));
    this._pollGamepads(now);
    if (!this.mouseLocked || !this.module) return;
    const p = this._profileFor(0);
    const k = (p.sensitivity || 50) / 50 / 12;
    const tx = Math.max(-1, Math.min(1, this.look.dx * k));
    const ty = Math.max(-1, Math.min(1, this.look.dy * k * (p.invertY ? -1 : 1)));
    this.look.dx = this.look.dy = 0;
    this.look.x = this.look.x * 0.5 + tx * 0.5;
    this.look.y = this.look.y * 0.5 + ty * 0.5;
    if (Math.abs(this.look.x) < 0.02) this.look.x = 0;
    if (Math.abs(this.look.y) < 0.02) this.look.y = 0;
    this._setLook(this.look.x, this.look.y);
  }

  waitForInput(cb) {
    this.capture = cb;
    this.captureBaseline = new Set();
    if (navigator.getGamepads) {
      const pads = navigator.getGamepads();
      for (let pi = 0; pi < pads.length; pi++) {
        const gp = pads[pi];
        if (!gp || !gp.connected) continue;
        for (let bi = 0; bi < gp.buttons.length; bi++) {
          if (gp.buttons[bi].pressed || gp.buttons[bi].value > 0.5) this.captureBaseline.add(`${pi}:B${bi}`);
        }
        for (let ai = 0; ai < gp.axes.length; ai++) {
          const v = gp.axes[ai] || 0;
          if (Math.abs(v) > 0.65) this.captureBaseline.add(`${pi}:A${ai}${v > 0 ? "+" : "-"}`);
        }
      }
    }
  }

  cancelCapture() {
    this.capture = null;
    this.captureBaseline = null;
  }
}
