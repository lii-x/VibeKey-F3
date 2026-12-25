#ifndef __LED_H__
#define __LED_H__

#include "bf0_hal.h"

// #define BSP_LED1_PIN          30
// #define BSP_LED2_PIN          31
// #define BSP_LED3_PIN          32
// #define BSP_LED4_PIN          28

#define BSP_LED1_ACTIVE_HIGH  GPIO_PIN_SET
#define BSP_LED2_ACTIVE_HIGH  GPIO_PIN_SET
#define BSP_LED3_ACTIVE_HIGH  GPIO_PIN_SET
#define BSP_LED4_ACTIVE_HIGH  GPIO_PIN_SET

/* LED1~4 单色指示灯（蓝/黄/绿/红）硬件 PWM 亮度控制（12-25）。
 * 底层用 GPTIM1 的 4 个通道（PA5~PA8 经 PINR 路由）输出 PWM；
 * 若 PWM 设备不可用则自动退回原有 GPIO 开关。 */
#define LED_IDX_COUNT 4

void led_init(void);
void led_status(uint8_t pin, uint8_t mode);
void led_status_mutex(uint8_t pin, uint8_t status);

/* 0~3 对应 LED1~LED4，percent=0~100（0=灭，100=最亮） */
void led_set_brightness(uint8_t idx, uint8_t percent);
uint8_t led_get_brightness(uint8_t idx);

/* 深睡唤醒后重建 GPTIM1 时钟/引脚复用/PWM 输出（幂等） */
void led_pwm_reinit_after_wake(void);

#endif /* __LED_H__ */
