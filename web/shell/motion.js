// Native controller & device motion (gyroscope + accelerometer) for Cemu Web.
// Supports:
//   - Sony DualSense (PS5, 0x054c:0x0ce6 / 0x0df2) over WebHID USB & Bluetooth
//   - Sony DualShock 4 (PS4, 0x054c:0x05c4 / 0x09cc / 0x0ba0) over WebHID USB & Bluetooth
//   - Nintendo Switch Pro Controller & Joy-Con (0x057e:0x2009 / 0x2006 / 0x2007) over WebHID
//   - Mobile / tablet IMU sensors via DeviceMotionEvent (with iOS requestPermission)
//
// Samples are converted to Cemu's WiiUMotionHandler convention (rad/s gyro, g accel,
// matching SDLControllerProvider.cpp & DSUControllerProvider.cpp) and streamed to
// _cemu_web_set_motion(dt, gx, gy, gz, ax, ay, az).

const DEG_TO_RAD = Math.PI / 180;
const SONY_VID = 0x054c;
const NINTENDO_VID = 0x057e;

const DS4_PIDS = new Set([0x05c4, 0x09cc, 0x0ba0]);
const DUALSENSE_PIDS = new Set([0x0ce6, 0x0df2]);
const SWITCH_PIDS = new Set([0x2009, 0x2006, 0x2007]);

const HID_FILTERS = [
  { vendorId: SONY_VID, productId: 0x0ce6 },
  { vendorId: SONY_VID, productId: 0x0df2 },
  { vendorId: SONY_VID, productId: 0x05c4 },
  { vendorId: SONY_VID, productId: 0x09cc },
  { vendorId: SONY_VID, productId: 0x0ba0 },
  { vendorId: NINTENDO_VID, productId: 0x2009 },
  { vendorId: NINTENDO_VID, productId: 0x2006 },
  { vendorId: NINTENDO_VID, productId: 0x2007 },
];

// Scale factors:
// Sony BMI055/BMI160/LSM6DSO: +-2000 deg/s full-scale -> (2000/32768) deg/s/LSB; +-4g -> 8192 LSB/g
const SONY_GYRO_SCALE = (2000 / 32768) * DEG_TO_RAD;
const SONY_ACC_SCALE = 1 / 8192;

// Nintendo Switch LSM6DS3: 0.070 deg/s/LSB (4588/65535); +-8g -> 4096 LSB/g
const SWITCH_GYRO_SCALE = (4588 / 65535) * DEG_TO_RAD;
const SWITCH_ACC_SCALE = 1 / 4096;

function readI16LE(dv, off) {
  return dv.getInt16(off, true);
}

export class MotionManager {
  constructor() {
    this.module = null;
    this.hidDevice = null;
    this.hidKind = null; // "dualsense" | "ds4" | "switch"
    this.hidSubcmdSeq = 0;
    this.deviceMotionOn = false;
    this.lastTimeMs = 0;
    this.targetPlayer = 0;
    this.gyroBias = { gx: 0, gy: 0, gz: 0 };
    this._calibrating = null; // { count, target, sx, sy, sz, resolve }
    this.live = { active: false, source: "none", name: "", gx: 0, gy: 0, gz: 0, ax: 0, ay: 0, az: 0 };
    this.onChange = null;
    this._onInputReport = (e) => this._handleHidReport(e);
    this._onDeviceMotion = (e) => this._handleDeviceMotion(e);

    if (this.supportsWebHid()) {
      navigator.hid.addEventListener("disconnect", (e) => {
        if (this.hidDevice && e.device === this.hidDevice) {
          this.disconnectWebHid();
        }
      });
    }
  }

  supportsWebHid() {
    return typeof navigator !== "undefined" && !!navigator.hid && typeof navigator.hid.requestDevice === "function";
  }

  supportsDeviceMotion() {
    return typeof window !== "undefined" && "DeviceMotionEvent" in window;
  }

  attach(module) {
    this.module = module;
  }

  setTargetPlayer(slotIdx) {
    this.targetPlayer = Math.max(0, Math.min(7, Number(slotIdx) || 0));
  }

  // Zero-bias gyro calibration: averages ~35 resting IMU samples (or resets bias if idle)
  calibrateGyro(samples = 35) {
    if (!this.hidDevice && !this.deviceMotionOn) {
      this.gyroBias = { gx: 0, gy: 0, gz: 0 };
      return Promise.resolve({ ...this.gyroBias, samples: 0 });
    }
    return new Promise((resolve) => {
      const state = { count: 0, target: Math.max(5, samples), sx: 0, sy: 0, sz: 0, resolve };
      this._calibrating = state;
      setTimeout(() => {
        if (this._calibrating === state) {
          this._calibrating = null;
          if (state.count > 0) {
            this.gyroBias = { gx: state.sx / state.count, gy: state.sy / state.count, gz: state.sz / state.count };
          }
          resolve({ ...this.gyroBias, samples: state.count });
        }
      }, 1500);
    });
  }

  _emitChange() {
    this.onChange?.(this.getStatus());
  }

  getStatus() {
    if (this.hidDevice) {
      return {
        connected: true,
        source: "webhid",
        name: this.hidDevice.productName || this.hidKind || "HID Controller",
        deviceMotionOn: this.deviceMotionOn,
      };
    }
    if (this.deviceMotionOn) {
      return {
        connected: true,
        source: "devicemotion",
        name: "DeviceMotion",
        deviceMotionOn: true,
      };
    }
    return { connected: false, source: "none", name: "", deviceMotionOn: false };
  }

  getLiveState() {
    return this.live;
  }

  // Push sample from SDL-style controller frame (X=right, Y=up, Z=toward user; gyro in rad/s, accel in g)
  // to Cemu's WiiUMotionHandler (same sign mapping as SDLControllerProvider.cpp:235-277).
  _pushSdlFrameSample(dt, sdlGx, sdlGy, sdlGz, sdlAx, sdlAy, sdlAz) {
    const rawGx = sdlGx;
    const rawGy = -sdlGy;
    const rawGz = -sdlGz;
    if (this._calibrating) {
      const c = this._calibrating;
      c.sx += rawGx; c.sy += rawGy; c.sz += rawGz;
      c.count++;
      if (c.count >= c.target) {
        this.gyroBias = { gx: c.sx / c.count, gy: c.sy / c.count, gz: c.sz / c.count };
        this._calibrating = null;
        c.resolve({ ...this.gyroBias, samples: c.count });
      }
    }
    const gx = rawGx - this.gyroBias.gx;
    const gy = rawGy - this.gyroBias.gy;
    const gz = rawGz - this.gyroBias.gz;
    const ax = -sdlAx;
    const ay = sdlAy;
    const az = sdlAz;
    this.live.active = true;
    this.live.gx = gx;
    this.live.gy = gy;
    this.live.gz = gz;
    this.live.ax = ax;
    this.live.ay = ay;
    this.live.az = az;
    if (this.targetPlayer > 0 && this.module?._cemu_web_set_player_motion) {
      this.module._cemu_web_set_player_motion(this.targetPlayer, dt, gx, gy, gz, ax, ay, az);
    } else if (this.module?._cemu_web_set_motion) {
      this.module._cemu_web_set_motion(dt, gx, gy, gz, ax, ay, az);
    }
  }

  async _sendSwitchSubcmd(device, subcmd, args = []) {
    const buf = new Uint8Array(48);
    buf[0] = (this.hidSubcmdSeq++) & 0x0f;
    // Neutral rumble data (bytes 1..8)
    buf[1] = 0x00; buf[2] = 0x01; buf[3] = 0x40; buf[4] = 0x40;
    buf[5] = 0x00; buf[6] = 0x01; buf[7] = 0x40; buf[8] = 0x40;
    buf[9] = subcmd;
    for (let i = 0; i < args.length; i++) buf[10 + i] = args[i];
    await device.sendReport(0x01, buf);
  }

  async connectWebHid() {
    if (!this.supportsWebHid()) {
      throw new Error("WebHID unsupported");
    }
    const devices = await navigator.hid.requestDevice({ filters: HID_FILTERS });
    if (!devices || !devices.length) return false;
    const dev = devices[0];
    await this.disconnectWebHid();

    if (!dev.opened) await dev.open();

    let kind = null;
    if (dev.vendorId === SONY_VID && DUALSENSE_PIDS.has(dev.productId)) kind = "dualsense";
    else if (dev.vendorId === SONY_VID && DS4_PIDS.has(dev.productId)) kind = "ds4";
    else if (dev.vendorId === NINTENDO_VID && SWITCH_PIDS.has(dev.productId)) kind = "switch";
    if (!kind) {
      try { await dev.close(); } catch {}
      throw new Error("Unsupported HID controller");
    }

    // Trigger full IMU input reports where needed (especially over Bluetooth)
    try {
      if (kind === "dualsense") {
        // Reading calibration feature report 0x05 enables Bluetooth full report 0x31 with IMU
        await dev.receiveFeatureReport(0x05);
      } else if (kind === "ds4") {
        // Reading calibration feature report 0x02 enables Bluetooth full report 0x11 with IMU
        await dev.receiveFeatureReport(0x02);
      } else if (kind === "switch") {
        // Enable 6-axis IMU (0x40) and set Standard Full Input Report 0x30 (0x03)
        await this._sendSwitchSubcmd(dev, 0x40, [0x01]);
        await new Promise((r) => setTimeout(r, 40));
        await this._sendSwitchSubcmd(dev, 0x03, [0x30]);
      }
    } catch {
      // Non-fatal: USB DualSense/DS4 stream IMU by default even if feature report fails
    }

    this.hidDevice = dev;
    this.hidKind = kind;
    this.lastTimeMs = 0;
    this.live.source = "webhid";
    this.live.name = dev.productName || kind;
    dev.addEventListener("inputreport", this._onInputReport);
    this._emitChange();
    return true;
  }

  async disconnectWebHid() {
    if (this.hidDevice) {
      try { this.hidDevice.removeEventListener("inputreport", this._onInputReport); } catch {}
      try { if (this.hidDevice.opened) await this.hidDevice.close(); } catch {}
      this.hidDevice = null;
      this.hidKind = null;
    }
    if (!this.deviceMotionOn) {
      this.live.active = false;
      this.live.source = "none";
      this.live.name = "";
      this.module?._cemu_web_clear_motion?.();
    }
    this._emitChange();
  }

  _handleHidReport(event) {
    const { reportId, data } = event;
    const now = performance.now();
    const dt = this.lastTimeMs > 0 ? Math.min(0.1, Math.max(0.001, (now - this.lastTimeMs) / 1000)) : 0.004;
    this.lastTimeMs = now;

    if (this.hidKind === "dualsense") {
      // USB report 0x01: gyro @ 15..20, accel @ 21..26
      // Bluetooth report 0x31: +1 extra header byte -> gyro @ 16..21, accel @ 22..27
      let base = -1;
      if (reportId === 0x01 && data.byteLength >= 27) base = 15;
      else if (reportId === 0x31 && data.byteLength >= 28) base = 16;
      if (base < 0) return;

      const gx = readI16LE(data, base + 0) * SONY_GYRO_SCALE;
      const gy = readI16LE(data, base + 2) * SONY_GYRO_SCALE;
      const gz = readI16LE(data, base + 4) * SONY_GYRO_SCALE;
      const ax = readI16LE(data, base + 6) * SONY_ACC_SCALE;
      const ay = readI16LE(data, base + 8) * SONY_ACC_SCALE;
      const az = readI16LE(data, base + 10) * SONY_ACC_SCALE;
      this._pushSdlFrameSample(dt, gx, gy, gz, ax, ay, az);
      return;
    }

    if (this.hidKind === "ds4") {
      // USB report 0x01: gyro @ 12..17, accel @ 18..23
      // Bluetooth report 0x11: +2 extra header bytes -> gyro @ 14..19, accel @ 20..25
      let base = -1;
      if (reportId === 0x01 && data.byteLength >= 24) base = 12;
      else if (reportId === 0x11 && data.byteLength >= 26) base = 14;
      if (base < 0) return;

      const gx = readI16LE(data, base + 0) * SONY_GYRO_SCALE;
      const gy = readI16LE(data, base + 2) * SONY_GYRO_SCALE;
      const gz = readI16LE(data, base + 4) * SONY_GYRO_SCALE;
      const ax = readI16LE(data, base + 6) * SONY_ACC_SCALE;
      const ay = readI16LE(data, base + 8) * SONY_ACC_SCALE;
      const az = readI16LE(data, base + 10) * SONY_ACC_SCALE;
      this._pushSdlFrameSample(dt, gx, gy, gz, ax, ay, az);
      return;
    }

    if (this.hidKind === "switch") {
      // Standard full report 0x30 contains 3 IMU samples (each 12 bytes at offsets 12, 24, 36)
      if (reportId !== 0x30 || data.byteLength < 48) return;
      const subDt = Math.max(0.001, dt / 3);
      for (let i = 0; i < 3; i++) {
        const off = 12 + i * 12;
        // Switch IMU frame: X=forward (away), Y=left, Z=up -> SDL frame: X=right(-Y), Y=up(Z), Z=toward(-X)
        const rawAx = readI16LE(data, off + 0) * SWITCH_ACC_SCALE;
        const rawAy = readI16LE(data, off + 2) * SWITCH_ACC_SCALE;
        const rawAz = readI16LE(data, off + 4) * SWITCH_ACC_SCALE;
        const rawGx = readI16LE(data, off + 6) * SWITCH_GYRO_SCALE;
        const rawGy = readI16LE(data, off + 8) * SWITCH_GYRO_SCALE;
        const rawGz = readI16LE(data, off + 10) * SWITCH_GYRO_SCALE;
        this._pushSdlFrameSample(subDt, -rawGy, rawGz, -rawGx, -rawAy, rawAz, -rawAx);
      }
    }
  }

  async setDeviceMotion(enabled) {
    if (!enabled) {
      if (this.deviceMotionOn) {
        window.removeEventListener("devicemotion", this._onDeviceMotion);
        this.deviceMotionOn = false;
      }
      if (!this.hidDevice) {
        this.live.active = false;
        this.live.source = "none";
        this.live.name = "";
        this.module?._cemu_web_clear_motion?.();
      }
      this._emitChange();
      return false;
    }

    if (!this.supportsDeviceMotion()) {
      throw new Error("DeviceMotionEvent unavailable");
    }
    if (typeof DeviceMotionEvent.requestPermission === "function") {
      const res = await DeviceMotionEvent.requestPermission();
      if (res !== "granted") throw new Error("Sensor permission denied");
    }
    if (!this.deviceMotionOn) {
      this.deviceMotionOn = true;
      this.lastTimeMs = 0;
      if (!this.hidDevice) {
        this.live.source = "devicemotion";
        this.live.name = "DeviceMotion";
      }
      window.addEventListener("devicemotion", this._onDeviceMotion);
    }
    this._emitChange();
    return true;
  }

  _handleDeviceMotion(e) {
    // WebHID controller takes precedence when both are active
    if (this.hidDevice) return;
    const rr = e.rotationRate;
    const acc = e.accelerationIncludingGravity;
    if (!rr && !acc) return;

    const now = performance.now();
    const dt = e.interval && e.interval > 0
      ? Math.min(0.1, Math.max(0.002, (e.interval > 1 ? e.interval / 1000 : e.interval)))
      : (this.lastTimeMs > 0 ? Math.min(0.1, Math.max(0.002, (now - this.lastTimeMs) / 1000)) : 0.016);
    this.lastTimeMs = now;

    // Raw phone portrait coords: X=right, Y=up, Z=out of screen (toward user)
    let gx = (rr?.beta || 0) * DEG_TO_RAD;
    let gy = (rr?.gamma || 0) * DEG_TO_RAD;
    let gz = (rr?.alpha || 0) * DEG_TO_RAD;
    let ax = (acc?.x || 0) / 9.80665;
    let ay = (acc?.y || 0) / 9.80665;
    let az = (acc?.z || 0) / 9.80665;

    // Rotate X/Y into current screen orientation (landscape gaming!)
    const angle = (screen.orientation?.angle ?? window.orientation ?? 0) % 360;
    if (angle === 90) {
      [gx, gy] = [gy, -gx];
      [ax, ay] = [ay, -ax];
    } else if (angle === 270 || angle === -90) {
      [gx, gy] = [-gy, gx];
      [ax, ay] = [-ay, ax];
    } else if (angle === 180 || angle === -180) {
      gx = -gx; gy = -gy;
      ax = -ax; ay = -ay;
    }

    this._pushSdlFrameSample(dt, gx, gy, gz, ax, ay, az);
  }
}
