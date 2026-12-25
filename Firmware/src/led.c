#include "led.h"
#include "rtconfig.h"
#include "bf0_hal.h"
#include "drv_io.h"
#include "bf0_hal_pinmux.h"
#include <rtthread.h>
#include "drivers/rt_drv_pwm.h"

/* LED1~4 (PA5~PA8) 用 GPTIM1 的 CH1~CH4 输出 1kHz PWM 调光。
 * 旧代码是普通 GPIO 开关；12-25 起支持亮度/呼吸/心跳等效果。
 * pwmt1 设备不可用时自动退回 GPIO（仅开关，亮度>0 即点亮）。 */
#define LED_PWM_PERIOD_NS  1000000u

static const uint8_t s_led_pins[LED_IDX_COUNT] = {
    BSP_LED1_PIN, BSP_LED2_PIN, BSP_LED3_PIN, BSP_LED4_PIN
};
static const uint8_t s_led_active[LED_IDX_COUNT] = {
    BSP_LED1_ACTIVE, BSP_LED2_ACTIVE, BSP_LED3_ACTIVE, BSP_LED4_ACTIVE
};

static struct rt_device_pwm *s_led_pwm = RT_NULL;
static uint8_t s_led_duty[LED_IDX_COUNT] = {0, 0, 0, 0};

static int led_pin_to_idx(uint8_t pin)
{
    for (int i = 0; i < LED_IDX_COUNT; i++) {
        if (s_led_pins[i] == pin) return i;
    }
    return -1;
}

static void led_gpio_init(void)
{
    GPIO_InitTypeDef GPIO_InitStruct;
    GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT;
    GPIO_InitStruct.Pull = GPIO_NOPULL;
    for (int i = 0; i < LED_IDX_COUNT; i++) {
        GPIO_InitStruct.Pin = s_led_pins[i];
        HAL_GPIO_Init(hwp_gpio1, &GPIO_InitStruct);
        HAL_PIN_Set(PAD_PA00 + s_led_pins[i], GPIO_A0 + s_led_pins[i], PIN_NOPULL, 1);
        HAL_GPIO_WritePin(hwp_gpio1, s_led_pins[i], !s_led_active[i]);
    }
}

static void led_pwm_configure_pins(void)
{
    for (int i = 0; i < LED_IDX_COUNT; i++) {
        HAL_PIN_Set(PAD_PA00 + s_led_pins[i], GPTIM1_CH1 + i, PIN_NOPULL, 1);
    }
}

static void led_pwm_apply_duty(int idx)
{
    uint32_t pulse = (uint32_t)((uint64_t)LED_PWM_PERIOD_NS * s_led_duty[idx] / 100u);
    if (s_led_pwm) {
        rt_pwm_set(s_led_pwm, idx + 1, LED_PWM_PERIOD_NS, pulse);
    } else {
        HAL_GPIO_WritePin(hwp_gpio1, s_led_pins[idx],
                          (s_led_duty[idx] > 0) ? s_led_active[idx] : !s_led_active[idx]);
    }
}

void led_init(void)
{
    if (!s_led_pwm)
        s_led_pwm = (struct rt_device_pwm *)rt_device_find("pwmt1");

    if (s_led_pwm) {
        HAL_RCC_EnableModule(RCC_MOD_GPTIM1);
        led_pwm_configure_pins();
        for (int i = 0; i < LED_IDX_COUNT; i++) {
            s_led_duty[i] = 0;
            rt_pwm_set(s_led_pwm, i + 1, LED_PWM_PERIOD_NS, 0);
            rt_pwm_enable(s_led_pwm, i + 1);
        }
    } else {
        led_gpio_init();
    }
}

void led_pwm_reinit_after_wake(void)
{
    if (!s_led_pwm) return;
    HAL_RCC_EnableModule(RCC_MOD_GPTIM1);
    led_pwm_configure_pins();
    for (int i = 0; i < LED_IDX_COUNT; i++) {
        uint32_t pulse = (uint32_t)((uint64_t)LED_PWM_PERIOD_NS * s_led_duty[i] / 100u);
        rt_pwm_set(s_led_pwm, i + 1, LED_PWM_PERIOD_NS, pulse);
        rt_pwm_enable(s_led_pwm, i + 1);
    }
}

void led_set_brightness(uint8_t idx, uint8_t percent)
{
    if (idx >= LED_IDX_COUNT) return;
    if (percent > 100) percent = 100;
    if (s_led_duty[idx] == percent) return;
    s_led_duty[idx] = percent;
    led_pwm_apply_duty(idx);
}

uint8_t led_get_brightness(uint8_t idx)
{
    return (idx < LED_IDX_COUNT) ? s_led_duty[idx] : 0;
}

void led_status(uint8_t pin, uint8_t mode)
{
    int idx = led_pin_to_idx(pin);
    if (idx < 0) return;
    led_set_brightness((uint8_t)idx, mode ? 100 : 0);
}

void led_status_mutex(uint8_t pin, uint8_t status)
{
    led_set_brightness(1, 0);   /* LED2 */
    led_set_brightness(2, 0);   /* LED3 */
    led_set_brightness(3, 0);   /* LED4 */
    if (status) led_status(pin, status);
}
