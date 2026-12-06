// Keyboard & mouse -> emulated Wii U GamePad.
// The wasm side binds every GamePad button id N to virtual key VK_BASE + N (web/src/main_web.cpp), so the
// mapping lives entirely here: physical inputs (KeyboardEvent.code, Mouse0-4, WheelUp/Down) -> button ids.
import { t } from "./i18n.js";

const VK_BASE = 0x1000;

// VPADController button ids
export const BTN = {
  A: 1, B: 2, X: 3, Y: 4, L: 5, R: 6, ZL: 7, ZR: 8, Plus: 9, Minus: 10,
  Up: 11, Down: 12, Left: 13, Right: 14, StickL: 15, StickR: 16,
  LUp: 17, LDown: 18, LLeft: 19, LRight: 20, RUp: 21, RDown: 22, RLeft: 23, RRight: 24,
  Screen: 26, Home: 27,
};

// layout of the input settings window: [group label key, [[label (literal or i18n key), id], ...]]
export const LAYOUT = [
  ["in.buttons", [["A", BTN.A], ["B", BTN.B], ["X", BTN.X], ["Y", BTN.Y], ["L", BTN.L], ["R", BTN.R], ["ZL", BTN.ZL], ["ZR", BTN.ZR], ["+", BTN.Plus], ["−", BTN.Minus], ["in.screen", BTN.Screen], ["in.home", BTN.Home]]],
  ["in.dpad", [["in.up", BTN.Up], ["in.down", BTN.Down], ["in.left", BTN.Left], ["in.right", BTN.Right]]],
  ["in.lstick", [["in.up", BTN.LUp], ["in.down", BTN.LDown], ["in.left", BTN.LLeft], ["in.right", BTN.LRight], ["in.press", BTN.StickL]]],
  ["in.rstick", [["in.up", BTN.RUp], ["in.down", BTN.RDown], ["in.left", BTN.RLeft], ["in.right", BTN.RRight], ["in.press", BTN.StickR]]],
];

const DEFAULT_MAP = {
  [BTN.A]: "KeyX", [BTN.B]: "KeyZ", [BTN.X]: "KeyS", [BTN.Y]: "KeyA",
  [BTN.L]: "KeyQ", [BTN.R]: "KeyE", [BTN.ZL]: "Digit1", [BTN.ZR]: "Digit3",
  [BTN.Plus]: "Enter", [BTN.Minus]: "Backspace", [BTN.Screen]: "Tab", [BTN.Home]: "Home",
  [BTN.Up]: "KeyT", [BTN.Down]: "KeyG", [BTN.Left]: "KeyF", [BTN.Right]: "KeyH",
  [BTN.LUp]: "ArrowUp", [BTN.LDown]: "ArrowDown", [BTN.LLeft]: "ArrowLeft", [BTN.LRight]: "ArrowRight", [BTN.StickL]: "KeyV",
  [BTN.RUp]: "KeyI", [BTN.RDown]: "KeyK", [BTN.RLeft]: "KeyJ", [BTN.RRight]: "KeyL", [BTN.StickR]: "KeyN",
};

export function defaultProfile() {
  return { map: { ...DEFAULT_MAP }, mouseLook: false, sensitivity: 50, invertY: false, touch: true };
}

// human readable name of an input code
export function codeName(code) {
  if (!code) return "";
  let m;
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

// ---------- profiles (localStorage) ----------

const STORE = "cemu.input.profiles";
const ACTIVE = "cemu.input.active";

export function loadProfiles() {
  let all = {};
  try {
    all = JSON.parse(localStorage.getItem(STORE) || "{}");
  } catch {}
  if (!all.default) all.default = defaultProfile();
  for (const k in all) all[k] = { ...defaultProfile(), ...all[k], map: { ...all[k].map } };
  return all;
}

export function saveProfiles(all) {
  localStorage.setItem(STORE, JSON.stringify(all));
}

export const getActiveName = () => localStorage.getItem(ACTIVE) || "default";
export const setActiveName = (n) => localStorage.setItem(ACTIVE, n);

// ---------- runtime mapper ----------

export class InputMapper {
  constructor() {
    this.module = null;
    this.canvas = null;
    this.profile = loadProfiles()[getActiveName()] || defaultProfile();
    this.pressed = new Set(); // physical inputs currently down
    this.buttonState = new Map(); // id -> bool sent to wasm
    this.capture = null; // (code) => void while the settings window waits for an input
    this.look = { dx: 0, dy: 0, x: 0, y: 0 };
    this.analogSent = { [BTN.RUp]: 0, [BTN.RDown]: 0, [BTN.RLeft]: 0, [BTN.RRight]: 0 };
    this.onPointerLockChange = null;
    this.onCaptureCancel = null;
    this._bindGlobal();
    requestAnimationFrame(() => this._tick());
  }

  setProfile(p) {
    this.profile = p;
    this.releaseAll();
  }

  attach(module, canvas) {
    this.module = module;
    this.canvas = canvas;
    canvas.addEventListener("mousedown", (e) => this._canvasMouse(e, true));
    canvas.addEventListener("mousemove", (e) => this._canvasMove(e));
    canvas.addEventListener("contextmenu", (e) => e.preventDefault());
  }

  get mouseLocked() {
    return this.canvas && document.pointerLockElement === this.canvas;
  }

  // ids bound to a physical input
  _idsFor(code) {
    const out = [];
    for (const [id, c] of Object.entries(this.profile.map)) if (c === code) out.push(+id);
    return out;
  }

  isBound(code) {
    return this._idsFor(code).length > 0;
  }

  _send(id, down) {
    if (this.buttonState.get(id) === down) return;
    this.buttonState.set(id, down);
    this.module?._cemu_web_set_key(VK_BASE + id, down ? 1 : 0);
  }

  _update(code) {
    for (const id of this._idsFor(code)) {
      const c = this.profile.map[id];
      this._send(id, this.pressed.has(c));
    }
  }

  // returns true when the input was bound (caller should preventDefault)
  input(code, down) {
    if (this.capture) {
      if (down) {
        const cb = this.capture;
        this.capture = null;
        cb(code);
      }
      return true;
    }
    if (!this.module) return false;
    if (down) this.pressed.add(code);
    else this.pressed.delete(code);
    const bound = this.isBound(code);
    if (bound) this._update(code);
    return bound;
  }

  releaseAll() {
    this.pressed.clear();
    this.buttonState.clear();
    this.look = { dx: 0, dy: 0, x: 0, y: 0 };
    for (const k in this.analogSent) this.analogSent[k] = 0;
    this.module?._cemu_web_release_all();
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

  _touchEnabled() {
    return this.profile.touch && !this.isBound("Mouse0") && !this.mouseLocked;
  }

  _canvasMouse(e, down) {
    if (this.capture || !this.module) return;
    if (down && this.profile.mouseLook && !this.mouseLocked && e.button === 0) {
      this.canvas.requestPointerLock?.();
      e.preventDefault();
      return;
    }
    if (e.button === 0 && this._touchEnabled()) {
      const [x, y] = this._canvasPos(e);
      this.module._cemu_web_set_mouse(x, y, down ? 1 : 0);
      this.touching = down;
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
        // mouse buttons are only captured over the waiting field; clicking elsewhere cancels
        if (!e.target.closest?.(".bind.waiting")) {
          this.capture = null;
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
      this.input("Mouse" + e.button, false);
    });
    window.addEventListener(
      "wheel",
      (e) => {
        if (!this.capture && e.target !== this.canvas) return;
        const code = e.deltaY < 0 ? "WheelUp" : "WheelDown";
        if (this.capture) {
          e.preventDefault();
          this.input(code, true);
          return;
        }
        if (!this.isBound(code)) return;
        e.preventDefault();
        this.input(code, true);
        clearTimeout(this["_wheel" + code]);
        this["_wheel" + code] = setTimeout(() => this.input(code, false), 120);
      },
      { passive: false }
    );
    window.addEventListener("mousemove", (e) => {
      if (!this.mouseLocked) return;
      this.look.dx += e.movementX;
      this.look.dy += e.movementY;
    });
    document.addEventListener("pointerlockchange", () => {
      if (!this.mouseLocked) this._setLook(0, 0);
      this.onPointerLockChange?.(this.mouseLocked);
    });
    window.addEventListener("blur", () => this.releaseAll());
  }

  _setLook(x, y) {
    const v = { [BTN.RRight]: Math.max(0, x), [BTN.RLeft]: Math.max(0, -x), [BTN.RDown]: Math.max(0, y), [BTN.RUp]: Math.max(0, -y) };
    for (const id in v) {
      if (Math.abs(v[id] - this.analogSent[id]) < 0.01) continue;
      this.analogSent[id] = v[id];
      this.module?._cemu_web_set_analog(VK_BASE + +id, v[id]);
    }
  }

  // mouse movement -> right stick, smoothed per frame
  _tick() {
    requestAnimationFrame(() => this._tick());
    if (!this.mouseLocked || !this.module) return;
    const k = (this.profile.sensitivity || 50) / 50 / 12;
    const tx = Math.max(-1, Math.min(1, this.look.dx * k));
    const ty = Math.max(-1, Math.min(1, this.look.dy * k * (this.profile.invertY ? -1 : 1)));
    this.look.dx = this.look.dy = 0;
    this.look.x = this.look.x * 0.5 + tx * 0.5;
    this.look.y = this.look.y * 0.5 + ty * 0.5;
    if (Math.abs(this.look.x) < 0.02) this.look.x = 0;
    if (Math.abs(this.look.y) < 0.02) this.look.y = 0;
    this._setLook(this.look.x, this.look.y);
  }

  // settings window: wait for the next key / mouse button / wheel
  waitForInput(cb) {
    this.capture = cb;
  }

  cancelCapture() {
    this.capture = null;
  }
}
