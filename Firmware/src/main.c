#include "rtthread.h"
#include <stdlib.h>          /* atoi: stilltest 命令解析秒数 */
#include <math.h>            /* cosf/sinf/atanf: 空中鼠标轴系微调 */
#include "rtdevice.h"
#include <string.h>
#include "bf0_hal.h"
#include "bf0_hal_pmu.h"        /* HAL_PMU_ConfigPeriLdo / PMU_PERI_LDO3_3V3 (IMU 3.3V LDO) */
#include "bf0_pm.h"
#include "ble_app.h"
#include "bsp_board.h"
#include "lsm6ds3.h"
#include "air_mouse_algo.h"
#include "air_mouse_filter.h"
#include "battery_calculator.h"
#include "siq02fvs3.h"
#include "key_config.h"
#include "ble_hid.h"
#include "touchpad.h"           /* 12-19: 触摸板模拟(HID 触摸屏手势注入) */
#include "charge.h"             /* 内置充电器: rt_charge_get_detect/full_status (充电指示) */
#include "vk_settings.h"        /* 设备级设置：USB 音频模式持久化 */
#include "usb_audio.h"          /* USB 麦克风模式：C1 按住说话门控 */

#include "led.h"
#include "ws2812b.h"
#include "power.h"
#include "bt_slot.h"
#include "app_selfheal.h"      /* 开机 app 镜像自检 + 自愈（不动 bootloader） */
#include "drivers/pm.h"          /* pm_policy_t / PM_SLEEP_MODE_xxx (覆盖 SDK 默认 pm_policy) */
#include "hpsys_rcc.h"          /* HPSYS_RCC_DBGR_FORCE_HP / hwp_hpsys_rcc (WFI 降频管理) */

/* 统一按键发送入口（classic_hid.c）：多媒体使用码走经典 consumer 报告，
 * 普通按键走 BLE 键盘。见 classic_hid.c 里 hid_key_press 的说明。 */
extern void hid_key_press(unsigned char mod, unsigned char keycode);
extern void hid_key_release(unsigned char mod, unsigned char keycode);

/* SF32LB52X 的 DEEP 睡眠隔离 PAD，GPIO 无法唤醒；LIGHT 睡眠不隔离 PAD，GPIO 保留供电。
 * 覆盖 sifli_light_handler 后 GPIO1_IRQn 在 LIGHT 中可唤醒。活跃态默认策略只到 LIGHT：
 * - LIGHT 门限 2ms（对齐 RT_PM_TICKLESS_THRESH），使 50ms 周期内 ~96% 空闲进 LIGHT(WFI 4MHz)
 * - 真正的 DEEP(0.2mA) 由 power.c 待机流程在断连 60s 后显式注册 g_standby_deep_policy 触发，
 *   走完整停 BT/USB/PSRAM 低功耗流程；绝不在此放 DEEP 条目，否则连接态会误入“部分 DEEP”
 *   （未停 BT/PSRAM）到不了 0.2mA，还可能扰动链路。 */
const pm_policy_t pm_policy[] =
{
    {2,     PM_SLEEP_MODE_LIGHT},   /* ≥2ms→LIGHT, 按键可唤醒 */
};

extern rt_mailbox_t g_button_event_mb;

/* ★ 2.0.19 P3: 编码器空闲唤醒伪事件 —— enc_wk 线程只投递本消息到主循环邮箱,
 * 真正的 air_mouse_set_active(1,0) 由主循环统一执行(状态机单线程化),
 * 见 air_mouse_on_external_activity() 注释。
 * 伪引脚 0x7B / 伪事件码 0x7D: 0x70~0x7A 已被 C/L 单击超时与 EC 伪引脚占用,
 * 0x7E/0x7F 是 EC_SCROLL_EVT/C_SINGLE_EVT, 真实 action 枚举只有 0~3, 均无冲突。 */
#define ENC_WAKE_VPIN   0x7B
#define ENC_WAKE_EVT    0x7D
#define ENC_WAKE_MSG    (((uint32_t)ENC_WAKE_VPIN << 8) | ENC_WAKE_EVT)

/* 电池曲线表 (来自 xiaozhi-sf32-main) */
extern const battery_lookup_point_t discharge_curve_table[];
extern const battery_lookup_point_t charging_curve_table[];
extern const uint32_t discharge_curve_table_size;
extern const uint32_t charging_curve_table_size;

#define BAT_ADC_CHANNEL     7
/* PA44: 板级 Type-C 检测脚。10-05 方案B 后**不再用于软件检测**（判据已改为充电器
 * VBUS_RDY）；这里仅保留常量供 ota_flash_task() 的历史参数使用（该参数当前未使用）。 */
#define CHARGE_DETECT_PIN   44
#define LOW_BATTERY_THRESHOLD 10

static void battery_check(void);

volatile int usb_on;  /* USB 控制器是否已 initialize；插入边沿时若仍为 1，说明上次拔掉未正常停用，将强制重启确保重新枚举 */

/* USB 的 48MHz 时钟源是 DLL2 (板级 bsp_init.c: CSR |= SEL_USBC)。
 * PM 在 PM_RUN_MODE_MEDIUM_SPEED 会调用 HAL_RCC_HCPU_DisableDLL2()，
 * 一旦音频等场景结束、且无其它活动场景，系统掉到 MEDIUM 会直接关掉 DLL2，
 * USB 立即失去时钟而静默挂死(表现为“语音/音频会话后 COM 口打不开”，需重插拔恢复)。
 * 因此在 USB 连接期间持有一个 PM 场景，强制系统停留在 HIGH_SPEED(DLL2 常开)，
 * 阻止 PM 关闭 USB 的时钟源；Type-C 拔出(usb_stop)时释放。 */
static int usb_pm_held;  /* 是否已通过 PM 场景保持 DLL2(USB 时钟源)常开 */

/* 开机一次性：注册 USB CDC 接口/端点 + 启动 OTA 刷写线程。
 * 之后插拔 Type-C 只调用 cdc_acm_enable / cdc_acm_disable 启停控制器，
 * 不再重复注册，避免多次拔插后 USB 描述符错乱、无法识别。*/
static void ota_thread_entry(void *param)
{
    extern void ota_flash_task(int typec_pin);
    ota_flash_task(CHARGE_DETECT_PIN);
}

/* ===== 启动分段计时（11-23）：定位"OTA 后 App 等设备上线太久"到底卡在哪一步 ===== */
#define BOOT_T(tag) rt_kprintf("[BOOT] %-14s @%lums\n", tag, \
                               (unsigned long)(rt_tick_get() * 1000UL / RT_TICK_PER_SECOND))

static void usb_init_once(void)
{
    extern void cdc_acm_init(uint8_t busid, uintptr_t base);
    cdc_acm_init(0, (uintptr_t)USBC_BASE);

    rt_thread_t ota_tid = rt_thread_create("ota", ota_thread_entry, RT_NULL,
                                           8192, 20, 10);
    if (ota_tid)
        rt_thread_startup(ota_tid);
}

/* ★ 11-25 开机 3 秒 USB 宽限期状态（见启动处的说明） */
volatile int g_usb_grace_active = 0;

/* 前向声明：这两个函数定义在下方。
 * ⚠️ usb_stop 不能带 static —— power.c 的待机流程也要调它（全局符号）。 */
void usb_stop(void);
static int  usb_vbus_read(void);

static void usb_grace_end_cb(void *param)
{
    (void)param;
    g_usb_grace_active = 0;

    extern volatile rt_tick_t g_usb_last_rx_tick;   /* dfu_device.c: 最近一次通信时刻 */
    int vbus = usb_vbus_read();
    int talked = (g_usb_last_rx_tick != 0);

    if (usb_on && !talked && vbus <= 0) {
        rt_kprintf("[USB] grace over: no traffic, no VBUS -> stop (save power)\n");
        usb_stop();
    } else {
        rt_kprintf("[USB] grace over: keep ON (talked=%d vbus=%d)\n", talked, vbus);
    }
}

static void usb_start(void)
{
    /* 安全模式不检测 VBUS（无条件强开），此时不要打印"Type-C detected"误导 */
    { extern volatile uint8_t g_boot_safe_mode;
      if (!g_boot_safe_mode)
          rt_kprintf("[USB] Type-C detected, (re)starting USB...\r\n"); }
    { extern void usb_hist(char); usb_hist('S'); }
    extern void cdc_acm_disable(void);
    extern void cdc_acm_enable(void);
    if (usb_on) {
        /* 之前未正常停用（如拔掉时检测漏触发），强制先停再启，
           避免“插上后控制器未重新 initialize / 重复 initialize 导致状态混乱”，
           从而解决“拔了再插上读取不到串口”。 */
        cdc_acm_disable();
        rt_thread_mdelay(20);
    }
    /* ★★ 11-25 顺序修正（关键）：**先把 PM 顶回 HIGH_SPEED，再使能 USB 控制器**。
     *
     * 原实现是先 HAL_RCC_EnableModule + cdc_acm_enable()，之后才 pm_scenario_start(UI)。
     * 而 USB 的 48MHz 时钟源是 DLL2 —— 系统刚在 main 里降过频(MEDIUM_SPEED 会
     * DisableDLL2)。也就是说控制器可能在**时钟尚未恢复/未锁定**的状态下初始化：
     *   · 碰上时钟已稳 → 一切正常
     *   · 碰上未稳   → 能枚举、能收发几个包，随后 OUT 端点不再完成
     * 这正是"有时候重启就蛮正常的"的来源，也是排查中反复出现的"4 个包后哑火"。
     *
     * 现在：① 先持场景+请求 IDLE（把 DLL2 拉开）→ ② 使能 USBC 模块 → ③ 等 10ms
     * 让 PLL/DLL2 锁定 → ④ 再 enable 控制器。 */
    if (!usb_pm_held) {
        pm_scenario_start(PM_SCENARIO_UI);
        rt_pm_request(PM_SLEEP_MODE_IDLE);  /* USB 期间钉 IDLE：HCPU 时钟常开，
                                               HUSB 控制器才能维持 CDC 通信，深睡会让 COM 口失联 */
        usb_pm_held = 1;
        /* USB 在线期间 WFI 不宜降到 4MHz（CDC 时延敏感），保持 SDK 默认 ~20MHz(div 12) */
        HAL_RCC_HCPU_SetDeepWFIDiv(12, 0, 1);
        rt_thread_mdelay(5);        /* 让频率切换生效 */
    }

    HAL_RCC_EnableModule(RCC_MOD_USBC);
    rt_thread_mdelay(10);           /* 等 48MHz 时钟稳定后再初始化 PHY */
    cdc_acm_enable();
    usb_on = 1;
}

/* ============================================================================
 * ★ 12-25 安全模式（仅 USB + OTA）统一入口 —— 不返回。
 * 调用前必须已持 PM IDLE 锁（安全模式永不进深睡/降频；由 main 开头的
 * rt_pm_request(PM_SLEEP_MODE_IDLE) 提供）。
 * 只做最少的事：打标记 → 注册 CDC+OTA → 无条件强开 USB → 黄灯慢闪。
 * ========================================================================== */
static void vk_enter_safe_usb_ota(int selfheal_failed)
{
    extern volatile uint8_t g_boot_safe_mode;
    extern void led_init(void);
    extern void led_status(uint8_t pin, uint8_t mode);

    rt_kprintf("\n");
    if (selfheal_failed)
        rt_kprintf("[SAFE] self-heal failed: app image CRC mismatch, enter USB+OTA only\n");
    rt_kprintf("==========================================================\n");
    rt_kprintf("[SAFE] 安全模式：仅 USB + OTA\n");
    rt_kprintf("[SAFE] 蓝牙/音频/IMU/LED/编码器 均未启动\n");
    rt_kprintf("[SAFE] 用上位机正常升级即可；松开按键重新上电恢复正常\n");
    rt_kprintf("==========================================================\n");
    g_boot_safe_mode = 1;            /* 通知 dfu/power 等：不碰蓝牙/外设、裁剪多余线程 */
    usb_init_once();                 /* CDC 接口/端点 + OTA 线程（安全模式不建 RGB 队列/线程） */
    /* ★★ 11-24 安全模式**直接开 USB**，不看 VBUS/充电检测：
     * 刷砖自救时最怕"检测电路本身有问题"（VBUS 分压/充电 IC 异常、只有数据线的劣质线缆），
     * 一旦检测读不到 USB 就永远不开。故无条件 usb_start()，且不建 vbus 监控线程。 */
    usb_start();
    rt_kprintf("[SAFE] USB forced ON (no VBUS check)\n");
    /* ★★ 11-24 不降 MEDIUM_SPEED：PM 降到 MEDIUM 会关 DLL2（USB 48MHz 时钟源）→ USB 静默挂死。
     * 且这里已全程持 IDLE 锁，不会降速。 */
    /* ★ 11-23 黄灯(LED2)慢闪 250ms = 安全模式可视标识；不用 WS2812B（未初始化）。 */
    led_init();
    while (1) {
        led_status(BSP_LED2_PIN, BSP_LED2_ACTIVE);
        rt_thread_mdelay(250);
        led_status(BSP_LED2_PIN, !BSP_LED2_ACTIVE);
        rt_thread_mdelay(250);
    }
}

void usb_stop(void)
{
    if (!usb_on) return;
    usb_on = 0;
    rt_kprintf("[USB] Type-C removed, stopping USB...\r\n");
    { extern void usb_hist(char); usb_hist('P'); }
    extern void cdc_acm_disable(void);
    cdc_acm_disable();
    HAL_RCC_DisableModule(RCC_MOD_USBC);
    /* 释放 UI 场景，允许 PM 在无其它活动时正常掉速省电(此时 USB 已停用，DLL2 关掉无碍) */
    if (usb_pm_held) {
        pm_scenario_stop(PM_SCENARIO_UI);
        rt_pm_release(PM_SLEEP_MODE_IDLE);  /* 释放 IDLE 锁，USB 已停用可正常深睡省电 */
        usb_pm_held = 0;
        /* USB 已拔：恢复空闲 WFI 降到 4MHz(div 60) 省电，并清 FORCE_HP(仅音频场景用) */
        HAL_RCC_HCPU_SetDeepWFIDiv(60, 0, 1);
        hwp_hpsys_rcc->DBGR &= ~HPSYS_RCC_DBGR_FORCE_HP;
    }
    rt_kprintf("[USB] USB deinitialized + clock off\r\n");
}

/*==============================================================================
 * USB 插入检测：并入充电检测（方案B）—— 判据统一为内置充电器 VBUS_RDY
 *
 * 原实现：PA44 GPIO 双沿中断 + 20ms 去抖线程检测 Type-C 插拔。
 * 现实现：
 *   判据 = sifli_charge 直读 PMUC->CHG_SR 的 VBUS_RDY_OUT 位（与"充电指示"同源；
 *          该位在 AON 域常供电，充电器被 FORCE_RST 复位后依然有效 —— power.c
 *          的待机 RTC 电量检查已实证）；
 *   节拍 = 复用充电轮询的 1s 软定时器：VBUS 状态变化时 release usb_sem，
 *          由 usb_vbus_thread 执行 usb_start/usb_stop（重活不放定时器回调里，
 *          避免占住系统 timer 线程）；
 *   代价 = 插入/拔出后最多 ~1s 才启停 USB（原 PA44 约 20ms，日常无感）。
 *
 * ⚠️ 深睡唤醒：删掉 PA44 中断后，DEEP 中插 USB 只能靠充电器唤醒源
 *    （PMUC.WER_CHG 由驱动使能 + power.c 侧 HPAON_WAKEUP_SRC_PMUC 路由）。
 *    该链路受 power.h 的 USB_WAKE_BY_PMUC 开关控制，**必须真机实测**。
 *============================================================================*/
static rt_sem_t usb_sem = RT_NULL;     /* 由 charge_poll_cb 在 VBUS 状态变化时 release */
static uint8_t  g_usb_vbus_prev = 0;   /* 上一次 VBUS 状态（供 charge_poll_cb 判边沿）；
                                        * 由 usb_vbus_thread / usb_resume_if_plugged 更新 */

/* 读内置充电器 VBUS 状态：1=USB 已插入(供电有效) / 0=未插入 / -1=读取失败 */
static int usb_vbus_read(void)
{
    uint8_t detect = 0;
    if (rt_charge_get_detect_status(&detect) != RT_CHARGE_EOK)
        return -1;
    return detect ? 1 : 0;
}

/* 深睡唤醒后按真实 VBUS 状态补发 USB 启停：
 * DEEP 期间 USB 控制器断电(usb_on 仍为 1)，唤醒后若仍插着 USB 却无插拔沿，
 * CDC 不会自发重启 → 永久失联。这里按真实 VBUS 补发 usb_start/usb_stop，
 * 并同步 g_usb_vbus_prev，避免唤醒后轮询立刻再补一次启停。
 * 由 power.c::power_resume_from_deep 调用。 */
void usb_resume_if_plugged(void)
{
    int vbus = usb_vbus_read();
    if (vbus < 0)
        return;                     /* 读取失败：不动作，保持现状最安全 */
    if (vbus) {
        if (!usb_on)
            usb_start();
    } else {
        if (usb_on)
            usb_stop();
    }
    g_usb_vbus_prev = (uint8_t)vbus;
}

/* USB 启停线程：等 charge_poll_cb 报"VBUS 状态变了"→ 读硬件权威值 → 幂等启停。
 * 1s 超时兜底（漏通知/定时器异常时也能自愈）。 */
static void usb_vbus_thread(void *param)
{
    (void)param;

    int v0 = usb_vbus_read();
    g_usb_vbus_prev = (v0 > 0) ? 1 : 0;
    /* ★ 11-25 已经开着就不要再 start：usb_start() 在 usb_on 时会先
     * cdc_acm_disable() 再 enable，若主机正在枚举，这一下会让它放弃并
     * 不再重试（"拔插一次才恢复"）。开机宽限期已强制开启，这里只需让位。 */
    if (v0 > 0 && !usb_on)
        usb_start();                /* 插着开机也可用 CDC */
    rt_kprintf("[USB] vbus thread started, vbus=%d\n", v0);
    BOOT_T("vbus_thread");

    while (1) {
        /* 阻塞等"VBUS 状态变化"通知（来自 1s 充电轮询）；1s 超时兜底 = 自带兜底轮询，
         * 即使通知链路失效也能在 1s 内把 USB 状态收敛到真实 VBUS。 */
        rt_sem_take(usb_sem, rt_tick_from_millisecond(1000));

        int vbus = usb_vbus_read();
        if (vbus < 0)
            continue;               /* 读失败：不当作"拔出"，保持现状 */

        /* 按"目标态 vs 实际态(usb_on)"收敛，而非仅看边沿 ——
         * 这样即使 usb_on 被别处改动(如待机流程 usb_stop)，下一拍也能自愈。 */
        if (vbus && !usb_on) {
            rt_kprintf("[USB] vbus inserted -> usb_start\r\n");
            usb_start();
        }

        if (!vbus && usb_on) {
            /* ★ 11-25 开机宽限期内不关：这 3 秒是"无条件先开"的窗口，
             * 让 vbus 线程一进来就关掉的话，强制开启等于白做。 */
            if (g_usb_grace_active) continue;
            /* ★★ 11-25 "主机在线"锁存：有些主机（测试台/某些扩展坞）**不供 VBUS
             * 但数据线可通**，VBUS 检测永远是 0。只要 DTR 还拉着（串口开着）
             * 或收到过数据，就说明对面确实有个活主机在用，不能按 VBUS=0 关掉 ——
             * 实测症状正是"能通信几秒就断"（宽限期一过就被这里关掉）。
             * 主机主动关串口时 DTR 落下，锁存清除，才允许关断。 */
            /* ★ 11-25 放宽到 120 秒（原 30 秒）。
             * 依据：上位机/网页端每 5 秒轮询一次，正常绝不会静默 2 分钟；
             * 真静默 2 分钟基本等于"没人用了/线拔了"，此时关掉省电是合理的。
             * 不采用"永不关"——那是拿功耗换稳定，用户明确否掉了。 */
            { extern volatile rt_tick_t g_usb_last_rx_tick;
              if (g_usb_last_rx_tick &&
                  (rt_tick_get() - g_usb_last_rx_tick) < rt_tick_from_millisecond(120000))
                  continue; }
            rt_kprintf("[USB] vbus removed -> usb_stop\r\n");
            usb_stop();
        }
        g_usb_vbus_prev = (uint8_t)vbus;
    }
}

/* ===== 充电状态轮询 (08-26): 内置充电器状态 → LED + USB 启停 =====
 * sifli_charge 的 VBUS_RDY/EOC 事件回调跑在 PMUC 中断上下文, 且事件不连续;
 * 这里 1s 轮询 detect(插入)/full(充满), 简单可靠。
 * 状态: 无充电 -> LED1 灭; 充电中 -> LED1(PA5) 蓝灯常亮; 充满 -> LED1 灭
 *       (08-29 起充电指示收敛到蓝灯 LED1, 旧"黄慢闪/绿常亮"注释已作废)。
 * 10-05 方案B: 同一拍还负责把 VBUS 状态变化通知给 usb_vbus_thread（USB CDC 启停）。
 * 充电电流(08-27): 400mAh 电池按 0.5C 设 200mA(覆盖 SDK 默认 65mA)。每次轮询
 * 到"充电中"都重新应用 —— 深睡时充电器被 FORCE_RST 复位(CHG_CR1 配置丢失),
 * 唤醒恢复后插入充电也能保证电流正确; 纯寄存器写, 1s 一次开销可忽略。 */
#define CHG_CC_CURRENT_MA   200
static rt_timer_t g_charge_poll_timer = RT_NULL;

/* 前向声明: 充电器中断自检/复位(定义在下方, 充电轮询里要调用) */
static void charge_irq_guard(void);

static void charge_poll_cb(void *param)
{
    (void)param;
    uint8_t state = 0, detect = 0, full = 0;
    /* 08-31: 先复查充电器中断有没有被意外重新使能(OTA 重启后 EOC 中断风暴),
     * 必须在碰串口/充电状态之前做, 否则风暴期间本回调根本排不上队。 */
    charge_irq_guard();
    rt_err_t dr = rt_charge_get_detect_status(&detect);
    if (dr == RT_CHARGE_EOK && detect) {
        state = 1;   /* Type-C 已插入 */
        if (rt_charge_get_full_status(&full) == RT_CHARGE_EOK && full)
            state = 2;   /* 已充满 */
        /* 充电中: 确保 CC 电流 200mA(深睡 FORCE_RST 复位后配置丢失, 每次重应用) */
        rt_charge_set_cc_current(CHG_CC_CURRENT_MA);
    }
    /* 诊断打印(08-26 加的"未插电误报黄闪"排查)已移除(08-27): 问题定位为配置未切
     * SIFLI, 已修复; 每秒一条刷屏无意义。 */
    bt_multi_set_charge(state);

    /* 方案B: USB CDC 启停随 VBUS 状态(与充电指示同源)。
     * 只在读取成功时判边沿 —— 读失败不当作"拔出", 避免误停 CDC;
     * 真正的启停由 usb_vbus_thread 执行(重活不放在本定时器回调里)。 */
    if (dr == RT_CHARGE_EOK && usb_sem) {
        uint8_t vbus = detect ? 1 : 0;
        if (vbus != g_usb_vbus_prev)
            rt_sem_release(usb_sem);
    }

    /* 12-20: OTA 会话空闲超时自恢复（主机中途断流后不拔插也能回到正常状态）。
     * 常开、无额外定时器：非 OTA 态就是一次标志位判断，开销可忽略。 */
    { extern void ota_idle_check(void); ota_idle_check(); }
}

/* 在 charge 设备注册(INIT_DEVICE_EXPORT 的 charge_init 找 "charge" 设备)之后运行;
 * 首次查询推迟到 1s 后第一次 tick —— 确保 power_init() 里的 led_init() 已配置 LED GPIO
 * (power_init 由 app_main 手动调用, 晚于本 INIT_APP_EXPORT; 插着开机 1s 内显示即可)。 */
/* 08-31: 彻底关断充电器中断的统一实现（关 NVIC 向量 + 清 CHG_CR4 全部 IE 位 + 清挂起）。
 *
 * 为什么要清"全部"IE 位而不只是 IE_EOC？
 *   驱动 sifli_config_charge_irq() 使能了 VBUS_RDY(双边沿)/VBAT_HIGH(上升沿)/
 *   EOC(上升沿)/CV 等多个源。只清 IE_EOC，其它源仍会拉 PMUC 中断线，ISR 里
 *   `status` 寄存器照样带着 EOC 状态位，仍会走到 LOG_I("eoc: %d") 那条分支。
 *
 * 为什么要清 NVIC pending？
 *   HAL_NVIC_DisableIRQ() 只写 ICER（屏蔽），不写 ICPR（清挂起）。若在关断前
 *   中断已挂起，一旦后续任何路径重新使能 PMUC_IRQn，挂起的中断会立刻触发。
 *
 * 为什么必须连 CHG_CR4 一起清？
 *   CHG_CR4 是充电器模块内部寄存器。深睡时 power_analog_domain_off() 对充电器
 *   做 FORCE_RST，CHG_CR4 会回到复位默认值（很可能带中断使能）。若唤醒后没有
 *   恢复/重清，EOC 中断会在充满复充的临界点重新炸开。power.c 已补 CHG_CR4 的
 *   保存/恢复，这里再兜一层。 */
#define CHG_CR4_IE_ALL_Msk   (PMUC_CHG_CR4_IE_VBUS_RDY_Msk  | \
                              PMUC_CHG_CR4_IE_VBAT_HIGH_Msk | \
                              PMUC_CHG_CR4_IE_ABOVE_REP_Msk | \
                              PMUC_CHG_CR4_IE_ABOVE_CC_Msk  | \
                              PMUC_CHG_CR4_IE_CC_MODE_Msk   | \
                              PMUC_CHG_CR4_IE_CV_MODE_Msk   | \
                              PMUC_CHG_CR4_IE_EOC_Msk)
#define PMUC_NVIC_BIT        (1UL << (PMUC_IRQn & 0x1FUL))

/* 方案B(USB 插入检测并入充电检测)配套：是否保留 VBUS_RDY 中断使能。
 * VBUS_RDY 同时是充电器唤醒源(PMUC.WER_CHG)的事件源 —— 要让它能把 DEEP 唤醒，
 * 这里的 IE 位就不能清。只保留它一个，EOC 等其余源照旧全清，
 * 且 NVIC 侧 PMUC_IRQn 始终关闭 ⇒ 不会重新引入 EOC 中断风暴。 */
#if USB_WAKE_BY_PMUC
#define CHG_CR4_IE_KEEP_Msk  (PMUC_CHG_CR4_IE_VBUS_RDY_Msk)
#else
#define CHG_CR4_IE_KEEP_Msk  (0)
#endif
/* 实际要关掉的位 = 全部 IE 去掉"保留位" */
#define CHG_CR4_IE_KILL_Msk  (CHG_CR4_IE_ALL_Msk & ~CHG_CR4_IE_KEEP_Msk)

static void charge_irq_disable_all(void)
{
    HAL_NVIC_DisableIRQ(PMUC_IRQn);
    hwp_pmuc->CHG_CR4 &= ~CHG_CR4_IE_KILL_Msk;
    /* 清可能已挂起的 PMUC 中断（PMUC_IRQn=48 -> ICPR[1] bit16） */
    NVIC->ICPR[PMUC_IRQn >> 5] = PMUC_NVIC_BIT;
    __DSB();
    __ISB();
}

/* 08-31: 自检 + 条件复位。供 1s 充电轮询调用，自愈"被意外重新使能"的情况
 * (OTA 升级重启后实测 EOC 中断风暴)。先读后判：没被重新使能就一个寄存器都不写，
 * 每秒一次几乎零开销；一旦发现 IE 位或 NVIC 使能位又亮了，立刻重新关断。 */
static void charge_irq_guard(void)
{
    if ((hwp_pmuc->CHG_CR4 & CHG_CR4_IE_KILL_Msk) ||
        (NVIC->ISER[PMUC_IRQn >> 5] & PMUC_NVIC_BIT))
    {
        charge_irq_disable_all();
        rt_kprintf("[CHG] PMUC IRQ re-enabled unexpectedly, disabled again\n");
    }
}

/* 08-27: 尽早关闭充电器 PMUC 中断(INIT_DEVICE_EXPORT, 紧跟驱动 INIT_PREV_EXPORT 之后)。
 * 驱动 sifli_charge_device_init 在 INIT_PREV_EXPORT 使能 PMUC_IRQn + EOC 中断; 若此时已
 * 插电且电池在 EOC 临界, 中断风暴从启动早期就开始刷屏/拖慢系统。本函数紧随其后关掉,
 * 窗口最短。charge_led_poll_init 里保留同款关闭作双保险(深睡唤醒后异常重使能兜底)。 */
static int charge_irq_disable_early(void)
{
    charge_irq_disable_all();
    return RT_EOK;
}
INIT_DEVICE_EXPORT(charge_irq_disable_early);

static int charge_led_poll_init(void)
{
    /* 08-27: 关闭充电器 PMUC 中断(彻底) —— EOC(充满)中断在充满后复充循环里反复触发
     * (实测 4~5ms 一次刷屏 "sifli_charge ISR: eoc", 中断风暴把系统拖死)。本固件充电
     * 状态全靠 1s 轮询读 CHG_SR(detect/full), 不依赖任何充电中断, 故直接关掉整个
     * PMUC_IRQn 中断向量(比只清 IE_EOC 更彻底: 电平/边沿/触发模式异常都能兜住)。
     * 影响评估: ①VBUS_RDY/VBAT_HIGH 中断也一并关——本固件均不依赖(插拔检测走 PA44
     * GPIO, 充电状态走轮询); ②深睡插充电器唤醒走 WER_CHG 唤醒源, 不经 NVIC 中断,
     * 不受影响; ③深睡 FORCE_RST 复位充电器后 CHG_CR4 复位值默认关中断, 唤醒后
     * NVIC 复位也默认 disabled, 无需重复处理。
     * 08-31 更正: 上面第③条的"复位值默认关中断"并不成立 —— CHG_CR4 是充电器内部
     * 寄存器, FORCE_RST 后的默认值不受控; 且驱动只在 INIT_PREV 配过一次。故改为
     * power.c 里保存/恢复 CHG_CR4(见 power_analog_domain_off/on), 这里再全量清一次。 */
    charge_irq_disable_all();

    g_charge_poll_timer = rt_timer_create("chg_led", charge_poll_cb, RT_NULL,
        rt_tick_from_millisecond(1000),
        RT_TIMER_FLAG_PERIODIC | RT_TIMER_FLAG_SOFT_TIMER);
    if (g_charge_poll_timer) {
        rt_timer_start(g_charge_poll_timer);
    }
    return RT_EOK;
}
INIT_APP_EXPORT(charge_led_poll_init);

static const char *action_name(button_action_t action)
{
    switch (action)
    {
    case BUTTON_PRESSED:      return "BUTTON_PRESSED";
    case BUTTON_RELEASED:     return "BUTTON_RELEASED";
    case BUTTON_LONG_PRESSED: return "BUTTON_LONG_PRESSED";
    case BUTTON_CLICKED:      return "BUTTON_CLICKED";
    default:                  return "unknown";
    }
}

/*==============================================================================
 * 空中鼠标 (Air Mouse) — 陀螺仪积分相对位移方案
 *
 * 数据流: IMU(104Hz) → 去偏置 → 静止检测/bias跟踪 → 迟滞死区
 *         → 单级EMA → 累积 → 节流发送(8ms) → BLE HID
 *
 * 设计要点 (解决旧实现"乱飘"/"不跟手"):
 *   1. 去掉所有高频 rt_kprintf (旧代码每帧打印, 占用 ~10% CPU)
 *   2. 单级EMA滤波, 驱动层IIR已关闭 (旧双重滤波延迟>50ms)
 *   3. 双阈值迟滞死区 (旧硬死区边界抖动)
 *   4. 静止检测+滑动平均自适应零漂 (旧强制±1漂移导致bias随机游走)
 *   5. 发送由独立线程按固定节拍(10ms)刷新累积位移, 匹配BLE连接间隔, 避免超发丢帧
 *============================================================================*/

/* --- 灵敏度与位移 --- */
#define MOUSE_MAX_MOVE           127      /* 单次上报最大位移 (HID 报告是 int8, 满量程 ±127) */

/* 三档灵敏度系数：由 KEY L1 设置里的 air_mouse_speed 选择。
 * 中档沿用原有 0.0003 手感，慢档/快档等比缩放。 */
/* ★ 11-13: 回落到原始档位（×1）。
 * 历程：修 CTRL2_G 位域后读数不再虚高 4 倍，曾补 ×4 → 用户"太快" → ×2 → 仍"太快"，
 * 故直接回到最初的三档数值，不再做补偿；如需更慢，可在 app 里选更低的档位，
 * 或把这三个数继续等比下调。 */
/* ★★★ 11-13 重要：增益是【按帧】算的（dx = sx_eff × sens，每帧一次），
 * 所以 **ODR 翻倍 ⇒ 同样转速下光标速度也翻倍**。
 * ODR 104→208 之后必须把系数减半才能保持原来的手感。
 * 这里正好取 104Hz 时那组（用户认可的 0.00015/0.0003/0.0006）的一半。
 * ⚠️ 以后改 ODR 或改发送周期，都要按比例回调这个表。 */
/* 11-13: ODR 退回 104Hz ⇒ 增益按比例翻倍，回到用户认可的 104Hz 那组数值。 */
/* 12-22: ODR 104→208Hz（配合 BLE 7.5ms / 输出 125Hz），按帧计算的增益减半，
 * 保持与 104Hz 相同的物理灵敏度（mdps → px 与采样率无关）。 */
/* 12-22 晚：手持实测中档 0.00015 略快，整体等比 ×0.91（约 -9%），三档相对关系不变。 */
static const float MOUSE_SENS_TABLE[3] = { 0.000068f, 0.000136f, 0.000272f };
/* 11-13: 支持运行时覆盖（shell `sens <系数>`），方便现场找到"跟手但不飘"的点。
 * 0 = 不覆盖，走 app 里的速度档位表。 */
static volatile float g_sens_override = 0.0f;

static float mouse_sens(void)
{
    if (g_sens_override > 0.0f) return g_sens_override;
    uint8_t speed = key_config_get()->air_mouse_speed;
    if (speed >= 3) speed = AIR_MOUSE_SPEED_MEDIUM;
    return MOUSE_SENS_TABLE[speed];
}

/* --- 连接时校准 (成熟产品三层校准之第2层) ---
 * BLE 连接后不立即采样, 而是先等设备静止。
 * 静止检测用帧间差分 (相邻帧差值), 不受零漂影响 —
 * 即使设备零漂很大 (如2000mdps), 只要不动, 差分就接近0。
 */
#define MOUSE_CALIB_WAIT_STILL  40       /* 等待静止的连续帧数 (~0.19s@208Hz) */
#define MOUSE_CALIB_FRAMES      120      /* 校准采样帧数 (~0.58s@208Hz) */
#define MOUSE_CALIB_DIFF_THRESH 800      /* 帧间差分阈值 (mdps), 静止时差分<此值 */
#define MOUSE_CALIB_TIMEOUT_FRAMES 520   /* 等待静止超时(~2.5s@208Hz): 一直不静止也强制放行,
                                            由运行时自适应(Step2)后台修正 bias, 绝不让鼠标
                                            因校准卡死(08-26 断连重连体验修复) */

/* --- 静止检测与自适应零漂 (第3层, 运行时无感修正) --- */
/* 静止判定用【三重证据】：①平滑帧间差分小 ②去偏后速率小 ③加速度净转角小。
 * ②是①的盲区补丁: 匀速 yaw 旋转(空中鼠标左右移动)时差分≈0 且 acc 门控看不到
 * (绕重力轴旋转时重力方向不变) → 只看差分会把真实运动吸收进 bias → 停下后
 * rate 反向 → "向右移动停下后往左飘"。速率判据挡掉匀速移动(>600 冻结)。
 * ③挡非 yaw 旋转(俯仰/滚转, 重力方向偏转)。 */
#define MOUSE_STILL_DIFF_THRESH   800      /* ① 真静止平滑差分阈值 (mdps), 对齐校准层 */
#define MOUSE_SDIFF_EMA_NUM       2        /* 平滑差分EMA: (旧*3+新*2)/5, 新值权重0.4 */
/* 12-22: 250 → 450。208Hz 切换后实测静止仍有 ~300mdps 残差(旧 ODR 存的零偏 +
 * 激活/回连采样残差)，在径向死区扣除 150mdps 后仍会以 ~9px/s 推着光标往左上走。
 * 250 的上限让运行时收敛永远学不到这份残差；放宽到 450 后可被静止路径吸收。
 * 真实慢速移动(>350mdps)仍会被径向死区判为 active 而冻结 bias 更新，风险可控。 */
/* 2.0.6: 实测换设备后冷/热漂移残差可达 1.2~1.6dps（日志 rate=(-988,1649)、
 * (1305,-1116)），450 的上限让坏设备运行时零偏永远学不进去（cnt 恒 0、t=0），
 * 停手后残差持续推光标。现放宽到 1100：仍受 !deadzone_active + !acc_rotating 门控
 * （真正移动会先被死区判 active 而冻结），且更新 bias 时同步扣掉静止基线对应的
 * 屏幕系增量，避免吸收残差后反向漂移。 */
/* 2.0.8: 回退 1100 → 450。2.0.7 日志实证：按住期间换向瞬间 f 落进死区后，
 * 放宽到 1100 的"单帧残差"门控在 20 帧(96ms)内就把真实运动/手抖学进 bias，
 * 这台设备原本很准的 bias (1566,-3192,-1316) 被拖到 (1325,-3101,-1897)（z 偏 580mdps）。
 * 现在 bias 学习只在 REST 冻结态且持续 ≥120 帧(~0.58s) 后才允许，且系数放慢到 0.01；
 * 门限留给 REST 状态下吸收较慢的温漂，不再靠单帧死区判定。 */
#define MOUSE_BIAS_RATE_LIMIT     450      /* ② 常规收敛去偏速率上限 (mdps) */
/* ★★★ 11-10: **尚未拿到有效 bias 时**用这个宽门限。
 * 故障现场：上电时设备被拿在手上(一直在动) → 校准等不到静止 → 超时走
 * "bias=0 (runtime adapt will fix)"。而 LSM6DS3TR-C 出厂零偏可达 ±2000 mdps，
 * bias=0 ⇒ 去偏后 |rate| 恒 >250 ⇒ `rate_small` 永远不成立 ⇒ 自适应收敛被永久挡住
 * ⇒ `idle_still`(|rate|<1000) 也永远不成立 ⇒ **状态机卡在 ACTIVE**：
 * 陀螺 104Hz + 编码器 1ms 轮询 + BLE 15ms + 持有 LIGHT 锁(禁止 DEEP)。
 * 实测就是这样白烧了 **484 秒**，直到长时静止路径(alpha 0.01)慢慢把 bias 追回来才掉下去。
 * ⇒ bias 无效时把门限放宽到覆盖出厂零偏，让它在第一次"差分稳定"时就把零漂学进来
 *   （alpha 0.03，约 1s 收敛），随后 idle 判定立刻恢复。
 *   风险仅存在于"首次未校准"的极短窗口：此时 rate 本来就不代表真实角速度，
 *   且 acc_rotating 仍然挡着旋转，匀速平移的误吸收代价远小于卡死 8 分钟。 */
/* ★★★ 11-13 关键收敛：2500 → 400。
 * 2500 是早期为了"bias=0 时能追上 ±2000 出厂零偏"设的，但代价是
 * **允许把 ≤2.5dps 的真实运动吸收进 bias** —— 日志实测 bias 从 (1627,-3772)
 * 被拉到 (-7195,6452)（差 9000mdps），手一停光标就狂甩。
 * 现在有了 flash 持久化 + 激活采样，初始零偏基本是准的，不再需要这么宽的追捕范围。
 * 收紧到 400 ⇒ 单次可吸收的运动量被限制在 0.4dps 以内，最坏情况也不会造成明显反向漂移。 */
#define MOUSE_BIAS_RATE_LIMIT_BOOT 400
/* ★ 11-13: 0.03 → 0.08。
 * 实测停下来之后 bias 要 ~0.5s 才追上（alpha 0.03 时 15 帧只走了 37%），
 * 这段时间残差仍在 1000mdps 量级、还能把光标推动 ⇒ 用户感知"停下还要飘一下"。
 * 提到 0.08 后同样 15 帧能走 70%+，收敛时间压到 ~0.15s。
 * 风险控制：仍受 rate_small(|rate|<250) + is_still(差分<800) + !acc_rotating 三重门控，
 * 真实运动不会被吸收。 */
/* ★ 11-13: 0.08 → 0.12。
 * 用户反馈"第一次激活会先往一个方向走一段才正常"——那是激活时零偏采样被跳过
 * (手在动)后，运行时收敛在追零漂的过程。加快一点能明显缩短这段漂移。
 * 门控不变(rate_small + is_still + !acc_rotating)，真实运动仍不会被吸收。 */
#define MOUSE_BIAS_TRACK_ALPHA_STILL 0.01f /* 2.0.8: 0.06→0.01, REST 冻结局确认 ≥120 帧(~0.58s) 后才慢调 (tau≈0.48s) */
#define MOUSE_BIAS_TRACK_LONG    0.01f     /* 长时绝对静止强制收敛 (残差>250 时 rate 判据会挡
                                             常规收敛, 此路径保证残差仍能回退) */
#define MOUSE_STILL_LONG_DIFF    200       /* 长时静止判定差分上限 (mdps): 接近绝对静止
                                             (放下设备差分<50~100); 流畅慢速移动差分 200+
                                             不会误触发, 避免把慢速运动当静止吸收 */
/* 加速度方向净转角检测(旋转 vs 静止/平移, bias 更新门控):
 * 静止时重力方向在传感器坐标中稳定; 非 yaw 旋转时持续偏转。用窗口内【净转角】
 * 分辨: 慢速旋转(≥~13°/s)8帧净转角超 1°, 手持微颤是高频来回(净转角≈0);
 * 挥动时线性加速度方向剧变同样判"旋转"→ 冻结 bias, 正确(运动时本就不该更新)。
 * 注意: 绕重力轴(yaw)旋转不改变重力方向 → 本门控盲区, 由 ② 速率判据补。 */
#define MOUSE_ACC_ROT_WIN        16       /* 净转角窗口(帧), 16帧≈77ms@208Hz */
#define MOUSE_ACC_ROT_SINSQ    0.00030f  /* 窗口净转角阈值 sin²(1°): 超过=设备在旋转 */
#define MOUSE_STILL_THRESH       1000     /* 空闲判定角速度阈值 (mdps, 去偏置后, ~1.0dps):
                                            匀速移动时 rate 大不会误判静止 */
#define MOUSE_STEADY_FRAMES      200      /* 读数持续平稳 ~2s ⇒ 判为零漂并强制收敛
                                             参考 MOUSE_BIAS_TRACK_ALPHA_STEADY 的说明 */
#define MOUSE_BIAS_TRACK_ALPHA_STEADY 0.05f /* 长稳态收敛系数: 比常规 0.03 更快,
                                             2s 后残余 767mdps 约 0.6s 压到 100 以内 */
#define MOUSE_STILL_FRAMES       120      /* 2.0.8: 20→120 (~0.58s), REST 持续帧数确认后才学 bias */
#define MOUSE_STILL_LONG_FRAMES  50       /* 长时绝对静止帧数 (~0.5s): 人手匀速移动必有抖动
                                            打断差分, 差分持续<800 达 0.5s 只有放下/真静止
                                            能做到 → 触发强制收敛(残差大也能回退) */

/* --- 双阈值迟滞死区 --- */
/* 09-01 手感微调: 1200/600 → 900/450 —— 上挥是慢速动作, 原 1.2dps 阈值
 * 把小幅度上挥吞掉(用户反馈"上有点难上"), 适度降低让慢速挥动更易激活。 */
/* ★ 11-13: 900/450 → 1200/600。
 * 修好量程和姿态放大之后，真实残差只剩几十~几百，但**停止瞬间的余速**仍有 500~1000，
 * 900 的门限压不住 ⇒ "停下后随机方向溜一小段"。抬高后这类余速直接被死区吃掉，
 * 代价是慢速动作需要更明显才能起步（配合之前灵敏度 ×2，整体手感仍偏快）。 */
/* ★ 11-13 二次调整：1200/600 → **1000/500**。
 * 用户反馈"晃一下慢一拍"。死区是"必须先超过才启动"的门槛：
 * 1200 意味着要加速到 1.2dps 光标才开始动，起步那 20~30ms 是空白的，
 * 叠加 EMA 就是"慢半拍"的观感。降到 1000 起步更跟手。
 * 漂移风险已可控：现在零偏来自 flash + 激活采样，收敛残差通常 <100mdps，
 * 离 500 的退出门限还有很大余量。 */
/* 12-22 重写: 径向迟滞死区（按向量模长, 不再逐轴减门槛 / 轴锁定）。
 * 旧 1000/500 叠着主流向抑制, 起步要 1dps, 斜向/慢速都发木; 现在 One Euro 已在
 * 滤波级压住静止噪声, 死区只负责"停住"判定, 进入门槛降到 0.35dps/退出 0.15dps。 */
#define MOUSE_DZ_ENTER           350.0f   /* mdps: 合向量进入门限 (~0.35dps) */
#define MOUSE_DZ_EXIT            150.0f   /* mdps: 合向量退出门限 (~0.15dps) */

/* --- 输出级 1€ (One Euro) 自适应低通 ---
 * 输入/输出为屏幕系角速度, 滤波内部用 dps (mdps*0.001):
 *   cutoff = FC_MIN + BETA * |d(rate)/dt|
 * 静止(速度估计≈0): fc≈8Hz, α≈0.32, 压住手持微颤/噪声;
 * 快速换向(速度估计 200~500dps/s): fc≈38~83Hz, α≈0.70~0.84, 滞后 1~2 帧。
 * 相比旧固定 EMA(0.95≈0.5ms 几乎不过滤) / 更早 0.45(~10ms): 该静时静, 该跟时跟。 */
/* 12-22 抖动二轮（真机 jitlog 实测后定案）：
 * 实机逐帧捕获显示：出包节拍均匀（9~10ms），但慢速平移时 raw 陀螺在 10~13Hz
 * 有 300~1000mdps 峰（手部生理微颤），且 edx RMS 达 10~24dps/s —— 原 1€ 直接
 * 用 fc=fcmin+beta*|edx|，微颤把截止长期顶在 4~6Hz，fcmin 降到 3 仍只衰减到 0.5。
 * 方案：fcmin=2.5Hz 压低稳态截止 + beta=0.20 保持快速换向响应 + 速度死区 10dps/s：
 * 微颤/噪声不抬截止；真正快速挥手(edx>100)仍能把截止推到 20Hz+（阶跃 90%≈2 帧）。 */
#define MOUSE_OE_FC_MIN          2.5f
#define MOUSE_OE_BETA            0.20f
#define MOUSE_OE_VDEAD           10.0f   /* dps/s: 速度估计死区，过滤微颤/噪声引起的假速度 */
#define MOUSE_OE_DCUTOFF         1.5f
#define MOUSE_OE_FC_MAX          80.0f
#define MOUSE_OE_DPS_SCALE       0.001f

/* --- 2.0.8/2.0.9: REST/MOVE 静止状态机 (参考 NMNI: No Motion No Integration) ---
 * 2.0.7 实测结论：手持"停住"时残余速率有 0.5~1.0dps（手腕慢沉+生理微颤），
 * 零偏校准压不掉；而"窗口内 f 极差<250"的稳定判据在微颤下永远不满足，基线一次都不生效。
 * 2.0.9: 固定阈值(0.8/1.2dps)只适配了上一台设备，换一台噪声/残差不同的设备就失配。
 * 现在阈值全部由【本机实测】在线生成：
 *   - 静止噪声/tremor 水平 g_rest_noise：REST 期间对 |f-slow| 做 EMA（每台设备自己测）；
 *   - 进入门限 enter = clamp(2.5*noise+400, 600..1400) mdps
 *   - 退出门限 exit  = clamp(4.0*noise+500, 900..2200) mdps
 *   - 原始立即唤醒门限 = clamp(3500+4*noise, 3800..6500) mdps
 *   - 激活时静默门控用【本机】去偏后的残余做初始基线，避免残差 1~2dps 的设备
 *     相对零基线永远进不了 REST（死锁）；
 *   - bias 学习不再设固定残差上限，只要处于 REST 且持续 ≥120 帧即可慢调，
 *     由 REST 状态机保证此刻是静止，适配各设备零漂大小。
 * 状态机本身：
 *   - MOVE: 输出 f - rest_zero；慢速均值 slow 相对基线持续落入 enter 内 → 进入 REST。
 *   - REST: 输出恒 0（不积分），rest_zero 向 slow 跟踪吸收手腕慢沉/温漂；
 *           快滤波相对基线超过 exit 连续 3 帧或原始超过立即唤醒门限 → 退出恢复输出。 */
#define MOUSE_REST_SLOW_ALPHA     0.08f   /* 慢速 EMA 系数 (tau≈12.5 帧≈60ms@208Hz) */
#define MOUSE_REST_ENTER_RATE     800.0f  /* 兼容保留: 初始默认进入门限兜底 */
#define MOUSE_REST_ENTER_FRAMES   32      /* 帧: 连续满足进入门限 (~154ms@208Hz) */
#define MOUSE_REST_EXIT_RATE      1200.0f /* 兼容保留: 初始默认退出门限兜底 */
#define MOUSE_REST_EXIT_FRAMES    3       /* 帧: 连续超出门限即退出 (~14ms) */
#define MOUSE_REST_EXIT_RAW       4000.0f /* 兼容保留: 初始默认原始立即退出门限 */
#define MOUSE_REST_ZERO_ALPHA     0.10f   /* REST 期间 rest_zero 向慢均跟踪的系数 (tau≈10帧≈48ms) */
/* 自适应阈值参数 (mdps) */
#define MOUSE_REST_NOISE_INIT     150.0f  /* 静止噪声初值 */
#define MOUSE_REST_NOISE_MIN      40.0f
#define MOUSE_REST_NOISE_MAX      700.0f
#define MOUSE_REST_NOISE_ALPHA    0.02f   /* 噪声估计 EMA (tau≈50 帧≈0.24s@208Hz) */
#define MOUSE_REST_ENTER_MIN      600.0f
/* 2027-01 (v2.0.15): 1400→1000。enter 判据比较的是慢均 slow（EMA α=0.08，噪声标准差仅约
 * 0.2×g_rest_noise），原 2.5*noise 系数在 noise 饱和 700 时把门限抬到 1400mdps，
 * 慢速移动(1~1.4dps)会被判成静止并被 REST 吞掉；封顶 1000 后仍远离慢均噪声(>5σ)。 */
#define MOUSE_REST_ENTER_MAX      1000.0f
#define MOUSE_REST_EXIT_MIN       900.0f
#define MOUSE_REST_EXIT_MAX       2200.0f
#define MOUSE_REST_RAW_MIN        3800.0f
#define MOUSE_REST_RAW_MAX        6500.0f
/* REST 期间 rest_zero 只允许在「相对 REST 进入时固定锚点 base」的安静带内跟踪 slow；
 * 偏离超过 band 即视为真实移动：冻结 zero 并在 3 帧后退出 REST。
 * 用固定 base 而不是当前 zero 作参考，避免慢速斜坡下 zero 一路追赶 slow 把运动吞掉。 */
#define MOUSE_REST_TRACK_BAND_K   0.35f
/* 2.0.1: 启动期/无基线自适应兜底。唤醒门控超时(噪声大或按键瞬间手在动)时基线可能
 * 一直无效，此时不能只等 |slow| 落到 0.6~0.8dps（大残余设备如 5dps 会永远死锁）。
 * 用慢均 vs 更慢滞后均的差判断"速率已稳定"，连续 32 帧稳定且幅值 < 8dps 就锚定基线。 */
#define MOUSE_REST_LAG_ALPHA      0.02f
#define MOUSE_REST_BOOT_STEADY    300.0f
#define MOUSE_REST_BOOT_MAX       8000.0f
#define MOUSE_REST_BOOT_FRAMES    32
/* 2.0.6 停手尾量: raw 连续 3 帧(~14ms)低于 250mdps 且上一帧仍 active 时，
 * 把 One Euro 状态直接收敛到 raw、清 pending 与死区，压掉停手后 2~3px 的滑行尾。 */
#define MOUSE_STOP_RAW_MDPS       250.0f
#define MOUSE_STOP_FRAMES         3
/* --- 停手过渡/稳定性整改 (2027-01, v2.0.14; 不涉及基线锚定路径) ---
 * 1) REST 最短驻留：刚进入 REST 时若立刻被微小噪声判出，会反复在 MOVE/REST 间抖动，
 *    每次重锚基线都把残余速率泄漏成位移。进入后至少驻留 N 帧才允许常规退出
 *    (单帧大幅原始运动仍可立即退出)。
 * 2) bias 学习限制：只在 slow/lag 已收敛时学习，且单帧步长有上限（随本机噪声自适应）。
 * 3) 单帧尖峰限幅：One Euro 的 beta 会在单帧大跳变时提高截止频率反而放大尖峰。
 * 4) 死区随噪声抬升：低噪声设备保持原 350/150，噪声大的设备按比例抬高。
 * 5) 无基线冻结：无基线(仅 timeout/boot 等待期)且慢均已稳态时冻结输出，
 *    不让去偏残差在等待 `[REST] enter(boot)` 的窗口内漏成位移；有真实运动照常放行。 */
#define MOUSE_REST_MIN_FRAMES      10      /* REST 进入后最短驻留帧数 (~48ms@208Hz) */
#define MOUSE_BIAS_STEP_MIN        6       /* mdps/帧: bias 学习最大单帧步长下限 */
#define MOUSE_BIAS_STEP_MAX        40      /* mdps/帧: 上限 */
#define MOUSE_BIAS_STEP_NOISE_K    0.05f   /* 步长上限 = clamp(4 + K*noise, MIN..MAX) */
#define MOUSE_BIAS_LAG_K           2.0f    /* slow/lag 收敛判据 = K*noise + B (mdps) */
#define MOUSE_BIAS_LAG_B           100.0f
#define MOUSE_SPIKE_STEP           8000.0f /* mdps/帧: 单帧允许的最大映射速率突变 */
#define MOUSE_SPIKE_BASE           4000.0f /* mdps: 孤立跳变判据底噪裕量 */
#define MOUSE_DZ_ENTER_NOISE_K     0.8f    /* 死区进入自适应斜率 (noise=150 时=350, 不变) */
#define MOUSE_DZ_ENTER_NOISE_B     230.0f
#define MOUSE_DZ_EXIT_NOISE_K      0.6f
#define MOUSE_DZ_EXIT_NOISE_B      60.0f
/* 自适应死区封顶：噪声饱和时不再无限抬高（避免 700 噪声→790 死区把 <0.8dps 慢移吞掉）。 */
#define MOUSE_DZ_ENTER_MAX         550.0f
#define MOUSE_DZ_EXIT_MAX          300.0f

/* --- EMA平滑 (旧, 保留常量仅作历史对照; Step4 已改用 One Euro) --- */
/* 09-01 手感微调: 0.5 → 0.45 —— 上挥幅度波动大(实测 sy -16547↔-6030), 略增平滑减跳变 */
/* ★ 11-13: 0.45 → 0.65。
 * 用户反馈"速度合适了，但有点不跟手/延迟"。平滑是主要的滞后来源之一：
 * alpha=0.45 时间常数约 2 帧(≈19ms)，且低速时会把每帧的小位移再摊薄，
 * 叠加定点量化(位移必须攒够 1px 才发)就变成"迟一拍"。
 * 传感器现在很干净(stilltest span 140)，不需要这么重的平滑。 */
/* ★ 11-13: 0.8 → 0.9。传感器 stilltest span=140 很干净，可以把权重提到 0.9
 * （时间常数 ≈1 帧 ≈10ms），进一步降低平滑滞后；若看到光标有细微抖动可退回 0.8。 */
#define MOUSE_EMA_ALPHA          0.95f    /* 新值权重, 越大越跟手但越抖 */

/* ⚠️⚠️ 11-13: IMU ODR 曾短暂提到 208Hz（降采样延迟 9.6ms→4.8ms），
 * 但**功耗敏感**，已退回 104Hz；跟手改由加大 EMA(0.45→0.8) 补偿。
 * 教训：位移增益是**按帧**累加的，ODR 翻倍会让光标速度也翻倍；
 *       且下面这批"按帧计数"的时间窗也要同步换算。两者都要一起动。 */

/* --- 轴对齐旋转角 (补偿传感器安装偏角) ---
 * IMU 物理安装轴与屏幕 X/Y 轴有夹角, 纯 dx=rate_x/dy=rate_y 会让每个方向走斜线。
 * 用 2x2 旋转矩阵把传感器角速度转到屏幕坐标系:
 *   sx = a*rate_x + b*rate_y   -> 屏幕X(左右)
 *   sy = c*rate_x + d*rate_y   -> 屏幕Y(上下)
 * 矩阵整行一起旋转 (保持上下/左右正交), 故调角度不会破坏已对准的上下方向。
 *
 * 偏角用 MOUSE_ROT_DEG 设定(度):
 *   - 上下已准说明接近 45°, 左右带对角就在此附近微调
 *   - 左右漂移【向下】 -> 试着【增大】角度 (50 / 55 / 60)
 *   - 左右漂移【向上】 -> 试着【减小】角度 (40 / 35 / 30)
 * 系数查表给出 (无需浮点库, 编译期固定), 表覆盖 30~60° 步进5°。
 * 注: 旋转后单轴幅度≈原来2倍, 若觉得太快把 MOUSE_SENS 减半。
 */
#define MOUSE_ROT_DEG   45      /* 传感器安装偏角(度), 可调范围 30~60 */

/* 旋转矩阵系数表 [a b; c d] = S*[-cosθ -sinθ; -sinθ +cosθ], S=√2≈1.4142
 * 索引 = (deg-30)/5, 顺序: 30,35,40,45,50,55,60。b 与 c 恒等 (对称)。 */
static const float g_rot_tbl[7][4] = {
    /*30*/ {-1.2247f, -0.7071f, -0.7071f,  1.2247f},
    /*35*/ {-1.1589f, -0.8111f, -0.8111f,  1.1589f},
    /*40*/ {-1.0835f, -0.9091f, -0.9091f,  1.0835f},
    /*45*/ {-1.0000f, -1.0000f, -1.0000f,  1.0000f},
    /*50*/ {-0.9091f, -1.0835f, -1.0835f,  0.9091f},
    /*55*/ {-0.8111f, -1.1589f, -1.1589f,  0.8111f},
    /*60*/ {-0.7071f, -1.2247f, -1.2247f,  0.7071f},
};
#define MOUSE_ROT_IDX  (((MOUSE_ROT_DEG) - 30) / 5)
#if (MOUSE_ROT_IDX < 0) || (MOUSE_ROT_IDX > 6)
#error "MOUSE_ROT_DEG must be in range 30..60"
#endif
/* 编译期从表取4个系数 (零运行时开销) */
static const float ROT_A = g_rot_tbl[MOUSE_ROT_IDX][0];  /* a: rate_x -> sx */
static const float ROT_B = g_rot_tbl[MOUSE_ROT_IDX][1];  /* b: rate_y -> sx */
static const float ROT_C = g_rot_tbl[MOUSE_ROT_IDX][2];  /* c: rate_x -> sy */
static const float ROT_D = g_rot_tbl[MOUSE_ROT_IDX][3];  /* d: rate_y -> sy */

/* --- 加速度计动态滚转补偿 (成熟空中鼠标的做法, 解决"握持滚转导致左右串上下") ---
 * 固定 MOUSE_ROT_DEG 只能补偿一个【固定安装角】; 但手握小设备时【滚转角每次不同】,
 * 同样的"右往左"会因为设备歪了而斜过来, 分出向下分量 -> 左右走不动+往下漂, 且时好时坏。
 *
 * 原理: 加速度计静态下测到的是重力向量。取传感器 X/Y 平面内的重力方向 (gx,gy)(单位向量),
 *   它就代表当前的"屏幕向下"方向。把陀螺角速度按此方向分解:
 *     yaw(水平) = rate_x*gx + rate_y*gy   (绕重力轴 = 屏幕左右)
 *     pitch(垂直)= -rate_x*gy + rate_y*gx (绕水平轴 = 屏幕上下)
 *   等价于"每帧用实时滚转角做旋转", 自动跟随握持姿态, 无需再调 MOUSE_ROT_DEG。
 *
 * 重力方向靠对加速度做【慢EMA】提取 (滤掉挥动时的线性加速度), 滚转本身变化很慢。
 * 若某方向反了, 翻对应符号即可 (1行改动):
 */
#define MOUSE_ROLL_COMP_EN     1        /* 1=加速度计动态滚转补偿(推荐); 0=退回固定角矩阵 */
#define MOUSE_ACC_EMA_ALPHA    0.05f    /* 加速度EMA(慢), 只取重力方向, 滤掉挥动加速度 */
#define MOUSE_ROLL_MIN_NORM2   0.25f    /* g3 XY 投影平方阈值: |g_xy|>0.5(设备倾斜>30°)才用
                                           滚转补偿; 否则(接近水平, 用户实际主姿态)用固定映射
                                           —— 水平时投影小且方向不稳定, 动态分解反而乱(09-01
                                           实测 g3z≈0.99, 投影 0.01~0.3, 方向乱跳) */
#define MOUSE_ROLL_GAIN        1.4142f  /* 恢复旧45°矩阵的√2幅度, 沿用现有死区/灵敏度手感 */
#define MOUSE_ROLL_SGN_X      (+1)      /* 左右方向: 若左右反了改成 (-1)。
                                           09-01 实测: 统一公式后左右反 → 改 +1 */
#define MOUSE_ROLL_SGN_Y      (+1)      /* 上下方向: 若上下反了改成 (-1)。
                                           09-01 pitch 改用 rate_y(实测上挥主绕Y轴)后符号重调 */
/* 光束轴指向: p = MOUSE_BEAM_SGN · (+X), 即设备 X 轴的哪一端指向屏幕。
 * 由【主姿态(平放)时 DIAG 打印的 g3 的 Z 分量符号】唯一确定:
 *     平放 g3z > 0  → -1      (本器件实测平放 g3z≈+0.9x, 取 -1)
 *     平放 g3z < 0  → +1
 * ⚠️ 取值错误只会让【上下整体反】, 左右不受影响; 若改完后 0° 主姿态上下反了,
 *    把它取反即可(1 行)。±90° 的对称性由公式本身保证, 与取值无关。 */
#define MOUSE_BEAM_SGN        (-1)
/* 注: 早期"水平固定映射"独立符号 MOUSE_FLAT_SGN_Z/X 已废弃 —— 统一公式
 * (yaw=ω·g3, pitch=rate_x) 下水平/立着符号物理一致, 不再需要第二套宏。 */

/* --- 手动空中鼠标方向档(09-01 新增后因与滚转补偿冲突被禁用) ---
 * ⚠️ MOUSE_ROLL_COMP_EN=1 的 yaw/pitch 分解具有【绕垂直轴转动不变性】:
 * 设备怎么握(侧握/绕垂直轴转 90°/倒拿) 重力投影 (gx,gy) 与角速度同步旋转,
 * 点积/叉积结果不变 → 光标自动跟手, 已完整覆盖"方向"需求。手动旋转叠加其上
 * = 自动对齐后再手动转一次(双重旋转) → 实测全乱。故默认 AIR_MOUSE_DIR_EN=0,
 * 方向完全交给滚转补偿; 若个别姿态(屏幕朝上平放, 重力 X/Y 投影 <300mg 复用
 * 上次向量)需要手动补偿, 置 1 恢复。 */
#define AIR_MOUSE_DIR_EN        0   /* 09-01 05:20: 暂禁用 —— 旋转叠加在自动姿态补偿
                                        之后=双重变换必乱(用户实测全不对), 需重新设计
                                        (补偿应作用于输入侧或与 u 公式整合, 而非输出叠加) */

/* --- 发送 --- */
/* 刷新节拍: 见 mouse_send_thread. 与 BLE 连接间隔匹配, 避免超发被协议栈合并/丢弃(掉帧感).
 * 节拍 = max(MOUSE_FLUSH_MS, 当前连接间隔+2ms): 语音期 sco_quiet 把间隔拉到 40~80ms,
 * 若按 10ms 出包会耗尽 8 包 TX 池(每连接事件才归还) → 丢帧卡顿; 自适应间隔后任何
 * 参数状态都不超发不丢帧 (08-26 根治, 取代此前的事件驱动慢节拍). */
/* ★★★ 11-28 实测纠正：6ms(166Hz) 会**灌满经典链路**。
 * 现象（用户）：手划完光标才跟过来、但最终位置正确 —— 报文排队后补播。
 * 证据：`[CLS TX] avg=31us`（提交不阻塞）、`rate=17~68/s`；
 *       用户实测 `flush 13`(77Hz) / `flush 16`(62Hz) 都顺畅，`flush 6` 则延迟。
 * 结论：经典 ACL 实际能稳定吃下约 70 帧/秒；166 帧/秒多出来的全部堆在协议栈里，
 *       停手后才慢慢排空 ⇒ "慢半拍"。
 * 定案：按通道取默认节拍，BLE 保持 10ms（它有 8 包 TX 池，另有约束），
 *       经典取 14ms(≈71Hz)，留一点余量给突发。`flush <ms>` 仍可现场覆盖，
 *       `flush 0` 恢复按通道自动。
 * 备注：更早的注释称"经典 ACL 队列比 BLE 宽松、166Hz 压力可控"，实测不成立。 */
#define MOUSE_FLUSH_MS_CLASSIC   14       /* 经典 HID + 手机(仅经典)：≈71Hz，实测不积压 */
#define MOUSE_FLUSH_MS_BLE       10       /* BLE HID：15ms 连接间隔下的稳妥值 */
/* ★★ 11-28 补：连 PC 时经典链路的吞吐比手机宽裕得多，71Hz 在 Windows 上
 * 会看出"一小段一小段"（指针按每个报文做位移+加速，帧少就显跳）。
 * 判据：BLE 也连着 ⇒ 宿主是 PC（PC 基本都走 BLE 回连）⇒ 经典侧放开到 100Hz；
 * 只有经典 ⇒ 手机 ⇒ 保持 71Hz，避免灌队列。 */
/* ★★★ 11-28 定案：PC 端经典通道必须跑高帧率，不能按手机的结论下调。
 * 反复实测的结论（同一台设备、同一套算法）：
 *   PC + 6ms(166Hz)   → 平滑（用户原话"挺顺"）
 *   PC + 12ms(83Hz)   → "一卡一卡跳帧"（位置正确、无延迟，就是步进粗）
 *   手机 + 14ms(71Hz) → 顺（手机链路吃不下更高，高了会积压成"慢半拍"）
 * 原因：经典链路会把相邻报文合并发送；帧率越低，每次合并的位移越大，
 *       视觉上步进越明显。PC 的适配器能承受高帧率，所以保持 166Hz。
 * 现场可用 `flush <ms>` 覆盖，`flush 0` 回自动。 */
#define MOUSE_FLUSH_MS_CLASSIC_PC 6       /* 166Hz：PC 端视觉平滑的关键 */
static volatile uint16_t g_mouse_flush_ms = 0;   /* 0 = 按通道自动；>0 = 用户覆盖 */
static volatile uint32_t g_hid_send_cnt = 0;      /* 累计发送包数(算实测回报率) */
volatile uint32_t g_imu_frames_dbg = 0;           /* 1.3.77 诊断: IMU 回调帧计数 */

/* ★ 1.3.18 排查期加的诊断日志统一开关。
 * 0 = 发版行为（不打任何逐秒诊断，串口干净）
 * 1 = 打开空中鼠标逐秒状态行（[MSDBG] ...），用于排查"动不了/不跟手/不休眠"
 * 注意：`g_imu_frames_dbg++` 仍在每帧执行（一次自增，开销可忽略），
 *       这样打开开关后计数是连续的，不必重启统计。 */
#define MS_DEBUG_LOG   0

/* ★★★ 11-13 重要：IMU 回调里的诊断打印会**阻塞数据通路**
 * `imu_drdy_cb` 是数据就绪回调，里面调 rt_kprintf 是同步串口输出：
 * 115200 波特率下一条 60 字符的日志约 5ms，[DRIFT]+[OUT] 每次两三条 = 10~15ms，
 * 也就是每 2 秒卡一次 10ms+，直接把 104Hz 的帧节奏打乱 ⇒ "晃一下慢半拍"。
 * ⇒ 默认全部关闭，需要排查时用 `mdbg 1` 打开。 */
static volatile uint8_t g_mouse_dbg = 0;

/* ===========================================================================
 * 陀螺上电/唤醒过渡期 (修复"刚连蓝牙/空闲→活跃时光标跳变"的核心)
 *
 * MEMS 陀螺芯片(LSM6DS3)在使能后存在"上电零偏暂态": 头几百毫秒内读数不稳、
 * 偶有尖峰, 并非真实角速度。若直接送进积分器, 光标会瞬间跳变; 且此时
 * 帧间差分很小, 静止检测会误判"已静止"而提前完成校准 → bias 测错 →
 * 残留零偏要靠运行时极慢自适应(α=0.01)花 1~2s 才吸收, 表现为"过一两秒才正常"。
 *
 * 修复: 陀螺使能后, 丢弃随后若干过渡帧的"光标相关处理"(去偏/死区/EMA/累积/输出
 * 与校准), 仅让重力EMA继续收敛(滚转补偿需要); 待陀螺稳定后再正常积分。
 *   - 冷启动(BT刚连): 重力EMA也需从零收敛, 窗口较长 (GYRO_SETTLE_COLD)
 *   - 温唤醒(空闲/外部唤醒): 重力EMA早已收敛, 只需覆盖尖峰, 窗口较短 (GYRO_SETTLE_WARM)
 * 均为编译期常量, 可按实测暂态长度微调。
 * =========================================================================== */
/* 12-22 重写: 旧 24 帧(0.23s) 每次按键/从空闲唤醒都硬丢输出, 是"按下去慢半拍"的
 * 主要来源之一。温唤醒只保留 3 帧(~29ms) 盖住个别上电尖峰; 冷启动 12 帧(~115ms)。 */
#define GYRO_SETTLE_WARM   6    /* 温唤醒: ~29ms@208Hz, 仅丢弃个别上电尖峰 */
/* ★ 12-03 缩短: 64 → 40 帧(~0.38s)。用户反馈"开机前几秒按了不动"——
 * 冷启动这段是硬阻塞（不产生任何输出），能短则短；剩下的上电漂移交给
 * 运行时的零偏自适应收敛（本来就有那层）。 */
#define GYRO_SETTLE_COLD   24   /* 冷启动: ~0.115s@208Hz, 另覆盖重力EMA收敛 */

/* 校准状态机 */
typedef enum {
    CALIB_IDLE = 0,      /* 未校准, bias=0, 不输出 (BLE未连接) */
    CALIB_WAIT_STILL,    /* BLE已连接, 等待设备静止才开始采样 */
    CALIB_SAMPLING,      /* 静止确认, 正在采样 (中途运动则回WAIT_STILL) */
    CALIB_DONE           /* 校准完成, 正常工作 + 运行时自适应 */
} calib_state_t;

volatile uint8_t g_key2_active = 0;        /* 空中鼠标使能: 0=关, 1=开 */
static volatile uint8_t g_key2_hold = 0;   /* 1.3.76: 1=当前是"按住 L1"激活(不自动空闲) */
static volatile uint8_t g_tap_hold_pressed_active = 0; /* TAP_HOLD: 本次按下前已是 ACTIVE(短按松开时切回 IDLE) */
/* 12-23: TAP_HOLD 短按/长按边界改为 300ms（只作用于空中鼠标 TAP_HOLD，SDK 全局长按仍 800ms）。 */
#define MOUSE_TAP_HOLD_SHORT_MS 300
static rt_tick_t g_tap_hold_press_tick = 0; /* 本次按下沿 tick，用来算按压时长 */
static uint8_t g_tap_hold_long = 0;         /* 本次按压 300~800ms 松开：按长按处理，RELEASED 时关闭 */

static uint8_t mouse_button = 0x00;

/* ★ 10-31 新增：合成点击保护窗口。
 * 问题：点击(单击/双击/长按动作)是"按下→15ms→松开"两步合成，
 * 而鼠标发送线程每帧会用【引脚电平】重算并覆盖 mouse_button 再发一帧位移。
 * 若这 15ms 内正好有一帧位移(空中鼠标零偏漂移时一直有)，就会用 btn=0
 * 把刚按下的键位冲掉 → 点击被"抢答"成瞬间按下又松开 → 主机端表现为"点了没反应"。
 * 置位期间线程不再用引脚电平覆盖，保住合成点击的按键位。 */
static volatile uint8_t g_click_hold = 0;
/* 12-23: L3+C 切槽组合键进行中 —— 吞掉 L3 的 LONG_PRESSED/RELEASED/CLICKED，
 * 并暂停按引脚电平重算 mouse_button，直到 L3 物理松开，防止把 L3 再带给新主机。 */
static volatile uint8_t slot_combo_swallow_l3 = 0;
/* 12-23: L3+C1/C2/C3 改为长按切槽 —— 按下先“预备”，满 800ms 的 BUTTON_LONG_PRESSED
 * 且 L3 仍按住才真正切槽；短按只吞键不切槽，避免误触。 */
static uint8_t slot_combo_arm_mask = 0;

/* 鼠标按键状态 = 引脚电平直读（上拉输入: 按下=低电平=1, 释放=高电平=0）。
 * 不引入任何"单击/拖拽"阈值门控: 按下即 down、释放即 up, 纯 1:1 状态映射。
 * 发送线程每帧据引脚电平反推按键位; 按下但无移动时由按键事件回调(L2 分支)
 * 主动发一次 button-only 报告, 保证静止态也能即时上报。 */

/* --- 算法状态 --- */
static int32_t g_bias_x = 0, g_bias_y = 0, g_bias_z = 0; /* 零漂偏置 (mdps, z 轴 09-01 补: 水平固定映射用) */
/* ★ 11-12: 本次【激活】后 bias 是否已被重新验证过。
 * 与 g_bias_valid 的区别：
 *   g_bias_valid  = "曾经拿到过一个 bias"（跨连接/跨激活保留，用于超时兜底沿用）
 *   g_bias_trusted= "当前的 bias 与此刻陀螺零漂吻合"（每次陀螺重新上电都要重验）
 * 为什么必须分开：陀螺零偏随温度/上电状态漂移，实测同一颗芯片
 *   关机前学到的 bias=(2363,-3984)，重新激活后 raw≈(2975,-4427)
 *   ⇒ 残差 (612,-443)。而 g_bias_valid 一直是 1 ⇒ 收敛门限只有 250
 *   ⇒ `rate_small` 永远不成立 ⇒ **bias 再也不会被修正**
 *   ⇒ 残差 612 mdps > 死区退出阈值 MOUSE_DZ_EXIT(450) ⇒ 光标持续缓慢漂移。
 * 这正是"激活后不动会慢慢往左飘"的根因（日志 [DRIFT] 里 rate=(483,-351) 就是它）。 */
/* ★ 11-12: "输出已被死区按住" 的连续帧计数。
 * 用于一条比 is_still 更宽松的收敛路径：只要上一帧 dx/dy 都被死区判成 0，
 * 此刻光标就确实没在动，可以放心把当前 rate 吸收进 bias。
 * 专门对付"停下来之后因温漂残留而在 450~900 滞留区慢慢飘"。 */
/* ★ 11-12: 连续"读数平稳"(is_still) 的帧数，**不看速率大小**。
 * 用来区分"真实慢速平移"和"零漂"：两者 sdiff 都很小，但零漂会持续几十秒不变，
 * 真实平移的方向/速度几百毫秒内就会变。
 * 超过 MOUSE_STEADY_FRAMES(≈2s) 仍平稳 ⇒ 判为零漂，强制收敛。 */
static uint16_t g_steady_cnt = 0;
static uint16_t g_dz_still_cnt = 0;
static uint8_t g_bias_trusted = 0;
static uint8_t g_bias_stale = 0;    /* 温度差异大: 值可用但需重采 */
static uint8_t g_bias_valid = 0;   /* 上次校准的 bias 是否有效(跨连接保留, 08-26):
                                      有效则 BLE 重连后直接进入工作态, 不再等待静止
                                      重新校准 —— 解决"断连重连后拿在手上鼠标用不了"
                                      (校准状态机卡在等静止, 而手在动永远不静止) */

/* ============================================================================
 * 零偏持久化（11-13）—— 用户建议：把校准得到的 bias 存起来，下次开机直接用
 * ============================================================================
 * 为什么要存：陀螺每次上电零偏都不同，开机后第一次激活若采样被跳过(手在动)，
 * 就只能从 0 或很久以前的值起步 ⇒ 靠运行时收敛追，表现为"先往一个方向走一段"。
 * 存一份到 flash 后，开机就有合理起点（激活时仍会重新采样修正，因为零偏随温度漂）。
 *
 * flash 布局：KEY_CONFIG 占 0x12328000 起 4 页（含 0x12329000 的 BT_SLOT），
 * 下一张空闲页 0x1232C000 正好空着，用它存一小条记录（4KB 页，只写前几十字节）。
 * 写入策略：只有变化超过 MOUSE_BIAS_SAVE_DELTA 才擦写，避免频繁激活磨 flash。
 * ========================================================================== */
#define MOUSE_BIAS_FLASH_ADDR   0x1232C000u
#define MOUSE_BIAS_MAGIC_V1     0x4D425331u   /* "MBS1": 仅零偏(旧固件) */
#define MOUSE_STORE_MAGIC_V2    0x4D425332u   /* "MBS2": 零偏 + 空中鼠标姿态校准 */
#define MOUSE_STORE_VERSION     3u            /* v3: 基向量投影到 YZ 平面 + 滚转相位基准 roll_ref */
#define MOUSE_STORE_ODR_TAG     208u          /* reserved[3]: 该零偏是在哪档陀螺 ODR 下采的 */
static uint8_t g_bias_need_recap = 0;         /* ODR 变了/旧记录无标记: 首次激活强制重采零偏 */
#define MOUSE_AM_MODE_GRAVITY   0u
#define MOUSE_AM_MODE_BASIS     1u
#define MOUSE_BIAS_SAVE_DELTA   150           /* mdps: 变化小于此值不写 flash */
#define MOUSE_BIAS_FOLLOW_STEP  2             /* mdps/帧: 慢速跟随步长(≈200mdps/秒) */
#define MOUSE_BIAS_CAP_RETRY    3             /* 无 bias 时最多重试几轮(每轮≈0.25s) */
#define MOUSE_BIAS_TEMP_TOL     500           /* 0.01℃: 温度差超过 5℃ 就重新采零偏 */

/* 旧版记录布局保留用于兼容读取。新版在同一页追加姿态校准资料, 统一由
 * mouse_store_save() 整条写入; 擦除任一保存动作都会同时保留另一部分。 */
typedef struct {
    uint32_t magic;
    int32_t  bx, by, bz;
    int32_t  temp_cdeg;
    uint32_t chk;
} mouse_bias_rec_t;

typedef struct {
    /* 前 24B 与 mouse_bias_rec_t 完全一致 */
    uint32_t magic;
    int32_t  bx, by, bz;
    int32_t  temp_cdeg;
    uint32_t chk;
    /* 扩展区: 改动任一字节都必须重算 chk2 */
    uint8_t  version;
    uint8_t  active_profile;
    uint8_t  use_basis;                         /* 0=旧重力映射, 1=使用校准基 */
    uint8_t  profile_valid[AM_BASIS_PROFILE_NUM];
    uint8_t  reserved[4];                       /* reserved[0] bit0: 1=用户显式关闭自动基(amcal use 0) */
    am_basis_t profile[AM_BASIS_PROFILE_NUM];
    uint32_t chk2;
} mouse_store_rec_t;

static am_basis_t g_am_profiles[AM_BASIS_PROFILE_NUM];
static uint8_t    g_am_profile_valid[AM_BASIS_PROFILE_NUM];
static uint8_t    g_am_active_profile = 0;
static uint8_t    g_am_use_basis = 0;
static bool       g_clutch = false;
/* 校准基绕 +X(光束轴) 的滚转跟踪状态: rad; g_am_roll=设备相对校准姿态绕 +X 转过的角度 */
static float      g_am_roll = 0.0f;
static uint8_t    g_am_roll_init = 0;
/* 自动基: 当前槽位无校准数据时, 由重力方向自动生成与旧重力映射等价的基,
 * 不再要求用户做右划/上划两动作; 之后照常走滚转跟踪。reserved[0] bit0 可关闭。 */
static uint8_t    g_am_auto_allowed = 1;
static uint8_t    g_am_auto_wait_logged = 0;
/* 轴系微调角 (0.01°, 存 MBS2 reserved[1..2]): 补偿实测到的固定小角度斜线
 * (例如平放左右划光标斜 ~1.8°: 加速度零偏/陀螺交叉轴/握持倾角合成)。
 * 应用在映射之后、滤波之前, 对输出做一次纯旋转, 保持两轴正交与幅度不变。 */
static int16_t    g_am_trim_cdeg = 0;
#define AM_TRIM_MAX_CDEG 1500   /* 只允许 ±15° 小角度修正, 防止误操作把坐标轴转歪 */

/* amtrim cal 采集状态 (IMU 回调累加, 命令线程读取) */
static volatile uint16_t g_trim_cal_left = 0;
static volatile uint16_t g_trim_cal_cnt = 0;
static volatile float    g_trim_sxx = 0.0f, g_trim_sxy = 0.0f;

static void am_roll_state_reset(void)
{
    g_am_roll = 0.0f;
    g_am_roll_init = 0;
}

static int32_t bias_rec_chk(const mouse_bias_rec_t *r)
{
    return (int32_t)(r->bx * 31 + r->by * 131 + r->bz * 7 + r->temp_cdeg * 13);
}

static uint32_t store_ext_chk(const mouse_store_rec_t *r)
{
    const uint8_t *p = (const uint8_t *)&r->version;
    size_t n = sizeof(*r) - (size_t)(p - (const uint8_t *)r) - sizeof(r->chk2);
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static int bias_values_valid(int32_t bx, int32_t by, int32_t bz)
{
    return bx >= -8000 && bx <= 8000 &&
           by >= -8000 && by <= 8000 &&
           bz >= -8000 && bz <= 8000;
}

static int32_t bias_rec_last_x = 0x7FFFFFFF, bias_rec_last_y, bias_rec_last_z;
static int32_t g_bias_load_temp_cdeg = 0;   /* 开机 flash 记录的采样温度，IMU 初始化后再比对 */

static void mouse_bias_apply_temp(int32_t temp_cdeg)
{
    if (temp_cdeg == 0)
        return;
    extern int lsm_read_temp(int32_t *temp_cdeg);
    int32_t now = 0;
    if (lsm_read_temp(&now) == 0) {
        int32_t d = now - temp_cdeg;
        if (d < 0) d = -d;
        if (d > MOUSE_BIAS_TEMP_TOL) {
            g_bias_stale = 1;
            rt_kprintf("[AirMouse] bias from flash is %d.%02dC away (stored %d.%02dC now %d.%02dC), will re-capture\n",
                       (int)(d / 100), (int)(d % 100),
                       (int)(temp_cdeg / 100), (int)(temp_cdeg % 100),
                       (int)(now / 100), (int)(now % 100));
        }
    }
}

static void mouse_bias_load(void)
{
    extern int rt_flash_read(unsigned int addr, unsigned char *buf, unsigned int len);
    mouse_store_rec_t r;

    memset(&r, 0, sizeof(r));
    memset(g_am_profiles, 0, sizeof(g_am_profiles));
    memset(g_am_profile_valid, 0, sizeof(g_am_profile_valid));
    g_am_active_profile = 0;
    g_am_use_basis = 0;
    g_am_auto_allowed = 1;
    g_am_auto_wait_logged = 0;
    g_am_trim_cdeg = 0;
    am_roll_state_reset();

    /* drv_flash 的 rt_flash_read 返回实际读取字节数(0=失败)，不是 RT_EOK。 */
    if (rt_flash_read(MOUSE_BIAS_FLASH_ADDR, (unsigned char *)&r, sizeof(r)) != (int)sizeof(r))
        return;

    if (r.magic == MOUSE_BIAS_MAGIC_V1) {
        mouse_bias_rec_t *v1 = (mouse_bias_rec_t *)&r;
        if (v1->chk != (uint32_t)bias_rec_chk(v1) ||
            !bias_values_valid(v1->bx, v1->by, v1->bz))
            return;
        g_bias_x = v1->bx; g_bias_y = v1->by; g_bias_z = v1->bz;
        g_bias_valid = 1;
        g_bias_need_recap = 1;   /* v1 无 ODR 标记，按旧 ODR 处理，激活/回连时重采 */
        g_bias_trusted = 0;
        g_bias_load_temp_cdeg = v1->temp_cdeg;   /* 此时 IMU/I2C 尚未初始化，延后读温度 */
        bias_rec_last_x = v1->bx; bias_rec_last_y = v1->by; bias_rec_last_z = v1->bz;
        rt_kprintf("[AirMouse] bias restored from flash (v1) (%d,%d,%d) mdps\n",
                   (int)v1->bx, (int)v1->by, (int)v1->bz);
        return;
    }

    if (r.magic != MOUSE_STORE_MAGIC_V2)
        return;
    if (r.chk != (uint32_t)bias_rec_chk((mouse_bias_rec_t *)&r) ||
        !bias_values_valid(r.bx, r.by, r.bz)) {
        rt_kprintf("[AirMouse] flash store corrupt (bias), ignored\n");
        return;
    }

    g_bias_x = r.bx; g_bias_y = r.by; g_bias_z = r.bz;
    g_bias_valid = 1;
    g_bias_trusted = 0;
    g_bias_load_temp_cdeg = r.temp_cdeg;     /* 延后到 lsm_init 之后比对温度 */
    bias_rec_last_x = r.bx; bias_rec_last_y = r.by; bias_rec_last_z = r.bz;

    int ext_ok = (r.version == MOUSE_STORE_VERSION &&
                  r.chk2 == store_ext_chk(&r) &&
                  r.active_profile < AM_BASIS_PROFILE_NUM &&
                  r.use_basis <= MOUSE_AM_MODE_BASIS);
    if (ext_ok) {
        g_am_active_profile = r.active_profile;
        for (int i = 0; i < AM_BASIS_PROFILE_NUM; i++) {
            if (r.profile_valid[i] == 1 &&
                am_basis_validate(&r.profile[i]) == AM_BASIS_OK) {
                g_am_profiles[i] = r.profile[i];
                g_am_profile_valid[i] = 1;
            } else {
                r.profile_valid[i] = 0;
            }
        }
        g_am_use_basis = (r.use_basis == MOUSE_AM_MODE_BASIS &&
                          g_am_profile_valid[g_am_active_profile]) ? MOUSE_AM_MODE_BASIS : MOUSE_AM_MODE_GRAVITY;
        /* 旧记录 reserved[3] 为 0/旧 ODR：bias 可能相差 200~500mdps（208Hz 下表现为
         * 持续往某方向偏/斜向漂），先保留作兜底，同时要求下次激活重采一份 208Hz 的。 */
        if (r.reserved[3] != MOUSE_STORE_ODR_TAG) {
            g_bias_need_recap = 1;
            rt_kprintf("[AirMouse] bias was captured at old gyro ODR (tag=%u), will re-capture at %uHz\n",
                       (unsigned)r.reserved[3], (unsigned)MOUSE_STORE_ODR_TAG);
        }
        /* 旧记录 reserved[0]=0 默认允许自动基; bit0=1 表示用户显式 amcal use 0 关闭。 */
        g_am_auto_allowed = (r.reserved[0] & 1u) ? 0 : 1;
        {
            int16_t tc = (int16_t)((uint16_t)r.reserved[1] |
                                   ((uint16_t)r.reserved[2] << 8));
            if (tc >= -AM_TRIM_MAX_CDEG && tc <= AM_TRIM_MAX_CDEG)
                g_am_trim_cdeg = tc;
        }
    } else {
        g_am_auto_allowed = 1;
        g_bias_need_recap = 1;
        rt_kprintf("[AirMouse] flash store ext invalid, air-mouse basis ignored (use gravity or auto)\n");
    }

    rt_kprintf("[AirMouse] bias restored from flash (%d,%d,%d) mdps; am mode=%s prof=%u valid=%u%u\n",
               (int)r.bx, (int)r.by, (int)r.bz,
               g_am_use_basis ? "basis" : "gravity",
               (unsigned)g_am_active_profile,
               (unsigned)g_am_profile_valid[0], (unsigned)g_am_profile_valid[1]);
}

/* force=0: 仅零偏变化超过阈值才写; force=1: 校准/模式变化立即写。 */
static int mouse_store_save(int force)
{
    extern int rt_flash_write(unsigned int addr, const unsigned char *buf, unsigned int len);
    extern int rt_flash_erase(unsigned int addr, unsigned int len);
    extern int rt_flash_read(unsigned int addr, unsigned char *buf, unsigned int len);

    if (!g_bias_valid) return 0;
    int32_t dx = g_bias_x - bias_rec_last_x, dy = g_bias_y - bias_rec_last_y,
            dz = g_bias_z - bias_rec_last_z;
    if (dx < 0) dx = -dx; if (dy < 0) dy = -dy; if (dz < 0) dz = -dz;
    if (!force && dx < MOUSE_BIAS_SAVE_DELTA && dy < MOUSE_BIAS_SAVE_DELTA &&
        dz < MOUSE_BIAS_SAVE_DELTA)
        return 0;

    mouse_store_rec_t r;
    memset(&r, 0, sizeof(r));
    r.magic = MOUSE_STORE_MAGIC_V2;
    r.bx = g_bias_x; r.by = g_bias_y; r.bz = g_bias_z;
    r.temp_cdeg = 0;
    {   extern int lsm_read_temp(int32_t *temp_cdeg);
        int32_t t = 0;
        if (lsm_read_temp(&t) == 0) r.temp_cdeg = t;   /* 未初始化时 lsm_read_temp 直接返回错误 */
    }
    r.chk = (uint32_t)bias_rec_chk((mouse_bias_rec_t *)&r);
    r.version = MOUSE_STORE_VERSION;
    r.active_profile = g_am_active_profile;
    r.use_basis = g_am_use_basis;
    r.reserved[0] = g_am_auto_allowed ? 0u : 1u;
    r.reserved[1] = (uint8_t)((uint16_t)g_am_trim_cdeg & 0xFFu);
    r.reserved[2] = (uint8_t)(((uint16_t)g_am_trim_cdeg >> 8) & 0xFFu);
    /* 只有已采到当前 ODR 的零偏才写标记；尚未重采时保持 0，避免把旧零偏“洗白”。 */
    r.reserved[3] = g_bias_need_recap ? 0u : (uint8_t)MOUSE_STORE_ODR_TAG;
    for (int i = 0; i < AM_BASIS_PROFILE_NUM; i++) {
        r.profile_valid[i] = g_am_profile_valid[i] ? 1 : 0;
        r.profile[i] = g_am_profiles[i];
    }
    r.chk2 = store_ext_chk(&r);

    if (rt_flash_erase(MOUSE_BIAS_FLASH_ADDR, 0x1000) != 0) {
        rt_kprintf("[AirMouse] store save FAILED (erase)\n");
        return 0;
    }
    /* drv_flash 的 rt_flash_write 返回实际写入字节数(0=失败)，不是 RT_EOK。 */
    int wr = rt_flash_write(MOUSE_BIAS_FLASH_ADDR, (const unsigned char *)&r, sizeof(r));
    mouse_store_rec_t rb;
    memset(&rb, 0, sizeof(rb));
    if (wr == (int)sizeof(r) &&
        rt_flash_read(MOUSE_BIAS_FLASH_ADDR, (unsigned char *)&rb, sizeof(rb)) == (int)sizeof(rb) &&
        memcmp(&rb, &r, sizeof(r)) == 0) {
        bias_rec_last_x = r.bx; bias_rec_last_y = r.by; bias_rec_last_z = r.bz;
        rt_kprintf("[AirMouse] store saved to flash (bias=%d,%d,%d mode=%s prof=%u valid=%u%u)\n",
                   (int)r.bx, (int)r.by, (int)r.bz,
                   g_am_use_basis ? "basis" : "gravity",
                   (unsigned)g_am_active_profile,
                   (unsigned)g_am_profile_valid[0], (unsigned)g_am_profile_valid[1]);
        return 1;
    }
    rt_kprintf("[AirMouse] store save FAILED (write=%d/%u)\n", wr, (unsigned)sizeof(r));
    return 0;
}

static void mouse_bias_save(void)
{
    (void)mouse_store_save(0);
}
static int32_t g_sdiff_x = 0, g_sdiff_y = 0, g_sdiff_z = 0; /* 帧间差分 EMA 平滑值 (mdps, 三轴) */
static int16_t g_acc_ring[MOUSE_ACC_ROT_WIN][3];       /* 加速度环形缓冲(原始mg), 算净转角 */
static uint8_t g_acc_ring_idx = 0;                     /* 当前写入槽 */
static bool    g_acc_ring_full = false;                /* 缓冲已填满(可算净转角) */
static float   g_pending_dx = 0.0f, g_pending_dy = 0.0f;/* 累积位移 (含小数) */
static bool    g_active_x = false, g_active_y = false;  /* 径向死区激活状态(两轴同步, 保留旧变量名供诊断) */
static am_oneeuro_t g_rate_oe;                          /* 屏幕系角速度 1€ 自适应低通 */
static am_radial_dz_t g_rate_dz;                        /* 径向迟滞死区 */
static float   g_rest_zero_x = 0.0f, g_rest_zero_y = 0.0f; /* 屏幕系静止基线(mdps, 归零偏移) */
static uint8_t g_rest_zero_valid = 0;                   /* 基线已建立(bias 更新时才需同步扣减) */
static uint8_t g_rest_active = 0;                       /* 2.0.8: 1=REST 冻结态 */
static uint16_t g_rest_cnt = 0;                         /* 2.0.8: 连续满足静止进入门限的帧数 */
static uint8_t g_rest_exit_cnt = 0;                     /* 2.0.8: 连续超出门限帧数 */
static float   g_rest_slow_x = 0.0f, g_rest_slow_y = 0.0f; /* 2.0.8: f 的慢速 EMA(静止平均速率) */
static uint8_t g_rest_slow_valid = 0;                   /* 慢均已初始化 */
static float   g_rest_lag_x = 0.0f, g_rest_lag_y = 0.0f; /* 2.0.1: 更慢滞后均, 判 slow 是否已稳 */
static uint8_t g_rest_lag_valid = 0;
static uint16_t g_rest_boot_cnt = 0;                    /* 2.0.1: 无基线时的稳态帧计数 */
static float   g_rest_noise = 150.0f;                   /* 2.0.9: 本机静止噪声/tremor 估计(mdps, 自适应) */
static float   g_rest_g3x = 0.0f, g_rest_g3y = 0.0f, g_rest_g3z = 0.0f; /* 归零时的重力方向(姿态变则基线失效) */
static uint8_t g_rest_g3_valid = 0;
static uint8_t g_tail_cnt = 0;                          /* 停手低 raw 连续帧计数 */
static uint8_t g_out_burst = 0;                         /* 停手后补打 [OUT] 的剩余帧数 */
static uint8_t g_rest_hold_cnt = 0;                     /* REST 进入后的驻留帧数(防抖动反复进出) */
static float   g_rest_base_x = 0.0f, g_rest_base_y = 0.0f; /* REST 进入时的固定锚点(判断慢移/冻结跟踪) */
static float   g_spike_prev_x = 0.0f, g_spike_prev_y = 0.0f; /* 尖峰限幅: 上一帧放行后的映射速率 */
static uint8_t g_spike_hold_x = 0, g_spike_hold_y = 0;       /* 尖峰限幅: 该轴上一帧刚被限过 */
static uint8_t g_spike_init = 0;                             /* 尖峰限幅: 首帧只记录不判 */
/* 会话汇总统计 (mdbg 时退出 ACTIVE 打一行，用于跨设备对比漂移/过渡期泄漏) */
static uint32_t g_stat_frames = 0;
static float    g_stat_out_px = 0.0f;
static uint32_t g_stat_trans_frames = 0;
static float    g_stat_trans_px = 0.0f;
static int32_t  g_stat_bias_x0 = 0, g_stat_bias_y0 = 0, g_stat_bias_z0 = 0;
static float    g_stat_zero_x0 = 0.0f, g_stat_zero_y0 = 0.0f;
static uint8_t  g_stat_zero_ref = 0;

/* 11-18 诊断: 姿态映射的中间量, 供 mdbg [MAP] 打印使用 */
static float   g_dbg_gy3 = 0, g_dbg_gz3 = 0, g_dbg_inv = 0;
static int32_t g_imu_temp_cdeg = 0;   /* 2.1.1: 最近一次诊断周期读到的 IMU 温度(0.01℃) */
static float   g_dbg_yaw = 0, g_dbg_pitch = 0;
static uint8_t g_dbg_g3_rej = 0;   /* 0=accepted, 1=rejected, 2=recovery correction */
/* ★ 11-18 重力向量自愈: acc_rotating 若卡在 1(过度灵敏/标志卡死), g3 只能靠
 * 陀螺积分预测、长期得不到加速度校正 → 越积越偏 → den2 严重偏离 → inv 被钳位
 * → 上下(yaw/pitch 一起)塌陷。实测现象:"只能左右移动、上下失效", 重启后恢复。
 * 这里统计连续旋转帧数, 超过阈值就判定标志卡死, 直接用当前加速度重置 g3。 */
static uint32_t g_rot_streak = 0;
/* 连续"旋转"帧数上限: 208Hz 下 2080 帧 ≈ 10 秒。真手持不可能连转 10 秒 */
#define MOUSE_G3_ROT_STREAK_MAX   (208 * 10)
/* g3 加速度拒绝(Fusion 思路): 合加速度偏差/与预测重力夹角超限时暂不校正;
 * 若连续拒绝过久(比如姿态真的大幅跳变), 缓慢恢复校正, 避免永远只信陀螺。 */
static uint16_t g_g3_reject_streak = 0;
/* 12-22 续: 120 → 40mg。手臂加减速在 40~120mg 时仍会被旧门限放进来；
 * 40mg 对应最大 2.3° 倾斜误差，且要求连续静止 16 帧(~77ms)才吸收，
 * 换向瞬间速度过零的 2~3 帧不会再触发。 */
#define MOUSE_G3_ACC_NORM_TOL_MG   40.0f
/* 12-23 续: 仅静止校正会让“持续使用中”的 g_g3 只靠陀螺积分。零偏残差 300~450mdps
 * 积分几十秒就是几度~十几度，映射轴随之旋转（方向用着用着乱掉）；放一阵进 IDLE，
 * 加速度校正/唤醒重播种又把 g3 拉回 → “久放再拿又正常”。这里加一条慢速运动中校正：
 * 合加速度必须非常接近 1g（≤30mg，对应倾斜误差 <1.7°，线性加速度被挡），且与当前
 * g3 夹角 <12°，每帧只吸收 0.15%（tau≈3.2s）。稳态误差 = 残差/0.312 ≈ 1.5° 以内，
 * 既不会出现之前 0.04/帧 的瞬态 S 形摆动，也不会让误差无限累积。 */
#define MOUSE_G3_ACC_MOTION_TOL_MG   30.0f
#define MOUSE_G3_ACC_MOTION_ALPHA    0.0015f
#define MOUSE_G3_ACC_REJECT_COS    0.9781476f   /* cos(12°) */
#define MOUSE_G3_ACC_RECOVER_FRAMES 312         /* ≈1.5s@208Hz */
#define MOUSE_G3_ACC_RECOVER_ALPHA  0.02f
static uint8_t g_still_cnt = 0;                         /* 连续静止计数 */

/* --- 校准采样缓冲 (中位数+均值, 抑制抖动异常值) --- */
static calib_state_t g_calib_state = CALIB_IDLE;
static uint16_t      g_calib_idx = 0;                      /* 采样索引 */
static uint16_t      g_wait_still_cnt = 0;                 /* 等待静止的连续帧计数 */
static uint16_t      g_wait_still_timeout = 0;             /* 等待静止总超时计数(见 MOUSE_CALIB_TIMEOUT_FRAMES) */
static int32_t       g_calib_buf_x[MOUSE_CALIB_FRAMES];
static int32_t       g_calib_buf_y[MOUSE_CALIB_FRAMES];
/* ★ 11-12: **Z 轴必须一起校准**。
 * 原来只采 x/y，g_bias_z 永远是 0（或只在运行时 trace 路径里慢慢学）。
 * 而当前输出变换（MOUSE_ROLL_COMP_EN=1 的全姿态映射）**不含 rate_x，只用 rate_y 和 rate_z**：
 *     sx ∝ (rate_y·gy3 + rate_z·gz3)/den
 *     sy ∝ σ·(rate_z·gy3 - rate_y·gz3)/den
 * ⇒ Z 轴零漂会同时灌进左右和上下两路 ⇒ **斜向漂移（实测就是"左上"）**，
 *   而且与具体方位（gy3/gz3）有关、与芯片个体无关 ⇒ 换多少颗都会飘，方向还一致。
 * 这就是"好几颗芯片都往左上飘"的系统性根因。 */
static int32_t       g_calib_buf_z[MOUSE_CALIB_FRAMES];
static int32_t       g_last_gyro_x = 0, g_last_gyro_y = 0, g_last_gyro_z = 0; /* 上一帧原始值 (三轴差分用) */
static bool          g_last_gyro_valid = false;            /* 差分是否有上一帧 */
static bool          g_imu_started = false;             /* IMU是否已启动 */
static uint16_t      g_gyro_settle = 0;                 /* 陀螺过渡期剩余丢弃帧(0=已稳定) */
/* 12-22 温唤醒静默门控: 实测 LSM6DS3 陀螺重新上电后, 3 帧 settle 远不够,
 * 残余瞬态会直接输出一包几十像素的位移(用户按激活键不动物体, 光标跳走).
 * 现在 settle 之后再等"去偏后三轴残差连续 2 帧 < 8dps", 最长 10 帧(≈96ms),
 * 门控期间不喂滤波器/不积分, g3 也不做陀螺预测, 瞬态完全丢掉。 */
/* 2.1.2: 4→12 帧并要求三轴去偏残差在窗口内极差 <=600mdps。
 * 2.1.1 日志实测: 唤醒后单帧 z 残差 2251mdps(仍 <8dps 被当成 quiet) 被用来锚定
 * REST 基线 zero=(3185,-336)，而真实稳态残差仅 ~100mdps；基线错 3dps 后
 * |slow-zero| 永远超过进入门限 → REST 死锁，整段会话以 -0.39px/帧 持续左漂。
 * 加极差稳定性后瞬态帧会重置候选窗，只用连续 12 帧稳定残余的均值做基线。 */
#define WAKE_QUIET_FRAMES    12
#define WAKE_GATE_MAX_FRAMES 32
#define WAKE_QUIET_MDPS      8000
#define WAKE_QUIET_SPAN_MDPS 600
/* 2.0.6: 门控超时时若去偏后仍有轴 >4dps（上电瞬态未消，日志实测 raw=(-21210,17360)），
 * 不再无条件放行，每次追加 10 帧等待，最多追加 3 次(~290ms)。 */
#define WAKE_TIMEOUT_MDPS        4000
#define WAKE_GATE_EXTEND_FRAMES  10
#define WAKE_GATE_EXTEND_MAX     3
static uint8_t       g_wake_quiet_cnt = 0;
static uint8_t       g_wake_gate_left = 0;
static uint8_t       g_wake_extend_cnt = 0;
static int32_t       g_wake_min_x = 0, g_wake_min_y = 0, g_wake_min_z = 0;
static int32_t       g_wake_max_x = 0, g_wake_max_y = 0, g_wake_max_z = 0;
static int32_t       g_wake_ring_x[WAKE_QUIET_FRAMES];
static int32_t       g_wake_ring_y[WAKE_QUIET_FRAMES];
static int32_t       g_wake_ring_z[WAKE_QUIET_FRAMES];

/* ★★★ 11-12: 激活瞬间直接采一次零偏（"激活即归零"）。
 * 为什么需要：陀螺每次上电（从低功耗唤醒）零偏都与上次不同，实测可达几百 mdps。
 * 旧的流程是"沿用上次 bias + 靠收敛慢慢追"，而收敛要等 is_still 满足 ⇒
 * 激活后头 1~2 秒必然带着残差输出 = 用户看到的"一激活就往某方向飘，飘一会儿才停"。
 * 这里在 settle 结束后直接连续采样 N 帧取均值，**一次性 snap 到位**，
 * 把那段"漂一会儿"的窗口直接抹掉。
 * 安全性：只有当采样窗口内的极差(最大-最小)足够小(确实静止)才采纳并置 trusted；
 * 否则丢弃采样，交回原来的收敛逻辑 —— 用户拿着乱甩时激活不会把运动学进 bias。 */
/* ★ 11-23 调整：用户反馈"激活时手明明静止，还是会先飘一小段再停"。
 * 原因是 **陀螺上电热瞬态**：刚使能后的零点不是恒定值，而是在 0.3~1s 内缓慢下降，
 * 直接采前 40 帧 ≈ 把瞬态的一段进了均值，bias 偏高 ⇒ 开头那一小段带残差输出，
 * 等运行时收敛追上才停（正是"飘一小段就正常"）。
 * ⇒ 先丢掉 CAP_SKIP 帧等瞬态过去，再采 CAP_FRAMES 帧求均值，整体窗口拉到 ~0.1+0.5s。 */
/* ★ 11-23 用户明确要求"按下就能移动" ⇒ 采样窗口压到最短。
 * 只丢 0 帧、采 10 帧(≈96ms)：既能把这一瞬间的零偏大致定住，又不让用户觉得"按键发木"。
 * 精度不够的部分交给运行时收敛（停位/长稳态两条路径），它们本来就是连续的、
 * 不会阻塞输出。 */
#define MOUSE_BIAS_CAP_WINDOW      24      /* 滑动窗口帧数 ≈115ms@208Hz */
/* 12-22: 16→32。旧值比窗口还小导致 fill_done 永不成立、只能走 last_chance
 * 且只采到 16 帧(77ms@208Hz)，噪声大、易把运动当零偏。现在等窗口填满(115ms)
 * 判稳，最多 32 帧(154ms) 兜底；仍只在极差<300mdps 时采纳，避免污染已有 bias。 */
#define MOUSE_BIAS_CAP_MAX_FRAMES  32      /* 最长等待 ≈154ms@208Hz/轮 */
#define MOUSE_BIAS_CAP_OK_SPREAD   300     /* 窗内极差 < 该值即判"稳"，取均值定 bias */
/* 已有可用 bias 时，允许重采只用于小幅温漂微调：新均值与旧 bias 每轴差
 * 必须 < 250mdps（ODR 切换重采放宽到 700mdps 以覆盖 104→208Hz 差异）。
 * 否则“手匀速慢划”虽然帧间极差 <300（看起来稳），均值却偏离几百~几千 mdps，
 * 采进去就变成恒定斜向漂 —— 这正是切 BLE/重连后时好时坏的来源。 */
/* 2.0.6: 250 → 1500。旧上限让实测残差 (1592,-3220) vs bias (1880,-3696)（Y 轴 476）
 * 的窗口被静默丢弃且不再重试，坏设备 bias 永远是旧的。窗口本身仍要求三轴极差<300
 * (115ms 内几乎绝对静止)才会采纳，放宽的只是"与旧 bias 允许差多少"。 */
#define MOUSE_BIAS_CAP_DELTA_NORMAL 1500
#define MOUSE_BIAS_CAP_DELTA_RECAP  2000
/* 2.0.6: 未激活/松手且陀螺仍在线时，每 ~0.31s(64 帧@208Hz) 重试一轮严格静止窗，
 * 解决旧逻辑"松手只采一次、失败即永久放弃"的问题。 */
#define MOUSE_BIAS_RETRY_FRAMES     64
static uint16_t      g_bias_retry_cnt = 0;

/* --- stilltest: 静止噪声测量（见采样处注释） --- */
static uint16_t      g_stilltest_frames = 0;
static int32_t       g_still_min[3] = { 0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF };
static int32_t       g_still_max[3] = { -0x7FFFFFFF, -0x7FFFFFFF, -0x7FFFFFFF };
static int64_t       g_still_sum[3] = { 0, 0, 0 };
static uint32_t      g_still_n = 0;
/* 12-22: 不再每次陀螺唤醒都把 bias 标成"不可信"(旧逻辑让 g3 保护降级/零偏学习
 * 门限来回切换); 有 valid bias 就沿用, 残差由静止基线 + 松手重采处理。 */
static uint16_t g_bias_cap_left = 0;              /* 剩余采样帧数(0=不在采样) */
static uint16_t      g_bias_cap_idx = 0;               /* 环形窗写指针 */
static uint16_t      g_bias_cap_n = 0;                 /* 窗内已有帧数 */
static int32_t       g_bias_cap_ring[MOUSE_BIAS_CAP_WINDOW][3];   /* [x,y,z] */

/* --- 滚转补偿状态 (加速度计提取重力方向) --- */
static float         g_acc_x = 0.0f, g_acc_y = 0.0f;   /* 加速度EMA (mg), 提取重力 */
static bool          g_acc_valid = false;              /* 加速度EMA是否已初始化 */
static float         g_last_gx = 0.7071f, g_last_gy = 0.7071f; /* 上次可信重力单位向量 */

/* --- 3D 重力向量追踪 (09-01: 互补滤波, 根治"换角度方向乱") ---
 * g3 = 设备坐标系下的单位重力向量(指向地心)。每帧两步:
 *   ① 陀螺预测: dg/dt = -ω×g (小角近似), 设备任何旋转方向都跟随
 *   ② 近似静止(非旋转)时向实测重力 -acc 拉拢, 消除陀螺零漂累积/收敛初值
 * 屏幕平面内重力投影方向 = g3 的 XY 分量(单位化), 因此【任何姿态】都持续
 * 正确 —— 含设备接近水平(2D 投影幅度→0)的情况。取代旧 2D 阈值方案
 * (投影 <300mg 即复用上次旧值 → 用户换角度必乱)。 */
static float g_g3x = 0.0f, g_g3y = 0.0f, g_g3z = -1.0f; /* 初始假设平放(屏幕朝上) */
static bool  g_g3_valid = false;
static uint8_t  g_g3_seed_n = 0;             /* 初始化种子: 累计的合格 1g 样本数 */
static float    g_g3_seed_sx = 0.0f, g_g3_seed_sy = 0.0f, g_g3_seed_sz = 0.0f;
static uint16_t g_g3_seed_wait = 0;          /* 初始化等待帧数(拿在手上一直动时的兜底) */
static uint16_t g_g3_mismatch_streak = 0;    /* 静止+1g 但对齐不上的连续帧数 */
static uint8_t  g_g3_resync_frames = 0;      /* 触发重对齐后强制吸收加速度的剩余帧 */
static rt_tick_t g_g3_last_tick = 0;         /* 陀螺预测用的上一帧 tick */
static uint8_t  g_g3_still_cnt = 0;          /* 陀螺静止确认帧数(防平移动加速度污染 g3) */
#define MOUSE_G3_QUIET_MDPS  5000.0f         /* 5dps: 约对应 300px/s 光标速度；低于此加速度倾斜可忽略 */
#define MOUSE_G3_STILL_FRAMES 16             /* 2.1.0: 连续陀螺静默帧数确认静止 (~77ms@208Hz) */
#define MOUSE_G3_ACC_ALPHA  0.04f   /* 静止时向加速度测量拉拢的权重 (@208Hz 减半) */
#define MOUSE_G3_ACC_ALPHA_RECOVER 0.15f /* 2.1.0: 判定 g3 漂移后重对齐权重 (22 帧收敛 ~97%) */
#define MOUSE_G3_DT         0.0048f /* IMU 活跃帧间隔 208Hz ≈ 4.8ms */

/* 12-22 修复: 每次 IMU 重新初始化(上电/重连/看门狗重启)都清掉旧重力向量,
 * 否则设备断连期间被转了方向, 重连后 g3 仍是旧姿态; 又因旧 bias 已被信任,
 * 12° 对齐门控会把加速度校正整段拒绝(旧实现要等 1.5s + 缓慢收敛) ⇒
 * 表现为"重启/重连后偶尔方向不对一小会". 这里改为重新用稳定的 1g 样本播种。 */
static void g3_reset_state(void)
{
    g_g3_valid = false;
    g_g3_seed_n = 0;
    g_g3_seed_sx = 0.0f; g_g3_seed_sy = 0.0f; g_g3_seed_sz = 0.0f;
    g_g3_seed_wait = 0;
    g_g3_mismatch_streak = 0;
    g_g3_resync_frames = 0;
    g_g3_last_tick = 0;
    g_g3_still_cnt = 0;
}

/* 滚转跟踪: 基映射绕光束轴(X) 的滚转角由两路组成——
 *   ① 重力相位直接对齐(优先): roll_abs=-atan2(gz,gy) 只随绕 X 滚转变化,
 *      不受光束轴俯仰/偏航影响; 只要 |g_yz| 足够大且本帧加速度可信, 就直接令
 *      roll=roll_abs-roll_ref。与旧重力映射等价, 且在设备倾斜(g_x!=0)时
 *      也不会因积分 w_x 与真实滚转速率不等而引入串轴/漂移; 空闲时同样直接对齐,
 *      "放下一转、再拿起来"不残留旧滚转基准。
 *   ② 陀螺积分 w_x*dt(兜底): 光束轴接近竖直(|g_yz|<0.4)重力相位不可观测,
 *      或本帧加速度被拒时, 用陀螺积分保持连续性; 重力恢复后 ① 立即接管。 */
static void am_roll_update(int32_t raw_gx, int gyro_on)
{
    if (g_am_use_basis != MOUSE_AM_MODE_BASIS || !g_am_profile_valid[g_am_active_profile]) {
        g_am_roll = 0.0f;
        g_am_roll_init = 0;
        return;
    }
    const am_basis_t *b = &g_am_profiles[g_am_active_profile];
    float graw = 0.0f;
    int grav_ok = am_roll_from_gravity(g_g3y, g_g3z, &graw);

    if (!g_am_roll_init) {
        /* 首次激活/切槽: 重力基准有效则直接对齐绝对滚转; 否则从 0(校准姿态)起步靠陀螺跟踪 */
        if (b->roll_valid == 1.0f && grav_ok)
            g_am_roll = am_angle_wrap(graw - b->roll_ref);
        else
            g_am_roll = 0.0f;
        g_am_roll_init = 1;
        if (g_mouse_dbg) {
            rt_kprintf("[AMROLL] init roll=%.1f deg (ref=%s)\n",
                       (double)(g_am_roll * 57.29578f),
                       (b->roll_valid == 1.0f) ? "grav" : "gyro-only");
        }
    } else if (gyro_on) {
        float wx = (float)(raw_gx - g_bias_x) * 1.74532925e-5f;   /* mdps -> rad/s */
        g_am_roll = am_angle_wrap(g_am_roll + wx * MOUSE_G3_DT);
    }

    if (b->roll_valid == 1.0f && grav_ok && g_dbg_g3_rej != 1) {
        /* 重力相位是绝对基准: 可观测时直接覆盖陀螺积分结果(旧重力映射同款跟随) */
        g_am_roll = am_angle_wrap(graw - b->roll_ref);
    }
}

/* 自动基生成: 当前槽位没有手动校准时, 只要重力在 YZ 平面投影足够大,
 * 直接由重力方向生成 ex/ey + √2 增益(等价旧重力映射), 然后进入滚转跟踪。
 * 仅在光束轴接近重力方向(|g_yz|<0.4)时无解 —— IMU 无磁力计, 此时无法知道
 * 屏幕平面内的绝对方位, 才需要用户 `amcal` 做一次两动作校准。 */
static void am_auto_basis_try(void)
{
    if (g_am_use_basis == MOUSE_AM_MODE_BASIS)
        return;
    if (g_am_profile_valid[g_am_active_profile])
        return;   /* 槽位已有手动/已保存校准, 直接沿用 */
    if (!g_am_auto_allowed)
        return;
    if (!g_g3_valid || g_dbg_g3_rej == 1)
        return;

    am_basis_t b;
    if (am_basis_auto_from_gravity(g_g3y, g_g3z, &b) != AM_BASIS_OK) {
        if (!g_am_auto_wait_logged) {
            g_am_auto_wait_logged = 1;
            rt_kprintf("[AMCAL] auto waiting: beam nearly parallel to gravity (g_yz=%.2f); "
                       "tilt device upright or run `amcal` once\n",
                       (double)(g_g3y * g_g3y + g_g3z * g_g3z));
        }
        return;
    }
    float roll_abs = 0.0f;
    if (am_roll_from_gravity(g_g3y, g_g3z, &roll_abs)) {
        b.roll_ref = roll_abs;
        b.roll_valid = 1.0f;
    }

    g_am_profiles[g_am_active_profile] = b;
    g_am_profile_valid[g_am_active_profile] = 1;
    g_am_use_basis = MOUSE_AM_MODE_BASIS;
    g_am_roll = 0.0f;          /* 当前姿态即自动基的零滚转参考 */
    g_am_roll_init = 1;
    g_am_auto_wait_logged = 0;
    rt_kprintf("[AMCAL] auto basis from gravity: ex=(%.3f,%.3f,%.3f) ey=(%.3f,%.3f,%.3f) gain=%.2f roll_ref=%s %.1f deg\n",
               (double)b.ex[0], (double)b.ex[1], (double)b.ex[2],
               (double)b.ey[0], (double)b.ey[1], (double)b.ey[2],
               (double)b.gain_x,
               b.roll_valid == 1.0f ? "grav" : "gyro-only",
               (double)(b.roll_ref * 57.29578f));
    rt_kprintf("[AMCAL] auto calibration done (no strokes needed); side-roll tracking active\n");
    mouse_store_save(1);
}

/* --- 空中鼠标姿态基校准状态机 ---
 * 流程: BIAS(三轴静止采零偏) -> WAIT/CAP 右划 -> WAIT/CAP 上划 -> 建正交基并保存。
 * 校准期间不输出光标; 用户按真实躺姿/握姿完成两次动作即可, 不依赖重力或屏幕朝向。 */
typedef enum {
    AMCAL_IDLE = 0,
    AMCAL_BIAS,
    AMCAL_WAIT_STROKE,
    AMCAL_CAP_STROKE,
    AMCAL_GAP_UP,                   /* 右划结束: 等用户回中并静止后再提示上划 */
} amcal_state_t;

#define AMCAL_BIAS_WINDOW       48
#define AMCAL_BIAS_MAX_FRAMES   160
#define AMCAL_BIAS_OK_SPREAD    600     /* mdps: 50帧极差 <0.6dps；手持微颤可过，真实动作远大于此 */
#define AMCAL_BIAS_LAST_SPREAD  1500
#define AMCAL_DT                0.0048f
/* g->x/y/z 单位是 mdps(milli-deg/s)，积分前必须转成 rad/s:
 * mdps * 0.001(deg/s) * π/180 = rad/s。之前直接把 mdps 当 rad/s 积分，
 * 导致任何真实手腕动作都被判成 >2.60 rad("too large")。 */
#define AMCAL_MDPS_TO_RADS      (0.001f * 0.01745329252f)
#define AMCAL_DT_TO_RADS        (AMCAL_DT * AMCAL_MDPS_TO_RADS)
#define AMCAL_MOVE_ON_MDPS      15000.0f /* 15dps: 手持微颤/微调(<5dps)不误触发，真实转腕>30dps */
#define AMCAL_MOVE_OFF_MDPS     5000.0f  /* 5dps: 低于此认为动作结束 */
#define AMCAL_ONSET_FRAMES      6
#define AMCAL_QUIET_FRAMES      24
#define AMCAL_MIN_MOVE_FRAMES   16
#define AMCAL_MAX_MOVE_FRAMES   520     /* ≈2.5s 单次动作上限 (@208Hz) */
#define AMCAL_MAX_WAIT_FRAMES   3120    /* ≈15s 等用户开始动作 (@208Hz) */
#define AMCAL_GAP_QUIET_FRAMES  100     /* ≈0.5s 静止后才提示/等待上划，吸收右划后的回中动作 */
#define AMCAL_GAP_TIMEOUT_FRAMES 2400   /* ≈11.5s 回中静止超时 */

static amcal_state_t g_amcal_state = AMCAL_IDLE;
static uint8_t       g_amcal_stroke = 0;         /* 0=右, 1=上 */
static int32_t       g_amcal_bias_ring[AMCAL_BIAS_WINDOW][3];
static uint8_t       g_amcal_bias_idx = 0, g_amcal_bias_n = 0;
static uint16_t      g_amcal_frames = 0;
static uint16_t      g_amcal_onset = 0, g_amcal_quiet = 0, g_amcal_total = 0;
static float         g_amcal_rx[3], g_amcal_ry[3];
static float         g_amcal_sum[3];
static float         g_amcal_roll_ref = 0.0f;   /* 校准起始静止姿态的滚转基准 */
static uint8_t       g_amcal_roll_valid = 0;    /* 1=起始静止时重力可观测 */
static uint8_t       g_amcal_last_result = 0;   /* 0=无/进行中, 1=成功, 2=失败 (供上位机查询) */

static float   g_flat_mix = 0.0f;   /* 09-01: 已废弃(mix 切换移除), 保留声明防误引用 */

/* 09-01 的 BLE 0xFF02 诊断快照已于 2026-10-21 随该特征一并移除（生产不暴露 IMU 原始数据）。
 * 原先这里还有 g_diag_gyro/g_diag_sx/g_diag_sy 三个快照变量，已删除。 */

/* ===========================================================================
 * 连接态空闲低功耗状态机 (A/C/B 三步优化)
 *
 *  - g_imu_lp: 0=活跃(陀螺在线 104Hz), 1=空闲(陀螺关, 加速度 12.5Hz)
 *  - 活跃->空闲: 连续静止 ~1s 后关陀螺 + 释放 LIGHT(允许 DEEP) + 放宽 BLE 连接参数
 *                 + 编码器停 1ms 轮询(改引脚边沿唤醒)
 *  - 空闲->活跃: 加速度偏离静止基线(拿起/移动) 且空中鼠标开启时, 恢复陀螺 +
 *                请求 LIGHT + 收紧 BLE + 编码器恢复轮询
 *  - LIGHT 锁由本状态机独占持有(ble_app.c 连接/断开不再直接 request/release),
 *    以避免重复计数导致 DEEP 无法进入.
 * =========================================================================== */
static uint8_t g_imu_lp = 1;          /* 初始逻辑为空闲(未连时) */
static uint8_t g_light_held = 0;      /* LIGHT 锁当前是否由本状态机持有 */
static uint16_t g_idle_cnt = 0;       /* 活跃态连续静止帧计数 */
static rt_tick_t g_idle_since_tick = 0; /* 进入连接态空闲的时刻(08-27, 休眠超时计时用);
                                         * 活跃/未进入空闲时=0 */
static int32_t  g_idle_acc_base_x = 0;/* 进入空闲时的加速度基线(重力方向), 用于唤醒检测 */
static int32_t  g_idle_acc_base_y = 0;
static rt_sem_t g_mouse_sem = RT_NULL;       /* 发送线程阻塞信号量(取代 2ms 轮询) */
/* IMU 帧心跳(08-27 看门狗用): imu_drdy_cb 每帧更新(空闲 12.5Hz / 活跃 104Hz 都更新),
 * 深睡唤醒后 IMU 配置丢失不再产帧 → 心跳过期 → 发送线程判定停摆并自动重启 IMU */
static volatile rt_tick_t g_imu_last_frame_tick = 0;
/* 鼠标故障红闪状态(08-27): 看门狗判停置位 -> 按键背光红闪; IMU 帧流恢复且
 * 距判停 ≥2s(保证红闪至少可见 ~2s)后清除, 交还模式指示。断连也清除。 */
static volatile uint8_t g_mouse_err = 0;
static volatile rt_tick_t g_mouse_err_since = 0;

#define IDLE_ENTER_FRAMES     200     /* 活跃态连续静止帧数(~0.96s@208Hz)后进入空闲 */
#define IDLE_ENTER_FRAMES_ACTIVE 1000 /* 空中鼠标【已激活】(g_key2_active=1)时: 连续静止
                                          ~4.8s 才自动空闲 —— 激活=用户有意使用, 短暂停顿
                                          (1s级)不误关陀螺; 确认空闲后取消激活(会话结束) */
#define IDLE_ACC_MOTION_MG    200     /* 空闲态加速度偏离基线阈值(mg), 超过视为"拿起/移动" */

/* 比较函数供 qsort 使用 */
static int cmp_int32(const void *a, const void *b)
{
    int32_t va = *(const int32_t *)a;
    int32_t vb = *(const int32_t *)b;
    return (va > vb) - (va < vb);
}

/* 快速反平方根 (Quake trick, 2次牛顿迭代). 工程未链 -lm, 用此避免 sqrtf 依赖. */
static float inv_sqrt(float x)
{
    float xhalf = 0.5f * x;
    union { float f; uint32_t i; } u;
    u.f = x;
    u.i = 0x5f3759df - (u.i >> 1);
    u.f = u.f * (1.5f - xhalf * u.f * u.f);
    u.f = u.f * (1.5f - xhalf * u.f * u.f);
    return u.f;
}

/* 重置输出级滤波/死区/静止基线。进入活跃、clutch、关闭空中鼠标时调用。 */
static void air_mouse_filter_reset(void)
{
    am_oneeuro_init(&g_rate_oe, MOUSE_OE_FC_MIN, MOUSE_OE_BETA,
                    MOUSE_OE_DCUTOFF, MOUSE_OE_FC_MAX);
    g_rate_oe.speed_deadband = MOUSE_OE_VDEAD;
    g_rate_dz.active = 0;
    g_active_x = false;
    g_active_y = false;
    g_rest_zero_x = 0.0f;
    g_rest_zero_y = 0.0f;
    g_rest_zero_valid = 0;
    g_rest_active = 0;
    g_rest_cnt = 0;
    g_rest_exit_cnt = 0;
    g_rest_slow_x = 0.0f;
    g_rest_slow_y = 0.0f;
    g_rest_slow_valid = 0;
    g_rest_lag_x = 0.0f;
    g_rest_lag_y = 0.0f;
    g_rest_lag_valid = 0;
    g_rest_boot_cnt = 0;
    g_rest_noise = MOUSE_REST_NOISE_INIT;
    g_rest_g3_valid = 0;
    g_tail_cnt = 0;
    g_rest_hold_cnt = 0;
    g_rest_base_x = 0.0f; g_rest_base_y = 0.0f;
    g_spike_prev_x = 0.0f; g_spike_prev_y = 0.0f;
    g_spike_hold_x = 0; g_spike_hold_y = 0;
    g_spike_init = 0;
}

/* 进入活跃(陀螺使能)时调用: 丢弃随后若干过渡帧, 重置平滑/累积/死区/差分状态,
 * 避免陀螺上电/唤醒暂态尖峰被直接积分成光标跳变。重力EMA不在此重置(需持续收敛)。
 *   cold=1 冷启动(BT刚连, 需等重力EMA收敛); cold=0 温唤醒(重力已收敛, 仅覆盖尖峰)。 */
static void gyro_start_settle(int cold)
{
    g_gyro_settle = (uint16_t)(cold ? GYRO_SETTLE_COLD : GYRO_SETTLE_WARM);
    g_wake_quiet_cnt = 0;
    g_wake_gate_left = WAKE_GATE_MAX_FRAMES;
    g_wake_extend_cnt = 0;
    g_bias_retry_cnt = 0;
    air_mouse_filter_reset();
    g_pending_dx = 0.0f; g_pending_dy = 0.0f;
    g_still_cnt = 0;
    /* 会话统计清零/记录起点 (mdbg 退出 ACTIVE 时打印对比) */
    g_stat_frames = 0;
    g_stat_out_px = 0.0f;
    g_stat_trans_frames = 0;
    g_stat_trans_px = 0.0f;
    g_stat_bias_x0 = g_bias_x;
    g_stat_bias_y0 = g_bias_y;
    g_stat_bias_z0 = g_bias_z;
    g_stat_zero_ref = 0;
    g_last_gyro_valid = false;  /* 重新积累帧间差分, 防上一活跃期残留值误判静止 */
    g_sdiff_x = 0; g_sdiff_y = 0; g_sdiff_z = 0;   /* 平滑差分基准同样重置 */
    g_acc_ring_idx = 0; g_acc_ring_full = false;   /* 加速度净转角窗口重置(重新积累) */

    /* ★★★ 11-13 设计修正（用户指出）：**手持设备不存在"按下瞬间静止"**。
     * 原来每次激活都硬性阻塞 0.23s 采零偏，让用户"按下后等一下才能动"，
     * 而手持时手几乎永远在微动 —— 这个前提本身就不成立。
     * ⇒ 改成：**只要已经有一份可用 bias（flash 或本次会话上次的），按下就立即响应，
     *   完全不采样、不阻塞**。零偏的持续修正交给运行时的安全收敛
     *   （|三轴残差| < 400 且读数稳，也就是"手停下来那一下"）。
     * 只有**完全没有任何 bias**（首次开机、flash 也没记录）时，才阻塞采一次。 */
    /* 12-22: 有 bias 就直接用, 不再因为温度标记 stale 就在按键时阻塞采样窗口
     * (旧逻辑 stale 会硬等最多 0.77s 才出光标)。只有完全没有 bias 才阻塞采一次。 */
    g_bias_cap_left = (g_bias_valid && !g_bias_need_recap) ? 0 : MOUSE_BIAS_CAP_MAX_FRAMES;
    g_bias_cap_idx = 0;
    g_bias_cap_n = 0;
}

/* 鼠标链路是否可用：BLE 已连(PC 主路径) 或 经典 HID 通道已建(手机主路径)。
 * ★ 10-31 新增：原来整条鼠标线程只看 g_hid_env.is_connected(BLE)。手机只走经典
 * 蓝牙、BLE 永远不连 ⇒ 线程恒定空转、IMU 不启动、鼠标完全没反应。 */
static int mouse_host_ready(void)
{
    extern ble_hid_env_t g_hid_env;
    extern unsigned char classic_hid_linked(void);
    return g_hid_env.is_connected || classic_hid_linked();
}

/* ★★★ 12-03 深睡唤醒后**立刻**重建 IMU（而不是等 2 秒看门狗）。
 * 背景（用户日志）：DEEP 唤醒后出现
 *     E/drv.i2c mse_tx: bus err:1, i2c_stat:24, i2c_errcode=20
 *     [LSM] WHO_AM_I read failed / lsm_init failed
 *     [AirMouse] WATCHDOG: IMU stall (no frame >2s), restarting...
 * 根因：待机清场时 LDO3（IMU/I2C 上拉/编码器上拉）被整域断电，唤醒后
 * I2C 总线与传感器寄存器都处于"逻辑上还连着、实际已复位"的状态。
 * 原来的自愈是看门狗 2 秒后才重启 —— 用户体感就是"唤醒后鼠标先死两秒"。
 * 现在：唤醒流程末尾直接把心跳标记为过期，鼠标线程下一轮（~10ms）就会
 * 走同一条 lsm_deinit + air_mouse_start 重启路径，把这两秒压到几十毫秒。
 * 仅标记，不在这里直接调 IMU：避免在唤醒上下文里做 I2C 初始化（时序敏感）。 */
void imu_mark_stale_after_deep_wake(void)
{
    /* 把心跳拨回 3 秒前 ⇒ 看门狗判据 (now - tick > 2s) 立即成立 */
    g_imu_last_frame_tick = rt_tick_get() - rt_tick_from_millisecond(3000);
    rt_kprintf("[AirMouse] deep wake -> IMU heartbeat marked stale (fast re-init)\n");
}

/* CPU 档位查询(0=48M 1=120M 2=240M)，供 ACTIVE 诊断打印 */
uint8_t vk_cpu_gear(void)
{
    uint32_t f = SystemCoreClock;
    if (f >= 200000000u) return 2;
    if (f >= 100000000u) return 1;
    return 0;
}

/* 发送线程: 按固定节拍刷新"累积位移".
 * 关键改进(解决掉帧感):
 *  1) 累积值在 IMU 高优先级回调里只加不取; 这里用临界区原子取出,
 *     消除原"共享变量被覆盖 / 信号量堆积"导致的运动丢失或重复.
 *  2) 发送节拍由本线程自持(信号量唤醒后补眠到 10ms 边界)——104Hz 回调配
 *     10ms 门控时释放间隔恒 ~19.2ms 且抖动, 主机端帧间隔不均 = 丢帧感;
 *     线程自持后快速移动严格 10ms 一帧, 空闲无数据时阻塞在信号量(可深睡).
 *  3) 亚像素余数跨帧保留, 小幅运动也能累计输出, 不会因截断而"丢步". */
static void mouse_send_thread(void *param)
{
    extern ble_hid_env_t g_hid_env;
    float rem_x = 0.0f, rem_y = 0.0f;   /* 亚像素余数, 防丢步 */
    rt_tick_t last_send = 0;            /* 上次实际发送时刻(节拍基准) */
    while (1)
    {
        /* ★ 1.3.18 待机判定必须放在**最前面**：原来它排在 `!mouse_host_ready()` 之后，
         * 而 BLE 一断(mouse_host_ready 变 0)，线程就一直走 200ms 轮询分支，
         * **永远到不了**待机分支 ⇒ 挂不起来 ⇒ 待机期仍带一个 200ms 定时器
         * （日志 `mse_tx 0x000000c8 activated` 就是它）。挪到最前即可。 */
        /* ★★★ 12-03 待机期间必须完全停手。
         * 实测（用户日志）：设备已进 DEEP standby（WSR=0）时，本线程仍判定
         * "还连着"（旧的 classic_hid_linked 标志未清），于是看门狗每 45 秒
         * 重启一次 IMU —— 而此刻 LDO3 域已断电，只会得到
         *     E/drv.i2c: bus err:1, i2c_stat:24 / WHO_AM_I read failed: -8
         * 并且这一串重试还会干扰待机、白耗电。
         * 待机期间直接挂起本线程（200ms 轮询一次标志即可）。 */
        /* ★★★ 1.3.12 待机期改为**自挂起**，不再 200ms 轮询。
         * 原写法（`rt_thread_mdelay(200); continue;`）本身就在破坏待机：
         * 每次 mdelay 都会武装一个定时器 ⇒ 待机时每 200ms 把 HCPU 从 DEEP 里
         * 拽出来一次（日志 `mse_tx 0x000000c8 activated`，5 次/秒）。
         * 而"待机只应由按键唤醒" —— 轮询纯属浪费。
         * 项目里本就有正确机制：`power_register_suspend_thread()` 注册，
         * `power_resume_from_deep()` 统一 resume（bat_mon 就是这么做的）。
         * 这里照同一范式：suspend + 立刻 schedule（必须紧跟，否则会继续执行到
         * 下面的 mdelay 把定时器重新武装，见 bat_mon 的同款注释）。 */
        {
            extern int g_standby_active;
            extern int g_in_deep_sleep;
            if (g_standby_active || g_in_deep_sleep) {
                rt_thread_suspend(rt_thread_self());
                rt_schedule();
                continue;
            }
        }
        /* 未连接时 IMU 已断电(air_mouse_stop), 低频轮询允许系统进深睡 */
        if (!mouse_host_ready()) {
            rt_thread_mdelay(200);
            continue;
        }
        /* ★★★ 1.3.77 排查埋点（1 秒一条，仅在空中鼠标激活时打）。
         * 现场：用户"移动着就动不了，松开 L1 重按也不恢复，但左右键/滚轮正常"。
         * 光看 [CLS TX] 分不清是 IMU 停了、位移被死区吃掉、还是发送被拦。
         * 这一行把四段链路一次打全：
         *   act/hold  —— 是否仍处于激活态（hold=按住模式）
         *   lp/imu    —— g_imu_lp(1=陀螺关) / g_imu_started
         *   calib     —— 0=IDLE 1=WAIT_STILL 2=SAMPLING 3=DONE
         *   fr/s      —— 上一秒 IMU 回调帧数（0 = 传感器彻底没数据）
         *   pend      —— 待发位移 ×10（0 且 fr>0 = 运动被死区/零偏吃掉）
         *   sent/s    —— 上一秒真正提交给经典栈的移动报文数
         *   bias      —— 当前零偏（异常大 = 去偏把真实运动吃掉了）
         *   gyro      —— 去偏后的角速度（判死区用） */
#if MS_DEBUG_LOG   /* 1.3.18: 空中鼠标逐秒诊断，默认关闭（排障时置 1 重编） */
        {
            static rt_tick_t t_dbg = 0;
            static uint32_t  fr_last = 0, tx_last = 0;
            extern volatile uint32_t g_imu_frames_dbg;
            rt_tick_t now_dbg = rt_tick_get();
            /* ★ 1.3.14 条件放宽：只要 IMU 处于活跃(未空闲)就打印。
             * 现场（用户）：待机阈值 60s，结果 18 分钟没睡，而期间**什么都没按**。
             * 这条链路只可能是"空中鼠标一直没进空闲"：
             *   `air_mouse_idle_ms()` 在活跃态直接 return 0（g_idle_since_tick=0），
             *   而进空闲要求连续 `idle_still` 且累计到阈值 —— 若陀螺去偏后残差
             *   长期大于 MOUSE_STILL_THRESH，就**永远判不成静止** ⇒ 永不空闲 ⇒ 永不待机。
             * 原来这行只在"按键激活"时打印，正好把这个盲区盖住了（没按键就没有日志）。
             * 现在：只要 !g_imu_lp（陀螺在线）就每秒打一条，并带上 idle 计数与去偏残差，
             * 一眼能看出"是没判静止，还是判了静止但计数上不去"。 */
            if ((g_key2_active || g_key2_hold || !g_imu_lp) &&
                (t_dbg == 0 || (now_dbg - t_dbg) >= rt_tick_from_millisecond(1000))) {
                uint32_t fr = g_imu_frames_dbg - fr_last;
                uint32_t tx = g_hid_send_cnt - tx_last;
                uint32_t isr_c = 0, thr_c = 0;
                { extern void lsm_get_stats(uint32_t *isr, uint32_t *thr);
                  lsm_get_stats(&isr_c, &thr_c); }
                fr_last = g_imu_frames_dbg;
                tx_last = g_hid_send_cnt;
                t_dbg = now_dbg;
                rt_kprintf("[MSDBG] act=%d hold=%d lp=%d imu=%d calib=%d idle=%u fr=%lu "
                           "pend=(%d,%d) sent=%lu bias=(%d,%d) g=(%d,%d) isr=%lu thr=%lu\n",
                           (int)g_key2_active, (int)g_key2_hold, (int)g_imu_lp,
                           (int)g_imu_started, (int)g_calib_state, (unsigned)g_idle_cnt,
                           (unsigned long)fr,
                           (int)(g_pending_dx * 10.0f), (int)(g_pending_dy * 10.0f),
                           (unsigned long)tx,
                           (int)g_bias_x, (int)g_bias_y,
                           (int)g_last_gyro_x, (int)g_last_gyro_y,
                           (unsigned long)isr_c, (unsigned long)thr_c);
            }
        }
#endif   /* MS_DEBUG_LOG */
        /* SCO(通话)中抑制 BLE HID 发送, 把射频让给 SCO 上行 —— 根治
         * "msbc uplink full" 刷屏(08-06 实测: sco_quiet 的 interval 放大
         * 要等手机协商 11s 才生效, 期间 BLE 15ms 高频+活跃鼠标持续发包
         * 饿死 SCO 上行 → 麦克风无声). 通话中不发任何 HID 包, 即使 BLE
         * 保持高频, 空事件占用射频极短, SCO 不受影响.
         * 【仅抑制"移动"位移】HID 键盘(C1/C2/C3 按键报告)与鼠标按钮
         * (L2/L3/EC)走独立通道不在此列 —— PTT 松开时靠键盘报告让 PC
         * 结束语音, 该通道必须保持可用(用户 08-06 明确要求).
         * 注意: ①必须在取数据之前判断 —— 数据取走后再 continue 会丢位移;
         * ②pending 位移作废(通话中移动无意义), 否则挂断瞬间一次性灌出
         * 导致光标飞移; ③IMU 104Hz 持续释放信号量使 sem_take 立即返回,
         * 此处 10ms 睡眠等待通话结束, 不会空转饿死其他任务.
         * 通话结束 g_sco_active=0 后立即恢复发包(陀螺全程未关, 零延迟跟手). */
        extern volatile uint8_t g_sco_active;
        /* ★★★ 11-28 实测修正：**只允许经典通道在通话中移动**。
         * 曾按用户要求对所有通道放开（1.3.9~1.3.18），结果在
         *   transport=ble + SCO 正在建立(VF active) + 鼠标活跃发送
         * 的并发下崩溃：pc 落到 0x11c8d866（无符号）→ 通过函数指针跳到非法地址，
         * lr 在 gap_hdl.c:165（经典 GAP 事件分发）。属于栈内部状态被踩。
         * 经典通道与 SCO 共享时隙调度，共存是设计内的；BLE 与 SCO 抢同一射频，
         * 并发在历史上就出过问题（msbc uplink full），现在表现为更严重的崩溃。
         * ⇒ BLE 通道恢复"通话中抑制移动"，经典通道保持放开。
         * 历史顾虑（保留在此，出问题好回退）：
         *   BLE 与 SCO 抢同一套射频资源，通话中持续发鼠标包可能饿死 SCO 上行，
         *   08-06 实测表现为 "msbc uplink full" 刷屏 + 麦克风无声。
         * 现有缓解措施（仍然有效）：
         *   ① 通话开始即调 ble_app_conn_param_sco_quiet()，把 BLE 间隔放到 40~80ms、
         *      监督超时 32s —— 单位时间占用大幅下降；
         *   ② 发送线程节拍自适应（BLE+PC 10ms），不会无脑高频。
         * 若之后想在 BLE 通道也允许：需要先把 SCO 完全建立后再放开
         * （例如 VF active 后延迟 1s），不要在 SCO 建立瞬间并发发送。 */
        /* ★★★ 12-03 更正：**通话中不再抑制任何通道的鼠标移动**。
         * 早先那次 `msbc uplink full`（连同 ACL 超时断开）曾被归因为"BLE 与 SCO
         * 抢射频"。但经用户指正与日志复核：那次测试**全程没有鼠标操作**，
         * `[KB] -> classic` 也说明走的是经典通道 —— 真正诱因是 15 秒内 SCO
         * 被反复建立/拆除三次（audio connected/disconnect 交替），音频路径进入
         * "编码器在跑、上行发不出去"的异常态。
         * ⇒ 排除误判：通话中允许移动（所有通道），仅用下面的节拍限制给语音让带宽。 */

        /* 阻塞直到有累积位移(IMU 回调有位移即释放)或断开(air_mouse_stop 释放),
         * 取代原 2ms 轮询 —— 这是连接态空闲能让 HCPU 进 LIGHT/DEEP 的关键.
         * 08-27 看门狗: 改 2s 超时(原永久阻塞), 超时即检查 IMU 心跳(见下). */
        if (g_mouse_sem)
            rt_sem_take(g_mouse_sem, rt_tick_from_millisecond(2000));
        if (!mouse_host_ready())
            continue;
        /* 12-23: 切槽进行中 / L3+C 组合键尚未松开：不发送任何位移/按键帧，
         * 丢弃期间累积位移，避免把旧槽的 L3 右键状态带到新主机。 */
        {
            extern uint8_t ble_app_slot_switch_in_progress(void);
            if (ble_app_slot_switch_in_progress() || slot_combo_swallow_l3) {
                rt_enter_critical();
                g_pending_dx = 0.0f;
                g_pending_dy = 0.0f;
                rt_exit_critical();
                rem_x = 0.0f;
                rem_y = 0.0f;
                continue;
            }
        }

        /* ---- IMU 看门狗 (08-27 修复"鼠标随机失灵, 仅重连恢复") ----
         * 根因: 深睡断 HPSYS 域后 IMU(LSM6DS3)寄存器配置/INT1 中断丢失, 唤醒路径
         * (power_resume_from_deep)只重建了按键/USB/BLE, 未重建 IMU → 不再产帧 →
         * g_pending 恒 0 → g_mouse_sem 永不释放 → 本线程(原 RT_WAITING_FOREVER)
         * 永久阻塞 → 移动死, 重连(air_mouse_start→lsm_init)才恢复。I2C 总线持续
         * 卡死(长临界区/掉电瞬态)同样症状。
         * 判据: 心跳 g_imu_last_frame_tick 超 2s 未更新(空闲 12.5Hz 也更新, 不会
         * 把静止/空闲误判为停摆) → lsm_deinit + air_mouse_start 全流程重启 IMU,
         * 免重连自愈。语音期(SCO)跳过, 不扰动射频。air_mouse_start 会清
         * g_key2_active, 用户需重按 L1(与重连后行为一致)。 */
        /* ★ 12-03 深睡唤醒期间不要碰 IMU：此时 LDO3 电源域/I2C 还没恢复，
         * 看门狗若先跑（实测就是它先跑），只会把总线搅得更乱。 */
        { extern volatile uint8_t g_power_resuming;
          static rt_tick_t t_resume_stuck = 0;
          if (g_power_resuming) {
              /* ★ 1.3.80 兜底：这个标志正常只应存在几百毫秒（一次恢复流程）。
               * 一旦它卡住（历史 bug：待机被按键打断的路径漏清零），本线程就会
               * 永久停在 20ms 轮询里 —— 看门狗不跑、IMU 不读、鼠标不动，
               * 表现和"传感器坏了"一模一样。这里超 5 秒判定为卡死，强行放行。 */
              rt_tick_t now_rs = rt_tick_get();
              if (t_resume_stuck == 0) t_resume_stuck = now_rs;
              if ((now_rs - t_resume_stuck) > rt_tick_from_millisecond(5000)) {
                  rt_kprintf("[AirMouse] g_power_resuming stuck >5s -> force clear (mouse was frozen)\n");
                  g_power_resuming = 0;
                  t_resume_stuck = 0;
              } else {
                  rt_thread_mdelay(20);
                  continue;
              }
          } else {
              t_resume_stuck = 0;
          }
        }
        if (!g_sco_active) {
            if (!g_imu_started) {
                /* 已连接但 IMU 未在跑(启动失败/异常): 补启动 */
                if (!g_mouse_err) { g_mouse_err = 1; g_mouse_err_since = rt_tick_get(); bt_multi_set_mouse_error(1); }
                rt_kprintf("[AirMouse] WATCHDOG: IMU not running while connected, (re)start\n");
                air_mouse_start();
                continue;
            }
            if ((rt_tick_get() - g_imu_last_frame_tick) > rt_tick_from_millisecond(1500)) {
                /* ★★★ 1.3.79 先判根因再动手（1.3.78 只会"重初始化"，治标不治本）。
                 * MSDBG 现场：`fr=0 且 g 冻结`，说明传感器不再产帧。两种可能：
                 *   ① INT1 下降沿丢了（PA26 是 EDGE_FALLING + INT1 低有效）——
                 *      线一旦停在低电平，就再也不会有新的下降沿 ⇒ 线程永久等信号量；
                 *   ② I2C 读失败/传感器掉电。
                 * 用 WHO_AM_I 探活区分，再分别处理，并把 isr/thr 计数打出来：
                 *   isr 不涨 ⇒ 确实是中断没了；thr 不涨但 isr 涨 ⇒ 读了但失败。
                 */
                static uint8_t  rearm_tries = 0;
                static uint8_t  restart_tries = 0;
                static rt_tick_t last_restart = 0;
                extern void lsm_get_stats(uint32_t *isr, uint32_t *thr);
                extern int  lsm_probe_alive(void);
                extern void lsm_rearm_int1(void);
                rt_tick_t now_r = rt_tick_get();
                uint32_t isr_c = 0, thr_c = 0;
                lsm_get_stats(&isr_c, &thr_c);
                if (!g_mouse_err) { g_mouse_err = 1; g_mouse_err_since = now_r; bt_multi_set_mouse_error(1); }
                int alive = lsm_probe_alive();
                rt_kprintf("[AirMouse] WATCHDOG: IMU stall >1.5s (isr=%lu thr=%lu alive=%d)\n",
                           (unsigned long)isr_c, (unsigned long)thr_c, alive);
                if (alive == 0 && rearm_tries < 2) {
                    /* 传感器还在 ⇒ 大概率只是中断边沿丢了：重挂中断即可恢复，
                     * 不重初始化（保住零偏、省 100ms）。给它 1 个周期观察。 */
                    rearm_tries++;
                    lsm_rearm_int1();
                    g_imu_last_frame_tick = rt_tick_get();
                    rt_thread_mdelay(30);
                    continue;
                }
                /* 传感器不应答, 或重挂两次仍无帧 ⇒ 走完整重启（含断电） */
                rearm_tries = 0;
                if (last_restart != 0 &&
                    (now_r - last_restart) < rt_tick_from_millisecond(30000))
                    restart_tries++;
                else
                    restart_tries = 1;
                last_restart = now_r;
                rt_kprintf("[AirMouse] IMU restart #%d (deinit+init)\n", (int)restart_tries);
                lsm_deinit();
                g_imu_started = false;
                if (restart_tries >= 3) {
                    extern void power_ldo3_domain_off(void);
                    extern void power_ldo3_domain_on(void);
                    rt_kprintf("[AirMouse] IMU still dead after 3 restarts -> power-cycle LDO3\n");
                    power_ldo3_domain_off();
                    rt_thread_mdelay(50);
                    power_ldo3_domain_on();
                    rt_thread_mdelay(50);
                    restart_tries = 0;
                }
                air_mouse_start();
                continue;
            }
        }

        /* 发送节拍: 距上次发送不足节拍则补眠, 保证 BLE 侧帧间隔均匀.
         * 用 tick 差值而非取 now 为基准, 回调/调度抖动不会造成提前连发.
         * ⚠️ 节拍自适应当前 BLE 连接间隔 (08-26 根治): 语音期 sco_quiet 把间隔
         * 拉到 40~80ms, 若按固定 10ms 出包 → 8 包 TX 池(每连接事件才归还一次)
         * 80ms 即耗尽 → 每帧等池(≤30ms)超时丢帧 → "语音结束后一卡一卡"。
         * 改为 max(10ms, 间隔ms+2ms): 任何参数状态(语音/过渡/收紧/空闲)都不
         * 超发不丢帧, 不依赖参数协商事件/标志, 自动正确。 */
        int flush_ms;
        if (g_mouse_flush_ms > 0) {
            flush_ms = g_mouse_flush_ms;             /* 用户 `flush <ms>` 覆盖 */
        } else {
            extern uint8_t key_config_hid_transport(void);
            extern int ble_hid_mouse_use_ble(void);
            extern ble_hid_env_t g_hid_env;
            extern volatile uint16_t g_ble_cur_interval;
            if (ble_hid_mouse_use_ble()) {
                /* BLE 通道（配置=Ble，或 PC 双连时自动优先 BLE）：节拍必须跟连接间隔同拍。
                 * 固定 10ms 而连接间隔 15ms 时每个事件要挤 1.5 个包，主机只确认一个，
                 * 发送池只出不进，最终卡在"每次发送都要等池"；节拍 = 当前连接间隔(×1.25ms)，
                 * 一事件一包，池子始终健康。interval=12(15ms) → 15ms 出包。 */
                uint32_t ms = ((uint32_t)g_ble_cur_interval * 5u) / 4u;   /* 1.25ms 单位 → ms */
                if (ms < 8)  ms = 8;
                if (ms > 30) ms = 30;
                flush_ms = (int)ms;
            } else if (g_hid_env.is_connected) {
                flush_ms = MOUSE_FLUSH_MS_CLASSIC_PC;   /* 经典，但宿主是 PC → 166Hz */
            } else {
                flush_ms = MOUSE_FLUSH_MS_CLASSIC;      /* 经典，仅手机 → 71Hz */
            }
            /* ★★★ 12-03 通话中给 SCO 让带宽：节拍临时压到 30ms(33Hz)。
             * 实测（经典通道）：PC 端为视觉平滑把节拍调到 6ms(166Hz)，通话中
             * 持续移动鼠标 → `msbc uplink full` 连刷 30 秒 → ACL 被拖断(reason 8)。
             * 根因不是"哪个通道能共存"，而是**发送量压满空口**，SCO 上行分不到时隙。
             * 通话期间降到 33Hz：光标仍可动，语音不受影响；通话结束自动恢复。 */
            {
                extern volatile uint8_t g_sco_active;
                /* 通话期间（任何通道）节拍压到 33Hz：给 SCO 上行让出空口，
                 * 避免出现 `msbc uplink full`。通话结束自动恢复。 */
                if (g_sco_active && flush_ms < 30) flush_ms = 30;
            }
        }
        /* ★ 10-31: 不再跟 BLE 连接间隔挂钩。鼠标报文现在全部走经典 HID
         * （ble_hid_mouse_send 开头就 return 给 classic_hid_send_mouse），
         * BLE 的连接间隔/发送池对它已无约束；继续跟着 BLE interval 走
         * （PC 上 15ms → 节拍被拉到 17ms）只会白白降低帧率、加重"掉帧感"。
         * 固定 10ms ≈ IMU 104Hz，正好一帧一发。 */
        if (last_send != 0) {
            rt_tick_t gap = rt_tick_get() - last_send;
            if (gap < rt_tick_from_millisecond(flush_ms))
                rt_thread_mdelay(rt_tick_from_millisecond(flush_ms) - gap);
        }
        last_send = rt_tick_get();

        /* 原子取出累积位移: IMU 回调优先级更高, 临界区保护避免取到一半 */
        rt_enter_critical();
        float dx = g_pending_dx;
        float dy = g_pending_dy;
        g_pending_dx = 0.0f;
        g_pending_dy = 0.0f;
        rt_exit_critical();

        /* clutch 期间丢弃已取出的残余和亚像素余数, 恢复后不补发旧位移 */
        if (g_clutch) {
            rem_x = 0.0f;
            rem_y = 0.0f;
            continue;
        }

        if (dx == 0.0f && dy == 0.0f)
            continue;   /* 信号量堆积(回调释放快于消费), 数据已被前次取走 */

        /* ★ 10-31: 整段 TX 池等待已删除。鼠标报文现在全部走经典 HID，
         * 不再调用 sibles_write_value，BLE 那 8 包发送池跟鼠标无关了。
         * 保留这段只会在池被其它 BLE 流量占用时每帧白等最多 20ms
         * （PC 上 BLE 一直连着，等于常态化加延迟）→ 明显加重"掉帧感"。 */

        /* 加入上次余数 -> 取整发送 -> 余数留待下帧 */
        dx += rem_x;
        dy += rem_y;

        /* 09-01: 手动空中鼠标方向档。⚠️ 与 MOUSE_ROLL_COMP_EN 动态滚转补偿冲突
         * (自动对齐 + 手动再旋转 = 双重旋转, 实测乱), 已由 AIR_MOUSE_DIR_EN=0 禁用。
         * 保留代码便于将来按需恢复。 */
#if AIR_MOUSE_DIR_EN
        {
            uint8_t dir = key_config_get_air_mouse_dir();
            if (dir != AIR_MOUSE_DIR_0) {
                float ndx = dx, ndy = dy;
                switch (dir) {
                case AIR_MOUSE_DIR_90:   /* 90°: (dx,dy)->(-dy,dx) */
                    ndx = -dy; ndy =  dx; break;
                case AIR_MOUSE_DIR_180:  /* 180°: (dx,dy)->(-dx,-dy), 唯一确定 */
                    ndx = -dx; ndy = -dy; break;
                case AIR_MOUSE_DIR_270:  /* 270°: (dx,dy)->(dy,-dx), 与 90° 严格反向 */
                    ndx =  dy; ndy = -dx; break;
                default: break;
                }
                dx = ndx; dy = ndy;
            }
        }
#endif

        int16_t mx = (int16_t)dx;
        int16_t my = (int16_t)dy;
        rem_x = dx - (float)mx;
        rem_y = dy - (float)my;

        if (mx >  MOUSE_MAX_MOVE) mx =  MOUSE_MAX_MOVE;
        if (mx < -MOUSE_MAX_MOVE) mx = -MOUSE_MAX_MOVE;
        if (my >  MOUSE_MAX_MOVE) my =  MOUSE_MAX_MOVE;
        if (my < -MOUSE_MAX_MOVE) my = -MOUSE_MAX_MOVE;

        if (mx != 0 || my != 0) {
            /* 每帧直接用引脚电平反推按键位(按下=低电平=1): 不信任 mouse_button 全局变量,
             * 避免按键事件在激活/I2C 阻塞期间丢失导致"左键永久卡住"。按下即 down、释放即 up,
             * 无拖拽阈值门控。静止态的 down/up 由按键事件回调主动发 button-only 报告。
             * 09-05: L2/L3 已改为可配置 —— 仅当该键仍是鼠标动作(或历史默认)时才把
             * 引脚电平计入鼠标按键位; 重映射为键盘/多媒体/无动作后, 按下不再拖拽。 */
            uint8_t btn = 0;
            {
                const key_config_t *lk = key_config_get_l2_key();
                /* 09-07: L 键手势模式不参与按住拖拽(手势=点按语义, 无按住保持)。
                 * key_config_get_l_mode(1)=L2: 仅常规(直通)模式才按引脚电平保持。 */
                if (key_config_get_l_mode(1) == 0 &&
                    (!lk || lk->action_type == KEY_ACTION_MOUSE) &&
                    rt_pin_read(BSP_KEY_L2_PIN) == 0)
                    btn |= 0x01;   /* 左键: 按下即 down */
            }
#ifdef BSP_KEY_L3_PIN
            {
                const key_config_t *lk = key_config_get_l3_key();
                if (key_config_get_l_mode(2) == 0 &&
                    (!lk || lk->action_type == KEY_ACTION_MOUSE) &&
                    rt_pin_read(BSP_KEY_L3_PIN) == 0)
                    btn |= 0x02;   /* 右键 */
            }
#endif
            {
                /* 09-05: 编码器按下可配置 —— 仅当仍是鼠标动作(默认中键)时才把
                 * 引脚电平计入鼠标按键位。 */
                const key_config_t *ek = key_config_get_ec_press_key();
                if ((!ek || ek->action_type == KEY_ACTION_MOUSE) &&
                    rt_pin_read(BSP_EC_KEY_PIN) == 0)
                    btn |= 0x04;   /* 中键 */
            }
            /* 12-23: C1/C2/C3 常规模式下配置为鼠标键时也按引脚电平保持。
             * 旧逻辑只扫描 L2/L3/EC：C2 配左键时按键回调虽发了一次按下报告，
             * 但空中鼠标激活后只要有位移帧，就会用只含 L2/L3/EC 的 btn 覆盖
             * mouse_button → 左键被冲成 0，表现为“长按没反应/拖不动”。 */
            {
                const key_config_storage_t *kc = key_config_get();
                const rt_base_t c_pins[3] = { BSP_KEY_C1_PIN, BSP_KEY_C2_PIN, BSP_KEY_C3_PIN };
                for (uint8_t ci = 0; ci < 3; ci++) {
                    if (key_config_get_c_mode(ci) != 0)
                        continue;   /* 手势模式是点按语义，不参与按住拖拽 */
                    const key_config_t *ck = &kc->keys[ci];
                    if (ck->action_type != KEY_ACTION_MOUSE)
                        continue;
                    if (ck->keycode == 0x01 || ck->keycode == 0x02 || ck->keycode == 0x04) {
                        if (rt_pin_read(c_pins[ci]) == 0)
                            btn |= ck->keycode;
                    }
                }
            }
            if (!g_click_hold)
                mouse_button = btn;
            /* ★ 11-18 撤销"发送前踢 sniff"（19:xx 为手机端延迟加的）：
             * 实测在电脑上使用后**整个 HID 卡死**——移动报文完全发不出去，
             * 而滚轮/按键仍正常（它们不走这条踢出路径）。日志里只有
             * `[MS] wheel=.. TX` 没有任何移动 TX，与"踢出指令把协议栈灌满"吻合。
             * sniff 退出已由激活时 ble_app_mouse_sniff_ctl(1) 一次性完成，
             * 这里不再每条报文前调用 hcia_exit_sniff_mode。 */
            ble_hid_mouse_move(mx, my, mouse_button);
            /* ★ 1.3.15 真的发出了位移 = 用户在操作，刷新待机空闲计时
             * （放在发送之后，只有真正产生位移才算，静止时的空转不算） */
            { extern void air_mouse_note_activity(void); air_mouse_note_activity(); }
            g_hid_send_cnt++;          /* 实测回报率统计 */
        }
    }
}

/* ===========================================================================
 * 空闲/活跃模式切换 (连接态空闲低功耗 A/C/B 核心)
 * 多线程入口(lsm 线程/编码器唤醒线程/主循环/按键/协议栈回调)均可调用;
 * 内部含 I2C 写, 不可在 ISR 中调用.
 * =========================================================================== */
/* ★ 2.0.18 P2 并发守卫(单飞+捎带): 原实现无锁, lsm 线程与 enc_wk 线程并发
 * 进入 active/idle 两分支会交叉执行 —— 双重 rt_pm_request(LIGHT) 只有一次
 * release 配对, 会永久漏持 LIGHT 锁(之后再也进不了 DEEP); g_imu_lp、
 * 编码器 idle 态同理错乱。
 * 直接加互斥锁又有 ABBA 死锁风险: 持锁线程在 apply 内等 BTS/协议栈内部锁,
 * 而协议栈回调线程(如 6790 行 HFP 路径)可能反过来等本锁。
 * 故用"单飞+捎带": 同一时刻只有一个线程真正执行 apply, 忙期间到达的请求
 * 只记录(pend)立即返回, 由执行者完成后按最新请求重跑 —— 无阻塞、无死锁;
 * 语义为"最新断言优先", 与各调用方"我要求当前状态为 X"的用法一致。 */
static volatile uint8_t g_am_busy = 0;             /* 单飞标志 */
static volatile uint8_t g_am_pend = 0;             /* 忙期间有新请求 */
static volatile uint8_t g_am_pend_active = 0;
static volatile uint8_t g_am_pend_cold = 0;

static void air_mouse_apply(int active, int cold)
{
    /* IMU 尚未初始化（例如 USB 麦克风模式还没启动空中鼠标）时，不能假装切到
     * ACTIVE 或去写 I2C 寄存器；调用方应先 air_mouse_start()。 */
    if (!g_imu_started)
        return;
    if (active) {
        if (!g_imu_lp)
            return;   /* 已是活跃, 无需重复(避免重复 I2C/加锁) */
        /* 12-22 续: 久置(IDLE/待机)期间陀螺关闭、设备被放下或换过朝向，
         * 旧 g_g3 还停在睡前姿态；重新拿起时若手在动(>5dps)，加速度校正被
         * 静止门控挡住，旧重力向量一直不更新 ⇒ 方向整个乱掉。
         * 每次 IDLE→ACTIVE 都用当前加速度重新播种重力方向。 */
        g3_reset_state();
        lsm_enter_active();                 /* A: 恢复加速度+陀螺仪 104Hz */
        gyro_start_settle(cold);            /* 丢弃随后过渡帧, 抑制上电/唤醒尖峰跳变 */
        g_imu_lp = 0;
        g_idle_cnt = 0;                     /* 重置空闲计数, 避免唤醒后误触空闲 */
        /* ★ 11-12: 陀螺刚重新上电，零偏与上次可能差几百 mdps。
         * 保留旧 bias 当起点，但**标记为未验证** ⇒ 收敛门限回到 2500，
         * 让它用 ~1s 把新零漂学准；收敛到位后自动置回 1，门限收回 250。 */
        /* 12-22: 不再每次唤醒都清 bias_trusted (旧逻辑会让 g3 保护退到宽门限并对抗
         * 刚采好的零偏); 有 valid bias 直接沿用, 残余偏移交给静止基线归零。 */
        g_dz_still_cnt = 0;
        g_idle_since_tick = 0;              /* 活跃: 清零休眠计时(08-27) */
        if (!g_light_held) {                /* B: 持有 LIGHT 锁, 禁止 DEEP(使用中需响应) */
            rt_pm_request(PM_SLEEP_MODE_LIGHT);
            g_light_held = 1;
        }
        /* ★★ 11-28 改走 by_activity：它会**先清掉 2 秒节流**再收紧。
         * 原来直接调 tighten()，若正好落在空闲 relax 的节流窗内会被静默跳过，
         * 链路整段使用期停在 30~40ms ⇒ 用户"放久后拿起一直有点小跳"。 */
        { extern void ble_app_conn_param_by_activity(void);
          ble_app_conn_param_by_activity(); }   /* C: 收紧连接参数(低延迟, 免节流) */
        /* ★ 10-31: 退出经典链路 Sniff 并禁止再进 —— 否则每帧报文都要等
         * 500ms 级的 sniff 锚点，表现就是"掉帧、跟手差"。空闲分支会恢复。 */
        { extern void ble_app_mouse_sniff_ctl(int); ble_app_mouse_sniff_ctl(1); }
        enc_enter_active();                 /* 编码器恢复 1ms 轮询 */
        /* ★ 11-22 跟手: 使用期把 HCPU 从 48MHz 提到 240MHz。
         * 48MHz 下协议栈的加解密/L2CAP/重传一忙, 鼠标线程就被推迟几毫秒,
         * 报文间隔随之抖动 —— 平均延迟不大, 但"节奏不匀"就是用户说的
         * "不如 BLE 那时顺畅"(BLE 有固定连接事件时钟, 天然均匀)。
         * 只在"拿着用"的几秒内生效, 空闲立刻退回 48MHz; 按每天累计使用
         * 1 小时估算, 额外耗电约 3mAh, 相对 400mAh 可忽略。 */
        rt_pm_run_enter(PM_RUN_MODE_HIGH_SPEED);
        /* ★ 11-28 诊断："重启后有时候鼠标慢" —— 把所有会影响跟手性的运行时状态一次打出，
         * 出问题时对比"慢的那次"和"正常那次"这行即可定位：
         *   slot/transport  → 是否读到了正确的槽位与通道配置（读错槽 = 用的不是这套灵敏度）
         *   interval        → BLE 实际连接间隔（>25ms 说明没收紧成功）
         *   sens            → 当前灵敏度系数（配置载入异常会变小）
         *   cpu             → 主频档位（掉回 48MHz 会明显"慢半拍"） */
        /* 1.3.3 发版: 此处原有 `[AirMouse] ACTIVE: slot/transport/interval/sens/cpu`
         * 运行时快照（11-28 加的排障行），现已停止打印。需要时在 git 历史里取回。 */
        rt_kprintf("[AirMouse] -> ACTIVE (gyro on, LIGHT, tight BLE, enc poll)\n");
    } else {
        if (g_imu_lp)
            return;   /* 已是空闲 */
        if (g_mouse_dbg && g_stat_frames > 0) {
            rt_kprintf("[AirMouse] sess: frames=%lu out=%.1fpx trans_frames=%lu trans=%.1fpx "
                       "bias=(%d,%d,%d)->(%d,%d,%d) zero=(%d,%d)->(%d,%d)\n",
                       (unsigned long)g_stat_frames, (double)g_stat_out_px,
                       (unsigned long)g_stat_trans_frames, (double)g_stat_trans_px,
                       (int)g_stat_bias_x0, (int)g_stat_bias_y0, (int)g_stat_bias_z0,
                       (int)g_bias_x, (int)g_bias_y, (int)g_bias_z,
                       (int)g_stat_zero_x0, (int)g_stat_zero_y0,
                       (int)g_rest_zero_x, (int)g_rest_zero_y);
        }
        lsm_enter_lowpower();               /* A: 关陀螺, 加速度降到 12.5Hz */
        g_imu_lp = 1;
        g_idle_since_tick = rt_tick_get();  /* 进入空闲: 记录休眠计时起点(08-27) */
        if (g_light_held) {                 /* B: 释放 LIGHT, 允许 HCPU 进 DEEP */
            rt_pm_release(PM_SLEEP_MODE_LIGHT);
            g_light_held = 0;
        }
        /* C: 进入空闲 → 放松 BLE 连接间隔(7.5~15ms → 20~40ms)削 BLE 射频基线,
         * 见 ble_app_conn_param_relax_idle(). 原 08-07 定案顾虑"拿起即用需协商
         * 1~2s 才收紧 → 移动一卡", 现已明确接受该延迟(用户确认要压连接态功耗),
         * 且拿起由本函数 active 分支立刻 tighten 触发协商, 1~2s 内恢复跟手.
         * IMU 降频(陀螺关+12.5Hz)+释放 LIGHT 锁 + BLE 放松 共同承担空闲省电. */
        ble_app_conn_param_relax_idle();
        /* ★ 10-31: 空闲了，重新允许经典链路进 Sniff 省电（活跃时被禁用）。 */
        { extern void ble_app_mouse_sniff_ctl(int); ble_app_mouse_sniff_ctl(0); }
        enc_enter_idle();                   /* 编码器停轮询, 改引脚边沿唤醒 */
        /* 空闲退回 48MHz。通话(SCO)期间不动 —— 音频链路需要高频,
         * 由协议栈自己的 PM 场景管理，这里插手会把音质/断音搞坏。 */
        /* ★★ 11-25 USB 在线时**绝不降频**。
         * 这是"蓝牙一连上，USB 就几次交互后假死"的真正根因：
         *   空中鼠标只在蓝牙连接后启动 → 静止十几秒进入 IDLE → 走这里降频
         *   → MEDIUM_SPEED 会 DisableDLL2 → USB 的 48MHz 时钟没了 → 假复位/失联。
         * 不连蓝牙时本函数不会被调用，所以"不连蓝牙就没事"；安全模式同理。
         * 代价：蓝牙 + USB 同时在线时保持高频，功耗略高；拔掉 USB 后照常降频。 */
        { extern volatile uint8_t g_sco_active;
          extern volatile int usb_on;
          if (!g_sco_active && !usb_on) rt_pm_run_enter(PM_RUN_MODE_MEDIUM_SPEED); }
        /* 记录当前重力方向作为唤醒检测基线 */
        g_idle_acc_base_x = (int32_t)g_acc_x;
        g_idle_acc_base_y = (int32_t)g_acc_y;
        rt_kprintf("[AirMouse] -> IDLE (gyro off, DEEP ok, enc wake)\n");
    }
}

/* 多线程并发入口: 单飞 + 捎带, 见上方 P2 注释 */
void air_mouse_set_active(int active, int cold)
{
    if (!g_imu_started)
        return;
    rt_base_t level = rt_hw_interrupt_disable();
    if (g_am_busy) {
        g_am_pend_active = (uint8_t)active;
        g_am_pend_cold   = (uint8_t)cold;
        g_am_pend        = 1;
        rt_hw_interrupt_enable(level);
        return;                 /* 执行者完成后会按本请求重跑, 不用等 */
    }
    g_am_busy = 1;
    rt_hw_interrupt_enable(level);

    int a = active, c = cold;
    while (1) {
        g_am_pend = 0;
        air_mouse_apply(a, c);
        if (!g_am_pend)
            break;              /* 执行期间无新请求, 收工 */
        a = g_am_pend_active;   /* 捎带执行忙期间到达的最新请求 */
        c = g_am_pend_cold;
    }
    g_am_busy = 0;
}

/* 编码器空闲态滚动唤醒回调: 回到活跃(IMU/PM/BLE 补全; 编码器自身已重启动定时器)
 *
 * ★ 2.0.19 P3: 原实现直接 air_mouse_set_active(1,0) —— 该调用链含 I2C/PM/
 * BLE 收紧/退出 sniff/printf, 是 enc_wk 栈溢出(2.0.17 整机假死)的根源, 且
 * 与 lsm 线程并发进入状态机。现改为只投递 ENC_WAKE_MSG 到主循环邮箱:
 *   - 微秒级返回(enc_wk 因此瘦回 1K 级栈);
 *   - set_active 在主循环上下文执行, 编码器 1ms 轮询已由 enc_wk 第一时间
 *     重启, 不依赖本消息的及时性(主循环处理完手头事件即消费)。
 * rt_mb_send_wait 邮箱满(深度 8)时最多等 50ms; 仍失败则丢弃 —— 下一次滚动
 * 或 IMU 检测会再次触发唤醒, 不会造成永久性失活。 */
static void air_mouse_on_external_activity(void)
{
    if (g_button_event_mb)
        rt_mb_send_wait(g_button_event_mb, ENC_WAKE_MSG,
                        rt_tick_from_millisecond(50));
}

/* 空中鼠标活动状态查询 (ble_app.c 用: SCO 断开/HFP 恢复时按当前活动状态
 * 决定 BLE 连接参数, 避免活跃态被无条件放宽成 20~40ms 导致掉帧) */
int air_mouse_is_active(void)
{
    return (g_imu_lp == 0);
}

/* 连接态连续空闲毫秒数(08-27, power.c 空闲超时休眠用):
 * 活跃(g_imu_lp=0)或尚未进入空闲返回 0; 空闲中返回距进入空闲的时刻。 */
/* ★★★ 12-04 唤醒后重置空闲计时基准。
 * 问题（用户）：待机→唤醒→刚连上，日志立刻出现
 *     [POWER] BT connected, idle 143257 ms >= 60 s, entering standby
 * 因为空闲计时用 rt_tick 差值，而**待机期间 rt_tick 仍在走**
 * （RTC 计时），醒来后 g_idle_since_tick 还停在睡前，
 * 于是"空闲时长"把睡眠时间也算了进去 → 一醒来就再次进待机。
 * 45 分钟阈值下同样会中招（睡 45 分钟醒来立刻又睡），是个真 bug。 */
/* ★★★ 1.3.15 待机空闲计时改成"距上次用户操作多久"，不再依赖空闲状态机。
 * 现场（用户）：待机阈值 60s，结果 18 分钟没睡，期间**什么都没按**，
 * 日志里连一条 MSDBG 都没有。
 * 老实现的三个坑，任意一个都会让 idle_ms 恒为 0（=永不待机）：
 *   ① `g_imu_lp != 1` 就返回 0 —— 空中鼠标停在 ACTIVE 就永远不计时；
 *   ② `g_idle_since_tick == 0` 也返回 0 —— 而该值只在"进入空闲"那一刻赋值；
 *   ③ `air_mouse_stop()`（断连）把 `g_imu_lp` 置 1 却**不动**该 tick，
 *      若断连前是活跃态(tick=0)，断连后就是"看起来空闲但计时起点是 0"。
 * ⇒ 改为直接记录"最后一次真实用户操作"的时刻：
 *     按键事件、鼠标位移真正发出、语音开始/结束、连接建立 —— 都会刷新它。
 *   待机判据 = now - 该时刻，与空闲状态机完全解耦，不会再被状态卡住。 */
static volatile rt_tick_t g_user_act_tick = 0;

void air_mouse_note_activity(void)
{
    g_user_act_tick = rt_tick_get();
}

void air_mouse_reset_idle_timer(void)
{
    air_mouse_note_activity();
}

uint32_t air_mouse_idle_ms(void)
{
    if (g_user_act_tick == 0)
        return 0;
    return (uint32_t)((rt_tick_get() - g_user_act_tick) * 1000 / RT_TICK_PER_SECOND);
}

/* ===========================================================================
 * 摇一摇 (Shake) —— 09-03
 * 上位机可开关 / 可选三档灵敏度 / 可自定义触发的快捷键(键盘组合键或多媒体键)。
 * 触发前提: BLE 连接 + 【空中鼠标未激活】(g_key2_active=0) + 非语音(SCO 期)。
 *
 * ⚠️ 设计要点(改动前务必读完, 每一条都踩过或推演过的坑):
 *  演进史(踩坑记录, 勿退回旧法):
 *  - v1 "|a|−1g + 回落峰计数": 方向耦合(同向 dev≈a / 垂直 dev≈a²/2g, 差 3.6 倍)
 *    → 拿起放下(沿重力冲击)被放大误触; 且峰命中依赖单帧采到峰值, 12.5Hz 欠采样
 *    下"摇几下才触发"随机(用户实测: 时灵时不灵)。
 *  - v2 "手势内累计超阈时长": 高通去重力消掉方向耦合✓, 但累计判据不需要振荡
 *    特征, 一次猛冲击也凑得够 → 误触更重(用户实测)。
 *  - v3 "方向翻转计数": 显式数来回次数、抗误触最好, 但状态机(方向基准跟随/
 *    need_quiet/窗口超时)过度设计 → 偶发不灵; 且触发后 need_quiet 要等出现
 *    完整停顿才解除, 叠加 1.2s 冷却 → 用户实测"第一次能触发, 之后很难再唤醒"。
 *  - v4 "连续超阈累计满阈值时长": 强度门槛单帧即够, 但空闲 12.5Hz 采样 dt≈80ms≈
 *    触发时长 → 实际是"单帧超阈即触发", 全靠采样点碰巧落在高加速度相位 —— 快速
 *    小幅摇动的动态加速度峰值常 <1g, 采样命中率低 → 用户实测"要大力挥才触发"。
 *  - v5 "窗口内 ≥2 次超阈脉冲": 无需大力✓, 但判据不含振荡方向特征 —— 走路
 *    (每步一次冲击)/连续敲击等【同向】重复脉冲在窗口内也能凑满 2 次 → 太易误触
 *    (用户实测)。
 *  - v6(首版, 已否)= 方向交替 + pulses=3: 治"走路/敲击同向误触"✓, 但需摇满
 *    1.5 次完整往复, 每次超阈还得命中空闲 12.5Hz 采样相位 -> 触发率过低, 用户
 *    实测"摇不出来"(与 v4"要大力"同源的采样命中问题)。
 *  - v6.1= 方向交替判定保留(抗误触内核), 脉冲数/阈值/窗口回 v5 实测面:
 *    2 脉冲 = 摇一个完整往复即触发, 阈值 400/650/950, 窗口 600ms。走路/敲击等
 *    【同向】重复仍只计 1 次、永不凑满 -> 误触不回潮。去重力/更新时机/抑制等
 *    设计(①③④⑤⑥)不变, 仅判据②的"有效脉冲数/阈值/窗口"调整。
 *  - v7(现行, 因"效果不理想/容易误触"重做)= 用户实测 v6.1 在【拿起/放下设备】
 *    时仍会误触。根因: v6.1 判据只验【方向相反】+【数量够】, 它数的是"某一帧
 *    碰巧超阈"的上升沿, 拿到的是【采样那一刻的瞬时值】—— 而"拿起/放下"物理上
 *    就是一个半正弦(抬起时正向加速→手停住时反向减速), 天然自带一对反向冲击,
 *    于是"一次拿起"就够 2 脉冲 ⇒ 触发。
 *    ⇒ 改为【真峰值检测 + 四重校验】: ①取【整段摆动的真实峰值幅度】(而非某帧瞬时值)
 *    ②方向相反 ③【幅度一致】(来回幅度相当; 落地/放桌是衰减、突袭冲击是突增)
 *    ④【间隔合理】(相邻峰 ≥90ms, 滤掉同一冲击的 ringing/回弹)。
 *    ★ 脉冲数【仍保持 2】(仿真标定, 别想当然改成 3): 改成 3 虽让拿起/放下更
 *      不可能触发, 但真摇触发率从 55~70% 掉到 37~48% ⇒ 用户反馈"摇不出来"。
 *      抗误触靠上面三条校验, 不是靠加脉冲数。窗口 600→900ms 配合真峰值判定。
 *    关键区别: v6.1 "两个反向瞬时超阈"就触发(一次拿起+回弹就够了);
 *    v7 要求【方向相反 + 幅度相当 + 间隔合理】的一对峰 —— 半正弦型的一次性
 *    拿起/放下降不合规, 而真正的来回振荡合规 ⇒ 这才是"真的摇一摇"。
 *  ① 为什么必须去重力(高通): 直接判含重力的 |a|−1g 时, 甩动加速度与重力同向/
 *     垂直的响应差 3.6 倍(v1 教训)。先每轴一阶低通(α=dt/τ, τ=SHAKE_LP_TAU_MS)
 *     估重力分量并减掉, 得纯动态加速度 |lin| → 阈值语义=真实晃动强度, 与姿态
 *     无关; 拿起放下等慢动作被低通吸收, 贡献不到 |lin|。
 *  ② 判据(v7)= 真正的【摇一摇手势】= 一段规律往复振荡。实现:
 *     (a) 峰值检测: 超阈后进入"摆动中", 持续记录 mag 极大值与该时刻的 lin 矢量;
 *         当 mag 回落到峰值的 SHAKE_PEAK_REL(30%) 以下, 或该次摆动持续超
 *         SHAKE_PEAK_MAX_MS(300ms, 兜住采样稀疏/持续推压), 才【提交一个峰】——
 *         拿到真实峰值幅度, 而非"某一帧超阈"(v6.1 老办法对采样相位敏感)。
 *     ★ 回落比 30% 是"一次冲击"与"真实往复"的分界: 拿起/放下的半正弦幅度一路
 *       衰减到底, 提峰时 mag 已远低于峰值 ⇒ 只出 1 峰; 而摇一摇来回振荡, 每次
 *       到反向顶点前 mag 会明显回落 ⇒ 稳定出多峰。
 *     (b) 峰序列校验: ①首峰直接记; ②后续峰须与上一有效峰【方向相反】(点积<0);
 *         ③【幅度一致】: 峰值比 r 须落在 [1/AMP_LO, AMP_HI](0.4~2.5) —— 真摇动
 *         来回幅度相当, 而"落地/放桌回弹"衰减(r≪)、"突然冲击"突增(r≫), 皆排除;
 *         ④【间隔合理】: 相邻峰间隔 ≥ MIN_GAP_MS(90ms), 滤 ringing/回弹抖动。
 *     (c) 窗口: 首峰起 SHAKE_WINDOW_MS(900ms) 内凑满 SHAKE_PULSES(2) 个
 *         【连续合规】峰即触发。任一峰不合规 → 【整段作废】(严格): 真实摇动的峰序
 *         干净连续, 中间插一个不合律的峰就说明这不是摇动。
 *     (d) 仿真基线(适中档/加噪 25mg/12.5Hz 采样, 各 300 次): 真摇 1200mg
 *         触发 55%、1500mg 触发 70%; 拿起/放下 0%; 静置纯噪声 0/300。
 *         同一仿真下 v6.1 的"放下+回弹"误触 10.5%。
 *  ③ 检测必须放在 imu_drdy_cb 的【g_gyro_settle 判断之前】。settle 期间
 *     回调直接 return, 而空闲态被唤醒时正好要丢弃若干过渡帧 —— 若检测放在其后,
 *     用户摇一摇唤起到活跃的这段时间恰好全部漏检, 表现为"要摇很久才触发"。
 *  ④ 【不主动把系统唤醒到活跃态】。v6.1 判据约需一次完整往复(空闲 12.5Hz 下
 *     2~3 帧即可攒满 2 脉冲), 唤醒只是白开陀螺仪耗电。代价: 系统已进 DEEP
 *     (IMU 断电)时摇一摇无效 —— 设备休眠中, 属可接受行为(LSM6DS3 的 wake-up
 *     中断可解, 未做)。
 *  ⑤ 【空中鼠标激活期间不触发】(用户定案)。用空中鼠标时晃动/挥动设备是常态
 *     操作(瞄准、快速转向、换姿势), 若不抑制会误触发快捷键。因此 g_key2_active=1
 *     时检测短路(不累计不触发), 与语音(SCO)抑制同级; 进入激活瞬间清残留累计。
 *  ⑥ 重力低通在【任何阶段都更新】(含冷却/抑制期): 一旦恢复判定, 低通必须已
 *     收敛到当前重力 —— 否则重力方向一变化(如拿起翻转)会被低通滞后误当"摇动"。
 *     首帧以原始值播种(valid=0 → 播种后 return, 不判定)。
 * =========================================================================== */

/* 冷却: 触发后这段时间内不再检测(也不累计), 防一次晃动连发多次。
 * 无 need_quiet(同 v4/v5/v6.1) —— 冷却一过随时可再触发, 修复 v3"第二次难唤醒"。 */
#define SHAKE_COOLDOWN_MS   1000
/* 快捷键按下保持时长: 太短主机可能采不到, 太长影响连续触发手感 */
#define SHAKE_KEY_HOLD_MS   40
/* v7 判据: 首峰起 SHAKE_WINDOW_MS 内需凑满 SHAKE_PULSES 个【连续合规】峰。
 * v6.1 是 600ms/2 脉冲; v7 放宽到 900ms 并配合"真峰值"判定, 让慢摇也能凑满
 * (峰之间留足回落时间, 900ms 足够覆盖一个完整往复)。 */
#define SHAKE_WINDOW_MS     900
/* 重力低通时间常数(ms): 高通截止≈1/(2πτ)≈0.8Hz。滤掉重力与"拿起/放下/走路"
 * 等慢动作, 只留 3~10Hz 的摇动振荡。12.5Hz 与 104Hz 经 α=dt/τ 自动归一。 */
#define SHAKE_LP_TAU_MS     200
/* ---- v7 峰值检测参数(把"某一帧超阈"升级为"真实峰值") ---- */
/* 峰值回落比: 摆动中 mag 回落到【峰值×此值】以下才算一个峰提交。
 * ★ 取 0.30(仿真标定值): 这是"一次冲击"与"真实往复"的分界 —— 拿起/放下是
 *   单个半正弦(正→负), 幅度一路衰减到底, 提峰时 mag 已远低于峰值 ⇒ 只出 1 峰;
 *   而摇一摇是来回振荡, 每次到反向顶点前 mag 会明显回落 ⇒ 稳定出多峰。
 *   取太高(如 0.55)会把真摇的半个周期也吞掉 → 漏触发(实测触发率掉到 37%)。 */
#define SHAKE_PEAK_REL      0.30f
/* 单次摆动最长持续(ms): 兜住"采样稀疏/持续单向推压"导致 mag 一直不回落、
 * 永远不提交峰的死锁。超过此时长就强制提交当前峰。 */
#define SHAKE_PEAK_MAX_MS   300
/* 相邻有效峰最小间隔(ms): 真实摇动半周期 ≥ ~90ms(2~5Hz); 小于此的多半是同一
 * 冲击的 ringing/传感器抖动(方向与幅度都"假"), 不计(避免一次冲击凑出多峰)。
 * ★ 取 90ms 是关键: 拿起/放下时的回弹与主冲击间隔往往 < 90ms ⇒ 被此门槛滤掉。 */
#define SHAKE_MIN_GAP_MS    90
/* 相邻峰【幅度一致性】窗口(倍数): r = 本次峰值/上一有效峰值, 须落在
 * [1/AMP_LO, AMP_HI] 内才算合规。真摇动来回幅度相当, 而"落地/放桌回弹"是
 * 衰减(r≪)、"突然猛击"是突增(r≫), 皆判不合规。取 2.5 是仿真标定值:
 * 2.2 对真摇偏严(1200mg 触发率仅 46%), 2.5 能把拿起/放下压到 0%。 */
#define SHAKE_AMP_LO        2.5f    /* r ≥ 1/2.5 = 0.4 */
#define SHAKE_AMP_HI        2.5f    /* r ≤ 2.5 */

typedef struct {
    int32_t  hi;       /* 触发阈值(mg): 动态加速度 |lin| > hi 进入"摆动中"。
                       * 语义=真实晃动强度, 与姿态无关(v1 教训)。 */
    uint8_t  pulses;   /* 窗口内【连续合规】峰数 ≥ 此值触发。v7: 2 = 一个完整往复 */
} shake_params_t;

/* 三档灵敏度(v7 = 真峰值 + 四重校验)。⚠️ 调参只需改这张表 + 上面几个宏。
 * 【脉冲数仍为 2】—— 这是仿真标定的结果, 别想当然改成 3:
 *   ★ 改成 3 会让"拿起/放下"几乎不可能触发(本就是目标), 但代价是真摇触发率
 *     从 55%~70% 掉到 37%~48% ⇒ 用户反馈"摇不出来"。误触要靠【峰值回落比
 *     0.30 + 最小间隔 90ms + 幅度一致性】这三条压制, 而不是靠加脉冲数。
 *   仍易误触        -> 收窄 SHAKE_AMP 容差, 或把 pulses 提到 3(牺牲触发率)。
 *   摇不出(要大力)  -> 调小 hi —— 普通小幅快摇动态峰值 ~0.5~1g, 且空闲 12.5Hz
 *                      采样要吃相位余量, 别按理论峰值卡。
 *   慢摇(峰间隔大)  -> 调大 SHAKE_WINDOW_MS。
 *   拿起/放下仍误触  -> 调大 SHAKE_MIN_GAP_MS(把回弹与主冲击隔开)或调大
 *                      SHAKE_PEAK_MAX_MS(让单次冲击更容易因超时被截断)。
 * 仿真基线(适中档/加噪25mg/12.5Hz): 真摇 1200mg 触发 55%、1500mg 触发 70%;
 * 拿起/放下 0%; 静置纯噪声 0/300。v6.1 基线则是"放下+回弹"误触 10.5%。 */
static const shake_params_t shake_sens_params[3] = {
    /* 轻摇 SHAKE_SENS_LIGHT */  {  400, 2 },
    /* 适中 SHAKE_SENS_MEDIUM */ {  650, 2 },
    /* 用力 SHAKE_SENS_STRONG */ {  950, 2 },
};

static rt_sem_t  g_shake_sem = RT_NULL;
static float     g_sh_lp_x, g_sh_lp_y, g_sh_lp_z; /* 重力低通(每轴, mg) */
static uint8_t   g_sh_lp_valid;     /* 低通已播种(首帧以原始值初始化) */
static rt_tick_t g_sh_last_tick;    /* 上一帧 tick(实测帧间隔, 折算 dt) */
/* ---- v7 峰值检测状态 ---- */
static uint8_t   g_sh_swing;        /* 是否处于"摆动中"(已超阈, 正在追踪峰值) */
static rt_tick_t g_sh_swing_tick;   /* 本次摆动开始时刻(超 PEAK_MAX_MS 强制提交) */
static float     g_sh_pk_mag;       /* 本次摆动内的 mag 极大值(真实峰值幅度) */
static float     g_sh_pk_x, g_sh_pk_y, g_sh_pk_z; /* 达峰时刻的 lin 矢量(方向鉴别用) */
static uint8_t   g_sh_pulse_cnt;    /* 窗口内已计【有效(合规)】峰数 */
static rt_tick_t g_sh_pulse_first;  /* 窗口内首个峰时刻(超 SHAKE_WINDOW_MS 清零重计) */
static float     g_sh_dir_x, g_sh_dir_y, g_sh_dir_z; /* 上一有效峰的 lin 矢量
                                     * (反向判定: 与本次峰矢量点积 <0 = 方向相反) */
static float     g_sh_pk_prev;      /* 上一有效峰的峰值幅度(幅度一致性比对) */
static rt_tick_t g_sh_peak_last;    /* 上一有效峰时刻(最小间隔判定) */
static rt_tick_t g_sh_last_trig;    /* 上次触发时刻(冷却计时) */
static uint8_t   g_sh_suppress;     /* 上帧是否处于抑制(空中鼠标激活): 抑制期清零
                                     * 峰计数与摆动状态, 防激活前攒的脉冲在鼠标一关
                                     * 就"补一发"触发 */

/* 每帧调用一次(含 settle 期间、含空闲态)。acc: 当前帧加速度(mg) */
static void shake_detect(const lsm_data3_t *acc)
{
    if (!key_config_get_shake_enabled())
        return;

    rt_tick_t now = rt_tick_get();

    /* 实测帧间隔(ms), clamp [5,120]: 空闲 12.5Hz≈80ms / 活跃 104Hz≈9.6ms。
     * dt 只用于低通 α 折算, 两档采样率共用同一套参数表。 */
    uint32_t dt = 80;
    if (g_sh_last_tick != 0) {
        uint32_t el = (uint32_t)((now - g_sh_last_tick) * 1000u / RT_TICK_PER_SECOND);
        if (el < 5)        dt = 5;
        else if (el > 120) dt = 120;
        else               dt = el;
    }
    g_sh_last_tick = now;

    /* 重力低通(每轴): LP += α·(raw−LP)。任何阶段都更新(含冷却/抑制期),
     * 保证恢复判定时低通已收敛到当前重力(设计要点⑥)。 */
    float x = (float)acc->x, y = (float)acc->y, z = (float)acc->z;
    if (!g_sh_lp_valid) {
        g_sh_lp_x = x; g_sh_lp_y = y; g_sh_lp_z = z;  /* 首帧播种, 不判 */
        g_sh_lp_valid = 1;
        return;
    }
    float alpha = (float)dt / (float)SHAKE_LP_TAU_MS;
    if (alpha > 0.45f) alpha = 0.45f;
    g_sh_lp_x += (x - g_sh_lp_x) * alpha;
    g_sh_lp_y += (y - g_sh_lp_y) * alpha;
    g_sh_lp_z += (z - g_sh_lp_z) * alpha;

    /* ⚠️ 空中鼠标【激活】期间不检测(用户定案, 设计要点⑤)。与语音(SCO)门控
     * 同级: 抑制期不累计不触发; 进入激活瞬间清残留脉冲状态, 防激活前攒的
     * 脉冲在鼠标一关就"补一发"触发。 */
    if (g_key2_active) {
        if (!g_sh_suppress) {
            g_sh_pulse_cnt = 0;
            g_sh_pulse_first = 0;
            g_sh_swing = 0;       /* 摆动状态一并清, 防残留半次摆动被误当成峰 */
            g_sh_suppress = 1;
        }
        return;
    }
    g_sh_suppress = 0;

    /* 冷却期内不检测(也不累计, 避免冷却一结束立刻被存量触发) */
    if (g_sh_last_trig != 0 &&
        (now - g_sh_last_trig) < rt_tick_from_millisecond(SHAKE_COOLDOWN_MS)) {
        g_sh_pulse_cnt = 0;      /* 冷却中的新晃动不预攒, 冷却结束须重新攒脉冲 */
        g_sh_pulse_first = 0;
        g_sh_swing = 0;
        return;
    }

    /* 语音(SCO)期间不触发: 把射频留给音频上行, 且通话中手部动作频繁易误触 */
    extern volatile uint8_t g_sco_active;
    if (g_sco_active)
        return;

    /* 动态加速度(高通)模长 |lin|, mg。重力已被低通减掉 → 物理意义=纯甩动
     * 加速度, 与姿态无关(设计要点①)。静止时≈0。 */
    float lx = x - g_sh_lp_x;
    float ly = y - g_sh_lp_y;
    float lz = z - g_sh_lp_z;
    float l2 = lx * lx + ly * ly + lz * lz;
    if (l2 < 1.0f) {
        g_sh_swing = 0;          /* 已回落到噪声级 → 摆动结束, 未达回落比即无峰 */
        return;                  /* 数值保护: 防 inv_sqrt(0) 出 NaN */
    }
    float fmag = l2 * inv_sqrt(l2);

    const shake_params_t *p = &shake_sens_params[key_config_get_shake_sens()];

    /* 窗口超时检查(先做, 与弱/强帧无关): 距首峰超过 SHAKE_WINDOW_MS 仍未凑满
     * → 清零重计。放在最前可让"超时"优先于"本帧恰好超阈"被处理, 语义更清晰。 */
    if (g_sh_pulse_first != 0 &&
        (now - g_sh_pulse_first) >= rt_tick_from_millisecond(SHAKE_WINDOW_MS)) {
        g_sh_pulse_cnt = 0;
        g_sh_pulse_first = 0;
    }

    /* ---- (a) 峰值检测: 把"某一帧超阈"升级为"追踪一次摆动的真实峰值" ----
     * v6.1 是"弱→强上升沿 = 1 个脉冲", 判据只能反映"采样那一刻碰巧多大", 对
     * 采样相位敏感; v7 进入"摆动中"后持续更新峰值, 直到回落到 55% 以下(或超时
     * 强制提交)才提交 —— 拿到的是这次摆动的真实强度。 */
    if (fmag > (float)p->hi) {
        /* 超阈: 进入/保持在"摆动中", 持续追踪最大值与达峰时刻的 lin 矢量 */
        if (!g_sh_swing) {
            g_sh_swing = 1;
            g_sh_swing_tick = now;
            g_sh_pk_mag = fmag;
            g_sh_pk_x = lx; g_sh_pk_y = ly; g_sh_pk_z = lz;
        } else if (fmag > g_sh_pk_mag) {
            g_sh_pk_mag = fmag;
            g_sh_pk_x = lx; g_sh_pk_y = ly; g_sh_pk_z = lz;
        }
        return;                   /* 还在摆动中, 未到回落比 → 本帧不提交峰 */
    }

    /* ---- 提交本次摆动的峰 ----
     * 到达这里说明 mag 已回落到 hi 以下。若回落幅度不足峰值×SHAKE_PEAK_REL
     * (或该次摆动持续超 PEAK_MAX_MS), 说明 mag 只是短暂回落/被采样稀疏拖住,
     * 这不是一次干净的峰 → 不计, 继续摆动(避免"一次冲击被拆成多峰")。 */
    if (g_sh_swing) {
        g_sh_swing = 0;
        int32_t forced = (now - g_sh_swing_tick) >=
                         rt_tick_from_millisecond(SHAKE_PEAK_MAX_MS);
        if (fmag > g_sh_pk_mag * SHAKE_PEAK_REL && !forced) {
            return;               /* 回落不够深: 只是一次摆动内的起伏, 不算峰 */
        }

        /* ---- (b) 峰序列校验: 首峰直记; 后续峰须 ①反向 ②幅度一致 ③间隔合理。
         * 任一不合规 → 整段作废(严格): 真实摇动的峰序干净连续, 中间插一个不合律
         * 的峰就说明这不是摇一摇。这正是 v7 抗"拿起放下/回弹/敲击"的关键。 */
        uint8_t ok = 1;
        if (g_sh_pulse_cnt > 0) {
            /* ① 方向相反: 摇一摇往复的两半周期 lin 矢量反向(点积 <0) */
            float d = g_sh_pk_x * g_sh_dir_x + g_sh_pk_y * g_sh_dir_y + g_sh_pk_z * g_sh_dir_z;
            /* ② 幅度一致: 峰值比 r 落在 [1/AMP_LO, AMP_HI]。真摇动来回幅度相当;
             *    "落地/放桌回弹"是衰减(r≪)、"突然猛击"是突增(r≫) → 都判不合规。 */
            float r = g_sh_pk_mag / (g_sh_pk_prev > 1.0f ? g_sh_pk_prev : 1.0f);
            /* ③ 间隔合理: 相邻峰 ≥ MIN_GAP_MS, 滤掉同一冲击的 ringing/采样抖动 */
            uint32_t gap = (uint32_t)((now - g_sh_peak_last) * 1000u / RT_TICK_PER_SECOND);
            if (d >= 0.0f)             ok = 0;
            else if (r < (1.0f / SHAKE_AMP_LO) || r > SHAKE_AMP_HI) ok = 0;
            else if (gap < SHAKE_MIN_GAP_MS) ok = 0;
        }

        if (!ok) {
            /* 不合规 → 整段作废(不保留本次峰, 严格) */
            g_sh_pulse_cnt = 0;
            g_sh_pulse_first = 0;
            return;
        }

        if (g_sh_pulse_cnt == 0) {
            g_sh_pulse_first = now;   /* 首峰开窗 */
            g_sh_pulse_cnt = 1;
        } else {
            g_sh_pulse_cnt++;
        }
        g_sh_dir_x = g_sh_pk_x; g_sh_dir_y = g_sh_pk_y; g_sh_dir_z = g_sh_pk_z;
        g_sh_pk_prev = g_sh_pk_mag;
        g_sh_peak_last = now;

        if (g_sh_pulse_cnt >= p->pulses) {
            g_sh_pulse_cnt = 0;
            g_sh_pulse_first = 0;
            g_sh_last_trig = now;   /* 冷却从本次触发起算 */
            rt_kprintf("[Shake] triggered (sens=%d)\n", key_config_get_shake_sens());
            if (g_shake_sem)
                rt_sem_release(g_shake_sem);   /* 按键在独立线程里发, 回调不阻塞 */
        }
    }
}

/* 摇一摇按键发送线程: 阻塞在信号量, 平时零开销(可随系统深睡) */
static void shake_thread(void *param)
{
    while (1)
    {
        rt_sem_take(g_shake_sem, RT_WAITING_FOREVER);

        const key_config_t *sk = key_config_get_shake_key();
        if (!sk) {
            rt_kprintf("[Shake] no key configured, ignored\n");
            continue;
        }
        if (!ble_hid_is_connected())
            continue;

        /* 与 C1/C2/C3 按键处理保持一致: 多媒体键固定 modifier=0x00 */
        uint8_t mod = (sk->action_type == KEY_ACTION_MULTIMEDIA) ? 0x00 : sk->modifier;
        hid_key_press(mod, sk->keycode);
        rt_thread_mdelay(SHAKE_KEY_HOLD_MS);
        hid_key_release(mod, sk->keycode);
    }
}

/* 连接/重连时重置摇一摇检测状态(在 air_mouse_start 里调用) */
static void shake_reset(void)
{
    g_sh_lp_valid = 0;      /* 低通重新播种(重连后设备姿态可能已变) */
    g_sh_last_tick = 0;
    g_sh_swing = 0;         /* v7: 清摆动状态(替代旧 g_sh_over) */
    g_sh_pulse_cnt = 0;
    g_sh_pulse_first = 0;
    g_sh_pk_prev = 0;       /* v7: 上一有效峰幅度/时刻一并清, 防跨连接比对 */
    g_sh_peak_last = 0;
    /* ⚠️ 冷却时刻【不清零】: 重连后立刻允许触发。清不清都行, 但保留上次时刻
     * 更安全 —— 连接瞬间的插拔抖动本就可能被判成摇晃, 沿用冷却可滤掉它。 */
}

/* ---- 空中鼠标姿态基校准 / clutch 公共辅助 (IMU 回调与控制命令共用) ---- */
static void air_mouse_clear_motion_state(void)
{
    rt_base_t lvl = rt_hw_interrupt_disable();
    g_pending_dx = 0.0f;
    g_pending_dy = 0.0f;
    air_mouse_filter_reset();
    rt_hw_interrupt_enable(lvl);
}

void air_mouse_clutch_set(int on)
{
    bool next = (on != 0);
    if (next == g_clutch)
        return;
    g_clutch = next;
    if (g_clutch)
        air_mouse_clear_motion_state();
    rt_kprintf("[AirMouse] clutch %s\n", g_clutch ? "ON (motion paused)" : "OFF");
}

int air_mouse_clutch_get(void)
{
    return g_clutch ? 1 : 0;
}

static const char *amcal_basis_err_str(int rc)
{
    switch (rc) {
    case AM_BASIS_OK:           return "ok";
    case AM_BASIS_ERR_ZERO:     return "empty/invalid samples";
    case AM_BASIS_ERR_MAG_LOW:  return "movement too small (needs >= ~7 deg)";
    case AM_BASIS_ERR_MAG_HIGH: return "movement too large (needs <= ~150 deg)";
    case AM_BASIS_ERR_ORTHO:    return "right/up angle not near 90 deg";
    case AM_BASIS_ERR_GAIN:     return "gain out of range";
    default:                    return "invalid calibration";
    }
}

static void amcal_print_stroke_prompt(void)
{
    if (g_amcal_stroke == 0)
        rt_kprintf("[AMCAL] now draw RIGHT once (one smooth wrist turn, ~30-90 deg, then stop)\n");
    else
        rt_kprintf("[AMCAL] RIGHT ok. now draw UP once (~30-90 deg, then stop)\n");
}

static void amcal_fail(const char *reason)
{
    rt_kprintf("[AMCAL] FAILED: %s (keep current mapping, run `amcal` to retry)\n", reason);
    g_amcal_last_result = 2;
    g_amcal_state = AMCAL_IDLE;
    g_amcal_onset = g_amcal_quiet = g_amcal_total = 0;
    air_mouse_clear_motion_state();
}

static int amcal_start(void)
{
    /* 串口校准不要求先连上蓝牙/手机：USB 供电调试时 IMU 往往还没启动。 */
    if (!g_imu_started) {
        rt_kprintf("[AMCAL] starting IMU for bench calibration...\n");
        air_mouse_start();
    }
    if (!g_imu_started) {
        rt_kprintf("[AMCAL] IMU init failed (check sensor/power)\n");
        return -1;
    }
    /* 确保陀螺在线并清掉旧采样状态; settle 由 air_mouse_set_active 处理 */
    air_mouse_set_active(1, 0);
    g_bias_cap_left = 0;
    g_bias_cap_idx = 0;
    g_bias_cap_n = 0;
    g_amcal_bias_idx = 0;
    g_amcal_bias_n = 0;
    g_amcal_frames = 0;
    g_amcal_onset = g_amcal_quiet = g_amcal_total = 0;
    g_amcal_stroke = 0;
    g_amcal_roll_ref = 0.0f;
    g_amcal_roll_valid = 0;
    g_amcal_last_result = 0;
    memset(g_amcal_sum, 0, sizeof(g_amcal_sum));
    g_amcal_state = AMCAL_BIAS;
    air_mouse_clear_motion_state();
    rt_kprintf("[AMCAL] start: profile %u, keep still ~0.3s for 3-axis zero-bias...\n",
               (unsigned)g_am_active_profile);
    return 0;
}

static void amcal_process(const lsm_data3_t *g)
{
    if (g_amcal_state == AMCAL_IDLE)
        return;

    if (g_amcal_state == AMCAL_BIAS) {
        g_amcal_bias_ring[g_amcal_bias_idx][0] = g->x;
        g_amcal_bias_ring[g_amcal_bias_idx][1] = g->y;
        g_amcal_bias_ring[g_amcal_bias_idx][2] = g->z;
        g_amcal_bias_idx = (uint8_t)((g_amcal_bias_idx + 1) % AMCAL_BIAS_WINDOW);
        if (g_amcal_bias_n < AMCAL_BIAS_WINDOW) g_amcal_bias_n++;
        g_amcal_frames++;

        if (g_amcal_bias_n >= AMCAL_BIAS_WINDOW || g_amcal_frames >= AMCAL_BIAS_MAX_FRAMES) {
            int32_t lo[3] = { 0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF };
            int32_t hi[3] = { -0x7FFFFFFF, -0x7FFFFFFF, -0x7FFFFFFF };
            int64_t sum[3] = { 0, 0, 0 };
            for (uint8_t i = 0; i < g_amcal_bias_n; i++) {
                for (int j = 0; j < 3; j++) {
                    int32_t v = g_amcal_bias_ring[i][j];
                    if (v < lo[j]) lo[j] = v;
                    if (v > hi[j]) hi[j] = v;
                    sum[j] += v;
                }
            }
            int32_t span[3] = { hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2] };
            int ok = (g_amcal_bias_n == AMCAL_BIAS_WINDOW &&
                      span[0] < AMCAL_BIAS_OK_SPREAD &&
                      span[1] < AMCAL_BIAS_OK_SPREAD &&
                      span[2] < AMCAL_BIAS_OK_SPREAD);
            int last_ok = (g_amcal_frames >= AMCAL_BIAS_MAX_FRAMES &&
                           span[0] < AMCAL_BIAS_LAST_SPREAD &&
                           span[1] < AMCAL_BIAS_LAST_SPREAD &&
                           span[2] < AMCAL_BIAS_LAST_SPREAD);
            if (ok || last_ok) {
                g_bias_x = (int32_t)(sum[0] / g_amcal_bias_n);
                g_bias_y = (int32_t)(sum[1] / g_amcal_bias_n);
                g_bias_z = (int32_t)(sum[2] / g_amcal_bias_n);
                g_bias_valid = 1;
                g_bias_trusted = 1;
                g_bias_stale = 0;
                g_calib_state = CALIB_DONE;
                rt_kprintf("[AMCAL] bias ok (%d,%d,%d) mdps, spans=(%d,%d,%d)\n",
                           (int)g_bias_x, (int)g_bias_y, (int)g_bias_z,
                           (int)span[0], (int)span[1], (int)span[2]);
                g_amcal_state = AMCAL_WAIT_STROKE;
                g_amcal_stroke = 0;
                g_amcal_frames = 0;
                g_amcal_onset = g_amcal_quiet = g_amcal_total = 0;
                /* 基准必须在【起始静止姿态】取，而不是上抬动作结束时取：
                 * 上抬过程常伴随绕光束轴滚转 20~40°，若在终点取 roll_ref，
                 * 回到正常握姿后动态滚转补偿会把四个方向整体斜转。 */
                {
                    float rr = 0.0f;
                    if (am_roll_from_gravity(g_g3y, g_g3z, &rr)) {
                        g_amcal_roll_ref = rr;
                        g_amcal_roll_valid = 1;
                    } else {
                        g_amcal_roll_ref = 0.0f;
                        g_amcal_roll_valid = 0;
                    }
                }
                mouse_store_save(0);
                amcal_print_stroke_prompt();
            } else if (g_amcal_frames >= AMCAL_BIAS_MAX_FRAMES) {
                amcal_fail("device not still enough during bias capture");
            }
        }
        return;
    }

    /* WAIT/CAP: 用去偏后的三轴角速度积分每次动作的旋转向量。
     * wx/wy/wz 保持 mdps 用于起止阈值判断；积分到 g_amcal_sum 时再转 rad。 */
    float wx = (float)(g->x - g_bias_x);
    float wy = (float)(g->y - g_bias_y);
    float wz = (float)(g->z - g_bias_z);
    float mag_sq = wx * wx + wy * wy + wz * wz;

    /* 右划完成后先等用户回中并静止(AMCAL_GAP_UP)，期间任何回中动作不作为上划采样。 */
    if (g_amcal_state == AMCAL_GAP_UP) {
        if (mag_sq < AMCAL_MOVE_OFF_MDPS * AMCAL_MOVE_OFF_MDPS)
            g_amcal_quiet++;
        else
            g_amcal_quiet = 0;
        if (++g_amcal_frames >= AMCAL_GAP_TIMEOUT_FRAMES) {
            amcal_fail("timeout settling after RIGHT stroke (hold still)");
            return;
        }
        if (g_amcal_quiet >= AMCAL_GAP_QUIET_FRAMES) {
            g_amcal_state = AMCAL_WAIT_STROKE;
            g_amcal_frames = 0;
            g_amcal_onset = g_amcal_quiet = g_amcal_total = 0;
            amcal_print_stroke_prompt();
        }
        return;
    }

    if (g_amcal_state == AMCAL_WAIT_STROKE) {
        if (mag_sq > AMCAL_MOVE_ON_MDPS * AMCAL_MOVE_ON_MDPS) {
            if (++g_amcal_onset >= AMCAL_ONSET_FRAMES) {
                g_amcal_onset = 0;
                g_amcal_quiet = 0;
                g_amcal_total = 0;
                memset(g_amcal_sum, 0, sizeof(g_amcal_sum));
                g_amcal_state = AMCAL_CAP_STROKE;
                return;
            }
        } else {
            g_amcal_onset = 0;
        }
        if (++g_amcal_frames >= AMCAL_MAX_WAIT_FRAMES) {
            amcal_fail(g_amcal_stroke == 0 ? "timeout waiting for RIGHT stroke"
                                           : "timeout waiting for UP stroke");
        }
        return;
    }

    /* AMCAL_CAP_STROKE */
    g_amcal_sum[0] += wx * AMCAL_DT_TO_RADS;
    g_amcal_sum[1] += wy * AMCAL_DT_TO_RADS;
    g_amcal_sum[2] += wz * AMCAL_DT_TO_RADS;
    g_amcal_total++;
    if (mag_sq < AMCAL_MOVE_OFF_MDPS * AMCAL_MOVE_OFF_MDPS)
        g_amcal_quiet++;
    else
        g_amcal_quiet = 0;

    int quiet_done = (g_amcal_quiet >= AMCAL_QUIET_FRAMES &&
                      g_amcal_total >= AMCAL_MIN_MOVE_FRAMES);
    int timeout = (g_amcal_total >= AMCAL_MAX_MOVE_FRAMES);
    if (!quiet_done && !timeout)
        return;

    float *dst = (g_amcal_stroke == 0) ? g_amcal_rx : g_amcal_ry;
    dst[0] = g_amcal_sum[0];
    dst[1] = g_amcal_sum[1];
    dst[2] = g_amcal_sum[2];

    if (g_amcal_stroke == 0) {
        /* 单次动作合理性先粗检, 避免用户白做第二次 */
        float n = am_sqrt_approx(dst[0] * dst[0] + dst[1] * dst[1] + dst[2] * dst[2]);
        if (n < 0.12f) {
            /* 手部微调/抖动可能触发一次小动作；丢弃并继续等待真实动作，不中断整次校准 */
            rt_kprintf("[AMCAL] RIGHT candidate %.1f deg too small, keep waiting...\n",
                       (double)(n * 57.29578f));
            g_amcal_state = AMCAL_WAIT_STROKE;
            g_amcal_onset = g_amcal_quiet = g_amcal_total = 0;
            memset(g_amcal_sum, 0, sizeof(g_amcal_sum));
            return;
        }
        if (n > 2.60f) {
            rt_kprintf("[AMCAL] RIGHT angle=%.1f deg (need <= ~149 deg)\n", (double)(n * 57.29578f));
            amcal_fail("RIGHT movement too large");
            return;
        }
        rt_kprintf("[AMCAL] RIGHT angle=%.1f deg\n", (double)(n * 57.29578f));
        g_amcal_stroke = 1;
        g_amcal_state = AMCAL_GAP_UP;
        g_amcal_frames = 0;
        g_amcal_onset = g_amcal_quiet = g_amcal_total = 0;
        rt_kprintf("[AMCAL] RIGHT ok. return to neutral and hold still...\n");
        return;
    }

    {
        float n2_sq = dst[0] * dst[0] + dst[1] * dst[1] + dst[2] * dst[2];
        float n2 = am_sqrt_approx(n2_sq);
        if (n2 < 0.12f) {
            rt_kprintf("[AMCAL] UP candidate %.1f deg too small, keep waiting...\n",
                       (double)(n2 * 57.29578f));
            g_amcal_state = AMCAL_WAIT_STROKE;
            g_amcal_onset = g_amcal_quiet = g_amcal_total = 0;
            memset(g_amcal_sum, 0, sizeof(g_amcal_sum));
            return;
        }
        rt_kprintf("[AMCAL] UP angle=%.1f deg\n", (double)(n2 * 57.29578f));
    }
    am_basis_t basis;
    int rc = am_basis_build(g_amcal_rx, g_amcal_ry, &basis);
    if (rc != AM_BASIS_OK) {
        amcal_fail(amcal_basis_err_str(rc));
        return;
    }
    basis.roll_ref = g_amcal_roll_valid ? g_amcal_roll_ref : 0.0f;
    basis.roll_valid = g_amcal_roll_valid ? 1.0f : 0.0f;

    g_am_profiles[g_am_active_profile] = basis;
    g_am_profile_valid[g_am_active_profile] = 1;
    g_am_use_basis = MOUSE_AM_MODE_BASIS;
    g_am_roll = 0.0f;          /* 当前姿态就是新校准的零滚转参考 */
    g_am_roll_init = 1;
    g_amcal_state = AMCAL_IDLE;
    air_mouse_clear_motion_state();
    rt_kprintf("[AMCAL] OK profile %u: ex=(%.3f,%.3f,%.3f) ey=(%.3f,%.3f,%.3f)\n",
               (unsigned)g_am_active_profile,
               (double)basis.ex[0], (double)basis.ex[1], (double)basis.ex[2],
               (double)basis.ey[0], (double)basis.ey[1], (double)basis.ey[2]);
    rt_kprintf("[AMCAL] roll_ref=%s %.1f deg (g_yz=%.2f)\n",
               basis.roll_valid == 1.0f ? "grav" : "gyro-only",
               (double)(basis.roll_ref * 57.29578f),
               (double)(g_g3y * g_g3y + g_g3z * g_g3z));
    rt_kprintf("[AMCAL] mapping switched to calibrated basis; press air-mouse key to use\n");
    g_amcal_last_result = 1;
    mouse_store_save(1);
}

/* 2.0.6: 把传感器系角速度增量映射到屏幕系(与主映射 Step 3 同口径: 实时重力优先,
 * 否则校准基, 最后旧重力公式, 并应用轴系微调)。仅用于运行时零偏更新时，同步扣减
 * 静止基线 g_rest_zero，保证 ex=fx-zero 不因 bias 学习而反向漂移。 */
static void air_mouse_map_rate_to_screen(float rx, float ry, float rz,
                                         float *out_x, float *out_y)
{
    float sx = 0.0f, sy = 0.0f;
    bool mapped = false;
    if (g_g3_valid) {
        float gden2 = g_g3y * g_g3y + g_g3z * g_g3z;
        if (gden2 >= AM_ROLL_GRAV_MIN2) {
            am_basis_t gb;
            if (am_basis_auto_from_gravity(g_g3y, g_g3z, &gb) == AM_BASIS_OK) {
                am_basis_map(&gb, rx, ry, rz, &sx, &sy);
                mapped = true;
            }
        }
    }
    if (!mapped && (g_am_use_basis == MOUSE_AM_MODE_BASIS) &&
        g_am_profile_valid[g_am_active_profile]) {
        am_basis_map_roll(&g_am_profiles[g_am_active_profile], g_am_roll,
                          rx, ry, rz, &sx, &sy);
        mapped = true;
    }
    if (!mapped) {
        float gy3 = g_g3y, gz3 = g_g3z;
        float den2 = gy3 * gy3 + gz3 * gz3;
        float inv  = (den2 > 0.31f) ? inv_sqrt(den2) : 1.8f;
        float yaw   = (ry * gy3 + rz * gz3) * inv;
        float pitch = (float)MOUSE_BEAM_SGN * (rz * gy3 - ry * gz3) * inv;
        float fade  = am_gravity_fade(den2);
        sx = (float)MOUSE_ROLL_SGN_X * MOUSE_ROLL_GAIN * yaw * fade;
        sy = (float)MOUSE_ROLL_SGN_Y * MOUSE_ROLL_GAIN * pitch * fade;
    }
    if (g_am_trim_cdeg != 0) {
        const float d2r = 0.01745329252f;
        float ang = (float)g_am_trim_cdeg * 0.01f * d2r;
        float ca = cosf(ang), sa = sinf(ang);
        float tx = sx * ca + sy * sa;
        float ty = -sx * sa + sy * ca;
        sx = tx; sy = ty;
    }
    *out_x = sx;
    *out_y = sy;
}

static void imu_drdy_cb(const lsm_frame_t *frame)
{
    extern ble_hid_env_t g_hid_env;   /* 预收紧判据要用 BLE 连接状态 */
    g_imu_frames_dbg++;                      /* 1.3.77 诊断: 帧计数 */
    g_imu_last_frame_tick = rt_tick_get();   /* IMU 帧心跳: 每帧更新(08-27 看门狗用) */
    /* 鼠标故障红闪恢复(08-27): 帧流恢复(看门狗重启成功)且距判停 ≥2s 才清除,
     * 保证红闪至少可见 ~2s; 判停后若帧流未恢复, 本函数不执行, 红闪持续。 */
    if (g_mouse_err && (rt_tick_get() - g_mouse_err_since) >= rt_tick_from_millisecond(2000)) {
        g_mouse_err = 0;
        bt_multi_set_mouse_error(0);
    }
    /* ★★ 11-28 空闲态"预收紧"BLE 参数（解决"静止久了拿起来，前 1~2 秒跳变"）。
     * 原理：按激活键时才调 ble_app_conn_param_tighten()，但 **协商要 1~2 秒才生效**，
     * 这段时间链路还是空闲的 30~80ms 间隔 ⇒ 控制器把累积位移一次灌出 ⇒ 光标一跳一跳。
     * 空闲时加速度计仍以 12.5Hz 采样（只是陀螺关了），足够判断"设备被拿起/晃动"。
     * 一旦检出明显加速度偏离，就提前收紧 —— 等用户真正按键时参数往往已经生效。
     * 代价：拿动设备（不按键）也会收紧一次，2s 节流 + 空闲后自动 relax，功耗影响很小。 */
    if (g_imu_lp && g_hid_env.is_connected) {
        static uint8_t mv_cnt = 0;
        lsm_data3_t acc_mg;
        lsm_xl_to_mg(&frame->accel_raw, LSM_XL_FS_4G, &acc_mg);
        /* 合加速度与 1g 的偏差（mg）。静止时接近 0，拿起/晃动时几十~几百 mg */
        int32_t mag = (int32_t)acc_mg.x * acc_mg.x + (int32_t)acc_mg.y * acc_mg.y +
                      (int32_t)acc_mg.z * acc_mg.z;
        /* |a|^2 与 1000^2 比较：开方太慢，直接用平方判据（阈值 150mg ⇒ 约 1.32e6） */
        int32_t dev = mag - 1000000;
        if (dev < 0) dev = -dev;
        if (dev > 320000) {                  /* ≈ 150mg 偏差 */
            if (++mv_cnt >= 2) {             /* 连续 2 帧确认，滤掉偶发毛刺 */
                mv_cnt = 0;
                /* ★★★ 1.3.13 只有**按住 L1 期间**才允许"动作唤醒陀螺"。
                 * 为什么需要：按住模式下静止 4.8s 会进空闲（关陀螺省电，让休眠计时能走），
                 * 但手指还在按着 —— 抬手动一下就该继续能用，不能要求"松开重按"。
                 * 为什么限定 g_key2_hold：1.3.82 的教训是"没按键时晃一下就被激活"，
                 * 那种误触必须继续杜绝（g_key2_active 只由按键置位）。 */
                if (g_key2_hold && g_key2_active && g_imu_lp) {
                    extern void air_mouse_set_active(int active, int cold);
                    air_mouse_set_active(1, 0);
                }
                /* 1.3.82 起"没按键时靠动作自动激活"已彻底移除（用户实测：放包里晃一下就
                 * 自己发位移，光标乱跑）。加速度在这里只做两件事：
                 *   ① 空闲态预收紧 BLE 参数（见上方注释）；
                 *   ② 1.3.13 起，**按住 L1 期间**把陀螺从空闲唤醒（见上）。 */
            }
        } else {
            mv_cnt = 0;
        }
    }

    //rt_kprintf("imu_drdy_cb\n");
    lsm_data3_t gyro_mdps;
    lsm_g_to_mdps(&frame->gyro_raw, LSM_G_FS_500DPS, &gyro_mdps);

#if MOUSE_ROLL_COMP_EN
    /* 加速度 -> mg, 慢EMA提取重力方向 (滤掉挥动时的线性加速度).
     * 每帧都更新, 不论校准状态, 保证进入工作态时重力估计已收敛. */
    {
        lsm_data3_t acc_mg;
        lsm_xl_to_mg(&frame->accel_raw, LSM_XL_FS_4G, &acc_mg);
        if (!g_acc_valid) {
            g_acc_x = (float)acc_mg.x;
            g_acc_y = (float)acc_mg.y;
            g_acc_valid = true;
        } else {
            g_acc_x = g_acc_x * (1.0f - MOUSE_ACC_EMA_ALPHA) + acc_mg.x * MOUSE_ACC_EMA_ALPHA;
            g_acc_y = g_acc_y * (1.0f - MOUSE_ACC_EMA_ALPHA) + acc_mg.y * MOUSE_ACC_EMA_ALPHA;
        }
    }
#endif

    /* ---- 加速度 3D 净转角检测 (旋转 vs 静止/平移, bias 更新门控) ----
     * 陀螺差分判据有盲区: 慢速匀速旋转时单帧差分≈0, 与静止不可分 → bias 会被
     * 真实运动污染 → 光标越用越偏(游戏场景"玩久了位置慢慢偏移")。而旋转时重力
     * 方向在传感器坐标中持续偏转, 静止/平移时稳定 → 用 MOUSE_ACC_ROT_WIN 帧
     * 窗口的【净转角】分辨(叉积近似 sinθ): 旋转净转角累计超阈值, 手持微颤是
     * 高频来回(净转角≈0), 挥动线性加速度方向剧变同样判旋转(运动时本就不该更新)。
     * 每帧都更新(含 settle 期间), 保证恢复输出时门控立即可用。 */
    lsm_data3_t acc_mg3;
    lsm_xl_to_mg(&frame->accel_raw, LSM_XL_FS_4G, &acc_mg3);
    g_acc_ring[g_acc_ring_idx][0] = (int16_t)acc_mg3.x;
    g_acc_ring[g_acc_ring_idx][1] = (int16_t)acc_mg3.y;
    g_acc_ring[g_acc_ring_idx][2] = (int16_t)acc_mg3.z;
    bool acc_rotating = false;
    if (g_acc_ring_full) {
        uint8_t prev_idx = (uint8_t)((g_acc_ring_idx + 1) % MOUSE_ACC_ROT_WIN);
        float ax = (float)g_acc_ring[prev_idx][0];
        float ay = (float)g_acc_ring[prev_idx][1];
        float az = (float)g_acc_ring[prev_idx][2];
        float bx = (float)acc_mg3.x;
        float by = (float)acc_mg3.y;
        float bz = (float)acc_mg3.z;
        float cx = ay * bz - az * by;
        float cy = az * bx - ax * bz;
        float cz = ax * by - ay * bx;
        float cross2 = cx * cx + cy * cy + cz * cz;
        float dot2   = ax * bx + ay * by + az * bz;
        /* sin²θ = |a×b|²/(|a|²|b|²) = cross2/(dot²+cross2), 无需开方 */
        float sinsq  = cross2 / (dot2 * dot2 + cross2);
        acc_rotating = (sinsq > MOUSE_ACC_ROT_SINSQ);
    }
    g_acc_ring_idx = (uint8_t)((g_acc_ring_idx + 1) % MOUSE_ACC_ROT_WIN);
    if (g_acc_ring_idx == 0) g_acc_ring_full = true;

    /* ---- 3D 重力向量追踪 (09-01: 互补滤波, 根治"换角度方向乱") ----
     * ① 陀螺预测: dg/dt = -ω×g (小角近似), 设备怎么转重力方向都跟随 ——
     *    即使屏幕平面内投影幅度≈0(设备接近水平), 方向仍被持续跟踪;
     * ② 近似静止(acc_rotating 为假)时向实测重力 -acc 拉拢, 消除陀螺零漂
     *    累积与初始误差。acc_rotating(旋转/强挥动)时只预测不校正(加速度
     *    含线性分量不可信)。每帧都执行, 不受 settle/校准状态影响。 */
    {
        float a2 = (float)acc_mg3.x * acc_mg3.x + (float)acc_mg3.y * acc_mg3.y + (float)acc_mg3.z * acc_mg3.z;
        if (a2 < 1.0f) a2 = 1.0f;
        float inv = inv_sqrt(a2);
        float ux = -(float)acc_mg3.x * inv;
        float uy = -(float)acc_mg3.y * inv;
        float uz = -(float)acc_mg3.z * inv;
        float a_mag = am_sqrt_approx(a2);
        float a_dev = a_mag - 1000.0f;
        if (a_dev < 0.0f) a_dev = -a_dev;
        if (!g_g3_valid) {
            /* 12-22 修复: 不再拿第一帧(可能正好是"拿起/甩动"那一帧, 含线性加速度)
             * 直接当重力。累计 4 帧合加速度≈1g 的样本求平均再播种; 一直拿在手上动
             * 则等到冷启动 settle 结束(GYRO_SETTLE_COLD≈0.115s)退回当前帧兜底,
             * 保证 settle 结束开始输出时 g3 一定已有效, 不会拿旧/初始向量去映射。 */
            if (a_dev <= 80.0f) {
                g_g3_seed_sx += ux; g_g3_seed_sy += uy; g_g3_seed_sz += uz;
                g_g3_seed_n++;
            }
            g_g3_seed_wait++;
            if (g_g3_seed_n >= 8 || g_g3_seed_wait >= GYRO_SETTLE_COLD) {
                float sx, sy, sz;
                const char *how;
                if (g_g3_seed_n >= 8) {
                    sx = g_g3_seed_sx; sy = g_g3_seed_sy; sz = g_g3_seed_sz;
                    how = "avg";
                } else {
                    sx = ux; sy = uy; sz = uz;
                    how = "fallback";
                }
                float n3 = inv_sqrt(sx * sx + sy * sy + sz * sz);
                g_g3x = sx * n3; g_g3y = sy * n3; g_g3z = sz * n3;
                g_g3_valid = true;
                g_g3_last_tick = rt_tick_get();
                g_g3_mismatch_streak = 0;
                g_g3_resync_frames = 0;
                g_g3_reject_streak = 0;
                rt_kprintf("[G3] seed(%s n=%u wait=%u) g=(%.3f,%.3f,%.3f) a_dev=%d\n",
                           how, (unsigned)g_g3_seed_n, (unsigned)g_g3_seed_wait,
                           (double)g_g3x, (double)g_g3y, (double)g_g3z, (int)a_dev);
            }
        } else {
            /* ① 陀螺预测 (mdps -> rad/s: ×1.74532925e-5): 必须用【去偏后】角速度。
             * 12-22 修复: 用旋转前的旧分量算完整增量(原来原地逐分量更新, 后两轴
             * 用的是已更新的 x/y, 大幅转动时积分角有系统误差); dt 用实测帧间隔。 */
            if (g_imu_lp == 0 && g_bias_valid && g_gyro_settle == 0 && g_wake_gate_left == 0) {
                rt_tick_t now_t = rt_tick_get();
                float t = MOUSE_G3_DT;
                if (g_g3_last_tick != 0) {
                    rt_tick_t d = now_t - g_g3_last_tick;
                    if (d >= rt_tick_from_millisecond(4) && d <= rt_tick_from_millisecond(20))
                        t = (float)d / (float)RT_TICK_PER_SECOND;
                }
                g_g3_last_tick = now_t;
                float wx = (float)(gyro_mdps.x - g_bias_x) * 1.74532925e-5f;
                float wy = (float)(gyro_mdps.y - g_bias_y) * 1.74532925e-5f;
                float wz = (float)(gyro_mdps.z - g_bias_z) * 1.74532925e-5f;
                float ox = g_g3x, oy = g_g3y, oz = g_g3z;
                g_g3x = ox + (wz * oy - wy * oz) * t;
                g_g3y = oy + (wx * oz - wz * ox) * t;
                g_g3z = oz + (wy * ox - wx * oy) * t;
            } else {
                g_g3_last_tick = rt_tick_get();
            }
            /* ② 加速度校正(Fusion 思路):
             *    - 合加速度明显偏离 1g ⇒ 线性加速度/撞击, 不校正;
             *    - 与预测重力夹角 >12°: 运动瞬间可能是真晃动, 先拒绝; 但若已经
             *      【静止且 1g】还持续对不上 ≥24 帧(0.23s), 说明是 g3 漂了/种子旧了,
             *      进入 resync 连续吸收若干帧加速度把方向拉回(旧实现要等 1.5s 才
             *      恢复、之后 alpha=0.02 又很慢 ⇒ 方向可以错好几秒)。
             *    - 正常时: 静止 0.08, 运动中 0.00664(1/12)。 */
            /* 12-22 续: 线性加速度也会进加速度计。平放做左右平移/偏航时 acc_rotating
             * 为假、合加速度可能仍在 ±120mg 内，旧逻辑每帧 alpha=0.04 把 -acc 里的
             * 水平加速度当成重力 → g3 随加速/减速来回倾斜 → 偏航角速度漏进俯仰轴，
             * 光标路径呈 S 形/波浪。重力向量只在【陀螺确认静止】时才允许被加速度校正，
             * 运动中完全靠陀螺预测(零偏已校准，几秒内误差 <0.1°)。 */
            {
                int32_t qx = gyro_mdps.x - (g_bias_valid ? g_bias_x : 0);
                int32_t qy = gyro_mdps.y - (g_bias_valid ? g_bias_y : 0);
                int32_t qz = gyro_mdps.z - (g_bias_valid ? g_bias_z : 0);
                if (qx < 0) qx = -qx;
                if (qy < 0) qy = -qy;
                if (qz < 0) qz = -qz;
                /* 用平方和做阈值，避免逐轴误判 */
                float q2 = (float)qx * qx + (float)qy * qy + (float)qz * qz;
                if (q2 < (MOUSE_G3_QUIET_MDPS * MOUSE_G3_QUIET_MDPS)) {
                    /* 2.1.0 BUGFIX: 原来上限写死 10, 而下面 g3_still 判据是 >=16 →
                     * g3_still 永远为 false, 重力加速度校正/resync 整条路径成为死代码,
                     * g3 只能靠陀螺积分自由漂移 → 用久了/放久了方向乱掉。
                     * 现在上限与判据统一为 MOUSE_G3_STILL_FRAMES。 */
                    if (g_g3_still_cnt < MOUSE_G3_STILL_FRAMES) g_g3_still_cnt++;
                } else {
                    g_g3_still_cnt = 0;
                }
            }
            bool g3_still = (g_g3_still_cnt >= MOUSE_G3_STILL_FRAMES);
            float align = g_g3x * ux + g_g3y * uy + g_g3z * uz;
            bool bias_ready = g_bias_valid && g_bias_trusted;
            bool norm_tol = (a_dev <= (bias_ready ? MOUSE_G3_ACC_NORM_TOL_MG : 250.0f));
            bool align_ok = (align >= MOUSE_G3_ACC_REJECT_COS);
            bool acc_ok = false;
            bool recovering = false;

            if (g_g3_resync_frames > 0) {
                if (norm_tol && !acc_rotating && g3_still) {
                    acc_ok = true; recovering = true; g_g3_resync_frames--;
                } else if (g3_still) {
                    g_g3_resync_frames = 0;
                }
            }
            if (!acc_ok) {
                if (!bias_ready) {
                    acc_ok = norm_tol && g3_still;
                } else if (norm_tol && align_ok) {
                    g_g3_mismatch_streak = 0;
                    g_g3_reject_streak = 0;
                    acc_ok = true;
                } else if (norm_tol && !acc_rotating) {
                    g_g3_reject_streak = 0;
                    if (++g_g3_mismatch_streak >= 16) {
                        g_g3_mismatch_streak = 0;
                        if (g3_still) {
                            g_g3_resync_frames = 22;
                            acc_ok = true; recovering = true;
                            rt_kprintf("[G3] resync: still 1g but align=%.3f (<%.3f), pull from accel\n",
                                       (double)align, (double)MOUSE_G3_ACC_REJECT_COS);
                        }
                    }
                } else {
                    g_g3_mismatch_streak = 0;
                    if (g3_still && ++g_g3_reject_streak >= MOUSE_G3_ACC_RECOVER_FRAMES) {
                        g_g3_reject_streak = 0;
                        g_g3_resync_frames = 22;
                        acc_ok = true; recovering = true;
                    }
                }
            }
            g_dbg_g3_rej = acc_ok ? (recovering ? 2 : 0) : 1;
            if (acc_ok && g3_still) {
                float al = recovering ? MOUSE_G3_ACC_ALPHA_RECOVER
                                      : (acc_rotating ? (MOUSE_G3_ACC_ALPHA * 0.083f)
                                                      : MOUSE_G3_ACC_ALPHA);
                g_g3x = g_g3x * (1.0f - al) + ux * al;
                g_g3y = g_g3y * (1.0f - al) + uy * al;
                g_g3z = g_g3z * (1.0f - al) + uz * al;
            } else if (bias_ready && !recovering && align_ok &&
                       a_dev <= MOUSE_G3_ACC_MOTION_TOL_MG) {
                /* 运动/持续使用中的慢速校正：只在加速度模长贴近 1g 时吸收，
                 * 每帧 0.15%，防 g3 零偏积分漂移，同时不会把挥动加速度带进来。 */
                const float al = MOUSE_G3_ACC_MOTION_ALPHA;
                g_g3x = g_g3x * (1.0f - al) + ux * al;
                g_g3y = g_g3y * (1.0f - al) + uy * al;
                g_g3z = g_g3z * (1.0f - al) + uz * al;
            }
            if (!acc_rotating) {
                g_rot_streak = 0;
            } else if (++g_rot_streak > MOUSE_G3_ROT_STREAK_MAX) {
                /* ★ 连续旋转超过 ~10 秒: 现实中不可能持续转这么久,
                 * 判定 acc_rotating 卡死 → 用当前加速度硬重置重力向量。 */
                g_g3x = ux; g_g3y = uy; g_g3z = uz;
                g_rot_streak = 0;
                g_g3_mismatch_streak = 0;
                g_g3_resync_frames = 0;
                rt_kprintf("[G3] rotating flag stuck >%d frames, reseeded from accel"
                           " (was mapping-degenerate?)\n", MOUSE_G3_ROT_STREAK_MAX);
            }
            /* 归一化 (防积分/舍入漂移长度) */
            float n3 = inv_sqrt(g_g3x*g_g3x + g_g3y*g_g3y + g_g3z*g_g3z);
            g_g3x *= n3; g_g3y *= n3; g_g3z *= n3;
        }
    }

    /* ---- 摇一摇检测(09-03) ----
     * ⚠️ 必须放在下方 g_gyro_settle 判断【之前】: settle 期间本函数直接 return,
     * 而空闲态被唤醒时恰好要丢弃若干过渡帧, 若检测放在其后则唤醒过程中的摇晃
     * 全部漏检(表现: 要摇很久才触发)。详见 shake_detect 上方的设计要点 ③。 */
    shake_detect(&acc_mg3);

    /* ---- 陀螺过渡期: 上电/唤醒后 MEMS 零偏暂态, 丢弃光标相关处理直至稳定 ----
     * 上方重力EMA已在每帧更新(保证滚转补偿在恢复输出时已收敛);
     * 此处起的所有处理(去偏/静止检测/自适应/校准/死区/EMA/累积/发送)全部跳过,
     * 避免暂态尖峰被积分成光标跳变, 也避免暂态被误判"静止"而提前完成校准。
     * 倒计时归零后, 陀螺已稳定, 后续逻辑才真正开始工作。 */
    if (g_gyro_settle > 0) {
        g_gyro_settle--;
        return;
    }

    /* ---- 温唤醒静默门控 (12-22): settle 之后的陀螺残余瞬态 ----
     * 实测按下激活键不动手, txlog 仍有 4 包位移 (-4,-53)(-2,-11)(-1,-2)(0,-1) 合计
     * (-7,-67) 像素 —— 3 帧 settle 不够, 陀螺上电瞬态漏进 One Euro 被高 beta 快速
     * 放大。这里等去偏后三轴都回落到 8dps 以下并连续 2 帧 (最长 10 帧≈96ms) 才放行;
     * 门控期间直接 return: 不喂滤波器/不积分/不输出, 释放帧本身也丢弃, 下一帧从干净
     * 状态开始。 */
    if (g_wake_gate_left > 0) {
        int32_t gx = gyro_mdps.x - (g_bias_valid ? g_bias_x : 0);
        int32_t gy = gyro_mdps.y - (g_bias_valid ? g_bias_y : 0);
        int32_t gz = gyro_mdps.z - (g_bias_valid ? g_bias_z : 0);
        int32_t ax = gx < 0 ? -gx : gx;
        int32_t ay = gy < 0 ? -gy : gy;
        int32_t az = gz < 0 ? -gz : gz;
        g_wake_gate_left--;
        bool frame_quiet = (ax < WAKE_QUIET_MDPS && ay < WAKE_QUIET_MDPS && az < WAKE_QUIET_MDPS);
        if (frame_quiet) {
            bool accept = true;
            if (g_wake_quiet_cnt > 0) {
                int32_t mnx = gx < g_wake_min_x ? gx : g_wake_min_x;
                int32_t mny = gy < g_wake_min_y ? gy : g_wake_min_y;
                int32_t mnz = gz < g_wake_min_z ? gz : g_wake_min_z;
                int32_t mxx = gx > g_wake_max_x ? gx : g_wake_max_x;
                int32_t mxy = gy > g_wake_max_y ? gy : g_wake_max_y;
                int32_t mxz = gz > g_wake_max_z ? gz : g_wake_max_z;
                if (mxx - mnx > WAKE_QUIET_SPAN_MDPS ||
                    mxy - mny > WAKE_QUIET_SPAN_MDPS ||
                    mxz - mnz > WAKE_QUIET_SPAN_MDPS) {
                    accept = false;
                }
            }
            if (accept) {
                if (g_wake_quiet_cnt == 0) {
                    g_wake_min_x = g_wake_max_x = gx;
                    g_wake_min_y = g_wake_max_y = gy;
                    g_wake_min_z = g_wake_max_z = gz;
                } else {
                    if (gx < g_wake_min_x) g_wake_min_x = gx;
                    if (gx > g_wake_max_x) g_wake_max_x = gx;
                    if (gy < g_wake_min_y) g_wake_min_y = gy;
                    if (gy > g_wake_max_y) g_wake_max_y = gy;
                    if (gz < g_wake_min_z) g_wake_min_z = gz;
                    if (gz > g_wake_max_z) g_wake_max_z = gz;
                }
                uint8_t wi = g_wake_quiet_cnt;
                if (wi < WAKE_QUIET_FRAMES) {
                    g_wake_ring_x[wi] = gx;
                    g_wake_ring_y[wi] = gy;
                    g_wake_ring_z[wi] = gz;
                    g_wake_quiet_cnt++;
                }
            } else {
                /* 瞬态跳变：以当前帧重新起算稳定候选窗 */
                g_wake_quiet_cnt = 1;
                g_wake_min_x = g_wake_max_x = gx;
                g_wake_min_y = g_wake_max_y = gy;
                g_wake_min_z = g_wake_max_z = gz;
                g_wake_ring_x[0] = gx;
                g_wake_ring_y[0] = gy;
                g_wake_ring_z[0] = gz;
            }
        } else {
            g_wake_quiet_cnt = 0;
        }
        bool wake_quiet = (g_wake_quiet_cnt >= WAKE_QUIET_FRAMES);
        /* 2.0.6: 超时时若去偏后仍有轴 >4dps（上电瞬态未消），延长等待而不是放行；
         * 最多延长 WAKE_GATE_EXTEND_MAX 次。 */
        if (!wake_quiet && g_wake_gate_left == 0 &&
            (ax > WAKE_TIMEOUT_MDPS || ay > WAKE_TIMEOUT_MDPS || az > WAKE_TIMEOUT_MDPS) &&
            g_wake_extend_cnt < WAKE_GATE_EXTEND_MAX) {
            g_wake_extend_cnt++;
            g_wake_gate_left = WAKE_GATE_EXTEND_FRAMES;
            rt_kprintf("[AirMouse] wake gate extend %u/%u: raw=(%d,%d,%d) bias=(%d,%d,%d) left=%u\n",
                       (unsigned)g_wake_extend_cnt, (unsigned)WAKE_GATE_EXTEND_MAX,
                       (int)gyro_mdps.x, (int)gyro_mdps.y, (int)gyro_mdps.z,
                       (int)g_bias_x, (int)g_bias_y, (int)g_bias_z,
                       (unsigned)g_wake_gate_left);
            return;
        }
        if (wake_quiet || g_wake_gate_left == 0) {
            int32_t avg_x = 0, avg_y = 0, avg_z = 0;
            if (wake_quiet) {
                for (uint8_t i = 0; i < WAKE_QUIET_FRAMES; i++) {
                    avg_x += g_wake_ring_x[i];
                    avg_y += g_wake_ring_y[i];
                    avg_z += g_wake_ring_z[i];
                }
                avg_x /= WAKE_QUIET_FRAMES;
                avg_y /= WAKE_QUIET_FRAMES;
                avg_z /= WAKE_QUIET_FRAMES;
            }
            rt_kprintf("[AirMouse] wake gate %s: quiet=%u left=%u raw=(%d,%d,%d) bias=(%d,%d,%d) avg=(%d,%d,%d)\n",
                       wake_quiet ? "quiet" : "timeout",
                       (unsigned)g_wake_quiet_cnt, (unsigned)g_wake_gate_left,
                       (int)gyro_mdps.x, (int)gyro_mdps.y, (int)gyro_mdps.z,
                       (int)g_bias_x, (int)g_bias_y, (int)g_bias_z,
                       (int)avg_x, (int)avg_y, (int)avg_z);
            if (!wake_quiet) {
                /* 延长后仍带着大瞬态：丢弃本帧并重置输出级滤波/基线，别让尖峰进 One Euro */
                air_mouse_filter_reset();
                g_pending_dx = 0.0f; g_pending_dy = 0.0f;
            } else if (g_bias_valid) {
                /* 2.0.9 自适应: 用【本机】静默门控帧的去偏残余做初始基线。
                 * 2.1.2: 用连续 12 帧稳定残余的均值(而不是单帧)，避开唤醒瞬态污染。 */
                float sx0 = 0.0f, sy0 = 0.0f;
                air_mouse_map_rate_to_screen((float)avg_x, (float)avg_y, (float)avg_z,
                                             &sx0, &sy0);
                /* 2.0.1: 不再用 5000mdps 固定上限拒绝基线。
                 * 实测平放设备去偏残余 screen=(4450,2460) 约 5.1dps（刚过 5000），
                 * 被拒后 zero=(0,0) → REST 永远进不去且 bias 无法学习，按着不动持续漂 ~120px/s。
                 * 唤醒门控已保证三轴 <8dps 且 12 帧极差 <=600mdps，静默窗内的残差就是
                 * 本机当前零偏；无论 0.1dps 还是 5dps 都应直接锚定为本机基线。 */
                g_rest_zero_x = sx0; g_rest_zero_y = sy0;
                g_rest_zero_valid = 1;
                g_rest_slow_x = sx0; g_rest_slow_y = sy0;
                g_rest_slow_valid = 1;
                g_rest_lag_x = sx0; g_rest_lag_y = sy0;
                g_rest_lag_valid = 1;
                g_rest_boot_cnt = 0;
                rt_kprintf("[REST] wake seed zero=(%d,%d) avg=(%d,%d,%d)\n",
                           (int)sx0, (int)sy0, (int)avg_x, (int)avg_y, (int)avg_z);
                /* 2.1.0: 放久/空闲期间设备姿态可能已变（比如放包里换了朝向），
                 * 激活静默窗内若 1g 加速度与当前 g3 夹角 >12°，直接以实测重力重锚 g3，
                 * 避免沿用旧姿态把方向映射转歪。静默窗已确认陀螺连续安静，可信。 */
                {
                    float a2 = (float)acc_mg3.x * acc_mg3.x +
                               (float)acc_mg3.y * acc_mg3.y +
                               (float)acc_mg3.z * acc_mg3.z;
                    if (a2 < 100.0f) a2 = 100.0f;
                    float inv = inv_sqrt(a2);
                    float ux = -(float)acc_mg3.x * inv;
                    float uy = -(float)acc_mg3.y * inv;
                    float uz = -(float)acc_mg3.z * inv;
                    float a_mag = am_sqrt_approx(a2);
                    float a_dev = a_mag - 1000.0f;
                    if (a_dev < 0.0f) a_dev = -a_dev;
                    float align = g_g3x * ux + g_g3y * uy + g_g3z * uz;
                    if (a_dev <= 80.0f && (!g_g3_valid || align < MOUSE_G3_ACC_REJECT_COS)) {
                        rt_kprintf("[G3] resync at wake: align=%.3f a_dev=%d -> snap to accel\n",
                                   (double)align, (int)a_dev);
                        g_g3x = ux; g_g3y = uy; g_g3z = uz;
                        g_g3_valid = true;
                        g_g3_last_tick = rt_tick_get();
                        g_g3_mismatch_streak = 0;
                        g_g3_reject_streak = 0;
                        g_g3_resync_frames = 0;
                        g_g3_still_cnt = 0;
                    }
                }
            }
            g_wake_gate_left = 0;
            g_wake_quiet_cnt = 0;
        }
        return;
    }

    /* 姿态基校准期间独占 IMU 帧: 不进入旧校准/不输出光标, 防止采样被干扰。 */
    if (g_amcal_state != AMCAL_IDLE) {
        amcal_process(&gyro_mdps);
        return;
    }

    /* ★★★ 11-12 激活即归零：settle 结束后连采 N 帧，直接定 bias。
     * 这一段在"去偏/死区/积分"之前 return，所以采样帧不会输出任何位移。 */
    /* ★★★ 11-12 自适应"激活即归零"
     * 固定窗口的问题：陀螺上电后有一段热瞬态（实测这台设备 0.3s 处仍有 700+ mdps 的
     * 逐帧噪声），固定 10 帧常常采到"正在动"⇒ `bias capture skipped` ⇒ 用回旧 bias
     * ⇒ 激活后又飘一小段。
     * 改成【滑动窗口 + 稳定性判据】：
     *   ① 每帧把 raw 推进 24 帧的环形窗；
     *   ② 窗内极差 < 300 mdps 即认为"这 24 帧是稳的"，立刻取窗均值定 bias 并结束
     *      —— 设备安静时 ~230ms 就能结束，按键基本无感；
     *   ③ 最长等 80 帧(≈0.77s)：仍然不稳就放弃(保留旧 bias)，交给运行时收敛；
     *   ④ 期间 `return`，不输出位移（否则会把瞬态当移动发出去）。
     * 这样"安静就快、嘈杂就等"，比固定窗口稳，也比固定窗口快。 */
    /* 2.0.6: 未激活(松手后/空闲前)且陀螺在线：每 ~0.31s 重试一轮严格静止零偏窗，
     * 采到即更新并写 flash（旧逻辑松手只采一次，失败静默丢弃，坏设备 bias 永远陈旧）。 */
    if (g_bias_cap_left == 0 && g_bias_valid && g_imu_lp == 0 && !g_key2_active &&
        g_gyro_settle == 0 && g_wake_gate_left == 0) {
        if (++g_bias_retry_cnt >= MOUSE_BIAS_RETRY_FRAMES) {
            g_bias_retry_cnt = 0;
            g_bias_cap_left = MOUSE_BIAS_CAP_MAX_FRAMES;
            g_bias_cap_idx = 0;
            g_bias_cap_n = 0;
        }
    } else {
        g_bias_retry_cnt = 0;
    }

    if (g_bias_cap_left > 0) {
        g_bias_cap_left--;
        g_bias_cap_ring[g_bias_cap_idx][0] = gyro_mdps.x;
        g_bias_cap_ring[g_bias_cap_idx][1] = gyro_mdps.y;
        g_bias_cap_ring[g_bias_cap_idx][2] = gyro_mdps.z;
        g_bias_cap_idx = (uint16_t)((g_bias_cap_idx + 1) % MOUSE_BIAS_CAP_WINDOW);
        if (g_bias_cap_n < MOUSE_BIAS_CAP_WINDOW) g_bias_cap_n++;

        int fill_done = (g_bias_cap_n >= MOUSE_BIAS_CAP_WINDOW);
        int last_chance = (g_bias_cap_left == 0);

        if (fill_done || last_chance) {
            int32_t lo[3], hi[3];
            int64_t sum[3] = {0, 0, 0};
            for (int i = 0; i < 3; i++) { lo[i] = 0x7FFFFFFF; hi[i] = -0x7FFFFFFF; }
            for (uint16_t i = 0; i < g_bias_cap_n; i++) {
                for (int j = 0; j < 3; j++) {
                    int32_t v = g_bias_cap_ring[i][j];
                    if (v < lo[j]) lo[j] = v;
                    if (v > hi[j]) hi[j] = v;
                    sum[j] += v;
                }
            }
            int32_t span_x = hi[0] - lo[0];
            int32_t span_y = hi[1] - lo[1];
            int32_t span_z = hi[2] - lo[2];
            /* 三轴都必须稳定: 映射/校准基都依赖 rate_z, 纯偏航若只检查 x/y 会被
             * 当成静止写进 bias_z, 松手后反向漂移。 */
            int ok = (span_x < MOUSE_BIAS_CAP_OK_SPREAD) &&
                     (span_y < MOUSE_BIAS_CAP_OK_SPREAD) &&
                     (span_z < MOUSE_BIAS_CAP_OK_SPREAD);

            /* 已有可用 bias 时只接受严格稳定(极差<300)的窗口：旧代码把 last_chance 的
             * 宽松兜底(span<800)也用在已有 bias 上，匀速移动时帧间极差很小，会把运动
             * 均值写进 bias，随后一停就反向/斜向漂。宽松兜底只留给“完全无 bias”的
             * 首次启动，避免带着 bias=0 裸奔。 */
            int32_t mean_x = (int32_t)(sum[0] / g_bias_cap_n);
            int32_t mean_y = (int32_t)(sum[1] / g_bias_cap_n);
            int32_t mean_z = (int32_t)(sum[2] / g_bias_cap_n);
            int delta_ok = 1;
            if (g_bias_valid) {
                int32_t dxm = mean_x - g_bias_x; if (dxm < 0) dxm = -dxm;
                int32_t dym = mean_y - g_bias_y; if (dym < 0) dym = -dym;
                int32_t dzm = mean_z - g_bias_z; if (dzm < 0) dzm = -dzm;
                int32_t lim = g_bias_need_recap ? MOUSE_BIAS_CAP_DELTA_RECAP
                                                : MOUSE_BIAS_CAP_DELTA_NORMAL;
                delta_ok = (dxm <= lim && dym <= lim && dzm <= lim);
            }
            bool accept_ok = (ok && delta_ok) ||
                             (!g_bias_valid && last_chance &&
                              span_x < 800 && span_y < 800 && span_z < 800);
            if (accept_ok) {
                bool was_recap = g_bias_need_recap;
                bool changed = (mean_x != g_bias_x || mean_y != g_bias_y || mean_z != g_bias_z);
                g_bias_x = mean_x;
                g_bias_y = mean_y;
                g_bias_z = mean_z;
                g_bias_trusted = 1;
                g_bias_valid = 1;
                g_bias_stale = 0;
                g_bias_need_recap = 0;
                g_bias_cap_left = 0;
                g_bias_retry_cnt = 0;
                if (was_recap || changed) {
                    rt_kprintf("[AirMouse] bias %s (%d,%d,%d) mdps\n",
                               was_recap ? "re-captured" : "refined",
                               (int)g_bias_x, (int)g_bias_y, (int)g_bias_z);
                }
                if (was_recap) mouse_store_save(1);  /* 强制写入 ODR 标记，避免下次重复重采 */
                else mouse_bias_save();              /* 变化够大(>150mdps)才写 flash，避免磨页 */
            } else if (last_chance && !g_bias_valid) {
                /* ★★★ 11-14 关键修复（新板/新芯片"有时一激活就往左上飘"）：
                 * 没有 bias 时若采样失败就放行，输出用的是 bias=0 ⇒ 三轴零漂
                 * （尤其 z）全部灌进去 ⇒ 固定方向的斜向漂移（实测就是左上）。
                 * 而"有没有 bias"取决于按下那 0.25 秒手稳不稳 ⇒ 时好时坏。
                 * ⇒ 没有 bias 就**不许输出**：重新开始一轮采样，最多重试
                 * MOUSE_BIAS_CAP_RETRY 次（≈2 秒）。宁可按下去等两秒，
                 * 也不能拿 bias=0 去驱动光标。
                 * 有 bias 的情况仍走下面的"跳过"分支（沿用旧值，不阻塞）。 */
                static uint8_t cap_retry = 0;
                if (cap_retry < MOUSE_BIAS_CAP_RETRY) {
                    cap_retry++;
                    g_bias_cap_left = MOUSE_BIAS_CAP_MAX_FRAMES;
                    g_bias_cap_idx = 0;
                    g_bias_cap_n = 0;
                    rt_kprintf("[AirMouse] no bias yet, retry capture %d/%d\n",
                               (int)cap_retry, MOUSE_BIAS_CAP_RETRY);
                } else {
                    cap_retry = 0;
                    g_bias_cap_left = 0;
                    rt_kprintf("[AirMouse] bias capture FAILED, run with bias=0 (expect drift)\n");
                }
            } else if (last_chance) {
                g_bias_cap_left = 0;
                /* ODR 标记缺失/旧 ODR 且尚未激活输出时：静默重试，直到在连接后
                 * 的静止窗口里采到 208Hz 零偏（切 BLE 模式/重启后常见：连接瞬间
                 * 手在动，上一轮采样没通过；若等用户按激活才重采，按下就动又会
                 * 失败，于是整场沿用旧 ODR 零偏 → 固定左上/斜向漂）。 */
                if (g_bias_need_recap && g_bias_valid && !g_key2_active) {
                    g_bias_cap_left = MOUSE_BIAS_CAP_MAX_FRAMES;
                    g_bias_cap_idx = 0;
                    g_bias_cap_n = 0;
                }
                /* 1.3.3 发版: 采集失败不再打印 */
            }
        }
        return;   /* 采样期间不输出位移 */
    }

    /* ---- 帧间差分 + EMA 平滑（校准层与运行时共用） ----
     * 单帧差分对手持微颤敏感(腕抖单帧差分常>800mdps), 用约2.5帧窗口EMA平滑:
     * 手抖高频来回分量大幅衰减, 真·慢速单向移动仍保留 → 静止判定对手持鲁棒。
     * settle 期间跳过(差分基准由 gyro_start_settle 重置, 恢复后重新积累)。 */
    int32_t diff_x = 0, diff_y = 0, diff_z = 0;
    if (g_last_gyro_valid) {
        diff_x = gyro_mdps.x - g_last_gyro_x;
        diff_y = gyro_mdps.y - g_last_gyro_y;
        diff_z = gyro_mdps.z - g_last_gyro_z;
        if (diff_x < 0) diff_x = -diff_x;
        if (diff_y < 0) diff_y = -diff_y;
        if (diff_z < 0) diff_z = -diff_z;
    }
    g_last_gyro_x = gyro_mdps.x;
    g_last_gyro_y = gyro_mdps.y;
    g_last_gyro_z = gyro_mdps.z;
    g_last_gyro_valid = true;
    g_sdiff_x = (int32_t)((g_sdiff_x * (5 - MOUSE_SDIFF_EMA_NUM) + diff_x * MOUSE_SDIFF_EMA_NUM) / 5);
    g_sdiff_y = (int32_t)((g_sdiff_y * (5 - MOUSE_SDIFF_EMA_NUM) + diff_y * MOUSE_SDIFF_EMA_NUM) / 5);
    g_sdiff_z = (int32_t)((g_sdiff_z * (5 - MOUSE_SDIFF_EMA_NUM) + diff_z * MOUSE_SDIFF_EMA_NUM) / 5);

    /* ---- 校准状态机 (三层校准之第2层: 连接时静止检测再采样) ----
     * CALIB_IDLE:       BLE未连接, 不输出
     * CALIB_WAIT_STILL: BLE已连接, 等设备静止 (平滑差分<阈值持续N帧)
     * CALIB_SAMPLING:   静止确认后采样, 中途运动则丢弃重来
     * CALIB_DONE:       完成, 输出 + 运行时自适应(第3层)
     *
     * 静止检测用【平滑帧间差分】(g_sdiff): |gyro[n] - gyro[n-1]| EMA 平滑
     * 不受零漂影响 — 即使零漂2000mdps, 静止时相邻帧差分≈0; EMA 平滑使手持微颤
     * (单帧差分常>800) 也能通过静止判定 → 手持时校准也能完成, 避免 bias=0 吃
     * 出厂零偏(±2000+ mdps)导致恒定慢漂。另叠加加速度净转角门控(!acc_rotating):
     * 慢速旋转时陀螺差分≈0 会被误判静止, 旋转中采样会把真实运动写进 bias。 */
    /* ★★★ 11-13: 解决"第一次激活要等一会儿才能动"。
     * 原来只要校准没完成(CALIB_DONE)，这里直接 return —— 完全不输出光标。
     * 而校准要先等设备静止(20 帧)才开始采样，等不到就干等 5 秒超时。
     * 用户拿起设备按激活键时手往往在动 ⇒ 最长要等 5 秒才能动鼠标。
     * 现在：只要**手上已经有可用 bias**（激活采样或上次会话留下的），就不再拦，
     * 直接放行让光标立即响应；零偏的后续微调交给运行时收敛。 */
    if (g_calib_state != CALIB_DONE && g_bias_valid && g_key2_active)
        g_calib_state = CALIB_DONE;      /* 跳过阻塞，用现有 bias 直接工作 */

    if (g_calib_state != CALIB_DONE) {
        /* ★ 12-23: 等待静止超时改为“进入 WAIT_STILL/SAMPLING 后的绝对帧数”。
         * 旧实现只在 raw_still==false 的帧才 ++timeout：手持极轻微抖动时会出现
         * “静止 40 帧 → 进入 SAMPLING → 采到几十帧又被微动打断 → 回 WAIT_STILL”，
         * 每个循环只推进 1 帧超时，520 帧可能要上百秒才到，表现就是开机拿在手上
         * 很久都不能动。现在从连接/开始校准起约 2.5s（208Hz×520）必定兜底放行。 */
        if ((g_calib_state == CALIB_WAIT_STILL || g_calib_state == CALIB_SAMPLING) &&
            ++g_wait_still_timeout >= MOUSE_CALIB_TIMEOUT_FRAMES) {
            g_calib_state = CALIB_DONE;
            g_calib_idx = 0;
            if (g_bias_valid) {
                rt_kprintf("[AirMouse] calib TIMEOUT, keep old bias (%d,%d,%d) mdps\n",
                           (int)g_bias_x, (int)g_bias_y, (int)g_bias_z);
            } else {
                g_bias_x = 0; g_bias_y = 0; g_bias_z = 0;
                rt_kprintf("[AirMouse] calib TIMEOUT, bias=0 (runtime adapt will fix)\n");
            }
            return;
        }
        bool raw_still = g_last_gyro_valid && !acc_rotating &&
                         (g_sdiff_x < MOUSE_CALIB_DIFF_THRESH) &&
                         (g_sdiff_y < MOUSE_CALIB_DIFF_THRESH) &&
                         (g_sdiff_z < MOUSE_CALIB_DIFF_THRESH);

        if (g_calib_state == CALIB_WAIT_STILL) {
            if (raw_still) {
                g_wait_still_cnt++;
                if (g_wait_still_cnt >= MOUSE_CALIB_WAIT_STILL) {
                    /* 连续静止确认, 开始采样 */
                    g_calib_state = CALIB_SAMPLING;
                    g_calib_idx = 0;
                }
            } else {
                g_wait_still_cnt = 0;   /* 检测到运动, 重新等 */
                /* 超时兜底在上方统一按绝对帧数计数，不再只在非静止帧累加。 */
            }
            return;
        }

        if (g_calib_state == CALIB_SAMPLING) {
            /* 采样中途检测到运动 → 丢弃, 回等待状态 */
            if (!raw_still) {
                g_calib_state = CALIB_WAIT_STILL;
                g_wait_still_cnt = 0;
                g_calib_idx = 0;
                return;
            }
            if (g_calib_idx < MOUSE_CALIB_FRAMES) {
                g_calib_buf_x[g_calib_idx] = gyro_mdps.x;
                g_calib_buf_y[g_calib_idx] = gyro_mdps.y;
                g_calib_buf_z[g_calib_idx] = gyro_mdps.z;
                g_calib_idx++;
                if (g_calib_idx == MOUSE_CALIB_FRAMES) {
                    /* 排序后取中间50%做均值, 抑制残余抖动 */
                    qsort(g_calib_buf_x, MOUSE_CALIB_FRAMES, sizeof(int32_t), cmp_int32);
                    qsort(g_calib_buf_y, MOUSE_CALIB_FRAMES, sizeof(int32_t), cmp_int32);
                    qsort(g_calib_buf_z, MOUSE_CALIB_FRAMES, sizeof(int32_t), cmp_int32);
                    int32_t sum_x = 0, sum_y = 0, sum_z = 0;
                    int start = MOUSE_CALIB_FRAMES / 4;
                    int end   = MOUSE_CALIB_FRAMES * 3 / 4;
                    for (int i = start; i < end; i++) {
                        sum_x += g_calib_buf_x[i];
                        sum_y += g_calib_buf_y[i];
                        sum_z += g_calib_buf_z[i];
                    }
                    int cnt = end - start;
                    g_bias_x = sum_x / cnt;
                    g_bias_y = sum_y / cnt;
                    g_bias_z = sum_z / cnt;   /* ★ 11-12: z 也校准(见 g_calib_buf_z 说明) */
                    g_bias_trusted = 1;       /* 刚校准完, 与当前零漂吻合 */
                    g_bias_valid = 1;         /* 校准完成: bias 有效, 下次重连直接沿用 */
                    g_calib_state = CALIB_DONE;
                    rt_kprintf("[AirMouse] calib done bias=(%d,%d,%d) mdps  grav=(%d,%d) mg\n",
                               (int)g_bias_x, (int)g_bias_y, (int)g_bias_z,
                               (int)g_acc_x, (int)g_acc_y);
                    mouse_bias_save();   /* 变化够大才写 flash */
                }
            }
            return;   /* 校准期间不输出 */
        }

        /* CALIB_IDLE: BLE未连接, 不输出 */
        return;
    }

    /* ---- Step 1: 去偏置 ---- */
    int32_t rate_x = gyro_mdps.x - g_bias_x;   /* mdps */
    int32_t rate_y = gyro_mdps.y - g_bias_y;

    /* ★ 11-12 静止测试(stilltest 命令): 强制保持陀螺开启并统计 raw 的极差。
     * 作用是把"到底是传感器不稳还是算法跟不上"这件事一次性量出来：
     *   放在桌上不动 10s，看 span(最大-最小)：
     *     span < 100  ⇒ 传感器正常，问题在算法
     *     span > 500  ⇒ 传感器/供电有问题，固件再怎么调都追不上
     * ⚠️ 平时设备静止 ~5s 就会进 IDLE 关陀螺，数据冻结，根本测不出来 ⇒ 需要这个命令。 */
    if (g_stilltest_frames > 0) {
        g_stilltest_frames--;
        int32_t v[3] = { gyro_mdps.x, gyro_mdps.y, gyro_mdps.z };
        for (int i = 0; i < 3; i++) {
            if (v[i] < g_still_min[i]) g_still_min[i] = v[i];
            if (v[i] > g_still_max[i]) g_still_max[i] = v[i];
            g_still_sum[i] += v[i];
        }
        g_still_n++;
        if (g_stilltest_frames == 0) {
            uint32_t n = g_still_n ? g_still_n : 1;
            rt_kprintf("[STILL] done: n=%u\n", (unsigned)n);
            for (int i = 0; i < 3; i++) {
                rt_kprintf("[STILL] %c: min=%d max=%d span=%d mean=%d mdps\n",
                           'x' + i, (int)g_still_min[i], (int)g_still_max[i],
                           (int)(g_still_max[i] - g_still_min[i]),
                           (int)(g_still_sum[i] / (int32_t)n));
            }
            rt_kprintf("[STILL] span<100 正常 / >500 判定传感器或供电异常\n");
        }
    }

    /* ★ 11-12 漂移诊断: 每 2s 打一次原始零漂/bias/去偏残差/静止判据，
     * 用来定位"光标一直往一个方向飘"到底卡在哪个门控上：
     *   raw   —— 陀螺原始读数（静止时这就是零漂本身）
     *   bias  —— 当前减掉的偏置
     *   rate  —— 去偏后的残差，>MOUSE_DZ_EXIT(450) 就会继续积分出位移
     *   sdiff —— 平滑帧间差分，>MOUSE_STILL_DIFF_THRESH(800) 则判为"非静止"，不收敛
     *   rot   —— 加速度净转角判据，1 时冻结 bias（旋转中不吸收）
     *   cnt   —— 连续静止帧计数，需 >= MOUSE_STILL_FRAMES(10) 才开始收敛
     *   v     —— g_bias_valid（0 表示还在用宽门限 2500 追） */
    {
        static rt_tick_t dbg_last = 0;
        rt_tick_t dbg_now = rt_tick_get();
        if (g_mouse_dbg &&
            (dbg_last == 0 || (dbg_now - dbg_last) > rt_tick_from_millisecond(2000))) {
            dbg_last = dbg_now;
            /* 2.1.1: 每 2s 诊断周期读一次 IMU 温度，用来核对漂移是否随温度变化 */
            {
                extern int lsm_read_temp(int32_t *temp_cdeg);
                int32_t tc = 0;
                if (lsm_read_temp(&tc) == 0) g_imu_temp_cdeg = tc;
            }
            rt_kprintf("[DRIFT] z: raw=%d bias=%d rate=%d\n",
                       (int)gyro_mdps.z, (int)g_bias_z, (int)(gyro_mdps.z - g_bias_z));
            rt_kprintf("[DRIFT] raw=(%d,%d) bias=(%d,%d) rate=(%d,%d) "
                       "sdiff=(%d,%d,%d) rot=%d cnt=%d steady=%d v=%d t=%d T=%d.%02dC\n",
                       (int)gyro_mdps.x, (int)gyro_mdps.y,
                       (int)g_bias_x, (int)g_bias_y,
                       (int)rate_x, (int)rate_y,
                       (int)g_sdiff_x, (int)g_sdiff_y, (int)g_sdiff_z,
                       acc_rotating ? 1 : 0, (int)g_still_cnt, (int)g_steady_cnt,
                       g_bias_valid ? 1 : 0, g_bias_trusted ? 1 : 0,
                       (int)(g_imu_temp_cdeg / 100), (int)(g_imu_temp_cdeg % 100));
        }
    }

    /* 2.0.9 自适应: 不再按固定残差上限(450mdps)卡 bias 学习——不同设备零偏/温漂残差
     * 可达 1~2dps，固定上限会让这类设备永远学不到 bias。改由 REST 状态机保证静止
     * （REST 冻结 + 持续 ≥120 帧≈0.58s 后才慢调），零漂大小由 REST 基线跟踪吸收。 */
    int32_t rate_z_chk = gyro_mdps.z - g_bias_z;
    bool bias_still = (g_imu_lp == 0 && !acc_rotating && g_rest_active);
    if (bias_still) {
        if (g_still_cnt < 255) g_still_cnt++;
        if (g_still_cnt >= MOUSE_STILL_FRAMES) {
            /* 2027-01: 两层保护：
             * ① slow/lag 尚未收敛(手腕慢沉/尾量还在变)时不学零偏，避免把过渡期运动学进 bias；
             * ② 单帧步长上限 clamp(4+0.05*noise, 6..40) mdps：噪声大/残差大的设备
             *    不会一帧就把 bias 改写几十上百 mdps；低噪声设备与原 alpha=0.01 一致。 */
            float ldx = g_rest_slow_x - g_rest_lag_x;
            float ldy = g_rest_slow_y - g_rest_lag_y;
            float lag_lim = MOUSE_BIAS_LAG_K * g_rest_noise + MOUSE_BIAS_LAG_B;
            if (ldx * ldx + ldy * ldy <= lag_lim * lag_lim) {
                const float a = MOUSE_BIAS_TRACK_ALPHA_STILL;
                float step_f = 4.0f + MOUSE_BIAS_STEP_NOISE_K * g_rest_noise;
                if (step_f < (float)MOUSE_BIAS_STEP_MIN) step_f = (float)MOUSE_BIAS_STEP_MIN;
                if (step_f > (float)MOUSE_BIAS_STEP_MAX) step_f = (float)MOUSE_BIAS_STEP_MAX;
                int32_t step_lim = (int32_t)step_f;
                int32_t old_bx = g_bias_x, old_by = g_bias_y, old_bz = g_bias_z;
                int32_t new_bx = (int32_t)(g_bias_x * (1.0f - a) + gyro_mdps.x * a);
                int32_t new_by = (int32_t)(g_bias_y * (1.0f - a) + gyro_mdps.y * a);
                int32_t new_bz = (int32_t)(g_bias_z * (1.0f - a) + gyro_mdps.z * a);
                int32_t d;
                d = new_bx - old_bx; if (d > step_lim) new_bx = old_bx + step_lim; else if (d < -step_lim) new_bx = old_bx - step_lim;
                d = new_by - old_by; if (d > step_lim) new_by = old_by + step_lim; else if (d < -step_lim) new_by = old_by - step_lim;
                d = new_bz - old_bz; if (d > step_lim) new_bz = old_bz + step_lim; else if (d < -step_lim) new_bz = old_bz - step_lim;
                g_bias_x = new_bx; g_bias_y = new_by; g_bias_z = new_bz;
                g_bias_trusted = 1;
                g_bias_valid = 1;
                g_bias_stale = 0;
                /* 2.0.6: bias 吸收量 Δb 会让映射后的滤波输出下降 map(Δb)；
                 * 若已建立静止基线，同步把基线扣掉同样的屏幕系增量，保持 ex=fx-zero 不变，
                 * 否则吸收残差后光标反而会被基线反推着漂（或触发死区又冻住学习）。 */
                if (g_rest_zero_valid && (new_bx != old_bx || new_by != old_by || new_bz != old_bz)) {
                    float dsx = 0.0f, dsy = 0.0f;
                    air_mouse_map_rate_to_screen((float)(new_bx - old_bx),
                                                 (float)(new_by - old_by),
                                                 (float)(new_bz - old_bz), &dsx, &dsy);
                    g_rest_zero_x -= dsx;
                    g_rest_zero_y -= dsy;
                }
            }
        }
    } else {
        /* 2027-01: 恢复原逻辑——任何非静止帧立刻清零 g_still_cnt，bias 学习必须
         * 连续 120 帧 REST 静止。2.0.15 的「快速衰减」会让 cnt 在 REST 短暂中断后
         * 仍保持 ≥120，下一次 REST 一建立就立刻学 bias，慢移/转动被当成零偏吸收
         * （实测把 bias_z 拉到 -1417 造成 2.8dps 残差恒漂），必须严格受限。 */
        g_still_cnt = 0;
    }
    /* 旧诊断字段保留, 固定为 0 (mdbg 日志格式不变) */
    g_dz_still_cnt = 0;
    g_steady_cnt = 0;

    /* ---- 空闲/活跃状态机 (连接态空闲低功耗 A/C/B) ----
     * 校准完成(CALIB_DONE)后才允许进入空闲; 校准期间强制活跃(陀螺仪需在线). */
    if (g_calib_state == CALIB_DONE) {
        if (g_imu_lp) {
            /* 空闲态: 加速度偏离静止基线(拿起/移动)则唤醒到活跃.
             * 仅当空中鼠标开启时才值得唤醒陀螺仪; 关闭时保持空闲省电. */
            if (g_key2_active) {
                int32_t dx = (int32_t)g_acc_x - g_idle_acc_base_x;
                int32_t dy = (int32_t)g_acc_y - g_idle_acc_base_y;
                if (dx * dx + dy * dy > IDLE_ACC_MOTION_MG * IDLE_ACC_MOTION_MG)
                    air_mouse_set_active(1, 0);
            }
        } else {
            /* 活跃态: 连续静止累计到阈值则进入空闲。
             * ⚠️ 静止判定用【去偏后角速度】(idle_still)，不能用帧间差分(is_still)：
             * 匀速移动时差分≈0 会被误判"静止"→ 移动中 ~1s 误入空闲、陀螺关闭，
             * 而空闲唤醒只对姿态变化(加速度偏离基线)敏感，匀速平移加速度不变
             * 唤不醒 → "移动着移动着就不能移动了"。rate 判定下匀速移动 rate 大，
             * 不会误判；bias 残差大的静止暂时不省电，残差被 Step2 吸收(约1s)后
             * 自然可进空闲。 */
            bool idle_still = (rate_x > -MOUSE_STILL_THRESH && rate_x < MOUSE_STILL_THRESH) &&
                              (rate_y > -MOUSE_STILL_THRESH && rate_y < MOUSE_STILL_THRESH) &&
                              (rate_z_chk > -MOUSE_STILL_THRESH && rate_z_chk < MOUSE_STILL_THRESH);
            /* ⚠️ SCO 语音通话中禁止进空闲: 说话时手必然静止, 若按常规 0.96s
             * 空闲判定 → 关陀螺(鼠标移动停) + 释放 LIGHT 锁(HCPU 可进 DEEP,
             * 打断 SCO 实时音频 → 麦克风无声)。通话中保持活跃, 由 SCO 断开
             * 事件后的正常流程恢复。 */
            extern volatile uint8_t g_sco_active;
            if (g_sco_active) {
                g_idle_cnt = 0;   /* 通话中不累计静止, 永不进空闲 */
            } else if (g_key2_hold) {
                /* ★★★ 1.3.13 按住模式：**允许进空闲**，只是不取消激活。
                 * 1.3.76 原写法是 `g_idle_cnt = 0;`（永不空闲），副作用很大：
                 * 空中鼠标一直停在 ACTIVE ⇒ `g_idle_since_tick` 恒为 0
                 * ⇒ `air_mouse_idle_ms()` 永远返回 0 ⇒ **设备永不休眠**
                 * （用户实测：待机阈值 60s，结果 18 分钟没睡）。
                 * 现在：静止照样累计 → 进空闲(关陀螺省电)，但 g_key2_active 保留，
                 * 抬手动一下就能唤醒（见下面"动作唤醒"分支）。 */
                if (idle_still) {
                    if (g_idle_cnt < 0xFFFF) g_idle_cnt++;
                } else {
                    g_idle_cnt = 0;
                }
            } else if (idle_still) {
                if (g_idle_cnt < 0xFFFF) g_idle_cnt++;
            } else {
                g_idle_cnt = 0;
            }
            /* 空闲判定阈值按激活状态分档: 激活态(用户显式开启空中鼠标)放大到 ~4.8s,
             * 短暂停顿不误关陀螺; 未激活保持 ~0.96s 快速省电。
             * 确认空闲后若处于激活态则取消激活标志 —— 自动空闲 = 本次会话结束,
             * 需重新按 L1 激活才再发鼠标(空闲态唤醒也受 g_key2_active 门控)。 */
            if (g_stilltest_frames > 0)
                g_idle_cnt = 0;   /* stilltest 期间强制保持活跃, 不让陀螺被关掉 */
            uint16_t idle_enter_frames = g_key2_active ? IDLE_ENTER_FRAMES_ACTIVE : IDLE_ENTER_FRAMES;
            if (g_idle_cnt >= idle_enter_frames) {
                /* ★ 1.3.13 按住模式只关陀螺、**不取消激活**（手指还按着，抬起就该能用）；
                 * 非按住模式维持原语义：自动空闲 = 本次会话结束，需重新按 L1。 */
                if (g_key2_active && !g_key2_hold) {
                    g_key2_active = 0;
                    rt_kprintf("[AirMouse] auto deactivated on idle\n");
                }
                air_mouse_set_active(0, 0);
            }
        }
    } else {
        /* 校准期间: 确保活跃(陀螺仪在线) */
        if (g_imu_lp)
            air_mouse_set_active(1, 0);
    }

    /* ---- 校准基滚转跟踪 (绕光束轴 X): 每帧更新, 包括空闲态 ----
     * 重力可观测时直接取重力绝对相位; 退化区/加速度被拒时退回 w_x 陀螺积分。
     * 先生成自动基(无手动校准时, 等价旧重力方向), 再更新滚转状态。 */
    am_auto_basis_try();
    am_roll_update(gyro_mdps.x, (!g_imu_lp && g_bias_valid) ? 1 : 0);

    /* ---- 空中鼠标关闭: 清状态, 不发送 ---- */
    if (!g_key2_active) {
        if (g_pending_dx != 0.0f || g_pending_dy != 0.0f ||
            g_rate_oe.inited || g_rate_dz.active || g_rest_zero_x != 0.0f ||
            g_rest_zero_y != 0.0f || g_rest_zero_valid || g_tail_cnt != 0) {
            g_pending_dx = 0.0f; g_pending_dy = 0.0f;
            air_mouse_filter_reset();
        }
        return;
    }

    /* ---- Step 3: 姿态映射 (传感器角速度 → 屏幕系 sx/sy) ----
     * 把角速度旋转到屏幕坐标系 (sx=左右, sy=上下):
     *   纯左右移 -> 只有 sx 非零, 纯上下移 -> 只有 sy 非零, 互不串扰。
     * 后续滤波/死区都在映射后的屏幕分量上做 (Step 3.5~4)。
     *
     * MOUSE_ROLL_COMP_EN=1: 用加速度计实时算滚转角(动态跟随握持姿态);
     * =0: 退回固定 MOUSE_ROT_DEG 矩阵。
     */
    /* clutch: 暂停位移输出但保持陀螺/按键在线, 用户可把手腕移回舒适位置 */
    if (g_clutch) {
        air_mouse_clear_motion_state();
        return;
    }

    float sx, sy;
    int32_t rate_z_map = gyro_mdps.z - g_bias_z;
    bool use_basis_map = (g_am_use_basis == MOUSE_AM_MODE_BASIS) &&
                         g_am_profile_valid[g_am_active_profile];
    /* 重力可观测时，屏幕竖直轴就是重力反方向（PC/手机竖屏的常规用法）：
     * 直接用当前重力在 YZ 平面的投影生成本帧 "右/上" 基，再投影角速度。
     * 这等价于旧重力映射，天然对绕光束轴的任意侧转不变；不再依赖一次性的
     * ex/ey 与 roll_ref（手动校准末帧的 roll_ref 可能被上抬动作带偏 30~45°，
     * 导致四个方向整体斜转）。只有光束轴接近竖直、重力投影退化时，才退回
     * 校准基 + 陀螺滚转积分。 */
    bool live_grav_used = false;
    if (g_g3_valid) {
        float gden2 = g_g3y * g_g3y + g_g3z * g_g3z;
        if (gden2 >= AM_ROLL_GRAV_MIN2) {
            am_basis_t gb;
            if (am_basis_auto_from_gravity(g_g3y, g_g3z, &gb) == AM_BASIS_OK) {
                am_basis_map(&gb, (float)rate_x, (float)rate_y, (float)rate_z_map,
                             &sx, &sy);
                live_grav_used = true;
                g_dbg_gy3 = g_g3y; g_dbg_gz3 = g_g3z; g_dbg_inv = 1.0f;
                g_dbg_yaw = sx; g_dbg_pitch = sy;
            }
        }
    }
    if (!live_grav_used && use_basis_map) {
        /* 校准基映射: 直接把去偏三轴角速度投影到用户在校准姿态下定义的
         * "右/上"两个正交轴上, 不依赖重力、屏幕平面或横竖屏。
         * 设备绕光束轴(正面法线)侧转时, 用 g_am_roll 把角速度转回校准姿态系,
         * 这样不管设备侧转 90/180/270°, 同样的右/上动作仍输出相同位移。 */
        am_basis_map_roll(&g_am_profiles[g_am_active_profile], g_am_roll,
                          (float)rate_x, (float)rate_y, (float)rate_z_map,
                          &sx, &sy);
        g_dbg_gy3 = 0.0f; g_dbg_gz3 = 0.0f; g_dbg_inv = 1.0f;
        g_dbg_yaw = sx; g_dbg_pitch = sy;
    } else if (!live_grav_used)
#if MOUSE_ROLL_COMP_EN
    {
        /* 旧重力映射(仅在未做姿态基校准时使用): 光束轴 p=±X, 世界向上 U=-g3。
         * 该模型假设手机竖直/屏幕朝上方向≈重力反方向; 躺姿平放时 den2→0,
         * 方向不可观测。这里保留已调好的主体公式, 但增加 smoothstep 淡出:
         * den2 <= 0.04 静音, >= 0.16 全速, 避免退化区里用随机方向推光标。 */
        float gy3 = g_g3y, gz3 = g_g3z;
        float den2 = gy3 * gy3 + gz3 * gz3;  /* = 1-gx3² = |p×U|² */
        float inv  = (den2 > 0.31f) ? inv_sqrt(den2) : 1.8f;   /* den<0.56 钳位 */
        float yaw   = (rate_y * gy3 + (float)rate_z_map * gz3) * inv;
        float pitch = (float)MOUSE_BEAM_SGN * ((float)rate_z_map * gy3 - rate_y * gz3) * inv;
        float fade  = am_gravity_fade(den2);
        yaw   *= fade;
        pitch *= fade;
        sx = (float)MOUSE_ROLL_SGN_X * MOUSE_ROLL_GAIN * yaw;
        sy = (float)MOUSE_ROLL_SGN_Y * MOUSE_ROLL_GAIN * pitch;
        g_dbg_gy3 = gy3; g_dbg_gz3 = gz3; g_dbg_inv = inv;
        g_dbg_yaw = yaw; g_dbg_pitch = pitch;
    }
#else
    {
        sx = ROT_A * rate_x + ROT_B * rate_y;  /* 屏幕X原始分量(左右) */
        sy = ROT_C * rate_x + ROT_D * rate_y;  /* 屏幕Y原始分量(上下) */
    }
#endif

#if AIR_MOUSE_DIR_EN
    /* 09-01 手动角度档(仅 0/90 两档): 屏幕朝上【水平面内绕垂直轴转90°】时重力
     * 垂直屏幕、g3 不变 → 重力方案检测不到该旋转(物理极限, 无磁力计), 由用户
     * 手动选档补偿。对最终输出 (sx,sy) 旋转 90°。
     * 09-01 实测迭代: (-sy,sx) 左右反 → (sy,-sx) 左右对但上下反 → 当前 (sy,sx);
     * 仍不对则试 (-sy,-sx)。 */
    if (key_config_get_air_mouse_dir() == AIR_MOUSE_DIR_90) {
        float t = sx;
        sx = sy;
        sy = t;
    }
#endif

    /* amtrim cal: 采集横向动作的协方差斜率 k=Σ(sx·sy)/Σ(sx²), 角度即输出轴偏角。
     * 必须在应用现有 trim 之前用原始映射 sx/sy 统计, 重校时直接覆盖旧值。 */
    if (g_trim_cal_left > 0) {
        float ax = (sx < 0.0f) ? -sx : sx;
        float ay = (sy < 0.0f) ? -sy : sy;
        if (ax > 1500.0f && ay < ax) {
            g_trim_sxx += sx * sx;
            g_trim_sxy += sx * sy;
            g_trim_cal_cnt++;
        }
        g_trim_cal_left--;
    }
    /* 轴系微调: 把输出旋转 -trim 角, 仅影响方向不影响速度/正交性 */
    if (g_am_trim_cdeg != 0) {
        const float d2r = 0.01745329252f;
        float ang = (float)g_am_trim_cdeg * 0.01f * d2r;
        float ca = cosf(ang), sa = sinf(ang);
        float tx = sx * ca + sy * sa;
        float ty = -sx * sa + sy * ca;
        sx = tx; sy = ty;
    }

    /* 09-01 BLE 诊断快照(0xFF02)已移除, 此处原为每帧更新 g_diag_gyro/g_diag_sx/sy, 一并删除 */

    /* ---- Step 3.45: 单帧尖峰限幅 (2027-01) ----
     * 日志实测 raw=(25919,-1930) 单帧尖峰经 One Euro 的 beta 提速后 f 反而到 26804。
     * 孤立尖峰与真实快速甩动的区别：尖峰前一帧幅值正常，本帧突跳 > STEP 且幅值 >
     * 3*prev+BASE；此时先按 prev ± STEP 走一帧，下一帧若仍大则视为真实运动原样放行
     * (只对疑似尖峰多一帧 ~4.8ms 的确认延迟，不影响整体跟手)。 */
    {
        if (!g_spike_init) {
            g_spike_init = 1;
            g_spike_prev_x = sx;
            g_spike_prev_y = sy;
            g_spike_hold_x = 0;
            g_spike_hold_y = 0;
        } else {
            float axp = (sx < 0.0f) ? -sx : sx;
            float ayp = (sy < 0.0f) ? -sy : sy;
            float px = (g_spike_prev_x < 0.0f) ? -g_spike_prev_x : g_spike_prev_x;
            float py = (g_spike_prev_y < 0.0f) ? -g_spike_prev_y : g_spike_prev_y;
            float dxs = sx - g_spike_prev_x;
            float dys = sy - g_spike_prev_y;
            float adx = (dxs < 0.0f) ? -dxs : dxs;
            float ady = (dys < 0.0f) ? -dys : dys;
            if (!g_spike_hold_x && adx > MOUSE_SPIKE_STEP && axp > 3.0f * px + MOUSE_SPIKE_BASE) {
                sx = g_spike_prev_x + ((dxs >= 0.0f) ? MOUSE_SPIKE_STEP : -MOUSE_SPIKE_STEP);
                g_spike_hold_x = 1;
            } else {
                g_spike_hold_x = 0;
            }
            if (!g_spike_hold_y && ady > MOUSE_SPIKE_STEP && ayp > 3.0f * py + MOUSE_SPIKE_BASE) {
                sy = g_spike_prev_y + ((dys >= 0.0f) ? MOUSE_SPIKE_STEP : -MOUSE_SPIKE_STEP);
                g_spike_hold_y = 1;
            } else {
                g_spike_hold_y = 0;
            }
            g_spike_prev_x = sx;
            g_spike_prev_y = sy;
        }
    }

    /* ---- Step 3.5: One Euro 自适应低通 (屏幕系角速度) ----
     * 滤波放在映射之后、死区之前: 在屏幕坐标里把噪声/微颤压掉, 换向时自动放开,
     * 不再用固定 EMA 或逐轴减法死区 (两者叠在一起是"慢半拍+斜向发涩"的来源)。
     * 输入转成 dps, 让 BETA 的量纲是 Hz/(dps/s), 便于按手感调参。 */
    float fx = sx, fy = sy;
    {
        float ox = 0.0f, oy = 0.0f;
        am_oneeuro_step(&g_rate_oe, sx * MOUSE_OE_DPS_SCALE, sy * MOUSE_OE_DPS_SCALE,
                        (float)MOUSE_G3_DT, &ox, &oy);
        fx = ox / MOUSE_OE_DPS_SCALE;
        fy = oy / MOUSE_OE_DPS_SCALE;
    }

    /* ---- Step 3.5b: 停手尾量收敛 (2.0.6) ----
     * 停手后 raw 已回落到 ~0，但 One Euro 状态里还留着余速(日志 OUT: raw=(351,9) 时
     * f=(468,1246))，过滤尾会再滑 2~3px。raw 连续 3 帧(~14ms)低于 0.25dps 且上一帧
     * 仍在 active 时，直接把滤波状态收敛到当前 raw、清 pending 与死区，尾量压到 ~1px。 */
    {
        float raw_mag2 = sx * sx + sy * sy;
        bool tail_prev_active = (g_active_x || g_active_y || g_rate_dz.active);
        if (!acc_rotating && raw_mag2 < MOUSE_STOP_RAW_MDPS * MOUSE_STOP_RAW_MDPS) {
            if (g_tail_cnt < 255) g_tail_cnt++;
        } else {
            g_tail_cnt = 0;
        }
        if (g_tail_cnt >= MOUSE_STOP_FRAMES && tail_prev_active) {
            float rx = sx * MOUSE_OE_DPS_SCALE, ry = sy * MOUSE_OE_DPS_SCALE;
            g_rate_oe.prev_x = rx; g_rate_oe.prev_y = ry;
            g_rate_oe.raw_prev_x = rx; g_rate_oe.raw_prev_y = ry;
            g_rate_oe.dx_prev = 0.0f; g_rate_oe.dy_prev = 0.0f;
            g_rate_oe.inited = 1;
            fx = sx; fy = sy;
            g_pending_dx = 0.0f; g_pending_dy = 0.0f;
            g_rate_dz.active = 0;
            g_active_x = false; g_active_y = false;
            g_out_burst = 6;   /* mdbg 时补打几帧观察停手瞬态 */
        }
    }

    /* ---- Step 3.6: REST/MOVE 静止状态机 (2.0.8) ----
     * 2.0.6/2.0.7 的"峰值后归零 + f 极差<250 稳定窗"在实测日志中基线一次没触发
     * (zero=(0,0) 全程)，且运行时 bias 被拖偏。现改为状态机：
     *  - MOVE 态: 输出 ex=f-rest_zero(未建立基线时 rest_zero=0)；慢均 slow 持续
     *    ~154ms 落在相对基线 0.8dps 内 → 进入 REST，重锚 rest_zero=slow，清待发像素；
     *  - REST 态: 输出恒 0(冻结不积分)，rest_zero 向 slow 跟踪吸收手腕慢沉/温漂；
     *    快滤波相对基线 >1.2dps 连续 3 帧 或 单帧映射原始 >4dps → 立即回到 MOVE。 */
    /* 2.0.9: 所有门限由本机静止噪声估计 g_rest_noise 在线换算 */
    float enter_rate = 2.5f * g_rest_noise + 400.0f;
    if (enter_rate < MOUSE_REST_ENTER_MIN) enter_rate = MOUSE_REST_ENTER_MIN;
    if (enter_rate > MOUSE_REST_ENTER_MAX) enter_rate = MOUSE_REST_ENTER_MAX;
    float exit_rate = 4.0f * g_rest_noise + 500.0f;
    if (exit_rate < MOUSE_REST_EXIT_MIN) exit_rate = MOUSE_REST_EXIT_MIN;
    if (exit_rate > MOUSE_REST_EXIT_MAX) exit_rate = MOUSE_REST_EXIT_MAX;
    float raw_exit_rate = 3500.0f + 4.0f * g_rest_noise;
    if (raw_exit_rate < MOUSE_REST_RAW_MIN) raw_exit_rate = MOUSE_REST_RAW_MIN;
    if (raw_exit_rate > MOUSE_REST_RAW_MAX) raw_exit_rate = MOUSE_REST_RAW_MAX;

    if (g_rest_zero_valid && g_rest_g3_valid && g_g3_valid) {
        float gdot = g_g3x * g_rest_g3x + g_g3y * g_rest_g3y + g_g3z * g_rest_g3z;
        if (gdot < 0.99756f) {   /* cos(4°): 姿态明显变化，基线/状态全部失效重来 */
            g_rest_zero_x = 0.0f; g_rest_zero_y = 0.0f;
            g_rest_zero_valid = 0; g_rest_active = 0;
            g_rest_cnt = 0; g_rest_exit_cnt = 0;
            g_rest_hold_cnt = 0;
            g_rest_slow_valid = 0;
            g_rest_lag_valid = 0;
            g_rest_boot_cnt = 0;
            g_rest_g3_valid = 0;
        }
    }
    /* 慢速均值 EMA + 更慢滞后均 (随 f 持续更新) */
    if (!g_rest_slow_valid) {
        g_rest_slow_x = fx; g_rest_slow_y = fy;
        g_rest_slow_valid = 1;
        g_rest_lag_x = fx; g_rest_lag_y = fy;
        g_rest_lag_valid = 1;
    } else {
        g_rest_slow_x += (fx - g_rest_slow_x) * MOUSE_REST_SLOW_ALPHA;
        g_rest_slow_y += (fy - g_rest_slow_y) * MOUSE_REST_SLOW_ALPHA;
        if (!g_rest_lag_valid) {
            g_rest_lag_x = fx; g_rest_lag_y = fy;
            g_rest_lag_valid = 1;
        } else {
            g_rest_lag_x += (fx - g_rest_lag_x) * MOUSE_REST_LAG_ALPHA;
            g_rest_lag_y += (fy - g_rest_lag_y) * MOUSE_REST_LAG_ALPHA;
        }
    }
    float ex, ey;
    if (!g_rest_active) {
        float zx = g_rest_zero_valid ? g_rest_zero_x : 0.0f;
        float zy = g_rest_zero_valid ? g_rest_zero_y : 0.0f;
        float fdx = fx - zx, fdy = fy - zy;
        float sdx = g_rest_slow_x - zx, sdy = g_rest_slow_y - zy;
        /* 2.1.2: 双判据。除"相对基线落入 enter 内"外，若慢均本身的绝对幅值已低于
         * enter（真实残余接近 0），也允许进入 REST。防止基线被错误锚高（如瞬态锚定到
         * 3dps）时 slow 真实值已 ~0.1dps 却因 |slow-zero| 永远超门限而死锁。 */
        float s_abs2 = g_rest_slow_x * g_rest_slow_x + g_rest_slow_y * g_rest_slow_y;
        bool enter_ok = (sdx * sdx + sdy * sdy < enter_rate * enter_rate ||
                         s_abs2 < enter_rate * enter_rate);
        /* 2.0.1: 唤醒门控超时(噪声大/按下瞬间在动)导致基线始终没建立时，
         * 允许用"慢均已稳定"作为兜底进入 REST：一旦进入就以当前 slow 重锚基线并
         * 学 bias，不再因为大残余(如 5dps)永远卡在 zero=0 死锁。
         * 只对无基线状态生效，正常有基线的路径逻辑不变。 */
        if (!g_rest_zero_valid && !enter_ok) {
            float ldx = g_rest_slow_x - g_rest_lag_x;
            float ldy = g_rest_slow_y - g_rest_lag_y;
            bool boot_steady = !acc_rotating &&
                               (ldx * ldx + ldy * ldy <
                                MOUSE_REST_BOOT_STEADY * MOUSE_REST_BOOT_STEADY) &&
                               (s_abs2 < MOUSE_REST_BOOT_MAX * MOUSE_REST_BOOT_MAX);
            if (boot_steady) {
                if (g_rest_boot_cnt < 0xFFFF) g_rest_boot_cnt++;
            } else {
                g_rest_boot_cnt = 0;
            }
            if (g_rest_boot_cnt >= MOUSE_REST_BOOT_FRAMES) enter_ok = true;
        } else {
            g_rest_boot_cnt = 0;
        }
        if (enter_ok) {
            if (g_rest_cnt < 0xFFFF) g_rest_cnt++;
        } else {
            g_rest_cnt = 0;
        }
        /* 2027-01: 无基线时（wake gate 超时/尚未 boot）若慢均幅值已落入 REST 进入门限
         * （准静止残差，<0.6~1.4dps 随噪声自适应），冻结输出等待 boot 用慢均重锚基线 ——
         * 不让静止残差在等待窗口里漏成位移。超过门限的移动保持原逻辑 fx-0 放行，
         * 不改变移动响应；且绝不把当前帧/运动值写成 zero（2.0.12 教训）。 */
        bool no_base_hold = (!g_rest_zero_valid && !acc_rotating &&
                             s_abs2 < enter_rate * enter_rate);
        if (g_rest_cnt >= MOUSE_REST_ENTER_FRAMES) {
            /* 进入 REST: 以慢均为基线并冻结输出 */
            bool was_valid = g_rest_zero_valid;
            g_rest_active = 1;
            g_rest_exit_cnt = 0;
            g_rest_hold_cnt = 0;
            g_rest_boot_cnt = 0;
            g_rest_zero_x = g_rest_slow_x;
            g_rest_zero_y = g_rest_slow_y;
            g_rest_base_x = g_rest_slow_x;
            g_rest_base_y = g_rest_slow_y;
            g_rest_zero_valid = 1;
            rt_kprintf("[REST] enter(%s) zero=(%d,%d) slow=(%d,%d) nz=%d\n",
                       was_valid ? "base" : "boot",
                       (int)g_rest_zero_x, (int)g_rest_zero_y,
                       (int)g_rest_slow_x, (int)g_rest_slow_y,
                       (int)g_rest_noise);
            if (g_g3_valid && live_grav_used) {
                g_rest_g3x = g_g3x; g_rest_g3y = g_g3y; g_rest_g3z = g_g3z;
                g_rest_g3_valid = 1;
            } else {
                g_rest_g3_valid = 0;
            }
            g_pending_dx = 0.0f; g_pending_dy = 0.0f;
            g_rate_dz.active = 0;
            g_active_x = false; g_active_y = false;
            ex = 0.0f; ey = 0.0f;
        } else if (no_base_hold) {
            ex = 0.0f; ey = 0.0f;
        } else {
            ex = fdx; ey = fdy;
        }
    } else {
        /* REST: 基线跟随慢均（吸收手腕慢沉/零偏温漂），输出保持 0。
         * 2027-01 (v2.0.16): 以进入 REST 时固定的 base 为参考：
         *   |slow-base| < band（安静带）才允许 zero 跟踪 slow 与更新噪声；
         *   慢速移动让 slow 偏离 base 超过 band 时立刻冻结跟踪，并计入退出判据。
         * 这样慢移既不会被 zero 一路追着吞掉（不丢帧），也不会把运动速率拖进基线
         * 导致停下后反向吐位移。 */
        float bx = g_rest_slow_x - g_rest_base_x;
        float by = g_rest_slow_y - g_rest_base_y;
        float track_band = MOUSE_REST_TRACK_BAND_K * enter_rate;
        bool slow_near = (bx * bx + by * by < track_band * track_band);
        if (slow_near) {
            float zdx = g_rest_slow_x - g_rest_zero_x;
            float zdy = g_rest_slow_y - g_rest_zero_y;
            g_rest_zero_x += zdx * MOUSE_REST_ZERO_ALPHA;
            g_rest_zero_y += zdy * MOUSE_REST_ZERO_ALPHA;
        }
        /* 2.0.9: 用本机 REST 段的 |f-slow| 在线估噪声/手抖水平，门限随设备自适应；
         * 仅在安静带内更新，避免慢移把 noise 顶到上限后把 enter/exit 门限一起抬高。 */
        if (slow_near) {
            float hx = fx - g_rest_slow_x, hy = fy - g_rest_slow_y;
            float hf = am_sqrt_approx(hx * hx + hy * hy);
            g_rest_noise += (hf - g_rest_noise) * MOUSE_REST_NOISE_ALPHA;
            if (g_rest_noise < MOUSE_REST_NOISE_MIN) g_rest_noise = MOUSE_REST_NOISE_MIN;
            if (g_rest_noise > MOUSE_REST_NOISE_MAX) g_rest_noise = MOUSE_REST_NOISE_MAX;
        }
        float fdx = fx - g_rest_zero_x, fdy = fy - g_rest_zero_y;
        float rdx = sx - g_rest_zero_x, rdy = sy - g_rest_zero_y;
        /* 退出条件：快滤波超 exit_rate，或（固定锚点下）慢均已明显偏离安静带。
         * 后者用 band 而不是 exit_rate：band 是慢均噪声的 ~4σ+ 安全余量，
         * 既不会把静止起伏误判成移动，又能让 0.8dps 级慢移在几十 ms 内退出 REST。 */
        bool rest_exceed = (fdx * fdx + fdy * fdy > exit_rate * exit_rate) ||
                           (bx * bx + by * by > track_band * track_band);
        if (g_rest_exit_cnt < 255 && rest_exceed)
            g_rest_exit_cnt++;
        else
            g_rest_exit_cnt = 0;
        if (g_rest_hold_cnt < 255) g_rest_hold_cnt++;
        /* 2027-01: 进入 REST 后先驻留 MOUSE_REST_MIN_FRAMES 帧再允许常规退出，
         * 避免噪声在门限附近把 MOVE/REST 反复抖动、每次重锚都泄漏一点残余；
         * 单帧映射原始幅值超 raw_exit（真实大幅运动）不受驻留限制，立即退出。 */
        if ((g_rest_hold_cnt >= MOUSE_REST_MIN_FRAMES &&
             g_rest_exit_cnt >= MOUSE_REST_EXIT_FRAMES) ||
            rdx * rdx + rdy * rdy > raw_exit_rate * raw_exit_rate) {
            /* 退出 REST: 立即恢复相对基线的输出 */
            g_rest_active = 0;
            g_rest_cnt = 0;
            g_rest_exit_cnt = 0;
            g_rest_hold_cnt = 0;
            ex = fdx; ey = fdy;
        } else {
            ex = 0.0f; ey = 0.0f;
        }
    }

    /* ---- Step 3.7: 主流向抑制（恢复 main 分支 11-22 的 axis lock）----
     * main 分支手持左右滑是一条直线，靠的就是这段：主副轴幅度比 >2.5 时副轴 ×0.25，
     * 纯横向/纵向动作里的俯仰/偏航残差被压掉；45° 斜向比例≈1 完全不受影响。
     * 12-22 重写径向死区时把它一起删了，One Euro 压不住的微颤就按比例漏进 dy，
     * 表现为“贴线滑时偶尔飘离”。这里按 main 原参数恢复。 */
    {
        float ax = (ex < 0.0f) ? -ex : ex;
        float ay = (ey < 0.0f) ? -ey : ey;
        if (ax > ay * 2.5f)      ey *= 0.25f;
        else if (ay > ax * 2.5f) ex *= 0.25f;
    }

    /* ---- Step 4: 径向迟滞死区 ----
     * 旧实现逐轴 enter 1000 / exit 500 再各减 500, 加 axis lock:
     *   - 斜向 707+707 两轴都不过 1000 直接不动; 主副轴 2.5:1 时副轴被砍到 25%=台阶;
     *   - 单轴滞留区(500~1000)会被旧 bias 路径锁死 → 慢漂。
     * 现在按合向量一次判定、沿原方向等比缩放, 斜向/各方向手感一致, 方向不扭曲。 */
    float dx, dy;
    {
        float ox = 0.0f, oy = 0.0f;
        /* 2027-01: 死区随本机噪声自适应抬起（noise=150 初值时与原 350/150 完全一致，
         * 低噪声设备行为不变；噪声大的设备按比例提高门槛，压住静止微颤引起的慢漂）。 */
        float dz_enter = MOUSE_DZ_ENTER_NOISE_K * g_rest_noise + MOUSE_DZ_ENTER_NOISE_B;
        float dz_exit  = MOUSE_DZ_EXIT_NOISE_K * g_rest_noise + MOUSE_DZ_EXIT_NOISE_B;
        if (dz_enter < MOUSE_DZ_ENTER) dz_enter = MOUSE_DZ_ENTER;
        if (dz_exit < MOUSE_DZ_EXIT) dz_exit = MOUSE_DZ_EXIT;
        if (dz_enter > MOUSE_DZ_ENTER_MAX) dz_enter = MOUSE_DZ_ENTER_MAX;
        if (dz_exit > MOUSE_DZ_EXIT_MAX) dz_exit = MOUSE_DZ_EXIT_MAX;
        am_radial_deadzone(ex, ey, &g_rate_dz, dz_enter, dz_exit,
                           &ox, &oy);
        g_active_x = (g_rate_dz.active != 0);
        g_active_y = g_active_x;
        float sens = mouse_sens();
        dx = ox * sens;   /* 屏幕X (左右, +右 -左) */
        dy = oy * sens;   /* 屏幕Y (上下, +下 -上) */
    }

    /* ★★ 11-22 踢出 sniff —— 按"每次开始移动"触发，而不是每条报文。 */
    {
        static rt_tick_t kick_tick = 0;
        static uint8_t   was_moving = 0;
        uint8_t moving = g_active_x ? 1 : 0;
        if (moving &&
            (!was_moving ||
             (rt_tick_get() - kick_tick) > rt_tick_from_millisecond(1500))) {
            extern void ble_app_mouse_sniff_kick(void);
            ble_app_mouse_sniff_kick();
            kick_tick = rt_tick_get();
        }
        was_moving = moving;
    }

    /* 输出级诊断 (mdbg 1 时才打印):
     *   raw   —— 映射后、滤波前屏幕系角速度 sx/sy
     *   f     —— 1€ 滤波输出
     *   zero  —— 静止基线偏移
     *   act   —— 径向死区激活(两轴同步)
     *   dx100/dy100 —— 本帧位移 ×100(整数, 保留两位小数；旧 int 截断每帧 <1px 全打成 0)
     * 2.0.6: 间隔 2000→250ms([OUT] 每次打，[MAP] 每 4 条打一次)；停手尾量触发后再补打 6 帧。 */
    {
        static rt_tick_t out_last = 0;
        static uint32_t out_map_div = 0;
        rt_tick_t out_now = rt_tick_get();
        bool out_due = (out_last == 0 || (out_now - out_last) > rt_tick_from_millisecond(250));
        bool out_burst = (g_out_burst > 0);
        if (g_mouse_dbg && (out_due || out_burst)) {
            if (out_due) out_last = out_now;
            if (out_burst) g_out_burst--;
            static uint32_t last_cnt = 0;
            static rt_tick_t last_tick = 0;
            uint32_t cnt = g_hid_send_cnt;
            rt_tick_t now_t = rt_tick_get();
            int rate = 0;
            if (last_tick && now_t != last_tick) {
                rate = (int)((int64_t)(cnt - last_cnt) * RT_TICK_PER_SECOND /
                             (int64_t)(now_t - last_tick));
            }
            last_cnt = cnt; last_tick = now_t;
            rt_kprintf("[OUT] raw=(%d,%d) f=(%d,%d) zero=(%d,%d) slow=(%d,%d) nz=%d T=%d.%02d act=%d dx100=%d dy100=%d rest=%u lock=%u rate=%d/s\n",
                       (int)sx, (int)sy, (int)fx, (int)fy,
                       (int)g_rest_zero_x, (int)g_rest_zero_y,
                       (int)g_rest_slow_x, (int)g_rest_slow_y, (int)g_rest_noise,
                       (int)(g_imu_temp_cdeg / 100), (int)(g_imu_temp_cdeg % 100),
                       g_active_x ? 1 : 0, (int)(dx * 100.0f), (int)(dy * 100.0f),
                       (unsigned)g_rest_cnt, (unsigned)g_rest_active, rate);
            if (out_due && (++out_map_div >= 4)) {
                out_map_div = 0;
                rt_kprintf("[MAP] mode=%s prof=%u valid=%u gy3=%.3f gz3=%.3f inv=%.2f yaw=%.0f pitch=%.0f roll=%.1f g3rej=%u clut=%u\n",
                           (live_grav_used || !use_basis_map) ? "grav" : "basis",
                           (unsigned)g_am_active_profile,
                           (unsigned)g_am_profile_valid[g_am_active_profile],
                           (double)g_dbg_gy3, (double)g_dbg_gz3, (double)g_dbg_inv,
                           (double)g_dbg_yaw, (double)g_dbg_pitch,
                           (double)(g_am_roll * 57.29578f),
                           (unsigned)g_dbg_g3_rej, g_clutch ? 1u : 0u);
            }
        }
    }

    /* ---- Step 5: 累积位移 ----
     * 只负责累积; 发送节拍由 mouse_send_thread 统一控制(见上方).
     * 这样高优先级的 IMU 回调不会被 BLE 发送阻塞, 且累积值在发送线程中
     * 原子取出, 不会出现"共享变量被覆盖导致丢帧"的问题. */
    g_pending_dx += dx;
    g_pending_dy += dy;

    /* 2027-01: 会话统计（退出 ACTIVE 时按 mdbg 打一行，用于跨设备对比过渡期泄漏） */
    {
        float adx = (dx < 0.0f) ? -dx : dx;
        float ady = (dy < 0.0f) ? -dy : dy;
        g_stat_frames++;
        g_stat_out_px += adx + ady;
        if (g_rest_zero_valid && !g_stat_zero_ref) {
            g_stat_zero_x0 = g_rest_zero_x; g_stat_zero_y0 = g_rest_zero_y;
            g_stat_zero_ref = 1;
        }
        if (g_rest_cnt > 0 && !g_rest_active && (adx > 0.0f || ady > 0.0f)) {
            g_stat_trans_frames++;
            g_stat_trans_px += adx + ady;
        }
    }

    /* 通知发送线程: 有累积位移待发. 直接释放信号量(节拍由发送线程自持 10ms),
     * 取代原时间门控——104Hz 回调配 10ms 门控时释放间隔恒 ~19.2ms(每2帧1次)
     * 且受调度抖动 → 主机端帧间隔不均 = 丢帧感. 空闲态无位移 → 线程持续阻塞 → 可深睡. */
    if (g_key2_active && (g_pending_dx != 0.0f || g_pending_dy != 0.0f)
        && g_mouse_sem) {
        rt_sem_release(g_mouse_sem);
    }
}

/* 09-01 的 imu_diag_fill()（BL E 0xFF02 诊断特征快照）已于 2026-10-21 随该特征移除。 */


/*==============================================================================
 * 空中鼠标生命周期: BLE 连接时启动 IMU, 断开时关闭 IMU
 * 避免 BT 协议栈启动阶段与 IMU I2C 读取竞争资源; 且未连接时省电.
 *============================================================================*/

/* IMU 3.3V 供电(LDO3/VOUT2)是否需要保持:
 *  - 连接态(含空闲): 需要, 空闲态加速度仍 12.5Hz + INT1 唤醒 DEEP, LDO3 不能关;
 *  - 断连态: air_mouse_stop 已 deinit IMU 且不作唤醒源, 可关 LDO3 省深睡静态电流。
 * board 层 BSP_Power_Up 每次唤醒会查询本谓词, 断连时唤醒不再重开 LDO3。 */
static volatile int g_imu_power_wanted = 1;

/* 重写 bsp_power.c 的 __WEAK 默认(默认恒返回 1), 让 IMU LDO 随连接状态开关 */
int BSP_ImuPowerWanted(void)
{
    return g_imu_power_wanted;
}

void air_mouse_start(void)
{
    if (g_imu_started) return;

    /* 先给 IMU 上电: 断连期间 LDO3 可能已被 air_mouse_stop 关闭, 且唤醒路径因
     * g_imu_power_wanted=0 不会重开; 这里显式打开并等待 IMU 上电稳定后再 I2C 初始化。 */
    g_imu_power_wanted = 1;
    HAL_PMU_ConfigPeriLdo(PMU_PERI_LDO3_3V3, true, true);
    rt_thread_mdelay(20);   /* LSM6DS3 上电启动时间(boot ~15ms), 留裕量确保 I2C 可访问 */

    /* 重置算法状态. 保留上次校准的 bias(断连期间温漂增量小): 若清零而本次校准
     * 又因手持微颤未完成, bias=0 会直接吃出厂零偏(±2000+ mdps) → 恒定慢漂.
     * 保留旧值即使校准失败也能维持上次的合理零偏.
     *
     * ⚠️ 断连重连体验修复(08-26): 有上次有效 bias 时【直接进入工作态】(CALIB_DONE),
     * 不再强制等待静止重新校准 —— 旧实现重连后进 CALIB_WAIT_STILL, 用户正拿在手上
     * 移动 → 永远等不到静止 → 校准卡死 → 鼠标用不了。bias 修正改由运行时自适应
     * (Step2 静止检测+慢速跟踪)在后台无感完成; 首次连接(无 bias)仍走完整校准。 */
    g_pending_dx = 0.0f; g_pending_dy = 0.0f;
    g_still_cnt = 0;
    g_calib_state = g_bias_valid ? CALIB_DONE : CALIB_WAIT_STILL;
    g_wait_still_cnt = 0;
    g_wait_still_timeout = 0;
    g_calib_idx = 0;
    g_last_gyro_valid = false;   /* 差分需要重新积累第一帧 */
    g_acc_valid = false;         /* 加速度EMA重新初始化 */
    g_acc_ring_idx = 0; g_acc_ring_full = false;   /* 加速度净转角窗口重置 */
    g_key2_active = 0;
    g_key2_hold = 0;   /* 断连/重连清掉持续按下标记, 防止 TAP_HOLD 状态残留 */
    g_tap_hold_pressed_active = 0;
    g_tap_hold_long = 0;
    g_clutch = false;
    g_amcal_state = AMCAL_IDLE;
    shake_reset();   /* 09-03: 摇一摇检测状态(重力低通/脉冲计数)清零, 防上一段连接残留 */
    /* 12-22 修复: 陀螺重新上电后旧零偏不再可信、旧重力向量也可能对应断连前的姿态
     * ⇒ 两者都在这里作废, 由 IMU 新帧重新播种重力; 零偏用连接后的空闲窗口后台重采。 */
    g_bias_trusted = 0;
    g3_reset_state();

    if (lsm_init(NULL, imu_drdy_cb, NULL) != 0) {
        rt_kprintf("[AirMouse] lsm_init failed!\n");
        return;
    }
    g_imu_started = true;
    if (g_bias_load_temp_cdeg != 0) {
        mouse_bias_apply_temp(g_bias_load_temp_cdeg);
        g_bias_load_temp_cdeg = 0;
    }
    g_idle_cnt = 0;
    air_mouse_set_active(1, 1);   /* 校准期间强制活跃(冷启动: 陀螺在线 + 重力EMA收敛 + 持有 LIGHT + 编码器轮询) */
    /* 12-22 修复: g_bias_stale 以前只置位没使用, 有 flash bias 时 gyro_start_settle
     * 根本不开采样 ⇒ 重启/回连后第一次按键直接拿旧零偏输出, 残差 >350mdps 就持续
     * 滑行(1000mdps≈30px/s, 看起来像光标自己跳走). 现在连接后趁用户还没按键,
     * 用空闲窗口后台重采 24 帧零偏(稳定则 ~0.23s 完成); 若这期间用户按键,
     * 现有 air_mouse_bias_cap_cancel() 会取消, 不阻塞首次响应。 */
    g_bias_cap_left = MOUSE_BIAS_CAP_MAX_FRAMES;
    g_bias_cap_idx = 0;
    g_bias_cap_n = 0;
    /* ★ 1.3.15 连接建立即视为一次"用户在用"，空闲计时从这里起算 */
    air_mouse_note_activity();
    rt_kprintf("[AirMouse] IMU started, waiting for still...\n");
    rt_kprintf("[AirMouse] IMU started, waiting for still...\n");
}

void air_mouse_stop(void)
{
    /* 12-19: 断连/停用一律中止触摸板手势(清待发 + 让发送线程尽快补发抬起帧),
     * 放在最前: 即使 IMU 从未启动、或并发进入被 stop_busy 挡住, 也要保证触摸屏不"粘住"。 */
    touchpad_abort();
    /* ★ 11-17: 断连时多个事件线程会并发进入，用原子标志串行化。
     * 否则两个线程都会走到 lsm_deinit()，引发双删崩溃（见 lsm6ds3.c 的说明）。 */
    static volatile int stop_busy = 0;
    rt_base_t lvl = rt_hw_interrupt_disable();
    if (!g_imu_started || stop_busy) { rt_hw_interrupt_enable(lvl); return; }
    stop_busy = 1;
    rt_hw_interrupt_enable(lvl);

    lsm_deinit();
    g_imu_started = false;
    g_key2_active = 0;
    g_key2_hold = 0;   /* 断连时退出持续按下, 与 g_key2_active 一起归零 */
    g_tap_hold_pressed_active = 0;
    g_tap_hold_long = 0;
    /* 鼠标故障红闪: 断连即清除(未连时鼠标不工作属正常, 交还模式指示) */
    if (g_mouse_err) {
        g_mouse_err = 0;
        bt_multi_set_mouse_error(0);
    }
    mouse_button = 0;            /* 断连时清零鼠标按键, 重连后不再残留"按住" */
    g_calib_state = CALIB_IDLE;
    g_amcal_state = AMCAL_IDLE;
    g_clutch = false;
    g_last_gyro_valid = false;
    /* 释放可能持有的 LIGHT 锁(空闲时可能已释放, 双重保护) */
    if (g_light_held) {
        rt_pm_release(PM_SLEEP_MODE_LIGHT);
        g_light_held = 0;
    }
    g_imu_lp = 1;   /* 逻辑回到空闲 */
    if (g_mouse_sem)
        rt_sem_release(g_mouse_sem);   /* 唤醒发送线程使其退出连接分支 */

    /* 断连：停传感器，LDO3 保持供电——实测关 LDO3 后引脚浮空反而更耗电 */
    g_imu_power_wanted = 0;
    rt_kprintf("[AirMouse] IMU stopped (BLE disconnected), LDO3 kept on\n");

    rt_kprintf("[AirMouse] IMU stopped (BLE disconnected), IMU LDO off\n");
    stop_busy = 0;
}

/* 09-05: EC 编码器旋转的虚拟引脚号(仅走按键 mailbox 到主循环分发, 避免在
 * 编码器回调所在的系统定时器线程里做 press/delay/release)。不与真实按键
 * 引脚(24/25/27/30/31/32/38)冲突。
 * ⚠️ 伪引脚总表(全 main.c 统一分配, 新增前先核对):
 *   0x70..0x72 C1..C3 单击超时   0x74/0x75 EC 按压滚动
 *   0x76/0x77 EC 旋转 CW/CCW     0x78..0x7A L1..L3 单击超时
 *   0x90 EC 按下单击超时；伪事件码 0x7E=EC_SCROLL_EVT / 0x7F=C_SINGLE_EVT
 * 1.3.29: 原 0x70/0x71 与 C_SINGLE_VPIN_BASE(0x70..0x72) 撞号 —— 主循环入口先按
 *   C 键单击超时分支把 pin 吞掉, 滚轮配键盘/多媒体/鼠标键全部无响应。迁到 0x76/0x77。 */
#define EC_VPIN_CW   0x76
#define EC_VPIN_CCW  0x77

/* 10-05: EC "按压滚动"(手势模式: 按住旋钮时旋转) —— 独立伪引脚 + 伪事件。
 * 与 EC_VPIN_CW/CCW 分开: 主循环据此走"按压滚动动作 + 清零 EC 按下手势状态"。
 * 0x74/0x75 与真实 pin(24~44)/C 伪(0x70..0x72)/L 伪(0x78..0x7A)/EC 单击伪(0x90)
 * 均不冲突; 伪事件 0x7E 与 C_SINGLE_EVT(0x7F) 区分。 */
#define EC_VPIN_CW_PRESS   0x74
#define EC_VPIN_CCW_PRESS  0x75
#define EC_SCROLL_EVT      0x7E

/* 10-05: 按压滚动抑制标志 —— 1 = 本次按压周期内已发生按压滚动, 单击/双击/长按
 * 一律不触发(用户需求: "只要是按压滚动了, 就把这些标志清零")。
 * 编码器定时器线程置位; 主循环读取, 并在 BSP_EC_KEY_PIN 的 PRESSED/RELEASED 复位。 */
static volatile uint8_t g_ec_scroll_hold = 0;

/* EC 编码器鼠标伪键码(与 key_config.h 的 ec_*_key 注释一致) */
#define EC_KC_WHEEL_UP    0x05
#define EC_KC_WHEEL_DOWN  0x06

/* ★ 1.3.76 hold/toggle 的区分见 g_key2_hold（文件上部声明）。
 * 现场（用户）：按住 L1 甩动手腕，用着用着（中间停了约 5 秒）就再也动不了，
 * 而左右键、滚轮一直正常。日志里会有 `[AirMouse] auto deactivated on idle`。
 * 原因：激活态连续静止 500 帧(~4.8s) 会自动 `g_key2_active = 0` 并关陀螺
 * （IDLE_ENTER_FRAMES_ACTIVE 的本意是"单击开启后忘了关"的省电兜底）。
 * 但**按住**这种用法里，手指一直压在 L1 上，自动取消激活完全违背直觉；
 * 而且鼠标按键/滚轮不经过 g_key2_active，所以表现为"只有移动失效，按键照常"。
 * ⇒ hold 模式期间绝不自动空闲（按着就是要用）；toggle 模式保留原省电逻辑。 */

/* 09-06: 按键触发空中鼠标的公共入口 —— L1 与 EC 编码器(可配置动作)复用。
 * toggle: 单击切换(含"校准未完成不允许开启"拦截); hold: 按下开/松开关。
 * 边界统一清鼠标按键位, 防残留拖拽。 */
/* 松手/关闭后非阻塞重采零偏: 仅当陀螺仍在线时启动 24 帧滑动窗, 下一次按键直接
 * 用新鲜 bias。重新按下时若采样还没完成且有旧 bias, 直接取消采样(不阻塞输出)。 */
static void air_mouse_bias_cap_begin(void)
{
    if (g_imu_started && !g_imu_lp) {
        g_bias_cap_left = MOUSE_BIAS_CAP_MAX_FRAMES;
        g_bias_cap_idx = 0;
        g_bias_cap_n = 0;
        g_bias_retry_cnt = 0;
    }
}

static void air_mouse_bias_cap_cancel(void)
{
    /* 换了 ODR 需要重采一次时，按下激活不要取消，否则永远拿旧 ODR 的零偏。
     * 最多等 ~154ms 且只在严格稳定时采纳，不影响已有 bias 的兜底。 */
    if (g_bias_valid && !g_bias_need_recap && g_bias_cap_left > 0) {
        g_bias_cap_left = 0;
        g_bias_cap_idx = 0;
        g_bias_cap_n = 0;
    }
}

static void air_mouse_key_toggle(void)
{
    if (g_clutch)
        air_mouse_clutch_set(0);
    g_key2_hold = 0;
    g_key2_active = !g_key2_active;
    mouse_button = 0;
    ble_hid_mouse_button(0);
    if (g_key2_active) {
        air_mouse_bias_cap_cancel();
        air_mouse_set_active(1, 0);
    } else {
        air_mouse_bias_cap_begin();
    }
    rt_kprintf("[AirMouse] %s\n", g_key2_active ? "ON" : "OFF");
}

static void air_mouse_key_hold(int down)
{
    if (down) {
        /* ★★★ 1.3.75 关键修正：**不再因为"校准没完成"就丢掉这次按住**。
         * 现场（用户）：主机重连的过程中手里一直拿着设备（还在动），
         * 校准需要"静止 20 帧"才敢采样，拿了半天永远等不到静止 ⇒
         * g_calib_state 停在 CALIB_WAIT_STILL，而这里又直接 return，
         * 于是 g_key2_active 永远起不来 —— 表现就是"按住 L1 甩动手腕，光标纹丝不动"。
         * 更糟的是这是个死结：imu_drdy_cb 里有一条"已激活且 bias 有效就跳过校准"，
         * 但它要求 g_key2_active==1，而这里又不给置 1。
         * ⇒ 现在无条件激活：bias 有效下一帧立刻出光标；bias 无效则最多等
         *   MOUSE_CALIB_TIMEOUT_FRAMES(~2.5s) 超时自动放行（那段本来就有兜底），
         *   期间不用松手重按。 */
        g_key2_active = 1;
        g_key2_hold = 1;          /* 1.3.76: 按住期间不自动空闲 */
        air_mouse_bias_cap_cancel();
        air_mouse_set_active(1, 0);
        /* 激活起点清理残留鼠标按键, 防"一直按住左键拖拽" */
        mouse_button = 0;
        ble_hid_mouse_button(0);
        if (g_calib_state == CALIB_DONE)
            rt_kprintf("[AirMouse] HOLD ON\n");
        else
            rt_kprintf("[AirMouse] HOLD ON (calib pending: output as soon as bias ready)\n");
    } else {
        int was_active = g_key2_active;
        if (g_clutch)
            air_mouse_clutch_set(0);
        g_key2_active = 0;
        g_key2_hold = 0;          /* 1.3.76: 松手结束按住模式 */
        /* 关闭时强制释放鼠标按键(补发一次释放报告) */
        mouse_button = 0;
        ble_hid_mouse_button(0);
        rt_kprintf("[AirMouse] HOLD OFF\n");

        /* ★★★ 11-14 最佳校准时机：**松手之后**。
         * 按下瞬间手必然在动（手持设备无法避免），采样几乎总是失败
         * （日志里反复出现 `bias capture skipped span=(4427,3552)`）；
         * 而松手时人刚好做完动作、手会自然停住，陀螺还继续跑 4.8 秒才进 IDLE。
         * 在这段"鼠标本来就不输出"的窗口里重新采零偏：
         *   ① 不影响任何操作（本来就不动光标）
         *   ② 采样条件最好（手停下来了）
         *   ③ 下一次按下直接用这份新鲜零偏，无需再阻塞等待
         * 若这段时间手仍在动，滑动窗口的极差判据会自动丢弃，不会污染。 */
        if (was_active) {
            air_mouse_bias_cap_begin();
        }
    }
}

/* 空中鼠标按键交互状态（用于 TAP_HOLD 模式；状态由 g_key2_active / g_key2_hold 唯一派生）:
 *   IDLE      : g_key2_active=0
 *   ACTIVE    : g_key2_active=1 && g_key2_hold=0 —— 短按进入的常规激活；
 *               松开后仍保持移动控制，静止超时(约 4.8s)自动退回 IDLE。
 *   SUSTAINED : g_key2_active=1 && g_key2_hold=1 —— 长按达到阈值后进入的持续按下；
 *               按住期间 g_key2_hold=1，空闲分支只关陀螺省电、不清 g_key2_active，
 *               抬手动一下即可继续输出，直到物理松开才退出。
 * 三个状态之间仅由 air_mouse_key_event() 按 SDK 按键事件迁移。 */
typedef enum {
    AIR_MOUSE_KEY_STATE_IDLE = 0,
    AIR_MOUSE_KEY_STATE_ACTIVE,
    AIR_MOUSE_KEY_STATE_SUSTAINED,
} air_mouse_key_state_t;

static air_mouse_key_state_t air_mouse_key_state(void)
{
    if (!g_key2_active)
        return AIR_MOUSE_KEY_STATE_IDLE;
    return g_key2_hold ? AIR_MOUSE_KEY_STATE_SUSTAINED : AIR_MOUSE_KEY_STATE_ACTIVE;
}

/* TAP_HOLD 按下沿立即进入常规激活: 只允许从 IDLE 迁入 ACTIVE(幂等)。
 * 不在这里用 toggle, 避免"按下开启、松开 CLICKED 又立刻关掉"；
 * 置 active=1 + hold=0 后 MSC 线程下一帧即可输出位移, 实现"按下就开始移动"。 */
static void air_mouse_key_activate(void)
{
    if (air_mouse_key_state() != AIR_MOUSE_KEY_STATE_IDLE)
        return;
    if (g_clutch)
        air_mouse_clutch_set(0);
    g_key2_hold = 0;
    g_key2_active = 1;
    mouse_button = 0;
    ble_hid_mouse_button(0);
    air_mouse_bias_cap_cancel();
    air_mouse_set_active(1, 0);
    rt_kprintf("[AirMouse] ON (tap_hold: activated on press)\n");
}

/* 空中鼠标按键事件统一入口（L1 / EC 按下共用；EC 旋转走 air_mouse_key_rotation_toggle）。
 * SDK button 判定（阈值 = BUTTON_ADV_ACTION_CHECK_DELAY = 800ms）:
 *   - 按下未满 800ms 松开: 先 CLICKED，再 RELEASED（短按）
 *   - 按住满 800ms:        发 LONG_PRESSED；之后松开只发 RELEASED（长按，不再发 CLICKED）
 * 各模式迁移:
 *   TOGGLE(0):   CLICKED -> IDLE/ACTIVE 切换
 *   HOLD(1):     PRESSED -> SUSTAINED(hold=1), RELEASED/CLICKED -> IDLE(hold=0, 补发释放)
 *   TAP_HOLD(2): PRESSED       -> 立即从 IDLE 进入 ACTIVE（hold=0，按下即开始移动）；
 *                                若按下前已是 ACTIVE 则记录标记，等松开时再决定是否关闭
 *                CLICKED(短按) -> 按下前 IDLE: 保持 ACTIVE（松开后继续移动）
 *                                 按下前 ACTIVE: 切回 IDLE（再短按关闭，补发释放）
 *                LONG_PRESSED   -> IDLE/ACTIVE -> SUSTAINED（hold=1，不自动退出）
 *                RELEASED       -> 仅 SUSTAINED 时立即回到 IDLE 并补发释放报告；
 *                                  ACTIVE（短按后）忽略，保持移动 */
static void air_mouse_key_event(button_action_t action)
{
    uint8_t mode = key_config_get()->air_mouse_mode;

    if (mode == AIR_MOUSE_MODE_HOLD) {
        if (action == BUTTON_PRESSED) {
            air_mouse_key_hold(1);
        } else if ((action == BUTTON_RELEASED || action == BUTTON_CLICKED) && g_key2_hold) {
            air_mouse_key_hold(0);
        }
        return;
    }

    if (mode == AIR_MOUSE_MODE_TAP_HOLD) {
        switch (action) {
        case BUTTON_PRESSED:
            /* 按下沿: 记录按下前是否已激活与按下时刻，然后立即激活(IDLE -> ACTIVE)。 */
            g_tap_hold_press_tick = rt_tick_get();
            g_tap_hold_long = 0;
            g_tap_hold_pressed_active =
                (air_mouse_key_state() == AIR_MOUSE_KEY_STATE_ACTIVE) ? 1 : 0;
            air_mouse_key_activate();
            break;
        case BUTTON_CLICKED:
            /* SDK 在松开时先发 CLICKED 再发 RELEASED（按压 <800ms）。
             * 按压 <300ms = 短按: 按下前 IDLE -> 保持 ACTIVE; 按下前 ACTIVE -> 关闭。
             * 按压 300~800ms = 长按: 不在这里切换，标记 g_tap_hold_long，等随后
             * 的 RELEASED 走 hold(0) 关闭（与 >=800ms 的 LONG_PRESSED 语义一致）。
             * SUSTAINED 期间忽略其他触发源的 CLICKED，避免打断持续按下。 */
            if (air_mouse_key_state() != AIR_MOUSE_KEY_STATE_SUSTAINED) {
                rt_tick_t dt = rt_tick_get() - g_tap_hold_press_tick;
                if (dt >= rt_tick_from_millisecond(MOUSE_TAP_HOLD_SHORT_MS)) {
                    g_tap_hold_long = 1;
                } else if (g_tap_hold_pressed_active) {
                    air_mouse_key_toggle();
                } else {
                    air_mouse_key_activate();
                }
            }
            g_tap_hold_pressed_active = 0;
            break;
        case BUTTON_LONG_PRESSED:
            /* 长按达到 800ms：进入持续按下状态并保持（此前已是 ACTIVE, 移动不中断）。 */
            g_tap_hold_pressed_active = 0;
            if (air_mouse_key_state() != AIR_MOUSE_KEY_STATE_SUSTAINED) {
                air_mouse_key_hold(1);
                rt_kprintf("[AirMouse] TAP_HOLD: long press -> SUSTAINED\n");
            }
            break;
        case BUTTON_RELEASED:
            /* 立即结束持续按下并触发释放（清激活/hold + 强制补发鼠标按键释放）。
             * 300~800ms 的长按在 CLICKED 里只打了 g_tap_hold_long 标记，这里关闭；
             * 短按后的 RELEASED 不处理，保持 ACTIVE 继续移动。 */
            g_tap_hold_pressed_active = 0;
            if (air_mouse_key_state() == AIR_MOUSE_KEY_STATE_SUSTAINED || g_tap_hold_long) {
                g_tap_hold_long = 0;
                air_mouse_key_hold(0);
                rt_kprintf("[AirMouse] TAP_HOLD: release -> IDLE (release sent)\n");
            }
            break;
        default:
            break;
        }
        return;
    }

    /* AIR_MOUSE_MODE_TOGGLE：单击切换（默认）。
 * 12-23 按用户要求：长按 C(空中鼠标键) 不再进入 clutch 阻断移动，只保留单击开关；
 * 长按期间光标继续正常输出。`amclutch` 调试命令保留，不再绑定按键。 */
    if (action == BUTTON_CLICKED) {
        air_mouse_key_toggle();
    }
}

/* 编码器旋转只有 CLICKED、没有 PRESSED/RELEASED:
 * 保持既有"转一档切换一次"语义(TAP_HOLD 下也按短按单击处理, 可开/关);
 * 仅 TAP_HOLD 处于持续按下期间不打断。 */
static void air_mouse_key_rotation_toggle(void)
{
    if (key_config_get()->air_mouse_mode == AIR_MOUSE_MODE_TAP_HOLD &&
        air_mouse_key_state() == AIR_MOUSE_KEY_STATE_SUSTAINED)
        return;
    air_mouse_key_toggle();
}

static void enc_event_handler(enc_event_t event, int32_t count)
{
    /* 10-05: 手势模式 + 按住旋钮旋转 = 【按压滚动】—— 与常规滚动分开处理:
     * ① 走独立伪引脚/伪事件, 由主循环分发按压滚动动作(ec_cw_press/ec_ccw_press);
     * ② 置抑制标志 —— 本次按压周期内不再触发单击/双击/长按(用户需求)。
     * 常规模式(ec_press_mode==0)完全不变: 旋转照旧走下方常规滚动(ec_cw/ec_ccw)。
     * ⚠️ 这里只做"读引脚 + 置标志 + 投邮箱"(线程上下文安全; 2.0.18 起回调在
     *    enc_tx 线程执行, 不再是定时器线程); 状态清零与动作分发
     *    都交给主循环 —— 与 EC 既有约定一致(不在回调线程里动 rt_timer/做延时)。 */
    if (key_config_get_ec_press_mode() && rt_pin_read(BSP_EC_KEY_PIN) == 0)
    {
        g_ec_scroll_hold = 1;
        rt_mb_send(g_button_event_mb,
                   ((event == ENC_EVT_CW ? EC_VPIN_CW_PRESS : EC_VPIN_CCW_PRESS) << 8)
                       | EC_SCROLL_EVT);
        return;
    }

    /* 09-05: 三手势可配置(上位机写入)。默认 MOUSE 伪键码 0x05/0x06=滚轮上/下
     * (历史行为, 直发零延迟); MOUSE 普通键位与键盘/多媒体动作经 mailbox 转
     * 主循环处理(单击需要按下/释放或保持延时, 不能在定时器线程里做)。 */
    const key_config_t *k = (event == ENC_EVT_CW) ? key_config_get_ec_cw_key()
                                                  : key_config_get_ec_ccw_key();
    uint8_t def_kc = (event == ENC_EVT_CW) ? EC_KC_WHEEL_UP : EC_KC_WHEEL_DOWN;
    uint8_t vpin   = (event == ENC_EVT_CW) ? EC_VPIN_CW : EC_VPIN_CCW;
    uint8_t act = (k && k->action_type <= KEY_ACTION_TOUCHPAD)   /* 12-19: 加入 TOUCHPAD(5) */
                  ? k->action_type : KEY_ACTION_MOUSE;
    uint8_t kc = (k && k->action_type == KEY_ACTION_MOUSE)
                 ? ((k->keycode == 0x01 || k->keycode == 0x02 || k->keycode == 0x04 ||
                     k->keycode == EC_KC_WHEEL_UP || k->keycode == EC_KC_WHEEL_DOWN)
                    ? k->keycode : def_kc)
                 : def_kc;

    if (act == KEY_ACTION_NONE)
        return;
    if (act == KEY_ACTION_MOUSE && kc >= EC_KC_WHEEL_UP) {
        /* 滚轮(默认): 保持直发路径, 旋转无延迟。
         * ★ 2.0.18 起本回调已由 siq02fvs3.c 的 enc_tx 上报线程执行(P1 解耦),
         * 不再占用软定时器线程 —— 发送阻塞/栈耗用都隔离在独立 4096B 栈里。 */
        if (kc == EC_KC_WHEEL_UP)
            ble_hid_mouse_scroll_up();
        else
            ble_hid_mouse_scroll_down();
        return;
    }
    /* 其余(鼠标键位/键盘/多媒体/空中鼠标): 转主循环单击。
     * 鼠标键位发 PRESSED+RELEASED 成对事件; 键盘/多媒体发 CLICKED(主循环内
     * 按住 15ms 再释放, 保证 host 识别); 空中鼠标发 CLICKED(主循环内切换,
     * 含校准检查与 L1 完全一致)。邮箱满(狂转)时丢弃 —— 与断连时
     * 滚轮丢弃同级, 不阻塞编码器线程。 */
    if (act == KEY_ACTION_MOUSE) {
        /* ★ 11-17: 任何按键按下 = 用户明确在用 ⇒ 重置断连回连的次数预算
         * （这是唯一正确的"用户意图"入口；断连/广播等事件不能清） */
        { extern void bt_cls_autoconn_user_intent(void); bt_cls_autoconn_user_intent(); }
        rt_mb_send(g_button_event_mb, (vpin << 8) | BUTTON_PRESSED);
        rt_mb_send(g_button_event_mb, (vpin << 8) | BUTTON_RELEASED);
    } else {
        rt_mb_send(g_button_event_mb, (vpin << 8) | BUTTON_CLICKED);
    }
}

/* ============================================================================
 * 09-05: C 键三手势(单击/双击/长按)
 *
 * 事件源(SDK button 库, 不可改): 短按 PRESSED -> CLICKED -> RELEASED;
 *   按住超时( BUTTON_ADV_ACTION_CHECK_DELAY, proj.conf 调为 800ms )发
 *   LONG_PRESSED(按住期间触发, 松开只发 RELEASED 不再发 CLICKED)。
 * 双击无原生事件: 用"单击判定窗口"状态机 —— 第 1 次 CLICKED 起等
 *   C_GESTURE_DBL_WINDOW_MS(300ms), 窗口内再来一次 CLICKED = 双击; 超时 = 单击。
 *   09-06: 判定窗按需启用 —— 手势模式下仅配置了"双击"动作的键进窗等待;
 *   未配双击的键 CLICKED 到达即分发单击(零延迟)。
 *
 * 模式判定(09-07 重构): 常规/手势由上位机"模式"下拉【显式落盘】,
 *   c_gesture_mode() 只读 key_config_get_c_mode(旧数据按真实手势派生兜底)。
 *   常规(直通): 按下即发按下/松开即发松开(零延迟, 与旧固件一致), 用 keys[] 主键,
 *   无视双击/长按/单击配置 —— 不存在"单击点按"概念。
 *   手势: 单击=独立 c*_tap_key 块(09-07, 不再复用 keys[] —— 常规键与手势单击
 *   互不干扰), 双击/长按 = c*_dbl/lng —— 单击变"松开后 ~300ms 点按触发"
 *   (不再支持按住保持), 长按在按住 800ms 时立即触发(不等松开)。
 * 单击判定超时经 mailbox 伪事件(C_SINGLE_VPIN_BASE+idx)回主循环分发,
 *   soft timer 回调里不做 HID 发送(与 EC 编码器同一线程约定)。
 * ⚠️ 本块依赖 mouse_button(上方定义), 勿上移到它之前。 */
#define C_GESTURE_DBL_WINDOW_MS   300   /* 双击两击最大间隔(单击判定窗口, 12-19 由 220 放宽到 300: 220 太紧, 稍慢的双击会被拆成两次单击) */
#define C_SINGLE_VPIN_BASE        0x70  /* 伪引脚基址: 单击超时事件(真实 pin 24~44 无冲突) */
#define C_SINGLE_EVT              0x7F  /* 伪事件类型(仅与伪引脚搭配, 无真实含义) */

typedef struct {
    uint8_t    pending;      /* 1=单击判定窗口中(等第二次 CLICKED) */
    rt_tick_t  click_tick;   /* 上一次 CLICKED 时刻 */
    rt_timer_t timer;        /* 单击延迟判定(one-shot, 每键独立) */
} c_gesture_t;
static c_gesture_t g_c_gesture[3];
/* 12-22: 手势模式「长按=空中鼠标」按住标志: 长按到 800ms 激活(按下=按下)，松开关闭(松开=松开)，
 * 不受 air_mouse_mode 触发方式影响。C/L/EC 各一份，置位后对应 RELEASED 负责关闭。 */
static uint8_t g_c_lng_air[3];
static uint8_t g_l_lng_air[3];
static uint8_t g_ec_lng_air;

/* 某键是否处于手势模式 —— 09-07: 改读上位机【显式落盘】模式(0=常规直通 1=手势),
 * 不再由"双击/长按是否设置"派生(旧派生把合法 NONE 块也当成手势 -> 按下无反应)。
 * 旧固件数据(模式字节 0xFF)由 key_config_get_c_mode 按真实手势动作派生兜底。 */
static int c_gesture_mode(int idx)
{
    if (idx < 0 || idx > 2) return 0;
    return key_config_get_c_mode((uint8_t)idx);
}

/* 某键手势模式"单击"动作 —— 09-07: 独立 c*_tap_key 块(与 keys[] 常规键分开),
 * 避免"改手势单击把常规键也改了"。未设置(NULL) -> 点按不触发。 */
static const key_config_t *c_single_gesture_key(int idx)
{
    if (idx < 0 || idx > 2)
        return NULL;
    return key_config_get_c_tap_key((uint8_t)idx);
}

/* 手势动作分发(单击/双击/长按 —— 均为一次触发): 键盘/多媒体按 15ms 点按
 * (host 可靠识别, 同 EC 键盘路径); 鼠标键位按 15ms 点按; NONE 不发。 */
static void c_dispatch_gesture(int idx, const key_config_t *k)
{
    (void)idx;
    if (!k)
        return;
    uint8_t act = k->action_type;
    if (act == KEY_ACTION_NONE)
        return;
    if (act == KEY_ACTION_AIRMOUSE)
    {
        /* 12-21: C1/C2/C3 手势均可开关空中鼠标(每触发切换一次, 语义同 L/EC 手势) */
        air_mouse_key_toggle();
        return;
    }
    if (act == KEY_ACTION_MOUSE)
    {
        if (k->keycode == EC_KC_WHEEL_UP)
        {
            ble_hid_mouse_scroll_up();
        }
        else if (k->keycode == EC_KC_WHEEL_DOWN)
        {
            ble_hid_mouse_scroll_down();
        }
        else
        {
        uint8_t bit = (k->keycode >= 0x01 && k->keycode <= 0x04) ? k->keycode : 0x01;
        mouse_button |= bit;
        g_click_hold = 1;              /* 15ms 内不许位移帧覆盖按键位(见 g_click_hold 注释) */
        ble_hid_mouse_button(mouse_button);
        rt_thread_mdelay(15);
        mouse_button &= (uint8_t)~bit;
        g_click_hold = 0;
        ble_hid_mouse_button(mouse_button);
        }
    }
    else if (act == KEY_ACTION_KEYBOARD || act == KEY_ACTION_MULTIMEDIA)
    {
        uint8_t send_mod = (act == KEY_ACTION_MULTIMEDIA) ? 0x00 : k->modifier;
        hid_key_press(send_mod, k->keycode);
        rt_thread_mdelay(15);
        hid_key_release(send_mod, k->keycode);
    }
    else if (act == KEY_ACTION_TOUCHPAD)
    {
        /* 12-19: 触摸板手势 —— 后台线程发完整手势(按下→移动→抬起), 不阻塞主循环。
         * 12-21 v2: 传卡片号(C1/C2/C3 = idx), 使用该卡独立的触摸板参数。 */
        touchpad_trigger(k->keycode, (uint8_t)idx);
    }
}

/* 单击判定超时(soft timer 线程): 只投伪事件, 分发在主循环做 */
static void c_single_timeout_cb(void *param)
{
    int idx = (int)(intptr_t)param;
    rt_mb_send(g_button_event_mb, ((C_SINGLE_VPIN_BASE + idx) << 8) | C_SINGLE_EVT);
}

/* main() 里创建 3 个单击判定定时器(key_config_init 之后任意时机) */
static void c_gesture_timers_init(void)
{
    for (int i = 0; i < 3; i++)
    {
        g_c_gesture[i].pending = 0;
        g_c_gesture[i].click_tick = 0;
        g_c_gesture[i].timer = rt_timer_create("csng", c_single_timeout_cb,
                                               (void *)(intptr_t)i,
                                               rt_tick_from_millisecond(C_GESTURE_DBL_WINDOW_MS),
                                               RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    }
}

/* ============================================================================
 * 09-07: L1/L2/L3 三键【模式 + 三手势】—— 与 C 键同架构(用户需求)。
 * 模式判定: key_config_get_l_mode(idx) —— 上位机显式落盘(0=常规 1=手势),
 *   0xFF 旧数据按真实手势动作派生(见 key_config.c)。
 * 常规: 完全保持既有行为(L1=空中鼠标开关/键/鼠标按住, L2/L3=按住/滚轮等),
 *   手势配置存而不用 —— 下方所有 L 手势逻辑不参与。
 * 手势: 单击=独立 l*_tap_key 块, 双击/长按 = l*_dbl/lng。时机与 C 键相同
 *   (双击窗 300ms、长按 800ms); AIRMOUSE 仅 L1 手势可用(=每触发切换一次,
 *   与 EC 旋转语义一致), 鼠标=15ms 点按, 滚轮=每触发滚一格, 键盘/多媒体=点按
 *   (单击/双击/长按均为一次触发动作, 长按在按住 800ms 时即时分发一次)。
 * 事件流: 手势模式下 PRESSED 被忽略(无"按下即发"按住保持), CLICKED 进双击
 *   判定窗(未配双击的键即时分发单击), LONG_PRESSED 即时分发一次 lng 动作
 *   (15ms 点按, 不经单击判定窗; RELEASED 无按住语义, 忽略)。
 * 单击判定超时经 mailbox 伪事件(L_SINGLE_VPIN_BASE+idx)回主循环分发。
 * ⚠️ 与 C 键引擎复用同一 c_gesture_t 状态结构与 C_GESTURE_DBL_WINDOW_MS 窗宽。 */
#define L_SINGLE_VPIN_BASE        0x78  /* 伪引脚基址: L 键单击超时事件(真实 pin 24~44 / C 伪 0x70 起无冲突) */
static c_gesture_t g_l_gesture[3];

static int l_gesture_mode(int idx)
{
    if (idx < 0 || idx > 2) return 0;
    return key_config_get_l_mode((uint8_t)idx);
}

static const key_config_t *l_single_gesture_key(int idx)
{
    if (idx < 0 || idx > 2)
        return NULL;
    return key_config_get_l_tap_key((uint8_t)idx);
}

/* L 键手势分发: 与 C 键一致(键盘/多媒体/鼠标 15ms 点按, 滚轮每触发一格),
 * 另支持 AIRMOUSE = 空中鼠标切换一次(12-21 起 L1/L2/L3 均允许, 与 EC 旋转语义一致)。 */
static void l_dispatch_gesture(int idx, const key_config_t *k)
{
    (void)idx;
    if (!k)
        return;
    uint8_t act = k->action_type;
    if (act == KEY_ACTION_NONE)
        return;
    if (act == KEY_ACTION_AIRMOUSE)
    {
        air_mouse_key_toggle();
        return;
    }
    if (act == KEY_ACTION_MOUSE)
    {
        if (k->keycode == EC_KC_WHEEL_UP)
        {
            ble_hid_mouse_scroll_up();
        }
        else if (k->keycode == EC_KC_WHEEL_DOWN)
        {
            ble_hid_mouse_scroll_down();
        }
        else
        {
            uint8_t bit = (k->keycode >= 0x01 && k->keycode <= 0x04) ? k->keycode : 0x01;
            mouse_button |= bit;
            g_click_hold = 1;          /* 15ms 内不许位移帧覆盖按键位(见 g_click_hold 注释) */
            ble_hid_mouse_button(mouse_button);
            rt_thread_mdelay(15);
            mouse_button &= (uint8_t)~bit;
            g_click_hold = 0;
            ble_hid_mouse_button(mouse_button);
        }
    }
    else if (act == KEY_ACTION_KEYBOARD || act == KEY_ACTION_MULTIMEDIA)
    {
        uint8_t send_mod = (act == KEY_ACTION_MULTIMEDIA) ? 0x00 : k->modifier;
        hid_key_press(send_mod, k->keycode);
        rt_thread_mdelay(15);
        hid_key_release(send_mod, k->keycode);
    }
    else if (act == KEY_ACTION_TOUCHPAD)
    {
        /* 12-19: 触摸板手势(同 C 键手势槽); 12-21 v2: L1/L2/L3 卡片独立参数 */
        touchpad_trigger(k->keycode, (uint8_t)(KEY_CONFIG_TP_CARD_L1 + idx));
    }
}

static void l_single_timeout_cb(void *param)
{
    int idx = (int)(intptr_t)param;
    rt_mb_send(g_button_event_mb, ((L_SINGLE_VPIN_BASE + idx) << 8) | C_SINGLE_EVT);
}

/* main() 里创建 3 个 L 键单击判定定时器(与 C 键定时器同窗宽) */
static void l_gesture_timers_init(void)
{
    for (int i = 0; i < 3; i++)
    {
        g_l_gesture[i].pending = 0;
        g_l_gesture[i].click_tick = 0;
        g_l_gesture[i].timer = rt_timer_create("lsng", l_single_timeout_cb,
                                               (void *)(intptr_t)i,
                                               rt_tick_from_millisecond(C_GESTURE_DBL_WINDOW_MS),
                                               RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
    }
}

/* ============================================================================
 * 09-07: EC 按下【模式 + 三手势】—— 与 C/L 键同架构(用户需求)。
 * 模式判定: key_config_get_ec_press_mode() —— 上位机显式落盘(0=常规 1=手势),
 *   0xFF 旧数据按 dbl/lng 真实手势动作派生(见 key_config.c)。
 * 常规(直通): 完全保持既有行为(中键/键/空中鼠标等, 见下方 BSP_EC_KEY_PIN 分支),
 *   手势配置存而不用。
 * 手势: 单击=独立 ec_press_tap_key 块(不与常规键 ec_press_key 复用), 双击/长按 =
 *   ec_press_dbl/lng。时机与 C/L 相同(双击窗 300ms、长按 800ms); AIRMOUSE = 每触发
 *   切换一次(语义同 EC 旋转/L1 手势), 鼠标=15ms 点按, 滚轮=每触发滚一格,
 *   键盘/多媒体=点按(单击/双击/长按均为一次触发动作, 长按在按住 800ms 时
 *   即时分发一次)。
 * 事件流: 手势模式下 PRESSED 被忽略(无"按下即发"按住保持), CLICKED 进双击
 *   判定窗(未配双击则即时分发单击), LONG_PRESSED 即时分发一次 lng 动作
 *   (15ms 点按, 不经单击判定窗; RELEASED 无按住语义, 忽略)。
 * 单击判定超时经 mailbox 伪事件(EC_SINGLE_VPIN_BASE)回主循环分发。
 * ⚠️ 与 C/L 引擎复用同一 c_gesture_t 状态结构(EC 按下只有 1 个实例, 无 idx)。
 * ⚠️ 伪引脚须避开真实 pin(24~44)与 C(0x70..0x72)/L(0x78..0x7A)/EC_VPIN(0x76/0x77),
 *   选 0x90 无冲突。 */
#define EC_SINGLE_VPIN_BASE   0x90
/* 1.3.29: 伪引脚唯一性编译期守卫 —— 再撞号直接编不过(1.3.29 前 0x70/0x71 撞号
 * 曾让滚轮配键盘/多媒体/鼠标键全部被主循环 C 单击超时分支吞掉)。 */
#if (EC_VPIN_CW >= C_SINGLE_VPIN_BASE && EC_VPIN_CW <= C_SINGLE_VPIN_BASE + 2) || \
    (EC_VPIN_CCW >= C_SINGLE_VPIN_BASE && EC_VPIN_CCW <= C_SINGLE_VPIN_BASE + 2) || \
    (EC_VPIN_CW >= L_SINGLE_VPIN_BASE && EC_VPIN_CW <= L_SINGLE_VPIN_BASE + 2) || \
    (EC_VPIN_CCW >= L_SINGLE_VPIN_BASE && EC_VPIN_CCW <= L_SINGLE_VPIN_BASE + 2) || \
    (EC_VPIN_CW == EC_SINGLE_VPIN_BASE) || (EC_VPIN_CCW == EC_SINGLE_VPIN_BASE) || \
    (EC_VPIN_CW == EC_VPIN_CCW)
#error "pseudo pin conflict: EC_VPIN_CW/CCW overlaps C/L/EC single-timeout pseudo pins"
#endif
static c_gesture_t g_ec_gesture;

static int ec_press_gesture_mode(void)
{
    return key_config_get_ec_press_mode();
}

static const key_config_t *ec_press_single_gesture_key(void)
{
    return key_config_get_ec_press_tap_key();
}

/* EC 按下手势分发: 与 L 键一致(键盘/多媒体/鼠标 15ms 点按, 滚轮每触发滚一格),
 * 另支持 AIRMOUSE = 空中鼠标切换一次(与 EC 旋转/L1 手势语义一致)。 */
static void ec_dispatch_press_gesture(const key_config_t *k, uint8_t tp_card)
{
    if (!k)
        return;
    uint8_t act = k->action_type;
    if (act == KEY_ACTION_NONE)
        return;
    if (act == KEY_ACTION_AIRMOUSE)
    {
        air_mouse_key_toggle();
        return;
    }
    if (act == KEY_ACTION_MOUSE)
    {
        if (k->keycode == EC_KC_WHEEL_UP)
        {
            ble_hid_mouse_scroll_up();
        }
        else if (k->keycode == EC_KC_WHEEL_DOWN)
        {
            ble_hid_mouse_scroll_down();
        }
        else
        {
            uint8_t bit = (k->keycode >= 0x01 && k->keycode <= 0x04) ? k->keycode : 0x01;
            mouse_button |= bit;
            g_click_hold = 1;          /* 15ms 内不许位移帧覆盖按键位(见 g_click_hold 注释) */
            ble_hid_mouse_button(mouse_button);
            rt_thread_mdelay(15);
            mouse_button &= (uint8_t)~bit;
            g_click_hold = 0;
            ble_hid_mouse_button(mouse_button);
        }
    }
    else if (act == KEY_ACTION_KEYBOARD || act == KEY_ACTION_MULTIMEDIA)
    {
        uint8_t send_mod = (act == KEY_ACTION_MULTIMEDIA) ? 0x00 : k->modifier;
        hid_key_press(send_mod, k->keycode);
        rt_thread_mdelay(15);
        hid_key_release(send_mod, k->keycode);
    }
    else if (act == KEY_ACTION_TOUCHPAD)
    {
        /* 12-19: 触摸板手势(EC 按下手势槽); 12-28: 每个 EC 块用自己的自定义轨迹卡 */
        touchpad_trigger(k->keycode, tp_card);
    }
}

static void ec_single_timeout_cb(void *param)
{
    (void)param;
    rt_mb_send(g_button_event_mb, (EC_SINGLE_VPIN_BASE << 8) | C_SINGLE_EVT);
}

/* main() 里创建 EC 按下单击判定定时器(与 C/L 定时器同窗宽, 仅 1 个实例) */
static void ec_gesture_timers_init(void)
{
    g_ec_gesture.pending = 0;
    g_ec_gesture.click_tick = 0;
    g_ec_gesture.timer = rt_timer_create("ecsng", ec_single_timeout_cb, RT_NULL,
                                         rt_tick_from_millisecond(C_GESTURE_DBL_WINDOW_MS),
                                         RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
}

void HAL_MspInit(void)
{
    BSP_IO_Init();
}

/* ============================================================================
 * 开机安全模式（仅 USB + OTA）—— 11-23
 * ============================================================================
 * 需求背景：现场出现过"OTA 刷进去之后设备卡住，蓝牙起不来、也没法再 OTA"的情况。
 * 用户在售后/自救场景里只能拆机线刷。这里给一条软出路：
 *
 *   **上电时按住滚轮中键不放** → 只启动 USB CDC + OTA 任务，蓝牙/音频/IMU/
 *   LED/编码器轮询全部不初始化，主线程进入空转。设备在电脑上就是一个串口，
 *   用上位机照常 OTA，刷完自动重启回正常模式。
 *
 * 退出方式：松开按键，重新上电即可（不做任何持久化，避免"进得去出不来"）。
 *
 * 为什么用滚轮中键：它是最不容易被误按的（需要专门按住），且上电时按它
 * 本来没有其他语义 —— bt_multi_boot_select() 只认 C1-C3 / L1-L3。
 * ========================================================================== */
/* ★ 11-23 安全模式标志：其它模块（尤其 power.c 的休眠线程）要据此跳过
 * 一切蓝牙调用 —— 安全模式下蓝牙栈【从未初始化】，任何 bt_interface_* 都会
 * 踩空指针（实测 mem manage fault: DACCVIOL, MMAR=0x386）。 */
volatile uint8_t g_boot_safe_mode = 0;

/* ★ v1.3.66 USB 麦克风模式（vk_settings usb_audio_mode==1）= 纯 USB 模式：
 * 开机直接不初始化蓝牙栈（射频不开、不广播、不扫描、不建链），键鼠改走 USB HID。
 * 其它模块（power.c 的待机/唤醒、ble_app.c/classic_hid.c 的公开入口）都据此把
 * 一切 bt_interface_* / sibles_* 调用挡在门外 —— 蓝牙栈从未初始化，碰了就踩空指针。
 * 模式切换（网页 0x08 / 串口 usba mode / 上位机）会写 Flash 后自动重启生效。 */
volatile uint8_t g_vk_bt_disabled = 0;

static int vk_boot_safe_mode_wanted(void)
{
    /* ★ 12-25: 检测已提前到 key_config_init()/power_init() 之前（安全模式最小化），
     * 不再依赖它们把引脚配好 —— 这里只手工把滚轮中键脚配成上拉输入（低有效），
     * 与 key_config.c 的 EC 键配置一致；检测完正常路径会被 key_config_init 重新配置（幂等）。 */
#ifndef BSP_EC_KEY_PIN
    return 0;
#else
    #ifdef BSP_EC_KEY_ACTIVE_HIGH
    HAL_PIN_Set(PAD_PA00 + BSP_EC_KEY_PIN, GPIO_A0 + BSP_EC_KEY_PIN, PIN_PULLDOWN, 1);
    rt_thread_mdelay(30);            /* 等上电抖动过去，避免插电瞬间毛刺误触发 */
    return (rt_pin_read(BSP_EC_KEY_PIN) != 0) ? 1 : 0;
    #else
    HAL_PIN_Set(PAD_PA00 + BSP_EC_KEY_PIN, GPIO_A0 + BSP_EC_KEY_PIN, PIN_PULLUP, 1);
    rt_thread_mdelay(30);            /* 等上电抖动过去，避免插电瞬间毛刺误触发 */
    return (rt_pin_read(BSP_EC_KEY_PIN) == 0) ? 1 : 0;
    #endif
#endif
}

int main(void)
{
    { extern const char *vk_fw_version(void);
      rt_kprintf("\n[BOOT] ==== VibeKey-F3 firmware %s ====\n", vk_fw_version()); }
    //rt_kprintf("[VibeKey-F3] Version 1.2v!\r\n");

    /* 11-13: BT 栈 DEBUG 日志的屏蔽改为**编译期**方案（详见 project/build_sf32lb52-vibekey_hcpu/rtconfig.h）：
     * 把 ULOG_OUTPUT_LVL 由 7(DBG) 调到 6(INFO)，ulog 内部直接丢弃 DEBUG 级，
     * 刷屏的 `[U-L]hid send interrupt report...` 就没了。
     * ⚠️ 本 SDK 的 RT-Thread 没有链接 ulog_tag_lvl_filter_set（运行时按 tag 过滤），
     *    所以只能用全局级别这一招；代价是其他模块的 DEBUG 也一并静音。 */
    /* boot ROM(USB下载检测)在 USBCR 遗留 USB_EN/DP_EN/DM_PD，PHY 白耗 ~3.6mA。
     * 在所有 init 之前立即关断，复制 usb_dc_low_level_deinit 序列。 */
    hwp_hpsys_cfg->USBCR &= ~(HPSYS_CFG_USBCR_DM_PD | HPSYS_CFG_USBCR_DP_EN | HPSYS_CFG_USBCR_USB_EN);
    hwp_hpsys_rcc->RSTR2 |= HPSYS_RCC_RSTR2_USBC;
    HAL_Delay_us(100);
    hwp_hpsys_rcc->RSTR2 &= ~HPSYS_RCC_RSTR2_USBC;
    HAL_RCC_DisableModule(RCC_MOD_USBC);

    /* ★ 12-25 安全模式检测提前到整个启动流程的最前面，并把 PM IDLE 锁提前到这里：
     *   · SDK low_power_init() 在 main 之前已注册 pm_policy；在按键/唤醒源配置完成前进
     *     idle 就可能掉进睡眠。先 request IDLE 把开机全程钉在 IDLE；
     *     - 安全模式：此锁常驻（不创建 power_init 的任何线程，也不会进深睡/降频）；
     *     - 正常路径：power_init() 会再 request 一次，返回后立刻 release 一次配平（引用计数），
     *       之后与原流程持有的锁数完全一致（60s 待机释放链路不受影响）。
     *   · 安全模式下直接走最小通道：跳过 mouse_bias_load / vk_mic_apply_defaults /
     *     PHY 诊断打印 / usb_log_init / power_init（无 bat_mon、sleep_w、rccal、按键唤醒源）/
     *     key_config_init / vk_settings / 手势定时器 / 自愈 —— 不读配置、不写 Flash、不碰蓝牙。 */
    rt_pm_request(PM_SLEEP_MODE_IDLE);

    int selfheal_failed = 0;
    if (vk_boot_safe_mode_wanted())
        vk_enter_safe_usb_ota(0);    /* 不返回 */

    /* ---- 以下为正常启动路径 ---- */
    /* 11-13: 先把上次存的零偏读出来 —— 开机/首次激活就有合理起点 */
    mouse_bias_load();

    /* 11-13: 麦克风链路默认增益（ADC 12→3dB 降底噪，AGC 18→22dB 补响度） */
    { extern void vk_mic_apply_defaults(void); vk_mic_apply_defaults(); }

    /* 诊断探针(排查上电随机高功耗)：清完 PHY 后回读 USBCR，确认 USB_EN/DP_EN/DM_PD 真正清零。
     * 若 leak=1 却无 Type-C 插入(PA44=0)，说明 boot-ROM 残留未清掉 → PHY 白耗 ~3.6mA → 上电态 ~5.1mA。 */
    {
        uint32_t _usbcr = hwp_hpsys_cfg->USBCR;
        int _leak = (_usbcr & (HPSYS_CFG_USBCR_USB_EN | HPSYS_CFG_USBCR_DP_EN | HPSYS_CFG_USBCR_DM_PD)) ? 1 : 0;
        rt_kprintf("[USB] PHY cleanup done: USBCR=0x%08X leak=%d (1=残余耗电~3.6mA)\n", _usbcr, _leak);
    }

    BOOT_T("start");
    /* ★ 11-24 控制台镜像到 USB：尽早接管，之后的 [BT]/[HID] 日志网页端都能看到。
     * 真正的 USB 发送由 dfu_device.c 里的转发线程门控（cdc_acm_init 之后才发）。 */
    { extern void usb_log_init(void); usb_log_init(); }
    power_init();
    rt_pm_release(PM_SLEEP_MODE_IDLE);   /* 配平 main 开头提前 request 的那一次（此后仍持有 power_init 的那一把） */
    BOOT_T("power_init");
    key_config_init();
    BOOT_T("key_config");

    /* ★ 11-23 开机安全模式：按住滚轮中键上电 → 只留 USB + OTA。
     * ★ 12-25 检测与分支已在 main 开头完成（最高优先级，早于一切外设/配置/Flash 访问）；
     * 这里只保留自愈失败时的兜底入口。 */
    {
        /* 12-25: vk_settings_init() —— 设备级设置（USB 音频模式等）只读不写。 */
        vk_settings_init();
        BOOT_T("vk_settings");
        /* ★ v1.3.66: USB 麦克风模式 → 本次开机完全不启动蓝牙（见 g_vk_bt_disabled 说明）。
         * 必须在 power_init() 的休眠线程/任何蓝牙调用之前可见：此处 power_init 已跑过但
         * 休眠线程要等 60s 才判定待机，且 power_enter_standby/power_resume_from_deep 也按本标志门控。
         * ★ 12-21: 开机默认模式改按 VBUS 判定 —— 插着 USB 开机默认进 USB 麦克风模式（纯 USB），
         * 没插则走原来的蓝牙模式；用户在界面槽位里显式选过蓝牙槽的偏好仍然优先（详见 vk_settings.h）。 */
        {
            int boot_vbus = usb_vbus_read();     /* 1=插着USB 0=没插 -1=读取失败(按没插处理) */
            extern int bt_multi_boot_key_pressed(void);
            int boot_key = bt_multi_boot_key_pressed();   /* 12-22: 开机按住蓝牙选槽/配对键(C1-C3/L1-L3) */
            vk_settings_boot_resolve_usb_audio_mode(boot_vbus > 0 ? 1 : 0, boot_key);
            g_vk_bt_disabled = (vk_settings_get_usb_audio_mode() == VK_USB_AUDIO_MODE_ON) ? 1 : 0;
            rt_kprintf("[BOOT] usb vbus=%d boot_key=%d -> usb_audio_mode=%s, bluetooth %s\n",
                       boot_vbus, boot_key,
                       g_vk_bt_disabled ? "ON(USB mic)" : "OFF",
                       g_vk_bt_disabled ? "DISABLED (radio/adv/scan never started; HID over USB)"
                                        : "enabled");
        }
        /* 09-05: C 键三手势单击判定定时器(依赖 key_config_init 后的 mailbox/定时器框架)
         * 09-07: L1/L2/L3 三键同样架构 —— 各建 3 个单击判定定时器
         * 09-07: EC 按下同样架构 —— 建 1 个单击判定定时器 */
        c_gesture_timers_init();
        l_gesture_timers_init();
        ec_gesture_timers_init();

        /* ★ 12-06: BLE 初始化之前先校验 app 镜像。
         * 逐字节对比 app 区和 DFU 源；发现不一致时先尝试原地修复尾部坏页，
         * 失败回退 bootloader 重拷；仍失败则进入下面的 USB+OTA 安全模式，
         * 避免带着坏镜像启动 BLE 后在 appm_add_svc 断言。 */
        selfheal_failed = (vk_selfheal_check() < 0) ? 1 : 0;
    }
    if (selfheal_failed)
        vk_enter_safe_usb_ota(1);    /* 不返回 */
    /* 三设备切换: 读 Flash 槽位存储 + 上电按键选择蓝牙槽位/模式(C1-C3=连接, L1-L3=配对) */
    bt_slot_init();
    BOOT_T("bt_slot");
    bt_multi_boot_select();
    if (!g_vk_bt_disabled) {
        app_bt_hid_init();
        BOOT_T("bt_hid_init");
    } else {
        rt_kprintf("[BOOT] USB mic mode: skip app_bt_hid_init (no BLE/classic stack, no advertising)\n");
        /* 12-21: USB 麦克风模式不启动蓝牙，但电池电量仍需周期采样，否则 CDC INFO 永远回 255
         * (上位机/网页都显示不出电量，低电量保护也失效)。hid_battery_report_ex 内对 BLE
         * 通知有连接保护，无蓝牙栈时仅更新电量变量，安全。 */
        extern void ble_app_init_battery_report(void);
        ble_app_init_battery_report();
    }

    /* RGB LED init */
    extern void rgb_led_init(void);
    rgb_led_init();
    /* 应用按键底光配置（需先 rgb_led_init 再 key_config_init 之后调用）*/
    extern void key_config_apply_rgb(void);
    key_config_apply_rgb();
    /* 三设备切换: RGB 就绪后启动当前槽位指示(连接=蓝闪 / 配对=黄闪)。
     * USB 麦克风模式下蓝牙关停、不会回连，不点槽位灯。 */
    if (!g_vk_bt_disabled)
        bt_multi_start_indication();
    extern void ble_led_service_init(void);
    ble_led_service_init();
    { extern void ble_ota_service_init(void); ble_ota_service_init(); }  /* 12-23: BLE OTA notify 线程/队列 */

    /* USB CDC + UAC1 一次性注册 + OTA 线程（接口/端点只注册一次，插拔只启停控制器）*/
    usb_init_once();
    vk_usb_audio_init();    /* USB 音频模式线程（默认关，仅 USB 在线且按键时打开采集） */
    BOOT_T("usb_init");

    /* 编码器 */
    {
        extern int enc_init(enc_callback_t cb);
        enc_init(enc_event_handler);
        /* 注册空闲态滚动唤醒回调: 编码器在空闲(停轮询)时由引脚边沿唤醒,
         * 回调令本状态机回到活跃(IMU 唤醒 + LIGHT + 紧连接). */
        enc_set_wake_callback(air_mouse_on_external_activity);
    }

    // extern void rgb_led_set_pixel(uint8_t index, uint32_t color);
    // extern void rgb_led_show(void);
    // extern void rgb_led_set_colors(uint32_t *colors, uint16_t count);
    // extern void rgb_led_set_color(uint32_t color);

    rt_thread_mdelay(100);

    /* 发送线程阻塞信号量(取代 2ms 轮询, 连接态空闲低功耗 B 关键) */
    g_mouse_sem = rt_sem_create("mse", 0, RT_IPC_FLAG_FIFO);

    {
        /* ★ 11-22 跟手优化: 优先级 16 → 11。
         * 16 低于 bts(12), 协议栈一忙(收发/维护/协商)鼠标线程就被压住,
         * 位移在 g_pending_dx/dy 里累积, 等轮到它时一次性打包发出 ——
         * 主观感受就是"粘一下再跳", 也就是"不跟手"。
         * 提到 11(略高于 bts) 后报文能及时出队; 单条报文只有 7~9 字节、
         * 100Hz 量级, 不会把协议栈饿死。若出现 BT 侧异常可回退到 16。 */
        rt_thread_t tid = rt_thread_create("mse_tx", mouse_send_thread, RT_NULL, 3072, 11, 10);
        if (tid) {
            /* ★ 1.3.12 注册进"待机挂起"表：DEEP 唤醒时由 power_resume_from_deep()
             * 统一 rt_thread_resume()。这样待机期间本线程不占用任何定时器，
             * 只剩按键(GPIO1)+RTC 闹钟能唤醒，才是真正的 tickless 待机。 */
            extern void power_register_suspend_thread(rt_thread_t t);
            power_register_suspend_thread(tid);
            rt_thread_startup(tid);
        }
    }

    /* 09-03 摇一摇: 信号量 + 发送线程。栈只用 512B(只发几个 HID 包), 优先级与
     * mse_tx 相同 —— 高于它也没意义(HID 发送本身受 BLE 连接事件节拍限制)。 */
    g_shake_sem = rt_sem_create("shake", 0, RT_IPC_FLAG_FIFO);

    {
        rt_thread_t tid = rt_thread_create("shake", shake_thread, RT_NULL, 1024, 16, 10);
        if (tid)
            rt_thread_startup(tid);
    }

    /* USB 插入检测（方案B）：并入充电检测 —— 判据 = 充电器 CHG_SR 的 VBUS_RDY 位，
     * 由 charge_poll_cb(1s) 在状态变化时唤醒 usb_vbus_thread 执行启停。
     * 不再使用 PA44 中断/去抖线程（见文件上方说明）。
     * 注：cdc_acm 接口/端点已由 usb_init_once() 注册，此处只起"启停决策"线程。
     * IMU 启动/关闭由 BLE 连接/断开事件回调直接驱动（见 ble_app.c 的
     * ble_hid_event_handler 的 CONNECTED/DISCONNECTED case 调 air_mouse_start/stop）。 */
    usb_sem = rt_sem_create("usbvbus", 0, RT_IPC_FLAG_FIFO);

    {
        /* 2.0.20: 1024->2048, list_thread 实测 max used 67%(全表最高),
         * 插拔 USB 的 start/stop 链深度不可控, 防下一个 enc_wk。 */
        rt_thread_t tid = rt_thread_create("usbvbus", usb_vbus_thread, RT_NULL, 2048, 16, 10);
        if (tid)
            rt_thread_startup(tid);
    }

    /* 12-19 触摸板模拟: 信号量 + 手势发送线程(触摸屏 HID 报告按时间轴逐帧发出,
     * 不占用主循环; 需在 BLE/经典 HID 服务初始化前起好线程, 首次触发时再判断 HID 就绪) */
    touchpad_init();

    extern ble_hid_env_t g_hid_env;
    rt_uint32_t key_value;

    /* 开局 CPU 降到 48MHz（广播/空闲无需 240MHz）。
     * HFP 音频激活时 SDK 自动 pm_scenario_start(AUDIO)→切回 240MHz，
     * 音频停止后回到 48MHz。 */
    /* ★★ 11-25 开机 USB 宽限期（3 秒）——放在 PM 降频**之前**，
     * 这样下面的降频判断能看到 usb_on=1 而跳过降频。
     * 踩过的坑：先 usb_start() 再 rt_pm_run_enter(MEDIUM_SPEED)，
     * 显式降频会 DisableDLL2 ⇒ USB 失去 48MHz 时钟而静默挂死；
     * 且此时主机可能已经开始枚举，之后再 disable/enable 会让它放弃重试，
     * 表现正是"OTA 之后串口没了，必须拔插一次"。
     * 放在这里：usb_start() 内部的 pm_scenario_start(UI) 会把频率重新顶回 HIGH_SPEED。
     * 目的：VBUS 检测在部分主机/线缆上不可靠（Mac 的 C 口、只有数据线的劣质线），
     * 所以开机无条件先跑 3 秒：
     *   · 有 DTR / 有数据 / VBUS 有电 ⇒ 保持
     *   · 三者皆无 ⇒ 关掉省电 */
    if (!usb_on)
        usb_start();
    g_usb_grace_active = 1;
    {
        rt_timer_t gt = rt_timer_create("usbgrace", usb_grace_end_cb, RT_NULL,
                                        rt_tick_from_millisecond(3000),
                                        RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
        if (gt) rt_timer_start(gt);
    }
    rt_kprintf("[USB] boot grace: forced ON for 3s (VBUS=%d)\n", usb_vbus_read());

    /* ★★ 11-25 实验性修正：**USB 在线时不降频**。
     * 证据：安全模式（完全不启动蓝牙/音频、也不执行本次降频）在 Win 和 Mac 上
     * 都能稳定跑 20+ 次交互；正常模式则 3~5 次后假死，且出现 R>C（复位后没重配）。
     * USB 的 48MHz 时钟源是 DLL2，而 MEDIUM_SPEED / 240MHz 切换都会动 DLL2 ——
     * 频繁切换足以在 USB 事务中途把时钟搅乱，引发"假复位"。
     * 因此：只要 USB 已经开着（插着线），就保持 HIGH_SPEED，不做这次降频。
     * 代价：插着 USB 时空载电流略高；拔掉后照常降频省电。 */
    if (!usb_on) {
        rt_pm_run_enter(PM_RUN_MODE_MEDIUM_SPEED);
        rt_kprintf("[POWER] CPU set to 48MHz (MEDIUM_SPEED), HFP bumps to 240MHz on demand\n");
    } else {
        rt_kprintf("[POWER] USB online -> keep HIGH_SPEED (no PM downshift)\n");
    }


    /* 音频省电：关 EQ（免提通话不需要音效处理）、降麦克风增益已在 power.c 覆写为 0dB */
    extern void bf0_audprc_eq_enable_offline(uint8_t is_enable);
    bf0_audprc_eq_enable_offline(0);
    rt_kprintf("[POWER] audio EQ disabled for power saving\n");
    /* 12-23: L3+C1/C2/C3 运行中切槽组合键 —— 触发后吞掉该 C 键整个按压周期的
     * 后续事件（PRESSED/RELEASED/CLICKED），避免把切槽键误发成普通按键。 */
    static uint8_t slot_combo_swallow_mask = 0;
    while (1)
    {
        /* 事件驱动：无按键时主线程阻塞在 mailbox，idle 线程得以运行、
         * 系统进入深睡。这是阶段1消除 50ms 轮询、让设备“能睡”的关键。 */
        if (rt_mb_recv(g_button_event_mb, &key_value, RT_WAITING_FOREVER) == RT_EOK)
        {
            /* ★ 1.3.15 任何按键/滚轮/编码器事件都算"用户在用"，刷新待机空闲计时 */
            { extern void air_mouse_note_activity(void); air_mouse_note_activity(); }
            /* 断连后按键唤醒再广播：让设备重新可被手机发现（阶段1低功耗配套）*/
            ble_app_wakeup_advertise();

            uint8_t pin = (key_value >> 8) & 0xFF;
            button_action_t action = key_value & 0xFF;

            /* ★ 2.0.19 P3: 编码器空闲唤醒伪事件(enc_wk 投递, 见 ENC_WAKE_MSG 定义)。
             * 在主循环上下文执行完整的 IMU/LIGHT/BLE/sniff 恢复 —— 编码器 1ms
             * 轮询已被 enc_wk 第一时间重启, 这里只补全上层状态机, 不追求即时性。
             * 必须放在所有按键/伪引脚分发之前, 0x7B/0x7D 不与任何真实/伪事件冲突。 */
            if (pin == ENC_WAKE_VPIN && action == ENC_WAKE_EVT) {
                air_mouse_set_active(1, 0);
                continue;
            }

            /* ★★★ 1.3.65 任何物理按键 = 用户明确要用 ⇒ 解除"经典回连已放弃"。
             * 现场（用户）：电脑关机 → 设备待机 → 电脑开机 → 按键，设备**不回连**。
             * 日志：
             *     [CLS] auto connect #1..(20/20) → res:13（page 超时）
             *     [CLS] gave up after 20 attempts, sleep until key
             *     之后按键只有 [HFP] 语音键按下但 HFP 未连，再无任何 auto connect。
             * 根因：PC 关机期间 20 次 page 全部失败 ⇒ g_cls_giveup=1（永久放弃）；
             * 而语音键那条路调的是 cls_autoconn_schedule()，不经过
             * bt_cls_autoconn_kick_user()，被 cb 里的 `if (g_cls_giveup) return;`
             * 直接挡掉 ⇒ 除非重启设备，否则永远连不回来。
             * 放在按键总入口，键盘键/语音键/鼠标键都能恢复。 */
            if (action == BUTTON_PRESSED || action == BUTTON_CLICKED) {
                extern void bt_cls_autoconn_kick_user(uint32_t delay_ms);
                bt_cls_autoconn_kick_user(300);
            }

            /* 09-05: 单击判定超时伪事件(手势模式专用, 见 c_gesture 注释)。
             * 1.3.29: 必须同时校验 action == C_SINGLE_EVT —— 只按 pin 范围判断会把
             * 共用该范围的真实事件(C/L/EC 伪引脚)误当超时事件吞掉。 */
            if (action == C_SINGLE_EVT && pin >= C_SINGLE_VPIN_BASE && pin <= C_SINGLE_VPIN_BASE + 2)
            {
                int idx = pin - C_SINGLE_VPIN_BASE;
                if (g_c_gesture[idx].pending)
                {
                    g_c_gesture[idx].pending = 0;
                    c_dispatch_gesture(idx, c_single_gesture_key(idx));   /* 手势模式单击(tap 块) */
                }
                continue;
            }
            /* 09-07: L 键单击判定超时伪事件(手势模式, 见 l_gesture 注释) */
            if (action == C_SINGLE_EVT && pin >= L_SINGLE_VPIN_BASE && pin <= L_SINGLE_VPIN_BASE + 2)
            {
                int idx = pin - L_SINGLE_VPIN_BASE;
                if (g_l_gesture[idx].pending)
                {
                    g_l_gesture[idx].pending = 0;
                    l_dispatch_gesture(idx, l_single_gesture_key(idx));   /* L 手势模式单击(l*_tap 块) */
                }
                continue;
            }
            /* 10-05: EC 按压滚动(手势模式: 按住旋钮旋转) —— 先【清零】EC 按下手势
             * 状态(单击判定窗 + 定时器), 再分发按压滚动动作。这样"按住旋钮旋转"
             * 松手时不会被识别成单击/双击/长按。抑制标志已由编码器回调置位。 */
            if (action == EC_SCROLL_EVT &&
                (pin == EC_VPIN_CW_PRESS || pin == EC_VPIN_CCW_PRESS))
            {
                g_ec_gesture.pending = 0;
                rt_timer_stop(g_ec_gesture.timer);
                ec_dispatch_press_gesture(pin == EC_VPIN_CW_PRESS
                                              ? key_config_get_ec_cw_press_key()
                                              : key_config_get_ec_ccw_press_key(),
                                          pin == EC_VPIN_CW_PRESS
                                              ? KEY_CONFIG_TP_CARD_EC_CW_PRESS
                                              : KEY_CONFIG_TP_CARD_EC_CCW_PRESS);
                continue;
            }
            /* 09-07: EC 按下单击判定超时伪事件(手势模式, 见 ec_gesture 注释) */
            if (action == C_SINGLE_EVT && pin == EC_SINGLE_VPIN_BASE)
            {
                if (g_ec_gesture.pending)
                {
                    g_ec_gesture.pending = 0;
                    /* 10-05: 本按压周期已发生按压滚动 -> 兜底不再触发单击
                     * (防"按压滚动事件因邮箱满被丢弃"时误触发) */
                    if (!g_ec_scroll_hold)
                        ec_dispatch_press_gesture(ec_press_single_gesture_key(), KEY_CONFIG_TP_CARD_EC_TAP);   /* EC 按下手势·单击(tap 块) */
                }
                continue;
            }

            rt_kprintf("[BTN] pin=%d event=%s\r\n", pin, action_name(action));

            int key_idx = -1;
            /* ⚠️ 引脚映射(实际宏定义, 见 boards/sf32lb52-vibekey/bsp_pinmux.c):
             * C1=25, C2=27, C3=32 (旧注释 27/32/25 是早期引脚, 勿再混淆) */
            if (pin == BSP_KEY_C1_PIN) key_idx = 0;   //0 //25
            else if (pin == BSP_KEY_C2_PIN) key_idx = 1;  //1 27
            else if (pin == BSP_KEY_C3_PIN) key_idx = 2; //2  32

#ifdef BSP_KEY_L3_PIN
            /* 12-23: L3+C 组合键触发后，L3 的 LONG_PRESSED/RELEASED/CLICKED 全部吞掉，
             * 直到 L3 松开(长按走 RELEASED，短按走 CLICKED)，不再发给新主机。 */
            if (pin == BSP_KEY_L3_PIN && slot_combo_swallow_l3)
            {
                rt_kprintf("[BTSLOT] swallow L3 %s (combo hold)\n", action_name(action));
                if (action == BUTTON_RELEASED || action == BUTTON_CLICKED)
                    slot_combo_swallow_l3 = 0;
                continue;
            }
#endif

            /* 12-23: 运行中快捷切槽 —— 按住 L3 再长按 C1/C2/C3(800ms)才切到槽 1/2/3。
             * 按下先预备并吞掉 PRESSED；短按(CLICKED/RELEASED)只取消、不切槽；
             * 满 800ms 收到 LONG_PRESSED 且 L3 仍按住才执行切槽。
             * 底层走 ble_app 的运行中切换：断旧链路 -> 原地换 BD_ADDR/IRK/键配置 ->
             * 立即广播/回连，全程不重启。 */
            if (key_idx >= 0)
            {
                uint8_t bit = (uint8_t)(1u << key_idx);
                if (action == BUTTON_PRESSED)
                {
                    slot_combo_swallow_mask &= (uint8_t)~bit;
                    slot_combo_arm_mask &= (uint8_t)~bit;
                    if (!g_vk_bt_disabled && rt_pin_read(BSP_KEY_L3_PIN) == 0)
                    {
                        slot_combo_arm_mask |= bit;
                        rt_kprintf("[BTSLOT] combo arm: L3+C%u, hold 800ms to switch\n", key_idx + 1);
                        { extern void ble_app_slot_switch_pre_sniff_exit(void);
                          ble_app_slot_switch_pre_sniff_exit(); }
                        continue;   /* 吞掉 PRESSED，等 LONG_PRESSED 或松开取消 */
                    }
                }
                if (slot_combo_arm_mask & bit)
                {
                    if (action == BUTTON_LONG_PRESSED && !g_vk_bt_disabled &&
                        rt_pin_read(BSP_KEY_L3_PIN) == 0)
                    {
                        uint8_t target_slot = (uint8_t)(key_idx + 1);
                        slot_combo_arm_mask &= (uint8_t)~bit;
                        rt_kprintf("[BTSLOT] hotkey(LONG): L3+C%u -> slot%u\n", target_slot, target_slot);
                        slot_combo_swallow_mask |= bit;
                        slot_combo_swallow_l3 = 1;
                        {
                            extern void ble_app_slot_switch_wake_early(void);
                            ble_app_slot_switch_wake_early();
                        }
                        /* 切槽前先把鼠标按键/拖拽状态清零，并向旧主机补发一帧“全松”零报告，
                         * 防止 L3 默认右键(或拖拽中其他按键)在旧电脑上一直保持按下。 */
                        mouse_button = 0x00;
                        g_click_hold = 0;
                        {
                            extern void ble_hid_mouse_release_all(void);
                            ble_hid_mouse_release_all();
                            rt_thread_mdelay(50);
                        }
                        bt_multi_hotkey_switch(target_slot);
                        continue;
                    }
                    if (action == BUTTON_CLICKED)
                        rt_kprintf("[BTSLOT] combo cancelled: L3+C%u short press\n", key_idx + 1);
                    if (action == BUTTON_CLICKED || action == BUTTON_RELEASED)
                    {
                        slot_combo_arm_mask &= (uint8_t)~bit;
                        slot_combo_swallow_mask &= (uint8_t)~bit;
                        { extern void ble_app_slot_switch_cancel_pre(void);
                          ble_app_slot_switch_cancel_pre(); }
                    }
                    continue;   /* 预备期间吞掉该 C 键所有事件，不发普通按键 */
                }
                if (slot_combo_swallow_mask & bit)
                {
                    if (action == BUTTON_CLICKED || action == BUTTON_RELEASED)
                        slot_combo_swallow_mask &= (uint8_t)~bit;
                    continue;
                }
            }

            /* 09-07: L1/L2/L3 手势模式提前截获 —— 手势模式下 L 键的 PRESSED 无
             * "按下即发"按住语义(忽略), CLICKED 进双击判定窗(未配双击则即时分发
             * 单击), LONG_PRESSED 即时分发一次 lng 动作(15ms 点按);
             * 常规模式走下方既有分支(完全不变)。 */
            {
                int li = -1;
                if (pin == BSP_KEY_L1_PIN) li = 0;
                else if (pin == BSP_KEY_L2_PIN) li = 1;
#ifdef BSP_KEY_L3_PIN
                else if (pin == BSP_KEY_L3_PIN) li = 2;
#endif
                if (li >= 0 && l_gesture_mode(li))
                {
                    if (action == BUTTON_CLICKED)
                    {
                        const key_config_t *dbl = key_config_get_l_dbl_key((uint8_t)li);
                        c_gesture_t *g = &g_l_gesture[li];
                        if (!dbl)
                        {
                            l_dispatch_gesture(li, l_single_gesture_key(li));
                        }
                        else
                        {
                            rt_tick_t now = rt_tick_get();
                            if (g->pending &&
                                (now - g->click_tick) <= rt_tick_from_millisecond(C_GESTURE_DBL_WINDOW_MS))
                            {
                                g->pending = 0;
                                rt_timer_stop(g->timer);
                                l_dispatch_gesture(li, dbl);    /* 双击 */
                            }
                            else
                            {
                                g->pending = 1;
                                g->click_tick = now;
                                rt_timer_start(g->timer);
                            }
                        }
                    }
                    else if (action == BUTTON_LONG_PRESSED)
                    {
                        /* 长按: 按住 800ms 触发一次 —— 按 lng 块 15ms 点按；
                         * 12-22: 若 lng 块是空中鼠标，则改为按住语义(长按激活=按下，松开关闭) */
                        const key_config_t *lk = key_config_get_l_lng_key((uint8_t)li);
                        if (lk && lk->action_type == KEY_ACTION_AIRMOUSE)
                        {
                            g_l_lng_air[li] = 1;
                            air_mouse_key_hold(1);
                            rt_kprintf("[AirMouse] gesture long-press ON (hold until release)\n");
                        }
                        else
                        {
                            l_dispatch_gesture(li, lk);
                        }
                    }
                    else if (action == BUTTON_RELEASED && g_l_lng_air[li])
                    {
                        g_l_lng_air[li] = 0;
                        air_mouse_key_hold(0);
                        rt_kprintf("[AirMouse] gesture long-press OFF (released)\n");
                    }
                    /* PRESSED: 手势模式无按住语义, 忽略 */
                    continue;
                }
            }

            /* 09-07: EC 按下手势模式提前截获 —— 与 L 键同策略: 手势模式下 EC 按下键
             * 的 PRESSED 无"按下即发"按住语义(忽略), CLICKED 进双击判定窗(未配双击则
             * 即时分发单击), LONG_PRESSED 即时分发一次 lng 动作(15ms 点按);
             * 常规模式走下方 BSP_EC_KEY_PIN 既有分支(完全不变, 中键直通等)。 */
            if (pin == BSP_EC_KEY_PIN && ec_press_gesture_mode())
            {
                /* 10-05: 本次按压周期内发生过"按压滚动" -> 单击/双击/长按一律不触发
                 * (用户需求: 只要是按压滚动了, 就把这些标志清零)。
                 * PRESSED/RELEASED 复位抑制标志(周期开始/结束)。 */
                if (action == BUTTON_PRESSED || action == BUTTON_RELEASED)
                {
                    g_ec_scroll_hold = 0;
                    /* 12-22: 手势长按空中鼠标: 松开=松开 */
                    if (action == BUTTON_RELEASED && g_ec_lng_air)
                    {
                        g_ec_lng_air = 0;
                        air_mouse_key_hold(0);
                        rt_kprintf("[AirMouse] gesture long-press OFF (released)\n");
                    }
                }
                else if (g_ec_scroll_hold)
                {
                    g_ec_gesture.pending = 0;          /* 吞掉本次单击/双击/长按 */
                    rt_timer_stop(g_ec_gesture.timer);
                }
                else if (action == BUTTON_CLICKED)
                {
                    const key_config_t *dbl = key_config_get_ec_press_dbl_key();
                    if (!dbl)
                    {
                        ec_dispatch_press_gesture(ec_press_single_gesture_key(), KEY_CONFIG_TP_CARD_EC_TAP);
                    }
                    else
                    {
                        rt_tick_t now = rt_tick_get();
                        if (g_ec_gesture.pending &&
                            (now - g_ec_gesture.click_tick) <= rt_tick_from_millisecond(C_GESTURE_DBL_WINDOW_MS))
                        {
                            g_ec_gesture.pending = 0;
                            rt_timer_stop(g_ec_gesture.timer);
                            ec_dispatch_press_gesture(dbl, KEY_CONFIG_TP_CARD_EC_DBL);    /* 双击 */
                        }
                        else
                        {
                            g_ec_gesture.pending = 1;
                            g_ec_gesture.click_tick = now;
                            rt_timer_start(g_ec_gesture.timer);
                        }
                    }
                }
                else if (action == BUTTON_LONG_PRESSED)
                {
                    /* 长按: 按住 800ms 触发一次 —— 按 lng 块 15ms 点按；
                     * 12-22: 若 lng 块是空中鼠标，则改为按住语义(长按激活=按下，松开关闭) */
                    const key_config_t *lk = key_config_get_ec_press_lng_key();
                    if (lk && lk->action_type == KEY_ACTION_AIRMOUSE)
                    {
                        g_ec_lng_air = 1;
                        air_mouse_key_hold(1);
                        rt_kprintf("[AirMouse] gesture long-press ON (hold until release)\n");
                    }
                    else
                    {
                        ec_dispatch_press_gesture(lk, KEY_CONFIG_TP_CARD_EC_LNG);
                    }
                }
                /* PRESSED / RELEASED: 手势模式无按住语义, 忽略 */
                continue;
            }

            /* KEY2 空中鼠标开关: 在 mailbox 中通过 BUTTON_CLICKED 切换.
             * 主循环已改 RT_WAITING_FOREVER 阻塞, 按键即时唤醒, 开关响应不受影响. */

            if (key_idx >= 0)
            {
                key_config_t *cfg = &key_config_get()->keys[key_idx];

                if (action == BUTTON_PRESSED)
                {
                    /* C1 语音开关键: 按下=开始语音(PTT)。
                     * ① 提前退出 HFP sniff(长时间空闲链路已进 ~500ms sniff, 不退则
                     *    SCO 建链慢/语音开头丢), 为 SCO 铺路(见 ble_app_exit_sniff_for_call);
                     * ② 当前语音(SCO)进行中按下 = 用户想结束语音. 键盘报告走 BLE,
                     *    SCO 期间射频被饿可能延迟/丢失(实测 11s 才送达) → 并行发
                     *    AT+BVRA=0 走 HFP 链路立即请求手机停 VF, 双通道兜底,
                     *    谁先到达谁生效. 开启语音时(C1 第一次按) SCO 未建立
                     *    g_sco_active=0, 不会误发. */
                    if (key_idx == 0) {
                        /* USB 音频模式（v1.3.70 起常开麦，免按键）：C1 不再控制麦克风采集，
                         * 仅上报按键状态；即使用户不按任何键，主机一开流就能收到麦克风声音。 */
                        vk_usb_audio_on_key(1);
                        ble_app_exit_sniff_for_call();
                        /* ★★ 12-03 语音键按下时**预建立音频链路**。
                         * 背景：C1 发一个快捷键给电脑，输入法收到后开始录音，
                         * 但 Windows 这时才去要麦克风(SCO)，建立要 1~2 秒
                         * ⇒ 开头几个字被吃掉。
                         * 位置很关键：挂在**物理键 C1** 上，与它映射成什么键无关 ——
                         * 用户把输入法快捷键改成 Ctrl/F13 也照样生效。
                         * （早先按"HID 码是 Alt"判断，改键后就会失效，已废弃。）
                         * 可现场关闭：串口 `vfpre 0`。 */
                        { extern volatile uint8_t g_sco_active;
                          extern void bt_hfp_prewarm_audio(void);
                          extern void bt_hfp_ensure_link(void);
                          /* USB 音频模式开启时不要预建立/预热 HFP SCO：那会抢占麦克风并让
                           * 声音误走蓝牙。C1 仅照常发 HID 快捷键，由主机打开 UAC 流。 */
                          if (vk_usb_audio_get_mode() != VK_USB_AUDIO_MODE_ON) {
                              bt_hfp_ensure_link();          /* HFP 断了先补连 */
                              if (!g_sco_active) bt_hfp_prewarm_audio();
                          } }
                        /* ⚠️ 08-26 定案: C1 按下【不再预切 sco_quiet】。曾加"语音开头
                         * 预切"(按下即把 BLE 拉到 40~80ms 给 SCO 让射频), 但按下时
                         * 无法预知是否真要开语音 —— 误按/非语音按下(HFP 已连场景)
                         * 同样拉宽 BLE → "按 C1 鼠标一卡一卡, 放下一会才正常"。
                         * 现改回由 SCO_CONNECTED 事件里切 sco_quiet(语音真正建立
                         * 后才拉宽): 按下 C1 完全无 BLE 副作用; 语音开头 BLE 高频
                         * 空事件(无数据流, HID 已被 g_sco_active 抑制)与 SCO 建链
                         * 共存影响小。 */
                        extern volatile uint8_t g_sco_active;
                        if (g_sco_active && vk_usb_audio_get_mode() != VK_USB_AUDIO_MODE_ON)
                            ble_app_hfp_deactivate_vf();
                    }
                    /* 12-23: 删除旧逻辑“按任意非空中鼠标的 C 键就顺手关空中鼠标”
                     * (`if (cfg->action_type != KEY_ACTION_AIRMOUSE && g_key2_active)
                     *   g_key2_active = 0;`)。
                     * 用户场景：空中鼠标已激活时误触 C3(默认 Backspace)，旧逻辑会把
                     * g_key2_active 清零，光标立刻停住；现在 C3 只发自己的按键动作，
                     * 不再影响空中鼠标激活状态。关闭仍由空中鼠标键单击/空闲超时负责。 */
                    /* 按下即亮：启用则显示配置色（按亮度缩放）；关闭则不亮 */
                    uint32_t press_color = 0x000000;
                    if (cfg->rgb_enabled)
                    {
                        /* ★ C1/C2/C3 亮度硬上限 15%（10-04 产品要求，硬件主动降低）。
                         * 钳亮度参数而非结果色：本行下面就是"按亮度缩放"，若在 rgb_led_show()
                         * 里再压一次就成了双重降幅（15% → 38 → 6 ≈ 2.4%，肉眼全黑）。
                         * 即使上位机存了 100，也在此被压到 15。 */
                        uint8_t bri = rgb_led_cap_brightness(cfg->rgb_brightness);
                        uint32_t r = ((uint32_t)cfg->rgb_r * bri) / 100;
                        uint32_t g = ((uint32_t)cfg->rgb_g * bri) / 100;
                        uint32_t b = ((uint32_t)cfg->rgb_b * bri) / 100;
                        press_color = (r << 16) | (g << 8) | b;
                    }
                    if (cfg->rgb_enabled && press_color != 0)
                        rgb_led_show_key_press(key_idx, press_color);

                    /* 09-05: 手势模式下按住即发改为手势分发(单击有 ~300ms 判定窗),
                     * 09-07: 常规/手势由上位机显式落盘模式判定(c_gesture_mode 读
                     * key_config_get_c_mode), 常规(直通)模式走"按下即发/松开即发"
                     * —— 无单击概念, 且【无视】双击/长按配置(存而不用):
                     * 键盘/多媒体=按住保持(down/up), 鼠标键位=按下
                     * 置位按住保持(拖拽), 滚轮=每按滚动一格(语义与 L1/L2/L3 直通一致)。
                     * 08-27 多键修复: 按下/释放用同一 modifier, 保证 held 集合
                     * 增删匹配。多媒体键按下时固定 modifier=0x00。 */
                    if (!c_gesture_mode(key_idx))
                    {
                    if (cfg->action_type == KEY_ACTION_MOUSE)
                    {
                        if (cfg->keycode == EC_KC_WHEEL_UP)
                            ble_hid_mouse_scroll_up();
                        else if (cfg->keycode == EC_KC_WHEEL_DOWN)
                            ble_hid_mouse_scroll_down();
                        else
                        {
                            uint8_t bit = (cfg->keycode == 0x01 || cfg->keycode == 0x02 || cfg->keycode == 0x04)
                                          ? cfg->keycode : 0x01;
                            mouse_button |= bit;
                            ble_hid_mouse_button(mouse_button);
                        }
                    }
                    else
                    {
                    uint8_t send_mod = (cfg->action_type == KEY_ACTION_MULTIMEDIA) ? 0x00 : cfg->modifier;
                    switch (cfg->action_type)
                    {
                    case KEY_ACTION_KEYBOARD:
                        hid_key_press(send_mod, cfg->keycode);
                        break;
                    case KEY_ACTION_MULTIMEDIA:
                        hid_key_press(send_mod, cfg->keycode);
                        break;
                    case KEY_ACTION_TOUCHPAD:
                        /* 12-19: 触摸板手势 —— 常规模式按下沿触发一次(松开不打断/不重复);
                         * 12-21 v2: C1/C2/C3 按 key_idx 使用各自卡片的独立触摸板参数。 */
                        touchpad_trigger(cfg->keycode, (uint8_t)key_idx);
                        break;
                    case KEY_ACTION_AIRMOUSE:
                        /* 12-21: C 键常规模式也可配空中鼠标(语义同 L1/EC 按下) */
                        air_mouse_key_event(action);
                        break;
                    default:
                        break;
                    }
                    }
                    }
                }
                else if (action == BUTTON_RELEASED)
                {
                    /* 松开即灭（底光为瞬时指示，空闲态全灭）；若该灯正被上位机接管，则恢复上位机颜色 */
                    rgb_led_key_release(key_idx);
                    /* 12-22: 手势长按空中鼠标: 松开=松开(关闭空中鼠标并释放鼠标按键) */
                    if (g_c_lng_air[key_idx]) {
                        g_c_lng_air[key_idx] = 0;
                        air_mouse_key_hold(0);
                        rt_kprintf("[AirMouse] gesture long-press OFF (released)\n");
                    }
                    if (key_idx == 0) {
                        /* C1 松开：进入 15ms 淡出 + 45ms 采集尾巴；若无主机开流则标记未就绪。 */
                        vk_usb_audio_on_key(0);
                        /* C1 松开: 仅当 BLE 参数确实处于宽间隔(被 sco_quiet 拉宽,
                         * 即语音中松开=结束语音)才发起收紧(绕过节流), 提前为
                         * SCO 断开铺路。
                         * ⚠️ 短按(非语音)场景: 参数本就在高频(7.5~15ms)——
                         * 【不发无谓的 conn param update 请求】: 协商过程(LL
                         * 控制流程 1~2s)本身会扰动链路, 撞上按完键继续移动的
                         * 鼠标 → "短按 C1 鼠标就一卡一卡"(08-26 实测定案)。 */
                        extern volatile uint16_t g_ble_cur_interval;
                        /* ⚠️ 必须同时要求"空中鼠标活跃"(2026-10-12 定案: 待机 +0.3mA 的根因)
                         * 本条的用途 = "语音中 sco_quiet 把 BLE 拉宽到 40~80ms, C1 松开时
                         * 提前收紧, 让语音结束后鼠标立刻跟手"。这只在【活跃】(鼠标真在用)
                         * 时才成立 —— 因为活跃态之后必然会走 active→idle, 由
                         * air_mouse_set_active(0) → ble_app_conn_param_relax_idle()
                         * 把连接参数放回宽间隔。
                         * 但【空闲态】BLE 本来就是宽间隔(relax 16~32 = 20~40ms), 同样满足
                         * `>20` ⇒ 空闲时按 C1 语音会被误收紧到 15ms; 而空闲态【不会再走
                         * active→idle 转换】(IDLE 分支的唤醒受 g_key2_active 门控, 而"进入
                         * 空闲"时刚好把 g_key2_active 清 0) ⇒ relax_idle() 永不触发
                         * ⇒ BLE 被永久钉在 15ms。
                         * 实测取证(apw dump 新增的 LINK 行):
                         *   语音前 ble_interval=30(37.5ms) → 语音后 ble_interval=12(15ms),
                         *   射频唤醒频率 26.7→66.7 次/秒, 电流 1.4-1.5 → 1.7-1.8mA,
                         *   且与 HDIV/bandgap/eSCO 全部无关(均已逐一证伪)。
                         * 加 air_mouse_is_active() 门控即消除这个不对称: 活跃时照旧收紧,
                         * 空闲时不动(BLE 保持宽间隔)。 */
                        if (g_ble_cur_interval > 20 && air_mouse_is_active())
                            ble_app_conn_param_tighten();
                    }
                    /* 08-27 多键修复: 释放单键(用与按下相同的 modifier),
                     * 不再全释放, 避免 C2+C3 同时按下时松开一个误放另一个。
                     * 松开即发"松开" —— 键盘/多媒体释放, 鼠标键位清位
                     * (按住拖拽松开才停); 滚轮无按住态无需释放。
                     * 手势模式 RELEASED 无按住语义(单击/双击/长按均为 15ms
                     * 点按, 已自含释放), 落到此处仅做常规键释放, 无副作用。 */
                    if (cfg->action_type == KEY_ACTION_MOUSE)
                    {
                        if (cfg->keycode != EC_KC_WHEEL_UP && cfg->keycode != EC_KC_WHEEL_DOWN)
                        {
                            uint8_t bit = (cfg->keycode == 0x01 || cfg->keycode == 0x02 || cfg->keycode == 0x04)
                                          ? cfg->keycode : 0x01;
                            mouse_button &= (uint8_t)~bit;
                            ble_hid_mouse_button(mouse_button);
                        }
                    }
                    else if (cfg->action_type == KEY_ACTION_KEYBOARD ||
                             cfg->action_type == KEY_ACTION_MULTIMEDIA)
                    {
                        uint8_t send_mod = (cfg->action_type == KEY_ACTION_MULTIMEDIA) ? 0x00 : cfg->modifier;
                        hid_key_release(send_mod, cfg->keycode);
                    }
                    else if (cfg->action_type == KEY_ACTION_AIRMOUSE)
                    {
                        /* 12-21: C 键常规模式空中鼠标松开沿(hold / tap_hold 模式需要) */
                        air_mouse_key_event(action);
                    }
                }
                else if (action == BUTTON_CLICKED)
                {
                    /* 09-05: 手势模式单击判定 —— SDK 对短按发 CLICKED(松开沿)。
                     * 窗口内第二次 CLICKED = 双击(取消单击定时器并分发双击);
                     * 否则记 pending + 重启 one-shot 定时器, 超时伪事件分发单击。
                     * 直通模式 CLICKED 到达时已按 PRESSED/RELEASED 处理完, 忽略。 */
                    if (c_gesture_mode(key_idx))
                    {
                        const key_config_t *dbl = key_config_get_c_dbl_key((uint8_t)key_idx);
                        c_gesture_t *g = &g_c_gesture[key_idx];
                        /* 09-06: 判定窗按需启用 —— 仅配置了"双击"动作的键才有 300ms 级
                         * 等待(区分双击的物理必要); 只配长按/单击的键, 单击即时分发。
                         * 09-07: 单击动作读独立 tap 块(与常规键 keys[] 分开)。 */
                        if (!dbl)
                        {
                            c_dispatch_gesture(key_idx, c_single_gesture_key(key_idx));
                        }
                        else
                        {
                            rt_tick_t now = rt_tick_get();
                            if (g->pending &&
                                (now - g->click_tick) <= rt_tick_from_millisecond(C_GESTURE_DBL_WINDOW_MS))
                            {
                                g->pending = 0;
                                rt_timer_stop(g->timer);
                                c_dispatch_gesture(key_idx, dbl);    /* 双击 */
                            }
                            else
                            {
                                g->pending = 1;
                                g->click_tick = now;
                                rt_timer_start(g->timer);
                            }
                        }
                    }
                    else if (cfg->action_type == KEY_ACTION_AIRMOUSE)
                    {
                        /* 12-21: 常规模式 + 空中鼠标: CLICKED 交给 air_mouse_key_event
                         * (单击切换靠 CLICKED 切换; hold/tap_hold 内部按需处理) */
                        air_mouse_key_event(action);
                    }
                }
                else if (action == BUTTON_LONG_PRESSED)
                {
                    /* 09-05: 手势模式长按 —— 按住 BUTTON_ADV_ACTION_CHECK_DELAY
                     * (proj.conf=800ms)时 SDK 发 LONG_PRESSED(按住期间, 每按一次)。
                     * 手势模式: 按 lng 块 15ms 点按一次(不经单击判定窗);
                     * C 键手势 lng 块 12-21 起也可配 AIRMOUSE(每触发切换一次)。
                     * 常规(直通)模式忽略(按住发送已由 PRESSED/RELEASED 管理, 空中鼠标除外)。 */
                    if (c_gesture_mode(key_idx))
                    {
                        const key_config_t *lk = key_config_get_c_lng_key((uint8_t)key_idx);
                        if (lk && lk->action_type == KEY_ACTION_AIRMOUSE)
                        {
                            /* 12-22: 手势长按空中鼠标 —— 长按激活=按住(按下即开)，松开关闭 */
                            g_c_lng_air[key_idx] = 1;
                            air_mouse_key_hold(1);
                            rt_kprintf("[AirMouse] gesture long-press ON (hold until release)\n");
                        }
                        else
                        {
                            c_dispatch_gesture(key_idx, lk);
                        }
                    }
                    else if (cfg->action_type == KEY_ACTION_AIRMOUSE)
                    {
                        /* 12-21: 常规模式 + 空中鼠标短按/长按(tap_hold)模式的 LONG_PRESSED 沿 */
                        air_mouse_key_event(action);
                    }
                }
            }
            else if (pin == BSP_KEY_L1_PIN)
            {
                /* 09-05: L1 动作可配置(默认 AIRMOUSE=历史行为: 空中鼠标开关)。
                 * 重映射为键盘/多媒体时按住发送(同 C 键), MOUSE 时鼠标键位保持,
                 * NONE 无动作 —— 注意此时空中鼠标将无法用 L1 开启(用户显式选择)。 */
                const key_config_t *lk = key_config_get_l1_key();
                uint8_t act = (lk && lk->action_type <= KEY_ACTION_TOUCHPAD)   /* 12-19: 加入 TOUCHPAD */
                              ? lk->action_type : KEY_ACTION_AIRMOUSE;
                if (act == KEY_ACTION_KEYBOARD || act == KEY_ACTION_MULTIMEDIA)
                {
                    uint8_t send_mod = (act == KEY_ACTION_MULTIMEDIA) ? 0x00 : lk->modifier;
                    if (action == BUTTON_PRESSED)
                        hid_key_press(send_mod, lk->keycode);
                    else if (action == BUTTON_RELEASED || action == BUTTON_CLICKED)
                        hid_key_release(send_mod, lk->keycode);
                }
                else if (act == KEY_ACTION_MOUSE)
                {
                    uint8_t bit = (lk->keycode == 0x01 || lk->keycode == 0x02 || lk->keycode == 0x04)
                                  ? lk->keycode : 0x01;
                    if (action == BUTTON_PRESSED) {
                        mouse_button |= bit;
                    } else if (action == BUTTON_RELEASED || action == BUTTON_CLICKED) {
                        mouse_button &= (uint8_t)~bit;
                    }
                    ble_hid_mouse_button(mouse_button);
                }
                else if (act == KEY_ACTION_TOUCHPAD)
                {
                    /* 12-19: 触摸板手势 —— 按下沿触发一次(松开忽略); 12-21 v2: L1 卡片参数 */
                    if (action == BUTTON_PRESSED)
                        touchpad_trigger(lk->keycode, KEY_CONFIG_TP_CARD_L1);
                }
                else if (act != KEY_ACTION_NONE)
                {
                    /* 空中鼠标: 按 air_mouse_mode 统一分发(toggle / hold / tap_hold) */
                    air_mouse_key_event(action);
                }   /* 09-05: act != NONE(空中鼠标默认路径) 包裹块收尾 */
            }
            else if (pin == BSP_KEY_L2_PIN)
            {
                /* 09-05: L2 快捷键可配置(上位机写入 l2_key)。
                 * - KEYBOARD/MULTIMEDIA: 按住发送(与 C1-C3 相同的 press/release 语义);
                 * - MOUSE(或历史默认): 鼠标按键位(默认左键), 按住保持;
                 * - NONE: 无动作。
                 * 位域维护(历史行为): 仅本键置位/清位, 互不影响; CLICKED(完整单击)
                 * 也清位, 避免"只发 CLICKED 没发 RELEASED"的边界下鼠标键永久卡住。
                 * 移动中按键位由发送线程按引脚电平直读反推(见 mouse 发送线程,
                 * 仅当 L2 仍是鼠标动作时才纳入)。 */
                const key_config_t *lk = key_config_get_l2_key();
                /* 12-19: 合法动作加入 TOUCHPAD(>MULTIMEDIA 枚举值, 需显式放行; 其余越界值仍回落鼠标) */
                uint8_t act = (lk && lk->action_type <= KEY_ACTION_TOUCHPAD)   /* 12-21: 含 AIRMOUSE(4) */
                              ? lk->action_type : KEY_ACTION_MOUSE;
                if (act == KEY_ACTION_AIRMOUSE)
                {
                    /* 12-21: L2 也可配空中鼠标(语义同 L1: 按 air_mouse_mode 分发) */
                    air_mouse_key_event(action);
                }
                else if (act == KEY_ACTION_KEYBOARD || act == KEY_ACTION_MULTIMEDIA)
                {
                    uint8_t send_mod = (act == KEY_ACTION_MULTIMEDIA) ? 0x00 : lk->modifier;
                    if (action == BUTTON_PRESSED)
                        hid_key_press(send_mod, lk->keycode);
                    else if (action == BUTTON_RELEASED || action == BUTTON_CLICKED)
                        hid_key_release(send_mod, lk->keycode);
                }
                else if (act == KEY_ACTION_MOUSE)
                {
                    /* 09-06: 滚轮动作(键码 5/6) —— 每次按下滚动一格 */
                    if (lk->keycode == EC_KC_WHEEL_UP || lk->keycode == EC_KC_WHEEL_DOWN) {
                        if (action == BUTTON_PRESSED) {
                            if (lk->keycode == EC_KC_WHEEL_UP) ble_hid_mouse_scroll_up();
                            else ble_hid_mouse_scroll_down();
                        }
                    } else {
                        uint8_t bit = (lk->keycode == 0x02 || lk->keycode == 0x04) ? lk->keycode : 0x01;
                        if (action == BUTTON_PRESSED) {
                            mouse_button |= bit;
                        } else if (action == BUTTON_RELEASED
                                 || action == BUTTON_CLICKED) {
                            mouse_button &= (uint8_t)~bit;
                        }
                        ble_hid_mouse_button(mouse_button);
                    }
                }
                else if (act == KEY_ACTION_TOUCHPAD)
                {
                    /* 12-19: 触摸板手势 —— 按下沿触发一次(松开忽略); 12-21 v2: L2 卡片参数 */
                    if (action == BUTTON_PRESSED)
                        touchpad_trigger(lk->keycode, KEY_CONFIG_TP_CARD_L2);
                }
            }
#ifdef BSP_KEY_L3_PIN
            else if (pin == BSP_KEY_L3_PIN) //mouse right
            {
                /* 09-05: L3 快捷键可配置 —— 分支结构与 L2 完全对称, 默认鼠标右键。 */
                const key_config_t *lk = key_config_get_l3_key();
                uint8_t act = (lk && lk->action_type <= KEY_ACTION_TOUCHPAD)   /* 12-21: 含 AIRMOUSE(4) */
                              ? lk->action_type : KEY_ACTION_MOUSE;
                if (act == KEY_ACTION_AIRMOUSE)
                {
                    /* 12-21: L3 也可配空中鼠标(语义同 L1: 按 air_mouse_mode 分发) */
                    air_mouse_key_event(action);
                }
                else if (act == KEY_ACTION_KEYBOARD || act == KEY_ACTION_MULTIMEDIA)
                {
                    uint8_t send_mod = (act == KEY_ACTION_MULTIMEDIA) ? 0x00 : lk->modifier;
                    if (action == BUTTON_PRESSED)
                        hid_key_press(send_mod, lk->keycode);
                    else if (action == BUTTON_RELEASED || action == BUTTON_CLICKED)
                        hid_key_release(send_mod, lk->keycode);
                }
                else if (act == KEY_ACTION_MOUSE)
                {
                    /* 09-06: 滚轮动作(键码 5/6) —— 每次按下滚动一格 */
                    if (lk->keycode == EC_KC_WHEEL_UP || lk->keycode == EC_KC_WHEEL_DOWN) {
                        if (action == BUTTON_PRESSED) {
                            if (lk->keycode == EC_KC_WHEEL_UP) ble_hid_mouse_scroll_up();
                            else ble_hid_mouse_scroll_down();
                        }
                    } else {
                        uint8_t bit = (lk->keycode == 0x01 || lk->keycode == 0x04) ? lk->keycode : 0x02;
                        if (action == BUTTON_PRESSED) {
                            mouse_button |= bit;
                        } else if (action == BUTTON_RELEASED || action == BUTTON_CLICKED) {
                            mouse_button &= (uint8_t)~bit;
                        }
                        ble_hid_mouse_button(mouse_button);
                    }
                }
                else if (act == KEY_ACTION_TOUCHPAD)
                {
                    /* 12-19: 触摸板手势 —— 按下沿触发一次(松开忽略); 12-21 v2: L3 卡片参数 */
                    if (action == BUTTON_PRESSED)
                        touchpad_trigger(lk->keycode, KEY_CONFIG_TP_CARD_L3);
                }
                }   /* L3 分支收尾(09-06 行替换时误吞, 补回) */
#endif
            else if (pin == BSP_EC_KEY_PIN) //mouse middle
            {
                /* 09-05: 编码器按下可配置 —— 默认鼠标中键(历史行为);
                 * KEYBOARD/MULTIMEDIA 按住发送; MOUSE 仅键位 1/2/4(有效性已由
                 * key_config_eckey_valid 保证); NONE 无动作。 */
                const key_config_t *k = key_config_get_ec_press_key();
                uint8_t act = (k && k->action_type <= KEY_ACTION_TOUCHPAD)   /* 12-19: 加入 TOUCHPAD */
                              ? k->action_type : KEY_ACTION_MOUSE;
                if (act == KEY_ACTION_AIRMOUSE)
                {
                    /* 09-06: 激活空中鼠标 —— 语义与 L1 完全一致(遵循 air_mouse_mode) */
                    air_mouse_key_event(action);
                }
                else if (act == KEY_ACTION_KEYBOARD || act == KEY_ACTION_MULTIMEDIA)
                {
                    uint8_t send_mod = (act == KEY_ACTION_MULTIMEDIA) ? 0x00 : k->modifier;
                    if (action == BUTTON_PRESSED)
                        hid_key_press(send_mod, k->keycode);
                    else if (action == BUTTON_RELEASED || action == BUTTON_CLICKED)
                        hid_key_release(send_mod, k->keycode);
                }
                else if (act == KEY_ACTION_MOUSE)
                {
                    /* 09-06: 按下手势也支持滚轮动作 —— 每次按下滚动一格 */
                    if (k->keycode == EC_KC_WHEEL_UP || k->keycode == EC_KC_WHEEL_DOWN) {
                        if (action == BUTTON_PRESSED) {
                            if (k->keycode == EC_KC_WHEEL_UP) ble_hid_mouse_scroll_up();
                            else ble_hid_mouse_scroll_down();
                        }
                    } else {
                        uint8_t bit = (k->keycode == 0x01 || k->keycode == 0x02) ? k->keycode : 0x04;
                        if (action == BUTTON_PRESSED) {
                            mouse_button |= bit;
                        } else if (action == BUTTON_RELEASED
                                 || action == BUTTON_CLICKED) {
                            mouse_button &= (uint8_t)~bit;
                        }
                        ble_hid_mouse_button(mouse_button);
                    }
                }
                else if (act == KEY_ACTION_TOUCHPAD)
                {
                    /* 12-19: 触摸板手势 —— 按下沿触发一次(松开忽略); 12-28: 按下常规独立轨迹卡 */
                    if (action == BUTTON_PRESSED)
                        touchpad_trigger(k->keycode, KEY_CONFIG_TP_CARD_EC_PRESS);
                }
            }
            else if (pin == EC_VPIN_CW || pin == EC_VPIN_CCW)
            {
                /* 09-05: 编码器旋转(虚拟引脚, 来自 enc_event_handler 的 mailbox 转发)。
                 * 鼠标键位: PRESSED/RELEASED 成对到达, 置位/清位发单击;
                 * 键盘/多媒体: CLICKED 到达, 按住 15ms 再释放(timer 线程不能延时,
                 * 借主循环上下文完成; 15ms 足够 host 识别一次按键)。 */
                const key_config_t *k = (pin == EC_VPIN_CW) ? key_config_get_ec_cw_key()
                                                            : key_config_get_ec_ccw_key();
                uint8_t act = (k && k->action_type <= KEY_ACTION_TOUCHPAD)   /* 12-19: 加入 TOUCHPAD */
                              ? k->action_type : KEY_ACTION_MOUSE;
                if (act == KEY_ACTION_AIRMOUSE)
                {
                    /* 09-06: 旋转一步 = 切换空中鼠标(旋转只有单击事件, 不参与长按判定;
                     * tap_hold 模式下同样按"短按"处理, 但 SUSTAINED 期间不打断按住) */
                    if (action == BUTTON_CLICKED)
                        air_mouse_key_rotation_toggle();
                }
                else if (act == KEY_ACTION_MOUSE)
                {
                    uint8_t bit = (k->keycode >= 0x01 && k->keycode <= 0x04) ? k->keycode : 0x01;
                    if (action == BUTTON_PRESSED) {
                        mouse_button |= bit;
                    } else if (action == BUTTON_RELEASED
                             || action == BUTTON_CLICKED) {
                        mouse_button &= (uint8_t)~bit;
                    }
                    ble_hid_mouse_button(mouse_button);
                }
                else if (act == KEY_ACTION_TOUCHPAD)
                {
                    /* 12-19: 旋转一格 = 触发一次触摸手势(编码器旋转只发 CLICKED)。
                     * 冷却期/上一条未发完时引擎直接丢弃(不排队), 快速连转不会补放旧手势。 */
                    if (action == BUTTON_CLICKED)
                        touchpad_trigger(k->keycode,
                                         (pin == EC_VPIN_CW) ? KEY_CONFIG_TP_CARD_EC_CW
                                                             : KEY_CONFIG_TP_CARD_EC_CCW);
                }
                else if (action == BUTTON_CLICKED)
                {
                    uint8_t send_mod = (act == KEY_ACTION_MULTIMEDIA) ? 0x00 : k->modifier;
                    hid_key_press(send_mod, k->keycode);
                    rt_thread_mdelay(15);
                    hid_key_release(send_mod, k->keycode);
                }
            }
        }
    }
}

/* ============================================================================
 * stilltest —— 静止噪声测量命令
 * ============================================================================
 * 用法：把设备【平放在桌上，别碰】，然后：
 *     msh /> stilltest 10
 * 它会强制保持陀螺开启 10 秒（否则静止 ~5s 就进 IDLE 关陀螺，数据冻结测不出来），
 * 结束后打印三轴的 min / max / **span** / mean：
 *     [STILL] x: min=... max=... span=... mean=... mdps
 * 判读：
 *     span < 100 mdps  ⇒ 传感器正常，漂移是算法/姿态问题
 *     span > 500 mdps  ⇒ 器件或供电有问题（纹波/焊接/地线），固件追不上
 */
int cmd_stilltest(int argc, char **argv)
{
    extern void air_mouse_set_active(int active, int cold);
    int secs = (argc > 1) ? atoi(argv[1]) : 10;
    if (secs <= 0) secs = 10;
    if (secs > 60) secs = 60;

    for (int i = 0; i < 3; i++) {
        g_still_min[i] = 0x7FFFFFFF;
        g_still_max[i] = -0x7FFFFFFF;
        g_still_sum[i] = 0;
    }
    g_still_n = 0;
    /* 空口调试时可能还没连主机、IMU 尚未初始化；先补启动再读寄存器，
     * 否则 g_lsm.i2c 为空会在 rt_mutex_take 处触发断言并弄挂 tshell。 */
    if (!g_imu_started) {
        extern void air_mouse_start(void);
        air_mouse_start();
    }
    if (!g_imu_started) {
        rt_kprintf("[STILL] IMU init failed\n");
        return -1;
    }
    air_mouse_set_active(1, 1);                 /* 强制开陀螺（必须在读寄存器之前） */
    {
        /* ⚠️ 一定要在开陀螺之后再读：空闲态驱动会把 CTRL2_G 写成 0x00，
         *    先读会看到 0x00 造成误导（已踩过）。
         * 期望 CTRL2_G = 0x54：ODR_G=0101(208Hz, 位[7:4]) + FS_G=01(±500dps, 位[3:2])。
         * （12-22 修正：旧代码/注释误写成 0x14，实际是 12.5Hz + ±500dps。）*/
        uint8_t ctrl1 = 0, ctrl2 = 0;
        lsm_reg_read(LSM_REG_CTRL1_XL, &ctrl1);
        lsm_reg_read(LSM_REG_CTRL2_G,  &ctrl2);
        rt_kprintf("[STILL] CTRL1_XL=0x%02X CTRL2_G=0x%02X (expect 0x54 = ODR_G:0101 208Hz + FS_G:01 500dps)\n",
                   ctrl1, ctrl2);
    }
    g_stilltest_frames = (uint16_t)(secs * 208); /* 208Hz */
    rt_kprintf("[STILL] start %ds, keep the device still...\n", secs);
    return 0;
}
/* ⚠️ 必须用 ALIAS：MSH_CMD_EXPORT 默认拿【函数名】当命令名，
 *    直接写 MSH_CMD_EXPORT(cmd_stilltest, ...) 注册出来的是 `cmd_stilltest`，
 *    敲 `stilltest` 会报 command not found（已实测踩过）。 */
MSH_CMD_EXPORT_ALIAS(cmd_stilltest, stilltest,
                     still test: measure gyro noise for N seconds);

/* btlog —— 开关 BT 栈的 DEBUG 日志（默认关，屏蔽 HID 报文刷屏）
 *   btlog 0  静音（默认）
 *   btlog 1  打开 [U-L]/[L-U] 原始报文，用于排查 HID 收发
 * 实现见 SDK bf0_bt_common.c 里 bt_log_output 的本地补丁。 */
int cmd_btlog(int argc, char **argv)
{
    extern unsigned char g_bt_log_dbg_en;
    int on = (argc > 1 && argv[1][0] == '1');
    g_bt_log_dbg_en = on ? 1 : 0;
    rt_kprintf("[LOG] BT debug -> %s\n", on ? "ON (spam)" : "OFF (quiet)");
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_btlog, btlog, toggle BT stack DEBUG log: btlog 0|1);

/* flush —— 运行时可调 HID 发送节拍，用来验证"回报率越高反而不跟手"
 *   flush 6   每 6ms 出一包（默认，≈166Hz 上限）
 *   flush 10  回到旧的 10ms 节拍（≈100Hz）
 *   flush 13  再低一点（≈76Hz，用户说这个节奏"挺顺"）
 * 原理：Windows 的指针平滑/弹道是按**每个报文**计算的。同样一段位移，
 * 拆成更多、更小的包时，系统侧可能反而走得少/更"糊" —— 这正是用户观察到的
 * "125Hz 反而不如 76Hz 顺"。所以先用这条命令实测，别凭感觉改。 */
int cmd_flush(int argc, char **argv)
{
    if (argc > 1) {
        int v = atoi(argv[1]);
        if (v < 0)  v = 0;
        if (v > 40) v = 40;
        g_mouse_flush_ms = (uint16_t)v;              /* 0 = 按通道自动 */
    }
    if (g_mouse_flush_ms == 0)
        rt_kprintf("[HID] flush = AUTO (classic %d/PC %d ms, ble %d ms)\n",
                   MOUSE_FLUSH_MS_CLASSIC, MOUSE_FLUSH_MS_CLASSIC_PC, MOUSE_FLUSH_MS_BLE);
    else
        rt_kprintf("[HID] flush = %d ms (max ~%d Hz)\n",
                   (int)g_mouse_flush_ms, 1000 / (int)g_mouse_flush_ms);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_flush, flush, set HID report interval ms 2~40);

/* hidtr —— 调试: 运行时覆盖 HID 通道 (不落盘, 重启恢复配置)
 *   hidtr 0 = 强制 BLE HOGP, hidtr 1 = 强制经典 HID, hidtr auto = 恢复配置 */
int cmd_hidtr(int argc, char **argv)
{
    extern int g_vk_hid_transport_override;
    extern uint8_t key_config_hid_transport(void);
    if (argc > 1) {
        if (!strcmp(argv[1], "0")) g_vk_hid_transport_override = 0;
        else if (!strcmp(argv[1], "1")) g_vk_hid_transport_override = 1;
        else if (!strcmp(argv[1], "auto") || !strcmp(argv[1], "-1")) g_vk_hid_transport_override = -1;
        else { rt_kprintf("usage: hidtr [0|1|auto]\n"); return 0; }
        extern void ble_app_reapply_conn_param_by_transport(void);
        ble_app_reapply_conn_param_by_transport();
    }
    extern ble_hid_env_t g_hid_env;
    extern volatile uint16_t g_ble_cur_interval;
    extern int ble_hid_mouse_use_ble(void);
    rt_kprintf("[HIDTR] eff=%s override=%d ble_conn=%d ms_ntf=%d interval=%u use_ble=%d\n",
               key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC ? "classic" : "ble",
               g_vk_hid_transport_override, (int)g_hid_env.is_connected,
               (int)g_hid_env.ms_ntf_enabled, (unsigned)g_ble_cur_interval,
               ble_hid_mouse_use_ble());
    extern uint32_t g_ble_ms_pace_waits, g_ble_ms_pace_timeouts, g_ble_ms_pace_wait_ms_sum;
    rt_kprintf("[HIDTR] pace waits=%u avg=%ums to=%u\n",
               (unsigned)g_ble_ms_pace_waits,
               (unsigned)(g_ble_ms_pace_waits ?
                          (g_ble_ms_pace_wait_ms_sum / g_ble_ms_pace_waits) : 0),
               (unsigned)g_ble_ms_pace_timeouts);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_hidtr, hidtr, debug: override HID transport 0=BLE 1=classic auto);

/* 12-23 清理: 原 amparam/jitlog/txlog 三组临时调试命令已移除，
 * 滤波/死区固定使用 MOUSE_OE_* / MOUSE_DZ_* 宏，不再保留运行时调参与采样缓冲。 */

/* sens —— 运行时覆盖鼠标灵敏度（立即生效，不用重烧）
 *   sens 0           恢复用 app 里的速度档位
 *   sens 0.00012      直接指定系数（当前三档是 0.000068 / 0.000136 / 0.000272）
 * 用来现场找"跟手但不飘"的点：先调到觉得跟手，再往回退一档，
 * 然后把这个数值告诉我，我写进 MOUSE_SENS_TABLE。 */
int cmd_sens(int argc, char **argv)
{
    if (argc > 1) {
        float v = (float)atof(argv[1]);
        if (v < 0.0f) v = 0.0f;
        if (v > 0.01f) v = 0.01f;
        g_sens_override = v;
    }
    rt_kprintf("[MOUSE] sens override = %.6f (0=use table, table=%0.6f/%.6f/%.6f)\n",
               (double)g_sens_override,
               (double)MOUSE_SENS_TABLE[0], (double)MOUSE_SENS_TABLE[1], (double)MOUSE_SENS_TABLE[2]);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_sens, sens, override mouse sensitivity 0=table);

/* mdbg —— 开关 IMU 回调里的诊断打印（[DRIFT]/[OUT]）
 *   默认 **关**：这些打印在数据就绪回调里同步输出，每次阻塞 5~15ms，
 *   会打乱 104Hz 帧节奏，直接表现为"鼠标慢半拍"。
 *   需要看数据时 `mdbg 1`，看完记得关掉。 */
int cmd_mdbg(int argc, char **argv)
{
    if (argc > 1) g_mouse_dbg = (argv[1][0] != '0');
    rt_kprintf("[DBG] mouse diag prints -> %s\n", g_mouse_dbg ? "ON (会拖慢鼠标)" : "OFF");
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_mdbg, mdbg, toggle IMU diag prints 0=off 1=on);

/* biasclr —— 清除 flash 里保存的零偏（**换 IMU 芯片后必须执行一次**）
 * 原因：flash 里存的是上一颗芯片的零偏，新芯片的零偏与之无关，
 * 差值可能有几百上千 mdps；启动时被当成"有效起点"直接用 ⇒ 一开始就漂。
 * 执行后：flash 记录失效 + 内存 bias 归零 + 标记无效
 *        ⇒ 下次连接/激活会重新采样，得到这颗芯片自己的零偏。 */
int cmd_biasclr(int argc, char **argv)
{
    extern int rt_flash_erase(unsigned int addr, unsigned int len);
    (void)argc; (void)argv;
    rt_flash_erase(MOUSE_BIAS_FLASH_ADDR, 0x1000);
    g_bias_x = g_bias_y = g_bias_z = 0;
    g_bias_valid = 0;
    g_bias_trusted = 0;
    memset(g_am_profiles, 0, sizeof(g_am_profiles));
    memset(g_am_profile_valid, 0, sizeof(g_am_profile_valid));
    g_am_active_profile = 0;
    g_am_use_basis = MOUSE_AM_MODE_GRAVITY;
    g_am_auto_allowed = 1;
    g_am_auto_wait_logged = 0;
    g_am_trim_cdeg = 0;
    am_roll_state_reset();
    bias_rec_last_x = 0x7FFFFFFF;
    g_amcal_state = AMCAL_IDLE;
    rt_kprintf("[AirMouse] stored bias + air-mouse calibration cleared\n");
    return 0;
}
/* slotsw —— 调试: 运行中直接切槽 (与 L3+C1/C2/C3 长按等效, 仅用于免按键验证) */
int cmd_slotsw(int argc, char **argv)
{
    if (argc < 2) { rt_kprintf("usage: slotsw <1|2|3>\n"); return 0; }
    int s = atoi(argv[1]);
    if (s < 1 || s > 3) { rt_kprintf("slotsw: bad slot %d\n", s); return 0; }
    rt_kprintf("[BTSLOT] slotsw -> %d\n", s);
    bt_multi_hotkey_switch((uint8_t)s);
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_slotsw, slotsw, debug: runtime switch slot <1|2|3>);

int cmd_bledisc(int argc, char **argv)
{
    (void)argc; (void)argv;
    extern int ble_app_debug_ble_disconnect(void);
    ble_app_debug_ble_disconnect();
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_bledisc, bledisc, debug: disconnect current BLE link once);

MSH_CMD_EXPORT_ALIAS(cmd_biasclr, biasclr, clear stored gyro bias after IMU swap);

/* rz —— 手动重新归零（执行时保持设备不动约 0.25 秒）
 * 用途：零偏跳变导致光标持续单向漂移时，手动拉回来。
 * 复用激活采样的滑动窗口逻辑：采样期间不输出位移，采到就一次性定 bias。 */
int cmd_rz(int argc, char **argv)
{
    (void)argc; (void)argv;
    g_bias_cap_left = MOUSE_BIAS_CAP_MAX_FRAMES;
    g_bias_cap_idx = 0;
    g_bias_cap_n = 0;
    g_bias_trusted = 0;
    rt_kprintf("[AirMouse] re-zero started, keep still ~0.25s...\n");
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_rz, rz, re-zero gyro bias while holding still);

/* amcal —— 空中鼠标姿态基校准 / 配置
 *   amcal                 按当前姿态开始校准(静止 -> 右划一次 -> 上划一次)
 *   amcal abort           中止当前校准
 *   amcal status          查看当前模式/槽位/基向量
 *   amcal use 0|1         0=旧重力映射; 1=使用当前槽位的校准基
 *   amcal prof 0|1        选择当前槽位(两套 profile)
 *   amcal clear [0|1|all] 清除槽位校准(默认当前槽位)
 * 校准数据与零偏同页持久化(MBS2), 掉电不丢。 */
static void amcal_print_status(void)
{
    int valid = g_am_profile_valid[g_am_active_profile] ? 1 : 0;
    rt_kprintf("[AMCAL] state=%d mode=%s profile=%u valid=%d auto=%s trim=%.2f deg\n",
               (int)g_amcal_state,
               (g_am_use_basis == MOUSE_AM_MODE_BASIS) ? "basis" : "gravity",
               (unsigned)g_am_active_profile, valid,
               g_am_auto_allowed ? "on" : "off",
               (double)g_am_trim_cdeg * 0.01);
    if (valid) {
        am_basis_t *b = &g_am_profiles[g_am_active_profile];
        rt_kprintf("[AMCAL] ex=(%.3f,%.3f,%.3f) ey=(%.3f,%.3f,%.3f) gain=(%.2f,%.2f)\n",
                   (double)b->ex[0], (double)b->ex[1], (double)b->ex[2],
                   (double)b->ey[0], (double)b->ey[1], (double)b->ey[2],
                   (double)b->gain_x, (double)b->gain_y);
        rt_kprintf("[AMCAL] roll_ref=%s %.1f deg; runtime roll=%.1f deg\n",
                   b->roll_valid == 1.0f ? "grav" : "gyro-only",
                   (double)(b->roll_ref * 57.29578f),
                   (double)(g_am_roll * 57.29578f));
    }
    for (int i = 0; i < AM_BASIS_PROFILE_NUM; i++)
        rt_kprintf("[AMCAL] profile[%d] valid=%u\n", i, (unsigned)g_am_profile_valid[i]);
}

int cmd_amcal(int argc, char **argv)
{
    if (argc <= 1) {
        amcal_start();
        return 0;
    }
    if (strcmp(argv[1], "abort") == 0) {
        if (g_amcal_state != AMCAL_IDLE) {
            g_amcal_state = AMCAL_IDLE;
            air_mouse_clear_motion_state();
        }
        g_amcal_last_result = 0;
        rt_kprintf("[AMCAL] aborted\n");
        return 0;
    }
    if (strcmp(argv[1], "status") == 0) {
        amcal_print_status();
        return 0;
    }
    if (strcmp(argv[1], "use") == 0 && argc > 2) {
        int use;
        if (strcmp(argv[2], "1") == 0 || strcmp(argv[2], "basis") == 0) use = 1;
        else if (strcmp(argv[2], "0") == 0 || strcmp(argv[2], "gravity") == 0) use = 0;
        else { rt_kprintf("usage: amcal use 0|1\n"); return -1; }
        if (use && !g_am_profile_valid[g_am_active_profile]) {
            rt_kprintf("[AMCAL] profile %u has no calibration; run `amcal` first\n",
                       (unsigned)g_am_active_profile);
            return -1;
        }
        g_am_use_basis = use ? MOUSE_AM_MODE_BASIS : MOUSE_AM_MODE_GRAVITY;
        g_am_auto_allowed = use ? 1 : 0;   /* 显式 use 0 = 关闭自动基, 保留旧重力映射用于对比 */
        g_am_auto_wait_logged = 0;
        am_roll_state_reset();
        air_mouse_clear_motion_state();
        mouse_store_save(1);
        amcal_print_status();
        return 0;
    }
    if (strcmp(argv[1], "prof") == 0 && argc > 2) {
        int p = atoi(argv[2]);
        if (p < 0 || p >= AM_BASIS_PROFILE_NUM) {
            rt_kprintf("usage: amcal prof 0|1\n");
            return -1;
        }
        g_am_active_profile = (uint8_t)p;
        if (!g_am_profile_valid[g_am_active_profile])
            g_am_use_basis = MOUSE_AM_MODE_GRAVITY;   /* 空槽位: 回到重力/自动基入口 */
        am_roll_state_reset();
        air_mouse_clear_motion_state();
        mouse_store_save(1);
        amcal_print_status();
        return 0;
    }
    if (strcmp(argv[1], "clear") == 0) {
        int which = g_am_active_profile;
        if (argc > 2) {
            if (strcmp(argv[2], "all") == 0) which = -1;
            else which = atoi(argv[2]);
        }
        if (which < -1 || which >= AM_BASIS_PROFILE_NUM) {
            rt_kprintf("usage: amcal clear [0|1|all]\n");
            return -1;
        }
        for (int i = 0; i < AM_BASIS_PROFILE_NUM; i++) {
            if (which == -1 || which == i) {
                memset(&g_am_profiles[i], 0, sizeof(g_am_profiles[i]));
                g_am_profile_valid[i] = 0;
            }
        }
        if (!g_am_profile_valid[g_am_active_profile])
            g_am_use_basis = MOUSE_AM_MODE_GRAVITY;
        g_am_auto_allowed = 1;   /* 清除后允许自动基重新生成 */
        g_am_auto_wait_logged = 0;
        am_roll_state_reset();
        air_mouse_clear_motion_state();
        mouse_store_save(1);
        rt_kprintf("[AMCAL] cleared %s\n", which == -1 ? "all" : (which == 0 ? "0" : "1"));
        amcal_print_status();
        return 0;
    }
    rt_kprintf("usage: amcal [abort|status|use 0|1|prof 0|1|clear 0|1|all]\n");
    return -1;
}
MSH_CMD_EXPORT_ALIAS(cmd_amcal, amcal, air-mouse pose calibration and profile control);

/* 上位机 CONF_CMD_AIR_CAL (0x0B) 入口: 复用手动校准状态机/存储。
 *   op 0=查询状态, 1=开始校准(静止→右划→上划), 2=中止, 3=清除手动校准并恢复自动基
 * 回包 8 字节: [0]=执行结果(0成功 1失败 2已在校准中 4未知op)
 *              [1]=状态(0空闲 1采零偏 2等待动作 3采样动作 4等待回中静置)
 *              [2]=当前动作(0=右 1=上) [3]=profile [4]=该槽位校准有效
 *              [5]=模式(0重力/自动 1校准基) [6]=上次校准结果(0无 1成功 2失败) [7]=保留 */
int air_mouse_cal_conf_cmd(uint8_t op, uint8_t *out, int out_len)
{
    int rc = 0;
    if (op == 1) {
        if (g_amcal_state != AMCAL_IDLE) {
            rc = 2;
        } else if (amcal_start() != 0) {
            rc = 1;
        }
    } else if (op == 2) {
        if (g_amcal_state != AMCAL_IDLE) {
            g_amcal_state = AMCAL_IDLE;
            g_amcal_onset = g_amcal_quiet = g_amcal_total = 0;
            air_mouse_clear_motion_state();
        }
        g_amcal_last_result = 0;
    } else if (op == 3) {
        if (g_amcal_state != AMCAL_IDLE) {
            g_amcal_state = AMCAL_IDLE;
            air_mouse_clear_motion_state();
        }
        memset(&g_am_profiles[g_am_active_profile], 0,
               sizeof(g_am_profiles[g_am_active_profile]));
        g_am_profile_valid[g_am_active_profile] = 0;
        g_am_use_basis = MOUSE_AM_MODE_GRAVITY;
        g_am_auto_allowed = 1;
        g_am_auto_wait_logged = 0;
        g_amcal_last_result = 0;
        am_roll_state_reset();
        air_mouse_clear_motion_state();
        mouse_store_save(1);
    } else if (op != 0) {
        rc = 4;
    }
    if (out && out_len >= 8) {
        out[0] = (uint8_t)rc;
        out[1] = (uint8_t)g_amcal_state;
        out[2] = g_amcal_stroke;
        out[3] = g_am_active_profile;
        out[4] = g_am_profile_valid[g_am_active_profile] ? 1 : 0;
        out[5] = (g_am_use_basis == MOUSE_AM_MODE_BASIS) ? 1 : 0;
        out[6] = g_amcal_last_result;
        out[7] = 0;
    }
    return rc;
}

/* amtrim —— 空中鼠标轴系微调角（修正平放左右划光标轻微斜线，典型 1~2°）
 *   amtrim                查看当前 trim 角
 *   amtrim cal [ms]       自动采集: 保持平放左右来回移动 (默认 4s), 拟合斜率并保存
 *   amtrim <deg>          手动设置角度(度, -15~+15), 例如 amtrim -1.8
 *   amtrim clear          清零
 * 原理: 平放时的固定斜线来自加速度零偏/陀螺交叉轴/握持倾角的合成，等效于输出
 * 坐标相对屏幕旋转了一个小角度。这里只做输出二维旋转，不改变幅度/正交流程；
 * 存在 MBS2 reserved[1..2] (0.01° 单位)，掉电不丢。 */
int cmd_amtrim(int argc, char **argv)
{
    extern void air_mouse_set_active(int active, int cold);
    if (argc <= 1) {
        rt_kprintf("[AMTRIM] trim=%.2f deg (range +-%.0f, 0=off)\n",
                   (double)g_am_trim_cdeg * 0.01, (double)(AM_TRIM_MAX_CDEG / 100));
        rt_kprintf("usage: amtrim cal [ms] | amtrim <deg> | amtrim clear\n");
        return 0;
    }
    if (strcmp(argv[1], "clear") == 0) {
        g_am_trim_cdeg = 0;
        int saved = mouse_store_save(1);
        rt_kprintf("[AMTRIM] cleared (%s)\n", saved ? "saved" : "save failed, RAM only");
        return 0;
    }
    if (strcmp(argv[1], "cal") == 0) {
        int ms = (argc > 2) ? atoi(argv[2]) : 4000;
        if (ms < 1500) ms = 1500;
        if (ms > 6000) ms = 6000;
        uint16_t frames = (uint16_t)((ms * 208) / 1000);
        if (!g_imu_started) {
            extern void air_mouse_start(void);
            air_mouse_start();
        }
        air_mouse_set_active(1, 0);
        g_trim_sxx = 0.0f; g_trim_sxy = 0.0f; g_trim_cal_cnt = 0;
        g_trim_cal_left = frames;
        rt_kprintf("[AMTRIM] cal start ~%dms: keep flat and move LEFT-RIGHT now...\n", ms);
        rt_tick_t t0 = rt_tick_get();
        while (g_trim_cal_left > 0) {
            rt_thread_mdelay(10);
            if ((rt_tick_get() - t0) > rt_tick_from_millisecond((uint32_t)ms + 3000u)) {
                g_trim_cal_left = 0;
                rt_kprintf("[AMTRIM] timeout: air mouse not active?\n");
                return 0;
            }
        }
        uint16_t cnt = g_trim_cal_cnt;
        float sxx = g_trim_sxx, sxy = g_trim_sxy;
        if (cnt < 40 || sxx < 1.0f) {
            rt_kprintf("[AMTRIM] FAIL: not enough left-right motion (frames=%u), keep old trim=%.2f deg\n",
                       (unsigned)cnt, (double)g_am_trim_cdeg * 0.01);
            return 0;
        }
        float k = sxy / sxx;
        float deg = atanf(k) * 57.29578f;
        if (deg > (float)(AM_TRIM_MAX_CDEG / 100) || deg < -(float)(AM_TRIM_MAX_CDEG / 100)) {
            rt_kprintf("[AMTRIM] FAIL: slope %.2f deg exceeds +-%d deg (move horizontally, not diagonally)\n",
                       (double)deg, AM_TRIM_MAX_CDEG / 100);
            return 0;
        }
        int32_t cdeg = (int32_t)(deg * 100.0f + (deg >= 0.0f ? 0.5f : -0.5f));
        g_am_trim_cdeg = (int16_t)cdeg;
        int saved = mouse_store_save(1);
        rt_kprintf("[AMTRIM] OK raw slope=%+.2f deg -> trim=%+.2f deg (%s, n=%u)\n",
                   (double)deg, (double)g_am_trim_cdeg * 0.01,
                   saved ? "saved" : "save failed, RAM only", (unsigned)cnt);
        return 0;
    }
    float deg = (float)atof(argv[1]);
    if (deg < -(float)(AM_TRIM_MAX_CDEG / 100) || deg > (float)(AM_TRIM_MAX_CDEG / 100)) {
        rt_kprintf("[AMTRIM] angle must be within +-%d deg\n", AM_TRIM_MAX_CDEG / 100);
        return -1;
    }
    g_am_trim_cdeg = (int16_t)(deg * 100.0f + (deg >= 0.0f ? 0.5f : -0.5f));
    int saved = mouse_store_save(1);
    rt_kprintf("[AMTRIM] trim=%+.2f deg (%s)\n",
               (double)g_am_trim_cdeg * 0.01, saved ? "saved" : "save failed, RAM only");
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_amtrim, amtrim, air-mouse output axis trim (slope correction));

/* amclutch —— 运行时 clutch 开关(按键长按 L1 也会触发; 命令行便于台架验证) */
int cmd_amclutch(int argc, char **argv)
{
    if (argc > 1) {
        air_mouse_clutch_set(atoi(argv[1]) != 0);
    }
    rt_kprintf("[AirMouse] clutch=%d\n", air_mouse_clutch_get());
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_amclutch, amclutch, pause/resume air-mouse motion (clutch));

/* ============================================================================
 * rd —— 读内存（11-21）
 * ============================================================================
 * 用途：确认"设备 flash 里的字节是否真的等于我们编译出来的镜像"。
 * 崩溃日志里 pc=0x12099a8a 处本该是合法指令 `bl bt_log_output`，却报了
 * UNDEFINSTR —— 只有"镜像内容与 ELF 不一致"能解释。用它读回该地址比对。
 *
 * 用法：rd 0x12099a80 [16]
 *   默认 16 字节，按 32 位字输出（与 RT-Thread md 格式一致）。
 * ========================================================================== */
int cmd_rd(int argc, char **argv)
{
    if (argc < 2) {
        rt_kprintf("usage: rd <addr> [bytes]   e.g. rd 0x12099a80 16\n");
        return 0;
    }
    uint32_t addr = (uint32_t)strtoul(argv[1], RT_NULL, 0);
    int len = (argc > 2) ? atoi(argv[2]) : 16;
    if (len <= 0) len = 16;
    if (len > 256) len = 256;

    /* 只允许读 flash / SRAM 这两个安全区，避免误读外设寄存器触发总线错误 */
    uint32_t end = addr + (uint32_t)len;
    int in_flash = (addr >= 0x12000000u && end <= 0x12800000u);
    int in_sram  = (addr >= 0x20000000u && end <= 0x20060000u);
    if (!in_flash && !in_sram) {
        rt_kprintf("[RD] 地址范围不安全: 0x%08x~0x%08x (只允许 flash 0x12000000+ / SRAM 0x20000000+)\n",
                   addr, end);
        return 0;
    }

    const uint32_t *p = (const uint32_t *)addr;
    for (int i = 0; i < len; i += 16) {
        rt_kprintf("%08x:", addr + i);
        int n = (len - i >= 16) ? 4 : ((len - i + 3) / 4);
        for (int k = 0; k < n; k++) rt_kprintf(" %08x", p[(i >> 2) + k]);
        rt_kprintf("\n");
    }
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_rd, rd, read memory: rd <addr> [bytes]);
