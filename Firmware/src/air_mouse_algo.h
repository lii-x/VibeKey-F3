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
    float ex[3];       /* 校准得到的 "屏幕右" 旋转轴(单位向量, 设备系, 位于 YZ 平面) */
    float ey[3];       /* 校准得到的 "屏幕上" 旋转轴(单位向量, 正交于 ex, 位于 YZ 平面) */
    float gain_x;      /* 预留横轴增益, 默认 1.0 */
    float gain_y;      /* 预留纵轴增益, 默认 1.0 */
    float roll_ref;    /* 校准姿态下绕 +X(光束轴) 的重力相位基准, rad */
    float roll_valid;  /* 1=roll_ref 有效(校准时重力在 YZ 平面可观测), 0=仅靠陀螺积分 */
} am_basis_t;

/* 重力相位可观测门限: gy²+gz² >= 0.16 (光束轴与重力夹角 ≤ ~66°) */
#define AM_ROLL_GRAV_MIN2   0.16f
/* 自动基增益: 与旧重力映射的 MOUSE_ROLL_GAIN(√2) 保持一致, 手感不变 */
#define AM_AUTO_GAIN        1.4142f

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

/*
 * 自动基: 不依赖用户划两下动作, 直接由设备系重力投影 (gy,gz) 生成
 * 与旧重力映射等价的 ex/ey (含 √2 增益):
 *   ex = normalize(gy, gz), ey = normalize(-gz, gy)  (均投影到 YZ 平面)
 * 重力 YZ 投影过小(光束轴接近竖直/与重力平行)时无绝对方位参考, 返回错误不生成。
 * 调用方负责填入 roll_ref/roll_valid。
 */
int am_basis_auto_from_gravity(float gy, float gz, am_basis_t *out);

/* 校验 flash 恢复的基数据(单位长度/正交/增益范围)。 */
int am_basis_validate(const am_basis_t *b);

/* 按校准基把三轴角速度投影为屏幕分量: sx=+右, sy=+下。输入/输出量纲一致。 */
void am_basis_map(const am_basis_t *b, float wx, float wy, float wz,
                  float *sx, float *sy);

/*
 * 带滚转补偿的基映射:
 *   roll = 当前设备相对校准姿态绕 +X(光束轴) 的滚转角(rad), 正方向为设备绕 +X 右手旋转。
 *   先把角速度按 R_x(roll) 变回校准姿态系, 再按校准基投影。
 *   这样设备绕光束轴侧转 90/180/270° 后, 同样的手腕右/上动作仍输出相同 sx/sy。
 */
void am_basis_map_roll(const am_basis_t *b, float roll,
                       float wx, float wy, float wz,
                       float *sx, float *sy);

/* 角度归一到 (-pi, pi]。 */
float am_angle_wrap(float a);

/*
 * 从设备系重力向量(gy,gz)提取绕 +X 的绝对滚转相位:
 *   roll_abs = -atan2(gz, gy), 单位 rad。
 * 重力 YZ 投影过小(|g_yz| < 0.4)时返回 0(不可观测, 输出保持为 0)。
 */
int am_roll_from_gravity(float gy, float gz, float *roll_abs);

/*
 * 旧重力映射的退化区平滑淡出。
 * den2 = gy3^2 + gz3^2 = |beam x up|^2。
 * den2 <= 0.04 完全静音, den2 >= 0.16 全速, 中间 smoothstep 过渡。
 */
float am_gravity_fade(float den2);

#endif /* __AIR_MOUSE_ALGO_H__ */