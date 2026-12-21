#ifndef __AIR_MOUSE_ALGO_H__
#define __AIR_MOUSE_ALGO_H__

#include <stdint.h>

/*
 * 空中鼠标纯数学模块。
 *
 * 设计目标:
 *  - 不依赖 RT-Thread / 传感器驱动 / libm, 可在固件与宿主单元测试中复用;
 *  - 手势基校准把设备任意握姿下的 "右/上" 旋转方向固化为两个正交基向量,
 *    运行时不依赖重力方向, 因此手机后仰、平放、侧躺、横屏都适用;
 *  - 旧重力映射接近退化区时做平滑淡出, 不再继续用不稳定的方向输出。
 */

#define AM_BASIS_PROFILE_NUM 2

typedef struct {
    float ex[3];       /* 校准得到的 "屏幕右" 旋转轴(单位向量, 设备系) */
    float ey[3];       /* 校准得到的 "屏幕上" 旋转轴(单位向量, 正交于 ex) */
    float gain_x;      /* 预留横轴增益, 默认 1.0 */
    float gain_y;      /* 预留纵轴增益, 默认 1.0 */
} am_basis_t;

/* am_basis_build 返回值 */
enum {
    AM_BASIS_OK = 0,
    AM_BASIS_ERR_ZERO = -1,       /* 样本为零/非有限 */
    AM_BASIS_ERR_MAG_LOW = -2,    /* 旋转角太小 */
    AM_BASIS_ERR_MAG_HIGH = -3,   /* 旋转角太大(可能转了一圈以上) */
    AM_BASIS_ERR_ORTHO = -4,      /* 右/上两次动作夹角不接近 90° */
    AM_BASIS_ERR_GAIN = -5,       /* 增益越界 */
    AM_BASIS_ERR_INVALID = -6,    /* 持久化数据校验失败 */
};

float am_sqrt_approx(float x);

/* 由两次动作的积分旋转向量构造正交基。输入单位: 弧度(方向 + 幅值)。 */
int am_basis_build(const float rx[3], const float ry[3], am_basis_t *out);

/* 校验 flash 恢复的基数据(单位长度/正交/增益范围)。 */
int am_basis_validate(const am_basis_t *b);

/* 按校准基把三轴角速度投影为屏幕分量: sx=+右, sy=+下。输入/输出量纲一致。 */
void am_basis_map(const am_basis_t *b, float wx, float wy, float wz,
                  float *sx, float *sy);

/*
 * 旧重力映射的退化区平滑淡出。
 * den2 = gy3^2 + gz3^2 = |beam x up|^2。
 * den2 <= 0.04 完全静音, den2 >= 0.16 全速, 中间 smoothstep 过渡。
 */
float am_gravity_fade(float den2);

#endif /* __AIR_MOUSE_ALGO_H__ */