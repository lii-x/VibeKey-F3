#ifndef __AIR_MOUSE_FILTER_H__
#define __AIR_MOUSE_FILTER_H__

#include <stdint.h>

/*
 * 空中鼠标输出级滤波/死区（纯数学，无 RTOS / libm 依赖）。
 *
 * 1) One Euro（1€）自适应低通：低速时强平滑压抖动，速度变化快时自动抬高截止频率，
 *    把高动态段的相位滞后压到 1~2 帧。参考 Casiez/Roussel/Vogel CHI 2012。
 * 2) 径向死区（radial deadband）：按向量模长判定和缩放，不再分别对 X/Y 做
 *    "先过门槛再减门槛" 与轴锁定；斜向移动不会失真，两轴不会互相吞幅度。
 */

typedef struct {
    float min_cutoff;   /* Hz: 静止/慢速截止频率 */
    float beta;         /* Hz per (unit/s): 速度对截止频率的提升 */
    float speed_deadband; /* dps/s: 速度估计死区，低于它的微颤/噪声不抬高截止频率 */
    float d_cutoff;     /* Hz: 速度估计的低通截止频率 */
    float max_cutoff;   /* Hz: 截止频率上限，防止尖峰全通 */
    float prev_x;        /* 上一帧滤波输出 */
    float prev_y;
    float raw_prev_x;    /* 上一帧原始输入（标准 1€ 的速度估计用原始差分，不用滤波输出） */
    float raw_prev_y;
    float dx_prev;
    float dy_prev;
    uint8_t inited;
} am_oneeuro_t;

typedef struct {
    uint8_t active;
} am_radial_dz_t;

void am_oneeuro_init(am_oneeuro_t *f, float min_cutoff, float beta,
                     float d_cutoff, float max_cutoff);
void am_oneeuro_reset(am_oneeuro_t *f);
void am_oneeuro_step(am_oneeuro_t *f, float x, float y, float dt,
                     float *out_x, float *out_y);

/*
 * 径向迟滞死区:
 *   未激活: |v| >= enter 进入激活;
 *   已激活: |v| <= exit 退出，否则输出 (|v|-exit) * v/|v|。
 * active 由调用方持有并跨帧保留；输出方向与输入向量一致。
 */
void am_radial_deadzone(float x, float y, am_radial_dz_t *dz,
                        float enter, float exit,
                        float *out_x, float *out_y);

#endif /* __AIR_MOUSE_FILTER_H__ */