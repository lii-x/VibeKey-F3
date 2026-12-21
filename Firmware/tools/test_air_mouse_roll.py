#!/usr/bin/env python3
"""Host-side numerical checks for air_mouse_algo roll compensation.

Mirrors Firmware/src/air_mouse_algo.c:
  - basis vectors live in the YZ plane (beam axis = X)
  - roll_abs = -atan2(gz, gy), roll_ref recorded at calibration
  - runtime mapping rotates gyro by R_x(roll) before projection
Run: python test_air_mouse_roll.py
"""
import math
import random

MIN_ANGLE = 0.12
MAX_ANGLE = 2.60
MAX_ABS_COS = 0.50
ROLL_GRAV_MIN2 = 0.16
DEG = math.pi / 180.0


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def norm(a):
    return math.sqrt(dot(a, a))


def wrap(a):
    pi = math.pi
    two_pi = 2.0 * math.pi
    while a > pi:
        a -= two_pi
    while a <= -pi:
        a += two_pi
    return a


def rot_x(v, ang):
    c, s = math.cos(ang), math.sin(ang)
    return [v[0], v[1] * c - v[2] * s, v[1] * s + v[2] * c]


def mat_mul(A, B):
    return [[sum(A[i][k] * B[k][j] for k in range(3)) for j in range(3)] for i in range(3)]


def mat_vec(A, v):
    return [sum(A[i][k] * v[k] for k in range(3)) for i in range(3)]


def mat_T(A):
    return [[A[j][i] for j in range(3)] for i in range(3)]


def rx(a):
    c, s = math.cos(a), math.sin(a)
    return [[1, 0, 0], [0, c, -s], [0, s, c]]


def ry(a):
    c, s = math.cos(a), math.sin(a)
    return [[c, 0, s], [0, 1, 0], [-s, 0, c]]


def rz(a):
    c, s = math.cos(a), math.sin(a)
    return [[c, -s, 0], [s, c, 0], [0, 0, 1]]


def build(rx_v, ry_v):
    n1, n2 = norm(rx_v), norm(ry_v)
    if n1 < MIN_ANGLE or n2 < MIN_ANGLE:
        return "low", None
    if n1 > MAX_ANGLE or n2 > MAX_ANGLE:
        return "high", None
    p1 = [0.0, rx_v[1], rx_v[2]]
    p2 = [0.0, ry_v[1], ry_v[2]]
    pn1, pn2 = norm(p1), norm(p2)
    if pn1 < MIN_ANGLE or pn2 < MIN_ANGLE:
        return "low", None
    if pn1 > MAX_ANGLE or pn2 > MAX_ANGLE:
        return "high", None
    ux = [0.0, p1[1] / pn1, p1[2] / pn1]
    uy = [0.0, p2[1] / pn2, p2[2] / pn2]
    c = dot(ux, uy)
    if abs(c) > MAX_ABS_COS:
        return "ortho", None
    ey = [uy[i] - c * ux[i] for i in range(3)]
    en = norm(ey)
    if en < 0.5:
        return "ortho", None
    ey = [x / en for x in ey]
    return "ok", {"ex": ux, "ey": ey, "gain_x": 1.0, "gain_y": 1.0}


def basis_map_roll(b, roll, w):
    c, s = math.cos(roll), math.sin(roll)
    wy_cal = w[1] * c - w[2] * s
    wz_cal = w[1] * s + w[2] * c
    vx = w[0] * b["ex"][0] + wy_cal * b["ex"][1] + wz_cal * b["ex"][2]
    vy = w[0] * b["ey"][0] + wy_cal * b["ey"][1] + wz_cal * b["ey"][2]
    return vx * b["gain_x"], -vy * b["gain_y"]


def roll_from_gravity(gy, gz):
    den2 = gy * gy + gz * gz
    if den2 < ROLL_GRAV_MIN2:
        return False, 0.0
    return True, -math.atan2(gz, gy)


def main():
    random.seed(7)

    # Calibration posture: body == world, beam X horizontal, gravity down = -Z.
    # ex (right axis) = world up (+Z), ey (up axis) = -Y  (close to real device data).
    ex_true = [0.0, 0.0, 1.0]
    ey_true = [0.0, -1.0, 0.0]
    # user strokes include 15% roll-around-X noise + cross coupling
    rx_cal = [0.15 * 0.8, 0.0, 0.8]
    ry_cal = [0.10 * 0.7, -0.7, 0.08 * 0.8]   # cross-coupled + roll noise on X
    status, b = build(rx_cal, ry_cal)
    assert status == "ok", status
    assert abs(b["ex"][0]) < 1e-9 and abs(b["ey"][0]) < 1e-9
    assert abs(dot(b["ex"], b["ey"])) < 1e-9
    assert abs(b["ex"][2] - 1.0) < 0.01 and abs(b["ey"][1] + 1.0) < 0.01, b
    print("1. build projects out beam-axis roll noise: PASS", b)

    g_world_down = [0.0, 0.0, -1.0]
    g_cal = g_world_down[:]                       # body == world at calibration
    ok, roll_ref = roll_from_gravity(g_cal[1], g_cal[2])
    assert ok and abs(roll_ref - math.pi / 2) < 1e-6, roll_ref

    # 2. Pure roll around beam axis 0/90/180/270: axes and gains stay identical.
    # World-fixed semantic axes = ex_true / ey_true; expected body gyro = R^T * world.
    for roll_deg in (0, 30, 90, 180, 270, -90, -135):
        roll = roll_deg * DEG
        R = rx(roll)                              # device->world (pure roll about +X)
        g_body = mat_vec(mat_T(R), g_world_down)
        ok, ra = roll_from_gravity(g_body[1], g_body[2])
        assert ok, roll_deg
        roll_est = wrap(ra - roll_ref)
        assert abs(wrap(roll_est - roll)) < 1e-6, (roll_deg, roll_est / DEG)
        w_right = mat_vec(mat_T(R), [1000.0 * x for x in ex_true])
        w_up = mat_vec(mat_T(R), [800.0 * x for x in ey_true])
        w_diag = [a + c for a, c in zip(w_right, w_up)]
        sx, sy = basis_map_roll(b, roll_est, w_right)
        assert abs(sx - 1000) < 20 and abs(sy) < 20, (roll_deg, sx, sy)
        sx, sy = basis_map_roll(b, roll_est, w_up)
        assert abs(sx) < 20 and abs(sy + 800) < 20, (roll_deg, sx, sy)
        sx, sy = basis_map_roll(b, roll_est, w_diag)
        assert abs(sx - 1000) < 30 and abs(sy + 800) < 30, (roll_deg, sx, sy)
    print("2. pure roll 0/30/90/180/270/-90/-135 invariant: PASS")

    # 3. Gravity phase only depends on roll, not beam pitch/yaw. For arbitrary
    # beam pointing R0 = Rz(yaw)*Ry(pitch), rolling the device intrinsically
    # about its own beam axis gives body gyro w' = R_x(-roll) * w0 and gravity
    # g' = R_x(-roll) * g0. Roll tracking must restore the exact same sx/sy.
    for pitch_deg, yaw_deg in ((25, 0), (0, 40), (-20, 30), (40, -35)):
        R0 = mat_mul(rz(yaw_deg * DEG), ry(pitch_deg * DEG))
        g0 = mat_vec(mat_T(R0), g_world_down)
        ok0, ra0 = roll_from_gravity(g0[1], g0[2])
        assert ok0 and abs(wrap(ra0 - roll_ref)) < 1e-6, (pitch_deg, yaw_deg, ra0 / DEG)
        # arbitrary wrist motion in body YZ (mixture of right/up)
        w0 = [0.0, -300.0, 700.0]
        ref = basis_map_roll(b, 0.0, w0)
        assert ref[0] > 300 and ref[1] < -100, ref
        for roll_deg in (0, 90, 180, 270, -90):
            roll = roll_deg * DEG
            g_roll = rot_x(g0, -roll)             # body coords after intrinsic +roll
            w_roll = rot_x(w0, -roll)
            ok, ra = roll_from_gravity(g_roll[1], g_roll[2])
            assert ok, (pitch_deg, roll_deg, g_roll)
            roll_est = wrap(ra - roll_ref)
            assert abs(wrap(roll_est - roll)) < 1e-6, (pitch_deg, yaw_deg, roll_deg, roll_est / DEG)
            out = basis_map_roll(b, roll_est, w_roll)
            assert abs(out[0] - ref[0]) < 1e-3 and abs(out[1] - ref[1]) < 1e-3, (pitch_deg, yaw_deg, roll_deg, out, ref)
    print("3. gravity phase roll-only; beam pointing + roll invariance: PASS")

    # 4. Degenerate gravity (beam axis parallel to gravity: g_yz ~ 0): gravity
    # phase is unavailable, gyro integration around +X carries the roll instead.
    w0 = [0.0, -300.0, 700.0]
    ref = basis_map_roll(b, 0.0, w0)
    for roll_deg in (0, 90, 180, 270):
        roll_true = wrap(roll_deg * DEG)
        g_body = [1.0, 0.0, 0.0]                  # beam X parallel to gravity: den2=0
        ok, _ = roll_from_gravity(g_body[1], g_body[2])
        assert not ok                                   # degenerate: no gravity phase
        # simulate gyro integration while user rolls device by roll_true in 20 steps
        roll_est = 0.0
        steps = 20
        dt = 0.0096
        if roll_true != 0:
            w_roll = roll_true / (steps * dt)           # body +X roll rate
            for _ in range(steps):
                roll_est = wrap(roll_est + w_roll * dt)
        assert abs(wrap(roll_est - roll_true)) < 1e-6, (roll_deg, roll_est / DEG)
        w_body = rot_x(w0, -roll_true)
        out = basis_map_roll(b, roll_est, w_body)
        assert abs(out[0] - ref[0]) < 1e-3 and abs(out[1] - ref[1]) < 1e-3, (roll_deg, out, ref)
    print("4. degenerate gravity -> gyro-only roll tracking: PASS")

    # 5. Gravity correction pulls a drifted roll estimate back to truth.
    true_roll = 90 * DEG
    R = rx(true_roll)
    g_body = mat_vec(mat_T(R), g_world_down)
    ok, ra = roll_from_gravity(g_body[1], g_body[2])
    assert ok
    target = wrap(ra - roll_ref)
    est = true_roll + 25 * DEG                  # 25 deg gyro drift
    for _ in range(200):
        est = wrap(est + wrap(target - est) * 0.04)
    assert abs(wrap(est - true_roll)) < 0.5 * DEG, est / DEG
    print("5. gravity phase corrects gyro drift: PASS", round(wrap(est - true_roll) / DEG, 4), "deg residual")

    # 6. Rejection cases
    assert build([0.8, 0, 0], [0, 0.5, 0])[0] == "low"       # pure beam roll is not a valid stroke
    assert build([0.01, 0, 0], [0, 0.5, 0])[0] == "low"
    assert build([3, 0, 0], [0, 0.5, 0])[0] == "high"
    assert build([0, 0.5, 0], [0, 0.4, 0])[0] == "ortho"
    print("6. invalid stroke rejection: PASS")

    # 7. roll_from_gravity threshold boundary (den2 >= 0.16)
    assert not roll_from_gravity(0.2, 0.2)[0]     # 0.08 < 0.16
    assert roll_from_gravity(0.3, 0.3)[0]         # 0.18 >= 0.16
    assert roll_from_gravity(0.0, 0.5)[0]
    print("7. gravity observability threshold: PASS")

    # 8. Auto basis from gravity: equivalent to legacy gravity mapping (same
    # axes and sqrt(2) gain) in the observable region, and roll tracking still
    # holds for arbitrary roll. This removes the two-stroke manual calibration
    # whenever gravity is observable.
    def auto_basis(gy, gz):
        den2 = gy * gy + gz * gz
        if den2 < ROLL_GRAV_MIN2:
            return None
        n = math.sqrt(den2)
        ex = [0.0, gy / n, gz / n]
        ey = [0.0, -gz / n, gy / n]
        return {"ex": ex, "ey": ey, "gain_x": 1.4142, "gain_y": 1.4142}

    def legacy_gravity_map(gy, gz, w, gain=1.4142):
        den = math.sqrt(gy * gy + gz * gz)
        # main.c: yaw=(wy*gy+wz*gz)/den, pitch=-1*(wz*gy-wy*gz)/den
        sx = gain * (w[1] * gy + w[2] * gz) / den
        sy = gain * (w[1] * gz - w[2] * gy) / den
        return sx, sy

    assert auto_basis(0.2, 0.2) is None              # degenerate rejected
    assert auto_basis(0.3, 0.3) is not None
    for pitch_deg, yaw_deg in ((0, 0), (25, 0), (0, 40), (-20, 30), (40, -35)):
        R0 = mat_mul(rz(yaw_deg * DEG), ry(pitch_deg * DEG))
        g0 = mat_vec(mat_T(R0), g_world_down)
        ab = auto_basis(g0[1], g0[2])
        assert ab is not None and abs(dot(ab["ex"], ab["ey"])) < 1e-9
        ok0, ra0 = roll_from_gravity(g0[1], g0[2])
        assert ok0, (pitch_deg, yaw_deg)
        w0 = [0.0, -300.0, 700.0]
        ref_legacy = legacy_gravity_map(g0[1], g0[2], w0)
        ref_auto = basis_map_roll(ab, 0.0, w0)
        assert abs(ref_auto[0] - ref_legacy[0]) < 1e-3 and abs(ref_auto[1] - ref_legacy[1]) < 1e-3, \
            (pitch_deg, yaw_deg, ref_auto, ref_legacy)
        # after arbitrary roll about beam axis, auto basis tracks roll; result
        # must equal legacy mapping evaluated on current gravity (same axes, no
        # direction flip/cross-axis at 90/180/270).
        for roll_deg in (0, 90, 180, 270, -90):
            roll = roll_deg * DEG
            g_roll = rot_x(g0, -roll)
            w_roll = rot_x(w0, -roll)
            ok, ra = roll_from_gravity(g_roll[1], g_roll[2])
            assert ok
            out = basis_map_roll(ab, wrap(ra - ra0), w_roll)
            legacy_now = legacy_gravity_map(g_roll[1], g_roll[2], w_roll)
            assert abs(out[0] - legacy_now[0]) < 0.05 and abs(out[1] - legacy_now[1]) < 0.05, \
                (pitch_deg, yaw_deg, roll_deg, out, legacy_now)
    print("8. auto basis == legacy gravity mapping + side-roll invariant: PASS")

    # 9. Arbitrary orientation changes (pitch/yaw/roll): direct gravity phase
    # tracking must keep auto basis identical to legacy gravity mapping, even
    # when body gyro w_x is contaminated by yaw/pitch coupling (tilted beam).
    R0 = mat_mul(rz(20 * DEG), ry(25 * DEG))
    g0 = mat_vec(mat_T(R0), g_world_down)
    ab0 = auto_basis(g0[1], g0[2])
    assert ab0 is not None
    ok0, ra0 = roll_from_gravity(g0[1], g0[2])
    assert ok0
    random.seed(11)
    for _ in range(200):
        pitch = random.uniform(-40, 40) * DEG
        yaw = random.uniform(-180, 180) * DEG
        roll = random.uniform(-180, 180) * DEG
        R = mat_mul(rz(yaw), mat_mul(ry(pitch), rx(roll)))
        g = mat_vec(mat_T(R), g_world_down)
        ok, ra = roll_from_gravity(g[1], g[2])
        if not ok:
            continue
        w = [random.uniform(-800, 800) for _ in range(3)]
        roll_est = wrap(ra - ra0)   # exactly what direct gravity-phase update gives
        out = basis_map_roll(ab0, roll_est, w)
        leg = legacy_gravity_map(g[1], g[2], w)
        assert abs(out[0] - leg[0]) < 0.05 and abs(out[1] - leg[1]) < 0.05, \
            (pitch / DEG, yaw / DEG, roll / DEG, out, leg)
        # pure world-yaw wrist motion: body w_x is nonzero when beam is tilted,
        # yet mapping must still match gravity mapping (no cross-axis from w_x).
        wyaw = mat_vec(mat_T(R), [0.0, 0.0, 900.0])
        out2 = basis_map_roll(ab0, roll_est, wyaw)
        leg2 = legacy_gravity_map(g[1], g[2], wyaw)
        assert abs(out2[0] - leg2[0]) < 0.05 and abs(out2[1] - leg2[1]) < 0.05, \
            (pitch / DEG, yaw / DEG, roll / DEG, out2, leg2)
    print("9. arbitrary tilt/yaw/roll == legacy mapping (direct gravity phase): PASS")

    print("ALL ROLL COMPENSATION CHECKS PASSED")


if __name__ == "__main__":
    main()