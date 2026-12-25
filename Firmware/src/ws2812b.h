#ifndef __WS2812B_H__
#define __WS2812B_H__

#include <stdint.h>

void rgb_led_init(void);
void rgb_led_set_color(uint32_t color);
void rgb_led_set_colors(uint32_t *colors, uint16_t count);
void rgb_led_show(uint8_t index, uint32_t color);
/* ★ 12-19: 三颗按键灯(C1/C2/C3)同帧一次全灭：清空像素表并发一帧全 0（不再三条命令
 * 逐颗出灯）。供 CONF_CMD_RGB_CLEAR_ALL(0x07) 使用；仍持 s_pix_mutex 保证与预览/闪烁互斥。 */
void rgb_led_clear_all(void);

/* ★ 12-25: 上位机接管（C1/C2/C3）。上位机点亮后，固件侧按键/槽位闪烁等写入
 * 不再覆盖该像素，直到上位机下发熄灭解除接管。 */
uint8_t rgb_led_host_held(uint8_t index);
void rgb_led_host_show(uint8_t index, uint32_t color);
void rgb_led_host_off(uint8_t index);
/* 12-25: 按键底光按下瞬时覆盖（不改上位机接管状态）；松开后若被上位机接管则恢复上位机颜色 */
void rgb_led_show_key_press(uint8_t index, uint32_t color);
void rgb_led_key_release(uint8_t index);

/* C1/C2/C3 亮度硬上限 15%（10-04 产品要求，硬件主动降低，软件绕不过）。
 * 用法：先把【亮度参数】过一遍这个函数，再用限幅后的值去缩放颜色：
 *     uint8_t bri = rgb_led_cap_brightness(cfg->rgb_brightness);
 *     r = (cfg->rgb_r * bri) / 100;  ... 再 rgb_led_show(idx, color);
 * ⚠️ 不要在 rgb_led_show() 里再压一次颜色 —— 上游已缩放，会成双重降幅
 *    （15% → 38 → 6 ≈ 2.4%，肉眼全黑，10-04 实测踩过）。
 * ⚠️ 只作用于 C1/C2/C3 三颗按键灯；状态灯（LED2/3/4，走 rgb_led_set_color）不受此限。 */
uint8_t rgb_led_cap_brightness(uint8_t bri);

/* 记录/查询某颗灯上次用的限幅后亮度（仅记录，便于诊断/复用） */
void rgb_led_note_bri(uint8_t index, uint8_t capped_bri);
uint8_t rgb_led_get_bri(uint8_t index);

#endif
