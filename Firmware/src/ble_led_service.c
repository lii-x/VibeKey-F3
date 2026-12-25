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

/* ===================== 12-25: 通用 LED 程序播放器 =====================
 * 固件不包含任何具体灯效算法（不再写死慢闪/呼吸/跑马等）：
 *   1) 接收 App 下发的关键帧程序并播放（每帧 4 路亮度 0~100 + 时长 + 循环/插值标志）
 *   2) 兼容旧 1 字节静态状态 0~4（黄/绿/红/蓝/关）
 *   3) 直接亮度原语 [0x10, b0, b1, b2, b3] 供 App 实时控制/灯效设计器使用
 * 所有 PWM 操作统一在 20ms 软定时器线程执行（GATT/ISR 上下文只拷贝数据+启定时器）。 */
static sibles_hdl g_led_svc_handle;
static struct rt_timer g_led_timer;

typedef struct {
    uint16_t dur_ms;
    uint8_t  b[4];
} led_frame_t;

static led_frame_t s_prog[LED_PROG_MAX_FRAMES];
static volatile uint8_t  s_prog_count = 0;
static volatile uint8_t  s_prog_flags = 0;
static volatile uint32_t s_prog_total_ms = 0;
static volatile rt_tick_t s_prog_start = 0;
static volatile uint8_t  s_direct[4] = {0, 0, 0, 0};

static volatile uint8_t  g_led_mode = 0;       /* 0=旧状态, 1=直接亮度, 2=关键帧程序 */
static volatile uint8_t  g_legacy_state = LED_STATE_OFF;
static volatile uint8_t  g_app_override = 0;   /* 1=app 接管 LED1（屏蔽充电/故障指示） */

uint8_t ble_led_override_active(void)
{
    return g_app_override ? 1 : 0;
}

static void led_timer_tick(void *param)
{
    (void)param;

    if (g_led_mode == 0) {
        uint8_t d[4] = {0, 0, 0, 0};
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
            led_set_brightness(1, d[1]);
            led_set_brightness(2, d[2]);
            led_set_brightness(3, d[3]);
            bt_multi_resume_led1();
        }
        rt_timer_stop(&g_led_timer);
        return;
    }

    if (g_led_mode == 1) {
        for (int i = 0; i < 4; i++) led_set_brightness((uint8_t)i, s_direct[i]);
        rt_timer_stop(&g_led_timer);
        return;
    }

    /* ---- 关键帧程序播放（纯数据驱动，无任何具名灯效逻辑） ---- */
    uint8_t count = s_prog_count;
    uint8_t flags = s_prog_flags;
    uint32_t total = s_prog_total_ms;
    if (count == 0 || count > LED_PROG_MAX_FRAMES || total == 0) {
        rt_timer_stop(&g_led_timer);
        return;
    }

    uint32_t elapsed = (uint32_t)(rt_tick_get() - s_prog_start) * 1000u / RT_TICK_PER_SECOND;
    int loop = (flags & LED_PROG_FLAG_LOOP) ? 1 : 0;
    int interp = (flags & LED_PROG_FLAG_INTERP) ? 1 : 0;

    if (!loop && elapsed >= total) {
        led_frame_t *last = &s_prog[count - 1];
        for (int i = 0; i < 4; i++) led_set_brightness((uint8_t)i, last->b[i]);
        rt_timer_stop(&g_led_timer);
        return;
    }

    uint32_t phase = loop ? (elapsed % total) : elapsed;
    uint32_t acc = 0;
    int idx = count - 1;
    for (int i = 0; i < count; i++) {
        uint32_t dur = s_prog[i].dur_ms;
        if (phase < acc + dur) {
            idx = i;
            break;
        }
        acc += dur;
    }
    uint32_t local = phase - acc;
    led_frame_t *cur = &s_prog[idx];
    led_frame_t *prev;
    if (idx > 0)
        prev = &s_prog[idx - 1];
    else if (loop && count > 1)
        prev = &s_prog[count - 1];
    else
        prev = cur;

    uint8_t out[4];
    if (interp && idx > 0) {
        uint32_t dur = cur->dur_ms ? cur->dur_ms : 1;
        if (local > dur) local = dur;
        for (int i = 0; i < 4; i++) {
            int32_t v = (int32_t)prev->b[i]
                      + ((int32_t)cur->b[i] - (int32_t)prev->b[i]) * (int32_t)local / (int32_t)dur;
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            out[i] = (uint8_t)v;
        }
    } else if (interp && idx == 0 && loop && count > 1) {
        /* 首帧与末帧之间也做插值，保证循环衔接平滑 */
        uint32_t dur = cur->dur_ms ? cur->dur_ms : 1;
        if (local > dur) local = dur;
        for (int i = 0; i < 4; i++) {
            int32_t v = (int32_t)prev->b[i]
                      + ((int32_t)cur->b[i] - (int32_t)prev->b[i]) * (int32_t)local / (int32_t)dur;
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            out[i] = (uint8_t)v;
        }
    } else {
        for (int i = 0; i < 4; i++) out[i] = cur->b[i];
    }

    for (int i = 0; i < 4; i++) led_set_brightness((uint8_t)i, out[i]);
    if (count == 1 && !interp)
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

    /* 基础原语 1：直接设置 4 路亮度 [0x10, b0, b1, b2, b3] */
    if (data[0] == LED_PAYLOAD_SET_NOW && len == 5) {
        rt_timer_stop(&g_led_timer);
        for (int i = 0; i < 4; i++)
            s_direct[i] = (data[1 + i] > 100) ? 100 : data[1 + i];
        g_led_mode = 1;
        g_app_override = 1;
        rt_timer_start(&g_led_timer);
        return 1;
    }

    /* 基础原语 2：关键帧程序 [0x11, flags, count, (dur_lo,dur_hi,b0..b3)*count] */
    if (data[0] == LED_PAYLOAD_PROGRAM && len >= 3) {
        uint8_t flags = data[1];
        uint8_t count = data[2];
        if (count < 1 || count > LED_PROG_MAX_FRAMES) return 0;
        if ((uint32_t)len < 3u + 6u * (uint32_t)count) return 0;

        rt_timer_stop(&g_led_timer);
        uint32_t total = 0;
        for (int i = 0; i < count; i++) {
            const uint8_t *f = data + 3 + i * 6;
            uint16_t dur = (uint16_t)f[0] | ((uint16_t)f[1] << 8);
            if (dur < 10) dur = 10;
            if (dur > 30000) dur = 30000;
            s_prog[i].dur_ms = dur;
            total += dur;
            for (int j = 0; j < 4; j++)
                s_prog[i].b[j] = (f[2 + j] > 100) ? 100 : f[2 + j];
        }
        s_prog_count = count;
        s_prog_flags = flags;
        s_prog_total_ms = total;
        s_prog_start = rt_tick_get();
        g_led_mode = 2;
        g_app_override = 1;
        rt_timer_start(&g_led_timer);
        rt_kprintf("[LED SVC] prog frames=%u flags=0x%02x total=%ums\n",
                   (unsigned)count, (unsigned)flags, (unsigned)total);
        return 1;
    }
    return 0;
}

/* BLE 断连时停止 app 灯效并交还 LED1（充电/故障指示） */
void ble_led_turn_off(void)
{
    g_led_mode = 0;
    g_legacy_state = LED_STATE_OFF;
    s_prog_count = 0;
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
