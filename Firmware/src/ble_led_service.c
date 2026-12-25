#include "rtthread.h"
#include "bf0_sibles.h"
#include "bf0_ble_gatt.h"
#include "att.h"
#include "ble_led_service.h"
#include "ws2812b.h"
#include "led.h"
#include "bt_slot.h"            /* LED 归属约定: bt_slot 独占 LED1(充电/鼠标故障), 本文件独占 LED2/3/4(app 状态灯) */
#include <string.h>


#define LOG_TAG "ble_led"
#include "ulog.h"

/* RGB colors */
#define COLOR_OFF     0x000000
#define COLOR_YELLOW  0xFFAA00
#define COLOR_GREEN   0x00FF00
#define COLOR_RED     0xFF0000
#define COLOR_WHITE   0xFFFFFF

/* 16-bit UUIDs for LED service (vendor-specific, SIG base: 0000FF00-0000-1000-8000-00805F9B34FB).
 * 改用 16-bit：空口只占 2 字节（缩短 UUID），客户端代码更简洁；
 * 必须同步改 PC 端 ble_led_worker.py（从 128-bit 字符串改为 16-bit SIG-base 展开串）。 */
#define LED_SVC_UUID_16   0xFF00
#define LED_CHAR_UUID_16  0xFF01
/* 09-03 (BLE 改建键配置): 0xFF03 = 命令特征(PC 写 CONF 命令帧);
 * 0xFF04 = 回包特征(固件 notify 响应帧)。与上位机 ble_config_worker.py 同步。 */
#define CFG_CHAR_UUID_16   0xFF03
#define CFG_RSP_UUID_16    0xFF04

/* ★ 2026-10-21: 已【移除】0xFF02 IMU 诊断特征（原 LED_DIAG_DECL / VAL / CCCD 三项）。
 * 它是 09-01 的调试用快照通道，生产不需要，而且会把 IMU 原始数据暴露在空口上。
 * 移除后属性总数 11 -> 8，后面各项索引整体前移 3 —— 因为下面的 att_db 用的是
 * 指定初始化器（[NAME] = ...），表结构与枚举自动保持一致，无需手改任何索引。
 * 客户端是按 UUID 发现特征的（不缓存 handle），所以移除不影响 0xFF01/0xFF03/0xFF04。 */
enum {
    LED_SVC_IDX,      // 0 - 服务声明索引
    LED_CHAR_DECL,    // 1 - 特征声明索引
    LED_CHAR_VAL,     // 2 - 特征值索引
    LED_CFG_DECL,     // 3 - 配置命令特征声明(09-03, BLE 改建键配置)
    LED_CFG_VAL,      // 4 - 配置命令特征值 0xFF03: 写 CONF 命令帧
    LED_CFG_RSP_DECL, // 5 - 配置回包特征声明
    LED_CFG_RSP_VAL,  // 6 - 配置回包特征值 0xFF04: notify 响应帧
    LED_CFG_RSP_CCCD, // 7 - 配置回包特征 CCCD (0x2902, notify 使能)
    LED_ATT_NB        // 8 - 属性总数
};

/* 16-bit 服务：用 struct attm_desc（非 _128），uuid 字段为 16-bit 值。
 * 不再需要 BLE_GATT_VALUE_PERM_UUID_128 —— 该标志是 128-bit 专属，16-bit 路径下不能加。
 * 服务声明 0x2800 / 特征声明 0x2803 为 GAP 标准，保持不动。 */

/* 配置通道(0xFF03 写 / 0xFF04 notify)单帧最大长度。
 * ⚠️ 必须与 ble_led_cfg_reply() 的 len 闸门【同一个来源】——
 * 早期两处各写死字面量, 扩 READ 回包时只改了 att_db, 闸门仍卡 320 ->
 * 324B 的 READ 回包被静默丢弃, 上位机表现为"已连接但操作失败"。
 * 10-05: 320→336(READ 回包 304→324 / 写帧 305→323)。 */
#define CFG_FRAME_MAX_LEN   336

static struct attm_desc led_att_db[LED_ATT_NB] = {
    /* Service declaration */
    [LED_SVC_IDX] = {
        ATT_DECL_PRIMARY_SERVICE, PERM(RD, ENABLE), 0, 0
    },
    /* Characteristic declaration */
    [LED_CHAR_DECL] = {
        ATT_DECL_CHARACTERISTIC, PERM(RD, ENABLE), 0, 0
    },
    /* Characteristic value - write only. 16-bit vendor UUID 0xFF01 */
    [LED_CHAR_VAL] = {
        LED_CHAR_UUID_16, PERM(WRITE_REQ, ENABLE) | PERM(WRITE_COMMAND, ENABLE), 0, 64
    },
    /* 09-03 配置命令特征(0xFF03): PC 写一条完整 CONF 命令帧 —— 与 USB CDC 的
     * 线上格式完全一致: [4B CONF_MAGIC][1B cmd][1B slot][2B data_len][payload]
     * (10-05: 最大 8 + 315 = 323B —— EC 按压滚动追加后 WRITE payload 297→315,
     * max_len 同步 320→336; 单帧还受 ATT MTU 限制(需 MTU>=326), 见 proj.conf
     * CONFIG_BT_L2CAP_TX_MTU=340)。固件原样投 conf_task 线程处理: 解析/落盘/回包与
     * USB 共用同一套逻辑, 保证双通道行为一致。 */
    [LED_CFG_DECL] = {
        ATT_DECL_CHARACTERISTIC, PERM(RD, ENABLE), 0, 0
    },
    [LED_CFG_VAL] = {
        CFG_CHAR_UUID_16, PERM(WRITE_REQ, ENABLE) | PERM(WRITE_COMMAND, ENABLE), 0, CFG_FRAME_MAX_LEN
    },
    /* 09-03 配置回包特征(0xFF04, notify): conf_task 处理完命令后由
     * ble_led_cfg_reply() 推一帧。帧内容随命令而异:
     *   READ  -> 324B 配置内存镜像(sizeof(key_config_storage_t),
     *            10-05 由 304 增至 324 —— EC 按压滚动尾部追加 2×9B);
     *   WRITE/RESET -> 1B 状态码(0x00=成功);
     *   INFO  -> ASCII 文本 "VibeKey-F3|<ver>|<bat>|<slot>\n"。 */
    [LED_CFG_RSP_DECL] = {
        ATT_DECL_CHARACTERISTIC, PERM(RD, ENABLE), 0, 0
    },
    [LED_CFG_RSP_VAL] = {
        CFG_RSP_UUID_16, PERM(NTF, ENABLE), PERM(RI, ENABLE), CFG_FRAME_MAX_LEN
    },
    [LED_CFG_RSP_CCCD] = {
        ATT_DESC_CLIENT_CHAR_CFG, PERM(RD, ENABLE) | PERM(WRITE_REQ, ENABLE),
        PERM(RI, ENABLE), 2
    },
};

/* ===================== 12-25: LED1~4 灯效引擎 =====================
 * 旧接口：1 字节状态 0~4（OFF / BUSY黄 / DONE绿 / ERROR红 / BLUE蓝）
 * 新接口：>=6 字节扩展帧 [0x10, effect, mask, brightness, period_lo, period_hi]
 * 硬件：LED1~4 是 4 颗单色 LED（蓝/黄/绿/红），经 led.c 的 GPTIM1 PWM 调光；
 * 所有 LED 操作统一放到 20ms 软定时器线程里执行（GATT 回调/ISR 仅改参数+启定时器）。 */
static sibles_hdl g_led_svc_handle;
static struct rt_timer g_led_timer;

static volatile uint8_t  g_led_mode = 0;          /* 0=旧状态机, 1=扩展灯效 */
static volatile uint8_t  g_legacy_state = LED_STATE_OFF;
static volatile uint8_t  g_fx_effect = LED_FX_OFF;
static volatile uint8_t  g_fx_mask = 0;
static volatile uint8_t  g_fx_brightness = 0;
static volatile uint16_t g_fx_period = 0;
static volatile rt_tick_t g_fx_start = 0;
static volatile uint8_t  g_app_override = 0;      /* 1=app 灯效接管 LED1（屏蔽充电/故障指示） */

/* 0..32 对应 sin(0..π/2)，用于呼吸灯平滑包络 */
static const uint8_t s_breath_lut[33] = {
    0, 5, 10, 15, 20, 24, 29, 34, 38, 43, 47, 51, 56, 60, 63, 67, 71,
    74, 77, 80, 83, 86, 88, 90, 92, 94, 96, 97, 98, 99, 100, 100, 100
};

uint8_t ble_led_override_active(void)
{
    return g_app_override ? 1 : 0;
}

static uint16_t fx_default_period(uint8_t effect)
{
    switch (effect) {
    case LED_FX_BLINK:          return 600;
    case LED_FX_DOUBLE_BLINK:   return 1000;
    case LED_FX_HEARTBEAT:      return 1200;
    case LED_FX_BREATHING:      return 2000;
    case LED_FX_CHASE:          return 120;
    case LED_FX_CHASE_PINGPONG: return 120;
    case LED_FX_ALTERNATE:      return 600;
    default:                    return 0;
    }
}

static int fx_is_dynamic(uint8_t effect)
{
    return effect >= LED_FX_BLINK && effect <= LED_FX_ALTERNATE;
}

/* 收集 mask 中从低到高排列的 LED 序号 */
static int fx_collect_mask(uint8_t mask, uint8_t *out)
{
    int n = 0;
    for (int i = 0; i < 4; i++) {
        if (mask & (1 << i)) out[n++] = (uint8_t)i;
    }
    return n;
}

static uint32_t fx_breath_env(uint32_t phase, uint32_t period)
{
    if (period == 0) period = 2000;
    uint32_t x = (phase * 64u) / period;
    if (x > 32u) x = 64u - x;
    if (x > 32u) x = 32u;
    return s_breath_lut[x];
}

static uint32_t fx_pulse_env(uint32_t phase, uint32_t w)
{
    if (w < 2) w = 2;
    uint32_t p = (phase * 100u) / w;
    if (p > 100u) p = 100u;
    return (p <= 50u) ? (p * 2u) : ((100u - p) * 2u);
}

static void led_timer_tick(void *param)
{
    (void)param;
    uint8_t d[4] = {0, 0, 0, 0};

    if (g_led_mode == 0) {
        /* ---- 旧 1 字节状态：保持原语义（黄/绿/红/蓝/关） ---- */
        switch (g_legacy_state) {
        case LED_STATE_BUSY:  d[1] = 100; break;
        case LED_STATE_DONE:  d[2] = 100; break;
        case LED_STATE_ERROR: d[3] = 100; break;
        case LED_STATE_BLUE:  d[0] = 100; break;
        default: break;
        }
        if (g_legacy_state == LED_STATE_BLUE) {
            for (int i = 0; i < 4; i++) led_set_brightness((uint8_t)i, d[i]);
        } else {
            /* 非蓝灯态不占用 LED1（交还充电/故障指示） */
            led_set_brightness(1, d[1]);
            led_set_brightness(2, d[2]);
            led_set_brightness(3, d[3]);
            bt_multi_resume_led1();
        }
        rt_timer_stop(&g_led_timer);
        return;
    }

    /* ---- 扩展灯效 ---- */
    uint8_t fx = g_fx_effect;
    uint8_t mask = g_fx_mask;
    uint8_t bri = g_fx_brightness;
    uint16_t period = g_fx_period;

    if (fx == LED_FX_OFF || mask == 0) {
        led_set_brightness(1, 0);
        led_set_brightness(2, 0);
        led_set_brightness(3, 0);
        g_app_override = 0;
        bt_multi_resume_led1();
        rt_timer_stop(&g_led_timer);
        return;
    }

    uint32_t now_ms = (uint32_t)(rt_tick_get() - g_fx_start) * 1000u / RT_TICK_PER_SECOND;
    uint32_t phase = (period > 0) ? (now_ms % period) : 0;
    uint8_t bits[4];
    int n = fx_collect_mask(mask, bits);
    int stop = 0;

    switch (fx) {
    case LED_FX_STEADY:
        for (int i = 0; i < 4; i++) if (mask & (1 << i)) d[i] = bri;
        stop = 1;
        break;
    case LED_FX_BLINK:
        if (phase < (uint32_t)period / 2u) {
            for (int i = 0; i < 4; i++) if (mask & (1 << i)) d[i] = bri;
        }
        break;
    case LED_FX_DOUBLE_BLINK: {
        uint32_t on = (uint32_t)period * 15u / 100u;
        uint32_t gap = (uint32_t)period * 10u / 100u;
        if (on < 2) on = 2;
        if (gap < 2) gap = 2;
        int lit = (phase < on) || (phase >= on + gap && phase < 2u * on + gap);
        if (lit) for (int i = 0; i < 4; i++) if (mask & (1 << i)) d[i] = bri;
        break;
    }
    case LED_FX_HEARTBEAT: {
        uint32_t w = (uint32_t)period * 18u / 100u;
        uint32_t gap = (uint32_t)period * 10u / 100u;
        if (w < 2) w = 2;
        if (gap < 2) gap = 2;
        uint32_t env = 0;
        if (phase < w) env = fx_pulse_env(phase, w);
        else if (phase >= w + gap && phase < 2u * w + gap)
            env = fx_pulse_env(phase - (w + gap), w);
        uint8_t v = (uint8_t)((uint32_t)bri * env / 100u);
        for (int i = 0; i < 4; i++) if (mask & (1 << i)) d[i] = v;
        break;
    }
    case LED_FX_BREATHING: {
        uint32_t env = fx_breath_env(phase, period);
        uint8_t v = (uint8_t)((uint32_t)bri * env / 100u);
        for (int i = 0; i < 4; i++) if (mask & (1 << i)) d[i] = v;
        break;
    }
    case LED_FX_CHASE: {
        if (n > 0) {
            uint32_t step = (period > 0) ? (now_ms / period) : 0;
            d[bits[step % (uint32_t)n]] = bri;
        }
        break;
    }
    case LED_FX_CHASE_PINGPONG: {
        if (n > 0) {
            uint32_t step = (period > 0) ? (now_ms / period) : 0;
            if (n == 1) {
                d[bits[0]] = bri;
            } else {
                uint32_t cycle = (uint32_t)(2 * n - 2);
                uint32_t pos = step % cycle;
                if (pos >= (uint32_t)n) pos = cycle - pos;
                d[bits[pos]] = bri;
            }
        }
        break;
    }
    case LED_FX_ALTERNATE: {
        uint8_t group = (phase < (uint32_t)period / 2u) ? (mask & 0x05) : (mask & 0x0A);
        uint8_t eff = group ? group : mask;   /* 只有单组时按整组闪 */
        for (int i = 0; i < 4; i++) if (eff & (1 << i)) d[i] = bri;
        break;
    }
    default:
        stop = 1;
        break;
    }

    /* 扩展模式下 4 颗灯都由灯效接管（未选中的显式熄灭） */
    for (int i = 0; i < 4; i++) led_set_brightness((uint8_t)i, d[i]);
    if (stop || !fx_is_dynamic(fx))
        rt_timer_stop(&g_led_timer);
}

/* GATT callbacks */
static uint8_t *led_gatts_get_cbk(uint8_t conn_idx, uint8_t idx, uint16_t *len)
{
    *len = 0;
    return NULL;
}

static uint8_t led_gatts_set_cbk(uint8_t conn_idx, sibles_set_cbk_t *para)
{
    if (para->idx == LED_CHAR_VAL && para->len >= 1) {
        if (ble_led_set_payload(para->value, para->len)) {
            rt_kprintf("[LED SVC] payload len=%u\n", (unsigned)para->len);
        }
    }
    /* 09-03 (BLE 改建键配置): 0xFF03 命令特征 —— PC 写一条 CONF 命令帧。
     * GATT 回调线程不能直接做 flash 写(与 USB ISR 同款陷阱: mutex 断言),
     * 这里只拷贝投递 conf_task 线程(USB/BLE 共用), 由它解析并回包。 */
    else if (para->idx == LED_CFG_VAL && para->len >= 8) {
        extern int conf_ble_submit(uint8_t conn_idx, const uint8_t *buf, uint16_t len);
        if (conf_ble_submit(conn_idx, para->value, para->len) != 0)
            rt_kprintf("[LED SVC] cfg submit failed (len=%u)\n", para->len);
    }
    return 0;
}

/* 09-03 (BLE 改建键配置): conf_task 线程处理完命令后的 notify 回包入口。
 * SDK sibles_write_value: acquire_tx_pkts(临界区)+同步 memcpy 到独立消息+
 * sifli_msg_send 投递, 不持有调用者 buffer, 可从任意线程调用 —— 实测结论见
 * bf0_sibles.c:298/1227。len 上限 = CFG_FRAME_MAX_LEN(与 att_db max_len 同源;
 * 09-05 由 64 放宽, 09-07 随 sizeof 276→304, 10-05 随 304→324)。
 * ⚠️ 这里的闸门若小于 att_db 的 max_len, 超长回包会【静默丢弃】且只留一行 kprintf,
 *    上位机侧表现为"已连接但操作失败"。两处务必都用 CFG_FRAME_MAX_LEN。 */
void ble_led_cfg_reply(uint8_t conn_idx, const uint8_t *data, uint16_t len)
{
    if (g_led_svc_handle == 0 || data == NULL || len == 0 || len > CFG_FRAME_MAX_LEN)
        return;
    sibles_value_t value;
    value.hdl   = g_led_svc_handle;
    value.idx   = LED_CFG_RSP_VAL;
    value.len   = len;
    value.value = (uint8_t *)(uintptr_t)data;
    if (sibles_write_value(conn_idx, &value) <= 0)
        rt_kprintf("[LED SVC] cfg reply notify failed (len=%u)\n", len);
}

void ble_led_set_state(uint8_t state)
{
    if (state > LED_STATE_BLUE) return;
    g_led_mode = 0;
    g_legacy_state = state;
    g_app_override = (state == LED_STATE_BLUE) ? 1 : 0;
    /* 不直接操作 PWM：可能从 GATT/ISR 上下文调用，交给 20ms 定时器线程执行 */
    rt_timer_start(&g_led_timer);
}

int ble_led_set_payload(const uint8_t *data, uint16_t len)
{
    if (!data || len == 0) return 0;

    /* 兼容旧接口：1 字节状态 0~4 */
    if (len == 1) {
        if (data[0] > LED_STATE_BLUE) return 0;
        ble_led_set_state(data[0]);
        return 1;
    }

    /* 扩展灯效帧：[0x10, effect, mask, brightness, period_lo, period_hi] */
    if (len >= 6 && data[0] == LED_FX_MAGIC) {
        uint8_t fx = data[1];
        if (fx > LED_FX_ALTERNATE) return 0;
        uint8_t mask = data[2] & 0x0F;
        uint8_t bri = data[3];
        uint16_t period = (uint16_t)data[4] | ((uint16_t)data[5] << 8);

        if (fx == LED_FX_OFF) {
            mask = 0; bri = 0; period = 0;
        } else {
            if (mask == 0) mask = 0x0F;
            if (bri > 100) bri = 100;
            if (fx == LED_FX_STEADY) {
                period = 0;
            } else {
                if (period == 0) period = fx_default_period(fx);
                if (period < 20) period = 20;
                if (period > 10000) period = 10000;
            }
        }

        g_led_mode = 1;
        g_fx_effect = fx;
        g_fx_mask = mask;
        g_fx_brightness = bri;
        g_fx_period = period;
        g_fx_start = rt_tick_get();
        g_app_override = (fx != LED_FX_OFF) ? 1 : 0;
        rt_timer_start(&g_led_timer);
        rt_kprintf("[LED SVC] fx=%u mask=0x%02x bri=%u period=%u\n",
                   (unsigned)fx, (unsigned)mask, (unsigned)bri, (unsigned)period);
        return 1;
    }
    return 0;
}

/* BLE 断连时停止 app 灯效并交还 LED1（充电/故障指示） */
void ble_led_turn_off(void)
{
    g_led_mode = 0;
    g_legacy_state = LED_STATE_OFF;
    g_fx_effect = LED_FX_OFF;
    g_app_override = 0;
    rt_timer_start(&g_led_timer);
    rt_kprintf("[LED SVC] turned off on disconnect\n");
}

void ble_led_service_init(void)
{
    rt_kprintf("[LED SVC] init\n");

    rt_timer_init(&g_led_timer, "led_tmr", led_timer_tick, RT_NULL,
                   rt_tick_from_millisecond(20), RT_TIMER_FLAG_PERIODIC | RT_TIMER_FLAG_SOFT_TIMER);
    /* 不主动启动：由命令启动；静态状态应用一次后自动停表省电 */
}

void ble_led_register_service(void)
{
    sibles_register_svc_t svc;
    svc.att_db    = (struct attm_desc *)&led_att_db;
    svc.num_entry = LED_ATT_NB;
    svc.sec_lvl   = PERM(SVC_AUTH, NO_AUTH);
    svc.uuid      = LED_SVC_UUID_16;
    g_led_svc_handle = sibles_register_svc(&svc);
    if (g_led_svc_handle) {
        sibles_register_cbk(g_led_svc_handle, led_gatts_get_cbk, led_gatts_set_cbk);
        rt_kprintf("[LED SVC] registered (16-bit UUID 0x%04X)\n", LED_SVC_UUID_16);
    } else {
        rt_kprintf("[LED SVC] register FAILED\n");
    }
}
