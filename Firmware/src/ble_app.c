
#include <rtthread.h>
#include "ble_app.h"
#include "key_config.h"   /* 11-24: 每槽蓝牙开关/HID 通道 */
#include "bf0_hal.h"
#include "drivers/pm.h"
#include <string.h>

#include "bf0_sibles.h"
#include "bf0_sibles_nvds.h"
#include "bf0_ble_gap.h"
#include "bf0_sibles_advertising.h"
#include "att.h"
#include "ble_led_service.h"
#include "ble_connection_manager.h"
#include "bt_connection_manager.h"   /* bt_cm_get_bonded_dev_by_addr() */
#include "power.h"
#include "bts2_app_inc.h"
#include "bts2_app_interface.h"
#include "bts2_app_generic.h"
#include "hci_api.h"

#include "ble_hid.h"
#include "bt_slot.h"
#include "ble_ota_service.h"   /* 12-23: BLE OTA 会话钩子(on_connected/on_disconnect/参数锁) */
#define LOG_TAG "ble_app"
#include "ulog.h"

extern bts2_app_stru *bts2g_app_p;

extern ble_hid_env_t g_hid_env;

/* v1.4.54: 运行中切槽后的回连窗口 PM IDLE 锁释放入口 */
static void slot_switch_wake_release(void);

/* SCO(通话)进行中标志：供 power.c 的 15s RC 周期重校定时器跳过重校，
 * 避免 HAL_RC_CAL_update_reference_cycle_on_48M 扰动 LCPU(BT 控制器)→损坏 SCO 链路。
 * 仅作标志位，绝不在此手动切频或调 RC 校准（切频由 BT 栈 PM_SCENARIO_AUDIO 自管）。 */
volatile uint8_t g_sco_active = 0;

/* 当前 BLE 连接间隔(×1.25ms): 由 CONNECTED(重置为保守 40)与
 * UPDATE_CONN_PARAM_IND(读协商结果)维护。main.c 的 mouse_send_thread 据此
 * 自适应发送节拍(max(10ms, 间隔ms+2ms))—— 语音期 sco_quiet 的 40~80ms 间隔下
 * 固定 10ms 出包会耗尽 TX 池丢帧("语音结束后一卡一卡"), 自适应后任何参数状态
 * 都不超发不丢帧(08-26 根治, 取代事件驱动的慢节拍标志)。 */
volatile uint16_t g_ble_cur_interval = 40;

/* 当前 BLE 监督超时(×10ms)。2026-10-12 新增: 这是 `reason=8(conn timeout)` 断连的
 * 直接变量 —— `sco_quiet` 把它放宽到 3200(32s, 规范上限)以容忍 SCO 抢射频;
 * 若该协商未被手机确认, 链路会一直用旧的短超时, 被 SCO 饿过 32s 就断。
 * 此前只跟踪 con_interval、超时完全没观测 ⇒ 断连根因不可见。 */
volatile uint16_t g_ble_cur_supvto = 0;

/* ★ 2026-10-12: 本次语音是否已经切过 sco_quiet(给 SCO 让路)。
 * 两个触发点(VF active 提前切 + SCO_CONNECTED 兜底)应只协商一次 ——
 * 重复发起 LL 参数协商本身会扰动链路。在"语音结束 / BLE 断连"时清零。 */
static uint8_t g_sco_quiet_on = 0;

/* VF(语音识别)会话进行中: 由 BT_NOTIFY_HF_VOICE_RECOG_STATUS_CHANGE 事件维护.
 * 用于区分"语音助手会话"与"正常通话" —— 只有 VF 会话才允许强制拆 SCO
 * 兜底结束语音(否则会把正常通话拆断). */
static uint8_t g_vf_active = 0;
/* ★ 1.3.17 VF(语音识别)标志的置位时刻 —— 用于识别"标志残留"。
 * 现场（用户 PWRDBG）：USB 拔掉后 `idle=500ms` 一直不动（正好是电源线程的循环周期），
 * 说明空闲计时**每轮都被重置**。唯一会这么做的只有 power.c 的语音门控：
 *     if (ble_app_voice_active()) air_mouse_reset_idle_timer();
 * 而 `ble_app_voice_active()` = g_sco_active || g_vf_active；此刻 sco=0
 * ⇒ **g_vf_active 卡在 1**（语音会话异常收尾，AG 没回 BVRA=0 指示）。
 * ⇒ 从此永不待机，而且日志上一片安静。
 * 修法：VF 置位时记时刻，若"VF 在、SCO 却超过 20 秒没起来/已断"，判为残留并自清。 */
static rt_tick_t g_vf_active_tick = 0;

/* BVRA=0 复查 + 拆 SCO 兜底(结束语音): 见 ble_app_hfp_deactivate_vf */
#define VF_BVRA_RETRY_MS   2000
#define ESCO_IDLE_TEARDOWN_MS 2500   /* HFP 连上无通话, 延迟拆空闲 eSCO 让 BR 稳 Sniff */
static uint8_t g_vf_retry_left = 0;   /* >0: 下一轮再试 BVRA=0; ==0: 再下一轮拆 SCO */
static rt_timer_t g_vf_retry_timer = RT_NULL;
static rt_timer_t g_vf_end_timer;   /* 1.3.9 前置声明(定义在文件后部): 语音结束兜底，SCO 事件里要能停它 */
static rt_timer_t g_esco_idle_timer = RT_NULL;   /* HFP 连上无通话, 延迟拆空闲 eSCO */
static void esco_idle_teardown_cb(void *param);   /* 前向声明(定义见文件后部) */
static void esco_idle_teardown_schedule(void);    /* 前向声明(定义见文件后部) */
static void ble_app_voice_end_pm_restore(void);   /* 前向声明(定义见文件后部) */

/* 12-23: 运行中切槽(不重启)进行中标志。断链/换址/重建广播期间,
 * 抑制旧槽位断连触发的自动广播与经典回连, 完成后由切换流程统一重启。 */
static volatile uint8_t g_slot_switching = 0;

/* 供 main.c 的鼠标发送线程/组合键判断“切槽进行中”，期间抑制鼠标上报 */
uint8_t ble_app_slot_switch_in_progress(void) { return g_slot_switching; }

/* 2026-10-12: 旧的"语音中 BLE 断开 → 延迟广播 + 30s 兜底定时器"机制已【整体移除】。
 * 两处原因:
 *   ① 语义错: 语音开关是 C1 → BLE HID 发 ALT 键 → 电脑输入法。BLE 一掉 ALT 就发不出去,
 *      用户【被彻底锁死】(停不了语音、SCO 干挂、Active ~3mA), 本地再按 C1 也没用
 *      (HFP 的 AT+BVRA=0 停的是手机端 VF, 与电脑输入法无关)。⇒ 必须立即恢复广播。
 *   ② 实现错: 该兜底挂在【软定时器】上, 而"BLE RF 活动会饿死 soft timer 线程"
 *      (本文件 ble_boot_timeout_thread 的注释早写明)。实测 30s 兜底从未触发,
 *      广播拖到 191s 后才恢复 ⇒ 一次掉线被放大成 ~3 分钟高功耗。
 * 现在统一走 BLE_GAP_DISCONNECTED_IND 里的【立即】ble_app_wakeup_advertise()。 */

/* 编码器启停（连接时启、断连即停，避免 1ms 轮询定时器常驻阻断 HPSYS 深睡） */
extern void enc_start(void);
extern void enc_stop(void);

/* v1.4.62: 每个槽位独立设备名，主机侧能直接区分 VibeKey-F3-1/2/3
 * （对标 Akko BT-1/2/3、Logitech Easy-Switch 的做法）。
 * local_name 仍指向同一块可变缓冲，所有旧引用自动跟随；改名前要保证
 * 广播名/GATT 名缓冲按最大长度分配（见 adv start 中的 VK_SLOT_NAME_MAXLEN）。 */
#define VK_SLOT_NAME_MAXLEN 20
static char g_slot_ble_name[VK_SLOT_NAME_MAXLEN] = "VibeKey-F3-1";
#ifdef BT_DEVICE_NAME
    static const char *local_name = g_slot_ble_name;  /* 基名由槽号后缀决定，见 ble_app_slot_name_update */
#else
    static const char *local_name = g_slot_ble_name;
#endif
extern void sibles_set_dev_name(int len, uint8_t *name);

/* GATT Generic Access 设备名更新放到独立小线程里做：sibles_set_dev_name() 内部会
 * 发消息给 sibles app task 并等信号量，如果从 BLE 事件/广播回调（很可能就在该任务里）
 * 直接同步调用会自锁。这里统一投递，工作线程在外部任务上下文安全阻塞等待应答。 */
static rt_sem_t g_slot_name_sem = RT_NULL;
static rt_mutex_t g_slot_name_mtx = RT_NULL;
static char g_slot_name_pending[VK_SLOT_NAME_MAXLEN];
static uint8_t g_slot_name_pending_len = 0;

static void vk_slot_name_gatt_worker(void *arg)
{
    char buf[VK_SLOT_NAME_MAXLEN];
    uint8_t len;
    (void)arg;
    for (;;) {
        if (rt_sem_take(g_slot_name_sem, RT_WAITING_FOREVER) != RT_EOK) continue;
        if (g_slot_name_mtx) rt_mutex_take(g_slot_name_mtx, RT_WAITING_FOREVER);
        len = g_slot_name_pending_len;
        if (len >= sizeof(buf)) len = sizeof(buf) - 1;
        memcpy(buf, g_slot_name_pending, len);
        buf[len] = '\0';
        if (g_slot_name_mtx) rt_mutex_release(g_slot_name_mtx);
        if (len) sibles_set_dev_name((int)len, (uint8_t *)buf);
    }
}

static void vk_slot_name_push_gatt(const char *name)
{
    if (!name) return;
    if (!g_slot_name_sem) {
        g_slot_name_sem = rt_sem_create("slotnm", 0, RT_IPC_FLAG_FIFO);
        g_slot_name_mtx = rt_mutex_create("slotnm", RT_IPC_FLAG_PRIO);
        rt_thread_t tid = rt_thread_create("slotnm", vk_slot_name_gatt_worker, RT_NULL,
                                           2048, 20, 10);
        if (tid) rt_thread_startup(tid);
    }
    if (!g_slot_name_sem) return;
    uint8_t len = (uint8_t)strlen(name);
    if (len >= sizeof(g_slot_name_pending)) len = sizeof(g_slot_name_pending) - 1;
    if (g_slot_name_mtx) rt_mutex_take(g_slot_name_mtx, RT_WAITING_FOREVER);
    memcpy(g_slot_name_pending, name, len);
    g_slot_name_pending[len] = '\0';
    g_slot_name_pending_len = len;
    if (g_slot_name_mtx) rt_mutex_release(g_slot_name_mtx);
    rt_sem_release(g_slot_name_sem);
}

static void ble_app_slot_name_update(uint8_t slot)
{
    char want[VK_SLOT_NAME_MAXLEN];
    if (slot < 1 || slot > BT_SLOT_NUM) slot = 1;
    rt_snprintf(want, sizeof(want), "VibeKey-F3-%u", (unsigned)slot);
    if (strcmp(g_slot_ble_name, want) == 0) return;
    rt_strncpy(g_slot_ble_name, want, sizeof(g_slot_ble_name) - 1);
    g_slot_ble_name[sizeof(g_slot_ble_name) - 1] = '\0';
    rt_kprintf("[BTSLOT] slot%u device name -> %s\n", slot, g_slot_ble_name);
}

/* 经典蓝牙(BR/EDR)名 —— ★ 11-18 按要求与 BLE 名保持一致。
 * 直接指向 local_name(而不是各写一份字符串), 以后改名只改一处, 不会漂移。
 * 历史: 10-21 曾是单个空格; 11-17 改为 "VibeKey-F3-BR/EDR"; 11-18 改回同名。
 * ⚠️ 已经配对过的主机会缓存旧名字, 需在主机侧"删除设备"后重新配对才会更新。 */
static const char *bt_classic_name = RT_NULL;   /* 运行时取 local_name, 见使用处 */

/* 设备类别(COD, Class of Device)：
 * 用户要求恢复默认图标 → 改回基线 0x200000(Object Transfer)。
 * ⚠️ 代价(08-07 实测): 安卓不当音频设备 → 不自动连 BR/EDR HFP, 对设备
 * page 消极响应(100s+) → 设备重启后 HFP 连接慢(~200s)。设备主动连
 * 兜底逻辑保留(6s 主动连 + 重试收敛), 仅手机响应慢。
 * 历史: 0x200414(音响图标)→0x200408(耳机图标)均实测改善手机响应
 * (24s), 若后续想恢复"手机识别为音频设备"的收益可改回。 */
/* ★★ 11-24 COD 修正 —— macOS 配对后不建 HID 通道的直接原因。
 *
 * COD(24bit) 字段布局：bit23-13 主要服务类 / bit12-8 主要设备类 / bit7-2 次要设备类
 *   0x200000 ⇒ 服务=Audio(bit21) ✅，**主要设备类=0x00(Miscellaneous)** ❌
 *   0x200414 / 0x200408(历史值) ⇒ 主要设备类=0x04(Audio/Video)，同样**不是外设**
 * 也就是说设备一直没对外宣称自己是"外设"，Windows 无所谓（照样查 SDP 读 HID 记录），
 * 但 **macOS 更严格：COD 不是 Peripheral 就不去建立 HID 控制/中断通道**
 * ⇒ 表现正是"能扫到设备、连上后没反应"。
 *
 * 正确值 0x2005C0：
 *   服务类 bit21 = Audio（保留，手机仍认它是音频设备）
 *   主要设备类   = 0x05 Peripheral
 *   次要设备类   = 0xC0 Keyboard + Pointing（我们同时暴露键盘/鼠标/多媒体）
 *
 * ⚠️ 与下方历史注释的取舍：曾经为了"手机更快连上 HFP"把 COD 调成音响/耳机图标
 *    (0x200414/0x200408)。现在必须让主要设备类回到 Peripheral —— 音频服务位仍在，
 *    手机的 HFP 行为应基本不变；若安卓 HFP 变慢，靠已有的"设备主动连 + 重试"兜底。
 */
uint32_t bt_get_class_of_device(void) { return 0x2005C0; }

typedef struct { uint16_t type; uint16_t event_id; uint16_t data_len; uint8_t *data; } bt_app_notify_data_t;

static rt_mq_t g_bt_hid_service_queue;
static struct rt_thread g_bt_hid_service_thread;
static uint8_t bt_hid_service_thread_stack[3072];

/* ===== Battery ===== */
#define BAT_ADC_CHANNEL 7
static uint8_t g_battery_percent = 0;
static volatile uint8_t g_battery_valid = 0;   /* 首次真实 ADC 读数后置 1，防开机初值 0% 误关机 */
static uint32_t g_battery_mv = 0;              /* 09-16: 最近一次成功读到的电池电压, 供低电关机用。
                                                * ★★★ 09-18 单位定案: **单位是 0.1mV，不是 mV**
                                                * （名字有误导性，勿按 mV 理解）。证据: drv_adc.c:477
                                                * `fval = HAL_ADC_RegToVoltageFloat(...)*10; // mv to 0.1mv based`
                                                * 再乘 vbat_factor(vbat 通道 1:2 分压)。实测
                                                * `ch[7]voltage=37830;18942.146484` ⇒ 37830=18942.146×2
                                                * ⇒ 表示 3783.0mV=3.783V。battery_table.c 的曲线表
                                                * 也是同一单位(4.18V=100%/3.50V=0%)，二者自洽。
                                                * ⚠️ 故 power.c 的 BAT_SHUTDOWN_MV 必须用 37000 表示
                                                * 3.70V（旧值 3700 少了十倍，条件恒假）。 */
static volatile uint32_t g_battery_read_seq = 0; /* 09-16: 每次成功读数自增 —— 供"本次读数是否新鲜"判定 */
#include "battery_soc.h"
#include "charge.h"     /* rt_charge_get_detect_status / get_hw_status / get_full_status */

/* ★ 电量估算状态：必须跨调用常驻。
 * 旧实现把 battery_calculator_t 放在栈上、每次调用都 battery_calculator_init → 依赖
 * last_* 的滤波/回差/限速每次归零，全是死代码，实际等价于“单次原始电压查表”。
 * 现在改用 battery_soc 模块（持久化状态 + 0%=3.70V 重标定 + 充电安时积分/EOC 锚点
 * + 放电限速/静置重锚），详见 battery_soc.h 头注释。 */
static battery_soc_t g_battery_soc;

/* 电量显示值跨复位保持：存在 RTC backup 寄存器（AON 域，普通重启/软复位不清）。
 * 否则每次重启都退化成“按当前端电压直接查表”，充电中端电压带 IR 抬升，
 * 会出现重启前 58%、重启后直接跳到 90%+ 的断崖。
 * index 7 是枚举 RTC_BACKUP_BT_TXPWR；当前 52x 代码只走 HAL_LCPU_CONFIG_set，
 * 不使用该 backup 槽（0-6 已被 RTC/selfheal 占用）。 */
#define BAT_SOC_BKP_IDX        7u
#define BAT_SOC_BKP_MAGIC      0xB50Cu

/* 电量只通过 RTC backup 跨普通重启保持，不落 Flash：Flash 快照在换电池、
 * 换不同电压平台电池后会变成错误历史值，此时冷启动按新电池当前电压
 * 查表更可靠。彻底断电后 RTC 丢失就按电压表初始化。 */
#define BAT_SOC_BKP_IDX        7u
#define BAT_SOC_BKP_MAGIC      0xB50Cu

static void battery_soc_restore_boot(void)
{
    const uint32_t rec = HAL_Get_backup(BAT_SOC_BKP_IDX);
    if ((rec >> 16) != BAT_SOC_BKP_MAGIC)
        return;
    const uint32_t x10 = rec & 0x3FFu;
    const uint32_t mode = (rec >> 10) & 0x7u;
    if (x10 > 1000u || mode > (uint32_t)BAT_PWR_FULL)
        return;

    battery_soc_init(&g_battery_soc);
    g_battery_soc.soc_x10 = (int32_t)x10;
    g_battery_soc.mode = (uint8_t)mode;
    g_battery_soc.percent = (uint8_t)((x10 + 5u) / 10u);
    g_battery_soc.ema_valid = 0;
    g_battery_soc.post_chg_hold_ms = 0;   /* 若 mode 为充电态，首轮放电更新会自动置位 */
    const uint32_t now = (uint32_t)rt_tick_get_millisecond();
    g_battery_soc.last_ms = now;
    g_battery_soc.chg_last_ms = now;
    g_battery_soc.inited = 1;
    rt_kprintf("[HID] battery soc restored: %u.%u%% mode=%s\n",
               (unsigned)(x10 / 10u), (unsigned)(x10 % 10u),
               battery_soc_mode_name(g_battery_soc.mode));
}

static void battery_soc_save_boot(const battery_soc_t *s)
{
    if (s->soc_x10 < 0 || s->soc_x10 > 1000)
        return;
    const uint32_t rec = ((uint32_t)BAT_SOC_BKP_MAGIC << 16)
                       | (((uint32_t)s->mode & 0x7u) << 10)
                       | ((uint32_t)s->soc_x10 & 0x3FFu);
    HAL_Set_backup(BAT_SOC_BKP_IDX, rec);
}

/* 采样：rt_adc_read 内部已做 8 次转换、去最大最小后求均值(drv_adc.c)；
 * 外层再取 3 次、间隔 30ms 的中位数，用来剔除持续几十 ms 的瞬态负载(LED/射频突发)。 */
#define BAT_ADC_SAMPLES   3
#define BAT_ADC_GAP_MS    30
#define BAT_ADC_VALID_LO  25000u   /* 0.1mV：2.5V 以下视为无效 */
#define BAT_ADC_VALID_HI  48000u   /* 0.1mV：4.8V 以上视为无效(驱动出错时回 50000) */

/* 活跃态电池采样/上报周期：60s（ZMK 默认 CONFIG_ZMK_BATTERY_REPORT_INTERVAL=60s；原厂 demo 多在 5~10s）。
 * 依据：BAS 规范只要求"百分比变化时 notify"，没规定周期；30s 一次既没必要，而且旧 ble_bas_set_level
 * 每刷必 notify（值没变也发）才是真正的"频繁"。现改为 60s 采样 + 值变化才通知（见 ble_hid.c）：
 *   - 放电：限速 1%/min，且实际 400mAh 键盘 1% 能撑几十分钟，通知稀疏到每小时几次；
 *   - 充电：200mA ≈ 0.83%/min，60s 恰好约 1% 一跳，与规范"变化 ≥1% 才通知"的节奏吻合；
 *   - 单次采样 ~0.4s、3 次中位数，60s 一次的平均电流贡献可忽略。 */
#define BAT_RPT_PERIOD_MS 60000

/* 供电/充电模式判定：插着线 ≠ 在充电。
 * 只有 VBUS 有效且充电器确实处于充电/充满状态才走充电分支；EOC(充满) 是 100% 的唯一判据。 */
static bat_pwr_state_t battery_pwr_state(void)
{
    uint8_t vbus = 0, full = 0, chg = 0;
    rt_charge_hw_state_t hw = (rt_charge_hw_state_t)0;

    if (rt_charge_get_detect_status(&vbus) != RT_CHARGE_EOK || !vbus)
        return BAT_PWR_DISCHARGE;

    (void)rt_charge_get_full_status(&full);
    (void)rt_charge_get_hw_status(&hw);
    (void)rt_charge_get_status(&chg);

    if (full || (hw & RT_CHARGE_HW_ST_EOC)) return BAT_PWR_FULL;
    if (hw & RT_CHARGE_HW_ST_CV)  return BAT_PWR_CV;
    if (hw & RT_CHARGE_HW_ST_CC)  return BAT_PWR_CC;
    if (hw & RT_CHARGE_HW_PRECC)  return BAT_PWR_PRECHARGE;
    if (chg)                      return BAT_PWR_CC;
    return BAT_PWR_DISCHARGE;    /* 插着线但充电器没在充(停充/异常)：按静置放电算 */
}

/* rest=1：待机深睡刚醒时采样(BLE 已拆、LED 灭，负载≈0)，端电压≈OCV，交给估算器做重锚 */
static void hid_report_battery_ex(uint8_t rest)
{
    rt_device_t bat_dev = rt_device_find("bat1");
    rt_uint32_t v[BAT_ADC_SAMPLES];
    int n = 0, i, j;
    rt_uint32_t adc_val;
    bat_pwr_state_t pwr;
    uint8_t pct;

    if (!bat_dev) return;
    rt_adc_cmd_read_arg_t read_arg;
    read_arg.channel = BAT_ADC_CHANNEL;
    if (rt_adc_enable((rt_adc_device_t)bat_dev, read_arg.channel) != RT_EOK) return;
    rt_thread_mdelay(300);                      /* ADC 模拟前端建立时间 */
    for (i = 0; i < BAT_ADC_SAMPLES; i++)
    {
        rt_uint32_t x = rt_adc_read((rt_adc_device_t)bat_dev, read_arg.channel);
        if (x >= BAT_ADC_VALID_LO && x <= BAT_ADC_VALID_HI) v[n++] = x;
        if (i + 1 < BAT_ADC_SAMPLES) rt_thread_mdelay(BAT_ADC_GAP_MS);
    }
    rt_adc_disable((rt_adc_device_t)bat_dev, read_arg.channel);
    if (n == 0) return;                         /* 本次读取全部无效：保持上次的值与序号 */

    for (i = 1; i < n; i++)                     /* 插入排序（n<=3） */
    {
        rt_uint32_t k = v[i];
        for (j = i - 1; j >= 0 && v[j] > k; j--) v[j + 1] = v[j];
        v[j + 1] = k;
    }
    adc_val = v[n / 2];                         /* 中位数 */

    pwr = battery_pwr_state();
    if (!g_battery_soc.inited)
        battery_soc_restore_boot();
    pct = battery_soc_update(&g_battery_soc, adc_val,
                             (uint32_t)rt_tick_get_millisecond(), pwr, rest);
    battery_soc_save_boot(&g_battery_soc);

    g_battery_percent = pct;
    g_battery_mv = adc_val;
    g_battery_valid = 1;
    g_battery_read_seq++;   /* 标记"本次读数有效且新鲜" */
    rt_kprintf("[HID] battery: %d%% (%umV) pwr=%s raw=%d.%d%% est=%d.%d%%%s\n",
               g_battery_percent, (unsigned)g_battery_mv, battery_soc_pwr_name(pwr),
               (int)(g_battery_soc.last_raw_x10 / 10), (int)(g_battery_soc.last_raw_x10 % 10),
               (int)(g_battery_soc.soc_x10 / 10), (int)(g_battery_soc.soc_x10 % 10),
               rest ? " [rest anchor]" : "");
    ble_bas_set_level(g_battery_percent);
}

uint8_t app_get_battery_percent(void) { return g_battery_percent; }
uint8_t app_battery_valid(void) { return g_battery_valid; }
/* 09-16: 最近一次成功读到的电压(mV) / 读数序号(比较两次调用即可判断"有没有刷新")。
 * 低电关机判定同时看百分比与电压, 并只在"读数确实刷新过"时才动作, 避免读到陈旧值。 */
uint32_t app_get_battery_mv(void) { return g_battery_mv; }
uint32_t app_get_battery_read_seq(void) { return g_battery_read_seq; }

/* 09-09: 待机 RTC 定时唤醒路径的电量刷新入口(hid_report_battery 为静态)。
 * 待机期 BLE 未连接, ble_bas_set_level 仅写 RAM 变量(ble_hid.c 有 is_connected
 * 保护), 调用安全。内含 300ms ADC 稳定延时, 调用方需持 IDLE 锁防框架进 DEEP。 */
void ble_app_battery_refresh(void)
{
    hid_report_battery_ex(0);
}

/* ★ 待机 RTC 唤醒专用：此读数在深睡刚醒、BLE 已拆、LED 熄灭时取得，负载≈0，
 * 端电压≈OCV —— 是纯电压方案能拿到的最可信数据。估算器会用它直接重锚
 * （旧实现只是拿它当一次普通查表，静置期间累积的误差得不到纠正）。 */
void ble_app_battery_refresh_rest(void)
{
    hid_report_battery_ex(1);
}

static rt_thread_t g_bat_rpt_thread = RT_NULL;   /* 供待机 delete/recreate 使用 */

static void hid_battery_report_thread(void *param)
{
    (void)param;
    /* 开机后尽快首读：500ms 后读(ADC 内部再等 300ms 稳定, 实际 ~0.8s 出结果)。
     * 08-29: 3000ms->500ms —— 开机电量阶梯显示(bat_mon 首读)要尽早亮灯,
     * 避免比槽位 RGB 慢太多; 低电量指示/关机也不必等满 120s。 */
    rt_thread_mdelay(500);
    hid_report_battery_ex(0);
    while (1) { rt_thread_mdelay(BAT_RPT_PERIOD_MS); hid_report_battery_ex(0); }
}
static void hid_battery_report_init(void)
{
    rt_thread_t tid = rt_thread_create("bat_rpt", hid_battery_report_thread, RT_NULL, 2048, RT_THREAD_PRIORITY_LOW - 1, 10);
    if (tid) { g_bat_rpt_thread = tid; rt_thread_startup(tid); }
}

/* 待机省电：power.c 在待机时 rt_thread_delete(g_bat_rpt_thread) 以摘除其电池上报定时器，
 * 唤醒后调本函数重建电池上报线程。 */
rt_thread_t ble_app_get_bat_rpt_thread(void) { return g_bat_rpt_thread; }
void ble_app_init_battery_report(void) { hid_battery_report_init(); }

/* 调试命令：batsoc —— 打印电量估算器内部状态（排查“显示与体感不符”用） */
static int cmd_batsoc(int argc, char **argv)
{
    battery_soc_t *s = &g_battery_soc;
    int est = (s->soc_x10 < 0) ? 0 : s->soc_x10;
    (void)argc; (void)argv;
    rt_kprintf("[BATSOC] pct=%u est=%d.%d%% mode=%s raw=%d.%d%% floor=%d.%d%% "
               "ema=%u(0.1mV) rest_anchor=%u chg_gap=%u cv_start=%d.%d%%\n",
               (unsigned)s->percent, est / 10, est % 10,
               battery_soc_mode_name(s->mode),
               (int)(s->last_raw_x10 / 10), (int)(s->last_raw_x10 % 10),
               (int)(s->floor_x10 / 10), (int)(s->floor_x10 % 10),
               (unsigned)s->ema_v, (unsigned)s->rest_anchor_cnt, (unsigned)s->chg_gap_cnt,
               (int)(s->cv_start_x10 / 10), (int)(s->cv_start_x10 % 10));
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_batsoc, batsoc, dump battery soc estimator state);



static int bt_app_interface_event_handle(uint16_t type, uint16_t event_id, uint8_t *data, uint16_t data_len)
{
    bt_app_notify_data_t *msg = rt_malloc(sizeof(bt_app_notify_data_t) + data_len);
    RT_ASSERT(msg);
    msg->type = type; msg->event_id = event_id; msg->data_len = data_len;
    msg->data = (uint8_t *)((uint8_t *)msg + sizeof(bt_app_notify_data_t));
    if (data && data_len) rt_memcpy(msg->data, data, data_len);
    return rt_mq_send(g_bt_hid_service_queue, &msg, sizeof(msg));
}

// static void sco_restart_adv_cb(void *param)
// {
//     //ble_app_advertising_start();
// }

/* ===== HFP(经典蓝牙免提/麦克风) 自动连接与重连 =====
 * 旧实现 hfp_connect_timer 是一次性闩锁、从不复位 -> HFP 在一开机只尝试连接一次；
 * 一旦首次 BLE 断连(手机熄屏/距离/空闲都会触发)或首次 HFP 连接请求被拒，此后永远不再重连，
 * 表现为"经典蓝牙/麦克风有时候连不上(连上过一次后彻底失效，需重启)"。
 * 修复：断连 / HFP 断开 / 连接请求被拒 时复位闩锁与重试计数；BLE 重连或 HFP 掉线(仍连着 BLE)
 * 时自动重连，直到成功或达到重试上限。 */
#define HFP_CONNECT_RETRY_MAX 15
/* 连接尝试失败上限(08-07): 区别于总重试上限。总重试上限只在 start_connecting
 * 同步返回非 0 时累计; 而异步失败(CONN_CFM res≠0 → PROFILE_DISCONNECTED,
 * 实测每 ~25s 一次)走本上限——达上限即判定"手机已删配对/stale bond", 清配对
 * 转 page scan 等手机重新配对, 防止每 25s 骚扰式死循环重连。
 * ⚠️ 08-26 整改: 不再清配对/linkkey(用户要求, 避免失败即重新配对), 达上限
 * 仅提示 + 转 page scan 等主机侧处理。 */
#define HFP_CONNECT_FAIL_MAX  5
/* ⚠️ HFP 失败自动重派生经典 key(2026-08-26, 用户要求"失败不要删 linkkey"):
 * 经典侧 linkkey 表按对端单键存储(LINK_KEYBD_ADDR 无本机地址字段, 闭源栈),
 * 同机双槽下两槽的经典 key 会互相覆盖; 且认证失败时闭源经典栈会自行删除
 * (日志 rmv ... lk, cnt 2->1)。key 不匹配 → 认证失败 → 删 key → 下次再失败,
 * 表面像"每次都要重新配对"。修复: HFP 连接被拒后, 从 BLE LTK 重新派生经典
 * key 写回(connection_manager_convert_ltk_to_ilk, H6 异步, CONFIG_BT_FINSH
 * 已开 → sc_ble_bt_link_key_ind 写回经典栈), 延迟后重试 —— key 自愈, 无需
 * 用户重新配对。每 BLE 会话限次, 防无限循环。 */
#define HFP_REDERIVE_MAX       3
#define HFP_REDERIVE_DELAY_MS  600   /* 等 H6 异步派生写回经典栈 */
#define HFP_BLE_STABLE_MS     3000
#define HFP_CONNECT_DELAY_MS   1200   /* BLE 连上(panel scan 窗口超时后)延迟发起 HFP 兜底：
                                          * 已配对回连时 CTKD 早已派生, 1200ms 足矣(原 3000 偏长致"连得久") */
#define HFP_RETRY_INTERVAL_MS  2000   /* 重试间隔：给手机 page 建立经典蓝牙链路留时间 */
static uint8_t hfp_connect_timer;   /* 1=本次 BLE 连接期间已发起过 HFP 连接(防重复发起) */
static uint8_t g_hfp_conn_phase = 0; /* 0=待改扫描模式 1=已改完, 等待发建链请求 */
static uint8_t hfp_connect_retry;
static uint8_t g_hfp_rederive_cnt;  /* 本次 BLE 会话已重派生经典 key 次数(HFP_REDERIVE_MAX 上限) */
static uint8_t g_hfp_connected;     /* HFP 链路已建立(麦克风可用) */

/* ★ 10-31 新增：宿主是否已连上 —— BLE 或 经典蓝牙(HFP/HID) 任一。
 * 起因：手机只走经典蓝牙(Android 不会连我们的 BLE)，而全工程大量逻辑用
 *       `g_hid_env.is_connected`(BLE) 当作"已连接"判据 ⇒ 在手机上永远为假：
 *       ① 槽位 RGB 每次按键唤醒都被重开成"等回连蓝闪"(用户反馈"按按键槽位灯闪")；
 *       ② 空中鼠标/旋钮只在 BLE 连上时启动 ⇒ 手机端鼠标完全不可用。
 * 以后凡是要判断"有没有宿主连着"，一律用本函数，不要再用 g_hid_env.is_connected。 */
int bt_host_linked(void)
{
    extern unsigned char classic_hid_linked(void);
    extern unsigned char classic_hid_ready(void);
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return 0; }   /* v1.3.66: USB 麦克风模式无蓝牙宿主 */
    if (g_hid_env.is_connected) return 1;   /* BLE(PC/上位机)已连 */
    if (g_hfp_connected) return 1;          /* 经典 ACL + HFP 已连(手机主路径) */
    if (classic_hid_linked()) return 1;     /* 经典 HID 通道已建 */
    /* ★ 11-28：经典 ACL 在就说明主机连着，只是 HID 通道的"已连接"事件没到
     * （睡眠前就开着，唤醒后主机不会重开 ⇒ 事件不再发）。
     * 不加这条会误判成"没连"，槽位灯一直蓝闪（实测用户反馈）。 */
    return classic_hid_ready() ? 1 : 0;
}

/* 经典链路对端地址（6 字节，小端）。由 BT_NOTIFY_HF_PROFILE_CONNECTED 事件填充。
 * 手机只走经典、BLE 从不连 ⇒ g_hid_env.peer_addr 是全 0，而发 HID 报文必须给真实地址。 */
static uint8_t g_cls_peer_addr[6];

/* 发经典 HID 报文要用哪个对端地址：
 *   PC   —— BLE 已连，用 g_hid_env.peer_addr（BLE 与经典是同一台设备，实测可用）
 *   手机 —— BLE 未连，用 HFP 事件里记下的经典地址
 * ⚠️ 不要改成去读 bts2g_app_p->hid_inst.conn[i].rmt_bd：实测这样取到的地址和
 *    SDK 库内部那份连接表对不上（结构布局/初始化时机差异），报文会被判"未连接"丢弃。 */
const uint8_t *bt_cls_peer_addr(void)
{
    if (g_hid_env.is_connected &&
        (g_hid_env.peer_addr[0] | g_hid_env.peer_addr[1] | g_hid_env.peer_addr[2] |
         g_hid_env.peer_addr[3] | g_hid_env.peer_addr[4] | g_hid_env.peer_addr[5])) {
        return g_hid_env.peer_addr;
    }
    if (g_cls_peer_addr[0] | g_cls_peer_addr[1] | g_cls_peer_addr[2] |
        g_cls_peer_addr[3] | g_cls_peer_addr[4] | g_cls_peer_addr[5]) {
        return g_cls_peer_addr;
    }
    return RT_NULL;
}

/* ★ 10-31: 空中鼠标活跃期禁止经典链路进 Sniff，空闲时恢复。
 * 为什么必须这么做：HFP 空闲时栈会把 ACL 打进 Sniff，间隔 500ms 左右
 * （日志 `Sniff mode st: 0, inv: 498.75` / `[L-U]hid mode change to 2`）。
 * Sniff 下鼠标报文只能等下一个锚点才发得出去 ⇒ 表现就是"一帧一帧、跟手很差"。
 * 原来只在 PTT(语音键) 按下时退出 sniff，鼠标没有对应处理。
 * 这里：活跃 → 先退出 sniff，并关掉 sniff 使能(防止刚退出又被拉回去)；
 *       空闲 → 重新允许 sniff，把功耗还原。 */
static void hfp_request_sniff_delayed(uint32_t delay_ms);   /* 定义在下方 */

void ble_app_mouse_sniff_ctl(int active)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }   /* v1.3.66: 蓝牙栈未启动 */
    const uint8_t *peer = bt_cls_peer_addr();
    BTS2S_BD_ADDR bd;

    bt_interface_set_sniff_enable(active ? 0 : 1);

    /* ★ 11-06: 回到空闲时**补发一次 sniff 请求**。
     * 只把使能标志置 1 是不够的：`hfp_request_sniff_delayed()` 是**一次性**定时器，
     * 若它触发的那个 2s 窗口正好落在"鼠标活跃"期间（此时 sniff 使能=0、请求被丢），
     * 之后再也没人重发 ⇒ 这一次连接就永远进不了 sniff（"有时候进不去"的来源之一）。
     * 这里在空闲时补一发，把这条路径闭合。 */
    if (!active && peer && g_hfp_connected && !g_sco_active)
        hfp_request_sniff_delayed(1200);

    if (!active || !peer) return;
    bt_addr_convert_to_bts((bd_addr_t *)peer, &bd);
    hcia_exit_sniff_mode(&bd, NULL);
    rt_kprintf("[HID] mouse ACTIVE -> exit sniff, sniff disabled\n");
}

/* v1.4.61: L3+C 组合键按下(LONG 前 800ms 预备期)就先把经典 ACL 从 Sniff 拉出来。
 * v1.4.60 日志：slot3(PC) 经典链路空闲在 Sniff，切槽时 bt_interface_disconnect_req
 * 发出后栈要等约 0.78s 才处理完退出 Sniff(Active mode) 再拆 ACL，白等近 1s。
 * 预备期就发 exit sniff 并暂时关嗅探使能，真正切槽时经典链路已在 Active，断开更快。 */
void ble_app_slot_switch_pre_sniff_exit(void)
{
    const uint8_t *peer = bt_cls_peer_addr();
    BTS2S_BD_ADDR bd;
    if (!peer || !g_hfp_connected) return;
    bt_interface_set_sniff_enable(0);
    bt_addr_convert_to_bts((bd_addr_t *)peer, &bd);
    hcia_exit_sniff_mode(&bd, NULL);
    rt_kprintf("[BTSLOT] pre-switch: exit classic sniff for fast teardown\n");
}

/* 组合键短按取消：恢复经典嗅探策略。 */
void ble_app_slot_switch_cancel_pre(void)
{
    if (g_slot_switching) return;
    bt_interface_set_sniff_enable(1);
    if (g_hfp_connected && !g_sco_active)
        hfp_request_sniff_delayed(1200);
}

/* ★★★ 11-15 移动期反复踢出 sniff（解决手机端"晃完了才开始动"）
 * ============================================================================
 * 现象：同一设备在 PC 上正常，连手机时鼠标明显滞后——手已经停下，光标才开始移动。
 * 原因：`hcia_exit_sniff_mode()` 只在激活那一刻发**一次**；手机作为主设备过一会儿
 *       会自己把 ACL 重新拉进 sniff（sniff interval 常见 100~500ms）。
 *       链路一旦在 sniff，HID 中断报文必须等下一个嗅探锚点才能发出去
 *       ⇒ 报文被攒在本地，表现为"动作延迟 + 一卡一卡/追赶"。
 *       PC 端通常维持 active（或 sniff 极短），所以看不出来。
 * 对策：移动报文真正要发的时候，如果距上次踢出已超过 400ms，就再踢一次。
 *       手机收到 exit sniff 会回到 active，报文立刻能走。
 *       限流 400ms，避免自己造成"指令风暴"（原注释担心的点）。
 * ========================================================================== */
#define MOUSE_SNIFF_KICK_MS  150

/* ============================================================================
 * 配对完成后修正角色（11-23）
 * ============================================================================
 * 现象（手机）：**首次配对**连上后，空中鼠标明显"拖慢"；重启设备后恢复正常。
 * 根因：两次连接的角色不同 ——
 *   手机发起(dir=1) → 设备是 **slave**，只能等主机轮询才能发 HID 报文，
 *                     手机轮询间隔长 ⇒ 报文排队 ⇒ 手感拖慢；
 *   设备发起(dir=0) → 设备是 **master**，发包时序自己掌控 ⇒ 顺畅。
 *   （日志实证：dir=1 时 `role: slave`，重启后 dir=0 时 `role: master`）
 * 手机拒绝设备直接 role switch 回 master（res=14 安全理由），
 * 所以改用等效于"重启"的做法：配对保存完之后**主动断一次**，让 auto-connect
 * 以设备发起的方式重连 ⇒ 变 master。只在配对完成时触发一次，不影响日常回连。
 * ========================================================================== */
void ble_app_post_pair_role_fix(void)
{
    extern uint8_t key_config_hid_transport(void);
    const uint8_t *peer = bt_cls_peer_addr();
    if (!peer) return;
    /* v1.4.95: 角色修正只针对经典 HID(空中鼠标报文走 BR/EDR，slave 会拖慢)。
     * HID=BLE(HOGP) 时鼠标/键盘走 BLE，经典 ACL 只承载 HFP 语音；
     * 此时配对后主动断 ACL 只会把刚连好的 HFP 拆掉再花 ~20s 重连，
     * 对 BLE HID 手感没有帮助（v1.4.94 日志 A：HFP 101.5s 连上 → 102.7s 被断 → 121.5s 才再连上）。 */
    if (key_config_hid_transport() != KEY_CONFIG_HID_CLASSIC) {
        rt_kprintf("[HID] post-pair role fix skipped (HID=BLE, keep HFP ACL)\n");
        return;
    }
    rt_kprintf("[HID] post-pair role fix: drop ACL, will reconnect as master (dir=0)\n");
    bt_interface_disconnect_req((unsigned char *)peer);
    /* 快速回连：auto-connect 默认 8s 一拍，这里插一次 1.5s 的提前量 */
    { extern void bt_cls_autoconn_kick(uint32_t delay_ms); bt_cls_autoconn_kick(1500u); }
}

void ble_app_mouse_sniff_kick(void)
{
    static rt_tick_t last = 0;
    rt_tick_t now = rt_tick_get();

    if (last != 0 && (now - last) < rt_tick_from_millisecond(MOUSE_SNIFF_KICK_MS))
        return;

    const uint8_t *peer = bt_cls_peer_addr();
    if (!peer) return;

    BTS2S_BD_ADDR bd;
    bt_addr_convert_to_bts((bd_addr_t *)peer, &bd);
    hcia_exit_sniff_mode(&bd, NULL);
    last = now;
}

/* ⚠️ 自愈重配已整体移除(2026-08-25): 设备侧无 bond 时【不再主动 create_bond】。
 * 原因: ① Windows 拒绝设备主动重配(实测 op10 GAPC_BOND ret66 → 断连19);
 * ② 延迟定时器会在 Windows 正常发起的配对流程进行中补发 create_bond →
 * 两次配对冲突 → 配对失败 → "重配-失败-重连"死循环(槽2 反复断连实测)。
 * 设备侧无 bond = 主机侧密钥 stale/缺失, 只能由主机侧处理(删旧设备后重新配对)。 */
static uint8_t g_boot_first_connect = 0;  /* 上电后是否已发生过 BLE 连接。
                                            * 用于区分"设备重启后首次连接"(手机不会主动
                                            * 发起经典蓝牙 ACL, 日志确认 dir=0) 与"运行中
                                            * 重连"(手机可能主动来连, 断开重连场景 dir=1)。 */

/* HFP 连上后延迟请求 sniff 的定时器 + 回调。
 * HFP 连上后还有 AT 命令交互，立即请求 sniff 会被打断。延迟 2s 等 AT 完成后再请求。
 * 三步策略：① 写 link policy 为 sniff+role switch ② 设置 DM 策略 KEEP_SNIFF +
 * 主动请求 sniff ③ 重试 BLE 参数放宽。
 * SDK Connection Manager 在 ACL 建立时设了 KEEP_SNIFF_INTERVAL 但用 NO_CHANGE 不改 link policy，
 * 若 link policy 没 sniff bit 则 sniff 永不进入。此处显式补上。
 * 注意：有 SCO 连接时 sniff 可能进不去（controller 限制），无 SCO 时可生效。 */
static BTS2S_BD_ADDR g_sniff_bd;   /* 静态生存期：定时器回调时仍有效 */
/* ★ 11-29 诊断开关：0 = 完全不请求 sniff（链路保持 active）。
 * 用途：区分"Mac 上的一点点掉帧"是不是嗅探锚点造成的。
 * 串口 `sniff 0` 关闭 / `sniff 1` 恢复。 */
uint8_t g_sniff_policy_enable = 1;
static rt_timer_t g_sniff_timer = RT_NULL;
static void hfp_sniff_timer_cb(void *param)
{
    (void)param;
    if (!g_hfp_connected) return;   /* HFP 已断开，不请求 */
    /* 11-06 诊断：把"请求发出时"的关键状态打出来，一眼分清是哪类原因 ——
     *   sco=1  ⇒ 通话中，controller 不允许 sniff（正常现象，通完会重发）
     *   idle 为 0 相关的判断不在本函数，但可对照 air_mouse 日志看当时是否活跃
     * 若这里一切正常却始终进不去，就是**对端(手机/PC)拒绝了 HCI Sniff_Mode**。 */
    if (!g_sniff_policy_enable) {
        rt_kprintf("[HID] sniff req skipped (policy disabled by cmd)\n");
        return;
    }
    /* ★★★ 1.3.81 语音(SCO)期间**绝不能**让 ACL 进 sniff。
     * 现场（用户日志）：
     *     [1968246] [HID] sniff req: hfp=1 sco=1
     *     [1968463] hfp msg *msg_type 8019
     *     [1968474] >> Sniff mode            ← 语音期间 ACL 真的进了 sniff
     * 后果：SCO 已经占满时隙，ACL 又只在 sniff 锚点(100ms)才能收发 ⇒ 键盘/鼠标
     * 报告排队到锚点甚至直接丢，"语音期间发不了 HID 给电脑"就是这么来的。
     * 原注释写的是"SCO 时 controller 不允许 sniff"，实测这台控制器**允许**，
     * 所以必须由我们在应用层挡住。
     * 语音结束后再重排（这里用 SET_TIME 重启自身定时器，与 cls_autoconn 同样安全）。 */
    if (g_sco_active) {
        rt_kprintf("[HID] sniff req skipped: SCO active (ACL must stay Active for HID)\n");
        if (g_sniff_timer) {
            rt_timer_control(g_sniff_timer, RT_TIMER_CTRL_SET_TIME,
                             &(rt_tick_t){rt_tick_from_millisecond(2000)});
            rt_timer_start(g_sniff_timer);
        }
        return;
    }
    LOG_I("[HID] sniff req: hfp=%d sco=%d", g_hfp_connected, g_sco_active);
    /* ① 写 link policy：出向连接禁用 role switch(0x0004=sniff only)，保持 master。
     * sniff bit 确保链路可进 sniff（若 SCO 未活动时 sniff 可生效）。 */
    bt_wr_link_policy(&g_sniff_bd, 0x0004);
    /* ② 设置 DM 策略 KEEP_SNIFF_INTERVAL：1s 空闲即进 sniff（SDK 默认 5s，太慢）。
     * ★★ 11-28 把 interval 从 798(499ms) 压到 160(100ms)。
     * 原因（用户实测）：「划完了光标才跟过来」且**时好时坏**——取决于本次开机手机
     * 有没有让链路进 sniff。499ms 的嗅探间隔意味着：
     *   · 报文要等下一个锚点才能发 → 最多延迟半秒；
     *   · 连"退出 sniff"这条 LMP 指令本身也要等锚点送达 → 越等越久。
     * 压到 100ms 后，最坏延迟降到 1/5，退出指令也能及时送达；
     * 代价只是空闲时唤醒 2 次/秒 → 10 次/秒（鼠标使用期本来就退出 sniff）。 */
    #define VK_SNIFF_INTERVAL_SLOTS  160   /* 160 × 0.625ms = 100ms */
    hcia_wr_lp_settings_keep_sniff_interval(&g_sniff_bd, 0x0004,
        1, VK_SNIFF_INTERVAL_SLOTS, VK_SNIFF_INTERVAL_SLOTS, 4, 1, NULL);
    /* ③ 主动请求 sniff（立即进入，不等 1s 空闲）。
     * 注意：有 SCO 连接时 sniff 可能进不去（controller 限制），但无 SCO 时可生效。 */
    bt_etner_sniff_mode(&g_sniff_bd, VK_SNIFF_INTERVAL_SLOTS, 4);
    /* ④ 重试 BLE 连接参数恢复: 按当前活动状态收紧/放宽.
     * 不能无条件 relax——活跃态鼠标被降到 25Hz 会掉帧. */
    ble_app_conn_param_by_activity();
    rt_kprintf("[HID] sniff + link policy + DM keep_sniff + BLE param restore\n");
}
static void hfp_request_sniff_delayed(uint32_t delay_ms)
{
    /* ★★★ 11-10 修复：这里原来用 g_hid_env.peer_addr —— 那是 **BLE** 地址，
     * 而"手机只连经典蓝牙"时它恒为全 0（本文件 260 行的注释早就写明这一点，
     * 发 HID 报文时也早已改用 bt_cls_peer_addr()，唯独 sniff 这两处漏了）。
     *
     * 后果（用户日志逐行实证）：每次 `[HID] sniff req:` 后面紧跟
     *     write link policy error,try perform error handle
     *     svc_release gap_wr_lp_settings_compl2c_hdl ...
     * 因为地址是 0-0-0，HCI 命令直接被拒。⇒ 我们的 link policy / keep_sniff /
     * Enter Sniff **三条全部无效**，实际进 sniff 只能靠 SDK 自己的 keep_sniff
     * 计时器，日志里 1032s 才出现 `>> Sniff mode`（与注释记录的 268~331s 吻合）。
     * ⇒ 改用 bt_cls_peer_addr()（BLE 已连时取 BLE 地址，否则取经典对端地址）。 */
    const uint8_t *m = bt_cls_peer_addr();
    if (!m) return;                        /* 还没有对端地址，这次不排 */
    bt_addr_convert_to_bts((bd_addr_t *)m, &g_sniff_bd);
    if (g_sniff_timer) {
        rt_timer_stop(g_sniff_timer);
        rt_timer_delete(g_sniff_timer);
    }
    g_sniff_timer = rt_timer_create("sniff_req", hfp_sniff_timer_cb, RT_NULL,
        rt_tick_from_millisecond(delay_ms),
        RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    if (g_sniff_timer) rt_timer_start(g_sniff_timer);
}

/* PTT(语音开关键 C1)按下时提前退出 sniff：
 * HFP 空闲会自动进 sniff(间隔 798≈500ms)，突然要讲话时 SCO 建立需先退出
 * sniff(协商慢，语音开头丢/建链延迟)。提前退出为 SCO 建链铺路。
 * 由 main.c 在 C1 按下(开始语音)时调用；无 HFP 连接时无操作。 */
void ble_app_exit_sniff_for_call(void)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }
    if (!g_hfp_connected || !g_hid_env.is_connected) return;
    /* 同 hfp_request_sniff_delayed：必须用经典对端地址，g_hid_env.peer_addr 在
     * "只连经典"的场景下是全 0，发出去的 HCI 命令会被直接拒掉。 */
    {
        const uint8_t *m = bt_cls_peer_addr();
        if (!m) return;
        bt_addr_convert_to_bts((bd_addr_t *)m, &g_sniff_bd);
    }
    bt_exit_sniff_mode(&g_sniff_bd);
    LOG_I("[HID] exit sniff for call (PTT start)");
}

/* ⚠️ 覆盖 SDK __WEAK bt_sc_io_capability_rsp: 经典蓝牙 SSP 配对固定回复
 * NoInputNoOutput(无输入无输出) → 手机选 Just Works 自动配对, 无需确认。
 * 08-07 实测: 若走 Numeric Comparison(需显示并确认 6 位数字), 无屏幕设备
 * 无法确认 → 卡 274s 超时 pair fail(日志 Numeric_Value + auth_comp st22)。
 * 双保险: 事件路径(IO_CAPABILITY_IND/USER_CONFIRM_IND)兜底见事件处理。 */
void bt_sc_io_capability_rsp(BTS2S_BD_ADDR *bd)
{
    bt_io_capability_rsp(bd, IO_CAPABILITY_NO_INPUT_NO_OUTPUT, 0, 1);
}

/* HFP(经典蓝牙免提)链路连接状态查询。
 * power.c 的 RC 重校门控使用：任何蓝牙链路在线(BLE/HFP/SCO)时不做 RC 重校，
 * 避免切 LCPU 时钟+劫持 BLE MAC 忙等与随机操作撞车（08-06 偶发根因定案）。 */
uint8_t ble_app_hfp_connected(void)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return 0; }
    return g_hfp_connected;
}

/* 查询 peer_addr 是否已在已配对设备列表中（区分首次配对 vs 重连/重启）。
 * 已配对 → 设备主动发起 HFP（重连场景，手机不会主动来连 HFP）；
 * 未配对 → 开 page scan 等手机配对时主动建立经典蓝牙链路（首次配对场景）。*/
/* ★★ 11-27 诊断：打印 SDK bond 表全貌。
 * 目的：验证"同一台电脑在不同槽位配对时会互相覆盖"这一判断 ——
 *       bond 表只按对端地址索引（结构体里没有本地地址维度），
 *       所以同一 PC 配第二个槽时，旧槽的密钥应当被顶掉。
 * 用法：刷入后分别用槽1、槽2 配同一台电脑，对比两次日志的 [BOND] 段。
 * 看完可整段删除（无副作用，只读）。 */
/* sniff —— 现场开关嗅探（诊断 Mac/PC 上"轻微掉帧"是否由嗅探锚点造成）
 *   sniff 0  不请求 sniff，链路保持 active（费电但最稳）
 *   sniff 1  恢复默认策略 */
static int cmd_sniff(int argc, char **argv)
{
    extern uint8_t g_sniff_policy_enable;
    if (argc > 1) g_sniff_policy_enable = (argv[1][0] != '0');
    rt_kprintf("[HID] sniff policy = %s\n", g_sniff_policy_enable ? "ON" : "OFF (active)");
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_sniff, sniff, enable/disable sniff request: sniff 0|1);

void bt_dump_bonds(const char *tag);   /* 前向声明：下面清空后要打表 */

/* ★★ 11-28 清空全部配对（官方 API，用于恢复"表被占满"的坏状态）。
 * 场景：早期版本每次换址都新增 bond，同一台电脑可能占满 3 条 ⇒ 新配对报
 * GAPC_PAIRING_FAILED 120（无空间），连不上。此时只能整体清掉重来。 */
void bt_bond_clear_all(void)
{
    extern uint8_t connection_manager_delete_all_bond(void);
    extern void bt_cm_delete_bonded_devs(void);
    uint8_t ret = connection_manager_delete_all_bond();
    bt_cm_delete_bonded_devs();          /* 经典侧记录一起清 */
    rt_kprintf("[BOND] 清除全部配对: BLE ret=%d, 经典已清\n", ret);
    bt_dump_bonds("after clear all");
}

static int cmd_bondclr(int argc, char **argv)
{
    (void)argc; (void)argv;
    bt_bond_clear_all();
    rt_kprintf("[BOND] 请在主机端也删除该设备, 然后重新配对\n");
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_bondclr, bondclr, clear ALL bt bonds (recovery));

void bt_dump_bonds(const char *tag)
{
    extern conn_manager_pair_dev_t g_bond_info;
    rt_kprintf("[BOND] ==== %s ====\n", tag ? tag : "");
    int shown = 0;
    for (int i = 0; i < MAX_PAIR_DEV; i++) {
        if (!g_bond_info.priority[i]) continue;
        const uint8_t *a = g_bond_info.peer_addr[i].addr.addr;
        rt_kprintf("[BOND] #%d pri=%d type=%d addr=%02x:%02x:%02x:%02x:%02x:%02x "
                   "ltk=%d auth=%d\n",
                   i, g_bond_info.priority[i], g_bond_info.peer_addr[i].addr_type,
                   a[5], a[4], a[3], a[2], a[1], a[0],
                   (int)g_bond_info.ltk_present[i], (int)g_bond_info.auth[i]);
        shown++;
    }
    if (!shown) rt_kprintf("[BOND] (empty)\n");
    rt_kprintf("[BOND] ==== end (%d entries, MAX=%d) ====\n", shown, MAX_PAIR_DEV);
}

/* ★★ 11-27 按槽恢复经典密钥（同一电脑多槽场景的关键一步）。
 *
 * 背景：经典 link key 在控制器里**只按对端地址存一份**，同一台电脑配了槽1、
 * 槽2 后，控制器里只剩最后配对那一槽的 key —— 换槽回连必然认证失败
 * （实测：classic_bond=YES 但无 ENCRYPTION_IND，30 秒后被电脑断开，再弹配对）。
 *
 * BLE 侧不受影响：bond 表每条带 local_irk，协议栈能按本地身份区分，多条并存。
 *
 * 解法：经典 key 本来就是**从 BLE LTK 经 CTKD 派生**的（日志 `ilk to lk`）。
 * 只要在开机选定槽位后，找到"本槽对应的那条 bond"，重新派生一次写回控制器，
 * 经典密钥就自动变成这一槽的正确值 —— 不需要读出/保存明文密钥。
 *
 * 怎么精确找到本槽的 bond：`ble_get_local_irk()` 拿到当前本地 IRK，
 * 与 bond 表里每条 `local_irk[i]` 比对（同一台电脑的多条记录，IRK 各不相同），
 * 再加对端地址匹配，双重确认。
 */
static uint8_t g_cls_key_synced = 0;   /* 本次上电是否已同步过（避免重复派生） */
/* 运行时主机兼容标记（不按槽位号推断）:
 * HID=BLE + 经典 HFP 的槽位，SMP Pairing Response 需要按对端能力决定是否带
 * LinkKey 位——PC/Windows 用 public 地址，需要 CTKD 预置经典 key 才能免弹窗建 HFP；
 * 手机用随机地址(RPA)，必须保持 0x07 避免 Android 走 CTKD 后清掉 HOGP UUID。
 * 该标记只在本次连接的 Pairing Request 时由 vk_ble_pair_key_dist() 设置。 */
static volatile uint8_t g_host_bredr_ctkd_ok = 0;
static uint8_t vk_slot_cls_key_activate(uint8_t slot, const char *why, uint8_t allow_adopt);

/* 闭源经典栈 SC 设备库接口：每条记录 120 字节，前 8 字节为 BTS2S_BD_ADDR，
 * +8 为有效标记(1)，+12 为 key 长度(16)，+13 起为 16 字节经典 linkkey。 */
extern uint8_t sc_db_rd(BTS2S_BD_ADDR *bd, uint8_t *record);
extern uint8_t sc_db_wr(BTS2S_BD_ADDR *bd, uint8_t *record);

/* BLE 对端地址(小端字节序) -> 经典栈 BTS2S_BD_ADDR */
static void ble_peer_to_bd(const uint8_t *peer, BTS2S_BD_ADDR *bd)
{
    bd->lap = ((U32)peer[2] << 16) | ((U32)peer[1] << 8) | peer[0];
    bd->uap = peer[3];
    bd->nap = ((U16)peer[5] << 8) | peer[4];
}

/* CTKD 派生出的最近一次经典 linkkey 缓存：用于 ACL 建链前再向 HCISM
 * 补推一次，避免此前 add_dev 请求因队列/时序丢失导致 KEYMISSING 误拆对。 */
static uint8_t g_vk_last_ctkd_peer[6];
static uint8_t g_vk_last_ctkd_lk[16];
static uint8_t g_vk_last_ctkd_valid = 0;

extern void hcism_hdl_add_dev_req(void *arg);

/* 运行时 dump 闭源 HCISM 设备表（head 地址从 add handler 的 literal pool 取，
 * 偏移 +0x78 由预编译库固定；用于定位 KEYMISSING 时表里到底有没有该设备/key）。 */
void vk_hcism_dump(const char *why)
{
    uintptr_t base = ((uintptr_t)hcism_hdl_add_dev_req) & ~(uintptr_t)1;
    uint32_t lit = *(volatile uint32_t *)(base + 0x78);
    uint8_t *p = lit ? *(uint8_t **)(uintptr_t)lit : RT_NULL;
    int n = 0;

    rt_kprintf("[HCISM-DUMP] %s:", why);
    while (p && n < 6) {
        uint32_t w0 = *(volatile uint32_t *)(p + 0);
        uint16_t nap = *(volatile uint16_t *)(p + 6);
        rt_kprintf(" [%d %04X:%02X:%06X tr=%u kv=%u k0=%02X]",
                   n, nap, p[4], (unsigned)(w0 & 0xFFFFFFu),
                   *(volatile uint32_t *)(p + 8),
                   *(volatile uint32_t *)(p + 12), p[16]);
        p = *(uint8_t **)(p + 32);
        n++;
    }
    rt_kprintf(" (n=%d)\n", n);
}

/* 临时诊断 1.4.48：拦截主机->控制器 HCI 发送（lib_bt 的 hci_send_pk_2_controller 是 weak，
 * 这里给强定义做透传，确保经典认证时 Link Key Request Reply(0x040B) 等仍正常发出。
 * 12-31: 排查已完成，去掉 [HCI-TX] 打点（保留透传本身）。 */
extern void *ke_msg_alloc(uint16_t id, uint16_t dest_id, uint16_t src_id, uint16_t param_len);
extern void ke_msg_send(void *msg);
extern void hl_hci_mark_host_bt(uint16_t opcode);

void hci_send_pk_2_controller(uint8_t pk_type, uint16_t len, uint8_t *buf, uint32_t unused)
{
    uint8_t *msg;
    (void)unused;

    msg = (uint8_t *)ke_msg_alloc(0x1108, 13, 0, (uint16_t)(len + 4));
    if (!msg) return;
    *(uint16_t *)(msg + 0) = len;
    msg[2] = 0;
    msg[3] = pk_type;
    if (buf && len) memcpy(msg + 4, buf, len);
    if (pk_type == 1) hl_hci_mark_host_bt(*(uint16_t *)(msg + 4));
    ke_msg_send(msg);
}

/* 强制把经典 linkkey 再推给闭源 HCISM 设备表；优先用刚派生的 key，其次读 SC 库。 */
static void vk_hcism_repush_key(const uint8_t *peer, const char *why)
{
    BTS2S_BD_ADDR bd;
    uint8_t rec[120] __attribute__((aligned(4)));
    const uint8_t *key = RT_NULL;
    const char *src = "none";

    if (!peer) return;
    vk_hcism_dump(why);
    ble_peer_to_bd(peer, &bd);
    if (g_vk_last_ctkd_valid && memcmp(peer, g_vk_last_ctkd_peer, 6) == 0) {
        key = g_vk_last_ctkd_lk;
        src = "ctkd";
    } else if (sc_db_rd(&bd, rec) && rec[8] == 1) {
        key = rec + 13;
        src = "scdb";
    }
    if (!key) {
        rt_kprintf("[CTKD] HCISM repush(%s) skip: no key peer=%02x:%02x:%02x:%02x:%02x:%02x\n",
                   why, peer[5], peer[4], peer[3], peer[2], peer[1], peer[0]);
        return;
    }
    hcia_sm_add_dev_req(&bd, FALSE, FALSE, TRUE, (uint8_t *)key, NULL);
    rt_kprintf("[CTKD] HCISM repush(%s from %s) peer=%02x:%02x:%02x:%02x:%02x:%02x key0=%02x\n",
               why, src, peer[5], peer[4], peer[3], peer[2], peer[1], peer[0], key[0]);
}

/* BLE 配对/CTKD 前预建 SC 经典设备记录(有效标记=1)：
 * 闭源栈 scm_hci_sm_link_key_ind_idle 只有在 SC 库已有有效记录时才直接更新 key；
 * 若记录不存在会走 xst 分支，而 local LMP version 尚未同步时该分支会误删 key。
 * 这里先确保记录存在，随后 CTKD 的 sc_ble_bt_link_key_ind 就能可靠地把新 key
 * 写入 SC 库并下发给 GAP。已有有效记录时保持原样(实际 key 由 CTKD 更新)。 */
static void ble_ensure_sc_classic_record(const uint8_t *peer)
{
    BTS2S_BD_ADDR bd;
    uint8_t rec[120] __attribute__((aligned(4)));

    ble_peer_to_bd(peer, &bd);
    rt_memset(rec, 0, sizeof(rec));
    if (sc_db_rd(&bd, rec) && rec[8] == 1) {
        rt_kprintf("[CTKD] SC classic record exists (valid), let CTKD update key\n");
        return;
    }
    rt_memset(rec, 0, sizeof(rec));
    rt_memcpy(rec, &bd, sizeof(bd));
    rec[8] = 1;    /* paired/valid */
    rec[12] = 16;  /* key size */
    uint8_t ret = sc_db_wr(&bd, rec);
    rt_kprintf("[CTKD] pre-create SC classic record ret=%u (peer %02x:%02x:%02x:%02x:%02x:%02x)\n",
               ret, peer[5], peer[4], peer[3], peer[2], peer[1], peer[0]);
}

/* ★★ 11-28 死 bond 清理。
 * 配对模式换址后，旧地址的 bond 条目仍占着表位（MAX_PAIR_DEV=3）。
 * 多配几次就会把活条目挤掉。这里在栈就绪时做一次垃圾回收：
 * 用三个槽各自的本机 IRK 去比对每条 bond 的 local_irk，
 * 一条都不匹配的 ⇒ 属于"已经被换掉的旧地址" ⇒ 清掉。
 * 安全阀：若一条都匹配不上（说明算法/表示对不上，例如 IRK 字节序不同），
 * **整轮放弃**，绝不清空 —— 宁可留着死条目，也不能把正常配对全删了。 */
void ble_app_gc_dead_bonds(void)
{
    extern conn_manager_pair_dev_t g_bond_info;
    extern void btid_derive_irk_for_slot(uint8_t slot, ble_gap_sec_key_t *out);

    ble_gap_sec_key_t irk[BT_SLOT_NUM];
    uint8_t have[BT_SLOT_NUM];
    for (int s = 1; s <= BT_SLOT_NUM; s++) {
        have[s - 1] = bt_slot_get_self_addr((uint8_t)s, NULL);
        btid_derive_irk_for_slot((uint8_t)s, &irk[s - 1]);
    }

    int keep = 0, dead = 0;
    for (int i = 0; i < MAX_PAIR_DEV; i++) {
        if (!g_bond_info.priority[i]) continue;
        int m = 0;
        for (int s = 0; s < BT_SLOT_NUM; s++) {
            if (have[s] &&
                memcmp(g_bond_info.local_irk[i].key, irk[s].key, GAP_KEY_LEN) == 0) { m = 1; break; }
        }
        if (m) keep++; else dead++;
    }

    if (dead == 0) return;
    if (keep == 0) {
        rt_kprintf("[BOND GC] %d 条全部与本机 IRK 不匹配, 放弃清理(防止误删)\n", dead);
        return;
    }

    int cleared = 0;
    for (int i = 0; i < MAX_PAIR_DEV; i++) {
        if (!g_bond_info.priority[i]) continue;
        int m = 0;
        for (int s = 0; s < BT_SLOT_NUM; s++) {
            if (have[s] &&
                memcmp(g_bond_info.local_irk[i].key, irk[s].key, GAP_KEY_LEN) == 0) { m = 1; break; }
        }
        if (m) continue;
        const uint8_t *a = g_bond_info.peer_addr[i].addr.addr;
        rt_kprintf("[BOND GC] 清除死条目 #%d (peer %02x:%02x:%02x:%02x:%02x:%02x, 属已被换掉的旧地址)\n",
                   i, a[5], a[4], a[3], a[2], a[1], a[0]);
        g_bond_info.priority[i] = 0;
        g_bond_info.ltk_present[i] = false;
        memset(&g_bond_info.ltk[i], 0, sizeof(g_bond_info.ltk[i]));
        memset(&g_bond_info.local_irk[i], 0, sizeof(g_bond_info.local_irk[i]));
        memset(&g_bond_info.peer_irk[i], 0, sizeof(g_bond_info.peer_irk[i]));
        memset(&g_bond_info.peer_addr[i], 0, sizeof(g_bond_info.peer_addr[i]));
        cleared++;
    }
    rt_kprintf("[BOND GC] 本轮清理 %d 条, 保留 %d 条 (MAX=%d)\n", cleared, keep, MAX_PAIR_DEV);
}

/* 当前槽位应写入 SDK env 的基础 key_dist（运行时切槽后必须同步刷新）:
 * ble_hid_do_init() 只在开机时按 boot 槽算过一次，切到不同 HID 通道/经典开关的槽后
 * env->key_dist 会保留旧槽值；下面按当前槽重新构造，避免跨 HID 模式切槽后
 * HID=经典 槽仍按 BLE 槽的 0x07 下发（CTKD 失效）或 HID=BLE 槽被旧 0x0f 干扰。 */
static uint8_t ble_host_slot_base_key_dist(void)
{
    extern uint8_t key_config_hid_transport(void);
    extern uint8_t key_config_bt_flags(void);
    uint8_t kd = GAP_KDIST_ENCKEY | GAP_KDIST_IDKEY | GAP_KDIST_SIGNKEY;
    if ((key_config_bt_flags() & KEY_CONFIG_BT_CLASSIC_EN) &&
        key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC)
        kd |= GAP_KDIST_LINKKEY;
    return kd;
}

static void ble_host_sync_slot_key_dist(const char *why)
{
    uint8_t kd = ble_host_slot_base_key_dist();
    connection_manager_set_key_dist(kd);
    rt_kprintf("[HOST] slot%u key_dist base=0x%02x (%s, HID=%s, classic=%s)\n",
               (unsigned)bt_multi_get_slot(), (unsigned)kd, why ? why : "",
               key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC ? "classic" : "ble",
               (key_config_bt_flags() & KEY_CONFIG_BT_CLASSIC_EN) ? "on" : "off");
}

/* 主机兼容辅助（由 SDK ble_connection_manager.c 在每次 SMP Pairing Request 时调用）:
 * 不依赖槽位号，按当前槽位 HID 配置 + 对端 BLE 地址类型决定 Pairing Response：
 *   - HID=经典 且经典开: 始终 0x0f（带 LINKKEY），与旧行为一致；
 *   - HID=BLE 且经典开: public(0) PC/Windows 类主机 → 0x0f 走 CTKD 免经典弹窗；
 *                       random(1) 手机(RPA) → 0x07，Android 不走 CTKD，HOGP 正常；
 *   - 经典关闭: 0x07。
 * 注意：不能复用 SDK env->key_dist/入参 base_key_dist 作为结果，它是开机槽位的值，
 * 运行中切槽后可能已过期，必须按当前槽配置重新构造。 */
uint8_t vk_ble_pair_key_dist(uint8_t conn_idx, uint8_t peer_addr_type, uint8_t base_key_dist)
{
    extern uint8_t key_config_hid_transport(void);
    extern uint8_t key_config_bt_flags(void);
    uint8_t hid_classic = (key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC);
    uint8_t kd = GAP_KDIST_ENCKEY | GAP_KDIST_IDKEY | GAP_KDIST_SIGNKEY;

    (void)base_key_dist;
    if (!(key_config_bt_flags() & KEY_CONFIG_BT_CLASSIC_EN))
    {
        g_host_bredr_ctkd_ok = 0;
    }
    else if (hid_classic)
    {
        g_host_bredr_ctkd_ok = 1;
        kd |= GAP_KDIST_LINKKEY;
    }
    else
    {
        g_host_bredr_ctkd_ok = (peer_addr_type == 0) ? 1 : 0;
        if (g_host_bredr_ctkd_ok)
            kd |= GAP_KDIST_LINKKEY;
    }
    rt_kprintf("[HOST] pair conn%u slot%u addr_type=%u -> %s, key_dist=0x%02x (stale_base=0x%02x)\n",
               (unsigned)conn_idx, (unsigned)bt_multi_get_slot(), (unsigned)peer_addr_type,
               g_host_bredr_ctkd_ok ? "CTKD on" : "CTKD off",
               (unsigned)kd, (unsigned)base_key_dist);
    return kd;
}

/* v1.4.93: HID=BLE 槽位下发的是 key_dist=0x07(不带 LinkKey 位)，主机(Android)
 * 不会参与 CTKD，本地从 LTK 派生出的经典 key 对主机无效。只有 HID=经典 且经典
 * 开启(key_dist=0x0f)时，CTKD 派生 key 才是双方共有的有效经典 key。
 * 运行时主机兼容：HID=BLE+经典 HFP 且本次对端为 public 地址的 PC 时，
 * Pairing Response 已带 LinkKey 位，主机也参与了 CTKD，此时派生 key 同样有效。 */
static uint8_t cls_ctkd_key_allowed(void)
{
    extern uint8_t key_config_bt_flags(void);
    extern uint8_t key_config_hid_transport(void);
    if (!(key_config_bt_flags() & KEY_CONFIG_BT_CLASSIC_EN)) return 0;
    if (key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC) return 1;
    return g_host_bredr_ctkd_ok ? 1 : 0;
}

void ble_app_sync_classic_key(const char *why)
{
    extern uint8_t bt_multi_get_slot(void);
    extern uint8_t bt_slot_get_addr(uint8_t slot, uint8_t *out6);
    extern conn_manager_pair_dev_t g_bond_info;
    extern uint8_t key_config_bt_flags(void);

    if (!(key_config_bt_flags() & KEY_CONFIG_BT_CLASSIC_EN)) return;  /* 经典关着, 不用管 */
    if (g_cls_key_synced) return;

    uint8_t slot = bt_multi_get_slot();
    uint8_t peer[6];
    if (!bt_slot_get_addr(slot, peer)) {
        rt_kprintf("[CLS KEY] slot%d 无记录, 跳过经典密钥同步 (%s)\n", slot, why);
        return;
    }

    /* v1.4.62: 先把本槽已存档的经典 linkkey 装载回 SC 库 + HCISM；
     * 仅开机首次允许收编旧固件遗留在 SC 库里的 key（运行中切槽不猜）。
     * v1.4.92: 本槽已有有效经典 key 时直接使用，绝不再从 BLE LTK 重派生覆盖。
     * 手机槽 HID=BLE(key_dist=0x07) 的经典 HFP 走真实经典配对，手机保存的是
     * 经典 SSP 协商出的 key；若开机仍用 LTK 重派生 CTKD key 覆盖，手机不认，
     * 重启后经典认证失败、HFP 连不上，还会再弹一次经典配对。 */
    uint8_t have_saved_key = vk_slot_cls_key_activate(slot, why, (why && strcmp(why, "bt stack ready") == 0) ? 1 : 0);
    if (have_saved_key) {
        g_cls_key_synced = 1;
        return;
    }
    /* v1.4.93: HID=BLE 槽位没有已保存的经典 key 时不要从 BLE LTK 派生：
     * key_dist=0x07 下主机不走 CTKD，派生出的 key 双方不一致，回 LinkKey
     * Reply 会让手机 LMP Response Timeout 并丢掉经典绑定。保持“无经典 key”，
     * 让首次 HFP 建链走手机主动发起的经典 SSP 配对，成功后由 HFP connected
     * 路径采集真实 key 存入本槽，后续开机直接用已存 key。 */
    if (!cls_ctkd_key_allowed()) {
        g_cls_key_synced = 1;
        rt_kprintf("[CLS KEY] slot%d HID=BLE(no CTKD LinkKey): skip LTK->LK derive, wait classic SSP pairing (%s)\n",
                   slot, why);
        return;
    }

    ble_gap_sec_key_t my_irk;
    rt_memset(&my_irk, 0, sizeof(my_irk));
    if (ble_get_local_irk(&my_irk) != 0) {
        rt_kprintf("[CLS KEY] 取本机 IRK 失败, 跳过 (%s)\n", why);
        return;
    }

    for (int i = 0; i < MAX_PAIR_DEV; i++) {
        if (!g_bond_info.priority[i]) continue;
        if (memcmp(peer, g_bond_info.peer_addr[i].addr.addr, BD_ADDR_LEN) != 0) continue;
        if (memcmp(my_irk.key, g_bond_info.local_irk[i].key, GAP_KEY_LEN) != 0) continue;

        /* 命中：这条就是"本槽 + 本机地址"对应的 bond */
        connection_manager_convert_ltk_to_ilk(i);   /* LTK->ILK, H6 回调链式写回经典栈 */
        g_cls_key_synced = 1;
        rt_kprintf("[CLS KEY] slot%d 命中 bond#%d (peer %02x:%02x:%02x:%02x:%02x:%02x, IRK 匹配), "
                   "re-derive classic key (%s)\n",
                   slot, i, peer[5], peer[4], peer[3], peer[2], peer[1], peer[0], why);
        return;
    }
    rt_kprintf("[CLS KEY] slot%d 没有与本机 IRK 匹配的 bond (共 %d 条), 等配对后再说 (%s)\n",
               slot, MAX_PAIR_DEV, why);
}

/* 当前槽位是否与 addr 存在 BLE bond：按 (对端 + 当前槽本地 IRK) 精确匹配，
 * 只认本槽自己的独立配对数据，不引用其它槽的同对端 bond。 */
static uint8_t hfp_peer_is_bonded(const uint8_t *addr)
{
    return bt_slot_bond_exists(bt_multi_get_slot(), addr);
}

/* 读取当前槽对端 COD：优先用 v7 持久化的 peer_cod（ACL_CONNECTED 上报时按槽存，
 * 因为 SDK bond 表里的 dev_cls 旧记录是 0 且 bt_cm_add_bonded_dev 不会更新它）；
 * 没有再退回 SDK bond 表（兼容刚升级、还没学到 COD 的情况）。 */
static uint32_t hfp_peer_cod_value(void)
{
    uint32_t cod = bt_slot_get_peer_cod(bt_multi_get_slot());
    if (cod) return cod;
    bt_cm_dev_info_t *dev = bt_cm_get_bonded_dev_by_addr(g_hid_env.peer_addr);
    return dev ? dev->dev_cls : 0;
}
static uint8_t hfp_peer_cod_major(void)
{
    return (uint8_t)((hfp_peer_cod_value() >> 8) & 0x1F);
}

/* 返回 addr 在当前槽位名下的 bond 在 SDK bond 表(g_bond_info)中的【原始索引】，
 * 找不到或只属于其它槽时返回 -1。
 * ⚠️ 不能用 connection_manager_get_bonded_devices 的返回序(它压缩了空位,
 * 索引错位), CTKD 重派生 API 需要 g_bond_info 原始索引。 */
static int hfp_peer_bond_index(const uint8_t *addr)
{
    return bt_slot_bond_index(bt_multi_get_slot(), addr);
}

/* 从 BLE LTK 重新派生经典 linkkey 并写回经典栈(CTKD: LTK->ILK->LK, H6 异步)。
 * 解决经典 key 被覆盖/被闭源栈删除导致的 HFP 认证失败 —— key 自愈, 无需重配对。
 * 异步完成, 调用方需延迟 HFP_REDERIVE_DELAY_MS 再重试连接。 */
static void hfp_rederive_classic_key(void)
{
    if (!cls_ctkd_key_allowed()) {
        rt_kprintf("[BLE HID] HFP key re-derive skipped: HID=BLE, CTKD classic key not shared with host\n");
        return;
    }
    int i = hfp_peer_bond_index(g_hid_env.peer_addr);
    if (i < 0) {
        rt_kprintf("[BLE HID] HFP key re-derive: no BLE bond for peer, skip\n");
        return;
    }
    connection_manager_convert_ltk_to_ilk(i);   /* LTK->ILK; H6 回调自动链 ILK->LK 并写回 */
    rt_kprintf("[BLE HID] HFP key re-derive from BLE LTK (bond idx=%d)\n", i);
}

/* HFP 主动连管理线程状态(声明在 hfp_bt_key_valid/hfp_mgr_thread_entry 之前供其使用) */
static uint32_t g_wait_phone_ms = 0;  /* 已配对: 先等手机主动来连的累计时长(超时后设备主动连) */
static uint8_t g_ble_param_updated = 0;  /* 手机 BLE 连接参数协商完成(手机 BLE 初始化稳定) */
static uint8_t g_hfp_failed_once = 0;  /* 本 BLE 会话内 HFP 连接尝试失败过(先等手机, 30s 后才主动连) */
static uint8_t g_stale_bond_cleared = 0;  /* 认证类失败(手机删配对/重配): 暂缓主动连, 等 CTKD 派生新 key 后恢复 */
static uint8_t g_auth_fail_cnt = 0;    /* 认证类失败连续计数(≥3 才真删 key, 防 key 永久失效死循环) */
static rt_sem_t g_hfp_mgr_sem = RT_NULL;  /* 唤醒 hfp_mgr 线程做"等 key 就绪→主动连"(事件线程不阻塞) */
static uint8_t g_phone_acl_up = 0;     /* 手机已主动来连且 ACL 建立(dir=1): 设备绝不主动连(双连接冲突) */
static rt_tick_t g_phone_acl_up_tick = 0;  /* 12-17: ACL(dir=1) 建起时刻。兜底请求直接按 tick 判超时,
                                            * 不再只依赖软定时器看门狗(实测 v2.5.2 下看门狗未触发,
                                            * 导致主机只开 HID 不建 HFP 时 pscan 兜底被永久短路)。 */
/* v1.4.69: 经典回连协调状态（PC 蓝牙关开/主机蓝牙重启防抢连）
 * 日志实证（2026-12-25）：电脑蓝牙关掉再开时，BLE 很快回来，但设备在旧主动 page
 * 还在途 + Windows 自己 page 设备的同时又发起 HFP，结果 res=13 / res=12；随后
 * `ACL_CONNECT_IND` 已表明入向连接进行中（旧代码未处理），设备又在 2s 后发
 * `HFP connect attempt 2` 撞上入向 ACL，入向连接拖到 res=8 超时，BLE→HFP 达 40.8s。
 * 这里统一维护：①入向 ACL pending 守卫 ②主机掉线后先等主机 page 的宽限期
 * ③失败退避档位 ④重连窗口内提高 BLE 监督超时下限。 */
#define CLS_INCOMING_GUARD_MS       8000   /* 入向 ACL 等待上限：超时自动解除，允许兜底主动连 */
/* v1.4.88: 新配对后先纯监听、给 Windows 自己发起 page/HFP 的机会。
 * 日志实证（v1.4.87 新电脑配对）：
 *  - slot2：CTKD 出 key 后设备立即主动 page → res=0x0D 撞车 → 主机 page 进来后 8.28s 连上；
 *  - slot3：设备抢先建起 dir=0 ACL，Windows 接受 ACL/加密却 30s 不响应设备发起的
 *    RFCOMM/HFP，直到 RFCOMM 超时拆链、主机重新 page 才 35.2s 连上。
 * 同一台 Windows 在配对成功后约 3.8s 自己 page 进来。因此新配对给 5s 监听宽限
 * （50%+交织 page scan），主机不来才由设备兜底主动连（兼容不主动回连的手机）。 */
#define CLS_FRESH_PAIR_GRACE_MS     5000
#define CLS_HOST_GRACE_MS          25000   /* 主机重连后先监听、等主机来 page 的窗口。
                                             * Windows 蓝牙关得越久，经典栈就绪越晚：短关约 6s 来 page，
                                             * 长关实测约 22s 才来(v1.4.71 日志)。8s 固定宽限会过早主动 page
                                             * 被 res=13 拒掉且白耗 ~11s；改成 25s 纯监听窗口，把 6~22s
                                             * 的主机 page 都接住，满 25s 仍没来才设备兜底主动连。 */
#define CLS_HOST_LOSS_RECENT_MS    30000   /* 掉线多久内重连算“主机蓝牙重启”场景 */
#define CLS_HOST_PAIR_LOSS_MS       5000   /* BLE/经典几乎同时掉线判为同一次主机掉线 */
#define CLS_RECONN_SUP_TO_MIN        200   /* 重连窗口 BLE sup_to 下限(×10ms=2s)，防主机忙时 BLE 超时 */
static volatile uint8_t g_cls_incoming_pending = 0;  /* 1=已收到入向 ACL_CONNECT_IND，正等 ACL_CONNECTED */
static rt_tick_t g_cls_incoming_tick = 0;
static uint8_t g_cls_incoming_peer[6];
/* v1.4.77: 主动 page 失败后的“只监听、不主动”窗口。实测 v1.4.76：首次主动连
 * 与 Windows 的 page 撞车以 res=0x0D 失败后，1.5s/3s 立刻重试分别得到 0x0C
 * （Command Disallowed）和 0x0B（ACL already exists），之后控制器/栈状态卡死、
 * 永远 0x0B。失败后先 cancel+disconnect 清状态，再高占空比 page scan 监听
 * 8s，让主机碰撞后紧跟着来的 page 能接住，监听结束仍没来才主动重试。 */
#define CLS_FAIL_LISTEN_MS        8000
/* v1.4.83: 2.5s→5s。v1.4.82 日志(7.1s 新最好): 短 page 3.37s 超时后，Windows
 * 主机 page 在 2.75s 后才到，只差 0.25s 就错过 2.5s 监听窗(全靠 quick retry
 * 的 800ms 延迟还没发 page 才接住)；而且 5~7s 是 Windows 主机 page 的常见
 * 到达区间。第一次失败后直接听满 5s，稳定接住早到的主机 page；晚到(12s+)
 * 的由 quick retry 撞车/第二轮 8s 监听接住。 */
#define CLS_FAIL_LISTEN_QUICK_MS  5000
/* 12-31: 0x04(Page Timeout) 是对端没在监听 page，不是撞车/忙；5s/8s 的“等主机
 * page”窗口基本等不到，只会把下一次主动 page 往后推。0x04 改用短监听 + 800ms
 * 快重试（见 page_scan_timeout_cb），并在本轮经典回连里把 BLE 让到 30~40ms。 */
#define CLS_FAIL_LISTEN_PAGETO_MS 1500
static rt_tick_t g_cls_fail_listen_until = 0;
static uint8_t  g_cls_fail_listen_cnt = 0;   /* 本轮 BLE 会话里连续失败次数 */
static uint8_t  g_cls_last_fail_res = 0;     /* 最近一次出向 ACL 失败 res（区分 0x04） */
/* 12-31: 经典出向 page 0x04 失败后的 BLE 让步窗口。
 * 现场日志：BLE 先连且被 AirMouse ACTIVE 锁在 7.5ms 时，经典 page 连续 3 次
 * 0x04（每次 2.56s），主机约 38s 不应答；空鼠空闲把 BLE 放宽到 40ms 后，下一次
 * page 0.66s 就建链。首连成功路径完全不受影响（只有第一次 0x04 后才置位）；
 * 置位期间禁止 tighten，失败监听/重试期间保持 30~40ms；ACL 建起 / HFP 连上 /
 * BLE 断连 / 新会话即清。 */
static uint8_t  g_cls_ble_relax_for_reconn = 0;
static uint8_t g_cls_host_loss_sig = 0;   /* 1=上一次掉线像主机蓝牙断电/重启（BLE+经典同时丢） */
static rt_tick_t g_cls_host_loss_tick = 0;
static rt_tick_t g_cls_ble_lost_tick = 0; /* 最近一次 BLE 掉线时刻（判同时掉线用） */
static uint8_t g_cls_host_grace = 0;      /* 1=主机掉线重连/新配对宽限期，先别主动 page */
static rt_tick_t g_cls_host_grace_until = 0;
static uint32_t g_cls_host_grace_ms = 0;
/* v1.4.72: 1=本轮需要“快速在已有 ACL 上补 HFP”的会话（主机蓝牙重启监听窗口，或
 * v1.4.73 设备重启后的首次回连）。持续到 HFP 连上 / BLE 断开 / 切槽为止。
 * 期间主机主动 page 进来建了 ACL 却迟迟不建 HFP 时，用短看门狗(2s)立即在已有
 * ACL 上补 HFP，不再空等 20s。 */
static uint8_t g_cls_fast_hfp_session = 0;
static uint8_t g_cls_last_acl_dir = 1;    /* v1.4.87: 最近一次 ACL 建立方向 0=设备发起 1=主机发起 */
/* v2.0.3: 2.0.2 延迟后仍失败，日志证明直接调 hcia_sm_encrypt_req 走的是
 * HCI_SM st:0 evt:1 -> st:2 evt:6 分支：出向 ACL 上 SM 停在 st:2，
 * evt:7 后直接发 0413，随后 st:2 evt:9 -> st:3 evt:3 即被远端 0x05 拆链，
 * 永远到不了入向路径的 st:4->st:5->st:6->st:7(Encryption status updated)。
 * 而同一把 key、同固件在 Boot1(主机入向 dir=1)是 HID L2CAP 探测触发的
 * HCI_SM st:0 evt:2 路径，加密正常完成。这里改为出向 ACL 稳定后发
 * bt_hid_connect_requset，让 L2CAP 安全请求走与 Boot1 相同的 evt:2 路径。 */
/* 12-31: 400ms 偏保守。先 150ms 触发走 bt_hid_connect_requset 的 L2CAP 安全路径(evt:2)，
 * 250ms 后(总计 400ms)再补一次兜底：若首次已在途，SDK 会因地址已登记直接返回，无副作用；
 * 若首次被栈状态拒绝则这次补上。若短延时导致认证/加密异常，把 CLS_OUT_ENC_DELAY_MS 调回 400。 */
#define CLS_OUT_ENC_DELAY_MS     150
#define CLS_OUT_ENC_FALLBACK_MS  250
static rt_timer_t g_cls_out_enc_timer = RT_NULL;
static uint8_t g_cls_out_enc_peer[6];
static volatile uint8_t g_cls_out_acl_up = 0;
static uint8_t g_cls_out_enc_retried = 0;   /* 0=首次触发 1=已补过兜底 */
/* v1.4.87: 设备主动 page 建起的 ACL(dir=0) 在 Windows 上偶发认证失败 0x05
 * (ACL 能连上、但本端驱动的认证/加密被拒，约 1.2s 后被远端拆链)。这不是本机
 * linkkey 失效(主机随后 page 进来的 dir=1 用同一把 key 能直接连上)，不能按
 * "stale bond" 永久只监听——电脑蓝牙开着时 Windows 长期不会主动 page，就会
 * 一直连不上。这里把这类失败当作可恢复的出向尝试：先 50% 交织监听接主机
 * page，再主动重试；连续失败到上限后才回退旧的"等主机"策略(仍用 50% 监听，
 * 且不删 key)。 */
#define CLS_OUT_AUTH_FAIL_MAX   6
static uint8_t g_cls_out_auth_fail_cnt = 0;
static uint8_t g_cls_backoff_idx = 0;     /* 失败退避档：0→1.5s, 1→3s, 2+→5s */
/* 经典蓝牙(BR/EDR)协议栈就绪标志(BT_STACK_READY 置位): 配对完成后恢复
 * page scan 前判断用 —— 栈未就绪时 set_scan_mode 无效, 由 STACK_READY 兜底。 */
static uint8_t g_br_ready = 0;
/* 广播活动标志：供"断连后按键唤醒再广播"判断是否已在广播，避免重复 start */
static uint8_t g_adv_active = 0;
static rt_tick_t g_ble_conn_tick = 0;   /* BLE 连上时刻(tick): 用于实测 BLE→HFP 连接耗时 */
static uint8_t  g_hfp_connect_dir = 0;  /* 本次 HFP 由谁建立: 0=设备抢发, 1=手机/主机来连 */
/* v1.4.88: 主机已发起 HFP SLC（SDK BTS2MU_HF_CONN_IND）。入向 SLC 进行中时
 * 禁止任何应用层主动补连（HID 打开兜底 / hfp_mgr / pscan 定时器 / ACL 看门狗），
 * 否则会在同一 ACL 上并发第二次连接请求（CONN_CFM res:13）并误判 winner。
 * 守卫超时兜底：极端情况下 SDK 没派发成功/失败事件时自动释放。 */
#define HFP_INCOMING_GUARD_MS       8000
static volatile uint8_t g_hfp_incoming_pending = 0;
static rt_tick_t g_hfp_incoming_tick = 0;

/* 设备侧是否有该设备的 BR/EDR link key(经典蓝牙 bonded)。
 * ⚠️ 与 hfp_peer_is_bonded(BLE LTK) 完全不同: BR/EDR 主动连能否认证通过
 * 取决于这个 key——手机删配对重新配对时, BLE LTK 可能还在(误判 bonded)
 * 但 BR/EDR key 是旧值 → 主动连认证失败(st22)。CTKD 派生后把【新 key】
 * 写入设备侧(wr lk), 此后主动连才有效。08-07 实测日志 13 定案。 */
static uint8_t hfp_bt_key_valid(void)
{
    /* 类型由 bt_connection_manager.h 提供（原来这里写的是 void*，与头文件冲突） */
    return bt_cm_get_bonded_dev_by_addr(g_hid_env.peer_addr) != NULL;
}

/* v1.4.52: 把 CTKD 新派生的经典 linkkey 显式写回 SC 经典库(有效记录)。
 * 仅依赖闭源 sc_ble_bt_link_key_ind 在同对端已存在有效记录时并不可靠：
 * 实测同一台 PC 同时出现在 slot2 时，SC 库里保留的是 slot2 旧 key(0x11)，
 * CTKD 派生新 key(0x92) 后 SC 库没更新，HFP 管理线程读 sc_db 又拿旧 key
 * 去 repush HCISM，经典认证用错 key 失败(0x22/0x08)。这里主动覆盖记录。 */
static void vk_update_sc_classic_key(const uint8_t *peer, const uint8_t *lk)
{
    BTS2S_BD_ADDR bd;
    uint8_t rec[120] __attribute__((aligned(4)));

    if (!peer || !lk) return;
    ble_peer_to_bd(peer, &bd);
    rt_memset(rec, 0, sizeof(rec));
    if (sc_db_rd(&bd, rec) && rec[8] == 1) {
        /* 12-31: 已有有效记录且 16B key 相同 → 不再 sc_db_wr。
         * 该函数每 boot 在 BT_STACK_READY 都会走一次，而 sc_db_wr 会写 SIF_BLE 的
         * SC_DBn(len=120) KV：FlashDB 每次 set 都追加新条(~150B) 再删旧条，约几十次
         * 开机就填满 16KB KVDB，触发 ~300ms GC（2.0.7 日志实测，2.0.8 跟踪确认）。
         * key 未变时跳过写 flash，消除这条周期性拖慢。 */
        if (rt_memcmp(rec + 13, lk, GAP_KEY_LEN) == 0) {
            rt_kprintf("[CTKD-APP] SC classic record key unchanged, skip write key0=%02x\n", lk[0]);
            return;
        }
    } else {
        rt_memset(rec, 0, sizeof(rec));
        rt_memcpy(rec, &bd, sizeof(bd));
        rec[8] = 1;     /* paired/valid */
        rec[12] = 16;   /* key size */
    }
    rt_memcpy(rec + 13, lk, GAP_KEY_LEN);
    uint8_t ret = sc_db_wr(&bd, rec);
    rt_kprintf("[CTKD-APP] SC classic record key update ret=%u key0=%02x\n", ret, lk[0]);
}

static void vk_cache_ctkd_key(const uint8_t *peer, const uint8_t *lk)
{
    memcpy(g_vk_last_ctkd_peer, peer, 6);
    memcpy(g_vk_last_ctkd_lk, lk, 16);
    g_vk_last_ctkd_valid = 1;
}

static void vk_ensure_bt_cm_bond(const uint8_t *peer)
{
    if (bt_cm_get_bonded_dev_by_addr((uint8_t *)peer) != RT_NULL) return;
    bt_cm_dev_info_t dev;
    rt_memset(&dev, 0, sizeof(dev));
    ble_peer_to_bd(peer, &dev.bd_addr);
    dev.role = BT_LINK_SLAVE;
    dev.link_type = BT_LINK_PHONE;
    dev.is_reconn = 0;
    dev.is_use = 1;
    bt_cm_add_bonded_dev(&dev, 0);   /* force=0: 表满也不抢占/删别人的 key */
    rt_kprintf("[SLOT KEY] bt_cm add classic bond %s\n",
               bt_cm_get_bonded_dev_by_addr((uint8_t *)peer) ? "OK" : "FAIL(table full)");
}

/* 从闭源 SC 库读出 peer 当前的经典 linkkey，记到指定槽名下（经典配对/HFP 建链成功
 * 后调用：此刻 SC 库里的 key 一定是刚刚通过认证、属于当前槽这份身份的 key）。 */
static void vk_capture_cls_key_from_sc(uint8_t slot, const uint8_t *peer, const char *why)
{
    BTS2S_BD_ADDR bd;
    uint8_t rec[120] __attribute__((aligned(4)));
    if (!peer) return;
    ble_peer_to_bd(peer, &bd);
    if (!(sc_db_rd(&bd, rec) && rec[8] == 1)) {
        rt_kprintf("[SLOT KEY] capture(%s) slot%u: SC db no valid key\n", why, slot);
        return;
    }
    vk_cache_ctkd_key(peer, rec + 13);
    bt_slot_cls_key_save(slot, peer, rec + 13);
}

/* v1.4.62: 切槽/开机/重连前，把目标槽自己的经典 linkkey 写入共享的 SC 库 + HCISM 表。
 * 背景：闭源经典栈只按对端 BD_ADDR 存一条 key，同一台主机配到多个槽时会互相覆盖；
 * v6 在 bt_slot 里按槽各存一份，这里在使用前把目标槽那份“装载”回协议栈。
 * 另外做一次旧固件(v5)兼容：SC 库里已有本槽 peer 的有效 key 且本槽还没存过时，
 * 开机阶段收编到当前槽（仅开机首次；运行中切槽不猜，避免把别的槽的 key 认成本槽）。 */
static uint8_t vk_slot_cls_key_activate(uint8_t slot, const char *why, uint8_t allow_adopt)
{
    extern uint8_t key_config_bt_flags(void);
    uint8_t peer[6], key[16];
    BTS2S_BD_ADDR bd;
    uint8_t rec[120] __attribute__((aligned(4)));

    if (!(key_config_bt_flags() & KEY_CONFIG_BT_CLASSIC_EN)) {
        g_vk_last_ctkd_valid = 0;
        rt_kprintf("[SLOT KEY] activate(%s) slot%u: classic disabled, skip\n", why, slot);
        return 0;
    }
    if (!bt_slot_get_addr(slot, peer)) {
        g_vk_last_ctkd_valid = 0;
        rt_kprintf("[SLOT KEY] activate(%s) slot%u: slot empty, skip\n", why, slot);
        return 0;
    }
    if (bt_slot_cls_key_get(slot, NULL, key)) {
        BTS2S_BD_ADDR bd_s;
        uint8_t saved_peer[6];
        bt_slot_cls_key_get(slot, saved_peer, NULL);
        if (memcmp(saved_peer, peer, 6) != 0) {
            /* 存档 key 属于本槽旧对端（异常残留），不能装给当前对端 */
            g_vk_last_ctkd_valid = 0;
            rt_kprintf("[SLOT KEY] activate(%s) slot%u: stored key peer mismatch, ignored\n", why, slot);
            return 0;
        }
        ble_peer_to_bd(saved_peer, &bd_s);
        /* 先用目标槽自己的 key 覆盖 SC 库（vk_update_sc_classic_key 会保留记录其余字段） */
        vk_update_sc_classic_key(saved_peer, key);
        /* 同步覆盖 CTKD 缓存：否则同对端出现在别的槽时，repush 会拿缓存里的别槽 key */
        vk_cache_ctkd_key(saved_peer, key);
        vk_hcism_repush_key(saved_peer, why);
        vk_ensure_bt_cm_bond(saved_peer);
        rt_kprintf("[SLOT KEY] activate(%s) slot%u peer %02x:%02x:%02x:%02x:%02x:%02x key0=%02x\n",
                   why, slot, saved_peer[5], saved_peer[4], saved_peer[3],
                   saved_peer[2], saved_peer[1], saved_peer[0], key[0]);
        return 1;
    }
    g_vk_last_ctkd_valid = 0;   /* 本槽没有 key：清缓存，防止把上一槽的 key 推出去 */
    ble_peer_to_bd(peer, &bd);
    if (allow_adopt && sc_db_rd(&bd, rec) && rec[8] == 1) {
        bt_slot_cls_key_save(slot, peer, rec + 13);
        vk_cache_ctkd_key(peer, rec + 13);
        vk_ensure_bt_cm_bond(peer);
        rt_kprintf("[SLOT KEY] activate(%s) slot%u: adopted legacy SC key peer %02x:%02x:%02x:%02x:%02x:%02x key0=%02x\n",
                   why, slot, peer[5], peer[4], peer[3], peer[2], peer[1], peer[0], rec[13]);
        return 1;
    }
    rt_kprintf("[SLOT KEY] activate(%s) slot%u: no stored classic key for peer %02x:%02x:%02x:%02x:%02x:%02x "
               "(需重新配对一次以采集该槽 key)\n",
               why, slot, peer[5], peer[4], peer[3], peer[2], peer[1], peer[0]);
    return 0;
}

/* CTKD H6 链路完成后的应用侧回调（由 ble_connection_manager.c 调用）：
 * 1) 把经典设备补登记进 bt_cm 经典绑定表（BLE 配对不会走经典 BTS2MU_SC_PAIR_IND，
 *    原逻辑会一直判 classic_bond=NO / key lost，HFP 管理线程也要空等 40s）；
 * 2) 唤醒 HFP 管理线程，让主动连接/回连尽快推进。
 * 仅在 CTKD 已派生并下发 key 之后调用，避免 BLE 刚配对完 key 还没就绪就抢连。 */
/* v2.0.4: BLE 有时在经典 BT 栈就绪(BT_STACK_READY, 约 26.5s)之前就连上(约 23s)。
 * 此时 CTKD 回调 / BLE_CONNECTED 里的经典初始化若提前执行，会在经典栈未就绪时
 * 调 sc_db_wr / hcia_sm_add_dev_req / bt_interface_set_scan_mode，把闭源 SM/HCI_SM
 * 状态带脏：之后设备主动 page 建起 ACL(dir=0) 时，L2CAP 安全请求只走
 * st0 evt2 -> st4/st5/st6 evt11 短路，完全不发 0411/040B/0413，Windows 等不到
 * 加密几秒后以 0x05 拆链，且之后每轮重试都一样；而 BLE 在栈就绪后才连上的
 * 那次，同一条路径能正常发出 HCI-TX 并加密成功 → 表现为“重启有时能连有时不能”。
 * 这里把栈就绪前的 CTKD key 应用与经典首次回连初始化统一挂起，等 BT_STACK_READY 再做。 */
static volatile uint8_t g_cls_pending_ready = 0;
static volatile uint8_t g_cls_pending_boot = 0;
static volatile uint8_t g_pending_ctkd_valid = 0;
static uint8_t g_pending_ctkd_peer[6];
static uint8_t g_pending_ctkd_lk[16];

void vk_ctkd_link_key_ready(const uint8_t *peer, const uint8_t *lk)
{
    if (!peer || !lk) return;
    if (!g_br_ready) {
        memcpy(g_pending_ctkd_peer, peer, 6);
        memcpy(g_pending_ctkd_lk, lk, 16);
        g_pending_ctkd_valid = 1;
        rt_kprintf("[CTKD-APP] classic stack not ready -> defer CTKD key apply lk0=%02x\n", lk[0]);
        return;
    }
    if (!cls_ctkd_key_allowed()) {
        /* v1.4.93: HID=BLE 槽位 key_dist=0x07，主机不会接受本地 CTKD 派生的
         * 经典 key。不能把这把“单边 key”存进槽位/SC/HCISM，否则 HFP 建链时
         * 回 LinkKey Reply 与手机不匹配 → LMP Response Timeout → 手机删掉经典
         * 绑定，也不会进入经典 SSP 配对。
         * 若本槽已有真实经典配对保存的 key 则重新装载它覆盖闭源刚推入的 CTKD key；
         * 若没有(全新配对)则清掉闭源刚推的经典 key，让手机走一次经典 SSP 配对。 */
        uint8_t slot = bt_multi_get_slot();
        uint8_t saved_peer[6], saved_key[16];
        g_vk_last_ctkd_valid = 0;
        if (bt_slot_cls_key_get(slot, saved_peer, saved_key) &&
            memcmp(saved_peer, peer, 6) == 0) {
            rt_kprintf("[CTKD-APP] HID=BLE: ignore CTKD LK0=%02x, keep stored classic key0=%02x\n",
                       lk[0], saved_key[0]);
            vk_slot_cls_key_activate(slot, "ctkd ignored", 0);
        } else {
            extern void bt_cm_delete_bonded_devs_and_linkkey(uint8_t *addr);
            extern uint16_t bts2_task_get_app_task_id(void);
            extern void sc_unpair_req(uint16_t tid, BTS2S_BD_ADDR *bd);
            BTS2S_BD_ADDR bd;
            rt_kprintf("[CTKD-APP] HID=BLE: discard non-shared CTKD LK0=%02x, wait classic SSP pairing\n", lk[0]);
            ble_peer_to_bd(peer, &bd);
            if (bt_cm_get_bonded_dev_by_addr((uint8_t *)peer) != RT_NULL)
                bt_cm_delete_bonded_devs_and_linkkey((uint8_t *)peer);
            else
                sc_unpair_req(bts2_task_get_app_task_id(), &bd);
        }
        if (g_hfp_mgr_sem) rt_sem_release(g_hfp_mgr_sem);
        return;
    }
    vk_cache_ctkd_key(peer, lk);
    rt_kprintf("[CTKD-APP] classic linkkey ready peer=%02x:%02x:%02x:%02x:%02x:%02x lk0=%02x\n",
               peer[5], peer[4], peer[3], peer[2], peer[1], peer[0], lk[0]);
    /* v1.4.52: 先确保 SC 经典库已是新 key，再 repush/唤醒 HFP 线程，
     * 避免 HFP 线程读 sc_db 拿到旧 key 又把旧 key 推回 HCISM。 */
    vk_update_sc_classic_key(peer, lk);
    /* v1.4.62: 把这份 key 按当前槽独立存档，后续切到其它槽再切回来照此恢复 */
    bt_slot_cls_key_save(bt_multi_get_slot(), peer, lk);
    /* 双保险：CTKD 回调刚结束时再向 HCISM 推一次（闭源 add 消息偶发未落入表） */
    vk_hcism_repush_key(peer, "ctkd_ready");
    vk_ensure_bt_cm_bond(peer);
    if (g_hfp_mgr_sem) rt_sem_release(g_hfp_mgr_sem);
}

/* ============ 仅经典链路(手机)的主动回连 ============
 * 背景：整套 HFP 主动连逻辑(hfp_mgr_thread / pscan 链 / hfp_retry)全部挂在
 *       `g_hid_env.is_connected`(BLE) 上。手机只走经典蓝牙、BLE 从不连
 *       ⇒ 设备永远不会主动发起 ⇒ 每次都要在手机上点一下"连接"。
 * 做法：独立一条只依赖经典链路的回连定时器，完全不看 BLE 状态：
 *   - 目标地址：本次会话记下的经典对端 → 没有则用当前槽位里存的已配对地址
 *   - 只在"确实没有任何宿主连着"时发起；手机正在来连(g_phone_acl_up)或
 *     已判定要等主机重配(g_stale_bond_cleared)时不插手(避免双连接认证冲突)
 *   - 失败按 3s 间隔重试，最多 5 次即收敛(避免无脑 page 打扰手机 + 费电)
 *   - 设备侧没有 BR/EDR link key 时直接不发起(发起也必然认证失败)
 * 触发点：蓝牙栈就绪后 3s、HFP 断开后 3s、按键唤醒时 300ms。 */
static rt_timer_t g_cls_conn_timer = RT_NULL;
static uint8_t g_cls_conn_tries = 0;

/* ★★★ 11-15 断连锁 —— 解决"没有按键也会自己唤醒"
 * 现象：PC 蓝牙关掉后，设备每隔十几秒自己从 DEEP 醒一次，日志 `[pm]WSR:0x80`。
 *   0x80 = HPSYS_AON_WSR_LP2HP_IRQ（低功耗核/蓝牙子系统把主核叫醒），不是按键/RTC。
 * 根因：断连后 `bt_cls_autoconn_kick()` 会重置重试计数并重新排 5 次重连（间隔 3s），
 *   每次都拉起蓝牙协议栈 → 射频活动 → 又把主核唤醒 → 醒了又重试 ……
 *   日志里 `[CLS] auto connect #1..#5` 反复从 #1 开始，就是"计数被重置 + 重新来一轮"。
 * 对策：连续失败按"轮"退避，60s → 120s → 240s …… 上限 10 分钟，且**不再被唤醒事件重置**；
 *   只有真正连上（bt_host_linked）才清零。这样放着不动时唤醒频率会迅速降到分钟级。
 */
/* 用户需求：断连后**只给 60 秒**回连窗口，超时立即放弃，
 * 之后只有【按键】能重新触发（不再自己醒过来反复试）。 */
/* ★★★ 11-17 第三版：**改用"总尝试次数"硬上限**，不再依赖时间窗口。
 * 前两版失败的原因：每次"建链失败→断开"都会触发一次 kick，而 kick 里会
 * 重置各种计数/时间戳；只要有一个路径漏掉，60 秒就永远走不完
 * （实测循环了 15 分钟、auto connect 从 #1 数到 #10 又回 #1）。
 * 次数上限是**单调递增、只有两种事件能清零**（真正连上 / 用户按键），
 * 不依赖任何可能被重置的时间戳，最坏情况也一定会停。
 * 20 次 × 3 秒 ≈ 60 秒，正好符合"60 秒连不上就休眠"。 */
#define CLS_CONN_MAX_TOTAL   20
static uint16_t  g_cls_attempts = 0;      /* 本次断电周期内累计尝试次数(只增) */
static uint8_t   g_cls_giveup = 0;        /* 1=已放弃, 只等按键 */
/* ★★★ 11-17 关键：**只有"真的连上过"之后的断开，才重新给 60 秒**。
 * 之前的 bug：每次 ACL 建链失败也会收到 `[APP] HFP disconnected`，
 * 那段代码无条件重置窗口 ⇒ 60 秒永远走不完，日志里 auto connect 从 #1
 * 循环了几十次、持续九百多秒，一直在唤醒主核。 */
static rt_tick_t g_cls_link_up_tick = 0;  /* ACL 建立时刻(用于判断是否真的连上过) */

#define CLS_CONN_TRIES_MAX   5
/* ★ 11-21: 3s → 8s。经典寻呼一次超时就是 5.12s，3s 的间隔必然让第二条请求
 * 落在第一条的窗口内 —— 实测崩溃日志里正是"auto connect #1 未结束就发 #2"，
 * 随后 ACL 建起来后协议栈在 L2CAP 通道建立阶段跑飞(hard fault)。
 * 8s > 5.12s，保证任一时刻最多一个连接请求在途。 */
#define CLS_CONN_RETRY_MS    8000

/* 该主动连谁：优先本次会话记下的经典对端地址，否则用当前槽位的已配对地址 */
static const uint8_t *cls_target_addr(void)
{
    static uint8_t s_slot_addr[6];
    const uint8_t *p = bt_cls_peer_addr();
    if (p) return p;
    if (bt_slot_get_addr(bt_multi_get_slot(), s_slot_addr)) return s_slot_addr;
    return RT_NULL;
}

static void cls_autoconn_schedule(uint32_t ms);
static void cls_autoconn_cb(void *param);
static uint8_t hfp_connect_latch_take(void);   /* 前向声明: 与 hfp_mgr 互斥的 HFP 连接闩锁 */
void bt_cls_autoconn_kick_user(uint32_t delay_ms);   /* 1.3.65: 用户意图入口(清 giveup) */
/* ★ 12-04 语音键按下时确保经典链路在：HFP 断了的话语音当然"没反应"。
 * 实测（用户）：长时间运行后按键只发出 HID 键盘报告，没有 VF active —— 
 * 因为经典链路早已断开，而原逻辑只在 BLE 连接时尝试回连。 */
static void hfp_retry_schedule_delayed(uint32_t ms);   /* 12-17: ensure_link 复用 */
static void acl_up_watchdog_stop(void);
/* v1.4.69: 经典回连协调 helper（定义在 page_scan 区域，事件线程/mgr 线程/定时器共用） */
static uint8_t  cls_incoming_pending_active(void);
static uint8_t  cls_host_grace_active(void);
static uint32_t cls_host_grace_remaining_ms(void);
static void     cls_cancel_host_grace(const char *why);
static void     cls_begin_host_grace(const char *why, uint32_t ms);
static void     cls_incoming_set(const uint8_t *peer, const char *why);
static void     cls_incoming_clear(const char *why);
static uint8_t  cls_outbound_blocked(const char *who);
static uint8_t  cls_reconnect_window_active(void);
static uint8_t  cls_fail_listen_active(void);
static uint32_t cls_retry_backoff_next_ms(void);
static void     cls_retry_backoff_reset(void);
static void     page_scan_window_start_ex(uint32_t ms, uint8_t level);
/* v1.4.82: boot-first 主动 page 用短超时，避免单次 page 长时间占住射频、接不到主机 page。 */
static void     cls_set_short_page_timeout(uint8_t on);

void bt_hfp_ensure_link(void)
{
    extern void bt_classic_hid_kick_connect(void);   /* 前向声明: 定义在本函数之后 */
    extern uint8_t g_hfp_connected;
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }
    if (g_hfp_connected) return;
    const uint8_t *a = bt_cls_peer_addr();
    if (!a) return;
    rt_kprintf("[HFP] 语音键按下但 HFP 未连 -> 重新发起经典连接\n");
    /* 12-17: 主机已把 ACL 建起来(只开了 HID、没建 HFP)时，bt_host_linked() 为真，
     * 下面的 cls_autoconn_kick 会直接 return，命令根本发不出去。此时不需要重新
     * page(也不能与已有 ACL 抢)，直接在现有 ACL 上发 HFP SLC 即可。 */
    if (g_phone_acl_up) {
        g_phone_acl_up = 0;
        g_phone_acl_up_tick = 0;
        acl_up_watchdog_stop();
        rt_kprintf("[HFP] ACL already up -> connect HFP over existing ACL\n");
        hfp_retry_schedule_delayed(50);
        return;
    }
    bt_classic_hid_kick_connect();
    /* ★ 1.3.65：这里原来用 cls_autoconn_schedule()，**绕过了"用户意图"** ——
     * 设备一旦进入 g_cls_giveup（20 次 page 全失败），回调第一句就 return，
     * 语音键再按也没用（实测：PC 关机→待机→PC 开机，按键完全不回连）。
     * 改用 kick_user：清 giveup + 次数归零 + 重新开窗。 */
    bt_cls_autoconn_kick_user(300);
}

void bt_classic_hid_kick_connect(void);   /* 定义在下方：排一次 HID 通道主动连接 */

static int cls_enabled(void);   /* 前向声明：判定定义在 cls_autoconn_cb 之前 */
static uint8_t vk_set_scan_mode(uint8_t inquiry, uint8_t page_scan);  /* 1.3.71 */
/* 供其它路径（HFP 握手等）判断"经典是否被配置关闭" */
int ble_app_classic_enabled(void) { return cls_enabled(); }

/* ★ 1.3.71 进深睡前把经典的 page/inquiry scan 全关（见 adv_grace_timeout_cb 注释）。
 * 只影响"能不能被寻呼/被发现"，不动已建立的链路；用户按键后
 * ble_app_wakeup_advertise() 会把扫描与广播一起恢复。 */
int ble_app_classic_scan_off(void)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return 0; }
    rt_kprintf("[CLS] scan off for deep sleep (not pageable until key)\n");
    return (int)vk_set_scan_mode(0, 0);
}

/* ★ 11-25 HFP 连接统一入口：经典被关闭时**不发请求**，直接返回 0。
 * 返回 0 的语义是"已提交"，调用方的重试/告警逻辑因此不会启动
 * （用负值会让它进 8×2s 重试循环，反而一直骚扰射频）。
 * 之所以做成函数而不是在每处加 if：`bt_err_t r = if(...)` 不是合法 C，
 * 逐个包裹容易改坏语法，替换函数名则处处安全。 */
/* ★ 11-25 page/inquiry scan 统一入口：经典被关闭时**强制全关**。
 * 之前逐处加判断总会漏 —— BLE 连上后 "boot-first, page scan wait 800ms" 这条路
 * 又把 page scan 打开了（日志 target_scan_mode:2），主机照样能寻呼到设备。
 * 收敛到这一层后，任何调用点都不可能违背"经典关闭"的意图。 */
static uint8_t vk_set_scan_mode(uint8_t inquiry, uint8_t page_scan)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return 0; }   /* v1.3.66: 蓝牙栈未启动，禁止碰 bt_interface_* */
    if (!cls_enabled()) { inquiry = 0; page_scan = 0; }
    return bt_interface_set_scan_mode(inquiry, page_scan);
}

static bt_err_t vk_hfp_connect_req(const uint8_t *addr)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return 0; }
    if (!cls_enabled()) return 0;
    /* ⚠️ SDK 的 bt_interface_hfp_hf_start_connecting() 对 MAC 合法就返回 BT_EOK，
     * 会吞掉内部 bt_hfp_hf_connect_request 的 BT_ERROR_STATE(0x10000005)。
     * 栈未就绪时在这里先挡掉，调用方（auto-connect/mgr）才能正确释放闩锁。 */
    if (!g_br_ready) return (bt_err_t)0x10000005;
    return bt_interface_hfp_hf_start_connecting((uint8_t *)addr);
}

static void cls_autoconn_schedule(uint32_t ms)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }
    if (!cls_enabled()) return;                               /* 经典已关闭，不排回连 */

    if (!g_cls_conn_timer) {
        g_cls_conn_timer = rt_timer_create("cls_conn", cls_autoconn_cb, RT_NULL,
            rt_tick_from_millisecond(ms),
            RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
        if (!g_cls_conn_timer) return;
    } else {
        rt_timer_control(g_cls_conn_timer, RT_TIMER_CTRL_SET_TIME,
                         &(rt_tick_t){rt_tick_from_millisecond(ms)});
    }
    rt_timer_start(g_cls_conn_timer);
}

/* 按键唤醒/断连时调用：只有"没连上任何宿主"才排一次主动回连。
 * 按键是明确的用户意图 ⇒ 重置重试计数，让"按一下就想连上"能真的重试。 */
void bt_cls_autoconn_kick(uint32_t delay_ms);

/* 用户按键 = 明确意图：清掉"已放弃"和累计次数，重新允许 20 次回连 */
void bt_cls_autoconn_user_intent(void)
{
    g_cls_giveup = 0;
    g_cls_attempts = 0;
    g_cls_conn_tries = 0;
}   /* 前向声明(下面按键入口要用) */

/* 按键专用：用户明确要用 ⇒ 清掉"已放弃"并重新开一个 60 秒窗口 */
void bt_cls_autoconn_kick_user(uint32_t delay_ms)
{
    g_cls_giveup = 0;
    g_cls_attempts = 0;      /* 按键 = 用户明确要用: 次数清零，重新给 20 次 */
    g_cls_conn_tries = 0;
    /* 按键是明确用户意图：清掉“等主机先 page”的宽限/主机掉线签名，立即按用户要求回连 */
    g_cls_host_loss_sig = 0;
    g_cls_host_loss_tick = 0;
    g_cls_host_grace = 0;
    g_cls_host_grace_until = 0;
    g_cls_fast_hfp_session = 0;
    g_cls_out_auth_fail_cnt = 0;   /* v1.4.87: 用户明确重连，给新的出向认证重试预算 */
    cls_set_short_page_timeout(0);
    cls_retry_backoff_reset();
    bt_cls_autoconn_kick(delay_ms);
}

void bt_cls_autoconn_kick(uint32_t delay_ms)
{
    /* ★ 11-06: 关机流程中绝不能再拉起蓝牙。
     * 实测日志: "shutdown: enter hibernate" 之后仍出现 `[CLS] auto connect #1 -> ...`
     * 并真的发起了 HFP/ACL 连接 —— 关机倒计时里把协议栈又激活了一次，
     * 直接妨碍 PMU 进关断。g_pm_shutting_down 由 power.c 的 pm_shutdown() 置位。 */
    extern volatile int g_pm_shutting_down;
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }   /* v1.3.66: USB 麦克风模式，禁止回连 */
    if (g_pm_shutting_down) return;
    if (g_slot_switching) return;      /* 运行中切槽: 旧槽断连不触发回连 */
    if (bt_host_linked()) { g_cls_conn_tries = 0; g_cls_giveup = 0; return; }

    /* 已放弃 ⇒ 任何事件都不再触发，只有按键能唤醒重连 */
    if (g_cls_giveup) return;

    /* 次数用完 ⇒ 放弃（不再依赖任何时间戳，绝对会停） */
    if (g_cls_attempts >= CLS_CONN_MAX_TOTAL) {
        g_cls_giveup = 1;
        g_cls_conn_tries = 0;
        rt_kprintf("[CLS] gave up after %d attempts, sleep until key\n", (int)g_cls_attempts);
        return;
    }

    g_cls_conn_tries = 0;
    cls_autoconn_schedule(delay_ms);
}

/* ★ 11-24 当前槽位是否允许经典蓝牙。关闭时所有"主动建链"路径都必须让路，
 * 否则设备自己 page 主机 → ACL 建起来 → HID 通道被踢开，"关闭"形同虚设。
 * （实测: 只跳过 classic_hid_open() 时，auto connect 仍把 PC 连上了。） */
static int cls_enabled(void)
{
    extern uint8_t key_config_bt_flags(void);
    return (key_config_bt_flags() & KEY_CONFIG_BT_CLASSIC_EN) != 0;
}

/* ★ 1.3.66 排查用：记录回调被哪个条件提前挡掉。
 * 背景：CLS_CONN_RETRY_MS=8000，实测两次 `auto connect` 间隔却是 **72.2 秒**
 * （4913527 → 4985732 → 5057924 → 5130136，三次差值 72205/72192/72212）。
 * 两种可能：①定时器被推迟（系统在 DEEP 里，tick 走不动）；②回调被提前 return，
 * 链条断掉后由别的路径重新触发。这里把"挡掉的原因 + 当时的 tick"打出来，
 * 配合 auto connect 行里的 `t=` 就能直接分辨（差值 8s ⇒ tick 正常、另有触发源；
 * 差值 72s ⇒ 就是 tick/定时器被 DEEP 拖延）。限速 3s 一条，不会刷屏。 */
static void cls_cb_skip(const char *why)
{
    static rt_tick_t last = 0;
    rt_tick_t now = rt_tick_get();
    if (last != 0 && (now - last) < rt_tick_from_millisecond(3000)) return;
    last = now;
    rt_kprintf("[CLS] cb skip(%s) t=%lu\n", why, (unsigned long)now);
}

/* ★★★ 1.3.68 清掉"卡住的连接状态"（实测 PC 关机场景的核心障碍）。
 * 现场（用户 1.3.67 日志，带 t= 埋点）：
 *     [CLS] auto connect #1 -> ... (16/20) t=2943549
 *     [26677558] BTS2MU_HF_CONN_CFM state 1 res:0     ← 第一次真的发了 page
 *     ...（之后每一次）
 *     [CLS] auto connect #2 -> ... (18/20) t=2951937
 *     [26753750] BTS2MU_HF_CONN_CFM state 1 res:13    ← 之后全是 res:13
 * `0x13` = `BTS2_IN_W4CONN_ST`（"已在等待连接状态"）⇒ 协议栈认为上一次 page 还挂着，
 * **根本没有再发到空口**。于是 20 次"尝试"全是空转：不算错、也没进展，
 * 主机这时开机也等不到我们真正去寻呼它。
 * ⇒ 对策：每次请求后 6 秒做一次体检——ACL 还没起来就主动断一次
 *   （`bt_interface_disconnect_req`，本文件已在"配对后修正 role"用过），
 *   把卡住的 W4CONN 清掉，让下一次尝试能真正发出去。
 * ⚠️ 只断"我们自己发起、且 6 秒内没建起来"的那次，已经连上的链路绝不碰。 */
#define CLS_ABORT_CHECK_MS   6000
static rt_timer_t g_cls_abort_timer = RT_NULL;
static rt_tick_t  g_cls_req_tick = 0;      /* 本次发起连接的时刻 */

static void cls_abort_cb(void *param)
{
    if (bt_host_linked()) return;                 /* 已经连上，别动 */
    if (g_cls_link_up_tick >= g_cls_req_tick && g_cls_link_up_tick != 0)
        return;                                   /* 本次请求后 ACL 起来过 */
    if (g_cls_giveup) return;                     /* 已放弃，别打扰射频 */
    /* v1.4.69: 入向 ACL 进行中/主机 page 宽限期绝不去 disconnect，避免干扰主机建链 */
    if (cls_incoming_pending_active() || cls_host_grace_active()) {
        cls_cb_skip("abort skip incoming/grace");
        return;
    }
    {
        const uint8_t *a = cls_target_addr();
        if (!a) return;
        /* 卡住的 W4CONN 只能由"断开"来清；没建链时这条请求本身无害 */
        bt_interface_disconnect_req((unsigned char *)a);
        rt_kprintf("[CLS] no ACL in %dms -> abort stuck W4CONN (res:13 的根因)\n",
                   CLS_ABORT_CHECK_MS);
    }
}

static void cls_abort_arm(void)
{
    g_cls_req_tick = rt_tick_get();
    if (!g_cls_abort_timer) {
        g_cls_abort_timer = rt_timer_create("cls_abrt", cls_abort_cb, RT_NULL,
            rt_tick_from_millisecond(CLS_ABORT_CHECK_MS),
            RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
        if (!g_cls_abort_timer) return;
    } else {
        rt_timer_control(g_cls_abort_timer, RT_TIMER_CTRL_SET_TIME,
                         &(rt_tick_t){rt_tick_from_millisecond(CLS_ABORT_CHECK_MS)});
    }
    rt_timer_start(g_cls_abort_timer);
}

static void cls_autoconn_cb(void *param)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) { cls_cb_skip("usbmic"); return; } }
    if (!cls_enabled()) { cls_cb_skip("bt off"); return; }     /* 经典已关闭 */
    if (g_slot_switching) { cls_cb_skip("slot switch"); return; }
    extern volatile int g_pm_shutting_down;

    if (g_pm_shutting_down) { cls_cb_skip("shutdown"); return; }  /* 关机中: 不许再拉蓝牙 */
    /* ★★★ 1.3.72 待机准备期不许烧重连次数。
     * 现场（用户日志）：`[POWER] stopping BT for sleep` 之后仍然打出
     *     [CLS] auto connect #2 -> ... (19/20)
     *     [CLS] auto connect #1 -> ... (20/20)
     * 而 BT 栈已经被 bt_close_bt_request 关掉 —— 这两次注定失败，却把预算用光，
     * 紧接着就是 `[CLS] gave up after 20 attempts, sleep until key`，
     * 用户按键前再也不回连。待机准备期（含 RTC 校准那 ~20 秒）一律不计次。
     * 恢复后由 power_resume_from_deep → ble_app_wakeup_advertise →
     * bt_cls_autoconn_kick() 重新起链，不需要这里续期。 */
    {
        extern int power_standby_busy(void);
        if (power_standby_busy()) { cls_cb_skip("standby"); return; }
    }
    if (bt_host_linked()) { cls_cb_skip("host linked"); g_cls_conn_tries = 0; g_cls_giveup = 0; return; }
    /* 经典栈未就绪时 HFP 请求必被拒（0x10000005）：先不计次、不占闩锁，短延时再来；
     * 正常 BT_STACK_READY 后 500ms 的 kick 也会重新排一次。 */
    if (!g_br_ready) { cls_cb_skip("stack not ready"); cls_autoconn_schedule(300); return; }
    /* v1.4.69: 主机蓝牙重启场景（BLE/经典同时掉线，BLE 还没回来）先不要抢发 page，
     * 否则设备旧 page 与主机刚恢复后的主动 page 撞车（日志 res=13/res=12）。等 BLE
     * 回连后由主机 page 宽限期接管；用户按键入口会清掉该标志立即回连。
     * 经典-only 手机没有 BLE 连接过程，不会命中这里，保持原 3s 回连逻辑。 */
    if (g_cls_host_loss_sig && !g_hid_env.is_connected) { cls_cb_skip("wait ble after host loss"); return; }
    if (cls_incoming_pending_active()) { cls_cb_skip("incoming acl"); cls_autoconn_schedule(CLS_CONN_RETRY_MS); return; }
    if (cls_host_grace_active()) {
        uint32_t rem = cls_host_grace_remaining_ms();
        if (rem < 100) rem = 100;
        cls_cb_skip("host grace");
        cls_autoconn_schedule(rem + 50);
        return;
    }
    if (cls_fail_listen_active()) {
        cls_cb_skip("post-fail listen");
        cls_autoconn_schedule(1000);
        return;
    }
    if (g_phone_acl_up) { cls_cb_skip("phone acl"); return; }     /* 手机正在来连，别抢 */
    if (g_stale_bond_cleared) { cls_cb_skip("stale bond"); return; } /* 等主机重新配对 */

    const uint8_t *a = cls_target_addr();
    if (!a) { cls_cb_skip("no addr"); return; }
    if (!bt_cm_get_bonded_dev_by_addr((uint8_t *)a)) {
        rt_kprintf("[CLS] auto connect skipped: no BR/EDR link key\n");
        return;                                               /* 没 key：连了也认证不过 */
    }
    if (g_cls_giveup) { cls_cb_skip("giveup"); return; }
    if (g_cls_attempts >= CLS_CONN_MAX_TOTAL) {
        g_cls_giveup = 1;
        g_cls_conn_tries = 0;
        rt_kprintf("[CLS] gave up after %d attempts, sleep until key\n", (int)g_cls_attempts);
        return;
    }

    /* ★ 12-31: 经典 auto-connect 也必须拿 hfp_mgr 同一把闩锁。
     * 现场日志：auto connect 已发起 HFP/page（2.63s，正在等 ACL）时 BLE 在 3.40s 先连上，
     * hfp_mgr 看到 hfp_connect_timer==0 又发一次 HFP 请求（3.66s），SDK 回
     * BTS2MU_HF_CONN_CFM state 1 res:13（W4CONN 已在途）；随后 ACL 建起/加密完成，
     * HFP SLC 却再没启动（无 get_new_dlc_id / state2），ACL 空等约 20.6s 被 res=8 超时拆链，
     * 重试才成功，BLE->HFP 被拖到 27.9s。拿闩锁后 mgr 的 `if (hfp_connect_timer) continue;`
     * 与 latch_take 都会让路；请求被拒（如栈未就绪 0x10000005）则立即释放闩锁。 */
    if (!hfp_connect_latch_take()) {
        cls_cb_skip("hfp in flight");
        cls_autoconn_schedule(CLS_CONN_RETRY_MS);
        return;
    }

    g_cls_conn_tries++;
    g_cls_attempts++;
    /* ★ 1.3.66 带上 tick：与下一次的差值就是"定时器实际等了多久（按 tick 计）"。
     * 若 t= 差值 ≈ 8000 而墙钟是 72s ⇒ tick 本身走慢了（DEEP 时间补偿不足）；
     * 若 t= 差值 ≈ 72000 ⇒ 8000ms 的定时器真的被推迟了。 */
    rt_kprintf("[CLS] auto connect #%d -> %02x:%02x:%02x:%02x:%02x:%02x (%d/%d) t=%lu\n",
               g_cls_conn_tries, a[5], a[4], a[3], a[2], a[1], a[0],
               (int)g_cls_attempts, CLS_CONN_MAX_TOTAL, (unsigned long)rt_tick_get());
    {
        bt_err_t r = vk_hfp_connect_req((uint8_t *)a);
        if (r != 0) {
            hfp_connect_timer = 0;   /* 请求被拒: 释放闩锁，避免挡住后续 auto/mgr 重试 */
            rt_kprintf("[CLS] auto connect #%d rejected (ret=0x%x), latch released\n",
                       g_cls_conn_tries, (unsigned)r);
        }
    }
    cls_abort_arm();   /* 1.3.68: 6s 后若 ACL 还没起来，清掉卡住的 W4CONN */
    /* 顺手把 HID 通道也排上：ACL 建起来之后（不管是 HFP 建的还是只建了 ACL）
     * 都能把 HID 控制/中断通道拉起来。即使对端不接受 HFP，键鼠还有机会工作。 */
    bt_classic_hid_kick_connect();

    cls_autoconn_schedule(CLS_CONN_RETRY_MS);   /* 排下一次重试；成功后会因 host_linked 提前收敛 */
}

/* ===== HFP 主动连管理线程 (08-07 定案: 事件线程绝不做长等待) =====
 * ⚠️ 教训: 上一版把"等 BR/EDR key 就绪"写成 BLE 连接事件(KE_EVT2 线程)里
 * mdelay 轮询 → 事件线程阻塞 → 整个蓝牙事件分发瘫痪(BLE 配对/MTU/服务发现
 * 全部卡死, 实测日志 15"连接卡住")。修复: 等待逻辑放【独立专用线程】——
 * 事件线程收到 BLE 连接事件只发信号量立即返回, 本线程被唤醒后做 key 轮询
 * 与主动连, 线程内 mdelay 不阻塞任何事件分发。
 * 与 pscan 窗口链兜底互斥: hfp_connect_timer 闩锁, 谁先发起谁赢。 */
static uint8_t hfp_connect_latch_take(void);   /* 前向声明: 连接闩锁原子获取(定义见下方) */

static void hfp_mgr_thread_entry(void *param)
{
    (void)param;
    while (1) {
        rt_sem_take(g_hfp_mgr_sem, RT_WAITING_FOREVER);
        /* 经典蓝牙关闭(slot 配置 bt_en_flags 无 CLASSIC 位): HFP 属于 BR/EDR，
         * 任何 mdelay/主动建链/等 key 都不能做，直接忽略唤醒。 */
        if (!cls_enabled()) continue;
        /* 被唤醒(BLE 连接事件): 条件不满足直接回等 */
        if (!g_hid_env.is_connected || g_hfp_connected) continue;
        if (g_hfp_failed_once || g_stale_bond_cleared) continue;
        if (hfp_connect_timer) continue;   /* pscan 链已发起: 交它 */
        if (g_phone_acl_up) continue;      /* 手机已来连(ACL 已建): 设备绝不主动连(双连接冲突) */
        /* v1.4.69: 入向 ACL 进行中或主机重启宽限期内，mgr 线程不抢发 */
        if (cls_outbound_blocked("mgr")) continue;
        /* 轮询等设备侧 BR/EDR link key 就绪(CTKD 派生写入): 正常重启 key 在
         * → 立即; 重新配对场景等新 key(~20s) → 用新 key 连(认证必过)。
         * 期间手机来连(Incoming:1)则 g_hfp_connected=1 跳出。 */
        uint32_t waited = 0;
        while (waited < 40000) {
            if (!g_hid_env.is_connected || g_hfp_connected) break;
            if (cls_outbound_blocked("mgr wait")) break;
            if (hfp_bt_key_valid()) break;
            rt_thread_mdelay(2000);
            waited += 2000;
        }
        if (!g_hid_env.is_connected || g_hfp_connected || hfp_connect_timer)
            continue;
        if (cls_outbound_blocked("mgr after key")) continue;
        if (!hfp_bt_key_valid())
            continue;   /* key 始终未就绪(手机重配中): 交 pscan 链等手机 */
        /* ⚠️ 经典协议栈/HFP profile 就绪前禁止发 HFP 连接请求：
         * BLE 往往在开机 20s 左右先连上，而 BT_STACK_READY/HF enabled 要到 26s+；
         * 旧逻辑在 HFP 未初始化时调用 bt_hfp_hf_connect_request() 返回 0x10000005
         * (BT_ERROR_STATE)，再靠 2s 轮询/pscan 退避重试，经典蓝牙首次有效 page 被拖到
         * 30s 之后。Windows 笔记本在设备重启后只回连 BLE、不主动 page 经典侧，
         * 表现为“重启后经典蓝牙连不上”。这里等 g_br_ready 后再发起。 */
        {
            uint32_t br_wait = 0;
            while (br_wait < 30000) {
                if (!g_hid_env.is_connected || g_hfp_connected) break;
                if (cls_outbound_blocked("mgr br wait")) break;
                if (g_br_ready) break;
                /* 12-31: 轮询粒度 200ms→20ms：启动加速后 BLE 约 1.8s 连上，
                 * 栈就绪/参数更新落在两次 200ms 睡眠之间会白等最多 0.2s。 */
                rt_thread_mdelay(20);
                br_wait += 20;
            }
        }
        if (!g_hid_env.is_connected || g_hfp_connected || hfp_connect_timer)
            continue;
        if (cls_outbound_blocked("mgr br ready")) continue;
        if (!g_br_ready) continue;   /* 栈仍未就绪：交给 BT_STACK_READY / pscan 后续兜底 */
        /* ⚠️ 双模主机兼容: 发起 HFP 前先等 BLE 稳定 —— conn 参数协商完成
         * (g_ble_param_updated, 手机场景一般 <2s)或最长 HFP_BLE_STABLE_MS。
         * 立即(8ms)page 双模主机(Windows)会干扰其 BLE 服务发现/加密,
         * 导致二次加密后断连(reason 19); 等 BLE 稳定后再 page 则无扰。
         * 期间主机若主动来连 BR/EDR 则 g_hfp_connected=1 提前退出。 */
        {
            uint32_t b_wait = 0;
            while (b_wait < HFP_BLE_STABLE_MS) {
                if (!g_hid_env.is_connected || g_hfp_connected) break;
                if (cls_outbound_blocked("mgr ble wait")) break;
                if (g_ble_param_updated) break;
                /* 12-31: 20ms 粒度；2.0.3 实测参数更新 2.272s→HFP 请求 2.449s，
                 * 其中约 0.18s 是 200ms 轮询睡眠的量化误差，改小后直接省掉。 */
                rt_thread_mdelay(20);
                b_wait += 20;
            }
        }
        if (!g_hid_env.is_connected || g_hfp_connected || hfp_connect_timer)
            continue;
        if (cls_outbound_blocked("mgr final")) continue;
        /* ⚠️ 抢发策略(08-22 整改): 设备永远先发、抢在手机前面把 HFP 建好。
         * 已配对回连时 BR/EDR key 在 BLE 连上时即就绪 → 立即发一次主动连,
         * 把"BLE 连上→HFP 连上"压到 ~1-2s; 手机随后 BR/EDR 请求发现链路已
         * 存在即无害重复。手机若抢先建 ACL(dir=1, g_phone_acl_up=1)则
         * hfp_connect_latch_take 返回 0, 设备不插手——双连接冲突由此杜绝。
         * 旧版 8s 等待已删除: BLE 连上即代表手机 BLE 已稳定, 无需再等。 */
        if (g_hid_env.is_connected && !g_hfp_connected && hfp_bt_key_valid()) {
            /* 原子获取闩锁(同时校验 g_phone_acl_up): 杜绝 mgr 线程与定时器回调
             * 并发各发一次连接 → 双连接认证混乱(日志 17)。 */
            if (hfp_connect_latch_take()) {
                g_hfp_connect_dir = 0;   /* 设备抢发 */
                rt_tick_t now = rt_tick_get();
                rt_kprintf("[HID] direct active HFP connect (bt key ready, mgr), BLE->HFP %lums\n",
                           (unsigned long)((now - g_ble_conn_tick) * 1000UL / RT_TICK_PER_SECOND));
                bt_err_t r = vk_hfp_connect_req(g_hid_env.peer_addr);
                if (r != 0) {
                    /* ⚠️ BLE 回连可能早于 BR/EDR 栈就绪(HFP 未使能): 首次请求返回
                     * BT_ERROR_STATE(0x10000005)被拒。若直接放弃, 依赖 pscan 链兜底
                     * 大概率也错过窗口 → HFP 永不连(实测"切蓝牙2 HFP 不主动连")。
                     * 延迟重试等栈就绪: 每 2s 一次, 最多 8 次(覆盖栈初始化 ~6s),
                     * 期间 pscan 链/手机来连成功则 g_hfp_connected=1 提前退出。 */
                    hfp_connect_timer = 0;   /* 释放闩锁, 允许重试 */
                    for (int i = 0; i < 8; i++) {
                        rt_thread_mdelay(2000);
                        if (!g_hid_env.is_connected || g_hfp_connected) break;
                        if (cls_outbound_blocked("mgr retry")) break;
                        if (!hfp_connect_latch_take()) break;   /* 已被 pscan 链抢发 */
                        r = vk_hfp_connect_req(g_hid_env.peer_addr);
                        if (r == 0) {
                            rt_kprintf("[HID] HFP connect retry %d OK (BR/EDR ready)\n", i + 1);
                            break;
                        }
                        hfp_connect_timer = 0;   /* 又被拒: 继续等 */
                    }
                }
            }
        }
    }
}

/* ===== 配对/回连期 page scan 高活动度 (08-07 定案: "经典蓝牙很难连上"根因) =====
 * SDK 默认 page scan interval=0x800(1280ms)/window=0x12(11.25ms) → 监听窗口仅占
 * 周期 0.9% → 手机寻呼(page 超时通常 5~10s)大概率撞不上监听窗口 → 首次配对/
 * 重连 HFP 极难连上。等手机来连的窗口期切高活动度(interval 320ms/window 50ms,
 * 窗口占比 ~15.6%, 命中率提升 ~17x), 连接成功/窗口关闭后恢复默认低活动度省电。
 * hcia_wr_pagescan_activity 走 HCI 写命令(pmsg=NULL 即发送), 线程上下文安全。 */
#define PAGE_SCAN_DF_INTVL   0x800   /* 1280ms  SDK 默认 */
#define PAGE_SCAN_DF_WINDOW  0x12    /* 11.25ms */
#define PAGE_SCAN_HI_INTVL   0x200   /* 320ms  配对/回连窗口 */
#define PAGE_SCAN_HI_WINDOW  0x50    /* 50ms   (window 必须 <= interval) */
/* v1.4.69: 主机蓝牙重启后的“等主机 page”宽限期用更高占空比(50%)，
 * 让 Windows 恢复后主动 page 的命中率更高、不用等满一整轮寻呼超时。 */
#define PAGE_SCAN_GR_INTVL   0x100   /* 160ms */
#define PAGE_SCAN_GR_WINDOW  0x80    /* 80ms */
static void set_page_scan_activity(uint8_t level)   /* 0=默认 1=高 2=主机重连宽限(50%+交织) */
{
    /* ⚠️ 去重：HCI 命令为同步等待(发到 LCPU 等处理)。timeout_cb 在软定时器线程
     * 反复调 window_start → 每次 set_page_scan_activity 都发 HCI → LCPU 忙(BLE
     * 配对/ACL 断链清理)时同步阻塞 timer 线程 → 所有软定时器延迟 50s+(08-07
     * 实测"首次配对偶尔很久"：断开后重连 attempt 间隔本应 2s 实际 51s)。
     * 状态未变直接跳过，只在首次设置时发一次 HCI。 */
    static uint8_t last = 0xFF;
    if (level == last) return;
    last = level;
    if (level == 2) {
        /* v1.4.72: 主机蓝牙重启等主机 page 时启用交织扫描(Interlaced Scan)。
 * 蓝牙 Core GAP / TI 实测结论：交织扫描可把被寻呼的连接命中时间约减半；
 * 50% 占空比(80/160ms)下只用一小段罕见事件的功耗换更快接住主机 page。 */
        hcia_wr_page_scan_type(1, NULL);
        hcia_wr_pagescan_activity(PAGE_SCAN_GR_INTVL, PAGE_SCAN_GR_WINDOW, NULL);
    } else if (level == 1) {
        hcia_wr_page_scan_type(0, NULL);   /* 离开宽限窗口恢复标准扫描 */
        hcia_wr_pagescan_activity(PAGE_SCAN_HI_INTVL, PAGE_SCAN_HI_WINDOW, NULL);
    } else {
        hcia_wr_page_scan_type(0, NULL);
        hcia_wr_pagescan_activity(PAGE_SCAN_DF_INTVL, PAGE_SCAN_DF_WINDOW, NULL);
    }
}

/* v1.4.73: 设备重启后的 boot-first 回连里，设备不知道电脑蓝牙是否刚开关过，
 * 容易按手机兜底逻辑立刻主动 page；实测 v1.4.72 第 3 段日志：设备 0.8s 就发
 * page，被占住 5.7s 后以 res=13 失败，主机主动 page 0.68s 后才进来。
 * v1.4.73 曾尝试用 2.56s 短 page timeout 快速失败，但实测 v1.4.73 日志里
 * Windows 当时还没准备好监听，3.4s 就 pagetimeout(res=4)，随后只能走
 * 失败重试，反而更慢且主动 ACL 被远端 0x13 断开。所以 v1.4.74 撤销短超时，
 * 改为按对端 COD 判定是电脑时，boot-first 也使用 25s 主机监听窗口。 */
/* v1.4.82: v1.4.81 日志显示单次主动 page 会占住射频 ~10.6s(收尾 res=8)，
 * 设备一处于 page 就收不到主机 page；page 超时切监听 0.73s 后 Windows 的
 * 入向 ACL 就到了。现在已有 v1.4.77 的失败监听窗口兜底，安全地恢复
 * boot-first 短 page timeout(2.56s)：失败后进 2.5s 监听→快速重试一次→
 * 8s 监听，让 5~13s 内多次给 Windows 主机 page 留出监听窗口，不再被
 * 一次 10.6s page 堵死；ACL 建起/会话结束立即恢复默认 5.12s。 */
#define CLS_BOOT_FAST_PAGE_TO_MS   2560
#define CLS_DEFAULT_PAGE_TO_MS     5120
#define CLS_PAGE_TO_SLOTS(ms)      ((uint16_t)((ms) * 1000 / 625))
static uint8_t g_cls_short_page_to = 0;
static void cls_set_short_page_timeout(uint8_t on)
{
    on = on ? 1 : 0;
    if (g_cls_short_page_to == on) return;
    g_cls_short_page_to = on;
    uint32_t ms = on ? CLS_BOOT_FAST_PAGE_TO_MS : CLS_DEFAULT_PAGE_TO_MS;
    hcia_wr_page_to(CLS_PAGE_TO_SLOTS(ms), NULL);
    rt_kprintf("[CLS] page timeout -> %ums (%s)\n",
               (unsigned)ms, on ? "boot-first fast fail" : "default");
}

/* page scan 等待窗口：BLE 连上后开 page scan 等手机主动来连（首次配对场景）。
 * 超时仍未连上 HFP → 已配对设备由设备主动发起 HFP 作为兜底。
 * ⚠️ 08-07 三次实测定案：首次配对/重新配对时手机 CTKD 派生密钥后会自动来连
 * 经典蓝牙(Incoming:1 全成功, 用已有 key 直接加密, 无认证/配对环节), 此时
 * 设备抢连会与手机冲突(0x0D/0x0C/双 ACL/Numeric 卡死) → 未配对只等手机。
 * 但【设备重启】场景手机不一定自动重连 BR/EDR(安卓重启后只静默回连 BLE,
 * HFP 常驻不恢复) → 已配对且等手机超时后设备主动连兜底(有 key 直连, 二次
 * 日志 attempt1→state3 成功实证; 失败由 RETRY_MAX/认证失败清 bond 收敛)。 */
static rt_timer_t g_page_scan_timer = RT_NULL;
static void hfp_connect_timer_cb(void *parameter);  /* 前向声明 */
static uint8_t     cls_fail_listen_active(void);
static void        cls_fail_listen_start(uint8_t res);
static void page_scan_window_start(uint32_t ms);    /* 前向声明(timeout_cb 内重开窗口) */
static void hfp_retry_schedule(void);               /* 前向声明(已配对兜底主动连) */

/* ===== v1.4.69 经典回连协调 helper ===== */
static uint32_t cls_host_grace_remaining_ms(void)
{
    if (!g_cls_host_grace) return 0;
    rt_tick_t now = rt_tick_get();
    if ((int32_t)(now - g_cls_host_grace_until) >= 0) return 0;
    return (uint32_t)((g_cls_host_grace_until - now) * 1000UL / RT_TICK_PER_SECOND);
}

static uint8_t cls_host_grace_active(void)
{
    if (!g_cls_host_grace) return 0;
    if ((int32_t)(rt_tick_get() - g_cls_host_grace_until) >= 0) {
        uint32_t ms = g_cls_host_grace_ms ? g_cls_host_grace_ms : CLS_HOST_GRACE_MS;
        g_cls_host_grace = 0;
        g_cls_host_grace_until = 0;
        g_cls_host_grace_ms = 0;
        rt_kprintf("[CLS] host-page grace expired (%ums)\n", ms);
        return 0;
    }
    return 1;
}

static void cls_begin_host_grace(const char *why, uint32_t ms)
{
    g_cls_host_grace = 1;
    g_cls_host_grace_ms = ms;
    g_cls_host_grace_until = rt_tick_get() + rt_tick_from_millisecond(ms);
    g_cls_fast_hfp_session = 1;
    rt_kprintf("[CLS] host-restart grace (%s): listen host page %ums before outbound\n",
               why ? why : "?", ms);
}

/* v1.4.88: 新配对宽限。复用“先监听、不主动 page”的 host grace 状态，但【不置】
 * g_cls_fast_hfp_session —— 新配对由主机主导，若置 fast 会把 ACL up 看门狗缩到
 * 200ms，主机还没来得及发 HF_CONN_IND 就被我们抢发，重新制造并发冲突。 */
static void cls_begin_pair_grace(const char *why, uint32_t ms)
{
    hfp_connect_timer = 0;
    g_hfp_conn_phase = 0;
    if (g_hid_env.hfp_timer) rt_timer_stop(g_hid_env.hfp_timer);
    g_cls_fast_hfp_session = 0;
    g_cls_host_grace = 1;
    g_cls_host_grace_ms = ms;
    g_cls_host_grace_until = rt_tick_get() + rt_tick_from_millisecond(ms);
    rt_kprintf("[CLS] fresh-pair grace (%s): listen host page %ums before outbound\n",
               why ? why : "?", ms);
}

static void cls_cancel_host_grace(const char *why)
{
    if (!g_cls_host_grace) return;
    g_cls_host_grace = 0;
    g_cls_host_grace_until = 0;
    g_cls_host_grace_ms = 0;
    rt_kprintf("[CLS] host grace cancelled (%s)\n", why ? why : "?");
}

static uint8_t cls_incoming_pending_active(void)
{
    if (!g_cls_incoming_pending) return 0;
    if (g_cls_incoming_tick &&
        (rt_tick_get() - g_cls_incoming_tick) >= rt_tick_from_millisecond(CLS_INCOMING_GUARD_MS)) {
        g_cls_incoming_pending = 0;
        g_cls_incoming_tick = 0;
        rt_kprintf("[CLS] incoming ACL pending guard expired (%ums)\n", CLS_INCOMING_GUARD_MS);
        return 0;
    }
    return 1;
}

static void cls_incoming_set(const uint8_t *peer, const char *why)
{
    if (!cls_enabled()) return;
    if (peer) memcpy(g_cls_incoming_peer, peer, 6);
    g_cls_incoming_pending = 1;
    g_cls_incoming_tick = rt_tick_get();
    /* 主机已主动来 page：结束宽限等待，释放可能占着的主动闩锁、停未触发的重试。
     * 注意：已经发到协议栈的请求不做 disconnect（避免干扰主机建链），交给
     * ACL_CONNECTED 的结果事件收尾。 */
    g_cls_host_grace = 0;
    g_cls_host_grace_until = 0;
    g_cls_host_grace_ms = 0;
    hfp_connect_timer = 0;
    g_hfp_conn_phase = 0;
    if (g_hid_env.hfp_timer) rt_timer_stop(g_hid_env.hfp_timer);
    /* 保持 page scan 高活动度并挂一个守卫超时定时器：万一入向连接没有结果事件，
     * 超时后由 page_scan_timeout_cb 解除守卫、恢复主动兜底。 */
    page_scan_window_start_ex(CLS_INCOMING_GUARD_MS, 1);
    rt_kprintf("[CLS] incoming ACL pending (%s) peer=%02x:%02x:%02x:%02x:%02x:%02x -> suppress outbound HFP/page\n",
               why ? why : "?", peer ? peer[5] : 0, peer ? peer[4] : 0, peer ? peer[3] : 0,
               peer ? peer[2] : 0, peer ? peer[1] : 0, peer ? peer[0] : 0);
}

static void cls_incoming_clear(const char *why)
{
    if (!g_cls_incoming_pending) return;
    g_cls_incoming_pending = 0;
    g_cls_incoming_tick = 0;
    rt_kprintf("[CLS] incoming ACL pending cleared (%s)\n", why ? why : "?");
}

static uint8_t hfp_incoming_pending_active(void)
{
    if (!g_hfp_incoming_pending) return 0;
    if (g_hfp_incoming_tick &&
        (rt_tick_get() - g_hfp_incoming_tick) >= rt_tick_from_millisecond(HFP_INCOMING_GUARD_MS)) {
        g_hfp_incoming_pending = 0;
        g_hfp_incoming_tick = 0;
        rt_kprintf("[HFP] incoming SLC guard expired (%ums)\n", HFP_INCOMING_GUARD_MS);
        return 0;
    }
    return 1;
}

static void hfp_incoming_clear(const char *why)
{
    if (!g_hfp_incoming_pending) return;
    g_hfp_incoming_pending = 0;
    g_hfp_incoming_tick = 0;
    rt_kprintf("[HFP] incoming SLC guard cleared (%s)\n", why ? why : "?");
}

static uint8_t cls_outbound_blocked(const char *who)
{
    if (hfp_incoming_pending_active()) {
        cls_cb_skip(who ? who : "incoming hfp");
        return 1;
    }
    if (cls_incoming_pending_active()) {
        cls_cb_skip(who ? who : "incoming acl");
        return 1;
    }
    if (cls_fail_listen_active()) {
        cls_cb_skip(who ? who : "post-fail listen");
        return 1;
    }
    if (cls_host_grace_active()) {
        cls_cb_skip(who ? who : "host grace");
        return 1;
    }
    return 0;
}

/* 当前是否处于“BLE 已连但经典/HFP 还没恢复”的重连窗口：
 * 用于临时抬高 BLE supervision timeout，防止主机蓝牙栈忙经典建链时 BLE 先超时掉线。 */
static uint8_t cls_reconnect_window_active(void)
{
    if (!cls_enabled()) return 0;
    if (!g_hid_env.is_connected) return 0;
    if (g_hfp_connected) return 0;
    if (g_stale_bond_cleared || g_cls_giveup) return 0;
    return 1;
}

static uint32_t cls_retry_backoff_next_ms(void)
{
    uint32_t ms = (g_cls_backoff_idx == 0) ? 1500 :
                  (g_cls_backoff_idx == 1) ? 3000 : 5000;
    if (g_cls_backoff_idx < 2) g_cls_backoff_idx++;
    return ms;
}

static void cls_retry_backoff_reset(void)
{
    g_cls_backoff_idx = 0;
}

/* ===== 连接闩锁原子获取 + ACL up 看门狗 (修复双连接竞态 / acl_up 卡死) =====
 * 三个上下文(mgr 线程 / 软定时器线程 / bt 事件线程)都会读改写 hfp_connect_timer
 * 与 g_phone_acl_up。原代码"检查-置位"非原子 → mgr 线程 8s 等待期间定时器回调
 * 也可能置位并各发起一次连接 → 双连接并发认证混乱(granted 0 → 182s 断开, 日志 17)。
 * 统一用关调度临界区做"读-判-置"原子操作, 保证同一时刻只有一个连接在途。 */
static uint8_t hfp_connect_latch_take(void)
{
    uint8_t got = 0;
    uint8_t inc = hfp_incoming_pending_active();
    rt_enter_critical();
    if (!hfp_connect_timer && !g_phone_acl_up &&
        !g_cls_incoming_pending && !g_cls_host_grace &&
        !g_hfp_incoming_pending && !inc) {
        hfp_connect_timer = 1;
        got = 1;
    }
    rt_exit_critical();
    return got;
}

/* ACL up 看门狗: 主机建 BR/EDR ACL(dir=1)却迟迟不建 HFP 时, 超时清零
 * g_phone_acl_up → 允许设备在已有 ACL 上补连 HFP, 避免主动路径被永久短路(缺陷5)。
 * v1.4.72: 区分两种场景：
 *  - 普通手机入向 ACL：保留 20s，避免手机还在建 HFP 时设备抢发撞车；
 *  - 主机蓝牙重启会话(host-restart signature)：Windows 建了 ACL 后可能 20s+
 *    都不发 HFP(实测 v1.4.71 长关日志)，缩短到 2s 立即补连，省 ~18s。 */
#define ACL_UP_WATCHDOG_MS                 20000
/* v1.4.79: 2s→500ms。v1.4.78 日志：主机(Windows)主动来 ACL 后自己不发 HFP，
 * 2s 看门狗才补连；HFP 请求发出到连上只要 ~0.6s。主机重启/设备重启会话里
 * ACL 起来 500ms 还没见 HFP 就直接在已有 ACL 上补连，再省 ~1.5s；若主机/
 * 手机自己 0.5s 内已开始建 HFP，hfp_connect_timer 闩锁会挡住重复请求。 */
/* v1.4.86: v1.4.85 日志(3.94s / 4.50s) 的 0x0D->入向 ACL 场景里，主机 HID 通道
 * 要等 HFP 连上后才打开，ACL up 后没人提前触发 HFP，只剩看门狗：500ms +
 * 200ms 补连 = ACL→HFP 请求 ~0.78s。v1.4.84 的 200ms 实验失败是 0x0D 时
 * disconnect_req 打坏半开 ACL 导致的(已在 v1.4.85 修复)，所以这里重新把
 * 快速会话看门狗缩回 200ms：HFP 请求 ACL+~0.48s 发出，可再省 ~0.3s；
 * 正常 ACL(主机 HID ~0.3s 打开)仍由 HID link-up 路径先触发，不受影响。 */
#define ACL_UP_WATCHDOG_HOST_RESTART_MS     200
static uint32_t g_acl_up_watchdog_ms = ACL_UP_WATCHDOG_MS;
static rt_timer_t g_acl_up_timer = RT_NULL;
static void acl_up_watchdog_cb(void *param)
{
    (void)param;
    if (g_hfp_connected || !g_phone_acl_up) return;   /* 已连HFP或ACL已断: 无需动作 */
    if (hfp_incoming_pending_active()) {
        rt_kprintf("[HID] ACL up watchdog: host HFP incoming SLC in progress, defer\n");
        return;
    }
    g_phone_acl_up = 0;   /* 主机只建 ACL 不建 HFP: 释放保护, 在已有 ACL 上补连 HFP */
    g_phone_acl_up_tick = 0;
    rt_kprintf("[HID] ACL up but no HFP in %ums, release acl_up guard, connect HFP over existing ACL\n",
               (unsigned)g_acl_up_watchdog_ms);
    if (g_hid_env.is_connected && !g_hfp_connected && !g_stale_bond_cleared)
        hfp_retry_schedule_delayed(200);   /* 已有 ACL, 无需 page; 200ms 后直接发 HFP 请求 */
}
static void acl_up_watchdog_start(void)
{
    uint32_t ms = g_cls_fast_hfp_session ? ACL_UP_WATCHDOG_HOST_RESTART_MS
                                             : ACL_UP_WATCHDOG_MS;
    g_acl_up_watchdog_ms = ms;
    if (g_acl_up_timer) { rt_timer_stop(g_acl_up_timer); rt_timer_delete(g_acl_up_timer); }
    g_acl_up_timer = rt_timer_create("acl_wd", acl_up_watchdog_cb, RT_NULL,
        rt_tick_from_millisecond(ms),
        RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    if (g_acl_up_timer) rt_timer_start(g_acl_up_timer);
    else rt_kprintf("[HID] WARN: acl_wd timer create failed\n");
    rt_kprintf("[CLS] acl_up watchdog armed %ums (%s)\n", (unsigned)ms,
               g_cls_fast_hfp_session ? "fast-hfp short" : "normal");
}
static void acl_up_watchdog_stop(void)
{
    if (g_acl_up_timer) { rt_timer_stop(g_acl_up_timer); rt_timer_delete(g_acl_up_timer); g_acl_up_timer = RT_NULL; }
}

/* 12-17: 按 tick 判定"ACL 已 up 但主机迟迟没建 HFP"。返回 1 = 应释放 g_phone_acl_up。 */
static uint8_t phone_acl_guard_expired(void)
{
    if (!g_phone_acl_up) return 0;
    if (!g_phone_acl_up_tick) return 1;
    uint32_t ms = g_acl_up_watchdog_ms ? g_acl_up_watchdog_ms : ACL_UP_WATCHDOG_MS;
    return (rt_tick_get() - g_phone_acl_up_tick) >= rt_tick_from_millisecond(ms);
}
static void page_scan_timeout_cb(void *param)
{
    if (!cls_enabled()) {                /* 经典关闭: 不维护 page scan、不兜底 HFP */
        set_page_scan_activity(0);
        return;
    }
    if (g_hfp_connected) return;   /* HFP 已连上，无需再等 */
    if (!g_hid_env.is_connected) return;  /* BLE 已断连，等 BLE 重连后再开窗口 */
    if (g_phone_acl_up) return;    /* 主机/手机入向 ACL 已建立，等它继续建 HFP，不再主动 page */
    /* v1.4.77: 主动 page 失败后的只监听窗口：保持 50%+交织扫描接主机 page，
     * 窗口结束(仍没来 page)才恢复主动重试。 */
    if (g_cls_fail_listen_until) {
        if (cls_fail_listen_active()) {
            int32_t rem = g_cls_fail_listen_until - rt_tick_get();
            if (rem < 100) rem = 100;
            page_scan_window_start_ex((uint32_t)rem, 2);
            return;
        }
        if (g_cls_fail_listen_cnt == 1 || g_cls_last_fail_res == 0x04) {
            /* v1.4.80: 第一次失败只监听 2.5s 就快速主动重试一次，抢在 Windows
             * 自己 ~11s 后的 page 之前；同时给 v1.4.78 的显式认证一次机会。
             * 12-31: 0x04(对端未监听) 每次失败都用短监听 + 800ms 快重试，
             * 不再叠加 3s/5s 退避（长冷却只会错过主机 page scan 恢复的时刻）。 */
            rt_kprintf("[CLS] post-fail listen ended -> quick active retry\n");
            hfp_retry_schedule_delayed(800);
        } else {
            rt_kprintf("[CLS] post-fail listen ended -> retry active HFP\n");
            hfp_retry_schedule();
        }
        return;
    }
    /* v1.4.69: 入向 ACL 进行中 → 只保持高活动度 page scan 等结果，绝不发主动 HFP/page。
     * 守卫超时(极端情况没有 ACL_CONNECTED 结果事件)后自动解除并恢复兜底主动连。 */
    {
        uint8_t was_incoming = g_cls_incoming_pending;
        if (cls_incoming_pending_active()) {
            page_scan_window_start_ex(CLS_INCOMING_GUARD_MS, 1);
            return;
        }
        if (was_incoming) {
            if (!bt_multi_is_pairing_window() && hfp_peer_is_bonded(g_hid_env.peer_addr) &&
                !g_stale_bond_cleared && !g_cls_giveup) {
                rt_kprintf("[CLS] incoming ACL pending timeout -> fallback outbound HFP\n");
                hfp_retry_schedule();
            } else {
                /* 配对窗口/未配对/stale bond: 仍只保持 page scan 等主机，绝不主动连 */
                page_scan_window_start(6000);
            }
            return;
        }
    }
    /* v1.4.69: 主机蓝牙重启宽限期内先等主机来 page（page scan 50% 占空比），
     * 宽限期满还没人连才由设备主动兜底。 */
    {
        uint8_t was_grace = g_cls_host_grace;
        if (cls_host_grace_active()) {
            uint32_t rem = cls_host_grace_remaining_ms();
            if (rem < 100) rem = 100;
            page_scan_window_start_ex(rem, 2);
            return;
        }
        if (was_grace) {
            rt_kprintf("[HID] host-page grace ended -> fallback active HFP connect\n");
            hfp_retry_schedule();
            return;
        }
    }
    /* 未配对设备(首次配对/已清 stale bond)：经典蓝牙连接须由手机主动发起——
     * 设备无链路密钥, 主动连会强制重新配对 → 手机端弹 Numeric 确认无人点 →
     * 卡 270s pair fail(08-07 三次日志实证)。仅保持 page scan 听候手机来连。
     * ⚠️ g_stale_bond_cleared: 清 bond 只删经典蓝牙 link key, BLE LTK 还在
     * → hfp_peer_is_bonded 仍返回 1 → 必须用此标志强制未配对路径, 否则
     * 无 key 主动连 → Numeric 卡死(实测日志 11 回归)。 */
    /* ★★ 11-26 配对模式：**只等对端主动连**，设备绝不主动发起。
     * 为什么单列一条：配对模式下 bond 可能只清了经典侧（跨槽保护会跳过删除），
     * hfp_peer_is_bonded() 仍返回 1 ⇒ 躲过下面的"未配对"判据 ⇒ 设备带着
     * 半残 bond 主动连 → 对端不接受 → 弹 Numeric 确认 → 无人点 → 卡 270s。
     * 实测就是"每次重连都要配对、手机 3 分钟后断开"的循环。 */
    if (bt_multi_is_pairing_window()) {
        page_scan_window_start(10000);  /* 只开监听窗口, 等电脑主动 page 我们 */
        return;
    }
    if (!hfp_peer_is_bonded(g_hid_env.peer_addr)) {
        page_scan_window_start(5000);   /* 未配对: 等手机来连 */
        return;
    }
    /* ⚠️ 认证类失败后(g_stale_bond_cleared): 本 BLE 会话内【只保持 page scan 等主机】。
     *
     * 09-16 修正(用户实测): 原实现"只要 hfp_bt_key_valid() 为真就恢复主动连"是错的 ——
     * 该函数只判断"设备侧 bond 表里有这个 peer"(bond 一直在, 恒为真), **不代表对端接受这个
     * key**。于是上面刚判定的"keep bond, wait host"被本回调立刻推翻: 设备自己从 BLE LTK
     * 重派生写回的 key 对端不认 → ACL 建起即被拆 → 每 ~31s 一轮
     * (1/3)(2/3)(3/3) → keep bond → pscan(bt key renewed) → 再主动连 …… **永远连不上、
     * 白耗电还骚扰主机**(日志实测)。
     * 现策略: 判定"认证类失败/等主机"后, 本会话不再自动主动连, 只开 page scan 听候主机。
     * 恢复时机: ①主机重新配对(经典链路由主机发起, 会经 ACL up 路径重建 HFP);
     *           ②BLE 重连 —— 新 BLE 会话在 CONNECTED 处理里会清 g_stale_bond_cleared。*/
    if (g_stale_bond_cleared) {
        /* v1.4.87: 等主机 page 时用 50%+交织扫描。原来 level 1(320/50ms≈15.6%
         * 占空比) 会漏掉 Windows 仅有的几次 page，漏掉后双方都不再主动 →
         * "只重启设备偶尔经典蓝牙一直连不上"。 */
        page_scan_window_start_ex(10000, 2);
        return;
    }
    /* 已配对设备：先给手机 ~6s 主动来连机会(手机 BLE 回连后可能顺带重连
     * BR/EDR, 高活动度窗口提高寻呼命中率), 超时设备主动连兜底——设备重启
     * 场景安卓只回连 BLE、HFP 不自动恢复, 必须设备主动发起; 等久了手机也
     * 不会来(安卓对 HID 设备 BR/EDR 消极, 08-07 多次实测全程无 Incoming:1)。 */
    if (g_ble_param_updated) {
        g_wait_phone_ms = 0;
        rt_kprintf("[HID] pscan (BLE stable), fallback active HFP connect\n");
        hfp_retry_schedule();
        return;
    }
    /* 本会话已失败过一次: 重新配对场景手机 BLE 配对可能要几十秒(实测 55s),
     * 失败后立即重试=骚扰风暴(每 25-35s 一次, 全失败, 5 次清 bond → 无 key
     * 主动连 → Numeric 卡死)。改为: 失败后【先等手机 30s】(手机配对完成/
     * CTKD 后会来连 Incoming:1, 零认证直连), 30s 后仍未连上才主动连一次
     * (此时 key 可能已更新, 有 key 直连成功率稳定)。 */
    if (g_hfp_failed_once) {
        g_wait_phone_ms += 10000;
        if (g_wait_phone_ms < 30000) {
            page_scan_window_start(10000);
            return;
        }
        g_wait_phone_ms = 0;
        rt_kprintf("[HID] pscan (prev fail, waited 30s), retry active HFP connect\n");
        hfp_retry_schedule();
        return;
    }
    g_wait_phone_ms += 3000;
    if (g_wait_phone_ms < 6000) {
        page_scan_window_start(3000);
        return;
    }
    g_wait_phone_ms = 0;
    rt_kprintf("[HID] pscan wait (bonded) expired, fallback active HFP connect\n");
    hfp_retry_schedule();
}
static void page_scan_window_start_ex(uint32_t ms, uint8_t level)
{
    /* 经典蓝牙关闭: 不切 page scan 高活动度、不排 HFP 兜底窗口。
     * 1.3.13 现场: 经典关了仍在 180s 后打 "pscan (BLE stable), fallback
     * active HFP connect" → 触发 HFP connect attempt / 建链请求。 */
    if (!cls_enabled()) return;
    set_page_scan_activity(level);   /* 0=默认 1=高活动度(等手机) 2=50%宽限(等主机 page) */
    if (g_page_scan_timer) {
        rt_timer_stop(g_page_scan_timer);
        rt_timer_delete(g_page_scan_timer);
    }
    g_page_scan_timer = rt_timer_create("pscan", page_scan_timeout_cb, RT_NULL,
        rt_tick_from_millisecond(ms),
        RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    if (g_page_scan_timer) rt_timer_start(g_page_scan_timer);
}
static uint8_t cls_fail_listen_active(void)
{
    if (!g_cls_fail_listen_until) return 0;
    if ((int32_t)(g_cls_fail_listen_until - rt_tick_get()) > 0) return 1;
    g_cls_fail_listen_until = 0;
    return 0;
}

static void cls_fail_listen_start(uint8_t res)
{
    const uint8_t *peer = bt_cls_peer_addr();
    /* 先取消可能残留的 Create Connection / 清掉半开 ACL，避免下一次重试直接
     * 拿到 0x0C(Command Disallowed) / 0x0B(ACL already exists)。 */
    if (peer) {
        bt_interface_cancel_connect_req((unsigned char *)peer);
        if (res != 0x0D) {
            bt_interface_disconnect_req((unsigned char *)peer);
        } else {
            /* v1.4.85: 0x0D = 远端也在 page/资源忙，主机入向 ACL 往往 0.3s 内就到。
             * 实测 v1.4.84 run A：此时再发 disconnect_req 会把紧跟着的入向 ACL
             * 打成 conn:0x0(无 ACPT/无加密)，repush key 也不发 HCI-TX，10s 后
             * auth-fail 0x05 重来(15.4s)。0x0D 本就没有 ACL，只需 cancel 本次
             * 出向 page，不发 disconnect，把入向链路留给主机正常建。 */
            rt_kprintf("[CLS] res=0x0D -> cancel outbound page only, keep incoming ACL path\n");
        }
    }
    hfp_connect_timer = 0;
    g_hfp_conn_phase = 0;
    g_cls_last_fail_res = res;
    uint32_t listen_ms = (res == 0x04) ? CLS_FAIL_LISTEN_PAGETO_MS :
                         (g_cls_fail_listen_cnt == 0) ? CLS_FAIL_LISTEN_QUICK_MS
                                                      : CLS_FAIL_LISTEN_MS;
    g_cls_fail_listen_cnt++;
    g_cls_fail_listen_until = rt_tick_get() + rt_tick_from_millisecond(listen_ms);
    rt_kprintf("[CLS] ACL fail res=0x%02X -> cancel+disconnect, listen host page %ums before active retry\n",
               res, (unsigned)listen_ms);
    page_scan_window_start_ex(listen_ms, 2);
    /* 12-31: 0x04 = 对端未监听 page。第一次 0x04 起把 BLE 让到 30~40ms 直到本轮
     * 经典回连结束（正常首连不触发，不影响 BLE 跟手）；HFP 未连窗口内禁止 tighten，
     * 否则空中鼠标一动又把 BLE 拉回 7.5ms。 */
    if (res == 0x04 && !g_cls_ble_relax_for_reconn &&
        g_hid_env.is_connected && cls_reconnect_window_active()) {
        g_cls_ble_relax_for_reconn = 1;
        rt_kprintf("[CLS] 0x04 page timeout -> relax BLE to 30~40ms during classic retry\n");
        ble_app_conn_param_relax_idle();
    }
}

/* v1.4.87: 出向 ACL 建起后认证失败被远端拆链(0x05/0x06/0x22)。此时链路已经
 * 断了，不要再 cancel/disconnect(可能打坏紧跟着的入向 page/ACL)，直接复用
 * "50% 交织监听等待主机 page → 窗口结束主动重试"的 fail-listen 流程。 */
static void cls_out_encrypt_cancel(void)
{
    g_cls_out_enc_retried = 0;
    if (g_cls_out_enc_timer) {
        rt_timer_stop(g_cls_out_enc_timer);
        rt_timer_delete(g_cls_out_enc_timer);
        g_cls_out_enc_timer = RT_NULL;
    }
}

static void cls_out_encrypt_timer_cb(void *param)
{
    (void)param;
    BTS2S_BD_ADDR bd_auth;

    extern void bt_hid_connect_requset(BTS2S_BD_ADDR *bd);
    if (!g_cls_out_acl_up || g_cls_last_acl_dir != 0 ||
        !g_cls_fast_hfp_session || !g_hid_env.is_connected || g_hfp_connected) {
        return;
    }
    ble_peer_to_bd(g_cls_out_enc_peer, &bd_auth);
    if (!g_cls_out_enc_retried) {
        g_cls_out_enc_retried = 1;
        rt_kprintf("[CLS] outbound ACL settled +%ums -> classic HID connect (L2CAP security path, dir=0)\n",
                   (unsigned)CLS_OUT_ENC_DELAY_MS);
        /* 250ms 后再补一次兜底（见上方说明）；在回调内重挂自身定时器与 tighten_check_cb 同模式。
         * 回退旧行为：CLS_OUT_ENC_DELAY_MS 改回 400、CLS_OUT_ENC_FALLBACK_MS 置 0 即可（不重挂）。 */
        if (g_cls_out_enc_timer && CLS_OUT_ENC_FALLBACK_MS > 0) {
            rt_timer_control(g_cls_out_enc_timer, RT_TIMER_CTRL_SET_TIME,
                             &(rt_tick_t){rt_tick_from_millisecond(CLS_OUT_ENC_FALLBACK_MS)});
            rt_timer_start(g_cls_out_enc_timer);
        }
    } else {
        rt_kprintf("[CLS] outbound ACL security fallback trigger (+%ums, total %ums)\n",
                   (unsigned)CLS_OUT_ENC_FALLBACK_MS,
                   (unsigned)(CLS_OUT_ENC_DELAY_MS + CLS_OUT_ENC_FALLBACK_MS));
    }
    bt_hid_connect_requset(&bd_auth);
}

static void cls_out_encrypt_schedule(const uint8_t *peer, uint32_t delay_ms)
{
    cls_out_encrypt_cancel();
    if (!peer) return;
    rt_memcpy(g_cls_out_enc_peer, peer, 6);
    g_cls_out_enc_timer = rt_timer_create("out_enc", cls_out_encrypt_timer_cb, RT_NULL,
        rt_tick_from_millisecond(delay_ms),
        RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    if (g_cls_out_enc_timer) {
        rt_timer_start(g_cls_out_enc_timer);
    } else {
        /* 定时器创建失败时退回异步线程无望，只能直接调用 */
        cls_out_encrypt_timer_cb(RT_NULL);
    }
}

static void cls_auth_fail_listen_start(uint8_t res)
{
    if (g_cls_conn_timer) rt_timer_stop(g_cls_conn_timer);
    hfp_connect_timer = 0;
    g_hfp_conn_phase = 0;
    g_cls_last_fail_res = res;
    uint32_t listen_ms = (g_cls_fail_listen_cnt == 0) ? CLS_FAIL_LISTEN_QUICK_MS
                                                       : CLS_FAIL_LISTEN_MS;
    g_cls_fail_listen_cnt++;
    g_cls_fail_listen_until = rt_tick_get() + rt_tick_from_millisecond(listen_ms);
    rt_kprintf("[CLS] outbound auth-fail res=0x%02X -> listen host page %ums (50%% interlaced), then active retry\n",
               res, (unsigned)listen_ms);
    page_scan_window_start_ex(listen_ms, 2);
}

static void page_scan_window_start(uint32_t ms)
{
    page_scan_window_start_ex(ms, 1);
}
static void page_scan_window_stop(void)
{
    set_page_scan_activity(0);   /* 连接成功/窗口关闭: 恢复默认低活动度省电 */
    if (g_page_scan_timer) {
        rt_timer_stop(g_page_scan_timer);
        rt_timer_delete(g_page_scan_timer);
        g_page_scan_timer = RT_NULL;
    }
    vk_set_scan_mode(0, 0);
}

/* 延迟 ms 后触发一次 HFP 连接尝试(hfp_connect_timer_cb 执行)。
 * 若 hfp_timer 不存在则创建（防御：HFP 断开重连时可能尚未创建）。 */
static void hfp_retry_schedule_delayed(uint32_t ms)
{
    /* 经典蓝牙关闭: HFP 连接/重试定时器一律不排(含 ensure_link / 语音触发)。 */
    if (!cls_enabled()) return;
    if (!g_hid_env.hfp_timer)
        g_hid_env.hfp_timer = rt_timer_create("hfp_conn", hfp_connect_timer_cb, RT_NULL,
            rt_tick_from_millisecond(ms),
            RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    if (g_hid_env.hfp_timer) {
        rt_timer_stop(g_hid_env.hfp_timer);
        rt_timer_control(g_hid_env.hfp_timer, RT_TIMER_CTRL_SET_TIME,
                         &(rt_tick_t){rt_tick_from_millisecond(ms)});
        rt_timer_start(g_hid_env.hfp_timer);
    } else {
        rt_kprintf("[HFP] WARN: hfp_conn timer create failed\n");
    }
}
/* 默认间隔重试(连接失败/断开后的重试路径)：v1.4.69 改为 1.5s→3s→5s 退避，
 * 避免失败后固定 2s 冲上去撞协议栈正忙(日志 res=12 Command Disallowed 连续出现)。 */
static void hfp_retry_schedule(void)
{
    uint32_t delay = cls_retry_backoff_next_ms();
    rt_kprintf("[CLS] HFP retry scheduled in %ums (backoff)\n", delay);
    hfp_retry_schedule_delayed(delay);
}

/* ===================== 经典 HID 通道主动连接 =====================
 * 背景(2026-10-31)：用户报"只有首次配对能用，设备重启后再也用不了"。
 * 日志证据 —— 重启后 ACL/HFP 全部正常建立，但【从未出现】
 * `[L-U]remote connect HID control channel success`，随后按键全是
 * `[U-L]hid is not connect,can't send data`。
 * 原因：BR/EDR HID 里通道是【主机】开的，Windows 只在"首次配对 / 用户手动点连接"
 *      时开；设备自己为了 HFP 去 page 建立 ACL 后，Windows 不会顺带重开 HID。
 * 解法：设备侧主动 hid_conn_req(真实蓝牙键盘就是这个行为)。
 * 节奏：ACL 上来后 600ms 踢第一次，之后每 1.5s 重试，最多 4 次即收敛
 *      (主机不认就等下次 ACL/按键再踢，不无限骚扰射频与功耗)。
 * 线程：SDK 调用统一放到软定时器线程里做，避免发送线程(按键/鼠标)直接进协议栈。 */
static rt_timer_t g_hid_kick_timer = RT_NULL;
static uint8_t g_hid_kick_tries = 0;
static volatile uint8_t g_hid_kick_pending = 0;   /* 已排上队/在途，防高频重复调度 */
static rt_tick_t g_hid_kick_last_tick = 0;        /* 最后一次尝试/放弃的时刻 */
static uint8_t   g_hid_kick_warned = 0;           /* "已放弃"日志只打一次 */
static rt_timer_t g_hid_sync_timer = RT_NULL;     /* HID 标志自愈(2s PERIODIC) */
static uint8_t    g_hid_sync_miss = 0;
static void hid_link_sync_start(void);            /* 1.3.64: 唤醒后要重新挂上 */

#define HID_KICK_TRIES_MAX   6
#define HID_KICK_FIRST_MS    600
/* ★★★ 1.3.60 重试间隔 = 「应答窗口」长度。
 * 每发一次请求，就开一个 2.2s 的窗口等 HID 事件；窗口内**一个事件都没有**
 * 本身就是结论（见下方长注释），下次 fire 直接据此收敛，不再傻等事件。 */
#define HID_KICK_RETRY_MS    2200

/* ---------------------------------------------------------------------------
 * ★★★ 1.3.60 无限 kick 的根因（误判，不是日志噪音）
 * ---------------------------------------------------------------------------
 * 现场（用户 1.3.59 日志，经典通道，电脑上键鼠确实有反应）：
 *     [CLS HID] kick SKIP: pending=1 linked=0
 *     [CLS HID] clear stale hid conn slot #0 (87:99:23:00:4c:e0)
 *     [2133059] I/btsapp_hid timer:  -- address: 00E0:4C:239987   ← 请求确实发出去了
 *     [CLS HID] kick gave up after 6 tries, will retry after 10000ms
 *     ...  每 10s 一轮，永不收敛
 * 关键点：`bt_hid_connect_requset()` 之后**既没有** `[L-U]HID connect success`，
 * **也没有** `[L-U] confirmation connect failed` —— 协议栈一个回应都没给。
 * 读 SDK 源码（bts2_app_hid.c:479 bt_hid_connect_requset）只有三个出口：
 *   ① 地址已在 hid_inst.conn[] 里 → 打 "This address already connected or connecting" 后返回
 *   ② 槽位满                     → 打 "hid connection is full" 后返回
 *   ③ 真发 hid_conn_req()        → 主机回 CONN_CFM ⇒ 派发 CONNECTED / DISCONNECTED
 * 日志里 ①②③ 的痕迹一个都没有：①被我们清槽位绕开、②不成立、③没回音。
 * 唯一自洽的解释是 **HID 层本来就有这条连接**（通道开着，所以键鼠能用），
 * `hid_conn_req()` 内部直接返回 ⇒ 不会再有 CFM，也永远不会再来一次
 * PROFILE_CONNECTED。旧代码只认这一个事件，于是"事件不来"被当成"没连"，
 * 每 10 秒踢一轮，越踢越确定 —— 这就是误判。
 * ⇒ 新判据：**请求发出后窗口内没有任何 HID 事件 = 通道本来就在** ⇒ 置 LINKED。
 *    真收到事件才按事件内容处理（CONNECTED=通、DISCONNECTED=断/失败）。
 * ------------------------------------------------------------------------- */
static volatile uint8_t g_hid_probe_armed    = 0;  /* 应答窗口开着 */
static volatile uint8_t g_hid_probe_answered = 0;  /* 窗口内收到过链路事件 */
#define HID_SILENT_CONFIRM   2                     /* 连续静默几次才判"通道本来就在" */
static volatile uint8_t g_hid_silent = 0;          /* 连续静默计数 */
/* v2.0.5: SDK 槽位里已经有该地址 = 一次 HID 请求在途/已登记。
 * 过去在探针开始时无条件清槽位，会把我们在 ACL 建立 400ms 后
 * 由 cls_out_encrypt_timer_cb() 发起的请求槽位清掉，导致主机随后开的
 * HID 中断通道无法合并、SDK 回 "Why don't pre-alloction connection"，
 * 之后主机周期性重试 PSM 0x13 被本地拒绝（conn rej psm: 13）。
 * 现在在途请求只等待，不重复清槽/重复请求；超时仍无校准才清一次重发。 */
static uint8_t g_hid_inflight_waits = 0;
#define HID_INFLIGHT_WAIT_MAX 4                    /* 4 x 2.2s ≈ 8.8s */

/* ★★★ 1.3.61 重建 HID 后必须"静默"一段时间，否则协议栈会 assert。
 * 事故（1.3.60 现场，thread bts 挂死在 hid_gap_l2ca_conn_cfm:933）：
 *   51267412 bt_hid_close 1 flag        ← classic_hid_reopen_after_wake() 的 disb_req
 *   51268142 bt_hid_open  0 flag        ← 80ms 后的 enb_req
 *   51275489 >> HID enabled             ← enb 先完成
 *   51282698 [L-U]hid disable success   ← disb 迟到 15 秒才完成！HID 实体最后停在 disabled
 *   51297xxx L2C 建立通道 → hid_gap_l2ca_conn_cfm 断言失败
 * 根因：hid_disb_req / hid_enb_req 都是**异步**的，且 disb 要等已有通道拆完才回 CFM ⇒
 *   二者顺序会被颠倒。颠倒期间（甚至之后）再发连接请求，HID 实体状态与 L2CAP 通道
 *   对不上，SDK 直接 assert。
 * ⇒ ①DEEP 唤醒**不再** close+open（见 classic_hid_on_wake），只重新请求通道；
 *   ②确实需要重建时，重建后 3 秒内禁止任何 HID 连接请求。 */
#define HID_REOPEN_GUARD_MS  3000
static rt_tick_t g_hid_reopen_tick = 0;
static uint8_t   g_hid_reopen_guard = 0;   /* 1=静默期内不许请求 */
static uint8_t   g_hid_reopen_done  = 0;   /* 每个 ACL 周期只允许重建一次 */

/* 由 classic_hid_reopen_after_wake() 调用：登记"刚重建过" */
void bt_classic_hid_note_reopen(void)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }
    g_hid_reopen_tick = rt_tick_get();
    if (g_hid_reopen_tick == 0) g_hid_reopen_tick = 1;   /* 0 保留给"从未重建" */
    g_hid_reopen_guard = 1;
}

/* 由 power_enter_standby() 调用：进 DEEP 前把经典 HID 的定时器全部停掉。
 * ⚠️ 这个 SDK 的 PM 必须"一个活动定时器都没有"才肯进 DEEP
 *    （`rt_timer_next_timeout_tick()==RT_TICK_MAX`），而我们的 hidsync 是
 *    2 秒 PERIODIC、kick 是一次性会自我重挂 —— 只要还挂着，DEEP 就进不去。 */
void bt_classic_hid_suspend(void)
{
    extern void classic_hid_set_linked(unsigned char);
    extern void classic_hid_set_ready(unsigned char);
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }

    if (g_hid_kick_timer) rt_timer_stop(g_hid_kick_timer);
    if (g_hid_sync_timer) rt_timer_stop(g_hid_sync_timer);
    g_hid_kick_pending = 0;
    g_hid_kick_tries = 0;
    g_hid_kick_warned = 0;
    g_hid_probe_armed = 0;
    g_hid_probe_answered = 0;
    g_hid_silent = 0;
    g_hid_inflight_waits = 0;
    g_hid_reopen_guard = 0;
    g_hid_sync_miss = 0;
    /* ★★★ 1.3.64 重要更正：这里**绝不能**清 classic_hid_ready() / classic_hid_linked() /
     * g_hfp_connected —— 我 1.3.62 加了这三行，直接把"唤醒后 HID 用不了"造了出来。
     *
     * 现场证据（用户 1.3.62 / 1.3.63 两份日志，唤醒后全是 `[KB] -> classic ... acl=0`）：
     *   · `[L-U]hid mode change to 0/2` 反复出现 —— 这是经典链路的**链路模式**变化通知；
     *   · `hid_receive_interrupt_report report_id 1` —— 主机还在经典 HID 中断通道上发报文；
     *   · 语音键发起的 HFP 连接被回 `res:1d`（= BTS2_ALREADY_CONNECTED）。
     * 三条都说明：**经典 ACL / HFP / HID 通道在 DEEP 之后依然存在**，是我们自己把
     * "可用"标志清零，于是 hid_tx_gate() 把每一帧都挡在门外（acl=0 link=0）。
     * ⇒ 待机只停定时器（那是 DEEP 进不去的真凶），链路状态一律保留，
     *    真断了 SDK 会派发 DISCONNECTED 事件来清，不需要我们猜。 */
    rt_kprintf("[CLS HID] suspended: kick/hidsync timers stopped (link flags KEPT)\n");
}

/* 由 classic_hid_on_wake() 调用：DEEP 唤醒 = 新的一轮，探针状态全部归零，
 * 并允许下一轮 ACL 周期重建一次（配额复位）。**不动**静默期：
 * 若刚做过重建，静默期必须继续走完。 */
void bt_classic_hid_note_wake(void)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }
    g_hid_kick_pending = 0;
    g_hid_kick_tries = 0;
    g_hid_kick_warned = 0;
    g_hid_kick_last_tick = 0;
    g_hid_probe_armed = 0;
    g_hid_probe_answered = 0;
    g_hid_silent = 0;
    g_hid_inflight_waits = 0;
    g_hid_reopen_done = 0;
    if (g_hid_kick_timer) rt_timer_stop(g_hid_kick_timer);
    /* ★ 1.3.64 同样**不清** ready/linked/g_hfp_connected（见 suspend 里的现场取证）。
     * 只把探针状态归零，并把待机时停掉的 HID 自愈定时器重新挂上 ——
     * 因为经典链路要是真断了，HFP 连接事件不会再派发，没人会重新 start 它。 */
    hid_link_sync_start();
    rt_kprintf("[CLS HID] probe state reset (deep wake)\n");
}
/* ★ 11-10: 4 次(约 5s)放弃后**再也不会重试** —— 实测"断连一次再自动回连后
 * HID 发不上去"就是踩的这个坑：主机(Windows)重连后往往要好几秒才肯重开 HID
 * 通道，等它反应过来我们已经放弃了，而 g_hid_kick_tries 只在 ACL 连接/
 * PROFILE_CONNECTED 时清零 ⇒ 除非再断一次重连，这一辈子都不会再踢。
 * 改为：放弃后进入 10s 退避，退避期一过重新武装再给一轮。 */
#define HID_KICK_REARM_MS    10000

static void hid_kick_fire(void *parameter);

/* 由 classic_hid.c 的发送闸门调用（可高频调用，已在途则直接返回） */
void bt_classic_hid_kick_connect(void)
{
    extern unsigned char classic_hid_linked(void);
    extern unsigned char classic_hid_ready(void);
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }

    if (!cls_enabled()) return;                               /* 经典已关闭，不建 HID 通道 */
    /* ★★★ 12-04 通道是 BLE 时**不需要**经典 HID 通道，别再踢了。 */
    {
        extern uint8_t key_config_hid_transport(void);
        if (key_config_hid_transport() != KEY_CONFIG_HID_CLASSIC) return;
    }

    /* 长时间连不上进入"放弃"态：任何来源都不许再踢，只有按键（
     * bt_cls_autoconn_kick_user）能清这个标志，避免一直把射频拉起来。 */
    if (g_cls_giveup) return;

    /* ★ 1.3.61 重建 HID 后的静默期（见 HID_REOPEN_GUARD_MS 处的现场记录）。 */
    if (g_hid_reopen_guard) {
        if ((rt_tick_get() - g_hid_reopen_tick) < rt_tick_from_millisecond(HID_REOPEN_GUARD_MS))
            return;
        g_hid_reopen_guard = 0;
    }

    /* ★ 1.3.61 ACL 没起来就别发请求：1.3.60 日志里探针在 acl=0 时就发了
     * （51273010 发请求 / 51273802 才 ACL connected），请求会挂在协议栈里，
     * 等 ACL 上来时和 HID 实体的 enable/disable 抢时序。 */
    if (!classic_hid_ready()) return;

    /* ★ 1.3.60：以下两条是【每帧鼠标报文】都会走到的热路径，必须静默返回。
     * 这不是"屏蔽日志"：状态变化全部由 hid_kick_fire / HID 事件按状态迁移打印，
     * 原来的 "kick SKIP: pending=.. linked=.." 正是因为状态机永不收敛才刷屏。 */
    if (classic_hid_linked()) return;      /* 已判定通道可用 */
    if (g_hid_kick_pending) return;        /* 请求在途，等应答窗口 */

    /* 一轮用满：只有上一轮**收到过真实回应**（仍判 DOWN）才退避重来；
     * 收到回应说明协议栈在正常工作，只是主机不肯开通道，隔 10s 再问一次合理。 */
    if (g_hid_kick_tries >= HID_KICK_TRIES_MAX) {
        if (g_hid_kick_last_tick != 0 &&
            (rt_tick_get() - g_hid_kick_last_tick) < rt_tick_from_millisecond(HID_KICK_REARM_MS))
            return;                       /* 退避期内：不骚扰射频 */
        rt_kprintf("[CLS HID] probe re-arm (last round was answered, channel still DOWN)\n");
        g_hid_kick_tries = 0;
        g_hid_kick_warned = 0;
    }

    g_hid_kick_pending = 1;
    if (!g_hid_kick_timer) {
        g_hid_kick_timer = rt_timer_create("hidkick", hid_kick_fire, RT_NULL,
            rt_tick_from_millisecond(HID_KICK_FIRST_MS),
            RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
        if (!g_hid_kick_timer) { g_hid_kick_pending = 0; return; }
    } else {
        rt_timer_control(g_hid_kick_timer, RT_TIMER_CTRL_SET_TIME,
                         &(rt_tick_t){rt_tick_from_millisecond(HID_KICK_FIRST_MS)});
    }
    rt_timer_start(g_hid_kick_timer);
}

/* ★★ 11-23 清掉 SDK HID 连接表里的陈旧槽位。
 * SDK 的 bt_hid_connect_requset() 开头用 bt_hid_check_connection_by_addr() 判重：
 *     for(i) if (bd_eq(&conn[i].rmt_bd, bd)) { 打印 "already connected or connecting"; return; }
 * 它**只比地址**，而且 bt_hid_close() 并不会清这张表。
 * 于是深睡唤醒后（我们 close+open 过），每次踢都会被判成"已连接"直接返回，
 * HID 通道永远建不起来 —— 日志实证：kick connect #1..#6 后面全是
 * "This address already connected or connecting"，最后次数耗尽放弃。
 * 对策：发起连接前把该地址对应的槽位清空，让 SDK 的判重放行。 */
static void hid_clear_stale_conn_slot(BTS2S_BD_ADDR *bd)
{
    bts2_app_stru *app = (bts2_app_stru *)bts2g_app_p;
    if (!app || !bd) return;

    for (int i = 0; i < CFG_MAX_HID_CONN_NUM; i++) {
        if (bd_eq(&app->hid_inst.conn[i].rmt_bd, bd)) {
            rt_kprintf("[CLS HID] clear stale hid conn slot #%d (%02x:%02x:%02x:%02x:%02x:%02x)\n",
                       i, bd->lap & 0xFF, (bd->lap >> 8) & 0xFF, (bd->lap >> 16) & 0xFF,
                       (bd->lap >> 24) & 0xFF, bd->uap, bd->nap & 0xFF);
            /* ★★ 11-26 必须清**整条记录**，不能只清 rmt_bd。
             * 只清地址会留下"地址全 0 + 旧 CID/状态"的半残项：SDK 的判重放行、
             * 把新连接塞进同一槽，而旧的 L2CAP 通道句柄还在 →
             * 后续 l2cb_send_hci_data_pkt 用到已失效的缓冲区指针 →
             * mem manage fault(DACCVIOL, MMAR=0x200020B0) 实测崩溃。
             * 这里整条清零，让槽位回到"真正空闲"的语义。 */
            memset(&app->hid_inst.conn[i], 0, sizeof(app->hid_inst.conn[i]));
        }
    }
}

/* ★ 1.3.60 诊断：把 SDK 侧 hid_inst.conn[] 的真值和本地状态一起打出来。
 * 用来区分"事件没来"（SDK 里有登记 + calib=1）和"通道真没建"（槽位空）。
 * MSH 命令 `hidstate` 也调它。 */
void bt_classic_hid_dump(const char *tag)
{
    bts2_app_stru *app = (bts2_app_stru *)bts2g_app_p;
    extern unsigned char classic_hid_linked(void);
    extern unsigned char classic_hid_ready(void);
    extern int bt_classic_hid_sdk_connected(void);

    rt_kprintf("[CLS HID] %s: acl_ready=%d linked=%d sdk_reg=%d pending=%d tries=%d "
               "probe(armed=%d,ans=%d,silent=%d)\n", tag,
               (int)classic_hid_ready(), (int)classic_hid_linked(),
               bt_classic_hid_sdk_connected(), g_hid_kick_pending, (int)g_hid_kick_tries,
               g_hid_probe_armed, g_hid_probe_answered, g_hid_silent);
    if (!app) return;
    for (int i = 0; i < CFG_MAX_HID_CONN_NUM; i++) {
        BTS2S_BD_ADDR *b = &app->hid_inst.conn[i].rmt_bd;
        if (b->lap == 0 && b->uap == 0 && b->nap == 0) continue;
        rt_kprintf("  slot#%d bd=%02x:%02x:%02x:%02x:%02x:%02x dev_role=%d mode=%d calib=%d\n",
                   i, b->lap & 0xFF, (b->lap >> 8) & 0xFF, (b->lap >> 16) & 0xFF,
                   (b->lap >> 24) & 0xFF, b->uap, b->nap & 0xFF,
                   (int)app->hid_inst.conn[i].is_hid_device_role,
                   (int)app->hid_inst.conn[i].mode,
                   (int)app->hid_inst.conn[i].is_hid_point_calibrated);
    }
}

/* ★ 1.3.60：SDK 自己的"曾经连上过"证据。
 * `is_hid_point_calibrated` 只在 bt_hid_mouse_reset_at_middle() 里置 1，而它
 * **只在 PROFILE_CONNECTED 的两条派发路径**（主机发起 CONN_IND / 设备发起 CONN_CFM）被调用；
 * DISC_CFM/DISC_IND 会把它清 0。也就是说它等价于"SDK 认为这条连接是通的"，
 * 与我们自己的 s_hid_linked 完全独立 —— 拿它做第二意见。 */
/* v2.0.5: 返回 SDK HID 槽位状态：
 *   0 = 没有该地址的槽位（未请求/已清理）
 *   1 = 槽位存在但未校准（请求在途，或主机正在建中断通道）
 *   2 = 槽位已校准（is_hid_point_calibrated=1，等价于曾真正连通过） */
static int hid_sdk_slot_state(BTS2S_BD_ADDR *bd)
{
    bts2_app_stru *app = (bts2_app_stru *)bts2g_app_p;
    if (!app || !bd) return 0;
    for (int i = 0; i < CFG_MAX_HID_CONN_NUM; i++) {
        if (bd_eq(&app->hid_inst.conn[i].rmt_bd, bd))
            return app->hid_inst.conn[i].is_hid_point_calibrated ? 2 : 1;
    }
    return 0;
}

static void hid_kick_fire(void *parameter)
{
    extern unsigned char classic_hid_linked(void);
    extern void classic_hid_set_linked(unsigned char);
    extern void bt_hid_connect_requset(BTS2S_BD_ADDR *bd);

    g_hid_kick_pending = 0;
    if (!bts2g_app_p) return;

    /* ★ 1.3.61 重建 HID 后的静默期内不许发请求（会撞上异步的 disb/enb，
     * 协议栈必 assert）。把探针推迟到静默期结束再跑。 */
    if (g_hid_reopen_guard) {
        rt_tick_t el = rt_tick_get() - g_hid_reopen_tick;
        if (el < rt_tick_from_millisecond(HID_REOPEN_GUARD_MS)) {
            uint32_t wait_ms = (uint32_t)(HID_REOPEN_GUARD_MS - (el * 1000UL / RT_TICK_PER_SECOND)) + 200;
            rt_kprintf("[CLS HID] probe postponed: HID rebuild guard (%u ms left)\n",
                       (unsigned)wait_ms);
            g_hid_kick_pending = 1;
            rt_timer_control(g_hid_kick_timer, RT_TIMER_CTRL_SET_TIME,
                             &(rt_tick_t){rt_tick_from_millisecond(wait_ms)});
            rt_timer_start(g_hid_kick_timer);
            return;
        }
        g_hid_reopen_guard = 0;
    }

    if (classic_hid_linked()) {          /* 期间主机自己开了 ⇒ 收工 */
        g_hid_kick_tries = 0;
        g_hid_probe_armed = 0;
        g_hid_silent = 0;
        g_hid_inflight_waits = 0;
        return;
    }

    {
        BTS2S_BD_ADDR bd;
        const uint8_t *m = bt_cls_peer_addr();
        if (!m) { g_hid_kick_pending = 0; return; }   /* 还没有对端地址，等下次 */
        bt_addr_convert_to_bts((bd_addr_t *)m, &bd);

        /* ★ v2.0.5：先看 SDK 槽位，绝不在请求在途时清槽/重复发请求。
         * 之前 2.0.4 的日志就是探针在 cls_out_encrypt_timer_cb() 发出的
         * 请求还没回 CONN_CFM 时调 hid_clear_stale_conn_slot()，把槽位 #0
         * 清掉，随后 SDK 打 "Why don't pre-alloction connection"，主机开的
         * HID 中断通道也合并不进来，主机之后每 ~47s 重试 PSM 0x13 都被本地
         * 协议栈拒绝（conn rej psm: 13）。 */
        int slot = hid_sdk_slot_state(&bd);
        if (slot == 2) {
            /* SDK 自己已标记校准（通道曾真正通过）⇒ 直接认 LINKED，停止踢 */
            rt_kprintf("[CLS HID] SDK slot calibrated -> mark LINKED (kick stops)\n");
            g_hid_kick_tries = 0;
            g_hid_kick_warned = 0;
            g_hid_kick_last_tick = 0;
            g_hid_probe_armed = 0;
            g_hid_probe_answered = 0;
            g_hid_silent = 0;
            g_hid_inflight_waits = 0;
            classic_hid_set_linked(1);
            bt_classic_hid_dump("state after SDK calibrated");
            return;
        }
        if (slot == 1) {
            /* 槽位存在但还没校准 = 上一次请求还在途（包括 ACL 建立 400ms 后
             * cls_out_encrypt_timer_cb() 那条安全触发请求），或主机正在开
             * HID 中断通道。这里只等待，不清槽、不再调 bt_hid_connect_requset()。 */
            g_hid_inflight_waits++;
            if (g_hid_inflight_waits == 1) {
                g_hid_probe_armed = 0;
                g_hid_silent = 0;
                rt_kprintf("[CLS HID] request already in flight -> wait %dms (no clear/re-request)\n",
                           HID_KICK_RETRY_MS);
            }
            if (g_hid_inflight_waits < HID_INFLIGHT_WAIT_MAX) {
                g_hid_kick_pending = 1;
                rt_timer_control(g_hid_kick_timer, RT_TIMER_CTRL_SET_TIME,
                                 &(rt_tick_t){rt_tick_from_millisecond(HID_KICK_RETRY_MS)});
                rt_timer_start(g_hid_kick_timer);
                return;
            }
            /* 等待多轮仍无 CONNECTED 事件且未校准 ⇒ 才当陈旧槽位清一次重发 */
            rt_kprintf("[CLS HID] in-flight request uncalibrated after %d waits -> clear stale slot once\n",
                       (int)g_hid_inflight_waits);
            hid_clear_stale_conn_slot(&bd);
            g_hid_inflight_waits = 0;
            /* 清完继续走下面的“无槽位 → 发新请求”路径 */
        }

        /* 无槽位：正常发起（或超时清槽后重发）一次请求 */
        g_hid_probe_armed = 0;
        g_hid_silent = 0;
        if (g_hid_kick_tries >= HID_KICK_TRIES_MAX) {
            g_hid_kick_last_tick = rt_tick_get();   /* 记录放弃时刻，供重新武装计时 */
            if (!g_hid_kick_warned) {
                g_hid_kick_warned = 1;
                rt_kprintf("[CLS HID] probe gave up after %d tries (host answered, won't open), "
                           "retry in %dms\n", HID_KICK_TRIES_MAX, HID_KICK_REARM_MS);
            }
            /* ★ 1.3.61 每一轮都**收到明确回应**却始终建不起来 ⇒ 才怀疑 HID 服务端
             * 状态坏了，允许重建一次（close+open）。这条路是"最后手段"：
             * 唤醒时不再无条件走了，因为异步 disb/enb 会把状态搞成 disabled 并
             * 让 SDK 在 hid_gap_l2ca_conn_cfm 里 assert（1.3.60 现场）。
             * 重建后由静默期挡住探针，静默期一过自动再探一轮。 */
            if (!g_hid_reopen_done) {
                extern void classic_hid_reopen_after_wake(void);
                g_hid_reopen_done = 1;
                g_hid_kick_tries = 0;
                g_hid_kick_warned = 0;
                g_hid_silent = 0;
                g_hid_inflight_waits = 0;
                rt_kprintf("[CLS HID] host keeps refusing -> rebuild HID state (close+open), "
                           "probe paused %dms\n", HID_REOPEN_GUARD_MS);
                classic_hid_reopen_after_wake();      /* 内部 note_reopen() 开静默期 */
                g_hid_kick_pending = 1;
                rt_timer_control(g_hid_kick_timer, RT_TIMER_CTRL_SET_TIME,
                                 &(rt_tick_t){rt_tick_from_millisecond(HID_REOPEN_GUARD_MS + 200)});
                rt_timer_start(g_hid_kick_timer);
            }
            return;
        }
        g_hid_kick_tries++;

        rt_kprintf("[CLS HID] probe #%d/%d -> %02x:%02x:%02x:%02x:%02x:%02x (no SDK slot)\n",
                   (int)g_hid_kick_tries, HID_KICK_TRIES_MAX,
                   m[5], m[4], m[3], m[2], m[1], m[0]);
        bt_hid_connect_requset(&bd);

        /* 开应答窗口，并把下一次检查排到窗口之后。窗口内若无事件，
         * 下一次 fire 会走上面的 slot==1 等待分支，不会误判 LINKED。 */
        g_hid_probe_answered = 0;
        g_hid_probe_armed = 1;
        g_hid_kick_pending = 1;
        rt_timer_control(g_hid_kick_timer, RT_TIMER_CTRL_SET_TIME,
                         &(rt_tick_t){rt_tick_from_millisecond(HID_KICK_RETRY_MS)});
        rt_timer_start(g_hid_kick_timer);
    }
}

/* ============================================================================
 * HID 链路标志自愈（11-10）
 * ============================================================================
 * 故障现场（用户日志）：
 *     [KB] -> classic mod=0x00 n=6 keys=00 ...
 *     [U-L]hid is not connect,can't send data
 *     [hid_debug] bd 0-0-0, control_cid=0x0000, interrupt_cid=0x0000
 * `[KB] -> classic` 说明**我们自己的 s_hid_linked 还是 1**（否则会走 BLE），
 * 但 SDK 内部根本没有这条连接 —— 标志卡住了，于是 hid_tx_gate() 认为"已连"、
 * 永远不去重踢通道，所有报文都被 SDK 丢掉。
 *
 * 为什么会卡：HID 通道的断开事件并不是每次都送到（链路突然消失、主机单方面
 * 拆除、协议栈内部清理等情况），只靠事件维护标志必然会有残留。
 *
 * 对策：用 SDK 的真值定期校正（bt_hid_check_connection_by_addr 是公开 API，
 * 同时覆盖"已连接"和"连接中"两种状态），不一致就纠正并重踢通道。
 * 周期 2s：足够快，又不至于骚扰射频。
 */
int bt_classic_hid_sdk_connected(void)
{
    const uint8_t *m = bt_cls_peer_addr();
    BTS2S_BD_ADDR bd;
    U8 idx = 0;

    if (!m) return 0;
    bt_addr_convert_to_bts((bd_addr_t *)m, &bd);
    return bt_hid_check_connection_by_addr(&bd, &idx) ? 1 : 0;
}

static void hid_link_sync_cb(void *parameter)
{
    extern unsigned char classic_hid_linked(void);
    extern unsigned char classic_hid_ready(void);
    extern void classic_hid_set_linked(unsigned char);

    if (!classic_hid_ready()) { g_hid_sync_miss = 0; return; }   /* ACL 不在，没什么可校正 */

    /* ★ 1.3.60 只做**单向**校正：我们以为 UP，SDK 连登记都没有 ⇒ 一定是断了（事件丢了）。
     * 反方向（SDK 有登记、我们判 DOWN）**故意不做** —— 登记项可能刚被请求写进去，
     * 拿它当"已连接"正是 11-23 踩过的坑（把报文送进一个并不存在的通道）。
     * 而且这里**不再踢连接**：修复入口只保留 HFP 连上 / 唤醒 / 发送闸门三处，
     * 由 2.2s 应答窗口的判据去收敛。原来这个 2s 定时器就是
     * `[CLS HID] kick SKIP: pending=1 linked=0` 每 2 秒刷一条的来源。 */
    if (!classic_hid_linked()) { g_hid_sync_miss = 0; return; }
    if (bt_classic_hid_sdk_connected()) { g_hid_sync_miss = 0; return; }

    if (++g_hid_sync_miss < 3) return;    /* 连续 3 次(6s)才认，避开瞬时清理 */
    g_hid_sync_miss = 0;
    classic_hid_set_linked(0);
    rt_kprintf("[CLS HID] sync: SDK has no registration -> mark DOWN, re-probe\n");
    g_hid_kick_tries = 0;
    g_hid_kick_warned = 0;
    g_hid_kick_last_tick = 0;
    g_hid_silent = 0;
    g_hid_inflight_waits = 0;
    bt_classic_hid_kick_connect();
}

static void hid_link_sync_start(void)
{
    if (!g_hid_sync_timer) {
        g_hid_sync_timer = rt_timer_create("hidsync", hid_link_sync_cb, RT_NULL,
            rt_tick_from_millisecond(2000),
            RT_TIMER_FLAG_PERIODIC | RT_TIMER_FLAG_SOFT_TIMER);
        if (!g_hid_sync_timer) return;
    }
    rt_timer_start(g_hid_sync_timer);
}

/* ===================== 经典 HID 鼠标报文（自己组包） =====================
 * 为什么不再用 SDK 的 bt_hid_mouse_drag_page：
 *   SDK 的鼠标报告 ID 是 2，而 SDK 在【每次 HID 连接成功】时都会调
 *   bt_hid_mouse_reset_at_middle()：先 (-2047,-2047) 把光标拽到屏幕角，再 (+180,+300)
 *   挪回来 —— 那是空中鼠标遥控器的绝对定位校准，副作用就是"每次重连光标飞到角落"。
 *   这两条报文固定用报告 ID 2，无法从应用层拦。
 * ⇒ 对策：我们的描述符里【不定义报告 ID 2】，鼠标改用 ID 3。主机按 HID 规范
 *   丢弃未知报告 ID 的报文，跳变从根上消失（不需要改 SDK）。
 * 报文：报告 ID 3，输入 4 字节 = [按键][X int8][Y int8][滚轮 int8]
 * 缓冲区首字节是协议头（DATA|INPUT），栈会剥掉它并把 report_id 作为报文首字节。 */
void bt_classic_hid_send_mouse_raw(unsigned char buttons, int dx, int dy, int wheel)
{
    /* ★★ 11-28 修"唤醒后键盘能用、鼠标/滚轮全废"：
     * 原来这里要求 classic_hid_linked()，而该标志只由 BT_NOTIFY_HID_PROFILE_CONNECTED
     * 置位 —— 若通道在睡眠前就是开着的，主机唤醒后不会"重新打开"，事件不会再发，
     * 标志永远停在 0（实测日志：keyboard 正常、mouse 全丢、kick 连踢 6 次无用）。
     * 键盘路径本就不检查它（只走 hid_tx_gate 看 ACL），这里对齐：
     * 真没连时 SDK 会自行丢弃并打 "hid is not connect"，不会出错。 */
    extern unsigned char classic_hid_ready(void);
    if (!bts2g_app_p || !classic_hid_ready()) return;

    if (dx > 127) dx = 127; else if (dx < -127) dx = -127;
    if (dy > 127) dy = 127; else if (dy < -127) dy = -127;
    if (wheel > 127) wheel = 127; else if (wheel < -127) wheel = -127;

    /* ⚠️ 目标地址取 bt_cls_peer_addr()：手机只用经典链路，BLE 地址恒为 0，
     * 拿 g_hid_env.peer_addr 会让 SDK 查不到连接并丢弃报文（详见该函数注释）。 */
    const uint8_t *peer = bt_cls_peer_addr();
    if (!peer) return;
    BTS2S_BD_ADDR bd;
    bt_addr_convert_to_bts((bd_addr_t *)peer, &bd);

    /* ★ 10-31 只在"手势报文"(按键/滚轮)时退出 sniff —— 这类报文低频、单发，
     * 退出 sniff 的代价可以接受；移动报文每 10ms 一帧，若每帧都发一条
     * HCI Exit Sniff 指令会形成指令风暴，反而把链路拖慢(加重掉帧)。
     * 移动期的 sniff 由 air_mouse 活跃态统一处理(ble_app_mouse_sniff_ctl)。 */
    /* 按键/滚轮/零位移按键报告都退出 sniff；切槽前补发的“全松(0,0,0)”也必须
     * 立刻走空口，否则会被 sniff 拖到切槽断链之后，旧主机会残留按住状态。 */
    if (buttons || wheel || (dx == 0 && dy == 0))
        hcia_exit_sniff_mode(&bd, NULL);

    unsigned char msg[6];
    msg[0] = 0xA1;                    /* (HID_MSG_TYPE_DATA<<4) | HID_REPORT_TYPE_INPUT */
    /* ★ 11-06: 报告 ID 改为 4。ID 3 已让给多媒体 —— SDK 的 bt_hid_send_consumer()
     * 固定用 HID_CONSUMER_REPORT_ID(=0x03)，而早期版本把 ID 3 给了鼠标，
     * 导致多媒体报文被主机当成鼠标报文解析 ⇒ 多媒体键完全没反应。 */
    msg[1] = 0x04;                    /* 报告 ID 4（见 cls_hid_desc.c） */
    msg[2] = buttons;
    msg[3] = (unsigned char)(signed char)dx;
    msg[4] = (unsigned char)(signed char)dy;
    msg[5] = (unsigned char)(signed char)wheel;
    /* 诊断(10-31): 只打印"带按键/滚轮"的报文（移动报文太多不打印），
     * 用来确认按键报文到底发出去没有、内容对不对、发给谁。 */
    if (buttons || wheel) {
        static rt_tick_t last = 0;
        rt_tick_t now = rt_tick_get();
        if (last == 0 || (now - last) > rt_tick_from_millisecond(50)) {
            last = now;
            rt_kprintf("[MS] TX b=0x%02x x=%d y=%d w=%d -> %02x:%02x:%02x:%02x:%02x:%02x\n",
                       buttons, dx, dy, wheel,
                       peer[5], peer[4], peer[3], peer[2], peer[1], peer[0]);
        }
    }

    /* ★ 10-31: 用【不带对端地址】的发送接口。
     * 带地址的 hid_send_report_req_ext 会按 bd 去内部连接表里查，查不到就打
     * "[U-L]hid is not connect,can't send data" 直接丢弃 —— 实测 PC/手机两端都会踩到
     * （表里明明有连接）。本机只有一路经典 HID，用单连接接口即可，彻底绕开地址匹配。 */
    /* ★★ 11-28 诊断：测量每次提交的耗时 + 实际发包速率。
     * 背景：手机端"划完才跟过来、但最终位置正确"= 报文被队列攒住晚到。
     * 需要区分两种成因：
     *   ① 提交被阻塞（SDK/L2CAP 队列满）→ 单次耗时明显 >10ms，send/s 掉到几十
     *   ② 提交很快但链路吞吐不够 → 耗时正常，但队列在栈里堆积（这层看不到）
     * 判读：lag 时若 avg/max 明显 >10ms ⇒ ①；若 avg≈0 且 rate≈100 ⇒ ②，问题在
     *       对端的轮询/链路参数（角色、sniff、包类型），不在我们这一侧。
     * 只统计移动报文(buttons/wheel=0)，避免按键诊断打印干扰。 */
    {
        static rt_tick_t t_last = 0;
        static uint32_t  n_win = 0, n_total = 0;
        static uint32_t  sum_us = 0, max_us = 0;
        uint32_t t0 = (uint32_t)(rt_tick_get() * 1000000 / RT_TICK_PER_SECOND);
        hid_send_report_req(bts2g_app_p->phdl, sizeof(msg), msg, TRUE);
        uint32_t dt = (uint32_t)(rt_tick_get() * 1000000 / RT_TICK_PER_SECOND) - t0;

        if (!buttons && !wheel) {
            n_total++;
            n_win++;
            sum_us += dt;
            if (dt > max_us) max_us = dt;
            rt_tick_t now = rt_tick_get();
            if (t_last == 0) t_last = now;
            else if ((now - t_last) >= rt_tick_from_millisecond(5000)) {
                uint32_t secs = (uint32_t)((now - t_last) / RT_TICK_PER_SECOND);
                if (secs == 0) secs = 1;
                /* 只在"看起来不正常"时打印：平均耗时 >8ms 或速率 <80/s */
                uint32_t avg_us = n_win ? (sum_us / n_win) : 0;
                uint32_t rate = n_win / secs;
                /* 正常节拍 71Hz（经典 14ms），阈值放宽到 45/s 才报异常 */
                if (avg_us > 8000 || rate < 45) {
                    rt_kprintf("[CLS TX] rate=%u/s avg=%uus max=%uus (n=%u)\n",
                               rate, avg_us, max_us, n_win);
                }
                n_win = 0; sum_us = 0; max_us = 0; t_last = now;
            }
        }
    }
}

/* ===================== 经典 HID 触摸屏报文（12-19 触摸板模拟） =====================
 * 报告 ID 5, 输入 7 字节(布局见 cls_hid_desc.c 的 Touch Screen 集合 / ble_hid.c):
 *   [0]=Contact Count  [1]=bit0 Tip Switch|bit1 In Range  [2..3]=X LE  [4..5]=Y LE  [6]=Contact ID
 * 缓冲区首字节 0xA1 = (DATA<<4)|INPUT 协议头, 第二字节 = 报告 ID 5。 */
void bt_classic_hid_send_touch_raw(const unsigned char report[7])
{
    extern unsigned char classic_hid_ready(void);
    static unsigned char last_tip = 0;
    static rt_tick_t     last_tick = 0;
    unsigned char tip;
    unsigned char msg[9];

    if (!bts2g_app_p || !classic_hid_ready()) return;

    const uint8_t *peer = bt_cls_peer_addr();
    if (!peer) return;
    BTS2S_BD_ADDR bd;
    bt_addr_convert_to_bts((bd_addr_t *)peer, &bd);

    tip = (report[1] & 0x01) ? 1 : 0;
    /* 只在"新一次手势的按下沿"(或两帧间隔 >100ms)退出 sniff:
     * 一帧手势 20+ 帧 @10ms, 每帧都发 HCI Exit Sniff 会形成指令风暴(同鼠标 raw 的教训);
     * 按下沿清一次, 后续帧搭同一唤醒窗口。用间隔判据兜底断连/中止后 last_tip 残留。 */
    if (tip && (!last_tip || (rt_tick_t)(rt_tick_get() - last_tick) > rt_tick_from_millisecond(100)))
        hcia_exit_sniff_mode(&bd, NULL);
    last_tip = tip;
    last_tick = rt_tick_get();

    msg[0] = 0xA1;
    msg[1] = 0x05;                    /* 报告 ID 5 = 触摸屏(见 cls_hid_desc.c) */
    memcpy(&msg[2], report, 7);
    hid_send_report_req(bts2g_app_p->phdl, sizeof(msg), msg, TRUE);
}

static void hfp_connect_timer_cb(void *parameter)
{
    /* 经典蓝牙关闭: 清掉可能已排上的 HFP 定时器/闩锁, 不发起任何 page 或 HFP 请求。 */
    if (!cls_enabled()) {
        hfp_connect_timer = 0;
        g_hfp_conn_phase = 0;
        return;
    }
    if (!g_hid_env.is_connected || g_hfp_connected)
        return;
    if (!g_br_ready) {
        /* 协议栈/HFP 未就绪时不能发 bt_hfp_hf_connect_request（会返回 BT_ERROR_STATE
         * 0x10000005）。保持 200ms 轻量探测，BT_STACK_READY 后立即继续，不再被长退避拖住。 */
        hfp_connect_timer = 0;
        g_hfp_conn_phase = 0;
        hfp_retry_schedule_delayed(200);
        return;
    }
    /* v1.4.88: 主机已发起 HFP 入向 SLC，别并发补第二次连接 */
    if (hfp_incoming_pending_active()) {
        hfp_connect_timer = 0;
        g_hfp_conn_phase = 0;
        cls_cb_skip("incoming hfp");
        return;
    }
    /* v1.4.69: 入向 ACL 进行中 / 主机重启宽限期：主动建链暂缓，防止和主机 page 撞车。
     * 两阶段都要拦（phase 0 改完扫描模式后 50ms 才发请求，期间主机可能刚好 page 进来）。 */
    if (cls_incoming_pending_active()) {
        hfp_connect_timer = 0;
        g_hfp_conn_phase = 0;
        cls_cb_skip("incoming acl");
        return;
    }
    if (cls_fail_listen_active()) {
        hfp_connect_timer = 0;
        g_hfp_conn_phase = 0;
        cls_cb_skip("post-fail listen");
        return;
    }
    if (cls_host_grace_active()) {
        uint32_t rem = cls_host_grace_remaining_ms();
        hfp_connect_timer = 0;
        g_hfp_conn_phase = 0;
        if (rem < 100) rem = 100;
        hfp_retry_schedule_delayed(rem + 50);
        return;
    }
    /* ⚠️ 手机已主动来连(ACL 已建立): 设备绝不主动连——双连接并发会让手机
     * 来连的认证流程失败(实测日志 17: granted 0 → 182s 后断开)。
     * ★ 12-17: 但 Windows 等主机可能只建 ACL 开 HID、永远不建 HFP；看门狗
     * 软定时器实测未触发时这里会永久短路。在请求路径上按 tick 再判一次，
     * 超过 ACL_UP_WATCHDOG_MS 直接释放守卫，在已有 ACL 上补连 HFP(不会再 page)。 */
    if (g_phone_acl_up) {
        if (!phone_acl_guard_expired())
            return;
        g_phone_acl_up = 0;
        g_phone_acl_up_tick = 0;
        acl_up_watchdog_stop();
        rt_kprintf("[HID] ACL up but no HFP in %ums, release acl_up guard, connect HFP over existing ACL\n",
                   (unsigned)g_acl_up_watchdog_ms);
    }
    /* 09-16: 已判定"认证类失败 / 等主机"(g_stale_bond_cleared) → 本 BLE 会话内不再主动连。
     * 集中在此拦截: 任何路径(pscan 链/mgr 线程/acl_up 看门狗)调度出的主动连都会落到本回调,
     * 在此挡住即可杜绝"每 ~31s 一轮"的空转骚扰(对端不认设备侧 key, 重试必然再失败)。
     * 恢复: 主机重新配对(经典链路由主机发起) 或 BLE 重连(CONNECTED 处理会清该标志)。 */
    if (g_stale_bond_cleared)
        return;
    /* ⚠️ 原子获取闩锁(含 g_phone_acl_up 校验): 已有连接在途或手机已来连 → 跳过,
     * 杜绝 mgr 线程与定时器回调并发各发一次连接 → 双连接认证混乱(日志 17)。
     * 连接失败/断开由 PROFILE_DISCONNECTED 清零, 成功保持(已连不重复)。 */
    /* ★★★ 11-28 修正：闩锁只在"第一阶段"获取。
     * 之前把这段放在相位判断之前，导致第二阶段(50ms 后续期)再进来时
     * `hfp_connect_latch_take()` 必然失败（闩锁已被第一阶段拿走）→ 直接 return
     * ⇒ **建链请求从来没发出去**，表现为"经典蓝牙连不上"（1.3.10 实测）。
     * 第二阶段的闩锁本来就由第一阶段持有，无需重复获取。 */
    if (g_hfp_conn_phase == 0) {
        if (!hfp_connect_latch_take())
            return;
    }
    /* 已达重试上限：不无脑死循环重试(避免刷屏/耗电), 但也不永久放弃——
     * 复位计数并重新开 page scan 窗口, 等主机来连或下一轮兜底主动连(自愈)。
     * ⚠️ 08-26 整改: 【不再删除 bonded/linkkey】—— 删 key 会让主机以为配对
     * 丢失, 触发重新配对(用户明确不要)。仅复位计数 + 开 page scan 等主机侧。
     * 若主机确实删了配对, 由主机发起配对时 SDK 会正常走首次配对流程。 */
    if (g_hfp_conn_phase == 0 && hfp_connect_retry >= HFP_CONNECT_RETRY_MAX) {
        rt_kprintf("[BLE HID] HFP retry %d exhausted, keep bond, re-arm page scan\n",
                   HFP_CONNECT_RETRY_MAX);
        hfp_connect_retry = 0;
        hfp_connect_timer = 0;
        g_stale_bond_cleared = 1;   /* 强制未配对路径: 只等主机重新配对, 不再主动连 */
        g_hfp_failed_once = 0;
        page_scan_window_start(800);   /* 按未配对处理等主机来连 */
        return;
    }

    /* ★★★ 11-28 两条 HCI 命令必须错开：扫描模式 + 经典建链。
     * 现象（实测）：偶发 `rwip_assert ... ke_state_set line 499` + fatal error，
     *   崩前日志正是
     *     45727 bt_interface_set_scan_mode ...
     *     45727 HFP connect attempt 0
     *     45750 bt_hfp_hf_connect_request
     *   —— 两条 HCI 落在同一时刻，控制器状态机被要求做非法转移 ⇒ 断言。
     *   "有时候崩有时候不崩"就是两命令是否落在同一处理周期里的时序竞争。
     * 处理：分两步，先改扫描模式，50ms 后再发建链请求（用同一个定时器续期）。 */
    if (g_hfp_conn_phase == 0) {
        hfp_connect_timer = 1;
        vk_set_scan_mode(0, 1);   // 不可被搜索(关 inquiry)，保持可连接(page 开)
        g_hfp_conn_phase = 1;
        hfp_retry_schedule_delayed(50);
        return;
    }
    g_hfp_conn_phase = 0;
    hfp_connect_timer = 1;
    g_hfp_connect_dir = 0;   /* v1.4.88: 本次由设备发起，修正 winner 归因（含已有 ACL 上的补连） */
    rt_kprintf("[BLE HID] HFP connect attempt %d -> %02x:%02x:%02x:%02x:%02x:%02x\n",
        hfp_connect_retry,
        g_hid_env.peer_addr[5], g_hid_env.peer_addr[4], g_hid_env.peer_addr[3],
        g_hid_env.peer_addr[2], g_hid_env.peer_addr[1], g_hid_env.peer_addr[0]);
    bt_err_t ret = vk_hfp_connect_req(g_hid_env.peer_addr);
    if (ret != 0) {
        /* MAC 非法 / 请求被拒：释放闩锁并计数，800ms 后由本定时器重试 */
        hfp_connect_timer = 0;
        hfp_connect_retry++;
        if (hfp_connect_retry < HFP_CONNECT_RETRY_MAX)
            hfp_retry_schedule();
        rt_kprintf("[BLE HID] HFP connect rejected (ret=%d), retry %d/%d\n",
                   ret, hfp_connect_retry, HFP_CONNECT_RETRY_MAX);
    }
    /* ret==0：请求已提交，等待 BT_NOTIFY_HF_PROFILE_CONNECTED；
     * 若手机迟迟不响应，由 HFP 断开事件或下次 BLE 断连兜底重新发起。 */
}

static int bt_hid_service_notify_event_handle(bt_app_notify_data_t *msg)
{
    if (msg->type == BT_NOTIFY_COMMON)
    {
        switch (msg->event_id) {
        case BT_NOTIFY_COMMON_BT_STACK_READY:   // bt蓝牙协议栈准备就绪事件
            g_br_ready = 1;
            /* v1.4.62: 按开机槽位刷新设备名（VibeKey-F3-1/2/3），BLE/经典保持一致 */
            ble_app_slot_name_update(bt_multi_get_slot());
            /* 经典蓝牙名: 默认与 BLE 名相同(bt_classic_name 为 NULL 时回落到 local_name) */
            const char *cls_name = bt_classic_name ? bt_classic_name : local_name;
            bt_interface_set_local_name(strlen(cls_name), (void *)cls_name);
            bt_dump_bonds("BT stack ready");
            /* ★★ 11-28 紧急对照实验：每次开机必崩（bts 线程 / SDP / UNALIGNED），
             * 暂时停用这两段——它们都**直接写协议栈内部结构**
             * （gc 写 g_bond_info[]，sync 调 convert_ltk_to_ilk(i)），
             * 若我们编译用的结构体布局与 SDK 库不一致，就会踩到相邻全局变量，
             * 表现正是"稍后在别的模块里访问未对齐地址"。
             * 判据：关掉后不再崩 ⇒ 确认是布局/索引问题，再改成安全实现；
             *       仍崩 ⇒ 与本组改动无关，继续排查（下一步回退换址/存储 v5）。
             * 恢复时把下面两行的 #if 0 改回 1 即可。 */
            /* ★★ 11-28 排障结论：`ble_app_gc_dead_bonds()` 会让设备**每次开机必崩**
             * （bts 线程 / SDP 收尾 / UFSR UNALIGNED）。它直接 memset 协议栈内部的
             * `g_bond_info[]` —— 该结构布局是按头文件推断的，一旦与 SDK 库不一致就会
             * 踩到相邻全局变量，稍后在别的模块暴露成"未对齐访问"。
             * 已**永久移除**：死条目交给 SDK 自己的 priority 淘汰即可（表满时顶掉最旧），
             * 不需要我们手动清。功能影响：换址遗留的旧条目会占位，但会被自然淘汰。
             * 保留 bt_dump_bonds（只读）用于观察。 */
            ble_app_sync_classic_key("bt stack ready");
            { extern uint8_t key_config_hid_transport(void);
              extern uint8_t bt_multi_get_slot(void);
              rt_kprintf("[HID] HID 通道 = %s (slot%d 配置, 开机读取)\n",
                         key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC
                             ? "经典 BR/EDR" : "BLE",
                         bt_multi_get_slot()); }
            LOG_I("[HID] BT stack ready, classic_name=\"%s\" ble_name=%s",
                  cls_name, local_name);
            /* ★ 11-24 按槽位开关决定是否拉起经典蓝牙。
             * 关掉经典 ⇒ 不注册 HID、不开 page scan，设备在 BR/EDR 上完全沉默
             * （省电 / 避免与 BLE 通道互相干扰；例如只用 BLE 的场景）。
             * ★ 12-25 双模 + HID=BLE：经典只保留 HFP AG，不能暴露经典 HID。
             * Android 看到经典 SDP 的 HID(0x1124) 会判成 DUAL 并走 bta_hh 经典
             * HID Host，不会另建 BLE HOGP；而本槽报告只走 BLE ⇒ HID 全灭。
             * 所以 HID 通道不是经典时必须显式关闭 HID 服务（同经典关闭分支）。 */
            { extern uint8_t key_config_bt_flags(void);
              extern uint8_t key_config_hid_transport(void);
              uint8_t classic_on = (key_config_bt_flags() & KEY_CONFIG_BT_CLASSIC_EN) ? 1 : 0;
              uint8_t hid_classic = (key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC) ? 1 : 0;
              if (classic_on && hid_classic) {
                  extern void classic_hid_open(void);
                  classic_hid_open();
              } else {
                  if (!classic_on)
                      rt_kprintf("[BT] classic DISABLED by config (slot level)\n");
                  else
                      rt_kprintf("[BT] classic HFP only: HID=BLE, hide classic HID from SDP\n");
                  /* SDK 在栈初始化时就 hid_enb_req 把 HID 服务打开了（日志
                   * "btsapp_hid: >> HID enabled" 早于我们的判断），所以只跳过
                   * classic_hid_open() 没用 —— 必须显式关掉，主机才找不到 HID。 */
                  { extern void bt_hid_close(void); bt_hid_close(); }
                  rt_kprintf("[BT] classic HID service closed\n");
              } }
            /* 链路策略：入向 lp_in=0x0005(role switch+sniff) 保留——PC 主动连时
             * 设备可 role switch 成 master 省功耗；出向 lp_out=0x0004 禁用 role switch，
             * 设备主动发起 ACL 时拒绝手机的 role switch 请求、保持 master，
             * 拉平"设备主动连高 0.3mA"的差异(active 模式 slave 比 master 多耗)。 */
            bt_interface_set_linkpolicy(0x0005, 0x0004);  /* lp_in:RS+sniff  lp_out:sniff only */
            bt_interface_set_sniff_enable(1);
            /* 经典蓝牙 page scan 开机即开(connectable, 不可被搜索): 设备从启动起就
             * 可被手机经典蓝牙寻呼, 不依赖 BLE 先连上 —— 否则手机在 BLE 连上前发起
             * BR/EDR page 会失败 → "连不上/连得慢"。深睡由 power.c 调 set_scan_mode(0,0)
             * 关闭以保持 0.2mA 深睡功耗。需被新设备搜索配对时显式 set_scan_mode(1,1)。
             * ⚠️ 三设备切换: 配对窗口(空槽C键/L键)期间 BR/EDR 保持 page scan 开放 ——
             * 手机等安卓设备对键盘走经典蓝牙(BR/EDR)配对, 不主动连 BLE; 若关闭 BR/EDR
             * 手机将彻底无法配对(实测日志: 手机 BLE 连接从未发生)。配对窗口内已配对
             * 设备(蓝牙1/2)的 BR/EDR 骚扰由"仅手机主动 page 键盘"天然规避(电脑不会主动
             * page), BLE 侧仍由拒绝列表拦截。手机 BR/EDR 配对成功(HFP connected)时
             * bt_multi_on_br_paired 结束配对窗口, 广播转白名单停掉蓝牙1/2 骚扰。 */
            /* ★★ 12-19 整改：配对模式不再开经典 inquiry scan（改为 0,1 仅 page scan）。
             * 目标：Windows「新设备」列表里 VibeKey-F3 始终只出现一条。
             * 历史：11-24 曾为 macOS 的经典搜索把配对模式改成 (1,1)。实测（12-19）同地址、
             *       Flags=0x0A 都对，Windows 仍会把 BLE 条目和经典条目各列一条；
             *       Microsoft 双模配件指南亦要求外设只在“主要使用的那个基带”上可发现。
             * Windows 配对链路是 LE 优先：BLE 广播（Flags=0x0A 声明双模能力）→ 主机点选
             *       唯一那条 BLE 设备 → LE 配对 → CTKD 由 LTK 派生经典 linkkey
             *       （ble_app_sync_classic_key / connection_manager_convert_ltk_to_ilk）
             *       → 主机用该密钥直接 page 经典（page scan 常开）完成经典 HID/HFP 绑定。
             * 代价：只看经典 inquiry 的主机（macOS 旧搜索路径、部分安卓机型）不会在经典
             *       列表里看到它；它们仍能看到 BLE 广播。如后续要恢复，改回按模式 (1,1)
             *       即可，或做成按槽配置。待机唤醒 power_resume_from_deep 同样是 (0,1)，
             *       重启/唤醒/连接模式三处行为因此一致。 */
            { extern uint8_t key_config_bt_flags(void);
              if (!(key_config_bt_flags() & KEY_CONFIG_BT_CLASSIC_EN)) {
                  vk_set_scan_mode(0, 0);      /* 经典关闭: 不可连也不可发现 */
                  rt_kprintf("[BT] page/inquiry scan OFF (classic disabled)\n");
              } else {
                  vk_set_scan_mode(0, 1);      /* 仅 page scan：可被寻呼，不开经典 inquiry */
                  rt_kprintf("[CLS] classic: page scan ON, inquiry scan OFF (single-entry discovery)\n");
              } }
            /* 开机常开 page scan 用默认低活动度(省电); 配对/回连窗口由
             * page_scan_window_start 切高活动度提高寻呼命中率(08-07)。 */
            set_page_scan_activity(0);
            /* 启用 WBS(mSBC 宽带 16kHz)，禁用窄带 CVSD：
             * ① 关键修复"有时没声音"：CVSD 无 FEC，本机实测 SCO 包 ~100% packet_status 错误
             *    (rx errcnt 全满) 时直接交付静音；MSBC 带 FEC/CRC 可容忍同等错误
             *    (正常通话日志 rx errcnt 256/256 但 decode errcnt:0→可听)。手机在 CVSD/MSBC
             *    间摇摆时，协商到 CVSD 就静音→这正是"有时没声音"的根因。
             * ② 之前为规避"msbc uplink full 麦克风丢帧"曾关 WBS(旧 A 方案)，但当前固件 MSBC
             *    上行已无 uplink full(正常通话日志可见)，该取舍已翻转——CVSD 静音远比偶发
             *    丢帧严重，故改回启用 WBS。若上行丢帧重现，再单独优化 3A/uplink 通路。
             * ③ 配合 SCO_CONNECTED 的 ble_app_conn_param_sco_quiet() 降低 BLE 射频占空比，
             *    进一步减少 SCO/BLE 共存错误。须早于通话建链，故放 stack ready。
             * SDK 接口语义：bt_interface_set_wbs_status(1)=启用 msbc / (0)=禁用(强制 CVSD)。 */
            bt_interface_set_wbs_status(1);
            /* ★ 10-31: 手机只走经典蓝牙，BLE 不会来连 ⇒ 那套挂在 BLE 上的主动连
             * 永远不会触发。这里排一次"仅经典链路"的主动回连（3s 后），
             * 已配对的手机会被设备主动 page 起来，不用再在手机上点"连接"。 */
            /* v2.0.4: 栈就绪前挂起的 CTKD key 现在补做(此时 sc_db/HCISM/bt_cm 才可用) */
            if (g_pending_ctkd_valid) {
                uint8_t p[6], k[16];
                g_pending_ctkd_valid = 0;
                memcpy(p, g_pending_ctkd_peer, 6);
                memcpy(k, g_pending_ctkd_lk, 16);
                rt_kprintf("[CTKD-APP] apply deferred CTKD key after BT stack ready\n");
                vk_ctkd_link_key_ready(p, k);
            }
            /* v2.0.4: BLE 早于经典栈就绪连上时，当时跳过的经典初始化(扫描/短超时/
             * 主动回连唤醒)在这里补做，保证首次 HCI_SM/L2CAP 加密路径干净。 */
            if (g_cls_pending_ready) {
                uint8_t pboot = g_cls_pending_boot;
                g_cls_pending_ready = 0;
                g_cls_pending_boot = 0;
                if (g_hid_env.is_connected && cls_enabled() && !g_hfp_connected) {
                    uint8_t bonded_now = hfp_peer_is_bonded(g_hid_env.peer_addr);
                    vk_set_scan_mode(0, 1);
                    set_page_scan_activity(1);
                    if (pboot) {
                        g_cls_fast_hfp_session = 1;
                        cls_set_short_page_timeout(1);
                    }
                    if (bonded_now && !bt_multi_is_pairing_window() && !g_stale_bond_cleared) {
                        if (g_hfp_mgr_sem) rt_sem_release(g_hfp_mgr_sem);
                        page_scan_window_start_ex(800, 1);
                    } else {
                        page_scan_window_start_ex(800, 1);
                    }
                    rt_kprintf("[CLS] deferred classic init applied after BT stack ready (bonded=%u boot_first=%u)\n",
                               bonded_now, (unsigned)pboot);
                }
            }
            g_cls_conn_tries = 0;
            /* BT_STACK_READY 时 HFP 已使能、page scan 已打开，原 3s 等待
             * 过于保守；缩到 500ms 让开机后更快发起首次回连（HCI 命令仍隔 50ms）。 */
            bt_cls_autoconn_kick(500);
            //hid_report_battery();
            break;
        /* v1.4.69: 主机/手机主动发起经典 ACL（SDK 自动 accept 后通知应用）。
         * 之前完全没处理这个事件：入向连接进行中应用不知道，仍在 2s 后发主动
         * HFP/page → 与入向 ACL 撞车，日志出现 Incoming:1 res=8 超时拖 20~30s。 */
        case BT_NOTIFY_COMMON_ACL_CONNECT_IND:
            {
                bt_notify_device_conn_request_t *req = (bt_notify_device_conn_request_t *)msg->data;
                if (req && cls_enabled()) {
                    const uint8_t *target = cls_target_addr();
                    uint8_t accept_in = 0;
                    if (bt_multi_is_pairing_window() || !target) {
                        accept_in = 1;   /* 配对窗口/空槽：任何主机来连都接住 */
                    } else if (memcmp(req->mac.addr, target, 6) == 0) {
                        accept_in = 1;   /* 当前槽的已配对主机来连 */
                    } else {
                        rt_kprintf("[CLS] incoming ACL from unexpected %02x:%02x:%02x:%02x:%02x:%02x (target %02x:%02x:%02x:%02x:%02x:%02x), ignore guard\n",
                                   req->mac.addr[5], req->mac.addr[4], req->mac.addr[3],
                                   req->mac.addr[2], req->mac.addr[1], req->mac.addr[0],
                                   target[5], target[4], target[3], target[2], target[1], target[0]);
                    }
                    if (accept_in) {
                        cls_incoming_set(req->mac.addr, "ACL_CONNECT_IND");
                    }
                }
            }
            break;
        case BT_NOTIFY_COMMON_ACL_CONNECTED:    // ACL 链路建立
            {
                bt_notify_device_acl_conn_info_t *acl = (bt_notify_device_acl_conn_info_t *)msg->data;
                /* ★★★ 11-17 修正：这个回调**失败也会进来**（res!=0 / handle=0xFFFF）。
                 * 典型：PC 蓝牙关掉后设备一直 page，每次 5.12s 超时，
                 * 回调带着 res=4(Page Timeout)、hdl=65535 到达。
                 * 原来无条件打印 "ACL connected"，把"寻呼超时"伪装成"已连接"，
                 * 还会把链路建立时刻记下来 ⇒ 后续判断全乱。
                 * 只有 res==0 且 handle 有效才算真的连上。 */
                if (acl->res != 0 || acl->handle == 0xFFFF || acl->handle == 0) {
                    uint8_t dir = acl ? acl->acl_dir : 0;
                    uint8_t res = acl ? acl->res : 0xFF;
                    uint8_t was_incoming = (dir == 1) ? 1 : 0;
                    const char *desc = (res == 0x04) ? "page timeout" :
                                       (res == 0x08) ? "conn timeout" :
                                       (res == 0x0B) ? "ACL already exists" :
                                       (res == 0x0C) ? "Command Disallowed" :
                                       (res == 0x0D) ? "rejected limited resources" :
                                       (res == 0x0E) ? "rejected security" :
                                       (res == 0x13) ? "remote user terminated" :
                                       (res == 0x15) ? "LMP response timeout" : "failed";
                    rt_kprintf("[HID] ACL connect FAILED: dir=%d res=%d(0x%02x %s) handle=0x%04X pending_in=%d\n",
                               dir, res, res, desc, acl ? acl->handle : 0, g_cls_incoming_pending);
                    /* 入向 pending 期间，早先设备主动 page 的失败事件也会回来(dir=0)：
                     * 那是已经被主机来连覆盖掉的旧尝试，不要清掉入向守卫、不要重试，
                     * 等主机这次入向 ACL 的结果事件即可。 */
                    if (g_cls_incoming_pending && dir == 0) {
                        rt_kprintf("[CLS] outbound ACL fail while incoming pending -> ignore, wait incoming result\n");
                        break;
                    }
                    /* v1.4.69: 入向 ACL 失败(主机 page 超时/被拒)：解除守卫、别再 disconnect，
                     * 按退避档安排下一次主动兜底；别让 HFP 层残留 W4CONN。 */
                    if (was_incoming) {
                        cls_incoming_clear("ACL failed");
                        hfp_connect_timer = 0;
                        g_hfp_conn_phase = 0;
                        if (g_hid_env.is_connected && !g_hfp_connected && !g_stale_bond_cleared &&
                            !bt_multi_is_pairing_window() && !g_cls_giveup &&
                            hfp_peer_is_bonded(g_hid_env.peer_addr)) {
                            rt_kprintf("[CLS] incoming ACL failed -> schedule outbound fallback\n");
                            hfp_retry_schedule();
                        }
                        break;
                    }
                    /* v1.4.77: 0x0B 且确实已有 ACL：直接在现有 ACL 上补连 HFP。 */
                    {
                        extern unsigned char classic_hid_linked(void);
                        extern unsigned char classic_hid_ready(void);
                        if (res == 0x0B && (g_phone_acl_up || classic_hid_ready() || classic_hid_linked())) {
                            rt_kprintf("[CLS] res=0x0B ACL exists -> HFP over existing ACL\n");
                            if (!g_phone_acl_up)
                                hfp_retry_schedule_delayed(300);
                            break;
                        }
                    }
                    /* v1.4.77: 出向 ACL 失败(0x0D 撞车/0x0C 忙/0x0B stale ACL 等)：
                     * 不能再 1.5s/3s 立刻重试——v1.4.76 实测会从 0x0D 变成 0x0C→0x0B
                     * 并卡死。统一 cancel+disconnect 清协议栈状态，然后 8s 只监听
                     * (50%+交织 page scan) 等主机紧跟着的 page，超时再主动重试。 */
                    cls_fail_listen_start(res);
                    break;      /* 失败: 不计链路时刻、不当作已连接 */
                }
                /* v1.4.69: ACL 建起来了（不管谁发起）：清入向守卫/主机宽限/失败监听窗口，重置退避，
                 * 后续 HFP/HID 按现有路径推进。 */
                g_cls_fail_listen_until = 0;
                g_cls_fail_listen_cnt = 0;
                g_cls_last_fail_res = 0;
                if (g_cls_ble_relax_for_reconn) {
                    extern void ble_app_conn_param_restore_after_cls_reconnect(void);
                    g_cls_ble_relax_for_reconn = 0;
                    ble_app_conn_param_restore_after_cls_reconnect();
                    rt_kprintf("[CLS] ACL up -> restore BLE conn param (0x04 relax end)\n");
                }
                cls_set_short_page_timeout(0);   /* 已建链: 恢复默认 page timeout */
                /* v1.4.81: 主机 ACL 已建起，取消之前失败监听/兜底排的 pscan 定时器。
                 * 实测 v1.4.80：fail-listen 2.5s 的 pscan 定时器没被取消，ACL up 后
                 * 500ms 看门狗已排 200ms 补 HFP，却被稍后到期的 pscan 回调改排成
                 * 1500ms 退避，白白多等 ~1.5s。取消它，让看门狗的 200ms 补连生效。 */
                if (g_page_scan_timer) {
                    rt_timer_stop(g_page_scan_timer);
                    rt_timer_delete(g_page_scan_timer);
                    g_page_scan_timer = RT_NULL;
                }
                cls_incoming_clear("ACL up");
                cls_cancel_host_grace("ACL up");
                cls_retry_backoff_reset();
                /* v1.4.75: 主机主动发起 ACL 时控制器会上报对端 COD(如 Windows=0x2E4104,
                 * major=1 Computer)。按当前槽持久化，供下次设备重启 boot-first
                 * 判断“先监听等主机 page”还是“设备主动连”。出向 ACL 的 COD 是 0，
                 * 所以只信 dir=1 且 dev_cls!=0 的上报。 */
                if (acl && acl->acl_dir == 1 && acl->dev_cls != 0) {
                    uint8_t slot_now = bt_multi_get_slot();
                    uint8_t maj = (uint8_t)((acl->dev_cls >> 8) & 0x1F);
                    bt_slot_set_peer_cod(slot_now, acl->mac.addr, acl->dev_cls);
                    rt_kprintf("[CLS] learned peer COD=0x%06x major=%u on slot%u\n",
                               (unsigned)acl->dev_cls, (unsigned)maj, slot_now);
                }
                rt_kprintf("[HID] ACL connected: dir=%d (0=device-init, 1=phone-init)\n",
                    acl->acl_dir);
                g_cls_last_acl_dir = acl->acl_dir;
                g_cls_out_acl_up = (acl->acl_dir == 0) ? 1 : 0;
                slot_switch_wake_release();   /* v1.4.54: 经典已回连，释放切槽回连 PM 锁 */
                /* ACL 已起来、认证尚未开始前，再向 HCISM 推一次经典 linkkey，
                 * 防止前面 CTKD 阶段 add 请求丢失导致 KEYMISSING 被误拆对。 */
                {
                    bt_notify_device_base_info_t *d0 = (bt_notify_device_base_info_t *)msg->data;
                    if (d0) {
                        vk_hcism_repush_key(d0->mac.addr, "acl_up");
                        /* v1.4.87: v1.4.78~86 的显式 auth_req(0411) 只完成认证，
                         * 随后的 L2C 加密请求会被闭源 HCI_SM 以 evt11 短路、不发
                         * 0413(Set Connection Encryption)，远端等不到加密便以 0x05
                         * 拆链。这里改为直接向安全管理器请求加密(encrypt_req)，
                         * 让 SM 按 0411(认证)→0413(加密) 的完整状态机走完。 */
                        if (acl->acl_dir == 0 && g_cls_fast_hfp_session) {
                            cls_out_encrypt_schedule(d0->mac.addr, CLS_OUT_ENC_DELAY_MS);
                            rt_kprintf("[CLS] outbound ACL up -> HID/L2CAP security trigger deferred %ums\n",
                                       (unsigned)CLS_OUT_ENC_DELAY_MS);
                        }
                    }
                }
                /* ★★ 11-28 修"唤醒后蓝灯常闪 + 空中鼠标/滚轮不动"：
                 * 空中鼠标与编码器的启动挂在两处 —— BLE CONNECTED 与
                 * BT_NOTIFY_HID_PROFILE_CONNECTED。若睡眠前 HID 通道本来就开着，
                 * 唤醒后主机不会"重新打开"，该事件不再派发 ⇒ 两处都不触发 ⇒
                 * IMU 不产帧 ⇒ main.c 看门狗判停 ⇒ LED1 蓝闪（这就是用户看到的
                 * "鼠标有问题"指示灯），同时空中鼠标彻底不动。
                 * 经典 ACL 建起来即说明主机在，这里补一次启动
                 * （air_mouse_start / enc_start 内部幂等，BLE 已连时不会重复）。 */
                if (!g_hid_env.is_connected) {
                    extern void air_mouse_start(void);
                    extern void enc_start(void);
                    air_mouse_start();
                    enc_start();
                }
                /* ★ 1.3.61 ACL 建起来 = 经典侧可以发报了，**这里先把 ready 置位**
                 * （原来只挂在 HFP 连上，HFP 不通的 PC 会一直 NOT-READY）。
                 * ★ 1.3.11 配对并发建链优化：ACL 刚建立时**不再**由设备立刻
                 * hid_conn_req。实测（1.3.10 日志 203.6s ACL up -> 209.2s 本端
                 * probe -> 212.7s confirmation failed -> 213.9~215.1s 主机自己
                 * 打开 control/intr -> SDK 误判 repeated 把主机通道拆掉 ->
                 * 229s 才重探成功）：配对完成后 Windows 会先等加密/SDP 完成再
                 * 自己开 HID，设备抢跑发出的 outbound L2CAP 请求会和它撞车，
                 * 主机拒绝并重建，白折腾约 20s。
                 * 改为：ACL up 只置 ready，不主动踢；正常回连 Windows 不重开 HID
                 * 时由 HFP 连接事件（2537 行）兜底，或首次 hid_tx_gate() 真有
                 * 按键/鼠标数据要发时再踢。主机自己开通道则直接走 CONNECTED。 */
                {
                    extern void classic_hid_set_ready(unsigned char);
                    classic_hid_set_ready(1);
                    g_hid_reopen_done = 0;
                }
                /* ⚠️ 只记录"链路建立时刻"，**不能直接当作连上过**：
                 * 日志实证 `[HID] ACL connected` 每次都会出现，但 HFP/HID 紧接着失败
                 * （res:c / confirmation connect failed），几百毫秒就断。
                 * 若在这里标记 had_link，断连时就会重置 60 秒窗口 → 永远走不完。
                 * 改为记录时刻，断开时用"存活时长"判断是不是真的连上用过。 */
                g_cls_link_up_tick = rt_tick_get();
                /* 日志确认：设备发起 ACL(dir=0) 时手机会 role switch 让设备变 slave，
                 * 且手机拒绝设备 role switch 回 master 的请求(res=14 安全理由)。
                 * 设备作为 slave 在 active 模式下多耗 ~0.3mA（硬件特性）。
                 * 解决方案：避免设备发起 ACL——在 page scan 窗口等手机主动来连。
                 * ⚠️ 手机主动来连(dir=1) = 手机 BLE 初始化完成后的自发重连:
                 * 置 g_phone_acl_up → 设备所有主动连路径(mgr 线程/pscan 链)立即
                 * 短路, 防双连接并发导致认证混乱(实测日志 17: 手机来连 ACL 建立
                 * + RFCOMM 推进中, 设备 pscan 链又主动连 → granted 0 认证失败
                 * → 182s 后断开)。 */
                if (acl->acl_dir == 1) {
                    g_phone_acl_up = 1;
                    g_phone_acl_up_tick = rt_tick_get();
                    g_hfp_connect_dir = 1;   /* 手机抢先来连, HFP 将由手机建立 */
                    acl_up_watchdog_start();   /* 启动看门狗: ACL up 超时未建 HFP 则释放保护 */
                }
            }
            break;
        case BT_NOTIFY_COMMON_ACL_DISCONNECTED:  // ACL 链路断开
            {
                bt_notify_device_base_info_t *dev = (bt_notify_device_base_info_t *)msg->data;
                uint8_t out_auth_retry = 0;
                /* ⚠️ 认证类断开 = 手机侧密钥已变(重新配对/stale bond):
                 * 08-07 实测日志 e0-4c-23-99-87 重新配对时 auth_comp st22 →
                 * disc reason 0x22(LMP PDU Not Allowed)。此时手机正在重新配对,
                 * CTKD 派生会写入新 key(一次性事件) → 【绝不能立即删 key】——
                 * 删了设备侧永久没 key, 而 0x200000 下手机不来连 → HFP 永久
                 * 死锁(实测日志 13)。正确: 软标记 → pscan 链等 CTKD 派生新
                 * key(hfp_bt_key_valid)后自动恢复主动连。
                 * 连续 ≥3 次认证失败(手机 key 永久失效且不重配)才真删 key,
                 * 转等手机重新配对(用户重配 → CTKD 重新派生 → 恢复)。 */
                if (dev && (dev->res == 0x05 || dev->res == 0x06 || dev->res == 0x22)) {
                    /* v1.4.87: 蓝牙已连(BLE 在)且本轮是设备主动 page 建起的 ACL
                     * (dir=0) 后认证被拆：Windows 偶发拒绝本端驱动的认证/加密，
                     * linkkey 本身有效(主机入向 dir=1 用同一把 key 能连成功)。
                     * 不能当作 key 失效永久 park，否则主机不 page 时一直连不上。
                     * 保持关键不删，走 50% 监听→主动重试循环，连续超限才转 stale。 */
                    if (g_cls_last_acl_dir == 0 && g_hid_env.is_connected &&
                        hfp_peer_is_bonded(g_hid_env.peer_addr) &&
                        g_cls_out_auth_fail_cnt < CLS_OUT_AUTH_FAIL_MAX) {
                        g_cls_out_auth_fail_cnt++;
                        g_cls_last_acl_dir = 1;   /* 防止重复事件重复计数 */
                        out_auth_retry = 1;
                        rt_kprintf("[HID] outbound ACL auth-fail res=0x%02x (%u/%d), keep key -> listen+retry\n",
                                   dev->res, (unsigned)g_cls_out_auth_fail_cnt, CLS_OUT_AUTH_FAIL_MAX);
                    } else {
                        g_auth_fail_cnt++;
                        if (g_auth_fail_cnt >= 3) {
                            extern void bt_cm_delete_bonded_devs_and_linkkey(uint8_t *addr);
                            bt_cm_delete_bonded_devs_and_linkkey(dev->mac.addr);
                            g_stale_bond_cleared = 1;
                            g_hfp_failed_once = 0;
                            g_auth_fail_cnt = 0;
                            LOG_I("[HID] ACL auth-fail x3 reason=0x%02x, dropped bt key, wait phone re-pair", dev->res);
                        } else {
                            g_stale_bond_cleared = 1;   /* 等 CTKD 派生新 key 后自动恢复 */
                            g_hfp_failed_once = 1;
                            LOG_I("[HID] ACL auth-fail disc reason=0x%02x (keep bt key, wait CTKD renew)", dev->res);
                        }
                    }
                }
                /* 11-27 诊断：任何 reason 都打一行，便于对照
                 * 0x19(25)=远端终止(常伴随认证不通过) / 0x05,0x06,0x22=认证类 */
                if (dev)
                    rt_kprintf("[CLS BOND-DIAG] ACL down res=0x%02x(%u), auth_fail_cnt=%d\n",
                               dev->res, dev->res, g_auth_fail_cnt);
                g_phone_acl_up = 0;   /* 手机来连的 ACL 已断开(或设备主动连的断): 恢复主动连候选 */
                g_phone_acl_up_tick = 0;
                g_cls_out_acl_up = 0;
                cls_out_encrypt_cancel();
                acl_up_watchdog_stop();   /* ACL 断开, 看门狗无意义 */
                cls_incoming_clear("ACL down");
                hfp_incoming_clear("ACL down");   /* v1.4.88: 链路已断，不残留入向 HFP 守卫 */
                /* 注意：不要在这里清 hfp_connect_timer！ACL_DISCONNECTED 通常早于
                 * HFP_DISCONNECTED 到达，HFP 断开处理要靠该闩锁区分"本机连接尝试失败"
                 * 与"已连接后断开"并累计失败/排退避重试；在这里清掉会让失败重试链断掉
                 * (v1.4.70 实测 0x22 断开后不再重试，只能等主机 50s 后重新 page)。 */
                g_hfp_conn_phase = 0;
                if (out_auth_retry) {
                    cls_auth_fail_listen_start(dev->res);
                }
            }
            break;
        case BT_NOTIFY_COMMON_IO_CAPABILITY_IND:  // SSP IO capability 请求(仅配对确认宏开启时派发)
            {
                /* 无屏幕设备: 立即回复 NoInputNoOutput → 手机选 Just Works 自动配对,
                 * 避免 Numeric Comparison(需确认 6 位数字)卡死(08-07 实测 274s 超时)。 */
                uint8_t *mac = (uint8_t *)msg->data;   /* 6 字节 BD_ADDR */
                BTS2S_BD_ADDR bd;
                bt_addr_convert_to_bts((bd_addr_t *)mac, &bd);
                bt_io_capability_rsp(&bd, IO_CAPABILITY_NO_INPUT_NO_OUTPUT, 0, 1);
                LOG_I("[HID] SSP io-cap reply NoIO (Just Works pairing)");
            }
            break;
        case BT_NOTIFY_COMMON_USER_CONFIRM_IND:  // Numeric Comparison 数字确认
            {
                /* 兜底: 若仍走到数字确认(手机强制/时序), 无输入能力设备自动接受。
                 * Just Works 场景不应出现, 此为最后防线。 */
                bt_notify_pair_confirm_t *info = (bt_notify_pair_confirm_t *)msg->data;
                BTS2S_BD_ADDR bd;
                bt_addr_convert_to_bts((bd_addr_t *)info->mac.addr, &bd);
                extern void sc_user_cfm_rsp(BTS2S_BD_ADDR *bd, U8 confirm);
                sc_user_cfm_rsp(&bd, 1);
                LOG_I("[HID] auto-accept numeric pairing val=%u", (unsigned)info->num_val);
            }
            break;
        case BT_NOTIFY_COMMON_SCO_CONNECTED:    // SCO连接完成事件
            {
                LOG_I("[APP] HFP HF audio_connected");
                bt_notify_device_sco_info_t *sco_info = (bt_notify_device_sco_info_t *)msg->data;
                const char *codec = (sco_info->para.air_mode == 2) ? "CVSD(8k)" :
                                    (sco_info->para.air_mode == 3) ? "mSBC/WBS(Transparent)" : "other";
                LOG_I("[HFP] SCO connected, air_mode=%d (%s)", sco_info->para.air_mode, codec);
            g_sco_active = 1;   /* 标记通话中：RC 周期重校定时器跳过，避免扰动 LCPU/SCO */
            /* ★ 1.3.9 新语音开始 ⇒ 作废上一段遗留的"强拆 SCO"兜底，否则它会在
             * 3 秒后把这段刚建好的语音拆掉（实测就是这么断的）。 */
            if (g_vf_end_timer) rt_timer_stop(g_vf_end_timer);
            /* SCO 通话期间强制空中鼠标活跃: 通话前设备可能已空闲(陀螺关+LIGHT
             * 已释放), 若不恢复活跃, 通话中说话静止会被空闲状态机维持空闲 →
             * 关陀螺(鼠标移动停)+可进 DEEP(破坏 SCO 音频→麦克风无声).
             * air_mouse_start 内部 air_mouse_set_active(1), 活跃态保持 LIGHT
             * 锁, 通话中永不进空闲(见 main.c idle 判定 g_sco_active 门控).
             * 注意: 通话中 mouse_send_thread 已被 g_sco_active 抑制 HID 发包
             * (main.c 08-06 修改) —— 这里保持活跃仅为 ①防 DEEP ②陀螺热着,
             * 通话结束立即恢复跟手, 不产生 BLE 数据流抢占 SCO 射频. */
            air_mouse_start();
            /* 退出 sniff。频率完全交给 BT 协议栈的 PM_SCENARIO_AUDIO 管理——
             * 绝不在 SCO 事件里手动切频或重校准 RC（会打断 SDK 频率序列）。
             *
             * ⚠️ 通话中把 BLE 拉长到 40~80ms（sco_quiet，给 SCO 让射频）：
             * 早期实测 BLE 15ms 高频+活跃鼠标持续发包会与 SCO 上行时隙争抢
             * 射频 → SCO 发送被饿 → 上行 mSBC 缓冲满("msbc uplink full" 刷屏)
             * → 麦克风没声音。现在通话中已抑制鼠标发包(只剩空事件), 40~80ms
             * 间隔足够让射频且不饿 SCO; 语音结束后 BLE 参数协商收紧(1~5s)前
             * 鼠标仍有 12~25Hz, 无明显延迟感。SCO 断开后由 by_activity 恢复
             * 高频全速跟手。 */
            bt_addr_convert_to_bts((bd_addr_t *)g_hid_env.peer_addr, &g_sniff_bd);
            bt_exit_sniff_mode(&g_sniff_bd);
            ble_app_conn_param_sco_quiet();
            }
            break;
        case BT_NOTIFY_COMMON_SCO_DISCONNECTED: // SCO断开完成事件
            LOG_I("[APP] HFP HF audio_disconnected");
            LOG_I("[HFP] SCO disconnected, g_sco_active=0");
            /* ★ 先取旧值再清零(2026-10-12 死循环教训): 本事件有两个来源, 必须区分:
             *   ① 真实语音会话结束 —— g_sco_active 原为 1, 需要重新武装 eSCO 拆除;
             *   ② 我们自己拆"挂空 eSCO"引发的断开 —— 此时 g_sco_active 已是 0。
             * 曾无条件在此武装 ⇒ 拆 eSCO → << Audio disconnect → 本事件 → 再武装,
             * 自我喂养成死循环(实测每 ~22s 一轮、共 11 轮, 链路被反复顶成 Active)。 */
            uint8_t sco_was_active = g_sco_active;
            g_sco_active = 0;   /* 通话结束：允许 RC 周期重校定时器恢复 */
            g_sco_quiet_on = 0; /* 语音结束: 解除"sco_quiet 已切", 下次语音重新协商 */
            g_vf_active = 0;    /* SCO 断开, VF 会话必然结束 */
            g_vf_retry_left = 0;             /* 语音已结束, 停 BVRA=0 复查/拆 SCO 兜底 */
            if (g_vf_retry_timer) rt_timer_stop(g_vf_retry_timer);
            /* ★ 1.3.9 语音已结束，任何"3 秒后强拆 SCO"的兜底都必须作废。
             * 原来只停了 g_vf_retry_timer，**没停 g_vf_end_timer** —— 那一发会在
             * 3 秒后打到**下一段语音**上：实测日志里新 SCO 刚建好 0.4 秒就被
             * `[HFP] end-voice timeout -> force SCO disconnect` 强拆，
             * 用户看到的就是"刚开语音就被断、然后设备以为空闲就进待机"。 */
            if (g_vf_end_timer) rt_timer_stop(g_vf_end_timer);
            /* ⚠️ SCO 结束射频释放: 通话中 BLE 包被射频抢占(键盘 up/按钮可能
             * 滞留丢失, 补发也在通话中被跳过), 立即重发最后 HID 状态, 恢复
             * 对端一致性(PC 停止录音/按钮对齐)。抢在射频最空闲时刻执行。 */
            ble_hid_flush_pending();
            bt_addr_convert_to_bts((bd_addr_t *)g_hid_env.peer_addr, &g_sniff_bd);
            hfp_request_sniff_delayed(100);
            /* ★ 语音结束后重新武装一次"挂空 eSCO"拆除(2026-10-12 实测定案):
             * 语音结束时栈把 eSCO 从 0x7(音频中)退回 0x5
             * (日志 `HF device_sco_state new_sate 0x 5, old_state 0x 7`), 重新生成
             * 那条"挂空 eSCO"(栈在 HFP 建立时自动 open 的) —— 它占经典蓝牙时隙,
             * 使 BR/EDR 反复弹 Active/Sniff(电流 1.4↔3.0 横跳), 且 ACL 语音后要
             * **268~331 秒**才回得到 sniff(三版日志均复现)。
             * ⚠️ 必须用 sco_was_active 门控(见上方取值处): 拆除动作自身会引发一次
             * SCO_DISCONNECTED, 无条件武装会死循环 —— 已实测踩过。
             * 安全: 若 2.5s 内又开语音, 回调触发时 g_sco_active==1 会 SKIP, 不误拆通话 eSCO。 */
            if (sco_was_active)
                esco_idle_teardown_schedule();
            /* ★ 语音结束后恢复空闲 WFI 分频(2026-10-12 定案, 待机 +0.3mA 的根因):
             * `pm_scenario_start(AUDIO)` 把 DWCFGR.HDIV 设 1；而 `pm_scenario_stop(AUDIO)`
             * 在 SF32LB52X 上【固定设 12】(bf0_pm.c:3323)，并不恢复空闲值 60。
             * 二者写的是同一个寄存器字段(`bf0_hal_rcc.c:2509 SetDeepWFIDiv` → DWCFGR.HDIV),
             * 也正是 `apw dump` 打印的 HDIV ⇒ 语法/寄存器双向闭环。
             * 换算(据 main.c 自身注释): div 12 ≈ 20MHz、div 60 = 4MHz(base 240MHz)。
             * main.c 顶部原文"使 50ms 周期内 ~96% 空闲进 LIGHT(WFI 4MHz)" ⇒ 4MHz 才是设计空闲态。
             * ⇒ 语音后 HCPU 在 LIGHT/WFI 期间跑 20MHz 而非 4MHz(5 倍) ⇒ 实测待机 1.4-1.5 → 1.7-1.8mA。
             * 实测取证: 语音前 DWCFGR=0x0000903c(HDIV=60) → 语音后 0x0000900c(HDIV=12), 且复现。
             * ⚠️ `apw dump` 其余各项(3A/run_mode/FORCE_HP/codec/REFGEN/LPSYS_LDO)全干净,
             *    极易误判成 BT 侧问题(本工程已在这上面走过弯路)。
             * USB 在线时 main.c:104 有意持 12(CDC 时延敏感)，不可恢复；仅离线时恢复。
             * (拔线路径 main.c:122 已设 60，本条补的是"语音结束且 USB 一直离线"这条没人管的路径。) */
            ble_app_voice_end_pm_restore();
            /* 按当前活动状态恢复 BLE 参数: 活跃→tighten(7.5~15ms 跟手),
             * 空闲→relax(20~40ms 省电). 不能无条件 relax——活跃态鼠标被降
             * 到 25Hz 会掉帧(SDK 更新解决 SCO 共存后此问题凸显). */
            ble_app_conn_param_by_activity();
            /* 语音结束: 若 BLE 在语音中断开, 电脑刚结束语音最有空回连 → 恢复广播.
             * (2026-10-12: BLE 断开时已改为【立即】广播, 此处只是幂等补一次;
             *  原先的 sco_adv_defer_cancel 随延迟广播机制一并移除。)
             * BLE 未断时 wakeup_advertise 内部有 is_connected 保护, 无副作用. */
            if (!g_hid_env.is_connected) {
                LOG_I("[BLE] SCO ended, restore advertise for re-connect");
                ble_app_wakeup_advertise();
            }
            break;
        default: break;
        }
    }
    else if (msg->type == BT_NOTIFY_HID)
    {
        /* ★ 10-31 新增：主机真正把 HID 控制(PSM 0x11)+中断(0x13)通道开起来才会来这条。
         * SDK 只在【中断通道】建立/失败时才派发 PROFILE_CONNECTED/DISCONNECTED，
         * 所以这里置位就等于"键鼠真的能发了"。
         * ★ 1.3.60：只有链路类事件（CONNECTED/DISCONNECTED）才算"应答窗口里有回应"，
         *   用来区分「协议栈没理我们」（窗口静默 ⇒ 通道本来就在）和「真的建/断」。
         *   ⚠️ OPEN_COMPLETE / CLOSE_COMPLETE 是 HID 功能开关（bt_hid_open/close 的回执），
         *   与链路无关 —— 唤醒时我们正好会 close+open，如果把这两个也算应答，
         *   应答窗口就永远不静默，"通道本来就在"这条判据直接失效（踩过）。
         *   注意 SDK 的 conn_cfm 失败分支也会发 DISCONNECTED（res 非 0），
         *   那是"本次请求失败"，不是"通道刚刚断开"，日志里要能分清。 */
        switch (msg->event_id) {
        case BT_NOTIFY_HID_PROFILE_CONNECTED:
            {
                extern void classic_hid_set_linked(unsigned char);
                g_hid_probe_answered = 1;
                classic_hid_set_linked(1);
                g_hid_kick_tries = 0;
                g_hid_kick_pending = 0;
                g_hid_kick_warned = 0;
                g_hid_kick_last_tick = 0;
                g_hid_probe_armed = 0;
                g_hid_silent = 0;
                g_hid_inflight_waits = 0;
                /* ★ 10-31：手机只走经典蓝牙 ⇒ BLE 永远不连，而 IMU/编码器原先只在
                 * BLE CONNECTED 分支启动 ⇒ 手机端空中鼠标完全不可用（日志里连
                 * `[LSM] lsm_init` 都没有，按键只报 "HOLD ignored (still calibrating)"）。
                 * 这里补一条：BLE 没连、但经典 HID 通道已建 ⇒ 把鼠标链路拉起来。
                 * PC 路径(BLE 已连)完全不变，不会重复启动(air_mouse_start 内部有幂等判断)。 */
                if (!g_hid_env.is_connected) {
                    air_mouse_start();
                    enc_start();
                }
                /* ★ 12-17: 主机把经典 HID 通道也打开了，但 HFP 还没建 = Windows/PC
                 * 不会自己发 HFP SLC(只有 HID 而已)。此时 ACL 已在、加密已完成(经典
                 * bond 已入表)，直接释放 acl_up 守卫并唤醒 hfp_mgr 线程在现有 ACL 上
                 * 补连 HFP —— 不再等软定时器(实测 DEEP/空闲下软定时器可延迟 ~170s,
                 * 等到那时才发请求)。此时 ACL 已存在，不会再发起第二次 page。 */
                /* v1.4.71: 主机已成功打开经典 HID 通道（链路加密/认证都已通过），说明对端
                 * 接受当前 link key，之前可能因一次 0x22 认证失败置的 stale/failed 标志
                 * 必须清掉，否则 hfp_mgr 被挡在门外，HID 能用但 HFP 永远不补连
                 * (v1.4.70 实测: 主机 HID 打开后没有任何 HFP 请求)。 */
                if (cls_enabled() && !g_hfp_connected) {
                    if (g_stale_bond_cleared || g_hfp_failed_once) {
                        g_stale_bond_cleared = 0;
                        g_hfp_failed_once = 0;
                        g_auth_fail_cnt = 0;
                        hfp_connect_retry = 0;
                        rt_kprintf("[CLS] HID open proves link/key OK -> clear stale/failed flags\n");
                    }
                    /* v1.4.88: 主机已经先发起 HFP（HF_CONN_IND 已到），HID 打开事件
                     * 可能晚于 HF_CONN_IND 到达。此时绝不能再唤醒 mgr 补一次出向连接：
                     * 日志实证会得到 CONN_CFM state 2 res:13，并把 winner 误记成 device。 */
                    if (hfp_incoming_pending_active()) {
                        rt_kprintf("[HID] host opened HID, HFP incoming SLC in progress -> skip fallback connect\n");
                    } else {
                        if (g_phone_acl_up) {
                            g_phone_acl_up = 0;
                            g_phone_acl_up_tick = 0;
                            acl_up_watchdog_stop();
                        }
                        if (g_hfp_mgr_sem) {
                            rt_kprintf("[HID] host opened HID but HFP missing -> connect HFP over existing ACL\n");
                            rt_sem_release(g_hfp_mgr_sem);
                        }
                    }
                }
            }
            LOG_I("[CLS HID] host opened HID channels, keyboard/mouse ready");
            break;
        case BT_NOTIFY_HID_PROFILE_DISCONNECTED:
            {
                extern void classic_hid_set_linked(unsigned char);
                bt_notify_profile_state_info_t *pi = (bt_notify_profile_state_info_t *)msg->data;
                int res = pi ? (int)pi->res : 0;
                g_hid_probe_answered = 1;
                classic_hid_set_linked(0);
                g_hid_inflight_waits = 0;
                /* ★ 1.3.60 把 res 打出来 —— SDK 的 bt_hid_hdl_conn_cfm 失败分支
                 * 也会派发本事件（res≠0），那是"我们这次请求被主机拒了"，
                 * 而不是"通道刚刚断开"；两者的处理完全不同，日志必须能区分。 */
                rt_kprintf("[CLS HID] evt DISC res=%d (%s)\n", res,
                           res ? "connect attempt refused" : "channel closed");
                /* 经典链路断了且 BLE 也没连 ⇒ 宿主彻底没了，关 IMU/编码器省电。
                 * BLE 还连着时不动：那条链路的生命周期由 BLE 断开事件管。 */
                if (!g_hid_env.is_connected) {
                    air_mouse_stop();
                    enc_stop();
                }
            }
            LOG_I("[CLS HID] HID channels closed");
            break;
        default: break;   /* OPEN_COMPLETE / CLOSE_COMPLETE：HID 功能开关，与链路无关 */
        }
    }
    else if (msg->type == BT_NOTIFY_HFP_HF)
    {
        switch (msg->event_id) {
        case BT_NOTIFY_HF_PROFILE_CONNECTED:    // HFP免提配置文件连接完成事件
            LOG_I("[APP] HFP connected");
            /* ★ 10-31: 记下【经典链路对端地址】。手机只走经典蓝牙、BLE 从不连
             * （g_hid_env.peer_addr 恒为全 0），发鼠标报文时需要一个真实地址，
             * 否则 SDK 查不到连接、每帧回 "[U-L]hid is not connect"。
             * 这里的事件数据里就带着对端 MAC，是唯一可靠来源。 */
            {
                bt_notify_profile_state_info_t *pi = (bt_notify_profile_state_info_t *)msg->data;
                if (pi) {
                    memcpy(g_cls_peer_addr, pi->mac.addr, 6);
                    rt_kprintf("[CLS HID] peer = %02x:%02x:%02x:%02x:%02x:%02x\n",
                               g_cls_peer_addr[5], g_cls_peer_addr[4], g_cls_peer_addr[3],
                               g_cls_peer_addr[2], g_cls_peer_addr[1], g_cls_peer_addr[0]);
                }
            }
            { extern void classic_hid_set_ready(unsigned char); classic_hid_set_ready(1); }   /* 10-31: 经典 ACL 就绪 */
            /* ★ 10-31: ACL/HFP 通了不等于 HID 通了 —— Windows 重启后不会自己
             * 重开 HID 通道(详见 hid_kick_fire 上方注释)。这里主动踢一次，
             * 主机 600ms 内没反应就按 1.5s 间隔重试，最多 4 次。 */
            /* ★ 1.3.60：ACL 刚建起来 = 一次全新的会面，探针状态从零开始。 */
            g_hid_kick_tries = 0;
            g_hid_kick_warned = 0;
            g_hid_kick_last_tick = 0;
            g_hid_probe_armed = 0;
            g_hid_probe_answered = 0;
            g_hid_silent = 0;
            g_hid_inflight_waits = 0;
            /* ★ 11-23: ACL 已经建起来 = 主机就在那儿，之前"60 秒窗口用尽、放弃重连"
             * 的判据已经不成立。必须在这里解除 giveup，否则 kick 会被永久挡住
             * （只有按键能清），表现就是"链路连着但 HID 通道永远不重建"。 */
            if (g_cls_giveup) {
                g_cls_giveup = 0;
                rt_kprintf("[CLS HID] giveup cleared (ACL is up, host reachable)\n");
            }
            bt_classic_hid_kick_connect();
            hid_link_sync_start();     /* 11-10: 起 HID 标志自愈校正 */
            g_hfp_connected = 1;
            /* 三设备切换指示: HFP 建立成功, 熄灭模式指示(青闪结束) */
            extern void bt_multi_on_hfp_state(uint8_t hfp_on);
            bt_multi_on_hfp_state(1);
            /* ⚠️ 三设备切换: 配对窗口内 BR/EDR 连接成功(HFP) = 手机等走经典蓝牙的
             * 新设备配对完成 —— 记录地址、结束配对窗口, 广播转白名单模式,
             * 停止蓝牙1/2 的 BLE 反复抢连刷屏(它们被白名单控制器级拒绝)。 */
            if (bt_multi_is_pairing_window()) {
                bt_notify_profile_state_info_t *pinfo = (bt_notify_profile_state_info_t *)msg->data;
                if (pinfo) {
                    bt_multi_on_br_paired(pinfo->mac.addr);
                    if (g_adv_active) {   /* 配对窗口结束, 刷新广播启用白名单 */
                        app_ble_stop_advertising();
                        ble_app_advertising_start();
                    }
                }
            }
            /* v1.4.62: HFP 建链成功 = 本次使用的经典 key 已被对端认可；把它按当前槽
             * 存档（覆盖/补齐经典配对路径，经典-only 手机不经过 CTKD 回调也能采集到）。 */
            if (g_cls_peer_addr[0] | g_cls_peer_addr[1] | g_cls_peer_addr[2] |
                g_cls_peer_addr[3] | g_cls_peer_addr[4] | g_cls_peer_addr[5]) {
                vk_capture_cls_key_from_sc(bt_multi_get_slot(), g_cls_peer_addr, "hfp connected");
            }
            {
                rt_tick_t now = rt_tick_get();
                /* g_ble_conn_tick==0: 本轮 HFP 先于 BLE 建链(经典优先)，没有“BLE->HFP”
                 * 可算；以前会拿开机时长当结果打出来（如第一份日志的 4817ms）。 */
                if (g_ble_conn_tick)
                    LOG_I("[HID] HFP connected, total BLE->HFP %lums, winner=%s",
                          (unsigned long)((now - g_ble_conn_tick) * 1000UL / RT_TICK_PER_SECOND),
                          g_hfp_connect_dir ? "phone" : "device");
                else
                    LOG_I("[HID] HFP connected (BLE not connected, classic-first), winner=%s",
                          g_hfp_connect_dir ? "phone" : "device");
            }
            g_phone_acl_up = 0;   /* 已连上, 不再需要保护(后续断开按正常路径) */
            g_phone_acl_up_tick = 0;
            hfp_incoming_clear("HFP up");   /* v1.4.88: 入向 SLC 已完成 */
            /* v1.4.69: HFP 已通 = 本轮经典回连完成：清入向守卫/主机宽限/退避，
             * 并把重连窗口内临时抬高的 BLE supervision timeout 恢复为正常策略。 */
            g_cls_fail_listen_until = 0;
            cls_incoming_clear("HFP up");
            cls_cancel_host_grace("HFP up");
            g_cls_fast_hfp_session = 0;   /* 本轮快速补 HFP 会话完成 */
            g_cls_out_auth_fail_cnt = 0;  /* v1.4.87: HFP 已通, 出向认证重试预算清零 */
            cls_set_short_page_timeout(0);
            cls_retry_backoff_reset();
            g_hfp_conn_phase = 0;
            {
                extern void ble_app_conn_param_restore_after_cls_reconnect(void);
                ble_app_conn_param_restore_after_cls_reconnect();
            }
            /* 连接成功: 复位 stale-bond 等待与失败标记(缺陷4)。若曾因认证失败置位,
             * 连接既已建立说明密钥已就绪, 无需再等手机重配。 */
            g_stale_bond_cleared = 0;
            g_hfp_failed_once = 0;
            acl_up_watchdog_stop();   /* HFP 已连, 停 ACL up 看门狗 */
            hfp_connect_retry = 0;   /* 连接成功，重置重试计数，下次断连从头来 */
            page_scan_window_stop();  /* HFP 已连上，不再需要被 page：关 page scan 省 ~0.4mA */
            /* 延迟 2s 请求 sniff：HFP 连上后还有 AT 命令交互（BRSF/CIND/CIEV 等），
             * 立即请求会被 AT 通信打断。等 AT 交互完成后再请求 sniff，
             * 确保链路进入低占空比模式（若有 SCO 则 sniff 可能不生效）。 */
            hfp_request_sniff_delayed(2000);
            /* 防御: HFP 连上无通话, 2.5s 后拆掉空闲 eSCO(见 esco_idle_teardown_cb),
             * 让 BR/EDR 稳定进 Sniff(消除 Active/Sniff 横跳). 排在 sniff 请求(2s)
             * 之后, 确保先请求 sniff 再拆 eSCO, 避免 eSCO 残留阻挡 sniff 生效. */
            esco_idle_teardown_schedule();
            break;
        case BT_NOTIFY_HF_PROFILE_DISCONNECTED: // HFP免提配置文件断开完成事件
            LOG_I("[APP] HFP disconnected");
            hfp_incoming_clear("HFP down");   /* v1.4.88: 入向 SLC 失败/取消，释放守卫 */
            /* v1.4.69: 经典掉线时如果 BLE 也刚掉(5s 内，电脑蓝牙关闭/重启的典型
             * 时序：BLE 先 reason 0x15/0x08 断开，随后 HFP 跟着断)，打上"主机蓝牙
             * 重启"签名。下次 BLE CONNECTED 会给主机 25s 主动 page 监听窗口
             * (Windows 短关约 6s、长关实测约 22s 才来 page)。 */
            if (cls_enabled() && !g_slot_switching && !g_hid_env.is_connected &&
                g_cls_ble_lost_tick &&
                (rt_tick_get() - g_cls_ble_lost_tick) <= rt_tick_from_millisecond(CLS_HOST_PAIR_LOSS_MS)) {
                g_cls_host_loss_sig = 1;
                g_cls_host_loss_tick = rt_tick_get();
                rt_kprintf("[CLS] BLE+classic lost together (%ums) -> host-restart signature\n",
                           (unsigned)((rt_tick_get() - g_cls_ble_lost_tick) * 1000UL / RT_TICK_PER_SECOND));
            }
            g_hfp_conn_phase = 0;
            /* ★ 10-31: 经典链路断 ⇒ 排一次"仅经典"的主动回连（3s 后）。
             * 手机场景 BLE 不会连，原来没有任何重连触发点 ⇒ 只能人手点。 */
            g_cls_conn_tries = 0;
            {
                /* 只有链路**稳定存活超过 3 秒**才算"真的连上用过"⇒ 次数清零重新给 20 次。
                 * 建链失败那种 100~500ms 就断的，**不动计数**，让它自然用满。 */
                rt_tick_t up = (g_cls_link_up_tick && rt_tick_get() > g_cls_link_up_tick)
                             ? (rt_tick_get() - g_cls_link_up_tick) : 0;
                if (up > rt_tick_from_millisecond(3000)) {
                    g_cls_attempts = 0;
                    g_cls_giveup = 0;
                    rt_kprintf("[CLS] real link lost (%ums), attempt counter reset\n", (unsigned)up);
                }
                g_cls_link_up_tick = 0;
            }
            if (!cls_fail_listen_active())
                bt_cls_autoconn_kick(3000);   /* v1.4.87: 出向认证失败已在 50% 监听窗口内，交给 pscan 链统一重试，避免双发 page */
            { extern void classic_hid_set_ready(unsigned char); classic_hid_set_ready(0); }   /* 10-31: 经典 ACL 断开 */
            if (g_hid_sync_timer) rt_timer_stop(g_hid_sync_timer);   /* 11-10: 停 HID 标志校正 */
            /* ACL 断了 HID 通道必然也没了；复位踢连接的状态机，下次连上重新来 */
            {
                extern void classic_hid_set_linked(unsigned char);
                classic_hid_set_linked(0);
                g_hid_kick_tries = 0;
                g_hid_kick_pending = 0;
                g_hid_probe_armed = 0;
                g_hid_probe_answered = 0;
                g_hid_silent = 0;
                if (g_hid_kick_timer) rt_timer_stop(g_hid_kick_timer);
            }
            /* ⚠️ 区分【连接尝试失败】与【已连接后断开】(08-07 死循环定案)：
             * 连接失败时 SDK 同样发本事件, 但 g_hfp_connected==0(从未成功)。
             * 实测日志: 设备主动连 → 手机拒(res 0x0C Limited Resources 或
             * 认证类) → CONN_CFM res≠0 → 本事件; 而 start_connecting 同步返回
             * 0 使 hfp_connect_timer_cb 的 retry 永不累计, 原代码此处又每次
             * 归零 → 每 ~25s 死循环主动连(attempt 恒 0, 骚扰手机+白耗电)。
             * 改为: 连接失败要累计, 达上限清 stale bonded 转 page scan 等
             * 手机重新配对, 停止骚扰性重连。 */
            {
                uint8_t was_connected = g_hfp_connected;
                uint8_t sco_was_active = g_sco_active;   /* 语音中 HFP 断 = 语音结束(08-26) */
                g_hfp_connected = 0;
                g_vf_active = 0;   /* HFP 断开, VF 会话必然结束 */
                /* ⚠️ SCO 依附经典蓝牙 ACL：HFP 断开则通话必已结束。SCO_DISCONNECTED
                 * 事件在 ACL 直接断开时可能不单独派发（栈实现/时序竞争），漏清会让
                 * g_sco_active 永久卡 1 → 鼠标发送被永久抑制(光标不动) + C1 结束语音
                 * 无效 —— "偶发鼠标失灵/通话结束不了"的根因之一(08-06 定案)。
                 * 必须在此兜底清理，并停掉 BVRA=0 复查/拆 SCO 定时器。 */
                g_sco_active = 0;
                g_vf_retry_left = 0;
                if (g_vf_retry_timer) rt_timer_stop(g_vf_retry_timer);
                if (g_esco_idle_timer) rt_timer_stop(g_esco_idle_timer);
                /* 语音中 HFP 断开(无 SCO_DISCONNECTED 派发的兜底路径): 必须恢复
                 * BLE 参数(by_activity→tighten) —— SCO_DISCONNECTED 未派发时若
                 * 不恢复, BLE 会一直停在 sco_quiet 的 40~80ms, 鼠标丢帧卡顿,
                 * 直到空闲 relax/拿起 tighten 才间接修复("语音结束后一卡一卡,
                 * 静放一会才正常"的根因, 08-26)。发送节拍由 main.c 按
                 * g_ble_cur_interval 自适应, 此处无需另行通知。 */
                if (sco_was_active) {
                    /* 与 SCO_DISCONNECTED 路径同一收尾: 语音结束恢复空闲 WFI 分频。
                     * 通话中 HFP 直接掉线时 SCO_DISCONNECTED 可能不派发, 需在此兜底,
                     * 否则 pm_scenario_stop 留在 HDIV=12 无人恢复。 */
                    ble_app_voice_end_pm_restore();
                    ble_app_conn_param_by_activity();
                }
                /* HFP/SCO 断开兜底(08-26): SCO 依附经典 ACL, HFP 断开则通话必
                 * 已结束 —— 若语音中 BLE 断开, 现在恢复(电脑有空回连).
                 * 与 SCO_DISCONNECTED 路径二选一, 谁先到谁恢复. */
                if (!g_hid_env.is_connected) {
                    LOG_I("[BLE] HFP down, restore advertise for re-connect");
                    ble_app_wakeup_advertise();
                }
                if (!was_connected && hfp_connect_timer) {
                    /* 本机发起的连接尝试被拒(从没成功过): 累计失败 */
                    hfp_connect_retry++;
                    g_hfp_failed_once = 1;   /* 失败标记: 下次窗口立即重试, 不等手机 */
                    /* ⚠️ 09-16 整改(用户实测: 待机唤醒后经典蓝牙"难连", 但【没动主机、只重启
                     * 设备就好了】)。原实现**首次失败就立刻从 BLE LTK 重派生经典 key 并写回**,
                     * 这是破坏性的: 双模主机(PC/Windows)的经典 key 常与 BLE LTK【不同源】(经典与
                     * BLE 分开配对), 那个派生值对端必然不认, 却把设备侧【原本可用/可用于回退的
                     * 原 key 覆盖成错的】→ 从此一直连不上, 只有重启设备(从 flash 重载原 key)才恢复。
                     * 这正是"重启就好"的原因。
                     * 现策略(不破坏设备侧 key):
                     *   ① 设备侧【没有】经典 key → 才从 BLE LTK 派生补齐(保留"key 自愈"初衷);
                     *   ② 有 key 却连不上       → 只做普通有界重试, **绝不覆盖 key**;
                     *   ③ 普通重试也用尽       → 转 g_stale_bond_cleared 等主机(pscan 听候),
                     *      设备侧 key 保持不动 —— 主机重配 / BLE 重连 / 重启设备 都能恢复。 */
                    if (!hfp_bt_key_valid()) {
                        if (g_hfp_rederive_cnt < HFP_REDERIVE_MAX) {
                            g_hfp_rederive_cnt++;
                            hfp_rederive_classic_key();
                            hfp_retry_schedule_delayed(HFP_REDERIVE_DELAY_MS);
                            rt_kprintf("[BLE HID] HFP failed & no bt key, re-derive from LTK (%d/%d), retry in %dms\n",
                                       g_hfp_rederive_cnt, HFP_REDERIVE_MAX, HFP_REDERIVE_DELAY_MS);
                        } else {
                            hfp_connect_retry = 0;
                            g_stale_bond_cleared = 1;
                            g_hfp_failed_once = 0;
                            rt_kprintf("[BLE HID] HFP failed x%d, still no bt key, keep bond, wait host\n",
                                       HFP_REDERIVE_MAX);
                            if (g_hid_env.is_connected) {
                                vk_set_scan_mode(0, 1);
                                uint8_t bonded = hfp_peer_is_bonded(g_hid_env.peer_addr);
                                page_scan_window_start(bonded ? 1500 : 800);
                            }
                        }
                    } else if (hfp_connect_retry < HFP_CONNECT_RETRY_MAX) {
                        /* 有 key: 普通有界重试, 期间【绝不重派生/覆盖经典 key】 */
                        hfp_retry_schedule();
                        rt_kprintf("[BLE HID] HFP conn failed (bt key present, kept), retry %d/%d\n",
                                   hfp_connect_retry, HFP_CONNECT_RETRY_MAX);
                    } else {
                        /* 有 key 但多次连不上: 转"等主机重配", 不再自动主动连。
                         * 关键: 设备侧 key 保持原值不被破坏 —— 重启设备/主机重配后即可恢复。 */
                        hfp_connect_retry = 0;
                        g_stale_bond_cleared = 1;
                        g_hfp_failed_once = 0;
                        rt_kprintf("[BLE HID] HFP failed x%d (bt key kept, not overwritten), wait host re-pair\n",
                                   HFP_CONNECT_RETRY_MAX);
                        if (g_hid_env.is_connected) {
                            vk_set_scan_mode(0, 1);
                            uint8_t bonded = hfp_peer_is_bonded(g_hid_env.peer_addr);
                            page_scan_window_start(bonded ? 1500 : 800);
                        }
                    }
                } else {
                    hfp_connect_retry = 0;   /* 已连接后正常断开: 下次回连从头计 */
                }
                hfp_connect_timer = 0;
                /* 三设备切换指示: HFP 断开但 BLE 仍在 → 恢复青色闪烁(等 HFP 重建);
                 * BLE 也断开时由 on_disconnected → start_indication 恢复蓝闪。 */
                extern void bt_multi_on_hfp_state(uint8_t hfp_on);
                bt_multi_on_hfp_state(0);
                if (g_hid_env.is_connected && !g_hfp_rederive_cnt && !cls_fail_listen_active()) {
                    vk_set_scan_mode(0, 1);
                    uint8_t bonded = hfp_peer_is_bonded(g_hid_env.peer_addr);
                    /* HFP 掉线但 BLE 仍在：短窗口等 PC 重连，超时设备主动发起兜底。
                     * 原 10s/3s 过长，改为 1.5s/0.8s（同 BLE 连接策略）。
                     * ⚠️ 重派生重试路径(g_hfp_rederive_cnt>0)不开 page scan,
                     * 避免干扰延迟重试的主动连。
                     * v1.4.87: outbound auth-fail 已启动 50% 交织监听窗口时不要
                     * 用 1.5s 低占空比窗口把它覆盖掉。 */
                    page_scan_window_start(bonded ? 1500 : 800);
                }
            }
            break;
        case BT_NOTIFY_HF_INCOMING_CONNECT_IND: {  /* v1.4.88: 主机发起 HFP SLC */
            g_hfp_incoming_pending = 1;
            g_hfp_incoming_tick = rt_tick_get();
            g_hfp_connect_dir = 1;   /* 本次 HFP 由主机发起 */
            /* 取消可能残留的出向重试定时器/闩锁，避免同一 ACL 上并发补连 */
            hfp_connect_timer = 0;
            g_hfp_conn_phase = 0;
            if (g_hid_env.hfp_timer) rt_timer_stop(g_hid_env.hfp_timer);
            /* 主机既然已开始建 HFP，ACL 看门狗和 acl_up 守卫就不需要了，
             * 后续由 HFP 完成/断开事件收尾；期间由 incoming 守卫挡住所有补连。 */
            g_phone_acl_up = 0;
            g_phone_acl_up_tick = 0;
            acl_up_watchdog_stop();
            rt_kprintf("[HFP] incoming SLC started (host initiated) -> suppress outbound connect\n");
            break;
        }
        case BT_NOTIFY_HF_VOICE_RECOG_CAP_UPDATE: {  /* v1.4.88: BRSF 能力上报(不是 VF active) */
            uint8_t cap = (msg->data_len >= 1 && msg->data) ? msg->data[0] : 0;
            LOG_I("[HFP] AG VR capability=%u (BRSF, not active)", (unsigned)cap);
            break;
        }
        case BT_NOTIFY_HF_VOICE_RECOG_STATUS_CHANGE: {  /* 手机(AG)通知 VF 状态(AT+BVRA 指示) */
            bt_notify_ag_at_arg_t *info = (bt_notify_ag_at_arg_t *)msg->data;
            if (info && info->payload_len >= 1) {
                g_vf_active = (info->payload[0] != 0);
                g_vf_active_tick = g_vf_active ? rt_tick_get() : 0;   /* 1.3.17 记录置位时刻 */
                LOG_I("[HFP] VF %s", g_vf_active ? "active" : "inactive");
                /* ★ 2026-10-12: VF 变 active = 语音真的开始了 ⇒ 【立即】给 SCO 让路。
                 * 实测: sco_quiet 原先只在 SCO_CONNECTED 才请求, 而"VF active → SCO 建好"
                 * 隔了 8.5s、参数协商生效又 4.6s ⇒ 语音开头 ~13s BLE 一直跑 37.5ms 抢射频
                 * ⇒ SCO 上行被饿 ⇒ `msbc uplink full` 刷屏 ⇒ **麦克风没声音**(实测症状)。
                 * 用 VF active(而不是"按下 C1")作触发点: 前者只在真正进入语音时才来, 不会
                 * 像 08-26 那版"C1 按下预切"那样误伤鼠标(main.c:2612 记载已撤)。 */
                if (g_vf_active) {
                    /* ★★★ 11-28 实测修正：**不能在这里立刻发 BLE 参数更新**。
                     * 崩溃现场：经典 ACL 刚建立、HFP SLC 正在协商（RFC_MUX/RFC_DLC
                     * 状态机还在跑），此时 AG 发来 801c(VF) 指示 → 这里立刻调
                     * sco_quiet() 发 BLE 参数协商 → 控制器同时处理两套栈的 HCI →
                     * 状态被踩，pc 落到无符号地址(0x11c8d866) → UNDEFINSTR。
                     * 处理：推迟 800ms 再协商。VF active 到真正 SCO 建好还有 8.5s
                     * （见下方旧注释实测数据），800ms 完全来得及让路，不影响麦克风。 */
                    extern void ble_app_conn_param_sco_quiet_delayed(uint32_t ms);
                    ble_app_conn_param_sco_quiet_delayed(800);
                } else
                    g_sco_quiet_on = 0;   /* 本次语音结束, 允许下次重新协商 */
            }
            break;
        }
        default: break;
        }
    }
    return 0;
}

static void bt_hid_service_thread_entry(void *param) {
    bt_app_notify_data_t *msg;
    while (1) {
        rt_err_t ret = rt_mq_recv(g_bt_hid_service_queue, &msg, sizeof(msg), RT_WAITING_FOREVER);
        RT_ASSERT(RT_EOK == ret);
        bt_hid_service_notify_event_handle(msg);
        if (msg) rt_free(msg);
    }
}

static rt_err_t hid_service_therad_init(void) {
    g_bt_hid_service_queue = rt_mq_create("bt_hid_q", sizeof(void *), 30, RT_IPC_FLAG_FIFO);
    RT_ASSERT(g_bt_hid_service_queue);
    rt_err_t err = rt_thread_init(&g_bt_hid_service_thread, "bt_hid_svc", bt_hid_service_thread_entry, RT_NULL, bt_hid_service_thread_stack, sizeof(bt_hid_service_thread_stack), RT_THREAD_PRIORITY_MIDDLE, 4);
    RT_ASSERT(RT_EOK == err);
    rt_thread_startup(&g_bt_hid_service_thread);
    return RT_EOK;
}

/* 覆盖 SDK weak 函数: sibles_advertising_init() 会用本函数返回值强制覆盖
 * para->adv_data.disc_mode(bf0_sibles_advertising.c:208-209), 而 compose 只在
 * disc_mode == CUSTOMIZE 时才把 flags 拼进广播 PDU。
 * 必须返回 CUSTOMIZE(而非 GEN_DISC), 否则 flags=0x02|0x08 被丢弃,
 * Windows 收不到 0x08(LE/BR-EDR 同地址) → BLE 被当独立设备 → 扫到2个同名设备。
 * 可发现性由 flags 里的 0x02(General Discoverable) 表达, 不受影响。 */
/* 广播发现模式: 普通连接广播需要 CUSTOMIZE 才能带上 flags(0x02|0x08/0x04);
 * 定向广播没有 adv_data，GAPM create 对 DIRECTED + CUSTOMIZE 返回 0x40
 * (Create advertising failed!/INVALID_PARAM)，必须按 SDK 默认走 NON_DISC。 */
static uint8_t g_adv_disc_mode = GAPM_ADV_MODE_CUSTOMIZE;
uint8_t sibles_advertising_disc_mode_get(void) { return g_adv_disc_mode; }

SIBLES_ADVERTISING_CONTEXT_DECLAR(g_app_advertising_context);

/* 广播期间持有的 PM LIGHT 锁：DEEP 下 BLE/GPIO1 不可靠唤醒，故广播(可被手机发现/
 * 连接)期间保持在 LIGHT(而非 DEEP)，确保可连接 + 按键经 GPIO1 生效；停广播才释放
 * 进 DEEP。与 air_mouse 连接态持有的 LIGHT 互不冲突(PM 引用计数)。 */
static uint8_t g_adv_pm_held = 0;
/* 09-13 连接态待机: 主动断 BLE 时抑制断开事件里的"自动重广播"。
 * (声明提前到广播事件处理之前，定向广播超时判断也会读它) */
static volatile uint8_t g_standby_teardown = 0;

/* 12-23: 运行中切槽后 BLE 优先定向广播。
 * 仅对当前槽已绑定的 BLE 主机发 ADV_DIRECT_IND 3 秒，未回连再删活动并回退
 * 白名单普通广播；定向广播不能被发现，所以配对/空槽/无 BLE bond 时直接走普通广播。 */
#define ADV_DIRECT_WINDOW_MS    1280
#define ADV_DIRECT_ROUND_MS     1280   /* 控制器单轮定向广播 duration 上限 1.28s */
#define ADV_DIRECT_DURATION     (ADV_DIRECT_ROUND_MS / 10)  /* 单位 10ms, 128=1.28s */
#define ADV_DIRECT_ROUNDS       1      /* 仅试 1 轮定向：手机约 0.5s 能连上；不响应定向的主机随后快速回退白名单 */
#define ADV_DIRECT_INTERVAL     0x28   /* 25ms (>20ms 下限, 0x28*0.625ms), 低占空比定向广播 */
static uint8_t g_adv_ctx_mode = 0;         /* 0=普通连接广播 1=定向广播 */
/* 12-24 v1.4.50: 运行中切槽后是否用 RPA(GAPM_GEN_RSLV_ADDR) 广播。
 * 开机保持 public 地址（保证 Windows 双模合并/CTKD 经典连通）；
 * 运行中切槽后各槽用本槽 IRK 生成 RPA，已配对主机用保存的 IRK 解析，
 * 从而无需重启即可回连目标槽。 */
static uint8_t g_adv_use_rpa = 0;
/* v1.4.53: 运行中切槽时的当前本机 IRK 覆盖（供 SDK ble_get_local_irk() 读取）。
 * 实测 sifli_nvds_write_tag_value() 运行中写入后，sifli_nvds_read_tag_value()
 * 仍读回开机槽的旧 IRK（is_flush=0 / 异步写），导致连接匹配 bond 仍按开机槽 IRK，
 * 选到别的槽(手机)条目，PC 加密阶段断开。这里同时给 SDK 提供同步覆盖。 */
ble_gap_sec_key_t g_vk_runtime_local_irk;
uint8_t g_vk_runtime_local_irk_valid = 0;
static uint8_t g_adv_direct_rounds_left = 0;
static rt_tick_t g_adv_direct_deadline = 0;   /* 定向广播窗口截止 tick，防止控制器单轮超时较长时一直定向 */
static ble_gap_addr_t g_adv_direct_peer;
static uint8_t g_adv_manual_stop = 0;
static uint8_t g_adv_rebuild_pending = 0;
static uint8_t g_adv_rebuild_directed = 0;
static rt_timer_t g_adv_rebuild_timer = RT_NULL;
static struct rt_timer g_adv_direct_tmr;
static uint8_t g_adv_direct_tmr_inited = 0;
static void ble_app_advertising_start_ex(uint8_t prefer_directed);
static void adv_delete_and_start(uint8_t prefer_directed);
static void adv_delete_and_start_ex(uint8_t prefer_directed, uint8_t force_hw_delete);
static void adv_directed_next_or_fallback(uint8_t force_hw_delete);
static void adv_rebuild_timeout_cb(void *param);
static void adv_direct_timeout_cb(void *param);
static void adv_direct_timer_arm(uint32_t ms);
static void adv_direct_timer_stop(void);

void app_ble_stop_advertising(void) {
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) { g_adv_active = 0; return; } }
    uint8_t ret = sibles_advertising_stop(g_app_advertising_context);
    if (ret == SIBLES_ADV_NO_ERR)
        g_adv_manual_stop = 1;   /* 主动停广播: 定向广播停止后不要自动回退重启 */
    g_adv_active = 0;
    if (g_adv_pm_held) {                 /* 停广播即释放 LIGHT，允许进 DEEP 真省电 */
        rt_pm_release(PM_SLEEP_MODE_LIGHT);
        g_adv_pm_held = 0;
    }
    rt_kprintf("[HID] BLE advertising stopped (ret=%d)\n", ret);
}

/* ===== 断连后广播宽限窗口 =====
 * 断连后保持广播 N 秒作为"回连窗口"：BLE 外设的回连由手机(主设备)发起，
 * 只要设备仍在广播且手机已配对(bonded)，手机会静默自动回连、无需用户操作。
 * 窗口内回连成功 → CONNECTED 事件停计时器；
 * 窗口超时仍未回连 → 停广播 → 进深睡(真省电)；
 * 任意按键 → 重启广播并重开窗口(强制可被发现的兜底路径)。 */
#define ADV_GRACE_WINDOW_MS 60000
#define ADV_BOOT_GRACE_WINDOW_MS 60000   /* 上电首次广播宽限窗口：60s（与 power.c 深睡等待对齐）*/
static rt_timer_t g_adv_grace_timer = RT_NULL;

static void adv_grace_timeout_cb(void *param)
{
    if (g_hid_env.is_connected) return;   /* 已回连，无需停 */
    app_ble_stop_advertising();
    /* ★★★ 1.3.71 关键补充：**经典蓝牙也必须关掉**，否则"深睡"是假的。
     * 现场（用户）：待机后电脑一开机，设备就自己醒（日志 `[pm]WSR:0x80` →
     * `link connected ... Incoming:1 hdl 128 res 0`）。用户判断"明显是有蓝牙没关"，完全正确。
     * 根因：这条路径原来只调 app_ble_stop_advertising()（BLE 广播），**没有动经典的
     * page/inquiry scan**（此时 scan_mode 仍是 3）。于是控制器继续监听寻呼，
     * 主机一开机就能把我们连上 —— 既把 HCPU 从 DEEP 里拽起来，又因为 BT 栈处于
     * close_process 状态，CM 收到 ACL 完成事件后直接 dealloc+关闭、**不派发
     * ACL_CONNECTED**（bt_connection_manager.c:1065）⇒ 连了也白连。
     * ⇒ 宽限窗口到期 = 已放弃回连，就该真休眠：扫描全关，只留按键唤醒。
     * 用户按键时 ble_app_wakeup_advertise() 会重新打开 page scan 并广播。 */
    { extern int ble_app_classic_scan_off(void); (void)ble_app_classic_scan_off(); }
    /* 三设备切换: 进深睡前熄灭槽位指示, 避免深睡下 LED 残留点亮 */
    extern void bt_multi_led_stop_all(void);
    bt_multi_led_stop_all();
    power_bt_indicator_sleep();   /* 灭蓝灯 + 停闪烁 + 电池监控降频，释放唤醒源进深睡 */
    rt_kprintf("[HID] adv grace window expired -> stop adv + classic scan, deep sleep\n");
}

/* 开/重开广播宽限窗口。window_ticks 为窗口时长（tick）：
 * 断连/按键唤醒用 ADV_GRACE_WINDOW_MS(60s)，上电首次用 ADV_BOOT_GRACE_WINDOW_MS(60s)。
 * 重建定时器以设置新周期（RT-Thread 定时器周期在创建时固定，故先删除再建）。*/
static void adv_grace_start(rt_tick_t window_ticks)
{
    if (g_adv_grace_timer) {
        rt_timer_stop(g_adv_grace_timer);
        rt_timer_delete(g_adv_grace_timer);   /* 释放旧定时器，避免不同周期叠加 */
        g_adv_grace_timer = RT_NULL;
    }
    g_adv_grace_timer = rt_timer_create("adv_grace", adv_grace_timeout_cb, RT_NULL,
        window_ticks,
        RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    if (g_adv_grace_timer) {
        rt_timer_start(g_adv_grace_timer);
    }
}

static void adv_grace_stop(void)
{
    if (g_adv_grace_timer) rt_timer_stop(g_adv_grace_timer);
}

static uint8_t ble_app_advertising_event(uint8_t event, void *context, void *data)
{
    switch (event) {
    case SIBLES_ADV_EVT_ADV_STARTED:    // 广播启动完成事件
        {
            sibles_adv_evt_startted_t *evt = (sibles_adv_evt_startted_t *)data; 
            LOG_I("[HID] ADV started, result=%d, mode=%d", evt->status, evt->adv_mode);
            if (evt->status != 0 && g_adv_ctx_mode == 1) {
                /* 定向广播启动失败时 SDK 已把 context 置 IDLE，但控制器里的广播活动
                 * 仍然存在（无 ADV_DELETED 事件）。若直接重新 init+create 会撞旧活动
                 * (日志 Create advertising failed!/act num:0)。这里强制按 adv_idx
                 * 删掉旧活动，再回退白名单普通广播。 */
                rt_kprintf("[HID] directed ADV start failed(%d) -> force delete + fallback whitelist\n",
                           evt->status);
                g_adv_ctx_mode = 0;
                g_adv_direct_rounds_left = 0;
                g_adv_direct_deadline = 0;
                adv_delete_and_start_ex(0, 1);
            }
            break;
        }
    case SIBLES_ADV_EVT_ADV_STOPPED:    // 广播停止事件
        {
            sibles_adv_evt_stopped_t *evt = (sibles_adv_evt_stopped_t *)data;
            uint8_t was_directed = (g_adv_ctx_mode == 1)
                || evt->adv_mode == SIBLES_ADV_MODE_LOW_DUTY_DIRECTED
                || evt->adv_mode == SIBLES_ADV_MODE_HIGH_DUTY_DIRECTED;
            uint8_t manual = g_adv_manual_stop;
            g_adv_manual_stop = 0;
            g_adv_active = 0;
            /* 修复 LIGHT 锁泄漏：BLE 连接时 SDK 自动停广播走此回调，
             * 不经过 app_ble_stop_advertising()，g_adv_pm_held 不会被释放。
             * 若此时已连接（非主动停广播），释放泄漏的 LIGHT 锁。 */
            if (g_hid_env.is_connected && g_adv_pm_held) {
                rt_pm_release(PM_SLEEP_MODE_LIGHT);
                g_adv_pm_held = 0;
                rt_kprintf("[HID] ADV stopped by conn, released leaked LIGHT lock\n");
            }
            LOG_I("[HID] ADV stopped, reason=%d, mode=%d", evt->reason, evt->adv_mode);
            /* 定向广播一轮超时(低占空比 GAP_ERR_TIMEOUT / 高占空比 0xCC)且未连上:
             * 还有轮次就继续下一轮定向，窗口用完再回退白名单普通广播。 */
            if (!manual && !g_adv_rebuild_pending && was_directed && !g_hid_env.is_connected
                && !g_standby_teardown && !g_slot_switching
                && (evt->reason == GAP_ERR_TIMEOUT || evt->reason == LL_ERR_DIRECT_ADV_TO)) {
                rt_kprintf("[HID] directed ADV timeout(reason=%d) -> next round/fallback\n",
                           evt->reason);
                adv_directed_next_or_fallback(0);
            }
            break;
        }
    case SIBLES_ADV_EVT_REQUEST_PEER_DEVICE_ADDR:
        {
            sibles_adv_evt_request_peer_addr_t *peer = (sibles_adv_evt_request_peer_addr_t *)data;
            if (peer) *peer = g_adv_direct_peer;
            rt_kprintf("[HID] directed ADV target set, type=%d\n", peer ? (int)peer->addr_type : -1);
            break;
        }
    case SIBLES_ADV_EVT_ADV_DELETED:
        {
            sibles_adv_evt_deleted_t *evt = (sibles_adv_evt_deleted_t *)data;
            LOG_I("[HID] ADV deleted, status=%d", evt ? evt->status : -1);
            if (g_adv_rebuild_pending) {
                uint8_t directed = g_adv_rebuild_directed;
                g_adv_rebuild_pending = 0;
                if (g_adv_rebuild_timer) rt_timer_stop(g_adv_rebuild_timer);
                ble_app_advertising_start_ex(directed);
            }
            break;
        }
    case SIBLES_ADV_EVT_REQUEST_SET_WHITE_LIST:  // 广播启动前: 填充白名单(连接过滤)
        bt_multi_set_white_list();
        break;
    default: break;
    }
    return 0;
}

static uint16_t *g_adv_appearance = NULL;
static sibles_adv_type_name_t *g_adv_rsp_name = NULL;
static sibles_adv_type_srv_uuid_t *g_adv_uuid = NULL;
/* 当前广播参数里已配置的白名单开关(与 bt_multi_white_list_enabled() 比较,
 * 决定断连唤醒时是快速重启广播还是重新 init —— 重复 init 会反复创建新的
 * 广播活动(adv set), 多次后控制器状态冲突导致广播启动失败(0x43 实测)。 */
static uint8_t g_adv_wl_configured = 0;

/* 取当前槽自己的 BLE bond 身份地址(带 addr_type，优先 identity 而非 RPA)。
 * 仅当前槽存在该 local_irk 名下的 bond 才返回 1，避免定向广播发给别的槽/经典主机。 */
static uint8_t ble_app_get_slot_direct_peer(ble_gap_addr_t *out)
{
    uint8_t addr[6];
    if (!out) return 0;
    if (!bt_slot_get_addr(bt_multi_get_slot(), addr)) return 0;
    int bi = bt_slot_bond_index(bt_multi_get_slot(), addr);
    if (bi < 0) return 0;
    extern conn_manager_pair_dev_t g_bond_info;
    if (!g_bond_info.priority[bi]) return 0;
    *out = g_bond_info.peer_addr[bi];
    return 1;
}

static void ble_app_advertising_start_ex(uint8_t prefer_directed)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }   /* v1.3.66: USB 麦克风模式，蓝牙栈未启动，不广播 */
    /* ★★ 11-26 生命周期修复（配合 OTA 后 bus fault on KE_EVT2 排查）
     * 症状：OTA 后开机广播时 hard fault，pc 在 memcpy，调用者
     *       gapm_adv_send_hci_le_set_ext_adv_data_cmd，写向 0x4009AEFC
     *       （BT_MAC 外设段）——典型的"指针被野掉"。
     * 成因：下面两个对象都在**函数栈/堆**上，而 SDK 的 init 是异步消费
     *       （真正的数据下发发生在 KE_EVT2 任务里，函数早已返回）：
     *   ① para 是栈变量：若 SDK 保存了 &para，返回后栈被复用，
     *      里面的指针字段就变成上一次占用者的残留(常常是外设寄存器地址)
     *   ② dev_name 用完即 free：若 SDK 只存指针不拷贝，立刻悬空
     * 处理：para 改静态并每次清零；设备名缓冲改静态、不再 free。
     *       代价是几十字节 BSS，换掉一整类"偶发野指针"故障。 */
    static sibles_advertising_para_t para;
    static ble_gap_dev_name_t *dev_name = RT_NULL;
    rt_memset(&para, 0, sizeof(para));
    /* v1.4.62: 按当前槽刷新设备名（VibeKey-F3-1/2/3）；缓冲按最大名长分配，
     * 改名后长度变化（10→12 字节）也不会越界。 */
    ble_app_slot_name_update(bt_multi_get_slot());

    if (!dev_name) {
        dev_name = malloc(sizeof(ble_gap_dev_name_t) + VK_SLOT_NAME_MAXLEN + 1);
        if (!dev_name) { LOG_E("[HID] malloc dev_name failed"); return; }
    }
    dev_name->len = strlen(local_name);
    memcpy(dev_name->name, local_name, dev_name->len);
    ble_gap_set_dev_name(dev_name);
    /* GATT Generic Access 设备名也同步刷新（连接后主机读到的名字与广播一致），异步投递防自锁 */
    vk_slot_name_push_gatt(local_name);
    /* 不 free：SDK 可能异步引用，见上方注释 */
    /* 12-24 v1.4.50: 开机/首次配对用 public 地址；运行中切槽后（已通过
     * ble_gap_set_irk 设置目标槽 IRK）改用 RPA 广播，让主机解析回该槽身份。 */
    para.own_addr_type = g_adv_use_rpa ? GAPM_GEN_RSLV_ADDR : GAPM_STATIC_ADDR;
    rt_kprintf("[HID] adv own_addr_type=%s\n",
               g_adv_use_rpa ? "RPA" : "public");
    para.config.max_tx_pwr = 0x7F;
    /* 阶段1低功耗：关闭 SDK 广播自动重启。原本 =1 时 SDK 自己订阅
     * BLE_GAP_DISCONNECTED_IND 会抢先重启广播，导致 app 层 stop 无效、
     * 断连后广播永不停、无法深睡。改 =0 后广播启停完全由 app 控制：
     * 断连保持广播 ADV_GRACE_WINDOW_MS 供已配对手机静默回连，超时才停。*/
    para.config.is_auto_restart = 0;
    /* 12-23: 运行中切槽优先定向广播当前槽已绑定的 BLE 主机，3s 未回连再回退白名单广播。
     * 仅连接模式且确有以下当前槽 local_irk 名下的 BLE bond 才用定向广播；配对/空槽走普通广播。 */
    ble_gap_addr_t direct_peer;
    uint8_t use_directed = 0;
    if (prefer_directed && bt_multi_get_mode() == BT_MODE_CONNECT
        && ble_app_get_slot_direct_peer(&direct_peer)) {
        use_directed = 1;
    }
    if (use_directed) {
        g_adv_disc_mode = GAPM_ADV_MODE_NON_DISC;   /* 定向广播不能带 CUSTOMIZE, 否则 create 返回 0x40 */
        para.config.adv_mode = SIBLES_ADV_DIRECTED_CONNECT_MODE;
        para.config.mode_config.directed_config.high_duty_cycle_enabled = 0; /* 低占空比 */
        para.config.mode_config.directed_config.duration = ADV_DIRECT_DURATION; /* 1s/轮 */
        para.config.mode_config.directed_config.interval = ADV_DIRECT_INTERVAL; /* 25ms */
        para.config.white_list_enable = 0;   /* 定向广播只发给 peer_addr，不需要白名单 */
        para.peer_addr = direct_peer;
        g_adv_direct_peer = direct_peer;
        g_adv_ctx_mode = 1;
        /* 注意: 轮次/窗口只在进入定向窗口时初始化(slot_switch_finish)，
         * 每轮重建都会再进本函数，不能在这里重置计数，否则永远 fallback 不了。 */
        rt_kprintf("[HID] BLE DIRECTED adv slot%u -> %02x:%02x:%02x:%02x:%02x:%02x type=%d round=%dms total=%dms\n",
                   bt_multi_get_slot(),
                   direct_peer.addr.addr[5], direct_peer.addr.addr[4], direct_peer.addr.addr[3],
                   direct_peer.addr.addr[2], direct_peer.addr.addr[1], direct_peer.addr.addr[0],
                   direct_peer.addr_type, ADV_DIRECT_ROUND_MS, ADV_DIRECT_WINDOW_MS);
    } else {
        g_adv_disc_mode = GAPM_ADV_MODE_CUSTOMIZE;  /* 普通广播保留 flags 拼装 */
        para.config.adv_mode = SIBLES_ADV_CONNECT_MODE;
        para.config.mode_config.conn_config.duration = 0x0;
        para.config.mode_config.conn_config.interval = 0xA0;  /* 100ms (0xA0×0.625ms)，省电 */
        /* 三设备切换: 连接模式且当前槽位已配对 -> 开启白名单过滤,
         * 只允许该槽位设备连接(选蓝牙2不会被蓝牙1的电脑连上)。
         * 开启后广播启动前会收到 SIBLES_ADV_EVT_REQUEST_SET_WHITE_LIST
         * 事件, 由 ble_app_advertising_event 里调 bt_multi_set_white_list 填充。 */
        para.config.white_list_enable = bt_multi_white_list_enabled();
        g_adv_ctx_mode = 0;
        g_adv_direct_rounds_left = 0;
        g_adv_direct_deadline = 0;
    }
    /* 必须用 CUSTOMIZE 模式: SDK 的 sibles_advertising_data_compose() 只在
     * disc_mode == GAPM_ADV_MODE_CUSTOMIZE 时才把 flags 拼进广播 PDU;
     * GEN_DISC 分支只记 disc_mode、直接丢弃 flags(实测 Windows 收不到 0x08,
     * 把 BLE 当独立设备 → 与经典蓝牙各列一条 = 扫到2个同名设备)。 */
    para.adv_data.disc_mode = GAPM_ADV_MODE_CUSTOMIZE;
    /* 广播 flags 按当前槽位 HID 通道 + 经典开关动态设置：
     *  经典开启且 HID=经典 -> 0x02(LE General) | 0x08(Controller 同时支持 LE/BR/EDR):
     *      双模(LE + BR/EDR)设备让 Windows 把 BLE 与经典合并成一条记录(原行为)。
     *  经典关闭(BLE-only) -> 0x02 | 0x04(BR/EDR Not Supported):
     *      实测手机系统看到 0x08 会把设备当双模/经典设备，点选时走 BR/EDR 配对；
     *      但经典扫描/寻呼已关 -> 立即提示“无法与 VibeKey-F3 进行通信”。
     *      标 0x04 后系统明确按 BLE 设备发起 LE 配对。
     *  v1.4.90: HID=BLE 但经典开启（保留经典 HFP）也标 0x04：
     *      手机实测看到 0x08 + appearance=0x03C1 会直接判成 DUAL（device_type=3,
     *      cod=0x540），create_bond transport=0(AUTO) 被选成 BR/EDR，只配经典 HFP；
     *      手机永远不会发起 LE 连接/HOGP。标 0x04 让 Android 先走 LE 配对建立
     *      BLE HOGP；本槽 key_dist=0x0f 保留 LinkKey 位，随后 CTKD 派生经典 key，
     *      经典侧再按 HFP AG 回连（经典 page scan 仍保持开启）。 */
    {
        uint8_t adv_dual = (cls_enabled() && key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC) ? 1 : 0;
        para.adv_data.flags = (uint8_t)(0x02 | (adv_dual ? 0x08 : 0x04));
    }
    if (!g_adv_appearance) g_adv_appearance = rt_malloc(sizeof(uint16_t));
    para.adv_data.appearance = g_adv_appearance;
    if (para.adv_data.appearance) { uint16_t a = 0x03C1; memcpy(para.adv_data.appearance, &a, 2); }
    /* 广播 UUID 列表缓冲: count(1) + uuid_len(1) + 16bit uuid(2) = +3。
     * 原 +2 少算 uuid_len 字段(越界 1 字节), 顺手修正。 */
    if (!g_adv_uuid) g_adv_uuid = rt_malloc(sizeof(sibles_adv_type_srv_uuid_t) + 3);
    para.adv_data.completed_uuid = g_adv_uuid;
    if (para.adv_data.completed_uuid) {
        para.adv_data.completed_uuid->count = 1;
        para.adv_data.completed_uuid->uuid_list[0].uuid_len = 2;
        uint16_t uuid_hids = ATT_SVC_HID;
        memcpy(para.adv_data.completed_uuid->uuid_list[0].uuid.uuid_16, &uuid_hids, 2);
    }
    /* 扫描响应携带完整设备名: ble_gap_set_dev_name() 只写 GAP 设备名(供连接后
     * GATT 查询), 不会自动进广播/扫描响应; 不设这里 BLE 广播侧就没有名字字段,
     * Windows 显示的名字只能靠 BR/EDR 侧或 MAC 兜底。 */
    if (!g_adv_rsp_name) g_adv_rsp_name = rt_malloc(sizeof(sibles_adv_type_name_t) + VK_SLOT_NAME_MAXLEN);
    para.rsp_data.completed_name = g_adv_rsp_name;
    if (para.rsp_data.completed_name) {
        para.rsp_data.completed_name->name_len = rt_strlen(local_name);
        rt_memcpy(para.rsp_data.completed_name->name, local_name, para.rsp_data.completed_name->name_len);
    }
    /* 扫描响应里也带上 HID Service UUID (0x1812)：部分手机蓝牙设置/扫描器
     * 以扫描响应合并结果判定设备类型；只在广播包里带 UUID 时，可能只配对
     * 而不启动系统 HID Host（无 HOGP read / CCCD 订阅）。同一缓冲只读复用。 */
    para.rsp_data.completed_uuid = para.adv_data.completed_uuid;
    para.evt_handler = ble_app_advertising_event;
    uint8_t ret = sibles_advertising_init(g_app_advertising_context, &para);
    if (ret == SIBLES_ADV_NO_ERR) {
        /* 记录本次 init 配置的白名单开关, 供断连唤醒时判断是否需要重新 init */
        g_adv_wl_configured = use_directed ? 0xFF : para.config.white_list_enable;
        g_adv_manual_stop = 0;           /* 新广播周期重新计数 */
        sibles_advertising_start(g_app_advertising_context);
        g_adv_active = 1;
        if (use_directed) {
            uint32_t round_timer_ms = ADV_DIRECT_ROUND_MS + 150;
            adv_direct_timer_arm(round_timer_ms);
        }
        if (!g_adv_pm_held) {            /* 广播期间持 LIGHT，保持在可连接态(防 DEEP 失联) */
            rt_pm_request(PM_SLEEP_MODE_LIGHT);
            g_adv_pm_held = 1;
        }
        LOG_I("[HID] BLE Advertising started, name=%s, mode=%s", local_name,
              use_directed ? "DIRECTED" : "CONNECT");
        /* 上电首次广播开 60s 宽限窗口：长期不连则停广播进深睡（避免冷启动
         * 一直广播耗电）；期间连上由 CONNECTED 事件 adv_grace_stop 取消计时。*/
        adv_grace_start(rt_tick_from_millisecond(ADV_BOOT_GRACE_WINDOW_MS));
    } else {
        LOG_E("[HID] Advertising init failed, ret=%d", ret);
        if (use_directed) {
            g_adv_ctx_mode = 0;
            adv_delete_and_start(0);   /* 定向参数初始化失败 -> 普通白名单广播兜底 */
        }
    }
}

void ble_app_advertising_start(void)
{
    ble_app_advertising_start_ex(0);
}

/* 定向广播窗口兜底定时器：即便控制器未上报预期的超时 reason，1.4s 后也强制回退
 * 白名单普通广播，避免设备一直停在不可被发现的定向广播状态。
 * 用静态 rt_timer_init 对象而不是 rt_timer_create：之前实测 create 路径创建的
 * 软定时器在切槽后从未触发（日志 11s 后才由控制器自身超时），改用静态对象并打印
 * armed/fired 日志，确保 1.28s 窗口真的生效。 */
static void adv_direct_timer_arm(uint32_t ms)
{
    rt_tick_t ticks = rt_tick_from_millisecond(ms);
    if (!g_adv_direct_tmr_inited) {
        rt_timer_init(&g_adv_direct_tmr, "advdir", adv_direct_timeout_cb,
                      RT_NULL, ticks,
                      RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
        g_adv_direct_tmr_inited = 1;
        rt_kprintf("[HID] advdir timer init tick=%u\n", (unsigned)ticks);
    } else {
        rt_timer_control(&g_adv_direct_tmr, RT_TIMER_CTRL_SET_TIME, &ticks);
    }
    rt_err_t sr = rt_timer_start(&g_adv_direct_tmr);
    rt_kprintf("[HID] advdir timer armed %ums ret=%d\n", (unsigned)ms, (int)sr);
}

static void adv_direct_timer_stop(void)
{
    if (g_adv_direct_tmr_inited) rt_timer_stop(&g_adv_direct_tmr);
}

/* 定向广播一轮结束/被拒：还有轮次就继续定向，窗口用完回退白名单。
 * force_hw_delete=1 用于控制器拒绝启动后 SDK context 已 IDLE 但控制器活动仍残留的场景。 */
static void adv_directed_next_or_fallback(uint8_t force_hw_delete)
{
    if (g_adv_ctx_mode != 1) return;
    if (g_hid_env.is_connected || g_standby_teardown || g_slot_switching) {
        g_adv_ctx_mode = 0;
        g_adv_direct_rounds_left = 0;
        g_adv_direct_deadline = 0;
        return;
    }
    /* 窗口按进入定向时的绝对 tick 计时：无论控制器单轮实际跑了 1s 还是更久，
     * 总窗口(ADV_DIRECT_WINDOW_MS)到点一定回退白名单，避免无限定向广播。 */
    uint8_t window_expired = 0;
    if (g_adv_direct_deadline != 0
        && (int32_t)(rt_tick_get() - g_adv_direct_deadline) >= 0)
        window_expired = 1;
    if (!window_expired && g_adv_direct_rounds_left > 0) {
        g_adv_direct_rounds_left--;
        rt_kprintf("[HID] directed ADV next round (%u left)\n", g_adv_direct_rounds_left);
        adv_delete_and_start_ex(1, force_hw_delete);
    } else {
        rt_kprintf("[HID] directed ADV window done -> fallback whitelist adv\n");
        g_adv_ctx_mode = 0;
        g_adv_direct_rounds_left = 0;
        g_adv_direct_deadline = 0;
        adv_delete_and_start_ex(0, force_hw_delete);
    }
}

static void adv_direct_timeout_cb(void *param)
{
    rt_kprintf("[HID] advdir timer fired mode=%u conn=%u pend=%u switch=%u standby=%u\n",
               (unsigned)g_adv_ctx_mode, (unsigned)g_hid_env.is_connected,
               (unsigned)g_adv_rebuild_pending, (unsigned)g_slot_switching,
               (unsigned)g_standby_teardown);
    if (g_adv_ctx_mode != 1 || g_hid_env.is_connected || g_standby_teardown) return;
    if (g_adv_rebuild_pending || g_slot_switching) {
        adv_direct_timer_arm(80);   /* 正在重建广播，稍后再检查窗口 */
        return;
    }
    rt_kprintf("[HID] directed ADV round timer elapsed -> next round/fallback\n");
    adv_directed_next_or_fallback(0);
}

/* 先删除当前广播活动(context 会释放旧 adv set，避免反复 init 累积活动导致 0x43)，
 * 等 ADV_DELETED 事件/80ms 超时后再按目标模式重新 init+start。 */
static void adv_rebuild_timeout_cb(void *param)
{
    if (!g_adv_rebuild_pending) return;
    uint8_t directed = g_adv_rebuild_directed;
    g_adv_rebuild_pending = 0;
    rt_kprintf("[HID] adv rebuild: delete timeout -> start %s\n",
               directed ? "DIRECTED" : "WHITELIST");
    ble_app_advertising_start_ex(directed);
}

static void adv_delete_and_start_ex(uint8_t prefer_directed, uint8_t force_hw_delete)
{
    adv_direct_timer_stop();
    g_adv_rebuild_directed = prefer_directed ? 1 : 0;
    g_adv_rebuild_pending = 1;
    g_adv_active = 0;
    /* 定向启动失败(status!=0)时 SDK 把 state 置为 IDLE，但控制器广播活动没有删，
     * sibles_advertising_delete() 见 IDLE 会直接返回且不发 delete HCI；必须绕过
     * SDK 状态机直接按 adv_idx 强制删除，否则新 create 会撞旧活动导致广播起不来。 */
    if (force_hw_delete && g_app_advertising_context->state == 0) {
        uint8_t adv_idx = g_app_advertising_context->adv_idx;
        uint8_t dr = SIBLES_ADV_NO_ERR;
        if (adv_idx != INVALID_CONN_IDX) {
            ble_gap_adv_delete_t del;
            del.actv_idx = adv_idx;
            dr = ble_gap_delete_advertising(&del);
        }
        rt_kprintf("[HID] adv force delete actv=%u ret=%d -> wait ADV_DELETED\n",
                   (unsigned)adv_idx, (int)dr);
        if (!g_adv_rebuild_timer) {
            g_adv_rebuild_timer = rt_timer_create("advreb", adv_rebuild_timeout_cb, RT_NULL,
                rt_tick_from_millisecond(80), RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
        }
        if (g_adv_rebuild_timer) {
            rt_timer_control(g_adv_rebuild_timer, RT_TIMER_CTRL_SET_TIME,
                             &(rt_tick_t){rt_tick_from_millisecond(80)});
            rt_timer_start(g_adv_rebuild_timer);
            return;
        }
        /* 定时器创建失败也继续走重建 */
    }
    uint8_t ret = sibles_advertising_delete(g_app_advertising_context);
    if (g_app_advertising_context->state == 0) {   /* SIBLES_ADV_STATE_IDLE: 无 delete 事件 */
        g_adv_rebuild_pending = 0;
        ble_app_advertising_start_ex(g_adv_rebuild_directed);
        return;
    }
    if (!g_adv_rebuild_timer) {
        g_adv_rebuild_timer = rt_timer_create("advreb", adv_rebuild_timeout_cb, RT_NULL,
            rt_tick_from_millisecond(80), RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    }
    if (g_adv_rebuild_timer) {
        rt_timer_control(g_adv_rebuild_timer, RT_TIMER_CTRL_SET_TIME,
                         &(rt_tick_t){rt_tick_from_millisecond(80)});
        rt_timer_start(g_adv_rebuild_timer);
    } else {
        g_adv_rebuild_pending = 0;
        ble_app_advertising_start_ex(g_adv_rebuild_directed);
    }
    rt_kprintf("[HID] adv rebuild: delete ret=%d -> %s\n", ret,
               g_adv_rebuild_directed ? "DIRECTED" : "WHITELIST");
}

static void adv_delete_and_start(uint8_t prefer_directed)
{
    adv_delete_and_start_ex(prefer_directed, 0);
}
/* 断连后按键唤醒再广播（阶段1低功耗配套）
 * 仅当未连接且当前未在广播时，重新启动广播让设备可被手机发现。
 * SDK 文档明确：stop 之后无需重新 init，直接 sibles_advertising_start 即可；
 * 若返回非成功（极少见，如状态机不一致），兜底完整重新初始化。 */
/* (声明已在 ble_app_advertising_event 之前提前) */


int ble_app_debug_ble_disconnect(void)
{
    ble_gap_disconnect_t d;
    d.conn_idx = g_hid_env.conn_idx;
    d.reason = 0x16;
    rt_kprintf("[DBG] bledisc connected=%u idx=%u\n",
               (unsigned)g_hid_env.is_connected, (unsigned)g_hid_env.conn_idx);
    int r = ble_gap_disconnect(&d);
    rt_kprintf("[DBG] bledisc send ret=%d\n", r);
    return r;
}

/* 供 power.c 在进连接态待机前调用: 标记"待机拆除中" + 主动断开当前 BLE 链路。
 * 断开事件(will 走 BLE_GAP_DISCONNECTED_IND)负责 air_mouse_stop/enc_stop/
 * 清补发/清 g_bt_connected 等收尾, 但不会重启广播(被 g_standby_teardown 抑制)。 */
void app_ble_teardown_for_standby(void)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }
    g_standby_teardown = 1;
    if (!g_hid_env.is_connected)
        return;
    ble_gap_disconnect_t d;
    d.conn_idx = g_hid_env.conn_idx;
    d.reason   = 0x16;   /* Connection Terminated By Local Host */
    ble_gap_disconnect(&d);
}

void ble_app_wakeup_advertise(void);

/* ★★★ 1.3.67 唤醒后"广播没重开"的兜底重试。
 * 现场（用户：电脑关机 → 设备待机 → 电脑开机 → 按键，BLE/经典都不回连）：
 * 整段日志**没有任何** `[HID] advertising restarted`，主机既看不到 BLE 广播，
 * 经典寻呼又打不通 ⇒ 两条链路一起失联。
 * 根因：那次 DEEP 唤醒只用了 **51ms**（对比正常 553ms），按键处理里调
 * ble_app_wakeup_advertise() 时 BLE 栈还没重开完，`ble_hid_is_ready()` 为 0 →
 * 函数直接 return，之后**没有任何人再试一次** ⇒ 广播一直停着。
 * 唤醒慢一点的那次恰好赶上栈就绪，就成功了 —— 纯时序竞争。
 * ⇒ 栈没就绪时挂 500ms 重试（最多 30 次/15 秒），就绪后立刻补广播。 */
#define ADV_RETRY_MS     500
#define ADV_RETRY_MAX    30
static rt_timer_t g_adv_retry_timer = RT_NULL;
static uint8_t    g_adv_retry_left = 0;

static void adv_retry_cb(void *param)
{
    if (g_hid_env.is_connected) { g_adv_retry_left = 0; return; }
    if (!ble_hid_is_ready()) {
        if (g_adv_retry_left > 0) {
            g_adv_retry_left--;
            rt_timer_start(g_adv_retry_timer);
        } else {
            /* 15 秒还没就绪：DEEP 唤醒后 SDK 未必再发 BLE_POWER_ON_IND，
             * 没人注册服务/开广播。这里走"温启动兜底"补一次强制初始化。 */
            extern void ble_hid_ensure_init(void);
            rt_kprintf("[HID] adv retry: stack still not ready -> force init\n");
            ble_hid_ensure_init();
        }
        return;
    }
    g_adv_retry_left = 0;
    rt_kprintf("[HID] ble stack ready -> retry advertising\n");
    ble_app_wakeup_advertise();
}

static void adv_retry_arm(void)
{
    g_adv_retry_left = ADV_RETRY_MAX;
    if (!g_adv_retry_timer) {
        g_adv_retry_timer = rt_timer_create("adv_rty", adv_retry_cb, RT_NULL,
            rt_tick_from_millisecond(ADV_RETRY_MS),
            RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
        if (!g_adv_retry_timer) return;
    } else {
        rt_timer_control(g_adv_retry_timer, RT_TIMER_CTRL_SET_TIME,
                         &(rt_tick_t){rt_tick_from_millisecond(ADV_RETRY_MS)});
    }
    rt_timer_start(g_adv_retry_timer);
}

void ble_app_wakeup_advertise(void)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }   /* v1.3.66: USB 麦克风模式，不拉起任何广播/回连 */
    if (g_slot_switching) return;   /* 12-23: 运行中切槽期间由切换流程统一重启广播 */
    if (g_adv_rebuild_pending) return;  /* 删旧广播/等待重建期间由定时器统一启动，防按键事件抢先重复开广播 */
    g_standby_teardown = 0;   /* 退出待机/正常唤醒: 恢复正常广播策略 */
    /* ★ 11-24 该槽位关掉了 BLE ⇒ 不广播。
     * 所有广播入口(POWER_ON / 唤醒 / 断连重播)都收敛到本函数，所以一处判断即可。
     * ⚠️ 关 BLE 后配置通道只剩 USB —— UI 必须提示用户。 */
    { extern uint8_t key_config_bt_flags(void);
      if (!(key_config_bt_flags() & KEY_CONFIG_BT_BLE_EN)) {
          static uint8_t warned = 0;
          if (!warned) { warned = 1; rt_kprintf("[BT] BLE advertising DISABLED by config\n"); }
          return;
      } }
    if (g_hid_env.is_connected) return;   /* 已连接，无需广播 */
    /* ⚠️ BLE 栈未就绪(上电早期, 短按松开即触发按键事件)时绝不能碰广播:
     * sibles_advertising_* 在栈未初始化时调用会取到 NULL 信号量
     * → rt_sem_take 断言崩溃(实测"看到灯松开就崩")。广播统一由
     * ble_hid_do_init(POWER_ON_IND / 温启动兜底)在就绪后启动。 */
    if (!ble_hid_is_ready()) { adv_retry_arm(); return; }   /* 1.3.67: 栈就绪后自动补播 */
    /* 12-23: 上次切槽用的是定向广播，断连后要恢复成白名单普通广播(可被发现/长期回连) */
    if (!g_adv_active && g_adv_ctx_mode == 1) {
        adv_delete_and_start(0);
        return;
    }
    if (!g_adv_active) {                   /* 广播已停(深睡后)：重启 */
        /* 三设备切换: 仅当白名单需求与当前广播参数不一致时才重新 init
         * (例如配对完成后切连接模式), 否则走 SDK 快速重启 —— 避免反复
         * init 创建多个广播活动导致控制器状态冲突、广播启动失败(0x43)。 */
        if (bt_multi_white_list_enabled() != g_adv_wl_configured) {
            ble_app_advertising_start();
        } else {
            uint8_t ret = sibles_advertising_start(g_app_advertising_context);
            if (ret == SIBLES_ADV_NO_ERR) {
                g_adv_active = 1;
                if (!g_adv_pm_held) {        /* 重新广播同样持 LIGHT，恢复到可连接态 */
                    rt_pm_request(PM_SLEEP_MODE_LIGHT);
                    g_adv_pm_held = 1;
                }
                LOG_I("[HID] advertising restarted");
            } else {
                LOG_W("[HID] adv restart ret=%d, fallback full init", ret);
                ble_app_advertising_start();
            }
        }
    }
    /* 唤醒/广播期：恢复蓝色指示闪烁 + 电池监控节拍（对应 sleep 的反向操作）。*/
    power_bt_indicator_active();
    /* 三设备切换: 唤醒重开广播时恢复当前槽位指示(等待回连蓝闪) */
    extern void bt_multi_start_indication(void);
    bt_multi_start_indication();
    /* 无论广播原本是否已开，都(重)开宽限窗口：
     * 用户在按键说明在用，多给一段回连时间；超时未回连再停广播深睡。
     * 断连/按键走 60s 窗口（ADV_GRACE_WINDOW_MS）。*/
    adv_grace_start(rt_tick_from_millisecond(ADV_GRACE_WINDOW_MS));
    /* ★ 10-31: 按键唤醒 = 用户现在就要用 ⇒ 若连经典链路也没连，300ms 后主动 page
     * 已配对的手机/电脑（手机场景没有 BLE 回连，不主动发起就只能人手点"连接"）。
     * bt_cls_autoconn_kick 内部会判 bt_host_linked()，已连上则什么都不做。 */
    /* ⚠️ 这里**不能**用 _user 版本：`ble_app_wakeup_advertise()` 在每次 BLE 断开
     * 都会被调用（日志里 "[BLE] HFP down, restore advertise for re-connect"），
     * 用 user 版本会把重连计数清零 ⇒ 20 次永远用不完（实测就是这样循环的）。
     * 真正的"用户按键"由 main.c 的按键分发处调 bt_cls_autoconn_user_intent()。 */
    bt_cls_autoconn_kick(300);
}

/* ============================================================================
 * 12-23 运行中切槽 (L3+C1/C2/C3, 不重启)
 * 流程: 断开旧 BLE/经典链路 -> 提交目标槽 -> 原地改本机 BD_ADDR(BT+BLE)/IRK
 *       -> 重开目标槽广播/白名单 + 发起经典回连。全程停留在运行态，避免重启后
 *       重新初始化协议栈和枚举 USB 的 1~2 秒延迟。
 * ========================================================================== */
#define SLOT_SWITCH_POLL_MS       25
#define SLOT_SWITCH_MIN_POLL_MS   1500  /* 切槽等待下限 */
#define SLOT_SWITCH_MAX_POLL_MS   8000  /* 切槽等待上限(覆盖 6s 监督超时 + 余量) */
#define SLOT_SWITCH_SETTLE_MS     60    /* 断链/停广播全部结束后再动身份，避开控制器释放竞态 */
#define SLOT_SWITCH_RSP_TIMEOUT   220   /* 等 BLE/BT BD_ADDR 与 IRK 串行应答上限 */

static uint8_t  g_slot_switch_target = 0;
static uint16_t g_slot_switch_polls = 0;
static uint16_t g_slot_switch_max_polls = 120; /* v1.4.60: 按旧链路 sup_to 动态计算，不能短于它 */
static uint8_t  g_slot_switch_forced = 0;
static uint8_t  g_slot_switch_settled = 0;
static uint8_t  g_slot_switch_ble_disc_sent = 0; /* 0=尚未下发 BLE 断链，1=已下发(等事件/可补发) */
static uint8_t  g_slot_switch_cls_disc_sent = 0;
static uint8_t  g_slot_switch_cleanup_done = 0;
static uint8_t  g_slot_switch_old_cls[6];
static uint8_t  g_slot_switch_old_peer[6];
static uint8_t  g_slot_switch_has_cls = 0;
static uint8_t  g_slot_switch_has_peer = 0;
static uint8_t  g_slot_switch_phase = 0;   /* 0=idle 1=等断链 2=等身份应答 3=完成 */
static rt_tick_t g_slot_switch_t0 = 0;     /* v1.4.58: 切槽入口 tick，用于核对是否仍被低功耗拉慢 */
static uint8_t  g_slot_switch_ident_step = 0; /* 1=等BLE应答 2=等BT应答 3=等IRK */
static int8_t   g_slot_switch_ble_addr_st = -2;  /* -2=未执行 */
static int8_t   g_slot_switch_bt_addr_st = -2;
static bd_addr_t g_slot_switch_new_addr;
static ble_gap_sec_key_t g_slot_switch_irk;
static rt_timer_t g_slot_switch_timer = RT_NULL;
static rt_timer_t g_slot_switch_rsp_timer = RT_NULL;

static void slot_switch_poll_cb(void *param);
static void slot_switch_rsp_timeout_cb(void *param);
static void slot_switch_apply(void);
static void slot_switch_finish(void);

static void slot_switch_clear_hid_conns(void)
{
    bts2_app_stru *app = (bts2_app_stru *)bts2g_app_p;
    if (!app) return;
    for (int i = 0; i < CFG_MAX_HID_CONN_NUM; i++)
        memset(&app->hid_inst.conn[i], 0, sizeof(app->hid_inst.conn[i]));
}

static void slot_switch_timer_arm(rt_timer_t *pt, const char *name,
                                  void (*cb)(void *), uint32_t ms)
{
    if (!*pt) {
        *pt = rt_timer_create(name, cb, RT_NULL, rt_tick_from_millisecond(ms),
                              RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    }
    if (!*pt) return;
    rt_timer_control(*pt, RT_TIMER_CTRL_SET_TIME, &(rt_tick_t){rt_tick_from_millisecond(ms)});
    rt_timer_start(*pt);
}

/* 串行改地址：先 BT 地址，再 BLE 静态随机地址，最后 IRK。
 * 12-24 实测（v1.4.39/1.4.40 调试命令 bdc/srand）：
 * - 控制器 0x1105 改址对 type=BT 正常(rsp=0)，但对 type=BLE 无论是否有连接/广播
 *   activity、method 用 ORIGIN/PRESERVE/CUSTOMIZE、地址字节序如何，始终 rsp=18；
 *   基带 ROM 运行时不支持直接改 BLE public 地址。
 * - 改用 sibles_set_random_addr() 下发“静态随机地址”(addr_type=1)：控制器/协议栈会在
 *   下一次创建广播 activity 时直接采用该地址（实测扫描到 EA:55:44:33:22:11）。
 * 所以我们把槽位地址（bt_identity 生成时已保证随机静态格式，最高字节 0xC0 掩码）
 * 作为 BLE static random address 下发。
 * ★ 注意地址类型：sibles_set_random_addr 下发后 BLE 广播是 static random(TxAdd=1)，
 *   而开机原流程走 NVDS public address(TxAdd=0)。6 字节相同但类型不同，主机 bond
 *   不匹配（运行中切槽不自动回连、重启才连的根因）。开机广播前也必须用同一接口
 *   把当前槽地址设为 static random（见 ble_app_prime_static_random_addr）。 */

static void ble_app_send_static_random_addr(const uint8_t addr[6])
{
    struct {
        uint8_t addr_type;
        uint8_t addr[6];
    } __attribute__((packed)) r;
    r.addr_type = 1;   /* static random */
    memcpy(r.addr, addr, 6);
    sibles_set_random_addr(0, (uint8_t *)&r);
    rt_kprintf("[BTSLOT] BLE static random addr set %02x:%02x:%02x:%02x:%02x:%02x\n",
               addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
}

/* 开机广播前调用：把当前槽地址也下发为 BLE static random，保证配对时与运行中
 * 切槽后广播的地址类型/字节完全一致（否则旧 public 配对记录在运行中切槽后不匹配，
 * 主机不会自动回连，只有重启恢复 public 才连）。 */
void ble_app_prime_static_random_addr(void)
{
    uint8_t slot = bt_multi_get_slot();
    uint8_t addr[6] = {0};
    if (!bt_slot_get_self_addr(slot, addr)) {
        bt_slot_rotate_self_addr(slot);
        if (!bt_slot_get_self_addr(slot, addr)) {
            rt_kprintf("[BTSLOT] prime: slot%u self addr missing\n", slot);
            return;
        }
    }
    ble_app_send_static_random_addr(addr);
}

static void slot_switch_apply(void)
{
    uint8_t slot = g_slot_switch_target;
    uint8_t addr[6] = {0};
    if (!bt_slot_get_self_addr(slot, addr)) {
        bt_slot_rotate_self_addr(slot);
        if (!bt_slot_get_self_addr(slot, addr)) {
            rt_kprintf("[BTSLOT] switch abort: slot%u self addr missing\n", slot);
            slot_switch_wake_release();
            g_slot_switch_phase = 0;
            g_slot_switching = 0;
            g_standby_teardown = 0;
            return;
        }
    }
    bt_multi_commit_hotkey_slot(slot);
    /* 切槽后按新槽的 HID 通道/经典开关刷新 SDK key_dist 基础值，并清掉上一个槽
     * 遗留的运行时主机兼容标记（下一次 Pairing Request 会按新对端重新判定）。 */
    g_host_bredr_ctkd_ok = 0;
    ble_host_sync_slot_key_dist("slot switch");
    /* v1.4.62: 切槽 = 切到一套完全独立的身份：
     *   1) 设备名改为本槽名（VibeKey-F3-1/2/3），经典/广播/GATT 都跟随；
     *   2) 装载本槽独立经典 linkkey 到 SC 库 + HCISM（不共用其它槽的 key）；
     *   3) 清同步标记，让新槽 BLE 连上后可再按本槽 bond 重派生校验一次。 */
    g_cls_key_synced = 0;
    ble_app_slot_name_update(slot);
    if (g_br_ready) {
        const char *nm = bt_classic_name ? bt_classic_name : local_name;
        bt_interface_set_local_name(strlen(nm), (void *)nm);
        rt_kprintf("[BTSLOT] runtime classic name -> %s\n", nm);
    }
    vk_slot_cls_key_activate(slot, "slot switch", 0);
    bt_interface_set_sniff_enable(1);   /* v1.4.61: 旧经典链路已拆完，恢复新槽嗅探策略 */
    /* 12-24 实测：这里不能先调用 ble_nvds_config_prepare()。它只写 NVDS，运行中的
     * LCPU 控制器地址并不会变；更糟的是让随后的 sibles_change_bd_addr() 返回 18
     * (INVALID_HCI_PARAM) 被误判为“已生效”，结果设备继续用旧槽地址广播，PC 认识
     * 新槽地址却收不到，BLE 永远不回连（抓包扫描确认切到槽3后广播的仍是槽1地址）。
     * 正确做法：运行中只用 sibles_change_bd_addr() 改控制器活动地址；NVDS 留给下次
     * 开机时由协议栈按 bt_slot last_slot 重新生成。 */
    { extern void btid_derive_irk_for_slot(uint8_t slot, ble_gap_sec_key_t *out);
      btid_derive_irk_for_slot(slot, &g_slot_switch_irk); }
    /* v1.4.53: 同步覆盖 SDK ble_get_local_irk() 的返回值，确保连接时 bond 匹配
     * (ble_connection_manager.c) 与经典 key 同步 (ble_app_sync_classic_key)
     * 立即使用目标槽 IRK，不依赖 NVDS 运行时写入是否已生效。 */
    rt_memcpy(g_vk_runtime_local_irk.key, g_slot_switch_irk.key, GAP_KEY_LEN);
    g_vk_runtime_local_irk_valid = 1;
    rt_kprintf("[BTSLOT] runtime local IRK override set slot%u key0=%02x%02x%02x%02x\n",
               slot, g_vk_runtime_local_irk.key[0], g_vk_runtime_local_irk.key[1],
               g_vk_runtime_local_irk.key[2], g_vk_runtime_local_irk.key[3]);
    /* 12-24 v1.4.50: 运行中切槽后广播切换为 RPA（本槽 IRK 生成）。
     * 同步把 NVDS LOC_IRK 改成目标槽 IRK：SDK 的 ble_get_local_irk() 从该
     * NVDS tag 读取当前本机 IRK，连接时用于按 local_irk 匹配多槽 bond；
     * 不更新会导致连上目标槽主机后选错/选不到 bond，加密失败。
     * 这里只写 APP tag，不调用 ble_nvds_config_prepare()，不影响 BT 改址。 */
    {
        sifli_nvds_write_tag_t *wr = bt_mem_alloc(sizeof(sifli_nvds_write_tag_t) + NVDS_APP_LEN_LOC_IRK);
        if (wr) {
            wr->value.tag = NVDS_APP_TAG_LOC_IRK;
            wr->value.len = NVDS_APP_LEN_LOC_IRK;
            memcpy(wr->value.value, g_slot_switch_irk.key, NVDS_APP_LEN_LOC_IRK);
            /* v1.4.51: 必须用 BLE_UPDATE_ALWAYS！BLE_UPDATE_ONCE 的语义是
             * "仅当条目不存在时才写入"，NVDS 里已有开机槽的 LOC_IRK，
             * 用 ONCE 实际什么都没改：连上后 ble_get_local_irk() 仍返回
             * 开机槽 IRK，bond 匹配选到别的槽(手机)条目，PC 加密阶段被断开
             * (日志: ENCRYPT_REQ_IND bond index=2 而不是 PC 的 #0)。 */
            wr->type = BLE_UPDATE_ALWAYS;
            wr->is_flush = 0;
            sifli_nvds_write_tag_value(wr);
            bt_mem_free(wr);
            rt_kprintf("[BTSLOT] runtime switch: NVDS LOC_IRK updated for slot%u\n", slot);
        } else {
            rt_kprintf("[BTSLOT] WARN: NVDS LOC_IRK update alloc failed\n");
        }
    }
    g_adv_use_rpa = 1;
    memcpy(g_slot_switch_new_addr.addr, addr, 6);

    g_slot_switch_ident_step = 1;       /* 等 BT 地址应答 */
    g_slot_switch_ble_addr_st = -2;
    g_slot_switch_bt_addr_st = -2;
    g_slot_switch_phase = 2;
    rt_kprintf("[BTSLOT] runtime switch apply slot%u addr %02x:%02x:%02x:%02x:%02x:%02x\n",
               slot, addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
    /* 12-24：先 BT 地址；BLE 改址改用静态随机地址接口（0x1105 BLE 型恒返回 18）。
     * 该接口只需在重新创建广播 activity 前下发，随后由 IRK/广播流程生效。 */
    sibles_change_bd_addr(SIBLES_CH_BD_TYPE_BT, SIBLES_CH_BD_METHOD_CUSTOMIZE,
                          &g_slot_switch_new_addr);
    /* 12-24 v1.4.49: 不再下发 BLE static random 地址。Windows 只有看到 BLE 与经典
     * 共用 public 身份地址时才会合并双模设备并接受 CTKD 派生的经典 linkkey；
     * 用 static random(TxAdd=1) 会导致 PC 经典认证回 Key Missing。
     * BLE 控制器运行时不支持改 public 地址(0x1105 type=BLE 恒回 18)，
     * 因此运行中切槽后 BLE 广播地址需在下一次启动时由 NVDS 生效。 */
    slot_switch_timer_arm(&g_slot_switch_rsp_timer, "slotrsp",
                          slot_switch_rsp_timeout_cb, 450);
}

static void slot_switch_cleanup_old_link(void)
{
    if (g_slot_switch_cleanup_done) return;
    g_slot_switch_cleanup_done = 1;
    bt_multi_led_stop_all();
    app_ble_stop_advertising();
    /* 控制器 0x1105 改本机地址要求 BLE 侧没有任何已创建的 activity。
     * 断连后 stop 只停了广播、activity 仍占着（state READY），实测此时
     * sibles_change_bd_addr(BLE) 一直返回 18(INVALID_HCI_PARAM)。先彻底 delete
     * 广播活动，等 DELETED 回到 IDLE 后再改地址。 */
    {
        uint8_t adv_st = (uint8_t)g_app_advertising_context->state;
        uint8_t adv_del_ret = sibles_advertising_delete(g_app_advertising_context);
        rt_kprintf("[BTSLOT] pre-delete adv state=%u ret=%u\n", (unsigned)adv_st, (unsigned)adv_del_ret);
    }
    /* 停掉旧槽位的重连/探针/HID 校正定时器，避免切完又被旧地址拉起 */
    if (g_cls_conn_timer) rt_timer_stop(g_cls_conn_timer);
    if (g_cls_abort_timer) rt_timer_stop(g_cls_abort_timer);
    if (g_hid_kick_timer) rt_timer_stop(g_hid_kick_timer);
    if (g_page_scan_timer) rt_timer_stop(g_page_scan_timer);
    if (g_sniff_timer) rt_timer_stop(g_sniff_timer);
    if (g_hid_env.hfp_timer) rt_timer_stop(g_hid_env.hfp_timer);
    if (g_hid_sync_timer) rt_timer_stop(g_hid_sync_timer);
    hfp_connect_timer = 0;
    hfp_connect_retry = 0;
    g_hfp_rederive_cnt = 0;
    acl_up_watchdog_stop();
    { extern void classic_hid_set_ready(unsigned char);
      extern void classic_hid_set_linked(unsigned char);
      classic_hid_set_ready(0);
      classic_hid_set_linked(0); }
    g_hid_kick_pending = 0;
    g_hid_kick_tries = 0;
    g_hid_probe_armed = 0;
    g_hid_probe_answered = 0;
    g_hid_silent = 0;
    memset(g_cls_peer_addr, 0, 6);
    memset(g_hid_env.peer_addr, 0, 6);
}

static void slot_switch_poll_cb(void *param)
{
    if (g_slot_switch_phase != 1) return;
    /* v1.4.30 实测：即使只发 BLE disconnect 并等经典空闲，紧接着在同一个入口里做
     * 一堆清理/停表/清 peer 或 25ms 内补发第二条 disconnect，都会让首条 GAPC
     * disconnect 返回 0x43(COMMAND_DISALLOWED)；而单独 MSH `bledisc` 只发一条立即成功。
     * ⇒ 入口只发唯一一条 BLE disconnect，首秒内不重复、不做任何其他清理，等真实
     * DISCONNECTED_IND 后再做清理并断经典。 */
    uint8_t cls_busy = (g_hfp_connected || g_phone_acl_up || bt_cm_get_conn_num() > 0) ? 1 : 0;
    uint8_t ble_busy = g_hid_env.is_connected ? 1 : 0;
    uint8_t adv_busy = (g_app_advertising_context->state >= 2) ? 1 : 0;
    if ((cls_busy || ble_busy || adv_busy) && g_slot_switch_polls < g_slot_switch_max_polls) {
        if (ble_busy) {
            /* 阶段 A：1s 内只等首条 disconnect 的 CMP/事件，不补发也不做清理 */
            if (g_slot_switch_polls >= 40 && (g_slot_switch_polls % 12) == 0) {
                ble_gap_disconnect_t d;
                d.conn_idx = g_hid_env.conn_idx;
                d.reason = 0x16;
                rt_kprintf("[BTSLOT] switch: re-request BLE disconnect idx=%u\n",
                           (unsigned)g_hid_env.conn_idx);
                ble_gap_disconnect(&d);
            }
        } else {
            /* 阶段 B：BLE 已真正断开，再做清理并发经典断开 */
            slot_switch_cleanup_old_link();
            if (!g_slot_switch_cls_disc_sent) {
                g_slot_switch_cls_disc_sent = 1;
                if (g_slot_switch_has_cls) {
                    rt_kprintf("[BTSLOT] switch: BLE down, disconnect classic %02x:%02x:%02x:%02x:%02x:%02x\n",
                               g_slot_switch_old_cls[5], g_slot_switch_old_cls[4], g_slot_switch_old_cls[3],
                               g_slot_switch_old_cls[2], g_slot_switch_old_cls[1], g_slot_switch_old_cls[0]);
                    bt_interface_cancel_connect_req(g_slot_switch_old_cls);
                    bt_interface_disconnect_req(g_slot_switch_old_cls);
                }
                if (g_slot_switch_has_peer && (!g_slot_switch_has_cls ||
                        memcmp(g_slot_switch_old_cls, g_slot_switch_old_peer, 6) != 0)) {
                    bt_interface_cancel_connect_req(g_slot_switch_old_peer);
                    bt_interface_disconnect_req(g_slot_switch_old_peer);
                }
            }
            if (cls_busy && g_slot_switch_polls >= (g_sco_active ? 20 : 6) && !g_slot_switch_forced) {
                g_slot_switch_forced = 1;
                rt_kprintf("[BTSLOT] switch: classic still busy, force bt_cm disconnect\n");
                bt_cm_disconnect_req();
            }
        }
        g_slot_switch_polls++;
        rt_timer_start(g_slot_switch_timer);
        return;
    }
    if ((cls_busy || ble_busy || adv_busy) && !g_slot_switch_settled) {
        if (ble_busy) {
            /* 12-23: BLE 旧链路没断开时绝不能改本机地址/强行 apply，否则旧连接
             * 会一直挂到监督超时（32s），期间新槽广播失败、回连极慢。
             * 放弃本次切槽，保留当前槽位与连接。 */
            rt_kprintf("[BTSLOT] switch: BLE disconnect failed (timeout), abort switch, stay slot%u (polls=%u tick_ms=%u max_polls=%u sup_to=%u)\n",
                       (unsigned)bt_multi_get_slot(), (unsigned)g_slot_switch_polls,
                       (unsigned)(rt_tick_get() - g_slot_switch_t0),
                       (unsigned)g_slot_switch_max_polls, (unsigned)g_ble_cur_supvto);
            if (g_slot_switch_timer) rt_timer_stop(g_slot_switch_timer);
            slot_switch_wake_release();
            g_slot_switching = 0;
            g_standby_teardown = 0;
            g_slot_switch_phase = 0;
            ble_app_slot_switch_cancel_pre();   /* v1.4.61: 恢复嗅探使能 */
            return;
        }
        rt_kprintf("[BTSLOT] switch: wait timeout (cls=%d ble=%d adv=%d), apply anyway\n",
                   (int)cls_busy, (int)ble_busy, (int)adv_busy);
    }
    if (!g_slot_switch_cleanup_done) slot_switch_cleanup_old_link();
    /* 等广播 activity 真正 delete 完(state 回 IDLE)再改地址 */
    if (g_app_advertising_context->state != 0 &&
            g_slot_switch_polls < g_slot_switch_max_polls) {
        g_slot_switch_polls++;
        rt_timer_start(g_slot_switch_timer);
        return;
    }
    if (!g_slot_switch_settled) {
        g_slot_switch_settled = 1;
        rt_kprintf("[BTSLOT] switch: links idle, settle %dms before re-identify\n",
                   SLOT_SWITCH_SETTLE_MS);
        slot_switch_timer_arm(&g_slot_switch_timer, "slotsw",
                              slot_switch_poll_cb, SLOT_SWITCH_SETTLE_MS);
        return;
    }
    slot_switch_apply();
}

static void slot_switch_rsp_timeout_cb(void *param)
{
    if (g_slot_switch_phase == 2) {
        rt_kprintf("[BTSLOT] switch: identity rsp timeout (step=%u ble=%d bt=%d), continue\n",
                   (unsigned)g_slot_switch_ident_step,
                   (int)g_slot_switch_ble_addr_st, (int)g_slot_switch_bt_addr_st);
        slot_switch_finish();
    }
}

/* ===== 切槽/回连窗口的 PM IDLE 锁 =====
 * 窗口内持有 PM_SLEEP_MODE_IDLE，保证广播超时、回退白名单和经典重试定时器按真实时间跑。
 * v1.4.59 的 gtimer 换算已证明 rt_tick 一直准确（日志时间戳是 GTIMER 计数而不是 ms），
 * 之前加的 swbusy 忙等线程只是 15s 白白烧 HCPU，v1.4.60 删除。
 * 同理 LCPU 蓝牙睡眠也不是首次切槽失败的原因：v1.4.59 失败时旧链路 interval=6、
 * 切槽前一刻还在收 GATT 写响应，控制器明显在线；bt_sleep_control 一并撤掉。 */
#define SLOT_SWITCH_WAKE_WINDOW_MS  15000
#define SLOT_SWITCH_CLS_KICK_MS     8000
static rt_timer_t g_slot_switch_wake_tmr = RT_NULL;
static uint8_t g_slot_switch_wake_held = 0;

static void slot_switch_wake_release(void)
{
    if (!g_slot_switch_wake_held) return;
    g_slot_switch_wake_held = 0;
    if (g_slot_switch_wake_tmr) rt_timer_stop(g_slot_switch_wake_tmr);
    rt_pm_release(PM_SLEEP_MODE_IDLE);
    rt_kprintf("[BTSLOT] reconnect window: PM IDLE released\n");
}

static void slot_switch_wake_timeout_cb(void *param)
{
    slot_switch_wake_release();
}

static void slot_switch_wake_hold(uint32_t ms)
{
    uint8_t was_held = g_slot_switch_wake_held;
    if (!g_slot_switch_wake_held) {
        rt_pm_request(PM_SLEEP_MODE_IDLE);
        g_slot_switch_wake_held = 1;
    }
    if (!g_slot_switch_wake_tmr) {
        g_slot_switch_wake_tmr = rt_timer_create("swwake", slot_switch_wake_timeout_cb,
            RT_NULL, rt_tick_from_millisecond(ms),
            RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
        if (!g_slot_switch_wake_tmr) return;
    } else {
        rt_timer_control(g_slot_switch_wake_tmr, RT_TIMER_CTRL_SET_TIME,
                         &(rt_tick_t){rt_tick_from_millisecond(ms)});
    }
    rt_timer_start(g_slot_switch_wake_tmr);
    if (!was_held)   /* 提前持锁后的重复调用不重复刷日志 */
        rt_kprintf("[BTSLOT] reconnect window: hold PM IDLE %ums\n", (unsigned)ms);
}

/* 进入切槽前（发旧主机“全松”BLE 零报告之前）就提前持 PM IDLE。 */
void ble_app_slot_switch_wake_early(void)
{
    if (g_slot_switch_wake_held) return;
    slot_switch_wake_hold(SLOT_SWITCH_WAKE_WINDOW_MS);
}

/* 身份变更应答齐了(或超时)后：重建广播/白名单，发起目标槽经典回连 */
static void slot_switch_finish(void)
{
    if (g_slot_switch_phase == 3) return;
    g_slot_switch_phase = 3;
    if (g_slot_switch_rsp_timer) rt_timer_stop(g_slot_switch_rsp_timer);
    rt_kprintf("[BTSLOT] identity result: ble_addr=%d bt_addr=%d irk_step=%u\n",
               (int)g_slot_switch_ble_addr_st, (int)g_slot_switch_bt_addr_st,
               (unsigned)g_slot_switch_ident_step);

    { extern void classic_hid_set_ready(unsigned char);
      extern void classic_hid_set_linked(unsigned char);
      classic_hid_set_ready(0);
      classic_hid_set_linked(0); }
    g_hfp_connected = 0;
    g_phone_acl_up = 0;
    g_phone_acl_up_tick = 0;
    acl_up_watchdog_stop();
    memset(g_cls_peer_addr, 0, 6);
    memset(g_hid_env.peer_addr, 0, 6);
    slot_switch_clear_hid_conns();
    /* v1.4.69: 切槽不能残留旧槽的经典回连临时状态（入向守卫/主机宽限/退避/签名）。 */
    g_cls_fail_listen_until = 0;
    g_cls_last_fail_res = 0;
    g_cls_ble_relax_for_reconn = 0;
    cls_incoming_clear("slot switch");
    cls_cancel_host_grace("slot switch");
    hfp_incoming_clear("slot switch");
    g_cls_fast_hfp_session = 0;
    g_cls_out_auth_fail_cnt = 0;
    g_cls_last_acl_dir = 1;
    cls_set_short_page_timeout(0);
    g_cls_host_loss_sig = 0;
    g_cls_host_loss_tick = 0;
    g_cls_ble_lost_tick = 0;
    cls_retry_backoff_reset();
    g_hfp_conn_phase = 0;
    hfp_connect_timer = 0;

    g_standby_teardown = 0;
    /* 12-23 实测（槽位与设备类型不绑定，任一槽都可能是手机或电脑）：
     * - 手机响应 ADV_DIRECT_IND（约 0.45s 连上），但只发普通白名单广播时手机不自动回连；
     * - Windows HOGP 不响应定向广播，回退白名单后约 3.8s 连上。
     * 因此统一先发 1 轮定向 1.28s（覆盖手机快速回连），随后自动回退白名单普通广播
     * （Windows 再连），不再依赖槽号或经典蓝牙开关判断主机类型。
     * g_slot_switching 仍为 1，防止 delete 触发的旧 ADV_STOPPED 事件误走回退分支。 */
    if (ble_hid_is_ready()) {
        g_adv_direct_rounds_left = ADV_DIRECT_ROUNDS - 1;
        g_adv_direct_deadline = rt_tick_get() + rt_tick_from_millisecond(ADV_DIRECT_WINDOW_MS);
        adv_delete_and_start(1);       /* 先定向 1.28s，超时自动回退白名单 */
    } else {
        adv_retry_arm();
    }
    bt_multi_reset_link_state();      /* 旧槽 HFP 存活标记作废，新槽重新等待 BLE/HFP */
    bt_multi_led_stop_all();          /* 清旧槽断连事件可能起的旧色闪烁 */
    bt_multi_start_indication();
    g_slot_switching = 0;             /* 放开抑制，后续回连/回退正常执行 */
    slot_switch_wake_hold(SLOT_SWITCH_WAKE_WINDOW_MS);   /* v1.4.54: 回连窗口保持节拍准确 */
    bt_cls_autoconn_user_intent();    /* 目标槽按用户意图给足回连窗口 */
    /* v1.4.54: 不要立刻经典主动 page，先把 1.28s 定向 + 白名单广播让给 BLE 回连；
     * 主机 BLE 连上后 hfp_mgr 会走经典连接，若 8s 仍无 BLE 再来 page 经典。 */
    bt_cls_autoconn_kick_user(SLOT_SWITCH_CLS_KICK_MS);
    rt_kprintf("[BTSLOT] runtime switch DONE -> slot%u (no reboot, switch cost %ums)\n",
               g_slot_switch_target, (unsigned)(rt_tick_get() - g_slot_switch_t0));
    g_slot_switch_phase = 0;
}

/* 入口(由 bt_multi_hotkey_switch 调用，运行在按键线程)：发起原地切槽 */
int ble_app_switch_slot_runtime(uint8_t slot)
{
    uint8_t old_slot = bt_multi_get_slot();
    if (slot < 1 || slot > 3) return 0;
    if (g_slot_switching) return 1;          /* 已在切换中，按键事件已吞掉 */
    if (slot == old_slot) { ble_app_slot_switch_cancel_pre(); return 0; }

    g_slot_switching = 1;
    /* v1.4.69: 切槽开始时也清掉旧槽回连状态，避免旧链断开期间的守卫/宽限干扰新槽回连。 */
    g_cls_fail_listen_until = 0;
    g_cls_last_fail_res = 0;
    g_cls_ble_relax_for_reconn = 0;
    cls_incoming_clear("slot switch start");
    cls_cancel_host_grace("slot switch start");
    hfp_incoming_clear("slot switch start");
    g_cls_fast_hfp_session = 0;
    g_cls_out_auth_fail_cnt = 0;
    g_cls_last_acl_dir = 1;
    g_cls_host_loss_sig = 0;
    g_cls_host_loss_tick = 0;
    g_cls_ble_lost_tick = 0;
    cls_retry_backoff_reset();
    g_hfp_conn_phase = 0;
    /* v1.4.55: 切槽一开始就持 PM IDLE，让 poll 定时器与协议栈消息按真实节拍跑。 */
    slot_switch_wake_hold(SLOT_SWITCH_WAKE_WINDOW_MS);
    g_slot_switch_target = slot;
    g_slot_switch_t0 = rt_tick_get();
    g_slot_switch_polls = 0;
    {
        /* v1.4.60: 等待预算必须不短于当前监督超时 sup_to(×10ms)。
         * 外设主动断链是发 LL_TERMINATE_IND 等主机在下一个连接事件里隐式 ACK；
         * 电脑/手机空闲时可能收到后直接停发、不 ACK，SiFli 控制器就会一直等到
         * supervision timeout 才报 reason=8。旧版固定 3s 预算短于常见 5~6s sup_to，
         * 于是首按必然 abort(留在原槽)、等真正超时后第二次才成功。 */
        uint32_t sup_ms = (uint32_t)g_ble_cur_supvto * 10u;
        uint32_t budget_ms = sup_ms + 1200u;
        if (budget_ms < SLOT_SWITCH_MIN_POLL_MS) budget_ms = SLOT_SWITCH_MIN_POLL_MS;
        if (budget_ms > SLOT_SWITCH_MAX_POLL_MS) budget_ms = SLOT_SWITCH_MAX_POLL_MS;
        g_slot_switch_max_polls = (uint16_t)((budget_ms + SLOT_SWITCH_POLL_MS - 1) / SLOT_SWITCH_POLL_MS);
    }
    g_slot_switch_forced = 0;
    g_slot_switch_settled = 0;
    g_slot_switch_ble_disc_sent = 0;
    g_slot_switch_cls_disc_sent = 0;
    g_slot_switch_cleanup_done = 0;
    g_slot_switch_has_cls = 0;
    g_slot_switch_has_peer = 0;
    g_slot_switch_ident_step = 0;
    g_slot_switch_ble_addr_st = -2;
    g_slot_switch_bt_addr_st = -2;
    g_slot_switch_phase = 1;
    rt_kprintf("[BTSLOT] runtime switch: slot%u -> slot%u (disconnect + re-identify)\n",
               old_slot, slot);
    rt_kprintf("[BTSLOT] switch: old BLE link interval=%u sup_to=%u connected=%d wait_budget=%ums\n",
               (unsigned)g_ble_cur_interval, (unsigned)g_ble_cur_supvto,
               (int)g_hid_env.is_connected, (unsigned)(g_slot_switch_max_polls * SLOT_SWITCH_POLL_MS));
    if (g_hid_env.is_connected) {
        extern uint16_t gapc_get_conhdl(uint8_t con_idx);
        rt_kprintf("[BTSLOT] switch: ble idx=%u conhdl=0x%04X\n",
                   (unsigned)g_hid_env.conn_idx,
                   (unsigned)gapc_get_conhdl(g_hid_env.conn_idx));
    }

    g_standby_teardown = 1;                 /* 抑制旧链路断连事件里的自动广播 */

    /* 入口只保存旧地址并下发唯一一条 BLE disconnect；清理/停表/经典断开全部推迟到
     * poll 回调确认 BLE 真正断开后再做，避免影响已发出的 GAPC disconnect。 */
    const uint8_t *p = bt_cls_peer_addr();
    if (p) { memcpy(g_slot_switch_old_cls, p, 6); g_slot_switch_has_cls = 1; }
    if (bt_slot_get_addr(old_slot, g_slot_switch_old_peer)) g_slot_switch_has_peer = 1;

    if (g_hid_env.is_connected) {
        ble_gap_disconnect_t d;
        d.conn_idx = g_hid_env.conn_idx;
        d.reason = 0x16;
        rt_kprintf("[BTSLOT] disconnect old BLE idx=%u (only cmd)\n", (unsigned)g_hid_env.conn_idx);
        ble_gap_disconnect(&d);
        g_slot_switch_ble_disc_sent = 1;
    }

    slot_switch_timer_arm(&g_slot_switch_timer, "slotsw",
                          slot_switch_poll_cb, SLOT_SWITCH_POLL_MS);
    if (!g_slot_switch_timer) {
        rt_kprintf("[BTSLOT] switch: timer create failed, abort\n");
        slot_switch_wake_release();
        g_slot_switching = 0;
        g_standby_teardown = 0;
        return 0;
    }
    return 1;
}

/* (2026-10-12) 原"语音中 BLE 断开延迟广播 + 30s 软定时器兜底"实现已在此删除,
 * 改为 BLE_GAP_DISCONNECTED_IND 里立即 ble_app_wakeup_advertise()。理由见文件前部注释。 */

#ifdef FINSH_USING_MSH
#include <finsh.h>
/* 测试用：手动重启广播（断连后调用以验证按键唤醒路径）*/
static int adv_start(void)
{
    ble_app_wakeup_advertise();
    return 0;
}
MSH_CMD_EXPORT(adv_start, restart BLE advertising (for testing))

static int cmd_advstop(void)
{
    app_ble_stop_advertising();
    rt_kprintf("[DBG] advstop state=%u\n", (unsigned)g_app_advertising_context->state);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_advstop, advstop, stop BLE advertising (debug));

static int cmd_advdel(void)
{
    uint8_t ret = sibles_advertising_delete(g_app_advertising_context);
    rt_kprintf("[DBG] advdel ret=%u state=%u adv_idx=%u\n", (unsigned)ret,
               (unsigned)g_app_advertising_context->state, (unsigned)g_app_advertising_context->adv_idx);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_advdel, advdel, delete BLE advertising activity (debug));

/* 调试：直接调用 sibles_change_bd_addr 测试不同 type/method 的控制器应答 */
static int cmd_bdc(int argc, char **argv)
{
    if (argc < 3) {
        rt_kprintf("usage: bdc <type 0=BT 1=BLE> <method 0=ORIGIN 1=PRESERVE 2=CUSTOMIZE>\n");
        return 0;
    }
    int type = atoi(argv[1]);
    int method = atoi(argv[2]);
    bd_addr_t a;
    uint8_t test[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0xEA };
    memcpy(a.addr, test, 6);
    rt_kprintf("[DBG] bdc type=%d method=%d addr=%02x:%02x:%02x:%02x:%02x:%02x\n",
               type, method, a.addr[5], a.addr[4], a.addr[3], a.addr[2], a.addr[1], a.addr[0]);
    sibles_change_bd_addr((sibles_change_bd_addr_type_t)type,
                          (sibles_change_bd_addr_method_t)method, &a);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_bdc, bdc, test change_bd_addr type/method (debug));

/* 调试：向 sibles 提交静态随机地址，观察后续广播是否使用它 */
static int cmd_srand(void)
{
    struct {
        uint8_t addr_type;
        uint8_t addr[6];
    } __attribute__((packed)) r;
    uint8_t test[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0xEA };
    r.addr_type = 1;
    memcpy(r.addr, test, 6);
    sibles_set_random_addr(0, (uint8_t *)&r);
    rt_kprintf("[DBG] srand sent type=%u addr=ea:55:44:33:22:11\n", (unsigned)r.addr_type);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_srand, srand, set static random addr via sibles (debug));

static int cmd_randgen(void)
{
    uint8_t ret = ble_gap_generate_rand_addr(GAP_STATIC_ADDR);
    rt_kprintf("[DBG] randgen ret=%u\n", (unsigned)ret);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_randgen, randgen, generate random BLE addr (debug));

/* ★ 2026-10-12: 手动拆一次"挂空 eSCO"，用于语音后 A/B 测电流（一步定生死）。
 *
 * 背景：语音后 +0.3mA 排查到目前——HDIV 修好无效、bandgap(apw bg)无效、
 * `apw diff` 证明 HCPU 侧所有**使能位**语音后全是关的(10 个变化项全是分频/音量/
 * 延时选择等纯配置位，无害) ⇒ **问题不在 HCPU 可见的音频寄存器里，在 LCPU/控制器侧**。
 *
 * 首要假设(最早的判断，中途被一个弱证据误否，现重新启用)：
 *   语音结束时栈把 eSCO 从 0x7(音频中)退回 0x5
 *   (日志 `HF device_sco_state new_sate 0x 5, old_state 0x 7`)，重新生成一条
 *   "挂空 eSCO"(栈在 HFP 建立时自动 open 的那条) —— 它占经典蓝牙时隙，
 *   既让 ACL 语音后 **268s** 才回到 sniff(两次日志均实测到)，也让小核持续醒着。
 *   与 +0.3mA 的关联：`power.c:1581` 判据 "lcpu_sleep=0 ⇒ 电流必在 mA 级"，
 *   而 `PMUC.LPSYS_LDO/SWR.RDY` 语音前稳定 0、语音后偏 1(=LP 域在供电)，
 *   正是 `power.c:1447` 记录的"语音残留"签名。
 *
 * 用法：语音后电流 1.7-1.8mA 时敲 `hfp_teardown`，看电流是否掉回 1.4-1.5mA。
 *   · 掉了 ⇒ 实锤。接着把 re-arm 接回 SCO_DISCONNECTED，**必须带 sco_was_active 门控**
 *          （否则拆除动作自身引发的 SCO_DISCONNECTED 会再武装 → 自反馈死循环，已踩过）。
 *   · 没掉 ⇒ eSCO 排除，转向 LCPU 侧(用 lpstat 连续观察 lcpu_sleep)。 */
static int hfp_teardown(void)
{
    int ret;
    rt_kprintf("[HFP] manual teardown: g_hfp_connected=%d g_sco_active=%d g_vf_active=%d\n",
               g_hfp_connected, g_sco_active, g_vf_active);
    ret = bt_interface_audio_switch(1);   /* 1 = disconnect audio(eSCO) */
    rt_kprintf("[HFP] bt_interface_audio_switch(1) ret=%d (0=submitted)\n", ret);
    return 0;
}
MSH_CMD_EXPORT(hfp_teardown, tear down HFP audio(eSCO) once - A/B current test);
#endif

/* HFP timer（定义见文件前部：hfp_connect_timer_cb / hfp_*_schedule） */


/* ===== 连接态动态连接参数 (空闲优化 C) =====
 * 活跃(使用中): 低延迟 7.5~15ms, 保证空中鼠标跟手.
 * 空闲(静止): 放宽间隔 + slave latency, 大幅减少射频活动省电.
 * 由 main.c 的空闲/活跃状态机调用 (g_hid_env.conn_idx 为当前连接句柄).
 *
 * ⚠️ 节流(08-06 排查"蓝牙有害行为"): conn param update 需手机协商 1~2s 才生效,
 * 而空闲/活跃状态机切换最快 ~0.96s 一次(快速拿起放下设备) → 无节流时协商风暴、
 * 参数永远滞后。tighten/relax 共享 2s 节流窗; sco_quiet 不走节流(SCO 事件频率
 * 低且必须立即生效, 见下)。 */
#define CONN_PARAM_THROTTLE_MS 2000
static rt_tick_t g_last_conn_param_tick = 0;
static void conn_param_throttle_enter(void)
{
    /* ★ 12-31: 0 是“从未更新/刚清零以绕过节流”的哨兵，不能存成真实时间戳 0
     * （开机 rt_tick 恰好为 0 时调用 enter 会被误当哨兵，导致下一次不节流）。 */
    rt_tick_t now = rt_tick_get();
    g_last_conn_param_tick = now ? now : 1;
}
static int conn_param_throttled(void)
{
    /* ★ 12-31: 0 必须视为“未节流”。旧实现直接做 rt_tick_get()-0 < 2000：
     * 启动耗时优化后 BLE 在 1.8s 就连上，首轮 tighten（reapply/空鼠 ACTIVE 都会先清
     * tick=0 再调）被误判成“2s 内刚更新”而 SKIPPED → 主机不回 UPDATE_CONN_PARAM_IND
     * → g_ble_param_updated 不置位 → hfp_mgr 干等 HFP_BLE_STABLE_MS(3s) 才发 HFP，
     * 实测把 BLE->HFP 从 3.1s 拖到 6.4s。清零语义必须等价于“立即可发”。 */
    if (g_last_conn_param_tick == 0) return 0;
    return (rt_tick_get() - g_last_conn_param_tick)
           < rt_tick_from_millisecond(CONN_PARAM_THROTTLE_MS);
}

/* ★★ 11-28 通道切换后重设 BLE 连接参数。
 * 场景（用户）：从经典切到 BLE 通道，希望立刻把参数"拉上去"，而不是等下一次活动。
 * 反之从 BLE 切回经典，也应该立刻回到省电档（latency）。
 * 由 key_config_save_slot() 调用（配置写入的唯一落盘点）。
 * 内部缓存"上次生效的通道"，避免每次改键值都重发一次参数更新。 */
static uint8_t g_param_transport_applied = 0xFF;

/* ★ 12-23: BLE OTA 会话进行中 = 1。期间所有自动连接参数策略(tighten/relax/relax_idle/
 * sco_quiet/reapply/tighten 重试)必须让路: OTA 吞吐完全取决于连接间隔,
 * 由 ble_ota_service.c 在 START 时 ble_app_conn_param_ota_enter() 置位、结束/失败/断连时清除。 */
static volatile uint8_t g_ble_ota_conn_active = 0;

void ble_app_reapply_conn_param_by_transport(void)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }
    if (g_ble_ota_conn_active) return;        /* 12-23: OTA 会话锁定参数, 不重设 */
    extern uint8_t key_config_hid_transport(void);
    uint8_t t = key_config_hid_transport();
    if (t == g_param_transport_applied) return;
    uint8_t first = (g_param_transport_applied == 0xFF);
    g_param_transport_applied = t;
    if (!g_hid_env.is_connected) return;      /* 未连, 连上时自然会按通道取参数 */

    if (t == KEY_CONFIG_HID_CLASSIC) {
        ble_app_conn_param_relax_idle();      /* 经典: 回到 40~60ms + latency */
    } else {
        /* ★★★ 11-28 关键修正：这里**不能**用 by_activity()。
         * 它内部有 `if (air_mouse_is_active())` 判断 —— 而"刚连上/刚重启"这一刻
         * 鼠标还没被激活，于是收紧被跳过，链路一直停在主机的默认松参数。
         * 这正是用户实测的差异：
         *   使用中切换通道 → 鼠标活跃 → 收紧 → 顺畅；
         *   重启后再连     → 不活跃 → 不收紧 → 一直慢。
         * 这里直接强制收紧（先清节流），空闲后仍会由 relax 自动放松。 */
        g_last_conn_param_tick = 0;
        ble_app_conn_param_tighten();
    }
    if (!first)
        rt_kprintf("[BLE] 通道切换 -> %s, 已重设连接参数\n",
                   t == KEY_CONFIG_HID_CLASSIC ? "经典(省电档)" : "BLE(收紧)");
}

/* ★★ 11-28 收紧"重试"：主机偶尔不立刻接受参数更新请求。
 * 现象（用户）：BLE 通道下"有时候会有一会延迟、不跟手"。
 * 原因：tighten 只发一次请求；若主机这一轮没接受（排队/拒绝），链路继续停在
 *       空闲档 30~40ms，直到下一次活动才重发 ⇒ 那"一会"就是这段。
 * 处理：发完请求后起一个 400ms 的校验定时器，若届时 applied interval 仍 >20
 *       (=25ms，说明没收紧) 且鼠标仍活跃，就再请求一次，最多 4 次。
 *       一旦 applied <= 20 立即停止，不会反复骚扰主机。 */
static rt_timer_t g_tighten_chk_timer = RT_NULL;
static uint8_t g_tighten_retry = 0;

/* v1.4.69: 经典蓝牙回连窗口内，BLE 连接参数不要把 supervision timeout 压到
 * 400ms(40)。主机电脑蓝牙关闭/重启时，主机经典栈忙着重建 HFP/HID，BLE 侧
 * 可能短暂调度不过来；400ms 超时太短会直接 reason=8 二次掉线，把回连时间拖成
 * 几十秒。窗口内临时抬到 2s(200)，HFP 连上后由 restore 恢复为正常档。
 * 注意：supervision timeout 由主机/从机协商，这里只改设备请求值。 */
static uint16_t ble_conn_sup_to(uint16_t normal)
{
    if (cls_reconnect_window_active() && normal < CLS_RECONN_SUP_TO_MIN)
        return CLS_RECONN_SUP_TO_MIN;
    return normal;
}

static void tighten_check_cb(void *param)
{
    (void)param;
    if (!g_hid_env.is_connected) return;
    /* 12-23: OTA 会话期间绝不能把参数改回 7.5~15ms 并触发重试链 */
    if (g_ble_ota_conn_active) { g_tighten_retry = 0; return; }
    /* 12-31: 0x04 后的经典回连让步窗口内不重发 tighten */
    if (g_cls_ble_relax_for_reconn && cls_reconnect_window_active()) {
        g_tighten_retry = 0;
        return;
    }
    extern int air_mouse_is_active(void);
    extern int ble_app_touchpad_fast_link(void);
    if (!air_mouse_is_active() && !ble_app_touchpad_fast_link()) { g_tighten_retry = 0; return; }
    /* 12-22 高回报率: 首选 7.5ms(interval=6, 133Hz 时隙); 主机拒绝时在
     * 重试第 3 次起降级为 6~12(7.5~15ms) 保证至少回到 15ms(66.7Hz),
     * 避免主机不支持 7.5ms 时链路一直停在旧参数。 */
    if (g_ble_cur_interval <= 6 ||
        (g_ble_cur_interval <= 12 && g_tighten_retry >= 2)) {
        /* v1.4.60: 间隔已达标但 sup_to 还是主机默认 5~6s 时，补发一次 400ms 监督超时。
         * 只补一次(g_tighten_retry==0 时)，即使主机拒绝也不循环重试。 */
        if (g_ble_cur_supvto > 60 && g_tighten_retry == 0) {
            g_tighten_retry = 1;
            ble_gap_update_conn_param(BLE_GAP_CREATE_UPDATE_CONN_PARA(
                g_hid_env.conn_idx, 6, 6, 0, ble_conn_sup_to(40)));
            rt_kprintf("[BLE] param sup_to=%u too long -> request %ums once\n",
                       (unsigned)g_ble_cur_supvto, (unsigned)ble_conn_sup_to(40) * 10);
            if (g_tighten_chk_timer) {
                rt_timer_control(g_tighten_chk_timer, RT_TIMER_CTRL_SET_TIME,
                                 &(rt_tick_t){rt_tick_from_millisecond(400)});
                rt_timer_start(g_tighten_chk_timer);
            }
            return;
        }
        if (g_tighten_retry) {
            rt_kprintf("[BLE] param tighten verified: interval=%u (%u.%02ums, %s) sup_to=%u(%ums)\n",
                       g_ble_cur_interval,
                       (unsigned)(g_ble_cur_interval * 5 / 4),
                       (unsigned)(g_ble_cur_interval * 5 % 4 * 25),
                       g_ble_cur_interval <= 6 ? "7.5ms" : "fallback 15ms",
                       (unsigned)g_ble_cur_supvto, (unsigned)(g_ble_cur_supvto * 10));
            g_tighten_retry = 0;
        }
        return;
    }
    if (g_tighten_retry >= 4) {
        /* ★ 12-04 不再"永久放弃"：主机有时拒绝几轮之后又会接受。
         * 实测（用户）：长时间使用后参数卡在 50ms，鼠标慢到"用不了"，
         * 而日志只有一次 "given up"。改为：每 2 秒再试一轮，只要鼠标仍活跃。
         * 成功（applied<=25ms）会自动停止。 */
        rt_kprintf("[BLE] param tighten x4 refused, applied=%u -> retry in 2s\n",
                   g_ble_cur_interval);
        g_tighten_retry = 0;
        rt_timer_control(g_tighten_chk_timer, RT_TIMER_CTRL_SET_TIME,
                         &(rt_tick_t){rt_tick_from_millisecond(2000)});
        rt_timer_start(g_tighten_chk_timer);
        return;
    }
    g_tighten_retry++;
    {
        uint16_t imax = (g_tighten_retry >= 3) ? 12 : 6;
        ble_gap_update_conn_param(BLE_GAP_CREATE_UPDATE_CONN_PARA(
            g_hid_env.conn_idx, 6, imax, 0, ble_conn_sup_to(40)));
    }
    rt_kprintf("[BLE] param tighten retry %d (applied=%u, req=6..%u)\n",
               g_tighten_retry, g_ble_cur_interval, g_tighten_retry >= 3 ? 12 : 6);
    rt_timer_control(g_tighten_chk_timer, RT_TIMER_CTRL_SET_TIME,
                     &(rt_tick_t){rt_tick_from_millisecond(400)});
    rt_timer_start(g_tighten_chk_timer);
}

void ble_app_conn_param_tighten(void)
{
    if (!g_hid_env.is_connected) return;
    if (g_ble_ota_conn_active) return;        /* 12-23: OTA 会话锁定参数(15~30ms), 不收紧 */
    /* 12-31: 0x04 page timeout 后的经典回连让步窗口内不收紧（30~40ms 保持到
     * ACL 建起 / HFP 连上 / 窗口失效）。否则空鼠一动就会把 BLE 又拉回 7.5ms。
     * 窗口结束后自愈清标志，不影响后续正常跟手。 */
    if (g_cls_ble_relax_for_reconn) {
        if (cls_reconnect_window_active()) return;
        g_cls_ble_relax_for_reconn = 0;
    }
    /* ★★ 11-28 HID 走经典时，BLE 没有业务，**不收紧**（保持空闲档省电）。
     * 依据：经典通道下鼠标/键盘报文全走 BR/EDR，BLE 上只剩电池服务(60s 一次)
     * 和极少的 LED 状态，为它维持 15ms 连接纯属浪费（射频唤醒翻倍）。
     * 注意：一旦某槽改成 BLE 通道，这里会自动恢复收紧（读的是运行时配置）。 */
    {
        extern uint8_t key_config_hid_transport(void);
        extern uint8_t key_config_bt_flags(void);
        extern int ble_hid_mouse_ble_ready(void);
        /* 经典配置且主机没有 BLE HOGP 鼠标订阅(手机/纯经典) → BLE 无实时业务, 不收紧;
         * PC 双连时虽然配置是经典, 空中鼠标会自动走 BLE(见 ble_hid_mouse_use_ble),
         * 这里必须收紧 BLE 才能压到 15ms 让鼠标周期均匀。 */
        if (key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC &&
            !ble_hid_mouse_ble_ready()) {
            static uint8_t logged = 0;
            if (!logged) { logged = 1;
                rt_kprintf("[BLE] HID 走经典 -> BLE 保持空闲参数, 不收紧(省电)\n"); }
            return;
        }
    }
    if (conn_param_throttled()) {
        /* ★ 11-28 可观测：被节流挡掉时留痕。
         * 场景（用户实测）：空闲放久后拿起，一直"有点小跳"——如果这次收紧正好
         * 落在 relax 刚发出的 2 秒节流窗内，请求会被**静默丢弃**，链路一直停在
         * 空闲档（30~40ms），整段使用期都跳。原来这里没有任何日志，根本看不出。 */
        rt_kprintf("[BLE] param tighten SKIPPED (2s throttle, still idle interval)\n");
        return;
    }
    conn_param_throttle_enter();
    ble_gap_update_conn_param(BLE_GAP_CREATE_UPDATE_CONN_PARA(
        g_hid_env.conn_idx, 6, 6, 0, ble_conn_sup_to(40)));
    LOG_I("[BLE] conn param tightened (active: request 7.5ms, fallback 15ms)");
    /* 400ms 后校验是否真的生效；没生效就重试（主机偶发不立即接受） */
    if (!g_tighten_chk_timer) {
        g_tighten_chk_timer = rt_timer_create("tghtchk", tighten_check_cb, RT_NULL,
            rt_tick_from_millisecond(400),
            RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    }
    if (g_tighten_chk_timer) {
        rt_timer_control(g_tighten_chk_timer, RT_TIMER_CTRL_SET_TIME,
                         &(rt_tick_t){rt_tick_from_millisecond(400)});
        rt_timer_start(g_tighten_chk_timer);
    }
}

/* 12-20 触摸板模式(BLE 通道)需要稳定的低延迟链路:
 * 滑动手势默认 10ms/帧, 若 BLE 停在空闲档 50~100ms 连接间隔, 20 帧要排队 2 秒才发完,
 * 手机算出的速度极低 → 偶发"滑不动/被拉回"。触摸板模式下:
 *   · 不放松连接参数(relax/relax_idle 改为收紧);
 *   · 每次手势触发前若 interval 仍 >25ms 立即请求收紧;
 *   · 收紧重试也把触摸板模式视为"活跃", 直到协商成功。 */
int ble_app_touchpad_fast_link(void)
{
    extern uint8_t key_config_get_hid_mode(void);
    extern uint8_t key_config_hid_transport(void);
    return (key_config_hid_transport() != KEY_CONFIG_HID_CLASSIC)
        && (key_config_get_hid_mode() == KEY_CONFIG_HID_MODE_TP);
}

void ble_app_conn_param_touchpad_boost(void)
{
    if (!g_hid_env.is_connected) return;
    if (!ble_app_touchpad_fast_link()) return;
    if (g_ble_cur_interval != 0 && g_ble_cur_interval <= 20) return;  /* 已 <=25ms */
    g_last_conn_param_tick = 0;      /* 绕过 2s 节流: 每次滑动都要求低延迟 */
    ble_app_conn_param_tighten();
}

void ble_app_conn_param_relax(void)
{
    if (!g_hid_env.is_connected) return;
    if (g_ble_ota_conn_active) return;        /* 12-23: OTA 会话锁定参数, 不放松 */
    /* 12-31: 经典回连让步窗口内即使触摸板模式也走普通 relax（保持 30~40ms） */
    if (ble_app_touchpad_fast_link() &&
        !(g_cls_ble_relax_for_reconn && cls_reconnect_window_active())) {
        /* 触摸板模式: 空闲也不放宽(保持低延迟, 否则滑动会被慢连接间隔拖长) */
        g_last_conn_param_tick = 0;
        ble_app_conn_param_tighten();
        return;
    }
    if (conn_param_throttled()) return;   /* 2s 内刚更新过, 跳过(协商风暴防护) */
    conn_param_throttle_enter();
    /* 空闲态连接参数: interval **40~64(50~80ms)**, slave_latency 0, timeout 600(6s).
     *
     * ★★★ 11-06 调整: 原为 16~32(20~40ms)。原因是实测"进 Sniff 后电流在
     * 1.4 / 2.7 / 3.1mA 之间反复横跳"—— 1.4mA 是经典蓝牙 sniff 的底噪，
     * 而 **latency=0 ⇒ 手机每个连接事件从机都必须应答**，每 20~40ms 就有一次
     * 射频唤醒（≈1~2ms、数 mA），叠加在底噪上就成了这种脉冲式横跳。
     * 把间隔拉到 50~80ms，唤醒次数直接减半以上，平均电流显著下降。
     *
     * ⚠️ slave_latency 仍然必须为 0（不能靠它省电）：
     *   旧实现用 latency 4（可跳过 4 个连接事件），最坏每 5×100ms=500ms 才送达一次
     *   HID 报告。空中鼠标每 10ms 累积一帧位移，连接事件到来时控制器把 500ms 内
     *   攒的多帧一次性灌出 → 光标"跳变"；且 tighten 要等手机协商 1~2s 才生效，
     *   这期间持续跳变 → 用户感知"空闲→活跃卡顿跳变，过一两秒才正常"。
     *   ⇒ 用"拉长间隔"省电，不用 latency —— 前者只影响首帧延迟(50~80ms, 基本无感)，
     *     后者会造成可见的跳变。
     *
     * 数值换算: interval 单位 1.25ms ⇒ 40 = 50ms, 64 = 80ms。
     * timeout 600 = 6s，远大于 (1+latency)×interval×2 = 160ms，满足规范约束。 */
    /* ★★ 11-28 实测调整：50~80ms → **30~40ms(24~32)**。
     * 用户反馈："通道切到 BLE 后，静止久了再拿起来，鼠标跳跳的"。
     * 原因正是这里：50~80ms 意味着每秒只有 12~20 次连接事件，控制器会把这段时间
     * 累积的位移在事件到来时**一次性灌出** ⇒ 拾起后 1~2 秒（等 tighten 协商完成）
     * 光标一跳一跳；而协商本身还要 1~2s 才生效，两个延迟叠加。
     * 30~40ms 下每秒 25~33 次更新，跳变幅度减半以上，肉眼基本顺；
     * 功耗代价：唤醒次数从 ~15/s 增到 ~28/s，空闲电流会升一些（原先压到 50~80ms
     * 是为把 BLE 射频底噪压下去），但换来的是"拿起来就能用"。
     * 若后续更在意待机电流，可考虑按"空闲时长"分档（前 10s 用 30ms，之后回 60ms）。 */
    /* ★★ 11-28 按通道分流：HID 走经典时，BLE 上没有任何实时业务，
     * 可以用 **slave latency** 真正省电（跳过连接事件），而不只是拉长间隔。
     * 历史禁忌（务必保留在注释里）：latency 会造成"累积多帧一次性送达"，
     * 对 **BLE HID** 是灾难（光标跳变，实测 latency 4 → 最坏 500ms 才送达）。
     * 但 HID 走经典时 BLE 只剩电池服务(60s 一次)和极少 LED 状态，
     * 200~300ms 的延迟完全无感 ⇒ 安全。
     * 数值：interval 32~48 = 40~60ms，latency 4 ⇒ 实际应答 ~200~300ms 一次；
     * supervision timeout 800(1s) 需 > 2×(1+latency)×interval = 600ms，留余量。 */
    {
        extern uint8_t key_config_hid_transport(void);
        extern int ble_hid_mouse_ble_ready(void);
        if (key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC &&
            !ble_hid_mouse_ble_ready()) {
            ble_gap_update_conn_param(BLE_GAP_CREATE_UPDATE_CONN_PARA(
                g_hid_env.conn_idx, 32, 48, 4, 800));
            LOG_I("[BLE] conn param relaxed (classic HID: 40~60ms, latency 4)");
        } else {
            uint16_t sup = ble_conn_sup_to(40);
            ble_gap_update_conn_param(BLE_GAP_CREATE_UPDATE_CONN_PARA(
                g_hid_env.conn_idx, 24, 32, 0, sup));
            LOG_I("[BLE] conn param relaxed (idle: 30~40ms, latency 0, sup_to %ums%s)",
                  (unsigned)sup * 10, (sup != 40) ? " classic-reconnect clamp" : "");
        }
    }
}

/* v1.4.69: 经典蓝牙回连成功（HFP up）后恢复 BLE 连接参数：
 * 重连窗口内为避免 BLE 400ms 超时二次掉线，把 sup_to 临时抬到 2s；现在经典已通，
 * 按当前活动策略重新请求一次正常参数（活跃→收紧 400ms；空闲→relax 400ms/经典800）。 */
void ble_app_conn_param_restore_after_cls_reconnect(void)
{
    g_cls_ble_relax_for_reconn = 0;
    if (!g_hid_env.is_connected || g_ble_ota_conn_active) return;
    {
        extern int air_mouse_is_active(void);
        g_last_conn_param_tick = 0;   /* 绕过 2s 节流，确保 sup_to 恢复请求真的发出去 */
        if (air_mouse_is_active() || ble_app_touchpad_fast_link())
            ble_app_conn_param_tighten();
        else
            ble_app_conn_param_relax();
    }
}

/* 空闲深睡: 强制放松 BLE 连接间隔(绕过 2s 节流), 削 BLE 射频基线功耗.
 * 由 main.c 空中鼠标进入空闲态(air_mouse_set_active idle 分支)调用一次.
 * 拿起/移动时由 air_mouse_set_active(active) 内部 ble_app_conn_param_tighten
 * 恢复跟手(协商 1~2s 延迟, 可接受). 与 SCO 期间 sco_quiet 不同, 此处仅在
 * 【无通话空闲】生效, latency 保持 0 防光标跳变. */
void ble_app_conn_param_relax_idle(void)
{
    if (!g_hid_env.is_connected) return;
    if (g_ble_ota_conn_active) return;        /* 12-23: OTA 会话锁定参数, 不放松 */
    /* 绕过 2s 节流: 空闲意图应立刻生效. 否则会被进入空闲前不久那次
     * tighten(拿起/连接时的低延迟请求)挡在 2s 节流窗外, 导致 relax 不执行,
     * 空闲态 BLE 仍钉在 7.5~15ms. 进入空闲 = 已停止移动 ≥0.96s, 不存在
     * "刚 tighten 又立刻 relax 的协商风暴"风险. */
    g_last_conn_param_tick = 0;
    ble_app_conn_param_relax();
}

/* 按当前活动状态恢复 BLE 连接参数 (SCO 断开/HFP 恢复时调用):
 * 空中鼠标活跃 → tighten(7.5~15ms 跟手); 空闲 →【不 relax】保持当前参数。
 * 背景: SCO 断开后若无条件 relax, 活跃态鼠标被降到 25Hz 报告 → 快速移动
 * 掉帧。参数更新需手机协商 1~2s, 因此必须一开始就按活跃态收紧。
 * 空闲分支不 relax 的原因见 main.c air_mouse_set_active(08-07 定案):
 * 空闲 relax(20~40ms) 后"拿起即用"需协商 1~2s 才收紧, 期间帧率 25~50Hz
 * → 移动一卡一卡(掉帧); 空闲省电由 IMU 降频 + LIGHT 锁释放承担。 */
extern int air_mouse_is_active(void);
void ble_app_conn_param_by_activity(void)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }
    if (g_ble_ota_conn_active) return;        /* 12-23: OTA 会话锁定参数(ota_exit 先清标志再调本函数) */
    /* 紧急恢复路径(SCO 断开/语音结束): 绕过 2s 节流立即恢复跟手参数,
     * 避免短通话(<2s)后鼠标仍停留在 sco_quiet 的 40~80ms。 */
    g_last_conn_param_tick = 0;
    extern int ble_app_touchpad_fast_link(void);
    if (air_mouse_is_active() || ble_app_touchpad_fast_link())
        ble_app_conn_param_tighten();
}

/* ★ 12-23 蓝牙 OTA 会话的连接参数锁 (由 ble_ota_service.c 的 START/结束/断连调用)。
 * - 进入: 固定请求 7.5~15ms、latency 0、监督超时 6s。
 *   实测: 请求 15~30ms 时才 1.4KB/s(1MB 要 12 分钟), 且 HID 活跃态本来就是 7.5ms;
 *   OTA 反而降到 30ms 是倒退 —— 改为请求 6..12(7.5~15ms)。
 * - 同时重新请求 DLE(251 字节 LL PDU): 不开 DLE 一个 360B 的 ATT 写会被拆成 18 个
 *   27B LL 包, 实测吞吐只有 ~3KB/s; 打开后每包 251B。
 * - 同时持一把 PM_SLEEP_MODE_IDLE 锁: 4KB 扇区擦/写是长阻塞, 不允许中途掉进 DEEP。
 * - 退出: 释放 IDLE 锁, 按当前活动恢复(tighten 或 relax)。 */
/* 12-29 蓝牙 OTA 5:28 提速：进入会话时不再把 CONN_UPDATE / DLE / PHY_UPDATE
 * 三个 LL 过程背靠背一起发（控制器/Windows 只允许一个过程在途，后发的会被拒绝，
 * 实际仍停在空闲档 40~60ms×latency4≈150~300ms/包 → 3.3KB/s）。
 * 改为分步串行：先 DLE(251B) → 120ms 后连接参数 7.5ms → 470ms 后 2M PHY
 * → 870ms 校验实际间隔，若仍 >15ms 再退一步请求 7.5~15ms。 */
static rt_timer_t g_ota_link_timer = RT_NULL;
static uint8_t g_ota_link_stage = 0;
static uint8_t g_ota_link_conn_idx = 0;

static void ota_link_stage_cb(void *p)
{
    (void)p;
    if (!g_ble_ota_conn_active || !g_hid_env.is_connected)
        return;
    if (g_ota_link_stage == 0) {
        /* 上一步（DLE）已完成，协商连接间隔：先固定 7.5ms */
        ble_gap_update_conn_param(BLE_GAP_CREATE_UPDATE_CONN_PARA(g_ota_link_conn_idx, 6, 6, 0, 600));
        rt_kprintf("[BLE OTA] link stage: conn param req 7.5ms\n");
        g_ota_link_stage = 1;
        rt_timer_control(g_ota_link_timer, RT_TIMER_CTRL_SET_TIME, &(rt_tick_t){rt_tick_from_millisecond(350)});
        rt_timer_start(g_ota_link_timer);
    } else if (g_ota_link_stage == 1) {
        /* 连接参数过程完成后请求 2M PHY（Wi-Fi/BT 支持则吞吐再提速，失败无副作用） */
        ble_gap_update_phy_t phy;
        phy.conn_idx = g_ota_link_conn_idx;
        phy.tx_phy = GAP_PHY_LE_2MBPS;
        phy.rx_phy = GAP_PHY_LE_2MBPS;
        phy.phy_opt = 0;
        ble_gap_update_phy(&phy);
        rt_kprintf("[BLE OTA] link stage: 2M PHY req\n");
        g_ota_link_stage = 2;
        rt_timer_control(g_ota_link_timer, RT_TIMER_CTRL_SET_TIME, &(rt_tick_t){rt_tick_from_millisecond(400)});
        rt_timer_start(g_ota_link_timer);
    } else if (g_ota_link_stage == 2) {
        /* 校验协商结果；若主机没接受 7.5ms，退到 7.5~15ms 再试一次，并补一次 DLE */
        if (g_ble_cur_interval == 0 || g_ble_cur_interval > 12) {
            ble_gap_update_conn_param(BLE_GAP_CREATE_UPDATE_CONN_PARA(g_ota_link_conn_idx, 6, 12, 0, 600));
            rt_kprintf("[BLE OTA] link stage: conn retry 7.5~15ms (cur_interval=%u)\n",
                       (unsigned)g_ble_cur_interval);
        } else {
            rt_kprintf("[BLE OTA] link stage: applied interval=%u units (%u ms)\n",
                       (unsigned)g_ble_cur_interval, (unsigned)g_ble_cur_interval * 125 / 100);
        }
        {
            ble_gap_update_data_len_t dl;
            dl.conn_idx = g_ota_link_conn_idx;
            dl.tx_octets = 251;
            dl.tx_time = 2120;
            ble_gap_update_data_len(&dl);
        }
        g_ota_link_stage = 3;
    }
}

void ble_app_conn_param_ota_enter(uint8_t conn_idx)
{
    if (!g_hid_env.is_connected) return;
    if (g_ble_ota_conn_active) return;
    g_ble_ota_conn_active = 1;
    g_ota_link_conn_idx = conn_idx;
    g_ota_link_stage = 0;
    g_tighten_retry = 0;
    g_last_conn_param_tick = 0;               /* 绕过 2s 节流 */
    rt_pm_request(PM_SLEEP_MODE_IDLE);
    /* 第一步先单独请求 DLE(251B)，避免与连接参数更新同时发起被拒 */
    {
        ble_gap_update_data_len_t dl;
        dl.conn_idx = conn_idx;
        dl.tx_octets = 251;
        dl.tx_time = 2120;
        ble_gap_update_data_len(&dl);
    }
    if (!g_ota_link_timer) {
        g_ota_link_timer = rt_timer_create("otalk", ota_link_stage_cb, RT_NULL,
            rt_tick_from_millisecond(120),
            RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    }
    if (g_ota_link_timer) {
        rt_timer_control(g_ota_link_timer, RT_TIMER_CTRL_SET_TIME,
                         &(rt_tick_t){rt_tick_from_millisecond(120)});
        rt_timer_start(g_ota_link_timer);
    }
    rt_kprintf("[BLE OTA] conn param locked: staged DLE 251B -> 7.5ms -> 2M PHY\n");
}

void ble_app_conn_param_ota_exit(void)
{
    if (!g_ble_ota_conn_active) return;
    g_ble_ota_conn_active = 0;
    g_ota_link_stage = 0;
    if (g_ota_link_timer)
        rt_timer_stop(g_ota_link_timer);
    rt_pm_release(PM_SLEEP_MODE_IDLE);
    if (g_hid_env.is_connected) {
        extern volatile uint8_t g_vk_bt_disabled;
        if (!g_vk_bt_disabled) {
            /* 恢复 1M PHY（2M 仅 OTA 用，日常保持 1M 距离/功耗） */
            {
                ble_gap_update_phy_t phy;
                phy.conn_idx = g_hid_env.conn_idx;
                phy.tx_phy = GAP_PHY_LE_1MBPS;
                phy.rx_phy = GAP_PHY_LE_1MBPS;
                phy.phy_opt = 0;
                ble_gap_update_phy(&phy);
            }
            extern int ble_app_touchpad_fast_link(void);
            g_last_conn_param_tick = 0;
            if (air_mouse_is_active() || ble_app_touchpad_fast_link())
                ble_app_conn_param_tighten();
            else
                ble_app_conn_param_relax();
        }
    }
    rt_kprintf("[BLE OTA] conn param lock released\n");
}

/* 通话(SCO)期间 BLE 参数：尽量安静以避开与 SCO 争抢同一 2.4GHz 射频。
 * BLE 与经典蓝牙 SCO 语音流共用片上射频；SCO 是实时流、对丢包极敏感。
 * 通话中鼠标发包已被抑制(mouse_send_thread g_sco_active 门控) → BLE 只剩
 * 空事件, 占射频极短 → 间隔不必像早期(有数据时)那样拉到 100~200ms。
 * 40~80ms 折中: ① 空事件频率低, 不饿 SCO 上行(uplink full 根因规避);
 * ② 语音结束瞬间 BLE 参数协商收紧(1~5s)前, 鼠标报告仍有 12~25Hz,
 *    跟手性远好于 100~200ms(5~10Hz) → 消除"语音结束后鼠标有点延迟"。
 * 监督超时 3200(32s) 保持: 低频期容忍整段通话射频饥饿防断连。 */
/* 延迟版：避开经典链路 SLC 建立窗口（见 VF active 处的注释） */
static rt_timer_t g_sco_quiet_timer = RT_NULL;
static void sco_quiet_timer_cb(void *p)
{
    (void)p;
    /* 12-23: Windows PC 的 HFP AG 一连接就会上报 VF active（即使没有语音/SCO），
     * 800ms 延迟后这里会把 BLE 参数改成 75ms/监督超时 32s。实测此时断开 BLE
     * 会被 GAPC 拒绝(0x43)且旧链路要等 32s 超时才释放，切槽回连极慢。
     * 只有 SCO 真的建立(g_sco_active=1)才需要 SCO-quiet；真正的语音开始时
     * BT_NOTIFY_COMMON_SCO_CONNECTED 分支也会调用 ble_app_conn_param_sco_quiet()。 */
    if (!g_sco_active) {
        g_sco_quiet_on = 0;
        rt_kprintf("[HFP] SCO-quiet delayed skipped: no active SCO (stale VF flag)\n");
        return;
    }
    ble_app_conn_param_sco_quiet();
}
void ble_app_conn_param_sco_quiet_delayed(uint32_t ms)
{
    if (!g_hid_env.is_connected) return;
    if (g_sco_quiet_on) return;                 /* 本次语音已协商过 */
    if (!g_sco_quiet_timer) {
        g_sco_quiet_timer = rt_timer_create("scoq", sco_quiet_timer_cb, RT_NULL,
            rt_tick_from_millisecond(ms),
            RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    }
    if (g_sco_quiet_timer) {
        rt_timer_control(g_sco_quiet_timer, RT_TIMER_CTRL_SET_TIME,
                         &(rt_tick_t){rt_tick_from_millisecond(ms)});
        rt_timer_start(g_sco_quiet_timer);
        rt_kprintf("[HFP] SCO-quiet BLE 协商推迟 %dms(避开 SLC 建立)\n", (int)ms);
    }
}

void ble_app_conn_param_sco_quiet(void)
{
    if (!g_hid_env.is_connected) return;
    if (g_ble_ota_conn_active) return;        /* 12-23: OTA 会话锁定参数; 语音结束后的 by_activity 也会被门控 */
    /* ★ 2026-10-12: 一次语音只协商一次(见 g_sco_quiet_on 注释)。 */
    if (g_sco_quiet_on) return;
    g_sco_quiet_on = 1;
    /* 11-04: 按用户要求恢复为 40~80ms(32~64)，给 SCO 让更多射频余量。
     * 历史: 10-30 曾改成与空闲一致的 20~40ms(16~32)，理由是实测主机不按
     * 32~64 下发(applied 一直停在 30=37.5ms)，那版意图从未真正生效。
     * ⚠️ 若这次观察到 applied 仍停在 30 左右，说明主机(手机/PC)自身限制，
     *    不是固件没请求 —— 以日志 `[BLE] conn param applied:` 为准。
     * timeout 仍保留 3200(32s): 它才是真正生效、且防 reason 8 断连的那一项。 */
    ble_gap_update_conn_param(BLE_GAP_CREATE_UPDATE_CONN_PARA(
        g_hid_env.conn_idx, 32, 64, 0, 3200));
    LOG_I("[BLE] conn param SCO-quiet (40~80ms, to 32s)");
}

static int ble_hid_event_handler(uint16_t event_id, uint8_t *data, uint16_t len, uint32_t context)
{
    switch (event_id) {
    case BLE_POWER_ON_IND:  // 电源开启指示事件
        if (g_hid_env.mb_handle) rt_mb_send(g_hid_env.mb_handle, BLE_POWER_ON_IND);
        break;
    case SIBLES_CHANGE_BD_ADDR_RSP: {   /* 12-23: 运行中切槽改 BD_ADDR 应答 */
        sibles_change_bd_addr_rsp_t *rsp = (sibles_change_bd_addr_rsp_t *)data;
        int st = rsp ? (int)rsp->status : -1;
        if (g_slot_switch_phase == 2 && g_slot_switch_ident_step == 1) {
            rt_kprintf("[BTSLOT] BT BD addr change rsp=%d\n", st);
            g_slot_switch_bt_addr_st = (int8_t)st;
            if (st != 0)
                rt_kprintf("[BTSLOT] WARN: BT BD addr change failed=%d\n", st);
            if (g_slot_switch_phase == 2) {
                /* v1.4.50: 不再运行中改 BLE public/static random 地址；
                 * 直接设置目标槽 IRK，广播时用 RPA(GAPM_GEN_RSLV_ADDR)。 */
                g_slot_switch_ident_step = 3;
                g_slot_switch_ble_addr_st = 0;
                ble_gap_set_irk(&g_slot_switch_irk);
            }
        } else if (g_slot_switch_phase == 2 && g_slot_switch_ident_step == 2) {
            rt_kprintf("[BTSLOT] BLE BD addr change rsp=%d\n", st);
            g_slot_switch_ble_addr_st = (int8_t)st;
            if (st != 0)
                rt_kprintf("[BTSLOT] WARN: BLE BD addr change failed=%d (adv will use old address)\n", st);
            g_slot_switch_ident_step = 3;
            ble_gap_set_irk(&g_slot_switch_irk);
        } else {
            rt_kprintf("[BTSLOT] BD addr change rsp=%d (unexpected step=%u)\n",
                       st, (unsigned)g_slot_switch_ident_step);
        }
        break;
    }
    case BLE_GAP_SET_IRK_CNF: {         /* 12-23: 运行中切槽改 IRK 应答 */
        uint8_t *st = (uint8_t *)data;
        int v = st ? (int)*st : -1;
        rt_kprintf("[BTSLOT] SET_IRK cnf=%d\n", v);
        if (g_slot_switch_phase == 2 && g_slot_switch_ident_step == 3) {
            if (v != 0)
                rt_kprintf("[BTSLOT] WARN: SET_IRK failed=%d\n", v);
            slot_switch_finish();
        }
        break;
    }
    case BLE_GAP_CONNECTED_IND: {   // BLE GAP（通用访问配置文件）连接事件
        ble_gap_connect_ind_t *ind = (ble_gap_connect_ind_t *)data;
        uint8_t host_restart_grace = 0;
        g_hid_env.conn_idx = ind->conn_idx;
        g_hid_env.is_connected = 1;
        g_ble_cur_interval = 40;   /* 新连接参数未知: 置保守 50ms, 首次参数协商事件修正 */
        ble_ota_on_connected(ind->conn_idx);   /* 12-23: 重置 BLE OTA 通道状态(MTU 等) */
        /* ★ 12-18 回退 1.3.18 的“连接清 0、等 CCCD 写回调再置 1”：它破坏了绑定回连！
         * 实测小米(Android 13)重连日志: bta_hh_security_cmpl 打印 "discovery has been
         * done for HID service"（走 GATT 缓存，bta_hh_le_open_cmpl 直接完成），
         * 不会重发 Read Report Map，也不会执行 bta_hh_le_write_rpt_clt_cfg 重写
         * CCCD —— Android/核心规范对绑定设备把 CCCD 订阅状态视为“跨连接持久”，
         * 由外设保留上次订阅结果。若连接时清 0，主机不重写 CCCD，固件就永远
         * 不发键盘/鼠标通知（1.3.18 设备重启回连后按键失效的根因）。
         * 绑定的主机首次配对会正常写 CCCD；未绑定阶段置 1 也无害（主机未订阅会
         * 丢弃 ATT 通知，不会误触发输入）。所以连接即置 1 = 保留“已订阅”语义。 */
        g_hid_env.kb_ntf_enabled = 1;
        g_hid_env.ms_ntf_enabled = 1;
        g_hid_env.cons_ntf_enabled = 1;
        g_hid_env.tp_ntf_enabled = 1;     /* 12-19: 触摸屏报告(ID 5), 语义同键鼠(绑定主机订阅跨连接持久) */
        g_hid_env.bas_ntf_enabled = 1;
        memset(g_hid_env.last_touch_report, 0, sizeof(g_hid_env.last_touch_report));
        memcpy(g_hid_env.peer_addr, ind->peer_addr.addr, 6);
        /* v1.4.69: BLE 回连成功。如果上一次是 BLE+经典几乎同时掉线(主机蓝牙关闭/
         * 重启的典型特征)，进入 25s“主机回连监听窗口”：50% 占空比 + 交织 page scan
         * 等主机先来 ACL，期间设备不抢发 page/HFP、也不发 disconnect。Windows 短关
         * 约 6s、长关约 22s 才来 page，25s 都能接住；超时没来才走设备主动兜底。
         * v1.4.72: 同时置 host-restart 会话标记，后续主机入向 ACL 起来若 2s 内
         * 还没建 HFP，立即在已有 ACL 上补连 HFP（不再等 20s）。 */
        cls_incoming_clear("ble connected");
        {
            extern unsigned char classic_hid_linked(void);
            extern unsigned char classic_hid_ready(void);
            uint8_t boot_first_now = !g_boot_first_connect;
            uint8_t slot = bt_multi_get_slot();
            uint32_t cod = hfp_peer_cod_value();
            uint8_t cod_major = (uint8_t)((cod >> 8) & 0x1F);
            uint8_t bonded = hfp_peer_is_bonded(g_hid_env.peer_addr);
            uint8_t host_loss_recent =
                (g_cls_host_loss_sig && g_cls_host_loss_tick &&
                 (rt_tick_get() - g_cls_host_loss_tick) <= rt_tick_from_millisecond(CLS_HOST_LOSS_RECENT_MS));
            /* v1.4.76: 实测 v1.4.75 日志：电脑蓝牙保持开着、只重启设备时，Windows
             * 25s 内不会主动来 page（它只在蓝牙刚开关的重连流程里主动连）；boot-first
             * 一味监听只会白等 25s，之后主动连还遇到 res=0x22。
             * 因此 boot-first 恢复“立刻主动连”，只有 host-restart 签名才进监听窗口。
             * 仍给 boot-first 置 fast-hfp 会话标记：主机主动进来建了 ACL 却迟迟
             * 不建 HFP 时，2s 看门狗立即在已有 ACL 上补连。 */
            if (boot_first_now && bonded)
                rt_kprintf("[CLS] boot-first slot%u -> active connect (COD=0x%06x major=%u)\n",
                           slot, (unsigned)cod, (unsigned)cod_major);
            if (cls_enabled() && !bt_multi_is_pairing_window() && !g_hfp_connected &&
                bonded && !g_stale_bond_cleared &&
                !classic_hid_linked() && !classic_hid_ready() && host_loss_recent) {
                cls_begin_host_grace("previous host link lost", CLS_HOST_GRACE_MS);
                host_restart_grace = 1;
            }
            if (boot_first_now && bonded && cls_enabled()) {
                if (g_br_ready) {
                    g_cls_fast_hfp_session = 1;
                    cls_set_short_page_timeout(1);
                } else {
                    /* v2.0.4: 经典栈未就绪，先记下 boot-first，等 BT_STACK_READY 再设 */
                    g_cls_pending_boot = 1;
                    rt_kprintf("[CLS] classic stack not ready -> defer boot-first fast-HFP setup\n");
                }
            }
        }
        g_cls_host_loss_sig = 0;
        g_cls_host_loss_tick = 0;
        g_cls_ble_lost_tick = 0;
        g_cls_ble_relax_for_reconn = 0;   /* 12-31: 新 BLE 会话不继承上一轮经典让步窗口 */
        g_cls_last_fail_res = 0;
        cls_retry_backoff_reset();
        g_hfp_conn_phase = 0;
        rt_kprintf("[BLE HID] connected idx=%d\n", ind->conn_idx);
        /* 新 BLE 连接先清运行时主机兼容标记，等本次 Pairing Request 再按对端地址类型判定；
         * 已配对回连走槽内存档经典 key，不依赖该标记。 */
        g_host_bredr_ctkd_ok = 0;
        if (g_br_ready)
            ble_app_sync_classic_key("ble connected");
        else
            rt_kprintf("[CLS] classic stack not ready -> skip key sync at BLE connect (defer to BT_STACK_READY)\n");

        /* ★ 11-26 最终定案（用户选择）：配对模式对老设备**不打断**。
         * 曾经试过两版"拒绝/清密钥"方案，都会让老设备被踢一次再重配，用户不接受。
         * 现在配对模式只做两件事：① 广播关白名单（任何设备可连）② 可被发现。
         * 已配对设备连上来照常使用；要重置配对请在主机端删除设备，或换一个槽位。 */
        /* 三设备切换(方案B): 不再有"配对模式拒绝已配对设备"逻辑 —— 每槽独立
         * BD_ADDR, 其他地址下的设备看不见本槽广播, 不存在抢配; 任何设备都可
         * 连接(已配对→直接连/回连, 未配对→走 create_bond/等配对)。 */
        /* 三设备切换: 记录当前槽位地址 + 熄灭槽位指示 LED */
        bt_multi_on_connected();
        /* ★ 11-28 每次连接都按"当前槽配置的通道"重设一次 BLE 参数：
         * 开机后配置是从 flash 读的，这里再对齐一次，保证
         *   BLE 通道 → 立刻收紧到 7.5~15ms（跟手）
         *   经典通道 → 立刻回到 40~60ms + latency（省电）
         * 不依赖"上次是否切换过"，重启/换槽都成立。 */
        { extern void ble_app_reapply_conn_param_by_transport(void);
          ble_app_reapply_conn_param_by_transport(); }
        /* 设备侧无 bond(设备 KVDB 被清/首次连接/主机密钥 stale): 已配对主机回连
         * 会因加密找不到 LTK 被断开(reason 19)。⚠️ 不主动 create_bond —— Windows
         * 拒绝设备主动重配(op10 GAPC_BOND ret66), 且延迟定时器会干扰 Windows
         * 正常发起的配对流程(两次配对冲突 → 槽2 反复断连实测)。
         * 正确做法: 交主机侧处理(主机删除旧设备后重新配对, 由主机发起)。 */
        if (!hfp_peer_is_bonded(g_hid_env.peer_addr)) {
            rt_kprintf("[BLE HID] not bonded (device key missing): "
                       "re-pair from host (delete device on host & pair again)\n");
        }
        power_set_bt_connected(1);
        slot_switch_wake_release();   /* v1.4.54: BLE 已回连，释放切槽回连 PM 锁 */
        adv_grace_stop();    /* 已(回)连成功，取消宽限窗口计时，避免 60s 后误停广播 */
        air_mouse_start();   /* 阶段1：连接即启动 IMU；内部 air_mouse_set_active(1) 负责
                                持有 LIGHT 锁 + 收紧连接参数(空闲优化 A/C/B 的活跃态) */
        enc_start();         /* 连接即启动编码器轮询（断连时 enc_stop 已停），解封此前睡眠阻断 */
        g_ble_conn_tick = rt_tick_get();   /* 计时起点: BLE 连上 */
        g_hfp_connect_dir = 0;             /* 默认设备抢发; 手机若先来连(ACL dir=1)会被改写 */
        /* HFP 连接策略(08-22 整改): 设备永远【抢先】主动发起, 抢在手机前面
         * 把 HFP 建好(详见 hfp_mgr 线程)。代价: 设备发起 ACL(dir=0) → 被切
         * slave → 比 master 多耗 ~0.3mA(硬件特性); 为换取 1-2s 快连, 接受此
         * 额外功耗。手机若抢先来连(dir=1)由 g_phone_acl_up 守卫, 设备不插手。
         * 首次配对(未 bonded)设备无 key, mgr 不唤醒, 只等手机 CTKD 派生后来连。 */
        /* 三设备切换: 配对窗口内(新设备 BLE 已连、配对尚未完成)经典蓝牙保持关闭,
         * 防已配对设备趁 page scan 从 BR/EDR 抢连 HFP; 配对成功后恢复(PAIRING_SUCCEED)。 */
        /* ★ 11-26 配对模式保持可被寻呼（page scan）；★ 12-19 起不再开 inquiry scan：
         * 见 BT_STACK_READY 处整改注释 —— Windows「新设备」只保留 BLE 一条。
         * BLE 连上后主机已拿到地址（BLE 地址=公共 BD_ADDR）与 CTKD 派生的经典密钥，
         * 经典侧只要可被 page 就能完成 HID/HFP 绑定，不需要在经典 inquiry 里可见。 */
        /* ★ 经典蓝牙关闭(BLE-only): 不启动 page scan 窗口、不唤醒 hfp_mgr、不排
         * HFP 兜底连接。1.3.13 现场日志显示 BLE 稳定后 page scan 软定时器仍触发
         * "fallback active HFP connect" → HFP connect attempt，属多余 RF 活动
         * 且在手机只显示"已保存"时误导排查。 */
        if (!cls_enabled()) {
            g_boot_first_connect = 1;
            rt_kprintf("[HID] BLE connected, classic disabled -> skip HFP/page scan\n");
            break;
        }
        if (!g_br_ready) {
            /* v2.0.4: 经典栈未就绪，绝不能在这里调 set_scan_mode / 开 pscan 定时器 /
             * 唤醒 HFP(会提前碰闭源经典栈，导致之后出向 ACL 的安全请求被短路)。
             * 全部挂起，BT_STACK_READY 后由 g_cls_pending_ready 补做。 */
            g_cls_pending_ready = 1;
            rt_kprintf("[CLS] BLE connected before BT stack ready -> defer classic scan/HFP init\n");
            break;
        }
        vk_set_scan_mode(0, 1);         /* 仅可连接（page scan），不开放经典 inquiry */
        {
            uint8_t bonded = hfp_peer_is_bonded(g_hid_env.peer_addr);
            uint8_t boot_first = !g_boot_first_connect;
            /* page scan 等待窗口: 仍开高活动度 page scan 给手机一个快速主动连
             * 的机会(若手机抢先则 g_phone_acl_up/g_hfp_connected 互斥); 超时由
             * pscan 链主动连兜底。实际 HFP 主动连主要由 hfp_mgr 线程在 BLE 连上
             * 即抢发(见上方策略), 本窗口仅作兜底/功耗友好的监听。*/
            uint32_t wait_ms = host_restart_grace ? CLS_HOST_GRACE_MS
                                                 : (boot_first ? 800 : (bonded ? 1500 : 800));
            g_boot_first_connect = 1;
            g_wait_phone_ms = 0;   /* 新连接重新计时(已配对: 先等手机再主动连) */
            g_ble_param_updated = 0;  /* 等手机 BLE 参数协商完成信号 */
            g_hfp_failed_once = 0;  /* 新会话重置失败标记 */
            g_stale_bond_cleared = 0;  /* 新会话重置(已重新配对成功/未清过) */
            g_auth_fail_cnt = 0;    /* 新会话重置认证失败计数 */
            g_cls_out_auth_fail_cnt = 0;  /* v1.4.87: 新 BLE 会话重置出向认证重试预算 */
            g_cls_last_acl_dir = 1;
            /* ⚠️ 已配对设备【主动连交给 hfp_mgr 线程】(08-07 定案):
             * 安卓对 HID 设备 BR/EDR 多数不主动来连 → 需设备主动连兜底。
             * 但【绝不能在事件线程里等】(实测日志 15: 事件线程 mdelay 轮询
             * → 蓝牙事件分发瘫痪, BLE 配对/MTU/服务发现全卡死)。
             * 这里只发信号量唤醒 hfp_mgr 线程, 立即返回——该线程负责等
             * BR/EDR key 就绪(CTKD 派生)后主动连(正常重启 key 在 → 秒连;
             * 重配场景等新 key → 用新 key 认证必过), 线程内 mdelay 不阻塞
             * 事件分发。与 pscan 链兜底互斥: hfp_connect_timer 闩锁。 */
            if (bonded && !g_hfp_failed_once && !g_stale_bond_cleared
                && !bt_multi_is_pairing_window() && !host_restart_grace) {
                if (g_hfp_mgr_sem)
                    rt_sem_release(g_hfp_mgr_sem);   /* 唤醒 mgr 线程(非阻塞) */
            }
            rt_kprintf("[HID] BLE connected, %s, %s, page scan wait %ums%s%s\n",
                bonded ? "bonded" : "not bonded",
                boot_first ? "boot-first" : "reconnect",
                wait_ms,
                host_restart_grace ? " (host-restart grace)" : "",
                bonded ? " (wait bt key then active-conn)" : "");
            page_scan_window_start_ex(wait_ms, host_restart_grace ? 2 : 1);
        }
        /* 注: LIGHT 锁与连接参数由 main.c 的空闲/活跃状态机统一持有/切换,
         * 此处不再直接 request/release, 避免重复计数导致 DEEP 无法进入. */
        break;
    }
    case BLE_GAP_UPDATE_CONN_PARAM_IND: {  // 手机 BLE 连接参数协商完成
        /* 跟踪当前连接间隔(×1.25ms): main.c 发送线程据此自适应节拍, 防止
         * 语音期/宽间隔下 10ms 出包耗尽 TX 池丢帧(08-26)。无条件记录协商
         * 结果(无论收紧还是放宽), 发送线程实时自适应。 */
        {
            ble_gap_update_conn_param_ind_t *pind = (ble_gap_update_conn_param_ind_t *)data;
            if (pind && pind->con_interval)
            {
                g_ble_cur_interval = pind->con_interval;
                g_ble_cur_supvto = pind->sup_to;
                /* 打出来。判读要点: 语音中 `[BLE] conn param SCO-quiet` 之后若**没有**
                 * 本行, 说明 40~80ms/32s 那组参数没被手机确认 ⇒ 链路仍在用旧短超时
                 * ⇒ 长语音(>32s)必被 SCO 饿断(reason=8)。实测第一段 52s 语音正是如此。 */
                LOG_I("[BLE] conn param applied: interval=%u(%u.%02ums) latency=%u sup_to=%u(%u.%02us)",
                      pind->con_interval,
                      (unsigned)(pind->con_interval * 5 / 4), (unsigned)(pind->con_interval * 5 % 4 * 25),
                      pind->con_latency,
                      pind->sup_to,
                      (unsigned)(pind->sup_to / 100), (unsigned)(pind->sup_to % 100));
            }
        }
        /* 设备重启后手机回连 BLE: 连接→加密→MTU→服务发现→参数协商(~13s)
         * 期间手机无暇响应 BR/EDR page(实测设备主动连撞上 → ACL 建立被拖
         * 67s)。参数协商完成 = 手机 BLE 初始化稳定 → 立即触发 HFP 主动连,
         * 将重启连接耗时从 ~80s 压到 ~15s(08-07 实测优化)。
         * 仅边沿触发一次(标志 0→1); 未配对仍走 page_scan_timeout_cb 等手机。 */
        if (!g_ble_param_updated) {
            g_ble_param_updated = 1;
            /* 08-22 整改: HFP 主动连统一由 hfp_mgr 线程在 BLE 连上即抢发,
             * 不再在此独立触发(避免与 mgr 双路径竞发/重复计时)。本事件通常
             * 晚于 mgr 抢发, 仅作状态标记; 若 mgr 因极端竞态未发, page_scan
             * 窗口超时后仍会主动连兜底。 */
            if (g_hid_env.is_connected && !g_hfp_connected)
                rt_kprintf("[HID] BLE param updated (phone stable), mgr owns HFP connect\n");
        }
        break;
    }
    case BLE_GAP_DISCONNECTED_IND: {  // BLE GAP 连接断开事件
        g_sco_quiet_on = 0;   /* ★ 断连后该标志失效: 重连是新链路, 需重新为语音让路 */
        /* 诊断(08-26): 打印断开 reason 区分"本地超时"vs"主机主动断".
         * 语音(SCO)期间 reason 8(Connection Timeout) = 32s 内主机侧未发任何
         * BLE 包(电脑接收器 SCO 期共存调度断供); reason 19(Remote User
         * Terminated) = 电脑接收器主动断开. 两者均指向接收器侧, 设备只能
         * 断得快/恢复快/语音不中断. */
        ble_gap_disconnected_ind_t *dind = (ble_gap_disconnected_ind_t *)data;
        uint8_t ble_disc_reason = dind ? dind->reason : 0xFF;
        /* 12-23: 运行中切槽可能残留旧槽 BLE 链路(旧主机断开事件晚到)。此时新槽手机
         * 已经用另一个 conn_idx 连上；若拿旧连接的断连事件清掉当前连接状态，会出现
         * “手机显示已连接、设备却按断连处理(蓝灯闪、按键无反应)”。只处理当前连接的断连。 */
        if (g_hid_env.is_connected && dind && dind->conn_idx != g_hid_env.conn_idx) {
            rt_kprintf("[BLE HID] ignore stale disconnect idx=%u (current idx=%u, reason=%u)\n",
                       (unsigned)dind->conn_idx, (unsigned)g_hid_env.conn_idx, ble_disc_reason);
            break;
        }


        const char *rs = "?";
        switch (ble_disc_reason) {
        case 0x08: rs = "conn timeout"; break;
        case 0x13: rs = "remote user term"; break;
        case 0x16: rs = "local host term"; break;
        case 0x0B: rs = "remote dev term"; break;
        default: break;
        }
        rt_kprintf("[BLE HID] disconnected reason=%u(%s), sco_active=%d\n",
                   ble_disc_reason, rs, g_sco_active);
        /* v1.4.69: 记录 BLE 掉线时刻，并识别"电脑蓝牙关闭/重启"事件签名：
         * 非切槽/非待机主动拆链时，BLE 断开且经典 HFP 还没连上（或 HFP 随后
         * 也掉，由 HFP_DISCONNECTED 用 5s 内的 g_cls_ble_lost_tick 补判）。 */
        if (cls_enabled() && !g_slot_switching && !g_standby_teardown) {
            g_cls_ble_lost_tick = rt_tick_get();
            if (!g_hfp_connected && (ble_disc_reason == 0x15 || ble_disc_reason == 0x08)) {
                g_cls_host_loss_sig = 1;
                g_cls_host_loss_tick = rt_tick_get();
                rt_kprintf("[CLS] BLE lost while classic idle (reason=%u) -> host-restart signature\n",
                           ble_disc_reason);
            }
        } else {
            g_cls_host_loss_sig = 0;
            g_cls_host_loss_tick = 0;
            g_cls_ble_lost_tick = 0;
        }
        if (g_slot_switching && g_slot_switch_phase == 1)
            rt_kprintf("[BTSLOT] switch: old BLE down reason=%u after %ums (sup_to=%u)\n",
                       ble_disc_reason, (unsigned)(rt_tick_get() - g_slot_switch_t0),
                       (unsigned)g_ble_cur_supvto);
        g_hid_env.is_connected = 0;
        /* 断连清运行态；回连时 GAP_CONNECTED 重新置 1（绑定设备 CCCD 视为跨连接持久，
         * 主机回连不会重写 CCCD，不能等回调才发）。 */
        g_hid_env.kb_ntf_enabled = 0;
        g_hid_env.ms_ntf_enabled = 0;
        g_hid_env.cons_ntf_enabled = 0;
        g_hid_env.tp_ntf_enabled = 0;
        g_hid_env.bas_ntf_enabled = 0;
        ble_bas_reset_notify_state();   /* 让重连后的首次刷新补发一次当前电量 */
        ble_ota_on_disconnect();        /* 12-23: BLE OTA 会话断连即放弃(不写 magic), 释放参数锁/PM */
        g_phone_acl_up = 0;   /* BLE 断开: 清除手机来连保护(下次 BLE 重连重新评估) */
        g_phone_acl_up_tick = 0;
        acl_up_watchdog_stop();   /* BLE 断开, 停 ACL up 看门狗 */
        /* v1.4.69: 清本轮经典回连的临时状态（不在此清 host_loss_sig：要留给下一次
         * BLE CONNECTED 判定宽限期；切槽/待机在上面已清）。 */
        g_cls_fail_listen_until = 0;
        g_cls_fail_listen_cnt = 0;
        g_cls_last_fail_res = 0;
        g_cls_ble_relax_for_reconn = 0;
        g_ble_conn_tick = 0;
        cls_incoming_clear("BLE down");
        cls_cancel_host_grace("BLE down");
        g_cls_fast_hfp_session = 0;
        cls_set_short_page_timeout(0);
        cls_retry_backoff_reset();
        g_hfp_conn_phase = 0;
        ble_hid_kb_tx_reset();   /* 清键盘报告补发 pending, 停定时器 */
        rt_kprintf("[BLE HID] disconnected\n");
        /* 三设备切换: 断连后恢复槽位指示(等待回连蓝闪) */
        bt_multi_on_disconnected();
        power_set_bt_connected(0);
        /* ★ 10-31: 判"经典链路是否还在"再关 —— 鼠标/旋钮现在走经典 HID，
         * BLE 掉了但手机经典链路还活着时，不能把 IMU 停掉（否则鼠标立刻失灵）。 */
        {
            extern unsigned char classic_hid_linked(void);
            if (!classic_hid_linked()) {
                air_mouse_stop();   /* 阶段1：断开即关闭 IMU；内部释放 LIGHT 锁 + 逻辑回到空闲 */
                enc_stop();         /* 断连即停编码器轮询，HPSYS 不再被 1ms 定时器唤醒，可进深睡 */
            }
        }
        ble_led_turn_off(); /* 断连即熄灭 app 经 BLE 推送的状态灯(LED2/3/4)，避免断连后仍亮 */
        /* 断连即复位 HFP 自动连接闩锁: 下次 BLE 重连会重新发起 HFP(否则只连一次、永不重连)。
         * 仅停 page scan 窗口定时器(取消 BLE 连接时的兜底主动连), 但【保持 page scan 开】——
         * 设备仍需被手机经典蓝牙寻呼, 手机可不依赖 BLE 重连直接连 HFP; 深睡由 power.c 关。
         * 同时停 hfp_timer + sniff 定时器。 */
        if (g_page_scan_timer) {
            rt_timer_stop(g_page_scan_timer);
            rt_timer_delete(g_page_scan_timer);
            g_page_scan_timer = RT_NULL;
        }
        if (g_hid_env.hfp_timer) rt_timer_stop(g_hid_env.hfp_timer);
        if (g_sniff_timer) rt_timer_stop(g_sniff_timer);
        hfp_connect_timer = 0;
        hfp_connect_retry = 0;
        hfp_incoming_clear("BLE down");   /* v1.4.88: BLE 断开后无需再拦主动补连 */
        g_hfp_rederive_cnt = 0;   /* 新 BLE 会话: 重派生次数重新计 */
        /* ⚠️ 不再清 g_hfp_connected! HFP/SCO 是经典蓝牙独立链路, BLE 断开时它可能
         * 仍存活(语音中 BLE 断连实测: msbc rx errcnt 持续增长 = 电脑还在发语音)。
         * 若在 BLE 断开时清零, BLE 重连后 mgr 会重复主动连 HFP → 与存量链路冲突
         * (实测 BTS2MU_HF_CONN_CFM res:1d) → SCO 被拆、语音断。HFP 真断开由
         * BT_NOTIFY_HF_PROFILE_DISCONNECTED 事件清零(见其处理)。 */
        /* g_hfp_connected = 0; */
        /* 断连后保持广播 ADV_GRACE_WINDOW_MS 供已配对手机静默回连；
         * is_auto_restart=0，SDK 不再自动重启，故此处手动重启广播并开窗口，
         * 窗口超时未回连则由 adv_grace_timeout_cb 停广播进深睡。
         * ⚠️ 2026-10-12 变更: 语音(SCO)活跃时**也立即广播**(原来会延迟到 SCO 结束)。
         * 原因见下面分支内注释 —— 语音开关走 BLE HID 的 ALT 键, 掉线即用户被锁死。 */
        if (g_standby_teardown || g_slot_switching) {
            LOG_I("[BLE] disconnected for standby/slot-switch, skip advertise");
        } else {
            /* ★ 2026-10-12: 语音(SCO)中掉线也必须【立即】广播, 不再延迟。
             * 语音开关是 C1 → BLE HID 的 ALT 键 → 电脑输入法: BLE 一掉 ALT 就发不出去,
             * 用户被彻底锁死(停不了语音 / SCO 干挂 / Active ~3mA), 本地按 C1 也无效
             * (HFP 的 AT+BVRA=0 停的是手机端 VF, 与电脑输入法无关)。
             * ⇒ 唯一出路是尽快重连, 因此广播优先级高于"避免与 SCO 抢射频"。
             * 实测教训: 旧方案的 30s 软定时器兜底从未触发(软定时器被 BLE RF 活动饿死),
             * 广播拖了 191s 才回来, 把一次掉线放大成 ~3 分钟高功耗。 */
            if (g_sco_active)
                LOG_I("[BLE] SCO active, advertise immediately (voice stop needs BLE HID ALT)");
            ble_app_wakeup_advertise();
        }
        break;
    }
    case SIBLES_WRITE_VALUE_RSP: {   /* LE 栈真实下发结果(键盘报告确认, 见 ble_hid.c) */
        sibles_write_value_rsp_t *rsp = (sibles_write_value_rsp_t *)data;
        ble_hid_on_tx_rsp(rsp->conn_idx, rsp->result);
        break;
    }
    case CONNECTION_MANAGER_PAIRING_SUCCEED: {   /* BLE 配对成功(新设备绑定) */
        rt_kprintf("[BLE HID] pairing succeeded (slot%d)\n", bt_multi_get_slot());
        bt_dump_bonds("after pairing");
        /* 三设备切换: 把新配对设备地址记录到当前槽位 + 熄灭指示 */
        bt_multi_on_paired();
        /* 预建 SC 经典设备记录，保证随后 CTKD 派生出的经典 linkkey 能可靠写入
         * (避免闭源栈 xst 分支在 local version 未同步时误删 key)。
         * v1.4.93: 仅 HID=经典/走 CTKD 的槽位预建；HID=BLE 槽位不预建、也不保存
         * 单边 CTKD key，让首次 HFP 建链走经典 SSP 配对。 */
        if (cls_enabled() && cls_ctkd_key_allowed())
            ble_ensure_sc_classic_record(g_hid_env.peer_addr);
        /* 配对完成 = 配对窗口结束: 恢复经典蓝牙 page scan(可被新设备 BR/EDR
         * 寻呼建 HFP)。BR/EDR 栈未就绪时此调用被 SDK 忽略, 由 BT_STACK_READY
         * 时的状态判断兜底(届时已非配对窗口 → 正常开启)。 */
        if (g_br_ready) {
            /* ★ 11-25 日志如实反映实际行为：经典被配置关闭时 vk_set_scan_mode
             * 会强制归零，原来那句 "page scan restored" 会误导排查
             * （上层说恢复了，底层其实没开）。 */
            vk_set_scan_mode(0, 1);
            if (ble_app_classic_enabled())
                rt_kprintf("[HID] PAIR done: classic BT page scan restored\n");
            else
                rt_kprintf("[HID] PAIR done: page scan kept OFF (classic disabled)\n");
        }
        /* v1.4.88: 新配对先听主机 page（Windows 约 3.8s 后自己 page/建 HFP），
         * 5s 内没来才由 pscan 链兜底主动连（Android 等不主动回连的主机）。 */
        if (cls_enabled() && g_hid_env.is_connected && !g_hfp_connected) {
            cls_begin_pair_grace("new BLE pairing", CLS_FRESH_PAIR_GRACE_MS);
            page_scan_window_start_ex(CLS_FRESH_PAIR_GRACE_MS, 2);
        }
        break;
    }
    default: break;
    }
    return 0;
}
BLE_EVENT_REGISTER(ble_hid_event_handler, NULL);

/* 结束语音识别: 发 AT+BVRA=0 请求 AG 停 VF(走 HFP 链路, 不依赖 BLE).
 * SCO 期间 BLE 键盘报告可能延迟/丢失(实测 11s 才送达), BVRA=0 是"结束
 * 语音"的可靠兜底 —— 由 main.c 在 C1 语音开关键按下且 SCO 活跃时调用,
 * 与键盘报告双通道并行, 谁先到达谁生效.
 * 复查重试: 实测某些手机不响应单次 BVRA=0(旧 SDK 铁证), 故 2s 后复查
 * SCO 仍活跃则重发, 最多共 VF_BVRA_RETRY_MAX 次; SCO 断开即停. */
static void vf_retry_timer_cb(void *param)
{
    (void)param;
    if (!g_hfp_connected || !g_sco_active) { g_vf_retry_left = 0; return; }
    /* 非 VF 会话(正常电话等): 不重试也不拆 SCO, 避免误拆正常通话 */
    if (!g_vf_active) { g_vf_retry_left = 0; return; }
    if (g_vf_retry_left > 0) {
        /* 第一级: 再试一次温和的 AT+BVRA=0 */
        bt_interface_voice_recog(0);
        g_vf_retry_left--;
        LOG_I("[HFP] BVRA=0 retry left=%d", g_vf_retry_left);
        rt_timer_start(g_vf_retry_timer);
    } else {
        /* 第二级: 温和手段无效(实测手机确认 AT 命令但 VF 不停), 强制拆 SCO ——
         * 手机收到音频流断开必然停止语音识别, 历史实测唯一可靠路径 */
        bt_interface_audio_switch(1);
        LOG_I("[HFP] force SCO disconnect (VF not responding)");
    }
}

/* 语音(SCO)结束后的 HCPU 侧 PM 收尾: 恢复空闲 WFI 分频档位。
 * 完整根因说明见调用处(BT_NOTIFY_COMMON_SCO_DISCONNECTED)的注释。 */
static void ble_app_voice_end_pm_restore(void)
{
    extern int usb_on;   /* main.c:50 全局量; power.c 亦以此判 USB 在线 */
    if (usb_on)
        return;          /* USB 在线: main.c:104 有意持 div 12(CDC 时延敏感), 不可动 */
    HAL_RCC_HCPU_SetDeepWFIDiv(60, 0, 1);   /* 与 power_init / usb_stop 一致的空闲值(4MHz 档) */
}

/* 武装空闲 eSCO 拆除定时器(创建/重启 2.5s 一次性软定时器)。
 * 调用点: ① HFP 首次连接(BT_NOTIFY_HF_PROFILE_CONNECTED)
 *         ② 每次【真实】语音结束(BT_NOTIFY_COMMON_SCO_DISCONNECTED, sco_was_active 门控)。 */
static void esco_idle_teardown_schedule(void)
{
    if (!g_esco_idle_timer) {
        g_esco_idle_timer = rt_timer_create("esco_idle",
            esco_idle_teardown_cb, RT_NULL,
            rt_tick_from_millisecond(ESCO_IDLE_TEARDOWN_MS),
            RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    }
    if (g_esco_idle_timer) {
        rt_timer_stop(g_esco_idle_timer);
        rt_timer_start(g_esco_idle_timer);
    }
}

/* HFP 连上后【无通话】防御性拆"空闲 eSCO": 栈在 HFP 建立时自动 open 一条 eSCO
 * (日志 HF device_sco_state→0x5) 但不派发 SCO_CONNECTED(g_sco_active=0, 无音频流),
 * 这条"挂空"的 eSCO 占经典蓝牙时隙 → BR/EDR 反复弹 Active/Sniff(电流 1.7~2.5 横跳).
 * 拆掉后 BR 稳 Sniff, 电流回到稳定 ~1.5.
 * 门控: 仅当【已连 HFP 且当前无通话/无语音】(g_sco_active==0 && !g_vf_active) 才拆;
 * 通话中绝不拆(由 SCO_DISCONNECTED/VF 流程负责). 真有来电时栈会重建 eSCO 并派发
 * SCO_CONNECTED(g_sco_active=1), 不影响通话建立. */
static void esco_idle_teardown_cb(void *param)
{
    (void)param;
    /* [诊断] 确认本回调是否真的被触发, 以及触发时的门控状态.
     * 关键判据:
     *  - 若触发时 g_sco_active==1 → 确有"挂空 eSCO", audio_switch(1) 应引发
     *    SCO_DISCONNECTED(g_sco_active 1->0), BR/EDR 才能稳定进 Sniff(回到 ~1.5mA).
     *  - 若触发时 g_sco_active 已是 0 → app 层根本无 SCO 实体; "挂空 eSCO" 假设
     *    不成立, 3.8mA 由别的原因(ACL 被周期流量顶在 Active / SDK 内部 eSCO 未
     *    派发 SCO_CONNECTED)导致, 需另查(看下面 SCO_DISCONNECTED 是否真来). */
    if (!g_hfp_connected) {
        LOG_I("[HFP] idle eSCO teardown skip: not connected");
        return;
    }
    if (g_sco_active || g_vf_active) {
        LOG_I("[HFP] idle eSCO teardown skip: in call/voice (sco=%d vf=%d)",
              g_sco_active, g_vf_active);
        return;
    }
    /* 拆之前记录 SCO 态(正常应为 0, 即无 app 层 eSCO), 用于对比后续
     * BT_NOTIFY_COMMON_SCO_DISCONNECTED 是否真来(异步确认 eSCO 被拆). */
    int sco_before = g_sco_active;
    int ret = bt_interface_audio_switch(1);   /* 0 = 提交成功; 仅表示请求已发出, 拆完靠 SCO_DISCONNECTED */
    LOG_I("[HFP] idle eSCO teardown request: audio_switch ret=%d, sco_before=%d", ret, sco_before);
}

/* 结束语音识别: 发 AT+BVRA=0 请求 AG 停 VF(走 HFP 链路, 不依赖 BLE).
 * SCO 期间 BLE 键盘报告可能延迟/丢失(实测 11s 才送达), BVRA=0 是"结束
 * 语音"的兜底 —— 由 main.c 在 C1 语音开关键按下且 SCO 活跃时调用.
 * 两级兜底(软定时器, 回调在 timer 线程可安全调 SDK):
 *   t+2s   SCO 仍活跃且 VF 会话 → 再发一次 BVRA=0
 *   t+4s   SCO 仍活跃且 VF 会话 → 强制拆 SCO(手机必停录音, 唯一可靠路径)
 * 仅 VF 会话(g_vf_active)才走到拆 SCO; 正常通话不拆. SCO 断开即停. */
/* ★★ 12-03 语音键预建立音频链路。
 * 背景（用户实测）：C1 映射成 Alt，按下后电脑输入法开始录音，但 Windows 这时
 * 才去请求麦克风链路(SCO)，建立要 1~2 秒 ⇒ 开头几个字被吃掉。
 * 对策：检测到"Alt 单键按下"（语音键的典型形态）时，**立刻主动请求音频连接**，
 * 不等输入法来要。链路提前建好，输入法一开始录就是通的。
 * 可现场关闭：串口 `vfpre 0`。 */
/* ★★★ 12-03 默认关闭（实测可疑）：开启后出现了"msbc uplink full 连刷 + ACL 断开"。
 * 推断：我们主动 hfp_hf_connect_audio() 与 Windows 自己发起 SCO 建立**并发**，
 * 两次请求撞在一起 → 音频路径进入"编码器在跑、上行却发不出去"的异常态。
 * 日志佐证：15 秒内 SCO 建/拆了 3 次（audio connected/disconnect 反复），
 * 最后一次建立后再没正常关闭，直接 uplink full 到 ACL 超时断开。
 * ⇒ 默认关；需要验证预建立的收益时用 `vfpre 1` 现场打开。 */
uint8_t g_vf_prewarm_enable = 0;

void bt_hfp_prewarm_audio(void)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }
    if (!g_vf_prewarm_enable) return;
    if (!g_hfp_connected || g_sco_active) return;
    const uint8_t *peer = bt_cls_peer_addr();
    if (!peer) return;
    BTS2S_BD_ADDR bd;
    bt_addr_convert_to_bts((bd_addr_t *)peer, &bd);
    extern void hfp_hf_connect_audio(BTS2S_BD_ADDR *bd, U8 profile_type);
    hfp_hf_connect_audio(&bd, 0);
    rt_kprintf("[HFP] 语音键按下 -> 预建立音频链路\n");
}

static int cmd_vfpre(int argc, char **argv)
{
    extern uint8_t g_vf_prewarm_enable;
    if (argc > 1) g_vf_prewarm_enable = (argv[1][0] != '0');
    rt_kprintf("[HFP] 语音键预建立音频 = %s\n", g_vf_prewarm_enable ? "ON" : "OFF");
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_vfpre, vfpre, prewarm SCO on voice key: vfpre 0|1);

/* ★★★ 12-04 结束语音"硬兜底"：BVRA=0 之后 800ms 内若 SCO 仍在，直接断开。
 * 背景（用户实测）：语音刚起来时再按一次 C1 想结束，AG 回了 AT 确认但**不停 VF**，
 * 于是卡在"既没结束也没断开"的状态，之后怎么按都没反应，直到 60 多秒后
 * 才由空闲拆链兜底（日志 `force SCO disconnect (VF not responding)` 出现在 63 秒后）。
 * 现在：按下结束 → 立即 BVRA=0 → 800ms 后仍 active 就强拆 SCO + 本地清 VF 状态，
 * 保证第二次按键"按了就停"，不会卡住。 */
/* 1.3.9: g_vf_end_timer 已提到文件上部声明，这里不再重复定义 */

static void vf_end_timer_cb(void *param)
{
    (void)param;
    if (!g_hfp_connected) return;
    if (!g_sco_active && !g_vf_active) {
        g_vf_active = 0;
        return;
    }
    rt_kprintf("[HFP] end-voice timeout -> force SCO disconnect (sco=%d vf=%d)\n",
               (int)g_sco_active, (int)g_vf_active);
    bt_interface_audio_switch(1);      /* 断音频流: 实测唯一能真正停掉 VF 的手段 */
    g_vf_active = 0;                   /* 本地清状态, 保证下次按键能重新开始 */
    g_sco_quiet_on = 0;                /* 允许下次语音重新协商 BLE 参数 */
}

/* ★★★ 12-04 默认**不主动发 BVRA=0**，交给电脑输入法结束语音。
 * 原理：输入法停止录音 → 释放麦克风 → Windows 自己拆 SCO，不需要我们参与。
 * 之前主动发 BVRA=0 的实测问题：电脑回 OK 但**不真的停 VF**，导致
 * g_vf_active 一直是 1（"以为还在语音"），第二次按键结束不了、后续也起不来。
 * 现在分工：输入法主导开始/结束；我们只在"松手后 3 秒 SCO 还挂着"时强制断开
 * （防止麦克风一直占用、多耗电）。需要恢复旧行为时串口 `bvra 1`。 */
uint8_t g_vf_send_bvra = 0;

static int cmd_bvra(int argc, char **argv)
{
    extern uint8_t g_vf_send_bvra;
    if (argc > 1) g_vf_send_bvra = (argv[1][0] != '0');
    rt_kprintf("[HFP] 主动发 BVRA = %s (0=交给输入法)\n", g_vf_send_bvra ? "ON" : "OFF");
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_bvra, bvra, send AT+BVRA on voice end: bvra 0|1);

/* ★ 1.3.60 经典 HID 通道诊断/强制重探（现场没有日志时的两条命令）：
 *   hidstate —— 打 SDK 槽位真值 + 本地状态：区分"事件没来"与"真的没连"
 *   hidkick  —— 复位状态机并立刻重探一次（怀疑通道坏了时用） */
void bt_classic_hid_dump(const char *tag);
static int cmd_hidstate(int argc, char **argv)
{
    (void)argc; (void)argv;
    bt_classic_hid_dump("hidstate");
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_hidstate, hidstate, dump classic HID link state);

static int cmd_hidkick(int argc, char **argv)
{
    extern void classic_hid_set_linked(unsigned char);
    (void)argc; (void)argv;
    classic_hid_set_linked(0);
    g_hid_kick_pending = 0;
    g_hid_kick_tries = 0;
    g_hid_kick_warned = 0;
    g_hid_kick_last_tick = 0;
    g_hid_probe_armed = 0;
    g_hid_probe_answered = 0;
    g_hid_silent = 0;
    if (g_hid_kick_timer) rt_timer_stop(g_hid_kick_timer);
    rt_kprintf("[CLS HID] manual re-probe\n");
    bt_classic_hid_kick_connect();
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_hidkick, hidkick, force a classic HID channel re-probe);

/* ★★★ 1.3.6 把"武装语音结束兜底"抽成公共函数 —— 修一个"永远结束不了语音"的死角。
 * 现场（用户日志）：语音建立后 BLE 因 conn timeout 掉线，此后连按 C1 只打印
 *     [HFP] 交给输入法结束语音 (3s 兜底)
 * 而**始终没有** `end-voice timeout -> force SCO disconnect`，msbc 计数一路涨到几千
 * ⇒ SCO 一直挂着、麦克风长占、用户按键也无解。
 * 根因：`g_vf_end_timer` 只在 `g_vf_send_bvra==1` 那条分支里才 create()，
 * 而默认 `g_vf_send_bvra=0` 走的是前面那条"交给输入法"的分支 —— 那里只
 * `if (g_vf_end_timer) {...}`，定时器**从来是 NULL** ⇒ 兜底形同不存在。
 * 现在统一用本函数：需要就创建，然后按需设置时长并启动。 */
static void vf_end_timer_arm(uint32_t ms)
{
    if (!g_vf_end_timer) {
        g_vf_end_timer = rt_timer_create("vfend", vf_end_timer_cb, RT_NULL,
            rt_tick_from_millisecond(ms),
            RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
        if (!g_vf_end_timer) return;
    }
    rt_timer_control(g_vf_end_timer, RT_TIMER_CTRL_SET_TIME,
                     &(rt_tick_t){rt_tick_from_millisecond(ms)});
    rt_timer_start(g_vf_end_timer);
}

/* ★ 1.3.9 供 power.c 判断"当前是否处于语音会话"。
 * 语音期间绝不能进 DEEP 待机（麦克风被长占、SCO 被强拆、主机侧输入法卡在录音）。
 * g_vf_active / g_sco_active 都是本文件 static，所以这里统一暴露一个判据。 */
int ble_app_voice_active(void)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return 0; }
    if (g_sco_active)
        return 1;
    if (!g_vf_active)
        return 0;
    /* ★ 1.3.17 VF 标志残留自清：VF 置位后 20 秒内 SCO 一直没起来（或早已断开），
     * 说明这是异常收尾留下的脏标志。不清它的话 power.c 的语音门控会每 500ms
     * 重置一次空闲计时 ⇒ 设备永不休眠（用户实测 idle 死钉在 500ms）。 */
    if (g_vf_active_tick != 0 &&
        (rt_tick_get() - g_vf_active_tick) > rt_tick_from_millisecond(20000))
    {
        g_vf_active = 0;
        g_vf_active_tick = 0;
        rt_kprintf("[HFP] VF flag stale (>20s without SCO) -> cleared, standby resumed\n");
        return 0;
    }
    return 1;
}

void ble_app_hfp_deactivate_vf(void)
{
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }
    if (!g_hfp_connected) return;

    if (!g_vf_send_bvra) {
        /* 交给输入法：只挂一个 3 秒兜底，避免麦克风被长期占用 */
        rt_kprintf("[HFP] 交给输入法结束语音 (3s 兜底)\n");
        vf_end_timer_arm(3000);   /* ★ 1.3.6: 原来这里 g_vf_end_timer 恒为 NULL，兜底从未生效 */
        return;
    }

    bt_interface_voice_recog(0);
    LOG_I("[HFP] send BVRA=0 (deactivate voice recognition)");
    /* ★ 2026-10-12: BLE 已断时不再走 BVRA 重试(要 2s+18s 才有结果), 直接强拆 SCO 止损。
     * 理由: 语音开关在【电脑输入法】侧(C1 发 ALT 走 BLE), BLE 断 = 用户已被锁死,
     * 手机端 VF 停不停都救不回用户控制权; 此刻唯一该做的是别再让 ACL 停在 Active
     * 白烧 ~3mA(实测语音中 BLE 掉线后 Active 烧了 ~3 分钟)。 */
    if (!g_hid_env.is_connected) {
        LOG_I("[HFP] BLE down -> skip BVRA retry, force SCO disconnect now");
        g_vf_retry_left = 0;
        bt_interface_audio_switch(1);
        return;
    }
    /* 800ms 硬兜底：AG 不停 VF 时, 我们主动断音频流 */
    vf_end_timer_arm(800);   /* ★ 1.3.6: 与上面共用同一武装函数，避免两处各建一份 */

    g_vf_retry_left = 1;   /* 1 次 BVRA=0 重试, 之后拆 SCO */
    if (!g_vf_retry_timer) {
        /* 必须 SOFT_TIMER: 回调里调 bt_interface_voice_recog → SDK 内部
         * rt_malloc, 硬定时器回调跑在 tick 中断上下文会断言崩溃
         * (08-06 实测 fatal error on ISR). 软定时器跑在 timer 线程可安全调用. */
        g_vf_retry_timer = rt_timer_create("vf_retry", vf_retry_timer_cb, RT_NULL,
                                           rt_tick_from_millisecond(VF_BVRA_RETRY_MS),
                                           RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
        if (!g_vf_retry_timer) return;
    }
    rt_timer_stop(g_vf_retry_timer);
    rt_timer_start(g_vf_retry_timer);
}



/* BLE 上电看门狗：20s 后若仍未收到 POWER_ON_IND，补发强制初始化。
 * 用线程而非 soft timer（BLE RF cal 约 10s 会饿死 soft timer 线程）。 */
static void ble_boot_timeout_thread(void *p)
{
    rt_thread_mdelay(20000);
    if (!ble_hid_is_ready()) {
        rt_kprintf("[BLE HID] POWER_ON_IND timeout, forcing init\n");
        ble_hid_ensure_init();
    }
}

void app_bt_hid_init(void)
{
    ble_hid_init();
    bt_interface_register_bt_event_notify_callback(bt_app_interface_event_handle);
    hid_service_therad_init();
    hid_battery_report_init();
    sifli_ble_enable();

    static rt_thread_t ble_boot_tid = RT_NULL;
    ble_boot_tid = rt_thread_create("bleboot", ble_boot_timeout_thread, RT_NULL,
                                     2048, 10, 10);
    if (ble_boot_tid)
        rt_thread_startup(ble_boot_tid);

    /* HFP 主动连管理线程: 等 BR/EDR key 就绪→主动连。独立线程避免阻塞
     * 蓝牙事件分发(08-07 日志 15 教训: 事件线程内等待 = 全系统蓝牙卡死)。
     * 优先级 12(低于事件分发线程), 事件线程只发信号量唤醒。 */
    g_hfp_mgr_sem = rt_sem_create("hfp_mgr", 0, RT_IPC_FLAG_FIFO);
    static rt_thread_t hfp_mgr_tid = RT_NULL;
    hfp_mgr_tid = rt_thread_create("hfp_mgr", hfp_mgr_thread_entry, RT_NULL,
                                   2048, 12, 10);
    if (hfp_mgr_tid)
        rt_thread_startup(hfp_mgr_tid);
}
