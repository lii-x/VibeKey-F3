/*
 * 蓝牙 OTA 传输层 (详见 ble_ota_service.h 头注释里的协议说明)
 *
 * 线程模型:
 *   - ota_gatts_set_cbk()   : BLE 协议栈线程。只做解析/校验/入队(q_write)与
 *                             把待发通知投进 s_mq, 不碰 flash、不做阻塞等待。
 *   - ble_ota_thread("bota"): 从 s_mq 取通知帧调 sibles_write_value 下发。
 *   - ota_flash_task()      : (dfu_device.c) 擦写/CRC/型号校验, 通过
 *                             ble_ota_on_progress/complete/fail 回报。
 *   - ota_idle_check()      : (main.c 1s 定时) 空闲超时后调 ble_ota_on_timeout()。
 */
#include "rtthread.h"
#include "bf0_hal.h"
#include "bf0_sibles.h"
#include "bf0_ble_gap.h"
#include "bf0_ble_gatt.h"
#include "bf0_ble_common.h"
#include "att.h"
#include "ble_ota_service.h"
#include "ble_app.h"
#include <string.h>

#define LOG_TAG "ble_ota"
#include "ulog.h"

#define OTA_CTRL_MAX_LEN    16      /* 控制帧/通知帧最大长度 (ACK 12B 最大) */
#define OTA_DATA_MAX_LEN    524     /* = ATT MTU 527 - 3; 12-23: 360→524 (与 Windows 协商到的 MTU 对齐, chunk=520) */

enum {
    OTA_SVC_IDX,        /* 0 - 服务声明 */
    OTA_CTRL_DECL,      /* 1 - 0xFF11 特征声明 */
    OTA_CTRL_VAL,       /* 2 - 0xFF11 控制命令(写) + 通知(notify) */
    OTA_CTRL_CCCD,      /* 3 - 0xFF11 CCCD */
    OTA_DATA_DECL,      /* 4 - 0xFF12 特征声明 */
    OTA_DATA_VAL,       /* 5 - 0xFF12 数据(WRITE_COMMAND) */
    OTA_ATT_NB
};

/* 服务级 sec_lvl = PERM(SVC_AUTH, UNAUTH): 要求【加密链路】(不要求 MITM)。
 * 手机/电脑经 HOGP 配对后链路本就是加密的; 未加密主机的写请求会被 ATT 直接拒绝。 */
static struct attm_desc ota_att_db[OTA_ATT_NB] = {
    [OTA_SVC_IDX] = {
        ATT_DECL_PRIMARY_SERVICE, PERM(RD, ENABLE), 0, 0
    },
    [OTA_CTRL_DECL] = {
        ATT_DECL_CHARACTERISTIC, PERM(RD, ENABLE), 0, 0
    },
    [OTA_CTRL_VAL] = {
        BLE_OTA_CTRL_UUID_16,
        PERM(WRITE_REQ, ENABLE) | PERM(NTF, ENABLE),
        0, OTA_CTRL_MAX_LEN
    },
    [OTA_CTRL_CCCD] = {
        ATT_DESC_CLIENT_CHAR_CFG,
        PERM(RD, ENABLE) | PERM(WRITE_REQ, ENABLE) | PERM(WP, UNAUTH),
        PERM(RI, ENABLE), 2
    },
    [OTA_DATA_DECL] = {
        ATT_DECL_CHARACTERISTIC, PERM(RD, ENABLE), 0, 0
    },
    [OTA_DATA_VAL] = {
        BLE_OTA_DATA_UUID_16,
        PERM(WRITE_COMMAND, ENABLE),
        0, OTA_DATA_MAX_LEN
    },
};

/* ---------------- 状态 ---------------- */
static sibles_hdl s_svc_handle = 0;
static volatile uint8_t  s_state = BLE_OTA_ST_IDLE;
static volatile uint8_t  s_conn_idx = 0xFF;
static volatile uint8_t  s_notify_on = 0;
static volatile uint16_t s_mtu = 23;              /* 未交换前按最小 MTU 23 保守计 */
static volatile uint32_t s_body_size = 0;         /* START 声明的固件体长度 */
static volatile uint32_t s_expected = 0;          /* 已入队的固件流偏移(body + 4B CRC 尾) */
static volatile uint32_t s_last_credit_acked = 0; /* 上次 CREDIT 告知的 acked */
static uint32_t s_last_credit_tick = 0;

/* ---------------- 通知队列 + 线程 ---------------- */
struct ota_ntf_msg {
    uint8_t len;
    uint8_t buf[OTA_CTRL_MAX_LEN];
};
static struct rt_messagequeue *s_mq = RT_NULL;

static void ntf_post(const uint8_t *buf, uint8_t len)
{
    if (!s_mq || len == 0 || len > OTA_CTRL_MAX_LEN)
        return;
    struct ota_ntf_msg m;
    m.len = len;
    memcpy(m.buf, buf, len);
    if (rt_mq_send(s_mq, &m, sizeof(m)) != RT_EOK)
        rt_kprintf("[BLE OTA] ntf queue full, drop evt 0x%02x\n", buf[0]);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t chunk_max_now(void)
{
    if (s_mtu <= 7)
        return 0;
    uint32_t c = ((uint32_t)s_mtu - 3u - 4u) & ~3u;   /* 去掉 ATT 头 3B 与 offset 4B, 4 字节对齐 */
    if (c > (OTA_DATA_MAX_LEN - 4u))
        c = OTA_DATA_MAX_LEN - 4u;
    return (uint16_t)c;
}

static void send_ack(uint8_t status, uint32_t window_end, uint16_t chunk_max)
{
    uint8_t f[12];
    f[0] = BLE_OTA_EVT_ACK;
    f[1] = status;
    put32(&f[2], 0);            /* offset 恒为 0: START 即从头开始 */
    put32(&f[6], window_end);
    f[10] = (uint8_t)chunk_max;
    f[11] = (uint8_t)(chunk_max >> 8);
    ntf_post(f, sizeof(f));
}

static void send_error(uint8_t code)
{
    uint8_t f[2] = { BLE_OTA_EVT_ERROR, code };
    rt_kprintf("[BLE OTA] ERROR 0x%02x\n", code);
    ntf_post(f, sizeof(f));
}

/* CREDIT: acked = 已落盘固件体字节, window_end = acked + W(空闲态 0), state = 会话状态 */
static void send_credit(void)
{
    uint32_t acked = ota_ble_acked();
    uint8_t st = s_state;
    uint32_t win;
    if (st == BLE_OTA_ST_RECEIVING) {
        win = acked + BLE_OTA_WINDOW;
    } else {
        acked = 0;
        win = 0;
    }
    uint8_t f[10];
    f[0] = BLE_OTA_EVT_CREDIT;
    put32(&f[1], acked);
    put32(&f[5], win);
    f[9] = st;
    s_last_credit_acked = acked;
    s_last_credit_tick = rt_tick_get();
    ntf_post(f, sizeof(f));
}

static void send_resync(uint32_t expected)
{
    uint8_t f[5];
    f[0] = BLE_OTA_EVT_RESYNC;
    put32(&f[1], expected);
    ntf_post(f, sizeof(f));
}

static void ble_ota_thread(void *param)
{
    (void)param;
    struct ota_ntf_msg m;
    while (1) {
        if (rt_mq_recv(s_mq, &m, sizeof(m), RT_WAITING_FOREVER) != RT_EOK)
            continue;
        if (!s_svc_handle || s_conn_idx == 0xFF)
            continue;
        sibles_value_t v;
        v.hdl = s_svc_handle;
        v.idx = OTA_CTRL_VAL;
        v.len = m.len;
        v.value = m.buf;
        if (sibles_write_value(s_conn_idx, &v) <= 0)
            rt_kprintf("[BLE OTA] notify evt 0x%02x failed (tx pool busy?)\n", m.buf[0]);
    }
}

/* ---------------- 控制命令处理 (BLE 协议栈线程) ---------------- */
static void handle_start(uint8_t conn_idx, const uint8_t *p, uint16_t len)
{
    if (len < 9) {
        send_error(BLE_OTA_ERR_BAD_STREAM);
        return;
    }
    uint32_t body = get32(&p[1]);
    uint32_t crc = get32(&p[5]);

    if (s_mtu < BLE_OTA_MTU_MIN || chunk_max_now() < 64) {
        rt_kprintf("[BLE OTA] START rejected: mtu=%u too small (need >= %u)\n", s_mtu, BLE_OTA_MTU_MIN);
        send_error(BLE_OTA_ERR_MTU_TOO_SMALL);
        return;
    }
    /* 电量闸门: 电量读数无效(驱动未就绪)时不拦, 避免刚开机无法升级 */
    if (app_battery_valid() && app_get_battery_percent() < BLE_OTA_LOW_BAT_PCT) {
        rt_kprintf("[BLE OTA] START rejected: low battery %u%%\n", app_get_battery_percent());
        send_error(BLE_OTA_ERR_LOW_BAT);
        return;
    }

    int r = ota_ble_begin(body);
    if (r != 0) {
        rt_kprintf("[BLE OTA] START rejected: ota_ble_begin=%d\n", r);
        send_error((uint8_t)r);
        return;
    }

    s_body_size = body;
    s_expected = 0;
    s_last_credit_acked = 0;
    s_last_credit_tick = rt_tick_get();
    s_conn_idx = conn_idx;
    s_state = BLE_OTA_ST_RECEIVING;

    /* 先锁参数再 ACK: 主机发首包时链路已切到 15~30ms */
    ble_app_conn_param_ota_enter(conn_idx);

    uint16_t cm = chunk_max_now();
    rt_kprintf("[BLE OTA] START body=%u crc=0x%08x mtu=%u chunk=%u win=%u\n",
               (unsigned)body, (unsigned)crc, s_mtu, cm, (unsigned)BLE_OTA_WINDOW);
    send_ack(0, BLE_OTA_WINDOW, cm);
}

static void handle_ctrl(uint8_t conn_idx, const uint8_t *p, uint16_t len)
{
    if (!p || len < 1)
        return;
    uint8_t cmd = p[0];
    switch (cmd) {
    case BLE_OTA_CMD_START:
        handle_start(conn_idx, p, len);
        break;
    case BLE_OTA_CMD_ABORT:
        rt_kprintf("[BLE OTA] ABORT by host (state=%u expected=%u)\n", s_state, (unsigned)s_expected);
        if (s_state == BLE_OTA_ST_RECEIVING) {
            ota_ble_abort();
            s_state = BLE_OTA_ST_IDLE;
            s_expected = 0;
            ble_app_conn_param_ota_exit();
        }
        send_credit();   /* state=IDLE, window=0 */
        break;
    case BLE_OTA_CMD_GET_STATE:
        send_credit();
        break;
    default:
        rt_kprintf("[BLE OTA] unknown cmd 0x%02x\n", cmd);
        send_error(BLE_OTA_ERR_BAD_STREAM);
        break;
    }
}

/* ---------------- 数据特征处理 (WRITE_COMMAND, BLE 协议栈线程) ---------------- */
static void handle_data(uint8_t conn_idx, const uint8_t *p, uint16_t len)
{
    if (s_state != BLE_OTA_ST_RECEIVING || conn_idx != s_conn_idx || !p || len < 5)
        return;
    uint32_t off = get32(&p[0]);
    uint32_t plen = (uint32_t)len - 4u;
    /* 12-23 吞吐诊断: 记录前 24 个数据包 + 每 64 包一次的到达时间间隔与队列水位 */
    {
        static uint32_t dbg_last_tick, dbg_n, dbg_rx, dbg_t0;
        uint32_t now = rt_tick_get();
        if (dbg_n == 0) dbg_t0 = now;
        dbg_n++; dbg_rx += plen;
        if (dbg_n <= 24 || (dbg_n & 0x3Fu) == 0)
            rt_kprintf("[BLE OTA] rx#%u dt=%u off=%u len=%u acked=%u rx_kb=%u/%us\n",
                       (unsigned)dbg_n, (unsigned)(now - dbg_last_tick), (unsigned)off, (unsigned)plen,
                       (unsigned)ota_ble_acked(), (unsigned)(dbg_rx >> 10),
                       (unsigned)((now - dbg_t0) >> 10));
        dbg_last_tick = now;
    }

    if (off < s_expected)
        return;                         /* 重复/重传(已在队列中): 静默丢弃 */
    if (off > s_expected) {
        send_resync(s_expected);        /* 跳号: 告诉主机从哪续发 */
        return;
    }
    uint32_t stream_total = s_body_size + 4u;   /* body + 末尾 4B CRC */
    if (off + plen > stream_total) {
        rt_kprintf("[BLE OTA] data overflow off=%u len=%u total=%u\n", (unsigned)off, (unsigned)plen, (unsigned)stream_total);
        ota_ble_abort();
        s_state = BLE_OTA_ST_IDLE;
        s_expected = 0;
        ble_app_conn_param_ota_exit();
        send_error(BLE_OTA_ERR_BAD_STREAM);
        return;
    }
    /* 窗口硬闸门: 主机若无视 CREDIT 猛发, 也不能让队列超过 window + slack */
    uint32_t acked = ota_ble_acked();
    if (off + plen > acked + BLE_OTA_WINDOW + 4096u) {
        send_credit();
        return;
    }
    uint32_t pushed = ota_ble_push(&p[4], plen);
    if (pushed != plen) {
        send_credit();                  /* 队列暂满(理论不会走到): 让主机等新窗口 */
        return;
    }
    s_expected = off + plen;
}

/* ---------------- GATT 回调 ---------------- */
static uint8_t *ota_gatts_get_cbk(uint8_t conn_idx, uint8_t idx, uint16_t *len)
{
    (void)conn_idx; (void)idx;
    *len = 0;
    return NULL;
}

static uint8_t ota_gatts_set_cbk(uint8_t conn_idx, sibles_set_cbk_t *para)
{
    if (!para || !para->value)
        return 0;
    switch (para->idx) {
    case OTA_CTRL_CCCD:
        s_notify_on = para->value[0] ? 1 : 0;
        rt_kprintf("[BLE OTA] ctrl notify %s (conn_idx=%u)\n", s_notify_on ? "ON" : "OFF", conn_idx);
        break;
    case OTA_CTRL_VAL:
        handle_ctrl(conn_idx, para->value, para->len);
        break;
    case OTA_DATA_VAL:
        handle_data(conn_idx, para->value, para->len);
        break;
    default:
        break;
    }
    return 0;
}

/* ---------------- 事件: 记录协商后的 ATT MTU / LL 数据长度(DLE) ---------------- */
static int ble_ota_event_handler(uint16_t event_id, uint8_t *data, uint16_t len, uint32_t context)
{
    (void)context;
    if (event_id == SIBLES_MTU_EXCHANGE_IND && data && len >= sizeof(sibles_mtu_exchange_ind_t)) {
        sibles_mtu_exchange_ind_t *ind = (sibles_mtu_exchange_ind_t *)data;
        s_mtu = ind->mtu;
        rt_kprintf("[BLE OTA] MTU exchanged: %u (chunk_max=%u)\n", s_mtu, chunk_max_now());
    } else if (event_id == BLE_GAP_UPDATE_DATA_LENGTH_IND && data && len >= sizeof(ble_gap_update_data_length_ind_t)) {
        ble_gap_update_data_length_ind_t *d = (ble_gap_update_data_length_ind_t *)data;
        rt_kprintf("[BLE OTA] DLE ind: tx_oct=%u tx_time=%u rx_oct=%u rx_time=%u\n",
                   d->max_tx_octets, d->max_tx_time, d->max_rx_octets, d->max_rx_time);
    } else if (event_id == BLE_GAP_UPDATE_DATA_LENGTH_CNF && data && len >= sizeof(ble_gap_update_data_length_cnf_t)) {
        ble_gap_update_data_length_cnf_t *d = (ble_gap_update_data_length_cnf_t *)data;
        rt_kprintf("[BLE OTA] DLE cnf: status=%u\n", d->status);
    }
    return 0;
}
BLE_EVENT_REGISTER(ble_ota_event_handler, NULL);

/* ---------------- 生命周期钩子 ---------------- */
void ble_ota_on_connected(uint8_t conn_idx)
{
    s_conn_idx = conn_idx;
    s_mtu = 23;                 /* 等 SIBLES_MTU_EXCHANGE_IND 更新 */
    /* 与 HID/BAS 同语义: 绑定主机的 CCCD 订阅状态跨连接持久, 回连不会重写 CCCD */
    s_notify_on = 1;
}

void ble_ota_on_disconnect(void)
{
    if (s_state == BLE_OTA_ST_RECEIVING) {
        rt_kprintf("[BLE OTA] disconnected in session (expected=%u), abort (old fw kept)\n",
                   (unsigned)s_expected);
        ota_ble_abort();
        s_state = BLE_OTA_ST_IDLE;
        s_expected = 0;
    }
    ble_app_conn_param_ota_exit();
    s_notify_on = 0;
    s_mtu = 23;
    s_conn_idx = 0xFF;
}

void ble_ota_on_progress(uint32_t acked)
{
    if (s_state != BLE_OTA_ST_RECEIVING)
        return;
    uint32_t adv = acked - s_last_credit_acked;
    /* 12-23 提速: 原策略(>=8192B 或 >=200ms)在每包 100ms 级的链路上会让主机在窗口边缘
     * 干等 CREDIT。改成 acked 有推进就尽快回(>=2KB 或 >=25ms), 让窗口跟得上。 */
    if (adv >= BLE_OTA_CREDIT_STEP ||
        (adv > 0 && (rt_tick_get() - s_last_credit_tick) >= rt_tick_from_millisecond(BLE_OTA_CREDIT_MIN_MS))) {
        send_credit();
    }
}

void ble_ota_on_complete(void)
{
    if (s_state != BLE_OTA_ST_RECEIVING)
        return;
    rt_kprintf("[BLE OTA] complete, notify DONE (expected=%u)\n", (unsigned)s_expected);
    uint8_t f[2] = { BLE_OTA_EVT_DONE, 0 };
    s_state = BLE_OTA_ST_IDLE;
    ntf_post(f, sizeof(f));
    ble_app_conn_param_ota_exit();
}

void ble_ota_on_fail(uint8_t code)
{
    if (s_state != BLE_OTA_ST_RECEIVING)
        return;
    s_state = BLE_OTA_ST_IDLE;
    s_expected = 0;
    send_error(code);
    ble_app_conn_param_ota_exit();
}

void ble_ota_on_timeout(void)
{
    if (s_state != BLE_OTA_ST_RECEIVING)
        return;
    rt_kprintf("[BLE OTA] idle timeout, notify ERROR\n");
    s_state = BLE_OTA_ST_IDLE;
    s_expected = 0;
    send_error(BLE_OTA_ERR_IDLE_TIMEOUT);
    ble_app_conn_param_ota_exit();
}

void ble_ota_service_init(void)
{
    if (s_mq)
        return;
    s_mq = rt_mq_create("bleota", sizeof(struct ota_ntf_msg), 16, RT_IPC_FLAG_FIFO);
    rt_thread_t tid = rt_thread_create("bota", ble_ota_thread, RT_NULL, 2048, 14, 10);
    if (tid)
        rt_thread_startup(tid);
    rt_kprintf("[BLE OTA] service init (mq=%p tid=%p)\n", s_mq, tid);
}

void ble_ota_register_service(void)
{
    if (s_svc_handle)
        return;
    sibles_register_svc_t svc;
    svc.att_db = (struct attm_desc *)&ota_att_db;
    svc.num_entry = OTA_ATT_NB;
    svc.sec_lvl = PERM(SVC_AUTH, UNAUTH);    /* 要求加密链路 */
    svc.uuid = BLE_OTA_SVC_UUID_16;
    s_svc_handle = sibles_register_svc(&svc);
    if (s_svc_handle) {
        sibles_register_cbk(s_svc_handle, ota_gatts_get_cbk, ota_gatts_set_cbk);
        rt_kprintf("[BLE OTA] service registered (0x%04X: ctrl=0x%04X data=0x%04X)\n",
                   BLE_OTA_SVC_UUID_16, BLE_OTA_CTRL_UUID_16, BLE_OTA_DATA_UUID_16);
    } else {
        rt_kprintf("[BLE OTA] service register FAILED\n");
    }
}