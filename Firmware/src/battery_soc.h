#ifndef __BATTERY_SOC_H__
#define __BATTERY_SOC_H__

#include <stdint.h>

/* ============================================================================
 * VibeKey-F3 纯软件电量估算（无电流采样 / 无电池 NTC 条件下的最优近似）
 * ============================================================================
 * 硬件现状（不可改）：只有电池电压 ADC + 充电器状态位（VBUS / PRECC / CC / CV / EOC），
 *   没有库仑计、没有电池温度。能利用的信息只有：电压、充电状态、时间。
 *
 * 与旧实现（每次调用都重新 battery_calculator_init 后做一次原始电压查表）的区别：
 *   1) 状态持久化：同一份状态跨调用保留，滤波 / 限速 / 积分才真正生效；
 *   2) 0% 重新定义为“系统可用下限 3.70V”：原放电表 3.70V 处约是 7.1%，
 *      直接显示会让人以为还有 7% 可用，实际到 3.70V 就关机（芯片 <3.6V 不能工作）。
 *      现在 0%~100% 覆盖的是 [3.70V, 4.20V] 这段“真正能用”的电量
 *      （power.c 的 BAT_SHUTDOWN_PCT 已相应从 10 改为 1，物理关机点仍由
 *       BAT_SHUTDOWN_MV=3.70V 兜底，和改动前基本一致）；
 *   3) 充电：CC 段充电电流是已知的 200mA（main.c CHG_CC_CURRENT_MA），直接安时积分
 *      （400mAh 下 1% = 4mAh = 72s）；进入 CV 后电压被充电器钉在 4.2V 没有 SOC 信息，
 *      改为指数缓升逼近 99%；只有充电器 EOC(充满) 才置 100%，并作为下次放电的锚点；
 *      充满后的回差回充（FULL→CC）保持 100% 不回落；
 *   4) 放电：电压查表 + 轻度 EMA + 限速（降 ≤1%/min，升 ≤2%/min），
 *      待机 RTC 唤醒采样时负载≈0，是 OCV 质量的数据 → 直接对齐（重锚）。
 *
 * 做不到的（仍需硬件才能解决）：放电阶段没有真实电流，仍是电压法；
 *   没有温度/老化补偿。本模块只负责把电压法的误差限制在可接受范围，
 *   并让显示连续、不随瞬态负载跳变。
 * ========================================================================== */

#define BAT_SOC_CAPACITY_MAH    400u   /* 标称容量 400mAh */
#define BAT_SOC_CC_MA           200u   /* CC 电流：必须与 main.c 的 CHG_CC_CURRENT_MA 一致(0.5C) */
#define BAT_SOC_PRECHG_MA       40u    /* PRECC 段电流无实测，按 0.1C 保守估（正常 >3.7V 不会进 PRECC） */

#define BAT_SOC_FLOOR_MV01      37000u /* 0.1mV：3.70V = 显示 0%（与 power.c BAT_SHUTDOWN_MV 对齐） */

/* 显示限速（单位 0.1% / 分钟）。
 * 依据：400mAh 电池即使 50mA 重载也只掉 12.5%/h = 0.2%/min，真实放电远慢于限速，
 * 所以限速只会拦住“负载压降/毛刺造成的假下跌”，不会拖慢真实下降；
 * 回升方向允许快一倍，让负载结束后（或短时压降过去后）显示几分钟内回到真值。 */
#define BAT_SOC_DOWN_RATE_X10_PER_MIN  10   /* 下降：最多 1.0%/min（30s 一次 ⇒ 每次 0.5%） */
#define BAT_SOC_UP_RATE_X10_PER_MIN    20   /* 回升：最多 2.0%/min（30s 一次 ⇒ 每次 1.0%） */

/* CV 段指数缓升的时间常数：15min（0.5C 充电进入 CV 后约 30~50min 到 EOC，
 * 取 15min 使 30min 后约 96~97%、45min 后约 98%，EOC 时只需跳 1~3% 到 100%） */
#define BAT_SOC_CV_TAU_MS       900000u
/* 单次更新的最大有效时间跨度：超过按 60s 计（防止睡眠很久后一次跳变） */
#define BAT_SOC_MAX_STEP_MS     60000u
/* 充电积分允许的最大间隔：超过说明中途很久没刷新，积分窗口丢失，用充电表重锚 */
#define BAT_SOC_CHG_GAP_MS      900000u  /* 15min */
/* 刚从充电态切到放电后，电池端电压还带着极化/表面电荷（尤其刚拔线时端电压比 OCV 高
 * 几十 mV，按放电表会读高 10~30%）。这段时间不采信放电电压表，保持充电积分值；
 * 15min 后极化基本消退再恢复正常电压校正。 */
#define BAT_SOC_POST_CHG_HOLD_MS 900000u /* 15min */

typedef enum
{
    BAT_PWR_DISCHARGE = 0,  /* 未充电（未插线 / 插线但充电器没在充） */
    BAT_PWR_PRECHARGE,      /* 预充（小电流） */
    BAT_PWR_CC,             /* 恒流充电 */
    BAT_PWR_CV,             /* 恒压充电 */
    BAT_PWR_FULL,           /* 充电器报告充满 (EOC) */
} bat_pwr_state_t;

typedef struct battery_soc
{
    uint8_t  inited;
    uint8_t  percent;         /* 最近一次输出：0..100 */
    uint8_t  mode;            /* 最近一次 bat_pwr_state_t；0xFF = 未进入任何模式 */
    uint8_t  ema_valid;       /* ema_v 是否有效 */
    int32_t  soc_x10;         /* 当前电量估计（0.1%），-1 = 未知；0..1000 */
    int32_t  floor_x10;       /* 3.70V 在原放电表上的读数（0.1%），约 71 */
    int32_t  last_raw_x10;    /* 最近一次电压在原放电表上的读数（0.1%，未重标定）——诊断用 */
    int32_t  last_chg_x10;    /* 最近一次充电表查表值（0.1%）——诊断/重锚用 */
    uint32_t ema_v;           /* 放电时的 EMA 电压（0.1mV） */
    uint32_t chg_rem;         /* 充电积分的小数余量（单位 mA·ms，避免取整累积偏差） */
    uint32_t last_ms;         /* 上次 update 的时间 */
    uint32_t chg_last_ms;     /* 充电积分上次时间 */
    int32_t  cv_start_x10;    /* 进入 CV 时的电量（0.1%）——诊断用 */
    uint32_t rest_anchor_cnt; /* 静置重锚次数 —— 诊断用 */
    uint32_t chg_gap_cnt;     /* 充电积分因间隔过大而重锚的次数 —— 诊断用 */
    uint32_t post_chg_hold_ms;/* 充电→放电后的电压稳定等待剩余时间(ms) */
} battery_soc_t;

/* 清零并初始化（update 内部也会在首次调用时自动做） */
void battery_soc_init(battery_soc_t *s);

/* 更新一次估算并返回显示百分比 0..100。
 *   v_01mv : 本次电压（多次采样中位值），单位 0.1mV（与 app_get_battery_mv 同单位）
 *   now_ms : 单调毫秒时间戳（rt_tick_get_millisecond）
 *   pwr    : 当前供电/充电状态
 *   rest   : 1 = 本次采样处于待机静置（近零负载，可当 OCV 锚点）；0 = 活跃态
 */
uint8_t battery_soc_update(battery_soc_t *s, uint32_t v_01mv, uint32_t now_ms,
                           bat_pwr_state_t pwr, uint8_t rest);

const char *battery_soc_pwr_name(bat_pwr_state_t pwr);
const char *battery_soc_mode_name(uint8_t mode);

#endif /* __BATTERY_SOC_H__ */