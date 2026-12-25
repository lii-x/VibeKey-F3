#include "ws2812b.h"
#include "rtthread.h"
#include "bf0_hal.h"
#include "drv_io.h"
#include "stdio.h"
#include "string.h"
#include "drivers/rt_drv_pwm.h"
#include "drv_rgbled.h"

#define RGBLED_NAME    "rgbled"
#define LED_COUNT      3

/* ===================== RGB 亮度硬上限 30%（12-19 起，原 15%）==================
 * C1/C2/C3 三颗 WS2812 的亮度上限锁死为 30%，超了硬件主动压到 30%，软件绕不过。
 * 注意：这是上限，不是默认亮度 —— 默认 15% 由配置层负责（见下方说明）。
 *
 * ⚠️ 只作用于 C1/C2/C3 三颗按键灯。**状态灯（LED2/3/4，走
 *    ble_led_service → rgb_led_set_color）不在此限幅范围内，保持原样**
 *    （10-04 用户明确要求"状态灯先不动它"）。
 *
 * ★★ 限幅的**唯一开关**就是下面这个宏（钳位函数与调用点都已就位）：
 *     15  = 锁死 15%（10-04 原产品要求，旧值）
 *     30  = 锁死 30%（12-19 起新上限：默认仍 15%，允许用户拉到 30%）—— 当前值
 *     100 = 取消限幅            —— 10-04 排查期间临时用过
 *   ⚠️ 这是**上限**不是默认值 —— 默认亮度 15% 由配置层决定（key_config.c 的
 *      default_config、上位机/网页的默认 rgb_brightness），与该宏相互独立。
 *   日志实况：排查期固件跑的是 100，worker 回包 `eff_bri=100`；恢复后可核对 `eff_bri`。
 *   （`dfu_device.c` 的 CONF_CMD_RGB_APPLY 回包第 2 字节就是实际生效的 bri，可直接核对）。
 *
 *   ★★ 教训（保留备查，最容易踩）：钳位对象必须是**亮度参数 bri (0~100)**，
 *   而非已缩放的颜色值。因为上游两条路径都已经先按 bri 缩放过：
 *     · 预览  dfu_device.c  rr = (r * bri) / 100
 *     · 按键  main.c        r  = (rgb_r * bri) / 100
 *   若在出灯口再压一次上限/100 就是**双重降幅**：bri=30 时
 *     255 →(上游 30%) 76 →(本处再 30%) 23  ⇒ 肉眼偏暗（10-04 踩过同类坑）
 *   正确做法 = 把 bri 钳到 ≤上限，让上游**只缩放一次**。
 *   ⇒ 上位机 `KeyConfigManager::kLedBrightnessHwCapPct` 必须与本值一致（两边各一份）。
 */
#define RGB_BRIGHTNESS_MAX_PCT   30   /* C1/C2/C3 亮度上限：12-19 起 30%（默认仍 15%）*/

/* 把亮度参数 bri 钳到 [0, 上限]。uint8 不会溢出。 */
static inline uint8_t rgb_led_cap_bri(uint8_t bri)
{
    return (bri > RGB_BRIGHTNESS_MAX_PCT) ? (uint8_t)RGB_BRIGHTNESS_MAX_PCT : bri;
}


struct rt_device *rgbled_device;
static uint32_t s_led_buffer[LED_COUNT];

/* ★ 12-19: C1/C2/C3 像素表保护锁。
 * 背景：rgb_led_show() 会被多个线程并发调用 —— 配置线程 rgb_apply_task（上位机预览）、
 * 软定时器线程 blink_cb（槽位指示闪烁）、按键线程（按下/松开）、conf/power 线程。
 * 原实现先写共享 s_led_buffer[index]、再把整块指针交给驱动 create_color_array()
 * 做 DMA 快照，中间无保护 ⇒ 两个线程交错时后一次出灯会读到"别人刚改/尚未改"的值，
 * 新点的颜色被旧值吞掉（表现为偶发某颗点了不亮）。
 * 现在：改表+快照拷贝+出灯调用在同一把锁内原子完成，帧顺序与软件状态严格一致。 */
static rt_mutex_t s_pix_mutex = RT_NULL;

/* C1/C2/C3 上一次被下发的"已限幅亮度%"，供按键路径复用（省一次除法）。
 * 仅记录，不参与出灯；状态灯不读写这里。 */
static uint8_t s_last_capped_bri[LED_COUNT] = {0, 0, 0};

/* ★ 12-25: 上位机接管标志（bit0..2 = C1..C3）。
 * 上位机通过 CONF_CMD_RGB_APPLY 点亮某颗灯后，在这里登记"该像素归上位机所有"：
 * 固件侧的按键按下/松开、按键底光刷新、槽位指示闪烁等所有 rgb_led_show() 写入
 * 一律跳过被接管的像素，直到上位机显式下发熄灭（RGB_APPLY en=0/黑色 或
 * RGB_CLEAR_ALL）才释放。解决"联动灯被物理按键按一下灭掉、且不会自己再亮"。 */
static volatile uint8_t s_host_hold_mask = 0;
static uint32_t s_host_color[LED_COUNT] = {0, 0, 0};

/* 供 dfu_device.c / main.c 调用的限幅入口（非 static，声明见 ws2812b.h） */
uint8_t rgb_led_cap_brightness(uint8_t bri) { return rgb_led_cap_bri(bri); }


struct rt_color
{
    char *color_name;
    uint32_t color;
};

static struct rt_color rgb_color_arry[] = {
    {"black", 0x000000},  {"blue", 0x0000FF}, {"green", 0x00FF00},
    {"cyan", 0x00FFFF},   {"red", 0xFF0000},  {"purple", 0xFF00FF},
    {"yellow", 0xFFFF00}, {"white", 0xFFFFFF}
};

void rgb_led_init(void)
{
    //HAL_PMU_ConfigPeriLdo(PMU_PERI_LDO3_3V3, true, true);
    
    rgbled_device = rt_device_find(RGBLED_NAME);
    if (!rgbled_device)
    {
        RT_ASSERT(0);
    }
    memset(s_led_buffer, 0, sizeof(s_led_buffer));
    memset(s_host_color, 0, sizeof(s_host_color));
    s_host_hold_mask = 0;
    if (!s_pix_mutex)
        s_pix_mutex = rt_mutex_create("rgb_pix", RT_IPC_FLAG_PRIO);
}

/* ---- 驱动出口：保持原样，**不**在此限幅 ----
 * 10-04 教训：这两个出口收到的 color 都已由调用方按 bri 缩放过了
 *   · rgb_led_set_color()  ← ble_led_service 状态灯（用户 10-04 明确要求不动）
 *   · rgb_led_set_colors() ← rgb_led_show()，值来自 s_led_buffer（已限幅）
 * 在此再压一次 = 双重降幅（bri=15 时 38 → 6，肉眼全黑）。
 * 限幅改在**参数级**（rgb_led_cap_brightness 钳 bri），见文件头。 */
void rgb_led_set_color(uint32_t color)
{
    struct rt_rgbled_configuration configuration;
    configuration.color_rgb = color;
    rt_device_control(rgbled_device, PWM_CMD_SET_COLOR, &configuration);
}

void rgb_led_set_colors(uint32_t *colors, uint16_t count)
{
    struct rt_rgbled_multi_configuration configuration;
    configuration.led_count = count;
    configuration.color_array = (rt_uint32_t *)colors;
    rt_device_control(rgbled_device, RGB_CMD_SET_MULTI_COLOR, &configuration);
}

/* 底层出灯（不检查上位机接管标志，仅供本文件内部及上位机接管接口使用） */
static void rgb_led_write(uint8_t index, uint32_t color)
{
    int locked = 0;
    if (index >= LED_COUNT) return;   /* 顺手修掉原有的越界写（`>` 应为 `>=`） */

    if (s_pix_mutex && rt_mutex_take(s_pix_mutex, RT_WAITING_FOREVER) == RT_EOK)
        locked = 1;

    s_led_buffer[index] = color;
    {
        /* 快照后再出灯：即使驱动内部释放调度/被抢占，本帧内容也对应本次调用，
         * 不会被另一线程随后写入的新值串改。 */
        uint32_t snap[LED_COUNT];
        memcpy(snap, s_led_buffer, sizeof(snap));
        rgb_led_set_colors(snap, LED_COUNT);
    }

    if (locked) rt_mutex_release(s_pix_mutex);
}

/* C1/C2/C3 单灯点亮。color 必须是"已按限幅后 bri 缩放好"的值
 * （本函数不再缩放，否则与上游重复）。
 * 上位机接管中的像素直接忽略：物理按键/槽位闪烁/配置刷新都不能把它改灭或改色。 */
void rgb_led_show(uint8_t index, uint32_t color)
{
    if (index >= LED_COUNT) return;
    if (s_host_hold_mask & (uint8_t)(1u << index))
        return;
    rgb_led_write(index, color);
}

uint8_t rgb_led_host_held(uint8_t index)
{
    if (index >= LED_COUNT) return 0;
    return (s_host_hold_mask & (uint8_t)(1u << index)) ? 1 : 0;
}

/* 上位机点亮：登记接管该像素并立即出灯（非 0 颜色才算亮；0 走 host_off） */
void rgb_led_host_show(uint8_t index, uint32_t color)
{
    if (index >= LED_COUNT) return;
    if (color == 0)
    {
        rgb_led_host_off(index);
        return;
    }
    s_host_hold_mask |= (uint8_t)(1u << index);
    s_host_color[index] = color;
    rgb_led_write(index, color);
}

/* 上位机熄灭：解除接管并灭灯，之后物理按键/配置底光可重新控制该像素 */
void rgb_led_host_off(uint8_t index)
{
    if (index >= LED_COUNT) return;
    s_host_hold_mask &= (uint8_t)~(1u << index);
    s_host_color[index] = 0;
    rgb_led_write(index, 0);
}

/* ★ 12-25: 按键底光"按下瞬时覆盖、松开恢复"。
 * 按下时即使该像素被上位机接管，也允许按键底光用自己的颜色亮一下（不改接管状态）；
 * 松开时若仍被上位机接管，则立即恢复上位机下发的颜色，而不是熄灭。 */
void rgb_led_show_key_press(uint8_t index, uint32_t color)
{
    if (index >= LED_COUNT) return;
    rgb_led_write(index, color);
}

void rgb_led_key_release(uint8_t index)
{
    if (index >= LED_COUNT) return;
    if (s_host_hold_mask & (uint8_t)(1u << index))
        rgb_led_write(index, s_host_color[index]);
    else
        rgb_led_write(index, 0);
}

/* ★ 12-19: 三颗一起灭 —— 只需一帧全 0。
 * 与 rgb_led_show() 共用 s_pix_mutex + 本地快照；一次 PWM 出灯三颗同时变色。
 * 12-25: 该命令来自上位机"全部熄灭"，同时解除三颗像素的上位机接管。 */
void rgb_led_clear_all(void)
{
    int locked = 0;
    uint32_t zeros[LED_COUNT] = {0, 0, 0};

    if (s_pix_mutex && rt_mutex_take(s_pix_mutex, RT_WAITING_FOREVER) == RT_EOK)
        locked = 1;

    s_host_hold_mask = 0;
    memset(s_host_color, 0, sizeof(s_host_color));
    memset(s_led_buffer, 0, sizeof(s_led_buffer));
    rgb_led_set_colors(zeros, LED_COUNT);

    if (locked) rt_mutex_release(s_pix_mutex);
}

/* 记录某颗灯本次用的限幅后亮度（供按键路径查询，避免重复除法） */
void rgb_led_note_bri(uint8_t index, uint8_t capped_bri)
{
    if (index < LED_COUNT) s_last_capped_bri[index] = capped_bri;
}

uint8_t rgb_led_get_bri(uint8_t index)
{
    return (index < LED_COUNT) ? s_last_capped_bri[index] : 0;
}

