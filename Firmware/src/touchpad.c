/* touchpad.c —— 触摸板模拟: HID 触摸屏手势引擎（12-19）
 * 设计说明/参数/边界处理总览见 touchpad.h 文件头, 这里只记实现要点。
 *
 * 时间轴(一次手势):
 *   滑动: DOWN(start) --hold_ms--> MOVE x steps(每 step_ms 一帧, 线性插值)
 *         --step_ms--> UP(end)
 *   点击: DOWN(center) --tap_ms--> UP(center)
 *   DOWN/MOVE: contact_count=1, tip=1, in_range=1, contact_id=0
 *   UP       : contact_count=0, tip=0, in_range=0, contact_id=0 (坐标保持最后一帧)
 * 报告编码与发送在 ble_hid.c(ble_hid_touch_report), 本文件只管"什么时候发什么坐标"。
 */
#include "rtthread.h"
#include <string.h>
#include <stdlib.h>
#include "key_config.h"
#include "ble_hid.h"
#include "touchpad.h"

/* HID 坐标空间: 逻辑最小值 0, 最大值 32767(见描述符 Logical Maximum 32767) */
#define TP_COORD_MAX   32767

/* 手势轨迹安全边: 起点/终点都留在屏幕 [5%, 95%] 内, 不贴边 */
#define TP_EDGE_PCT    5

/* ---- 状态 ---- */
static rt_sem_t   s_tp_sem    = RT_NULL;
static rt_thread_t s_tp_thread = RT_NULL;
static volatile uint8_t  s_tp_busy    = 0;   /* 1=已受理一条手势(排队中或发送中) */
static volatile uint8_t  s_tp_pending = 0;   /* 待发送的手势码(0=无) */
static volatile uint8_t  s_tp_abort   = 0;   /* 中止请求: 发送线程看到后立刻停并补发抬起 */
static rt_tick_t  s_tp_last_end = 0;         /* 上一条手势结束时刻(tick), 冷却基准 */
static uint16_t   s_tp_seq = 0;              /* 手势流水号(日志用) */
static uint8_t    s_tp_last_rc = 0;          /* 最近一次 touchpad_trigger 的返回码 */
static uint8_t    s_tp_last_tip = 0;         /* 最近一帧是否按下(日志/状态用) */
static uint16_t   s_tp_last_x = 0, s_tp_last_y = 0;
static key_config_tp_params_t s_tp_prof;     /* 12-21 v2: 触发瞬间的卡片参数快照 */

typedef struct {
    uint16_t x0, y0, x1, y1;   /* 起点/终点坐标(0..32767) */
    uint8_t  step_ms;          /* 滑动帧间隔 */
    uint16_t tap_ms;           /* 点击保持时长 */
    uint16_t hold_ms;          /* 按下后起始停留 */
    uint16_t steps;            /* 滑动移动帧数(不含开头 DOWN 与结尾 UP) */
} tp_plan_t;

const char *touchpad_gesture_name(uint8_t gesture)
{
    switch (gesture)
    {
    case KEY_CONFIG_TP_GESTURE_UP:    return "up";
    case KEY_CONFIG_TP_GESTURE_DOWN:  return "down";
    case KEY_CONFIG_TP_GESTURE_LEFT:  return "left";
    case KEY_CONFIG_TP_GESTURE_RIGHT: return "right";
    case KEY_CONFIG_TP_GESTURE_TAP:   return "tap";
    case KEY_CONFIG_TP_GESTURE_CUSTOM: return "custom";
    default:                          return "?";
    }
}

int touchpad_is_busy(void)
{
    return s_tp_busy ? 1 : 0;
}

/* 0..100% -> 0..32767, 并夹在 [0, 32767] */
static uint16_t tp_pct_to_coord(int pct)
{
    int32_t v;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    v = (int32_t)pct * TP_COORD_MAX / 100;
    if (v < 0) v = 0;
    if (v > TP_COORD_MAX) v = TP_COORD_MAX;
    return (uint16_t)v;
}

static uint16_t tp_clamp_coord(int32_t v)
{
    if (v < 0) return 0;
    if (v > TP_COORD_MAX) return (uint16_t)TP_COORD_MAX;
    return (uint16_t)v;
}

/* 12-20: 自然滑动速度曲线(带离手速度的缓入曲线)
 *   s(t) = 1.8t² - 0.8t³   (t = 帧序号/总帧数, 0..1)
 * 为什么不用"两端速度为 0"的钟形曲线(min-jerk): 那种曲线收尾速度降到 0,
 * 手机抬手瞬间 VelocityTracker 测到的速度几乎为 0 → 拖动距离又没过翻页阈值时,
 * 列表/抖音会把内容回弹拉回, 表现为"滑到一半又被拉回来、没翻页"。
 * 真实手指刷视频是快速加速后带着速度离手(甩动/fling)。本曲线:
 *   起步 v=0 → 快速加速(峰值 1.35 倍均速, 约 75% 处) → 收尾略减速但仍带
 *   1.2 倍均速离手, 且全程单调前进不回头 ⇒ 主机能算出足够的上滑速度触发翻页。 */
static float tp_ease_swipe(uint16_t i, uint16_t steps)
{
    float t;
    if (steps == 0) return 1.0f;
    t = (float)i / (float)steps;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return t * t * (1.8f - 0.8f * t);
}

/* 根据手势码 + 当前配置(触发瞬间快照)算出一条手势的完整轨迹。
 * 返回 0 成功; -1 手势码非法。 */
static int tp_build_plan(uint8_t gesture, tp_plan_t *p)
{
    uint8_t  travel = s_tp_prof.travel_pct;   /* 10..80 */
    uint8_t  start  = s_tp_prof.start_pct;    /* 50..90 */
    uint8_t  step   = s_tp_prof.step_ms;      /* 4..50 */
    uint16_t dur    = s_tp_prof.duration_ms;  /* 60..1000 */

    memset(p, 0, sizeof(*p));
    p->step_ms = step;
    p->tap_ms  = s_tp_prof.tap_ms;
    p->hold_ms = s_tp_prof.hold_ms;

    /* 边界①(行程夹紧): 终点不得越过对侧安全边(5%)。
     *   上行/左滑: 起点 start%      终点 start - travel (%)
     *   下行/右滑: 起点 100 - start% 终点 100 - start + travel (%)
     *   start ∈[50,90] → 起点恒 ∈[10,90]; travel <= start - 5 → 终点恒 ∈[5,85]。
     *   于是整条轨迹(含插值中间点)都落在屏幕 [5%,95%] 内, 永不贴边/越界。
     *   例: 默认 start=75 travel=45 → 上滑 75%→30%; 下滑 25%→70%。 */
    {
        uint8_t max_travel = (uint8_t)(start - TP_EDGE_PCT);
        if (travel > max_travel)
            travel = max_travel;
    }

    {
        uint16_t cx = tp_pct_to_coord(50);
        uint16_t cy = tp_pct_to_coord(50);
        switch (gesture)
        {
        case KEY_CONFIG_TP_GESTURE_UP:      /* 手指从下往上: Y 减小 */
            p->x0 = cx; p->y0 = tp_pct_to_coord(start);
            p->x1 = cx; p->y1 = tp_pct_to_coord(start - travel);
            break;
        case KEY_CONFIG_TP_GESTURE_DOWN:    /* 手指从上往下: Y 增大 */
            p->x0 = cx; p->y0 = tp_pct_to_coord(100 - start);
            p->x1 = cx; p->y1 = tp_pct_to_coord(100 - start + travel);
            break;
        case KEY_CONFIG_TP_GESTURE_LEFT:    /* 手指从右往左: X 减小 */
            p->x0 = tp_pct_to_coord(start);         p->y0 = cy;
            p->x1 = tp_pct_to_coord(start - travel); p->y1 = cy;
            break;
        case KEY_CONFIG_TP_GESTURE_RIGHT:   /* 手指从左往右: X 增大 */
            p->x0 = tp_pct_to_coord(100 - start);   p->y0 = cy;
            p->x1 = tp_pct_to_coord(100 - start + travel); p->y1 = cy;
            break;
        case KEY_CONFIG_TP_GESTURE_TAP:     /* 屏幕正中央点按 */
            p->x0 = cx; p->y0 = cy;
            p->x1 = cx; p->y1 = cy;
            break;
        default:
            return -1;
        }
    }

    /* 移动帧数: 总时长 / 帧间隔, 至少 2 帧; 上限 250(=1000ms/4ms 的理论值)。
     * 12-20: 若当前 BLE 连接间隔(1.25ms 单位)比帧间隔慢, 按连接间隔下调帧数并拉大
     * 帧间隔 —— 100ms 间隔下只发 2~3 个关键坐标帧(中间点+终点), 持续时间仍≈duration,
     * 不会把 20 帧排队 2 秒才发完; 同时在触发时请求收紧连接参数。 */
    if (gesture != KEY_CONFIG_TP_GESTURE_TAP)
    {
        uint16_t steps;
        if (key_config_hid_transport() != KEY_CONFIG_HID_CLASSIC)
        {
            extern volatile uint16_t g_ble_cur_interval;
            uint16_t iv = g_ble_cur_interval;
            /* 单位 1.25ms -> ms, 向上取整 */
            uint16_t link_ms = (uint16_t)(((uint32_t)iv * 5u + 3u) / 4u);
            if (link_ms > step)
            {
                if (link_ms > 250) link_ms = 250;
                step = (uint8_t)link_ms;
                p->step_ms = step;
            }
        }
        steps = (uint16_t)(dur / step);
        if (steps < 2) steps = 2;
        if (steps > 250) steps = 250;
        p->steps = steps;
    }
    return 0;
}

/* 发一帧触摸报告并记下最后一帧(日志/状态用)。返回 1=发送成功 0=链路断开/超时 */
static int tp_emit(uint8_t tip, uint16_t x, uint16_t y)
{
    int ok = ble_hid_touch_report(tip, x, y);
    if (ok) {
        s_tp_last_tip = tip ? 1 : 0;
        s_tp_last_x = x;
        s_tp_last_y = y;
    }
    return ok;
}

/* 可中止延时: 每 ≤10ms 检查一次 s_tp_abort。
 * 返回 1=被中止(剩余时间不再等), 0=正常等完。
 * step_ms=10(默认) 时正好一次 rt_thread_mdelay(10), 不打乱帧节拍。 */
static int tp_delay_ms(uint16_t ms)
{
    while (ms > 0)
    {
        uint16_t chunk = (ms > 10) ? 10 : ms;
        rt_thread_mdelay(chunk);
        if (s_tp_abort) return 1;
        ms -= chunk;
    }
    return 0;
}

/* 12-20: 阻塞等到绝对时刻 target(tick); 返回 1=被中止, 0=到点 */
static int tp_wait_until(rt_tick_t target)
{
    while (!s_tp_abort && (rt_int32_t)(target - rt_tick_get()) > 0)
        rt_thread_mdelay(2);
    return s_tp_abort ? 1 : 0;
}

/* 12-21: 回放网页端录制的自定义轨迹(每槽独立 @tp_custom_*):
 *   DOWN(pt0) -> 每 interval_ms 移动一个采样点 -> UP(最后一点)。
 * 轨迹已由网页端按固定间隔重采样(≤40 点), 这里直接按固定节拍回放, 不再做缓动。 */
static void tp_run_custom(uint16_t seq)
{
    uint8_t n = s_tp_prof.custom_count;
    uint8_t iv = s_tp_prof.custom_interval_ms;
    const uint16_t *pts = s_tp_prof.custom_pts;
    uint16_t ex, ey;
    int aborted = 0;

    if (n < 1)
    {
        rt_kprintf("[TP] #%u custom: 未录制轨迹(count=0)\n", seq);
        return;
    }
    ex = tp_clamp_coord((int32_t)pts[0]);
    ey = tp_clamp_coord((int32_t)pts[1]);
    if (!tp_emit(1, ex, ey))
    {
        rt_kprintf("[TP] #%u start custom FAILED (HID touch tx unavailable)\n", seq);
        return;
    }
    rt_kprintf("[TP] #%u start custom pts=%u interval=%ums\n", seq, n, iv);

    {
        rt_tick_t t0 = rt_tick_get();
        rt_tick_t t_step = rt_tick_from_millisecond(iv);
        if (t_step < 1) t_step = 1;
        for (uint8_t i = 1; i < n && !aborted; i++)
        {
            if (tp_wait_until(t0 + (rt_tick_t)i * t_step)) { aborted = 1; break; }
            uint16_t nx = tp_clamp_coord((int32_t)pts[i * 2]);
            uint16_t ny = tp_clamp_coord((int32_t)pts[i * 2 + 1]);
            if (!tp_emit(1, nx, ny)) { aborted = 1; break; }
            ex = nx; ey = ny;
        }
    }
    tp_emit(0, ex, ey);
    rt_kprintf("[TP] #%u custom %s at (%u,%u)\n", seq,
               aborted ? "aborted(release sent)" : "done", ex, ey);
}

/* 执行一条手势(在 tp_gest 线程上下文)。无论正常结束还是被中止, 都以"抬起"收尾。 */
static void tp_run_gesture(uint8_t gesture, uint16_t seq)
{
    tp_plan_t p;
    uint16_t ex, ey;       /* 抬起帧坐标 = 最后一帧位置 */
    int aborted = 0;

    if (gesture == KEY_CONFIG_TP_GESTURE_CUSTOM)
    {
        tp_run_custom(seq);
        return;
    }
    if (tp_build_plan(gesture, &p) != 0)
    {
        rt_kprintf("[TP] #%u bad gesture=%u\n", seq, gesture);
        return;
    }

    /* 滑动/点击均从起点按下开始 */
    if (!tp_emit(1, p.x0, p.y0))
    {
        rt_kprintf("[TP] #%u start %s FAILED (HID touch tx unavailable)\n",
                   seq, touchpad_gesture_name(gesture));
        return;
    }
    ex = p.x0; ey = p.y0;
    rt_kprintf("[TP] #%u start %s (%u,%u)->(%u,%u) steps=%u step=%ums tap=%ums hold=%ums\n",
               seq, touchpad_gesture_name(gesture), p.x0, p.y0, p.x1, p.y1,
               p.steps, p.step_ms, p.tap_ms, p.hold_ms);

    if (gesture == KEY_CONFIG_TP_GESTURE_TAP)
    {
        /* 点击: 按下保持 tap_ms 后原位抬起 */
        aborted = tp_delay_ms(p.tap_ms);
        tp_emit(0, ex, ey);
    }
    else
    {
        /* 滑动: 按下 → 起始停留 → 按【绝对时间轴】逐帧插值移动 → 立即抬起。
         * 12-20 修复"滑久了偶尔距离不够/速度变慢": 可靠发送在 BLE 拥塞时单帧可能等
         * 十几~几十 ms; 若每帧发完再固定延时 step_ms, 整条手势总时长会被拉长 2~3 倍,
         * 手机算出的滑动速度骤降, 达不到翻页阈值而回弹。
         * 改为按绝对时刻排程: 落后于时间轴就跳过已过期的中间帧(追帧), 始终保证
         * ① 总时长 ≈ hold + steps*step_ms(抖动小); ② 最后一个帧(终点 s=1)必定送达;
         * ③ 抬手前最后几帧仍在快速位移(1.2 倍均速离手)。 */
        {
            rt_tick_t t0 = rt_tick_get();
            rt_tick_t t_hold = rt_tick_from_millisecond(p.hold_ms);
            rt_tick_t t_step = rt_tick_from_millisecond(p.step_ms);
            if (t_step < 1) t_step = 1;

            aborted = tp_wait_until(t0 + t_hold);
            for (uint16_t i = 1; i <= p.steps && !aborted; i++)
            {
                rt_tick_t due = t0 + t_hold + (rt_tick_t)i * t_step;
                if (tp_wait_until(due)) { aborted = 1; break; }
                /* 追帧: 发送阻塞导致已落后时, 跳到当前时刻对应的最新帧(终点帧除外) */
                while (i < p.steps &&
                       (rt_int32_t)(t0 + t_hold + (rt_tick_t)(i + 1) * t_step - rt_tick_get()) <= 0)
                    i++;

                /* 缓入缓动曲线(加速→带速离手)代替匀速线性插值 */
                float s = tp_ease_swipe(i, p.steps);
                float dx = (float)p.x1 - (float)p.x0;
                float dy = (float)p.y1 - (float)p.y0;
                int32_t x = (int32_t)((float)p.x0 + dx * s + (dx >= 0.0f ? 0.5f : -0.5f));
                int32_t y = (int32_t)((float)p.y0 + dy * s + (dy >= 0.0f ? 0.5f : -0.5f));
                uint16_t nx = tp_clamp_coord(x), ny = tp_clamp_coord(y);
                /* 发送失败(断链/200ms 无 TX 池)则中止; 成功才推进 end 坐标 */
                if (!tp_emit(1, nx, ny)) { aborted = 1; break; }
                ex = nx; ey = ny;
            }
        }
        /* 12-20: 不再在末帧后停顿/重发同坐标 —— 那会让抬手前最后几个采样点位移为 0,
         * 手机 VelocityTracker 算出的离手速度骤降, 触发"没翻页被拉回"。
         * 现在末帧到达终点后立刻抬手, 保持 1.2 倍均速的离手甩动速度。 */
        /* 抬起: 即使被中止也补发(报文中止后链路若已断会被发送层丢弃, 无害) */
        tp_emit(0, ex, ey);
    }

    rt_kprintf("[TP] #%u %s %s at (%u,%u)\n", seq, touchpad_gesture_name(gesture),
               aborted ? "aborted(release sent)" : "done", ex, ey);
}

static void tp_thread_entry(void *arg)
{
    (void)arg;
    for (;;)
    {
        uint8_t g;
        rt_base_t lvl;

        if (rt_sem_take(s_tp_sem, RT_WAITING_FOREVER) != RT_EOK)
            continue;

        lvl = rt_hw_interrupt_disable();
        g = s_tp_pending;
        s_tp_pending = 0;
        s_tp_abort = 0;             /* 每条手势从中止标志 0 开始; 清掉上一轮残留 */
        rt_hw_interrupt_enable(lvl);

        if (g != 0)
            tp_run_gesture(g, (uint16_t)(++s_tp_seq));

        lvl = rt_hw_interrupt_disable();
        s_tp_last_end = rt_tick_get();  /* 冷却从上一条手势"发送结束"起算 */
        s_tp_busy = 0;
        rt_hw_interrupt_enable(lvl);
    }
}

void touchpad_init(void)
{
    if (s_tp_thread != RT_NULL)
        return;
    s_tp_sem = rt_sem_create("tp_sem", 0, RT_IPC_FLAG_FIFO);
    if (!s_tp_sem)
    {
        rt_kprintf("[TP] init FAILED: create sem\n");
        return;
    }
    s_tp_thread = rt_thread_create("tp_gest", tp_thread_entry, RT_NULL, 1536, 13, 10);
    if (!s_tp_thread)
    {
        rt_kprintf("[TP] init FAILED: create thread\n");
        return;
    }
    rt_thread_startup(s_tp_thread);
    rt_kprintf("[TP] touchpad gesture engine ready (HID touch screen report ID 5)\n");
}

static void tp_log_drop(const char *why, uint8_t g)
{
    /* 限频: 同一条拒绝原因最多 500ms 打一条, 避免长按/快速旋转时刷屏 */
    static rt_tick_t last = 0;
    rt_tick_t now = rt_tick_get();
    if (last != 0 && (rt_tick_t)(now - last) < rt_tick_from_millisecond(500))
        return;
    last = now;
    rt_kprintf("[TP] drop g=%u: %s\n", g, why);
}

static int tp_trigger(uint8_t gesture, uint8_t card, int force)
{
    rt_base_t lvl;
    int rc = TOUCHPAD_OK;
    key_config_tp_params_t prof;

    if (!key_config_tp_gesture_valid(gesture))
    {
        tp_log_drop("bad gesture code (valid 1..5)", gesture);
        s_tp_last_rc = (uint8_t)TOUCHPAD_ERR_GESTURE;
        return TOUCHPAD_ERR_GESTURE;
    }
    /* 12-21 v2: 按卡片取独立参数(该卡未写过会回落旧整槽参数)并在触发瞬间快照 */
    if (card >= KEY_CONFIG_TP_CARD_NUM) card = 0;
    key_config_get_tp_card_params(key_config_active_slot(), card, &prof);

    if (!s_tp_sem || !s_tp_thread)
    {
        s_tp_last_rc = (uint8_t)TOUCHPAD_ERR_DISABLED;
        return TOUCHPAD_ERR_DISABLED;
    }
    if (!force && !prof.enabled)
    {
        tp_log_drop("touchpad disabled (card profile enabled=0)", gesture);
        s_tp_last_rc = (uint8_t)TOUCHPAD_ERR_DISABLED;
        return TOUCHPAD_ERR_DISABLED;
    }
    /* 链路检查放在 busy/冷却之前: 没连上时的触发不占用冷却, 连上后立即可用 */
    if (!ble_hid_touch_ready())
    {
        tp_log_drop("HID touch channel not ready", gesture);
        s_tp_last_rc = (uint8_t)TOUCHPAD_ERR_NOLINK;
        return TOUCHPAD_ERR_NOLINK;
    }

    lvl = rt_hw_interrupt_disable();
    if (s_tp_busy || s_tp_pending)
    {
        rt_hw_interrupt_enable(lvl);
        tp_log_drop("busy (previous gesture still sending)", gesture);
        s_tp_last_rc = (uint8_t)TOUCHPAD_ERR_BUSY;
        return TOUCHPAD_ERR_BUSY;
    }
    if (!force && s_tp_last_end != 0)
    {
        rt_tick_t cd = rt_tick_from_millisecond(prof.cooldown_ms);
        if ((rt_tick_t)(rt_tick_get() - s_tp_last_end) < cd)
        {
            rt_hw_interrupt_enable(lvl);
            tp_log_drop("cooldown", gesture);
            s_tp_last_rc = (uint8_t)TOUCHPAD_ERR_COOLDOWN;
            return TOUCHPAD_ERR_COOLDOWN;
        }
    }
    s_tp_prof = prof;            /* 仅在受理时快照, 忙时被拒不会覆盖正在发的手势参数 */
    s_tp_busy = 1;
    s_tp_pending = gesture;
    rt_hw_interrupt_enable(lvl);

    /* 12-20: 触摸板模式下滑动前确保 BLE 连接参数已收紧(7.5~15ms),
     * 避免空闲慢间隔把 200ms 的手势排队拖成 2 秒 */
    if (key_config_hid_transport() != KEY_CONFIG_HID_CLASSIC)
    {
        extern void ble_app_conn_param_touchpad_boost(void);
        ble_app_conn_param_touchpad_boost();
    }

    rt_sem_release(s_tp_sem);
    s_tp_last_rc = (uint8_t)rc;
    return rc;
}

int touchpad_trigger(uint8_t gesture, uint8_t card)
{
    return tp_trigger(gesture, card, 0);
}

int touchpad_trigger_force(uint8_t gesture, uint8_t card)
{
    return tp_trigger(gesture, card, 1);
}

void touchpad_abort(void)
{
    rt_base_t lvl = rt_hw_interrupt_disable();
    s_tp_pending = 0;   /* 还没开始发的手势直接作废 */
    s_tp_abort = 1;     /* 正在发的手势: 发送线程在 ≤10ms 内醒来收尾并补发抬起 */
    rt_hw_interrupt_enable(lvl);
}

/* ============================================================================
 * msh 调试命令:
 *   touchpad                  显示用法 + 当前状态/参数
 *   touchpad status           同上
 *   touchpad up|down|left|right|tap   立即触发一次手势(忽略总开关/冷却, 仍要求 HID 就绪)
 *   touchpad stop             中止当前手势(补发抬起)
 * 用途: ① 不配按键先验证 HID 触摸屏通道是否被手机识别; ② 现场调参数(travel/duration)
 *       后立即复测; ③ 串口日志里 [TP] #n start/done 可确认手势是否真的发出。
 * ========================================================================== */
static void tp_print_status(void)
{
    rt_kprintf("[TP] busy=%d last_rc=%d last_tip=%d last=(%u,%u) transport=%s ready=%d\n",
               (int)s_tp_busy, (int)(signed char)s_tp_last_rc, (int)s_tp_last_tip,
               s_tp_last_x, s_tp_last_y,
               (key_config_hid_transport() == KEY_CONFIG_HID_CLASSIC) ? "classic" : "ble",
               ble_hid_touch_ready());
    rt_kprintf("[TP] cfg enabled=%u travel=%u%% start=%u%% step=%ums duration=%ums tap=%ums cooldown=%ums hold=%ums\n",
               key_config_get_tp_enabled(), key_config_get_tp_travel_pct(),
               key_config_get_tp_start_pct(), key_config_get_tp_step_ms(),
               key_config_get_tp_duration_ms(), key_config_get_tp_tap_ms(),
               key_config_get_tp_cooldown_ms(), key_config_get_tp_hold_ms());
    for (uint8_t g = KEY_CONFIG_TP_GESTURE_UP; g <= KEY_CONFIG_TP_GESTURE_TAP; g++)
    {
        tp_plan_t p;
        if (tp_build_plan(g, &p) == 0)
            rt_kprintf("[TP]   %-5s (%u,%u)->(%u,%u) steps=%u\n",
                       touchpad_gesture_name(g), p.x0, p.y0, p.x1, p.y1, p.steps);
    }
}

int cmd_touchpad(int argc, char **argv)
{
    if (argc < 2 || !strcmp(argv[1], "status"))
    {
        rt_kprintf("usage: touchpad up|down|left|right|tap|stop|status\n");
        tp_print_status();
        return 0;
    }
    if (!strcmp(argv[1], "stop"))
    {
        touchpad_abort();
        rt_kprintf("[TP] abort requested\n");
        return 0;
    }
    {
        uint8_t g = 0;
        if      (!strcmp(argv[1], "up"))    g = KEY_CONFIG_TP_GESTURE_UP;
        else if (!strcmp(argv[1], "down"))  g = KEY_CONFIG_TP_GESTURE_DOWN;
        else if (!strcmp(argv[1], "left"))  g = KEY_CONFIG_TP_GESTURE_LEFT;
        else if (!strcmp(argv[1], "right")) g = KEY_CONFIG_TP_GESTURE_RIGHT;
        else if (!strcmp(argv[1], "tap"))   g = KEY_CONFIG_TP_GESTURE_TAP;
        else if (!strcmp(argv[1], "custom")) g = KEY_CONFIG_TP_GESTURE_CUSTOM;
        if (g == 0)
        {
            rt_kprintf("[TP] unknown subcmd '%s'\n", argv[1]);
            rt_kprintf("usage: touchpad up|down|left|right|tap|stop|status\n");
            return 0;
        }
        uint8_t card = 0;
        if (argc >= 3) card = (uint8_t)atoi(argv[2]);
        {
            int rc = touchpad_trigger_force(g, card);
            if (rc != TOUCHPAD_OK)
                rt_kprintf("[TP] trigger %s rejected rc=%d (0=ok -1=bad -2=disabled -3=no link -4=busy -5=cooldown)\n",
                           argv[1], rc);
        }
    }
    return 0;
}
MSH_CMD_EXPORT_ALIAS(cmd_touchpad, touchpad, touchpad gesture test: touchpad up|down|left|right|tap|stop|status);