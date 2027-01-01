#!/usr/bin/env python3
"""Host-side numerical checks for air_mouse_filter (One Euro + radial deadzone)
and the new rest-baseline auto-zero pipeline in main.c.

Mirrors Firmware/src/air_mouse_filter.c and Step 3.5~4 in main.c:
  mapped rate(mdps) -> OneEuro(dps, dt=0.0096) -> rest baseline subtract
  -> radial deadzone(enter=350, exit=150 mdps) -> displacement(sens)
Run: python test_air_mouse_filter.py
"""
import math
import random

DT = 0.0096
FS = 1.0 / DT
FC_MIN, BETA, D_CUTOFF, FC_MAX, VDEAD = 2.5, 0.20, 1.5, 80.0, 10.0
DZ_ENTER, DZ_EXIT = 350.0, 150.0
REST_PEAK, REST_CALM = 1500.0, 900.0
REST_PEAK_WINDOW, REST_FRAMES, REST_SLOW_FRAMES = 60, 12, 60
SENS = 0.0003
TWO_PI = 6.28318530718


def alpha_fc(fc, dt):
    fc = max(fc, 0.01)
    tau = 1.0 / (TWO_PI * fc)
    return dt / (tau + dt)


class OneEuro:
    def __init__(self):
        self.reset()

    def reset(self):
        self.px = self.py = self.dx = self.dy = 0.0
        self.raw_px = self.raw_py = 0.0
        self.inited = False

    def _axis(self, x, p, raw_p, dp, dt):
        # Standard One Euro (Casiez 2012): derivative uses previous RAW input.
        raw_d = (x - raw_p) / dt
        ad = alpha_fc(D_CUTOFF, dt)
        ed = ad * raw_d + (1.0 - ad) * dp
        e = max(0.0, abs(ed) - VDEAD)
        fc = min(FC_MIN + BETA * e, FC_MAX)
        a = alpha_fc(fc, dt)
        y = a * x + (1.0 - a) * p
        return y, x, ed

    def step(self, x_mdps, y_mdps, dt=DT):
        x = x_mdps * 0.001
        y = y_mdps * 0.001
        if not self.inited:
            self.px, self.py = x, y
            self.raw_px, self.raw_py = x, y
            self.dx = self.dy = 0.0
            self.inited = True
        else:
            self.px, self.raw_px, self.dx = self._axis(x, self.px, self.raw_px, self.dx, dt)
            self.py, self.raw_py, self.dy = self._axis(y, self.py, self.raw_py, self.dy, dt)
        return self.px * 1000.0, self.py * 1000.0


class Pipeline:
    def __init__(self):
        self.oe = OneEuro()
        self.active = False
        self.zero_x = self.zero_y = 0.0
        self.rest_cnt = 0
        self.peak_age = REST_PEAK_WINDOW + 1
        self.pending_x = self.pending_y = 0.0

    def reset(self):
        self.oe.reset()
        self.active = False
        self.zero_x = self.zero_y = 0.0
        self.rest_cnt = 0
        self.peak_age = REST_PEAK_WINDOW + 1
        self.pending_x = self.pending_y = 0.0

    def step(self, sx, sy, rot=False):
        fx, fy = self.oe.step(sx, sy)
        ex, ey = fx - self.zero_x, fy - self.zero_y
        mag2 = ex * ex + ey * ey
        if mag2 >= REST_PEAK * REST_PEAK:
            self.peak_age = 0
            self.rest_cnt = 0
        elif self.peak_age < 0xFFFF:
            self.peak_age += 1
        if (not rot) and mag2 < REST_CALM * REST_CALM:
            self.rest_cnt += 1
            if ((self.peak_age <= REST_PEAK_WINDOW and self.rest_cnt >= REST_FRAMES)
                    or self.rest_cnt >= REST_SLOW_FRAMES):
                self.zero_x, self.zero_y = fx, fy
                self.rest_cnt = 0
                self.peak_age = REST_PEAK_WINDOW + 1
                ex = ey = mag2 = 0.0
        else:
            self.rest_cnt = 0

        mag = math.sqrt(mag2)
        if not self.active:
            if mag >= DZ_ENTER:
                self.active = True
        else:
            if mag <= DZ_EXIT:
                self.active = False
        if self.active:
            scale = (mag - DZ_EXIT) / mag if mag > DZ_EXIT else 0.0
            ox, oy = ex * scale, ey * scale
        else:
            ox = oy = 0.0
        dx, dy = ox * SENS, oy * SENS
        self.pending_x += dx
        self.pending_y += dy
        return dx, dy


def rms(xs):
    return math.sqrt(sum(x * x for x in xs) / len(xs))


def test_oneeuro_jitter_and_step():
    random.seed(7)
    raw = [0.0 + random.gauss(0, 80) for _ in range(400)]
    f = OneEuro()
    out = [f.step(v, 0.0)[0] for v in raw]
    r0, r1 = rms(raw[100:]), rms(out[100:])
    assert r1 < r0 * 0.55, (r0, r1)

    f.reset()
    outs = []
    for i in range(40):
        v = 0.0 if i < 5 else 20000.0   # 20dps step
        outs.append(f.step(v, 0.0)[0])
    # 3 frames after step should be well above 50% (low latency at high speed)
    step_at = 5
    assert outs[step_at + 2] > 12000.0, outs[step_at:step_at + 6]
    assert outs[step_at + 6] > 18500.0, outs[step_at:step_at + 8]
    print(f"[PASS] 1€ jitter RMS {r0:.1f} -> {r1:.1f} mdps; step 2f={outs[step_at+2]:.0f}, 6f={outs[step_at+6]:.0f}")


def test_oneeuro_hand_tremor_band():
    """8~12 Hz 微颤应被压掉约一半；同时 20 dps 阶跃不能变慢太多（低延迟优先）。"""
    for hz in (8.0, 10.0, 12.0):
        f = OneEuro()
        n = int(2.0 / DT)
        out = []
        for i in range(n):
            t = i * DT
            v = 1000.0 * math.sin(2 * math.pi * hz * t)
            out.append(f.step(v, 0.0)[0])
        half = out[n // 2:]
        # fundamental amplitude via quadrature demodulation
        s = sum(v * math.sin(2 * math.pi * hz * ((n // 2 + i) * DT)) for i, v in enumerate(half)) / len(half)
        c = sum(v * math.cos(2 * math.pi * hz * ((n // 2 + i) * DT)) for i, v in enumerate(half)) / len(half)
        gain = 2.0 * math.hypot(s, c) / 1000.0
        assert gain < 0.42, (hz, gain)
        print(f"  {hz:.0f}Hz tremor gain = {gain:.2f}")
    print("[PASS] 8~12Hz hand-tremor band attenuated to ~0.2-0.4 (velocity deadband blocks tremor from opening cutoff)")


def test_radial_deadzone_direction():
    p = Pipeline()
    # steady diagonal 3000,3000 mdps (> rest peak): magnitude ~4243 -> must stay 45 deg
    for _ in range(80):
        dx, dy = p.step(3000.0, 3000.0)
    assert p.active
    assert abs(dx - dy) < 0.08 * abs(dx), (dx, dy)
    assert dx > 0
    # release below exit
    for _ in range(120):
        dx, dy = p.step(80.0, 80.0)
    assert not p.active and dx == 0.0 and dy == 0.0
    print("[PASS] radial deadzone preserves diagonal direction and releases cleanly")


def test_hysteresis_and_no_axis_lock():
    # raw deadband directly via a tiny copy of C logic
    active = False

    def dz(x, y):
        nonlocal active
        mag = math.hypot(x, y)
        if not active and mag >= DZ_ENTER:
            active = True
        elif active and mag <= DZ_EXIT:
            active = False
        if not active:
            return 0.0, 0.0
        scale = (mag - DZ_EXIT) / mag
        return x * scale, y * scale

    assert dz(260, 0) == (0.0, 0.0)        # below enter
    assert dz(360, 0)[0] > 0               # enters
    assert dz(200, 0)[0] > 0               # stays (hysteresis)
    assert dz(100, 0) == (0.0, 0.0)        # exits below 150
    ox, oy = dz(2000, 400)                 # 5:1 dominant axis; minor axis NOT chopped 0.25
    assert ox > 0 and oy > 0 and abs(oy / ox - 400 / 2000) < 0.01, (ox, oy)
    assert dz(700, 700)[0] > 0             # diagonal magnitude 990 passes (old per-axis 1000 failed)
    print("[PASS] hysteresis + diagonal entry + no axis-lock distortion")


def test_rest_baseline_stops_tail_drift():
    random.seed(11)
    p = Pipeline()
    # 0.5s fast swing right (10 dps), then hand stops but gyro residual bias is +600 mdps
    for i in range(50):
        p.step(10000.0 + random.gauss(0, 50), random.gauss(0, 50))
    x_at_stop = p.pending_x
    # next 1.0s: hand still, residual drift 600 mdps (+ noise)
    for i in range(105):
        p.step(600.0 + random.gauss(0, 60), random.gauss(0, 60))
    drift = p.pending_x - x_at_stop
    # Before fix, 600 mdps residual with old exit 500 produced ~2px/s forever /
    # with 150 exit ~10px/s; now output is zeroed after ~14 frames (~135ms).
    # Stronger 5Hz/0.08 smoothing lengthens the finite deceleration tail from ~4.5px
    # to ~6.9px (all within ~0.2s after stopping a 10dps swing; not persistent drift).
    assert abs(drift) < 12.0, drift
    # After the baseline zeroed, the steady residual must produce exactly zero output.
    for _ in range(5):
        dx, dy = p.step(600.0, 0.0)
    assert abs(dx) < 1e-6 and abs(dy) < 1e-6, (dx, dy)
    # intentional new movement must wake relative to baseline: 600 residual + 3000 real
    moved = 0.0
    for _ in range(15):
        dx, _ = p.step(3600.0, 0.0)
        if p.active:
            moved += dx
    assert p.active and moved > 5.0, moved
    print(f"[PASS] stop-tail drift after 1s = {drift:.2f}px (was persistent); resume wakes, moved={moved:.1f}px")


def test_rest_baseline_does_not_eat_motion():
    p = Pipeline()
    # sustained 30 dps motion for 1s: peak age stays 0, effective rate must not zero
    dxs = []
    for _ in range(104):
        dx, _ = p.step(30000.0, 0.0)
        dxs.append(dx)
    total = sum(dxs[20:])
    assert total > 50.0, total
    assert not p.active or p.zero_x < 100.0
    print(f"[PASS] sustained motion unaffected, 0.8s displacement={total:.1f}px")


if __name__ == "__main__":
    test_oneeuro_jitter_and_step()
    test_oneeuro_hand_tremor_band()
    test_radial_deadzone_direction()
    test_hysteresis_and_no_axis_lock()
    test_rest_baseline_stops_tail_drift()
    test_rest_baseline_does_not_eat_motion()
    print("ALL PASS")