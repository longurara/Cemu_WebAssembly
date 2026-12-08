// On-screen multi-touch Virtual Wii U GamePad overlay for tablets, phones, and touchscreens.
// Uses Pointer Events with setPointerCapture so simultaneous stick + face/shoulder inputs work cleanly,
// while leaving the center of the canvas unobstructed for GamePad touchscreen taps.
import { BTN } from "./input.js";

export function createVirtualGamePad(container, inputMapper) {
  let enabled = false;
  let opacity = 0.6;
  const activePointers = new Map(); // pointerId -> releaseFn

  container.innerHTML = `
    <div class="vp-top-left">
      <button type="button" class="vp-btn vp-shoulder" data-vp-btn="${BTN.ZL}">ZL</button>
      <button type="button" class="vp-btn vp-shoulder" data-vp-btn="${BTN.L}">L</button>
    </div>
    <div class="vp-top-right">
      <button type="button" class="vp-btn vp-shoulder" data-vp-btn="${BTN.R}">R</button>
      <button type="button" class="vp-btn vp-shoulder" data-vp-btn="${BTN.ZR}">ZR</button>
    </div>

    <div class="vp-bottom-left">
      <div class="vp-stick" data-vp-stick="L">
        <div class="vp-stick-nub"></div>
      </div>
      <div class="vp-dpad">
        <button type="button" class="vp-btn vp-du" data-vp-btn="${BTN.Up}">▲</button>
        <button type="button" class="vp-btn vp-dl" data-vp-btn="${BTN.Left}">◄</button>
        <button type="button" class="vp-btn vp-dr" data-vp-btn="${BTN.Right}">►</button>
        <button type="button" class="vp-btn vp-dd" data-vp-btn="${BTN.Down}">▼</button>
      </div>
    </div>

    <div class="vp-bottom-center">
      <button type="button" class="vp-btn vp-pill" data-vp-btn="${BTN.StickL}">L3</button>
      <button type="button" class="vp-btn vp-pill" data-vp-btn="${BTN.Minus}">−</button>
      <button type="button" class="vp-btn vp-pill" data-vp-btn="${BTN.Screen}">TV/Pad</button>
      <button type="button" class="vp-btn vp-pill" data-vp-btn="${BTN.Home}">Home</button>
      <button type="button" class="vp-btn vp-pill" data-vp-btn="${BTN.Mic}">Mic</button>
      <button type="button" class="vp-btn vp-pill" data-vp-btn="${BTN.Plus}">+</button>
      <button type="button" class="vp-btn vp-pill" data-vp-btn="${BTN.StickR}">R3</button>
    </div>

    <div class="vp-bottom-right">
      <div class="vp-face">
        <button type="button" class="vp-btn vp-fx" data-vp-btn="${BTN.X}">X</button>
        <button type="button" class="vp-btn vp-fy" data-vp-btn="${BTN.Y}">Y</button>
        <button type="button" class="vp-btn vp-fa" data-vp-btn="${BTN.A}">A</button>
        <button type="button" class="vp-btn vp-fb" data-vp-btn="${BTN.B}">B</button>
      </div>
      <div class="vp-stick" data-vp-stick="R">
        <div class="vp-stick-nub"></div>
      </div>
    </div>
  `;

  function bindButton(btn) {
    const id = +btn.dataset.vpBtn;
    btn.addEventListener("pointerdown", (e) => {
      e.preventDefault();
      e.stopPropagation();
      try { btn.setPointerCapture(e.pointerId); } catch {}
      btn.classList.add("pressed");
      inputMapper.setVirtualButton(id, true);
      activePointers.set(e.pointerId, () => {
        btn.classList.remove("pressed");
        inputMapper.setVirtualButton(id, false);
      });
    });
    const up = (e) => {
      e.preventDefault();
      e.stopPropagation();
      const rel = activePointers.get(e.pointerId);
      if (rel) {
        activePointers.delete(e.pointerId);
        rel();
      }
    };
    btn.addEventListener("pointerup", up);
    btn.addEventListener("pointercancel", up);
    btn.addEventListener("lostpointercapture", up);
  }

  function bindStick(stickEl) {
    const side = stickEl.dataset.vpStick;
    const nub = stickEl.querySelector(".vp-stick-nub");
    let pid = null;
    let cx = 0, cy = 0, maxR = 36;

    const updateFromClient = (clientX, clientY) => {
      const dx = clientX - cx;
      const dy = clientY - cy;
      const dist = Math.hypot(dx, dy);
      const scale = dist > maxR ? maxR / dist : 1;
      const rx = dx * scale;
      const ry = dy * scale;
      nub.style.transform = `translate(${rx.toFixed(1)}px, ${ry.toFixed(1)}px)`;
      inputMapper.setVirtualStick(side, rx / maxR, ry / maxR);
    };

    const reset = () => {
      pid = null;
      stickEl.classList.remove("pressed");
      nub.style.transform = "translate(0px, 0px)";
      inputMapper.setVirtualStick(side, 0, 0);
    };

    stickEl.addEventListener("pointerdown", (e) => {
      e.preventDefault();
      e.stopPropagation();
      if (pid !== null) return;
      pid = e.pointerId;
      try { stickEl.setPointerCapture(pid); } catch {}
      const r = stickEl.getBoundingClientRect();
      cx = r.left + r.width / 2;
      cy = r.top + r.height / 2;
      maxR = Math.max(24, r.width * 0.36);
      stickEl.classList.add("pressed");
      updateFromClient(e.clientX, e.clientY);
      activePointers.set(pid, reset);
    });

    stickEl.addEventListener("pointermove", (e) => {
      if (e.pointerId !== pid) return;
      e.preventDefault();
      e.stopPropagation();
      updateFromClient(e.clientX, e.clientY);
    });

    const up = (e) => {
      if (e.pointerId !== pid) return;
      e.preventDefault();
      e.stopPropagation();
      const rel = activePointers.get(e.pointerId);
      if (rel) {
        activePointers.delete(e.pointerId);
        rel();
      }
    };
    stickEl.addEventListener("pointerup", up);
    stickEl.addEventListener("pointercancel", up);
    stickEl.addEventListener("lostpointercapture", up);
  }

  container.querySelectorAll("[data-vp-btn]").forEach(bindButton);
  container.querySelectorAll("[data-vp-stick]").forEach(bindStick);

  function releaseAll() {
    for (const rel of activePointers.values()) rel();
    activePointers.clear();
  }

  function setEnabled(on) {
    enabled = !!on;
    container.hidden = !enabled;
    if (!enabled) releaseAll();
  }

  function setOpacity(pct) {
    opacity = Math.max(0.15, Math.min(1, (+pct || 60) / 100));
    container.style.setProperty("--vp-opacity", String(opacity));
  }

  setOpacity(60);
  return {
    setEnabled,
    setOpacity,
    isEnabled: () => enabled,
    releaseAll,
  };
}
