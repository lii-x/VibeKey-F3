#include "air_mouse_algo.h"

#define AM_BASIS_MIN_ANGLE_RAD   0.12f   /* ≈ 6.9°，低于此值认为没有有效动作 */
#define AM_BASIS_MAX_ANGLE_RAD   2.60f   /* ≈ 149°，超过认为转得太多/绕圈 */
#define AM_BASIS_MAX_ABS_COS     0.50f   /* 两轴夹角须在 60°~120° 之间 */
#define AM_BASIS_GAIN_MIN        0.50f
#define AM_BASIS_GAIN_MAX        2.00f
#define AM_BASIS_VEC_LIMIT       10000.0f

float am_sqrt_approx(float x)
{
    if (!(x > 0.0f))
        return 0.0f;
    /* 1/sqrt(x) 两次牛顿迭代后取 x * inv，精度足够用于方向归一化 */
    union { float f; uint32_t i; } u;
    u.f = x;
    u.i = 0x5f3759dfu - (u.i >> 1);
    float xhalf = 0.5f * x;
    u.f = u.f * (1.5f - xhalf * u.f * u.f);
    u.f = u.f * (1.5f - xhalf * u.f * u.f);
    return x * u.f;
}

static float am_abs(float x)
{
    return (x < 0.0f) ? -x : x;
}

static int am_vec3_valid(const float v[3])
{
    for (int i = 0; i < 3; i++) {
        if (v[i] != v[i] || am_abs(v[i]) > AM_BASIS_VEC_LIMIT)
            return 0;
    }
    return 1;
}

int am_basis_build(const float rx[3], const float ry[3], am_basis_t *out)
{
    if (!out || !am_vec3_valid(rx) || !am_vec3_valid(ry))
        return AM_BASIS_ERR_ZERO;

    float n1_sq = rx[0] * rx[0] + rx[1] * rx[1] + rx[2] * rx[2];
    float n2_sq = ry[0] * ry[0] + ry[1] * ry[1] + ry[2] * ry[2];
    float n1 = am_sqrt_approx(n1_sq);
    float n2 = am_sqrt_approx(n2_sq);

    if (n1 < AM_BASIS_MIN_ANGLE_RAD || n2 < AM_BASIS_MIN_ANGLE_RAD)
        return AM_BASIS_ERR_MAG_LOW;
    if (n1 > AM_BASIS_MAX_ANGLE_RAD || n2 > AM_BASIS_MAX_ANGLE_RAD)
        return AM_BASIS_ERR_MAG_HIGH;

    float ux[3] = { rx[0] / n1, rx[1] / n1, rx[2] / n1 };
    float uy[3] = { ry[0] / n2, ry[1] / n2, ry[2] / n2 };
    float cos_xy = ux[0] * uy[0] + ux[1] * uy[1] + ux[2] * uy[2];

    if (cos_xy > AM_BASIS_MAX_ABS_COS || cos_xy < -AM_BASIS_MAX_ABS_COS)
        return AM_BASIS_ERR_ORTHO;

    /* Gram-Schmidt: ey 去除 ex 分量后归一化 */
    float ey[3] = {
        uy[0] - cos_xy * ux[0],
        uy[1] - cos_xy * ux[1],
        uy[2] - cos_xy * ux[2],
    };
    float en_sq = ey[0] * ey[0] + ey[1] * ey[1] + ey[2] * ey[2];
    float en = am_sqrt_approx(en_sq);
    if (en < 0.5f)
        return AM_BASIS_ERR_ORTHO;

    out->ex[0] = ux[0]; out->ex[1] = ux[1]; out->ex[2] = ux[2];
    out->ey[0] = ey[0] / en; out->ey[1] = ey[1] / en; out->ey[2] = ey[2] / en;
    out->gain_x = 1.0f;
    out->gain_y = 1.0f;
    return am_basis_validate(out) == AM_BASIS_OK ? AM_BASIS_OK : AM_BASIS_ERR_ORTHO;
}

int am_basis_validate(const am_basis_t *b)
{
    if (!b)
        return AM_BASIS_ERR_INVALID;
    if (!am_vec3_valid(b->ex) || !am_vec3_valid(b->ey))
        return AM_BASIS_ERR_INVALID;

    float nx_sq = b->ex[0] * b->ex[0] + b->ex[1] * b->ex[1] + b->ex[2] * b->ex[2];
    float ny_sq = b->ey[0] * b->ey[0] + b->ey[1] * b->ey[1] + b->ey[2] * b->ey[2];
    float nx = am_sqrt_approx(nx_sq);
    float ny = am_sqrt_approx(ny_sq);
    if (nx < 0.98f || nx > 1.02f || ny < 0.98f || ny > 1.02f)
        return AM_BASIS_ERR_INVALID;

    float dot = b->ex[0] * b->ey[0] + b->ex[1] * b->ey[1] + b->ex[2] * b->ey[2];
    if (dot > 0.02f || dot < -0.02f)
        return AM_BASIS_ERR_INVALID;

    if (b->gain_x != b->gain_x || b->gain_y != b->gain_y ||
        b->gain_x < AM_BASIS_GAIN_MIN || b->gain_x > AM_BASIS_GAIN_MAX ||
        b->gain_y < AM_BASIS_GAIN_MIN || b->gain_y > AM_BASIS_GAIN_MAX)
        return AM_BASIS_ERR_GAIN;

    return AM_BASIS_OK;
}

void am_basis_map(const am_basis_t *b, float wx, float wy, float wz,
                  float *sx, float *sy)
{
    if (!b || !sx || !sy) {
        if (sx) *sx = 0.0f;
        if (sy) *sy = 0.0f;
        return;
    }
    float vx = wx * b->ex[0] + wy * b->ex[1] + wz * b->ex[2];
    float vy = wx * b->ey[0] + wy * b->ey[1] + wz * b->ey[2];
    *sx = vx * b->gain_x;
    *sy = -vy * b->gain_y;   /* 屏幕 Y 向下: 校准的 "上" 动作输出负值 */
}

float am_gravity_fade(float den2)
{
    const float lo = 0.04f;
    const float hi = 0.16f;
    if (!(den2 > lo))
        return 0.0f;
    if (den2 >= hi)
        return 1.0f;
    float t = (den2 - lo) / (hi - lo);
    return t * t * (3.0f - 2.0f * t);
}