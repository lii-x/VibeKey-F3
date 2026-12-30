#include <rtthread.h>
#include <string.h>
#include "battery_soc.h"
#include "battery_calculator.h"

extern const battery_lookup_point_t discharge_curve_table[];
extern const battery_lookup_point_t charging_curve_table[];
extern const uint32_t discharge_curve_table_size;
extern const uint32_t charging_curve_table_size;

#define SOC_MODE_NONE   0xFFu

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* 0.1% 精度的查表插值。
 * 曲线表约定：按 percent 降序、voltage 升序（下标 0 = 100% 最高电压，末尾 = 0% 最低电压）。
 * 与 SDK 的 battery_percent_from_curve_table 同源，只是不取整到 1%，返回 0.1% 单位。 */
static int32_t lookup_x10(const battery_lookup_point_t *t, uint32_t n, uint32_t v)
{
    uint32_t i;
    if (n < 2) return 0;
    if (v >= t[0].voltage) return (int32_t)t[0].percent * 10;
    if (v <= t[n - 1].voltage) return (int32_t)t[n - 1].percent * 10;
    for (i = 1; i < n; i++)
    {
        if (v >= t[i].voltage)
        {
            int32_t v_hi = (int32_t)t[i - 1].voltage;
            int32_t v_lo = (int32_t)t[i].voltage;
            int32_t p_hi = (int32_t)t[i - 1].percent * 10;
            int32_t p_lo = (int32_t)t[i].percent * 10;
            if (v_hi <= v_lo) return p_lo;
            return p_lo + (p_hi - p_lo) * ((int32_t)v - v_lo) / (v_hi - v_lo);
        }
    }
    return 0;
}

/* 原表读数（0=3.50V..100=4.18V）→ 可用区间归一化（0=3.70V..100=4.20V）。
 * floor 由 3.70V 查原表得到（≈71，即 7.1%）；例：原表 60% → (600-71)*1000/929 = 569（56.9%）。 */
static int32_t raw_to_usable_x10(const battery_soc_t *s, int32_t raw_x10)
{
    int32_t span = 1000 - s->floor_x10;
    if (span <= 0) return raw_x10;
    return clamp_i32((raw_x10 - s->floor_x10) * 1000 / span, 0, 1000);
}

void battery_soc_init(battery_soc_t *s)
{
    memset(s, 0, sizeof(*s));
    s->mode = SOC_MODE_NONE;
    s->soc_x10 = -1;                /* -1 = 还没有任何有效估计 */
    s->floor_x10 = lookup_x10(discharge_curve_table, discharge_curve_table_size,
                              BAT_SOC_FLOOR_MV01);   /* 3.70V → 71 = 7.1% */
}

/* charging_curve_table 是按旧默认 65mA 充电电流标定的（相对放电表仅抬高约 46mV）；
 * 当前固件 CC 段实际充电电流为 200mA（main.c CHG_CC_CURRENT_MA），
 * 额外 IR 压降 ≈ 46mV × (200-65)/65 ≈ 96mV。
 * 若不补偿，充电时上电/长睡重锚会把 4.1V 左右的端电压直接查成 90%+。
 * 仅 CC 段补偿：PRECHARGE 电流小，CV 段电流逐渐下降且电压钉在 4.2V。 */
#define BAT_SOC_CC_IR_EXTRA_MV01  962u

static int32_t lookup_charging_usable_x10(const battery_soc_t *s, uint32_t v,
                                           bat_pwr_state_t pwr)
{
    uint32_t v_adj = v;
    if (pwr == BAT_PWR_CC)
        v_adj = (v > BAT_SOC_CC_IR_EXTRA_MV01) ? (v - BAT_SOC_CC_IR_EXTRA_MV01) : 0u;
    return raw_to_usable_x10(s, lookup_x10(charging_curve_table,
                                           charging_curve_table_size, v_adj));
}

/* ---------- 充电分支：CC 安时积分 / CV 指数缓升 / FULL 直接 100% ---------- */
static void soc_update_charging(battery_soc_t *s, uint32_t v, uint32_t now,
                                uint32_t dt, bat_pwr_state_t pwr)
{
    uint8_t was_charging = (s->mode == BAT_PWR_CC || s->mode == BAT_PWR_CV || s->mode == BAT_PWR_PRECHARGE);
    uint8_t was_full = (s->mode == BAT_PWR_FULL);

    /* 诊断用：充电时也记录“此刻电压在原放电表上的读数”，方便和旧逻辑对比 */
    s->last_raw_x10 = lookup_x10(discharge_curve_table, discharge_curve_table_size, v);

    if (!was_charging)
    {
        /* 进入充电：以“上一次放电显示值”为锚点（这是最后一次不带充电抬升的估计）。
         * 若没有有效值（充电中开机），或充满后回差回充：用充电表 / 100% 兜底。 */
        s->last_chg_x10 = lookup_charging_usable_x10(s, v, pwr);
        if (was_full || s->soc_x10 >= 1000)
            s->soc_x10 = 1000;                                    /* 充满后的回充：保持 100% 不回落 */
        else if (s->soc_x10 < 0)
            s->soc_x10 = clamp_i32(s->last_chg_x10, 0, 985);      /* 充电中开机：用充电表估一个起点 */
        s->ema_valid = 0;
        s->chg_rem = 0;
        if (pwr == BAT_PWR_CV) s->cv_start_x10 = s->soc_x10;
        s->mode = (uint8_t)pwr;
        s->chg_last_ms = now;
        return;
    }

    if (s->mode != (uint8_t)pwr)
    {
        if (pwr == BAT_PWR_CV) s->cv_start_x10 = s->soc_x10;
        s->mode = (uint8_t)pwr;
    }

    if (pwr == BAT_PWR_CC || pwr == BAT_PWR_PRECHARGE)
    {
        uint32_t cur_ma = (pwr == BAT_PWR_CC) ? BAT_SOC_CC_MA : BAT_SOC_PRECHG_MA;

        if (s->soc_x10 >= 990)
        {
            /* 已是 99%/100%：不再往上顶，等 EOC */
        }
        else if (dt > BAT_SOC_CHG_GAP_MS)
        {
            /* 两次刷新之间隔了 >15min（设备睡过去了）：这段充电量没积到，积分不可信。
             * CC 阶段电压仍有 SOC 信息 → 用充电表重锚（上限 98.5%，不抢 100%）。 */
            s->last_chg_x10 = lookup_charging_usable_x10(s, v, pwr);
            s->soc_x10 = clamp_i32(s->last_chg_x10, 0, 985);
            s->chg_rem = 0;
            s->chg_gap_cnt++;
        }
        else
        {
            /* Δ(0.1%) = I(mA) × dt(ms) / (3600 × CAP(mAh))
             * 200mA / 400mAh：72s 正好 +1.0%，即 1%=4mAh=72s。
             * 余量 chg_rem 做进位，避免整数除法每拍截断造成累计偏慢。 */
            uint64_t den = 3600ull * BAT_SOC_CAPACITY_MAH;
            uint64_t num = (uint64_t)cur_ma * dt + s->chg_rem;
            s->soc_x10 += (int32_t)(num / den);
            s->chg_rem = (uint32_t)(num % den);
            if (s->soc_x10 > 990) s->soc_x10 = 990;   /* 没到 EOC 前最多显示 99% */
        }
    }
    else /* BAT_PWR_CV */
    {
        /* 电压被充电器钉在 4.2V，没有 SOC 信息：按一阶惯性缓升逼近 99%，等 EOC 落槌。
         * 15min 时间常数：80% 进 CV，30min 后 ≈96%，45min 后 ≈98%，EOC 时只跳到 100%。 */
        uint32_t d = (dt > BAT_SOC_MAX_STEP_MS) ? BAT_SOC_MAX_STEP_MS : dt;
        int32_t remain = 990 - s->soc_x10;
        if (remain > 0)
        {
            int32_t step = (int32_t)(((uint64_t)remain * d + BAT_SOC_CV_TAU_MS / 2u) / BAT_SOC_CV_TAU_MS);
            if (step > 0) s->soc_x10 += step;
        }
    }
    s->chg_last_ms = now;
}

/* ---------- 放电分支：查表 + EMA + 限速；静置（待机唤醒）直接对齐 OCV ---------- */
static void soc_update_discharging(battery_soc_t *s, uint32_t v, uint32_t dt, uint8_t rest)
{
    int32_t raw = lookup_x10(discharge_curve_table, discharge_curve_table_size, v);
    int32_t tgt;

    s->last_raw_x10 = raw;
    tgt = raw_to_usable_x10(s, raw);

    if (rest)
    {
        /* 待机深睡刚醒：负载≈0，端电压≈OCV，是电压法能拿到的最好数据 → 直接对齐。 */
        s->soc_x10 = tgt;
        s->ema_v = v;
        s->ema_valid = 1;
        s->rest_anchor_cnt++;
        return;
    }

    /* 轻 EMA（权重 1/4，30s 周期下时间常数约 1.5min）压低单次毛刺 */
    if (!s->ema_valid) { s->ema_v = v; s->ema_valid = 1; }
    else s->ema_v = (s->ema_v * 3u + v + 2u) / 4u;

    tgt = raw_to_usable_x10(s, lookup_x10(discharge_curve_table, discharge_curve_table_size, s->ema_v));

    if (s->soc_x10 < 0)
    {
        s->soc_x10 = tgt;                  /* 首次读数：直接用 */
        return;
    }

    {
        uint32_t d = (dt > BAT_SOC_MAX_STEP_MS) ? BAT_SOC_MAX_STEP_MS : dt;
        int32_t diff = tgt - s->soc_x10;
        if (diff < 0)
        {
            int32_t step = (int32_t)(((uint64_t)BAT_SOC_DOWN_RATE_X10_PER_MIN * d) / 60000ull);
            s->soc_x10 += (diff < -step) ? -step : diff;
        }
        else if (diff > 0)
        {
            int32_t step = (int32_t)(((uint64_t)BAT_SOC_UP_RATE_X10_PER_MIN * d) / 60000ull);
            s->soc_x10 += (diff > step) ? step : diff;
        }
    }
}

uint8_t battery_soc_update(battery_soc_t *s, uint32_t v_01mv, uint32_t now_ms,
                           bat_pwr_state_t pwr, uint8_t rest)
{
    uint32_t dt;

    if (!s->inited) battery_soc_init(s);
    s->inited = 1;

    dt = now_ms - s->last_ms;      /* 无符号差，tick 回绕也正确 */
    s->last_ms = now_ms;

    if (pwr == BAT_PWR_FULL)
    {
        /* 充电器 EOC：唯一可靠的“真 100%”。同时清掉放电 EMA，下次放电重新起步 */
        s->soc_x10 = 1000;
        s->ema_valid = 0;
        s->mode = (uint8_t)pwr;
    }
    else if (pwr == BAT_PWR_CC || pwr == BAT_PWR_CV || pwr == BAT_PWR_PRECHARGE)
    {
        soc_update_charging(s, v_01mv, now_ms, dt, pwr);
    }
    else
    {
        /* 刚从充电态切到放电（含拔线后马上重启）：端电压还带着充电极化和表面电荷，
         * 此时直接查放电表会把电量读高一大截；保持充电积分得到的 SOC，
         * 等 BAT_SOC_POST_CHG_HOLD_MS 后再恢复电压校正。 */
        const uint8_t was_charging = (s->mode == (uint8_t)BAT_PWR_PRECHARGE
                                      || s->mode == (uint8_t)BAT_PWR_CC
                                      || s->mode == (uint8_t)BAT_PWR_CV
                                      || s->mode == (uint8_t)BAT_PWR_FULL);
        if (was_charging) {
            s->post_chg_hold_ms = BAT_SOC_POST_CHG_HOLD_MS;
            s->ema_valid = 0;
        }
        if (s->post_chg_hold_ms > 0) {
            /* 用真实经过时间倒计时（不能沿用积分用的 60s 封顶，否则长期休眠后
             * 要几十次唤醒才退出静置等待）；超过等待窗口直接清零。 */
            uint32_t d = (dt > BAT_SOC_POST_CHG_HOLD_MS) ? BAT_SOC_POST_CHG_HOLD_MS : dt;
            s->post_chg_hold_ms = (s->post_chg_hold_ms > d) ? (s->post_chg_hold_ms - d) : 0;
            /* 不采电压表、不重锚；保持已有充电 SOC */
        } else {
            soc_update_discharging(s, v_01mv, dt, rest);
        }
        s->mode = (uint8_t)pwr;
    }

    s->soc_x10 = clamp_i32(s->soc_x10, 0, 1000);
    s->percent = (uint8_t)((s->soc_x10 + 5) / 10);
    if (s->percent > 100) s->percent = 100;
    return s->percent;
}

const char *battery_soc_pwr_name(bat_pwr_state_t pwr)
{
    switch (pwr)
    {
    case BAT_PWR_DISCHARGE: return "DSG";
    case BAT_PWR_PRECHARGE: return "PREC";
    case BAT_PWR_CC:        return "CC";
    case BAT_PWR_CV:        return "CV";
    case BAT_PWR_FULL:      return "FULL";
    default:                return "?";
    }
}

const char *battery_soc_mode_name(uint8_t mode)
{
    if (mode == SOC_MODE_NONE || mode > (uint8_t)BAT_PWR_FULL) return "NONE";
    return battery_soc_pwr_name((bat_pwr_state_t)mode);
}