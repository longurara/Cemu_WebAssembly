// Keyboard, mouse & HTML5 Gamepad -> emulated Wii U controllers (Controllers 1..4).
// The wasm side binds every button id N on player P to virtual key VK_BASE + P * VK_STRIDE + N
// (web/src/main_web.cpp), so remapping and multi-player work cleanly without rewriting XML profiles.
import { t } from "./i18n.js";

const VK_BASE = 0x1000;
const VK_STRIDE = 0x40;
export const MAX_PLAYERS = 4;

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

// Standard W3C Gamepad API mapping (Xbox / DualSense / DS4 / Switch Pro / XInput)
// Default matches physical Wii U diamond positions: East(B1)=A, South(B0)=B, North(B3)=X, West(B2)=Y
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
    deadzone: 15, // percent (0..50)
    range: 100,   // percent (50..150)
    rumble: true,
    swapAB: false,
  };
}

export function defaultControllers(legacyType = "gamepad") {
  return [
    { type: legacyType === "pro" ? "pro" : "gamepad", api: "both", gamepadIndex: 0, profile: "default" },
    { type: "none", api: "gamepad", gamepadIndex: 1, profile: "default" },
    { type: "none", api: "gamepad", gamepadIndex: 2, profile: "default" },
    { type: "none", api: "gamepad", gamepadIndex: 3, profile: "default" },
  ];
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

// human readable name of an input code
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
    all[k] = {
      ...def,
      ...all[k],
      map: { ...all[k].map },
      gpMap: all[k].gpMap ? { ...all[k].gpMap } : { ...DEFAULT_GP_MAP },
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
    if (Array.isArray(raw) && raw.length === MAX_PLAYERS) {
      return raw.map((c, i) => ({
        ...def[i],
        ...c,
        type: CTRL_TYPES.includes(c?.type) ? c.type : def[i].type,
        api: ["kbm", "gamepad", "both"].includes(c?.api) ? c.api : def[i].api,
        gamepadIndex: Number.isInteger(c?.gamepadIndex) ? c.gamepadIndex : i,
        profile: c?.profile || "default",
      }));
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
    if (pads[i] && pads[i].connected) out.push({ index: i, id: pads[i].id, buttons: pads[i].buttons.length, axes: pads[i].axes.length });
  }
  return out;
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
    this.pressed = new Set(); // physical keyboard/mouse inputs currently down
    this.buttonState = new Map(); // vkCode -> bool sent to wasm
    this.analogSent = new Map(); // vkCode -> float sent to wasm
    this.capture = null; // (code) => void while the settings window waits for an input
    this.captureBaseline = null;
    this.look = { dx: 0, dy: 0, x: 0, y: 0 };
    this.onlyGamepad = false;
    this.touching = false;
    this.padTouching = false;
    this.gyroDragging = false;
    this._suppressCtxMenu = false;
    this._lastRumbleTick = 0;
    this.onPointerLockChange = null;
    this.onCaptureCancel = null;
    this.onGamepadChange = null;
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
    this.releaseAll();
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
    this._syncScreen();
  }

  attachPadCanvas(padCanvas) {
    if (!padCanvas || this.padCanvas === padCanvas) return;
    this.padCanvas = padCanvas;
    padCanvas.addEventListener("mousedown", (e) => {
      if (this.capture || !this.module || e.button !== 0) return;
      const [x, y] = this._padPos(e);
      this.module._cemu_web_set_pad_mouse?.(x, y, 1);
      this.padTouching = true;
      e.preventDefault();
    });
    padCanvas.addEventListener("mousemove", (e) => {
      if (!this.padTouching || !this.module) return;
      const [x, y] = this._padPos(e);
      this.module._cemu_web_set_pad_mouse?.(x, y, 1);
    });
    padCanvas.addEventListener("contextmenu", (e) => e.preventDefault());
  }

  setOnlyGamepad(on) {
    this.onlyGamepad = !!on;
    this._syncScreen();
  }

  _vk(playerIdx, id) {
    return VK_BASE + playerIdx * VK_STRIDE + id;
  }

  _syncScreen() {
    const p0 = this._profileFor(0);
    const code = p0.map[BTN.Screen];
    const held = !!(code && this.pressed.has(code));
    // XOR: in Only GamePad mode, GamePad stays primary and holding Tab temporarily peeks at TV
    this._sendVk(this._vk(0, BTN.Screen), this.onlyGamepad !== held);
  }

  get mouseLocked() {
    return this.canvas && document.pointerLockElement === this.canvas;
  }

  _kbmSlotIndices() {
    const out = [];
    for (let i = 0; i < MAX_PLAYERS; i++) {
      const c = this.controllers[i];
      if (c && c.type !== "none" && (c.api === "kbm" || c.api === "both")) out.push(i);
    }
    return out;
  }

  // ids bound to a physical keyboard/mouse input on a given player slot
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

  // returns true when the input was bound (caller should preventDefault)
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
    this.module?._cemu_web_release_all();
    if (this.onlyGamepad) this._syncScreen();
  }

  // ---------- mouse ----------

  _canvasPos(e) {
    // map to the 1280x720 window the emulator renders into, respecting object-fit: contain letterboxing
    const r = this.canvas.getBoundingClientRect();
    const fill = getComputedStyle(this.canvas).objectFit === "fill";
    let w = r.width, h = r.height, ox = 0, oy = 0;
    if (!fill) {
      const s = Math.min(r.width / 16, r.height / 9);
      w = 16 * s;
      h = 9 * s;
      ox = (r.width - w) / 2;
      oy = (r.height - h) / 2;
    }
    const x = Math.round(((e.clientX - r.left - ox) / w) * 1280);
    const y = Math.round(((e.clientY - r.top - oy) / h) * 720);
    return [Math.max(0, Math.min(1279, x)), Math.max(0, Math.min(719, y))];
  }

  _padPos(e) {
    const r = this.padCanvas.getBoundingClientRect();
    const x = Math.round(((e.clientX - r.left) / Math.max(1, r.width)) * 854);
    const y = Math.round(((e.clientY - r.top) / Math.max(1, r.height)) * 480);
    return [Math.max(0, Math.min(853, x)), Math.max(0, Math.min(479, y))];
  }

  _touchEnabled() {
    const p = this._profileFor(0);
    return p.touch && !this.isBound("Mouse0") && !this.mouseLocked;
  }

  _gyroEnabled() {
    const p = this._profileFor(0);
    return p.gyro !== false && !this.isBound("Mouse2") && !this.mouseLocked;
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
      this.input("Mouse" + e.button, false);
    });
    window.addEventListener("contextmenu", (e) => {
      if (this.gyroDragging || this._suppressCtxMenu) e.preventDefault();
    });
    window.addEventListener(
      "wheel",
      (e) => {
        if (!this.capture && e.target !== this.canvas && !this.gyroDragging) return;
        const code = e.deltaY < 0 ? "WheelUp" : "WheelDown";
        if (this.capture) {
          e.preventDefault();
          this.input(code, true);
          return;
        }
        if (this.gyroDragging && this.module && !this.isBound(code)) {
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

  // ---------- HTML5 Gamepad polling ----------

  _readGpCode(gp, code, dz, range) {
    if (!gp || !code) return 0;
    let m;
    if ((m = code.match(/^GP_B(\d+)$/))) {
      const b = gp.buttons[+m[1]];
      if (!b) return 0;
      return b.pressed ? 1 : (b.value > 0.35 ? b.value : 0);
    }
    if ((m = code.match(/^GP_AX(\d+)([+-])$/))) {
      const raw = gp.axes[+m[1]] || 0;
      const signed = m[2] === "+" ? raw : -raw;
      if (signed <= dz) return 0;
      return Math.min(1, ((signed - dz) / Math.max(0.05, 1 - dz)) * range);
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
    if (!this.module) return;
    const activePads = [];
    for (let i = 0; i < pads.length; i++) if (pads[i] && pads[i].connected) activePads.push(pads[i]);
    if (!activePads.length) return;

    const doRumble = now - this._lastRumbleTick > 80;
    if (doRumble) this._lastRumbleTick = now;

    for (let slotIdx = 0; slotIdx < MAX_PLAYERS; slotIdx++) {
      const slot = this.controllers[slotIdx];
      if (!slot || slot.type === "none" || (slot.api !== "gamepad" && slot.api !== "both")) continue;
      const gp = pads[slot.gamepadIndex]?.connected ? pads[slot.gamepadIndex] : (slotIdx === 0 ? activePads[0] : null);
      if (!gp) continue;
      const p = this._profileFor(slotIdx);
      const dz = Math.max(0.02, Math.min(0.5, (p.deadzone ?? 15) / 100));
      const range = Math.max(0.5, Math.min(1.5, (p.range ?? 100) / 100));
      const kbmActive = slot.api === "both";
      const gpMap = p.gpMap || DEFAULT_GP_MAP;

      for (let id = 1; id <= BTN.Home; id++) {
        if (id === BTN.Screen) continue;
        // optional Nintendo A<->B / X<->Y face-button swap
        let srcId = id;
        if (p.swapAB) {
          if (id === BTN.A) srcId = BTN.B;
          else if (id === BTN.B) srcId = BTN.A;
          else if (id === BTN.X) srcId = BTN.Y;
          else if (id === BTN.Y) srcId = BTN.X;
        }
        const gpCode = gpMap[srcId];
        const val = this._readGpCode(gp, gpCode, dz, range);
        const vk = this._vk(slotIdx, id);
        const kbmCode = kbmActive ? p.map[id] : null;
        const kbmDown = !!(kbmCode && this.pressed.has(kbmCode));
        const isStick = id >= BTN.LUp && id <= BTN.RRight;
        if (isStick) {
          // If mouse-look is actively locked on slot 0 right stick, don't overwrite it with 0
          if (slotIdx === 0 && this.mouseLocked && id >= BTN.RUp && id <= BTN.RRight && val === 0) continue;
          this._sendAnalogVk(vk, val);
          this._sendVk(vk, kbmDown);
        } else {
          this._sendVk(vk, val > 0.35 || kbmDown);
        }
      }

      // Rumble feedback via GamepadHapticActuator
      if (doRumble && p.rumble !== false && gp.vibrationActuator?.playEffect) {
        const rumbling = this.module._cemu_web_get_rumble?.(slotIdx);
        if (rumbling) {
          gp.vibrationActuator.playEffect("dual-rumble", {
            startDelay: 0, duration: 120, weakMagnitude: 0.45, strongMagnitude: 0.65,
          }).catch(() => {});
        }
      }
    }
  }

  getGamepadLiveState(gamepadIndex) {
    if (!navigator.getGamepads) return null;
    const pads = navigator.getGamepads();
    const gp = pads[gamepadIndex];
    if (!gp || !gp.connected) return null;
    return {
      id: gp.id,
      lx: gp.axes[0] || 0,
      ly: gp.axes[1] || 0,
      rx: gp.axes[2] || 0,
      ry: gp.axes[3] || 0,
      pressed: gp.buttons.map((b, i) => (b.pressed || b.value > 0.4 ? i : -1)).filter((i) => i >= 0),
    };
  }

  // per-frame poll: mouse-look smoothing + HTML5 Gamepad sticks/buttons/rumble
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

  // settings window: wait for the next key / mouse button / wheel / gamepad button or axis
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
