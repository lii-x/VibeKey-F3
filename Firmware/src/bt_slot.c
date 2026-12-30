#include <rtthread.h>
#include <string.h>
#include "drv_flash.h"
#include "bt_slot.h"
#include "ws2812b.h"
#include "ble_connection_manager.h"
#include "ble_hid.h"
#include "key_config.h"
#include "led.h"                /* 充电指示用独立 GPIO LED: LED2(黄)/LED3(绿), 非槽位背光 */

/* ★ 12-19 槽位数据完全独立：
 * 每个槽位拥有自己的记录(slot_addr/slot_valid)、本机地址(self_addr)与由此
 * 派生的独立本地 IRK；SDK bond 表以 (对端地址 + 本槽 local_irk) 为键，
 * 同一台手机/电脑即使先后配到多个槽，也是多条互不引用的独立 bond。
 * 任何新增/修改/清空都只按当前槽的地址与本槽 IRK 精确操作，不读取、不共享、
 * 不修改其它槽的数据。经典 linkkey 受协议栈按对端地址单条存储所限，清空
 * 槽位时若该对端还被其它槽引用则保留，避免破坏其它槽。 */

/* ============================================================================
 * 三设备(蓝牙1/2/3)切换: 存储 + 状态机 + RGB 指示
 *
 * 上电按键选择:
 *   C1/C2/C3 按下 -> 蓝牙 1/2/3 连接模式: 删除无关, 广播等已配对设备回连,
 *                   对应 RGB1/2/3 蓝色闪烁, 连上(或配对完成)熄灭;
 *   L1/L2/L3 按下 -> 蓝牙 1/2/3 配对模式: 删除该槽位 BLE+BR/EDR 配对信息,
 *                   重新配对, 对应 RGB 黄色闪烁, 配对成功熄灭;
 *   无按键        -> 使用最近一次被选择的蓝牙槽位(连接模式)。
 *
 * 配对信息归属: BLE 侧由 SDK Connection Manager 管理(MAX_PAIR_DEV=3, KVDB
 * 自动持久化); 每槽拥有各自的记录、本机地址与本地 IRK，bond 按
 * (对端 + 本槽 IRK) 独立保存/删除，槽间互不复用、引用或共享。
 * 本模块另负责"每个槽位对应哪台设备"的地址映射、LED 指示与配对删除。
 * 经典蓝牙(HFP)与 BLE 共享本槽 BD_ADDR; 经典 linkkey 受协议栈按对端单条
 * 存储所限，清槽时仅在无其它槽引用该对端时删除。
 * ============================================================================ */

extern ble_hid_env_t g_hid_env;

static bt_slot_storage_t g_slot;

/* 待删除经典 linkkey 的对端地址（延迟 5s 执行，避开 SDP 初始化） */
static uint8_t g_cls_key_del_addr[6];
static volatile uint8_t g_cls_key_del_pending = 0;
static rt_timer_t g_cls_key_del_timer = RT_NULL;

static void cls_key_del_cb(void *param)
{
    (void)param;
    if (!g_cls_key_del_pending) return;
    g_cls_key_del_pending = 0;
    extern void bt_cm_delete_bonded_devs_and_linkkey(uint8_t *addr);
    bt_cm_delete_bonded_devs_and_linkkey(g_cls_key_del_addr);
    rt_kprintf("[BTSLOT] 已删除经典 linkkey(%02x:%02x:%02x:%02x:%02x:%02x), 等主机重新配对\n",
               g_cls_key_del_addr[5], g_cls_key_del_addr[4], g_cls_key_del_addr[3],
               g_cls_key_del_addr[2], g_cls_key_del_addr[1], g_cls_key_del_addr[0]);
}

/* 配对模式开机时暂存的"本槽原设备地址/原本地 IRK"（供栈就绪后精确删本槽 bond） */
static uint8_t g_pair_prev_peer[6];
static uint8_t g_pair_prev_valid = 0;
static ble_gap_sec_key_t g_pair_prev_irk;
static uint8_t g_pair_prev_irk_valid = 0;

/* ---- 当前多设备状态 ---- */
static uint8_t g_cur_slot  = 1;
static uint8_t g_cur_mode  = BT_MODE_CONNECT;
static uint8_t g_mode_applied = 0;   /* 配对删除仅执行一次(等 BLE 栈就绪) */

/* 返回指定槽位的本地 IRK(由该槽 self_addr 派生, 与 ble_request_local_irk 同算法) */
static void bt_slot_local_irk(uint8_t slot, ble_gap_sec_key_t *out)
{
    extern void btid_derive_irk_for_slot(uint8_t slot, ble_gap_sec_key_t *out);
    if (slot < 1 || slot > BT_SLOT_NUM) slot = 1;
    btid_derive_irk_for_slot(slot, out);
}

/* 该对端是否已在其它有效槽有记录（仅用于保护共享的经典 linkkey 不被误删，
 * 不用于复用/拒绝：其它槽的数据与当前槽完全无关）。 */
static int bt_multi_peer_in_other_slot(const uint8_t *addr)
{
    for (int i = 0; i < BT_SLOT_NUM; i++) {
        if (i != g_cur_slot - 1 && g_slot.slot_valid[i] &&
            memcmp(addr, g_slot.slot_addr[i], 6) == 0) {
            return i + 1;
        }
    }
    return 0;
}

/* ---- 槽位 bond 精确查询(以 对端 + 本槽 local IRK 双键匹配) ----
 * 同一手机可能分别配到槽1/槽2/槽3：对端地址相同，但每条 bond 的 local_irk
 * 不同。必须用目标槽的 IRK 才能唯一命中该槽自己的那条，绝不按地址跨槽匹配。 */
int bt_slot_bond_index(uint8_t slot, const uint8_t *peer_addr)
{
    extern conn_manager_pair_dev_t g_bond_info;
    ble_gap_sec_key_t irk;
    if (slot < 1 || slot > BT_SLOT_NUM || !peer_addr) return -1;
    bt_slot_local_irk(slot, &irk);
    for (int i = 0; i < MAX_PAIR_DEV; i++) {
        if (!g_bond_info.priority[i]) continue;
        if (memcmp(peer_addr, g_bond_info.peer_addr[i].addr.addr, BD_ADDR_LEN) != 0) continue;
        if (memcmp(irk.key, g_bond_info.local_irk[i].key, GAP_KEY_LEN) != 0) continue;
        return i;
    }
    return -1;
}

uint8_t bt_slot_bond_exists(uint8_t slot, const uint8_t *peer_addr)
{
    return (bt_slot_bond_index(slot, peer_addr) >= 0) ? 1 : 0;
}

/* ---- RGB 闪烁指示 (槽位键背光, ws2812b) ---- */
#define BT_BLINK_MS        300
#define RGB_COLOR_BLUE     0x0000FF   /* 连接模式: 蓝闪(等回连/等配对) */
#define RGB_COLOR_YELLOW   0xFFFF00   /* 配对模式(L 键): 黄闪(等新设备配对) */
#define RGB_COLOR_CYAN     0x00FFFF   /* BLE 已连/配对完成, HFP 未建立: 青闪(等 HFP) */
#define BT_RGB_BRIGHTNESS_PCT  10     /* 模式指示亮度系数(%): 10% 调暗, 100=全亮 */
static rt_timer_t g_blink_timer = RT_NULL;
static uint8_t g_blink_slot  = 0;   /* 1~3, 0=未在闪烁 */
static uint32_t g_blink_color = 0;
static uint8_t g_blink_on = 0;

/* ★ 12-19 手动预览让位（修"上位机手动测试点 C3 有时不亮 / 自己熄灭"）:
 * 槽位指示闪烁只写**当前激活槽**那颗灯（槽3 = C3/idx2），300ms 一翻青/黑；BLE 连着但
 * HFP 未建立(或 HFP 掉线)时 ble_app 会调 bt_multi_on_hfp_state(0) 重开青闪，与上位机
 * 手动测试预览共用同一颗像素且无仲裁 ⇒ 刚点的颜色 ≤300ms 被覆盖，界面看起来像
 * "点了没反应/被别的点击弄灭"。这里给每颗像素加预览占用窗口：rgb_apply_task / 按键
 * 路径出灯前调 bt_multi_preview_hold(idx)，窗口内闪烁回调与 start/stop 都不写该像素
 * （定时器保留，到期自动恢复闪烁；待机/关机清场会强制清掉占用并真灭灯）。 */
#define BT_PREVIEW_HOLD_MS  15000
static rt_tick_t g_ind_hold_until = 0;
static uint8_t   g_ind_hold_mask  = 0;   /* bit0..2 = idx0..2 (C1..C3) 被手动预览占用 */

static void ind_hold_expire_if_needed(void)
{
    if (g_ind_hold_mask && (rt_int32_t)(rt_tick_get() - g_ind_hold_until) >= 0)
        g_ind_hold_mask = 0;
}

static int ind_pixel_held(uint8_t slot)
{
    if (slot < 1 || slot > BT_SLOT_NUM) return 0;
    ind_hold_expire_if_needed();
    return (g_ind_hold_mask & (1u << (slot - 1))) ? 1 : 0;
}

void bt_multi_preview_hold(uint8_t idx)
{
    if (idx >= 3) return;
    rt_tick_t now = rt_tick_get();
    if (!g_ind_hold_mask || (rt_int32_t)(now - g_ind_hold_until) >= 0)
        g_ind_hold_mask = 0;
    g_ind_hold_mask |= (uint8_t)(1u << idx);
    g_ind_hold_until = now + rt_tick_from_millisecond(BT_PREVIEW_HOLD_MS);
}

/* ---- 充电指示 (08-26, 08-29 收敛到蓝灯 LED1) ----
 * 硬件: LED1=蓝(PA5)、LED2=黄(PA6)、LED3=绿(PA7)、LED4=红(PA8)。
 * 08-29: LED2(黄)/LED3(绿)不再做充电指示, 交还 ble_led_service 状态灯;
 * 充电指示只由蓝灯 LED1 承担: 充电中亮、充满/拔出灭。
 * 鼠标故障蓝闪也走 LED1(优先): 故障闪烁期间不动 LED1, 恢复时按充电状态恢复常亮。 */
static uint8_t g_charge_state = 0;   /* 0=无充电 1=充电中 2=充满 */

/* 充电指示是否激活。08-31 起 ble_led_service 不再调用它让位(LED1 与 LED2/3/4 无重叠) */
uint8_t bt_multi_charge_active(void)
{
    return (g_charge_state != 0);
}

/* 24bit RGB 每通道按系数缩放(四舍五入), 用于把模式指示灯调暗 */
static uint32_t bt_rgb_dim(uint32_t c)
{
    uint32_t r = (c >> 16) & 0xFF;
    uint32_t g = (c >> 8)  & 0xFF;
    uint32_t b =  c        & 0xFF;
    r = (r * BT_RGB_BRIGHTNESS_PCT + 50) / 100;
    g = (g * BT_RGB_BRIGHTNESS_PCT + 50) / 100;
    b = (b * BT_RGB_BRIGHTNESS_PCT + 50) / 100;
    return (r << 16) | (g << 8) | b;
}

/* ============================ 存储层 ============================ */

void bt_slot_init(void)
{
    rt_flash_read(BT_SLOT_FLASH_ADDR, (uint8_t *)&g_slot, sizeof(g_slot));
    /* 迁移到 v5：地址布局改为"每槽独占字节位"。
     * v3(只有 rand_base) / v4(每槽地址但共用倒数第二字节) 都统一重排一次：
     *   [5..2] 沿用设备前缀，[1] = 0x10 + 槽号，[0] = 换址计数器（从 0 起）
     * ⚠️ 这会改变本机地址 —— 升级后需要在主机端重新配对一次。
     * 但这是必要的：旧布局下三槽的换址序列共用同一段数字，早晚撞车。 */
    if (g_slot.magic == BT_SLOT_MAGIC &&
        (g_slot.version == 3 || g_slot.version == 4)) {
        uint8_t tpl[6] = {0};
        uint8_t oldver = g_slot.version;                 /* 打印用（下面会把 version 改成 5） */
        if (g_slot.version == 4 && g_slot.self_valid) {
            memcpy(tpl, g_slot.self_addr[0], 6);      /* 用槽1 现有前缀 */
        } else {
            memcpy(tpl, g_slot.rand_base, 6);
        }
        { extern uint8_t btid_rand8(void);
          for (int i = 0; i < BT_SLOT_NUM; i++) {
            memcpy(&g_slot.self_addr[i][0], tpl, 6);
            g_slot.self_addr[i][1] = (uint8_t)(0x10 + (i + 1));  /* 0x11/0x12/0x13 独占 */
            /* 计数器起点用真随机：固定从 0 起会让设备间唯一性只剩 4 字节随机
             * （30 位有效熵），万级出货撞车约 4.7%；随机起点补到 38 位。 */
            g_slot.self_addr[i][0] = btid_rand8();
          } }
        g_slot.self_valid = 1;
        /* v6 新增字段位于结构体末尾，旧页里是残留/擦除值：迁移时显式清空 */
        memset(g_slot.cls_lk_valid, 0, sizeof(g_slot.cls_lk_valid));
        memset(g_slot.cls_lk_peer, 0, sizeof(g_slot.cls_lk_peer));
        memset(g_slot.cls_lk_key, 0, sizeof(g_slot.cls_lk_key));
        memset(g_slot.peer_cod, 0, sizeof(g_slot.peer_cod));
        memset(g_slot.boot_pref, 0, sizeof(g_slot.boot_pref));
        g_slot.version = BT_SLOT_VERSION;
        bt_slot_save();
        rt_kprintf("[BTSLOT] migrated v%d->v5: 每槽独占字节位 "
                   "(slot1 %02x:%02x:%02x:%02x:%02x:%02x / slot2 %02x:%02x:%02x:%02x:%02x:%02x / "
                   "slot3 %02x:%02x:%02x:%02x:%02x:%02x)\n",
                   oldver,
                   g_slot.self_addr[0][5], g_slot.self_addr[0][4], g_slot.self_addr[0][3],
                   g_slot.self_addr[0][2], g_slot.self_addr[0][1], g_slot.self_addr[0][0],
                   g_slot.self_addr[1][5], g_slot.self_addr[1][4], g_slot.self_addr[1][3],
                   g_slot.self_addr[1][2], g_slot.self_addr[1][1], g_slot.self_addr[1][0],
                   g_slot.self_addr[2][5], g_slot.self_addr[2][4], g_slot.self_addr[2][3],
                   g_slot.self_addr[2][2], g_slot.self_addr[2][1], g_slot.self_addr[2][0]);
    }
    if (g_slot.magic == BT_SLOT_MAGIC && g_slot.version == 5) {
        /* v5 -> v6: 保留已有槽地址/本机地址/IRK，只新增每槽经典 linkkey 存储 */
        memset(g_slot.cls_lk_valid, 0, sizeof(g_slot.cls_lk_valid));
        memset(g_slot.cls_lk_peer, 0, sizeof(g_slot.cls_lk_peer));
        memset(g_slot.cls_lk_key, 0, sizeof(g_slot.cls_lk_key));
        memset(g_slot.peer_cod, 0, sizeof(g_slot.peer_cod));
        memset(g_slot.boot_pref, 0, sizeof(g_slot.boot_pref));
        g_slot.version = 7;
        bt_slot_save();
        rt_kprintf("[BTSLOT] migrated v5->v6: 每槽独立经典 linkkey 存储\n");
    }
    if (g_slot.magic == BT_SLOT_MAGIC && g_slot.version == 6) {
        /* v6 -> v7: 保留地址/IRK/经典 key，新增每槽 COD 与 boot-first 回连偏好 */
        memset(g_slot.peer_cod, 0, sizeof(g_slot.peer_cod));
        memset(g_slot.boot_pref, 0, sizeof(g_slot.boot_pref));
        g_slot.version = BT_SLOT_VERSION;
        bt_slot_save();
        rt_kprintf("[BTSLOT] migrated v6->v7: 每槽 COD + boot-first 回连偏好\n");
    }
    if (g_slot.magic != BT_SLOT_MAGIC || g_slot.version != BT_SLOT_VERSION) {
        rt_kprintf("[BTSLOT] invalid magic, init defaults\n");
        memset(&g_slot, 0, sizeof(g_slot));
        g_slot.magic = BT_SLOT_MAGIC;
        g_slot.version = BT_SLOT_VERSION;
        g_slot.last_slot = 1;
        bt_slot_save();
    } else {
        if (g_slot.last_slot < 1 || g_slot.last_slot > BT_SLOT_NUM)
            g_slot.last_slot = 1;
        rt_kprintf("[BTSLOT] loaded: last_slot=%d valid=[%d %d %d]\n",
                   g_slot.last_slot,
                   g_slot.slot_valid[0], g_slot.slot_valid[1], g_slot.slot_valid[2]);
    }
}

void bt_slot_save(void)
{
    g_slot.magic = BT_SLOT_MAGIC;
    g_slot.version = BT_SLOT_VERSION;
    rt_flash_erase(BT_SLOT_FLASH_ADDR, 4096);
    rt_flash_write(BT_SLOT_FLASH_ADDR, (const uint8_t *)&g_slot, sizeof(g_slot));
    rt_kprintf("[BTSLOT] saved to flash\n");
}

uint8_t bt_slot_get_last(void)
{
    return g_slot.last_slot;
}

void bt_slot_set_last(uint8_t slot)
{
    if (slot < 1 || slot > BT_SLOT_NUM) return;
    if (g_slot.last_slot == slot) return;
    g_slot.last_slot = slot;
    bt_slot_save();
}

uint8_t bt_slot_get_addr(uint8_t slot, uint8_t *out6)
{
    if (slot < 1 || slot > BT_SLOT_NUM) return 0;
    if (!g_slot.slot_valid[slot - 1]) return 0;
    if (out6) memcpy(out6, g_slot.slot_addr[slot - 1], 6);
    return 1;
}

/* ---- v4: 每槽本地地址（本机自己的 BT 地址，不是对端） ---- */
uint8_t bt_slot_get_self_addr(uint8_t slot, uint8_t *out6)
{
    if (slot < 1 || slot > BT_SLOT_NUM) return 0;
    if (!g_slot.self_valid) return 0;
    if (out6) memcpy(out6, g_slot.self_addr[slot - 1], 6);
    return 1;
}

void bt_slot_set_self_addr(uint8_t slot, const uint8_t *in6)
{
    if (slot < 1 || slot > BT_SLOT_NUM || !in6) return;
    memcpy(g_slot.self_addr[slot - 1], in6, 6);
    g_slot.self_valid = 1;
    bt_slot_save();
}

/* 换址：最低字节 +1。模 256 回绕也不怕 —— 三个槽同时回绕的概率可忽略，
 * 这里仍做一次碰撞检查，撞上就再 +1。 */
void bt_slot_rotate_self_addr(uint8_t slot)
{
    if (slot < 1 || slot > BT_SLOT_NUM || !g_slot.self_valid) return;
    uint8_t *a = g_slot.self_addr[slot - 1];
    uint8_t old = a[0];

    /* ★ 11-28 v5：只有最低字节是"换址计数器"，倒数第二字节固定为本槽专属
     * （0x11/0x12/0x13）。三槽的序列各自在自己的字节位上走，永远不会相交 ——
     * 旧实现三槽共用倒数第二字节，靠"撞槽检查"临时避让，历史序列仍会交叉。
     * 这里顺手把 [1] 钉正，兼容从旧布局升级过来、尚未重排的残留数据。 */
    a[1] = (uint8_t)(0x10 + slot);
    a[0] = (uint8_t)(a[0] + 1);

    rt_kprintf("[BTSLOT] slot%d 换址 0x%02x->0x%02x, 新本地地址 %02x:%02x:%02x:%02x:%02x:%02x\n",
               slot, old, a[0], a[5], a[4], a[3], a[2], a[1], a[0]);
    bt_slot_save();
}

void bt_slot_set_addr(uint8_t slot, const uint8_t *addr6)
{
    if (slot < 1 || slot > BT_SLOT_NUM || !addr6) return;
    if (g_slot.slot_valid[slot - 1] &&
        memcmp(g_slot.slot_addr[slot - 1], addr6, 6) == 0)
        return;   /* 无变化, 不写 Flash */
    g_slot.slot_valid[slot - 1] = 1;
    memcpy(g_slot.slot_addr[slot - 1], addr6, 6);
    /* v7: 槽位换了新对端，旧对端的 COD / 回连偏好不再属于本槽 */
    g_slot.peer_cod[slot - 1] = 0;
    g_slot.boot_pref[slot - 1] = BT_SLOT_BOOT_PREF_UNKNOWN;
    /* v6: 槽位换了新对端，旧对端的经典 linkkey 不再属于本槽，清掉避免错用 */
    if (g_slot.cls_lk_valid[slot - 1] &&
        memcmp(g_slot.cls_lk_peer[slot - 1], addr6, 6) != 0) {
        g_slot.cls_lk_valid[slot - 1] = 0;
        memset(g_slot.cls_lk_peer[slot - 1], 0, 6);
        memset(g_slot.cls_lk_key[slot - 1], 0, 16);
    }
    bt_slot_save();
}

void bt_slot_clear(uint8_t slot)
{
    if (slot < 1 || slot > BT_SLOT_NUM) return;
    uint8_t s = (uint8_t)(slot - 1);
    /* v1.4.94: 即使 slot_valid 已被 boot_select 提前清零，也要把同槽残留的
     * 经典 linkkey / COD / 回连偏好一起清干净。之前这里 if(!slot_valid) return，
     * 导致 PAIR 模式换址后旧经典 key 还留在槽里；随后 CTKD 回调误判
     * “本槽已有经典 key”，保留下单边 CTKD key 或旧 key 并 repush 给 HCISM。 */
    uint8_t had = (g_slot.slot_valid[s] || g_slot.cls_lk_valid[s] || g_slot.peer_cod[s] ||
                   g_slot.boot_pref[s] != BT_SLOT_BOOT_PREF_UNKNOWN) ? 1 : 0;
    g_slot.slot_valid[s] = 0;
    memset(g_slot.slot_addr[s], 0, 6);
    g_slot.peer_cod[s] = 0;
    g_slot.boot_pref[s] = BT_SLOT_BOOT_PREF_UNKNOWN;
    g_slot.cls_lk_valid[s] = 0;
    memset(g_slot.cls_lk_peer[s], 0, 6);
    memset(g_slot.cls_lk_key[s], 0, 16);
    if (had) bt_slot_save();
}

/* ---- v6: 每槽独立经典 linkkey ---- */
void bt_slot_cls_key_save(uint8_t slot, const uint8_t *peer6, const uint8_t *key16)
{
    if (slot < 1 || slot > BT_SLOT_NUM || !peer6 || !key16) return;
    /* 新配对/CTKD 已经产出本槽的新经典 key：取消之前 PAIR 模式排队的
     * “5s 后删旧身份经典 linkkey”定时器。否则快速配对时该定时器会在新 key
     * 保存之后才触发，把刚建立的新 key 删掉，主机只好再次经典配对(第二次密钥)。 */
    if (g_cls_key_del_pending && memcmp(g_cls_key_del_addr, peer6, 6) == 0) {
        g_cls_key_del_pending = 0;
        if (g_cls_key_del_timer) rt_timer_stop(g_cls_key_del_timer);
        rt_kprintf("[BTSLOT] 新经典 key 已保存, 取消待执行的旧 key 删除定时器\n");
    }
    uint8_t s = (uint8_t)(slot - 1);
    if (g_slot.cls_lk_valid[s] &&
        memcmp(g_slot.cls_lk_peer[s], peer6, 6) == 0 &&
        memcmp(g_slot.cls_lk_key[s], key16, 16) == 0)
        return;   /* 无变化, 不写 Flash */
    g_slot.cls_lk_valid[s] = 1;
    memcpy(g_slot.cls_lk_peer[s], peer6, 6);
    memcpy(g_slot.cls_lk_key[s], key16, 16);
    bt_slot_save();
    rt_kprintf("[BTSLOT] cls key saved slot%u peer %02x:%02x:%02x:%02x:%02x:%02x key0=%02x\n",
               slot, peer6[5], peer6[4], peer6[3], peer6[2], peer6[1], peer6[0], key16[0]);
}

uint8_t bt_slot_cls_key_get(uint8_t slot, uint8_t *peer6, uint8_t *key16)
{
    if (slot < 1 || slot > BT_SLOT_NUM) return 0;
    uint8_t s = (uint8_t)(slot - 1);
    if (!g_slot.cls_lk_valid[s]) return 0;
    if (peer6) memcpy(peer6, g_slot.cls_lk_peer[s], 6);
    if (key16) memcpy(key16, g_slot.cls_lk_key[s], 16);
    return 1;
}

void bt_slot_cls_key_clear(uint8_t slot)
{
    if (slot < 1 || slot > BT_SLOT_NUM) return;
    uint8_t s = (uint8_t)(slot - 1);
    if (!g_slot.cls_lk_valid[s]) return;
    g_slot.cls_lk_valid[s] = 0;
    memset(g_slot.cls_lk_peer[s], 0, 6);
    memset(g_slot.cls_lk_key[s], 0, 16);
    bt_slot_save();
    rt_kprintf("[BTSLOT] cls key cleared slot%u\n", slot);
}

/* ---- v7: 每槽对端 COD 与 boot-first 回连偏好 ---- */
uint32_t bt_slot_get_peer_cod(uint8_t slot)
{
    if (slot < 1 || slot > BT_SLOT_NUM) return 0;
    return g_slot.peer_cod[slot - 1];
}

void bt_slot_set_peer_cod(uint8_t slot, const uint8_t *peer6, uint32_t cod)
{
    if (slot < 1 || slot > BT_SLOT_NUM || !cod) return;
    uint8_t s = (uint8_t)(slot - 1);
    /* 只接受当前槽自己的对端，避免切槽/旧事件把别的设备的 COD 写进来 */
    if (!g_slot.slot_valid[s]) return;
    if (peer6 && memcmp(peer6, g_slot.slot_addr[s], 6) != 0) return;
    if (g_slot.peer_cod[s] == cod) return;   /* 无变化, 不写 Flash */
    g_slot.peer_cod[s] = cod;
    bt_slot_save();
    rt_kprintf("[BTSLOT] slot%u peer COD saved: 0x%06x (major=%u)\n",
               slot, (unsigned)cod, (unsigned)((cod >> 8) & 0x1F));
}

uint8_t bt_slot_get_boot_pref(uint8_t slot)
{
    if (slot < 1 || slot > BT_SLOT_NUM) return BT_SLOT_BOOT_PREF_UNKNOWN;
    return g_slot.boot_pref[slot - 1];
}

void bt_slot_set_boot_pref(uint8_t slot, uint8_t pref)
{
    if (slot < 1 || slot > BT_SLOT_NUM) return;
    if (pref != BT_SLOT_BOOT_PREF_UNKNOWN && pref != BT_SLOT_BOOT_PREF_ACTIVE &&
        pref != BT_SLOT_BOOT_PREF_LISTEN) return;
    uint8_t s = (uint8_t)(slot - 1);
    if (g_slot.boot_pref[s] == pref) return;   /* 无变化, 不写 Flash */
    g_slot.boot_pref[s] = pref;
    bt_slot_save();
    rt_kprintf("[BTSLOT] slot%u boot_pref saved: %u (%s)\n", slot, (unsigned)pref,
               pref == BT_SLOT_BOOT_PREF_LISTEN ? "listen first" :
               pref == BT_SLOT_BOOT_PREF_ACTIVE ? "active connect" : "unknown");
}

uint8_t bt_slot_get_rand_base(uint8_t *out6)
{
    if (!g_slot.rand_valid) return 0;
    if (out6) memcpy(out6, g_slot.rand_base, 6);
    return 1;
}

void bt_slot_set_rand_base(const uint8_t *base6)
{
    if (!base6) return;
    if (g_slot.rand_valid &&
        memcmp(g_slot.rand_base, base6, 6) == 0)
        return;   /* 无变化, 不写 Flash */
    g_slot.rand_valid = 1;
    memcpy(g_slot.rand_base, base6, 6);
    bt_slot_save();
}

/* ============================ RGB 指示 ============================ */

static void blink_cb(void *param)
{
    (void)param;
    if (!g_blink_slot) return;
    /* 手动预览占用该像素：本拍不输出（保持预览色），g_blink_on 也不翻，到期自然恢复 */
    if (ind_pixel_held(g_blink_slot))
        return;
    g_blink_on = !g_blink_on;
    rgb_led_show(g_blink_slot - 1, g_blink_on ? g_blink_color : 0x000000);
}

static void bt_multi_led_start(uint8_t slot, uint32_t color)
{
    if (slot < 1 || slot > BT_SLOT_NUM) return;
    color = bt_rgb_dim(color);   /* 统一压暗到 BT_RGB_BRIGHTNESS_PCT(闪烁+初始点亮都生效) */
    g_blink_slot = slot;
    g_blink_color = color;
    g_blink_on = 1;
    if (!g_blink_timer) {
        g_blink_timer = rt_timer_create("btslot_blk", blink_cb, RT_NULL,
            rt_tick_from_millisecond(BT_BLINK_MS),
            RT_TIMER_FLAG_PERIODIC | RT_TIMER_FLAG_SOFT_TIMER);
    }
    if (g_blink_timer) {
        rt_timer_stop(g_blink_timer);
        rt_timer_start(g_blink_timer);
    }
    /* 预览占用该像素时不抢写；定时器继续跑，占用到期后 blink_cb 自然接管 */
    if (!ind_pixel_held(slot))
        rgb_led_show(slot - 1, color);
}

static void bt_multi_led_stop(void)
{
    if (g_blink_timer) rt_timer_stop(g_blink_timer);
    /* 停闪时只在未被手动预览占用时写黑；否则会把用户刚点亮的测试色一起灭掉 */
    if (g_blink_slot && !ind_pixel_held(g_blink_slot))
        rgb_led_show(g_blink_slot - 1, 0x000000);
    g_blink_slot = 0;
}

void bt_multi_led_stop_all(void)
{
    /* 待机/关机清场：先取出原闪烁槽，清除预览占用后再强制灭该灯（不能因占用跳过） */
    uint8_t slot = g_blink_slot;
    g_ind_hold_mask = 0;
    g_ind_hold_until = 0;
    if (g_blink_timer) rt_timer_stop(g_blink_timer);
    if (slot) rgb_led_show(slot - 1, 0x000000);
    g_blink_slot = 0;
}

/* 09-16: 抑制槽位指示闪烁。进待机前由 power.c 置 1 —— 连接态待机会【主动断 BLE】,
 * 断开事件随即调 bt_multi_on_disconnected() → bt_multi_start_indication() 起一个 PERIODIC
 * 闪烁软定时器; 只要该定时器还有周期, PM 框架就永远到不了 tick==MAX → DEEP 进不去
 * (降级 IDLE) → 整晚高电流把电池耗光(用户实测: 47% 睡一晚耗干)。置 1 后既立即停闪,
 * 也不允许再起定时器; 唤醒时由 power_resume_from_deep 置 0 恢复指示。 */
static uint8_t g_ind_suppress = 0;

void bt_multi_suppress_indication(uint8_t on)
{
    g_ind_suppress = on ? 1 : 0;
    if (g_ind_suppress) {
        g_ind_hold_mask = 0;   /* 进待机清场：清除预览占用，确保槽位灯真灭 */
        g_ind_hold_until = 0;
        bt_multi_led_stop();
    }
}

/* ---- 鼠标故障蓝闪(08-29): 蓝灯 LED1(PA5), 非按键 RGB ----
 * 用户指定: 鼠标移动出问题时用 LED1(PA5)蓝色闪烁提示(08-27 原为 LED4 红灯)。
 * 蓝灯同时承担充电指示(bt_multi_set_charge): 常亮=充电中, 蓝闪=鼠标故障,
 * 故障闪烁优先(bt_multi_set_charge 会检查 g_mouse_err_led); 故障恢复时按
 * g_charge_state 还原充电常亮/熄灭。BLE 状态灯(LED2/3/4)不受影响。 */
#define MOUSE_ERR_BLINK_MS  300
static uint8_t g_mouse_err_led = 0;      /* 1=鼠标故障蓝闪激活 */
static uint8_t g_mouse_err_blink_on = 0;
static rt_timer_t g_mouse_err_timer = RT_NULL;

static void mouse_err_blink_cb(void *param)
{
    (void)param;
    if (!g_mouse_err_led) return;
    g_mouse_err_blink_on = !g_mouse_err_blink_on;
    led_status(BSP_LED1_PIN, g_mouse_err_blink_on ? BSP_LED1_ACTIVE : !BSP_LED1_ACTIVE);
}

/* 鼠标故障蓝闪(08-29): main.c 的 IMU 看门狗判停后 LED1(PA5)蓝闪提示"移动通道异常",
 * 恢复后熄灭并还原充电常亮(若正在充电)。 */
void bt_multi_set_mouse_error(uint8_t err)
{
    if (err) {
        if (g_mouse_err_led) return;
        g_mouse_err_led = 1;
        g_mouse_err_blink_on = 1;
        if (!g_mouse_err_timer) {
            g_mouse_err_timer = rt_timer_create("mse_err", mouse_err_blink_cb, RT_NULL,
                rt_tick_from_millisecond(MOUSE_ERR_BLINK_MS),
                RT_TIMER_FLAG_PERIODIC | RT_TIMER_FLAG_SOFT_TIMER);
        }
        if (g_mouse_err_timer) rt_timer_start(g_mouse_err_timer);
        led_status(BSP_LED1_PIN, BSP_LED1_ACTIVE);
    } else {
        if (!g_mouse_err_led) return;
        g_mouse_err_led = 0;
        if (g_mouse_err_timer) rt_timer_stop(g_mouse_err_timer);
        /* 熄灭蓝灯; 充电中则还原常亮 */
        led_status(BSP_LED1_PIN, (g_charge_state == 1) ? BSP_LED1_ACTIVE : !BSP_LED1_ACTIVE);
    }
}

/* 鼠标故障蓝闪是否激活(ble_led_service 让位用, 同 bt_multi_charge_active 模式) */
uint8_t bt_multi_mouse_error_active(void)
{
    return g_mouse_err_led;
}

/* 充电指示(08-29 收敛到蓝灯 LED1): 0=无充电 1=充电中 2=充满。
 * 充电中 -> 蓝灯(LED1)亮; 充满/拔出 -> 蓝灯灭。
 * 由 main.c 的 1s 轮询按内置充电器 detect/full 状态调用。
 * 槽位 RGB(蓝牙模式灯)与 ble_led_service 状态灯(LED2/3/4)均不受影响;
 * 鼠标故障蓝闪(bt_multi_set_mouse_error)优先 —— 故障闪烁期间不动 LED1,
 * 故障恢复时按 g_charge_state 还原充电常亮。 */
void bt_multi_set_charge(uint8_t state)
{
    uint8_t old = g_charge_state;
    if (state > 2) state = 2;
    g_charge_state = state;
    if (old == state) return;

    /* 08-29: LED2(黄)/LED3(绿)不再做充电指示, 充电指示只由蓝灯 LED1 承担 */
    if (!g_mouse_err_led)
        led_status(BSP_LED1_PIN, (state == 1) ? BSP_LED1_ACTIVE : !BSP_LED1_ACTIVE);
}

/* 按当前充电状态恢复蓝灯(LED1)充电指示(08-29): 开机电量显示等临时占用 LED1
 * 结束后调用, 避免把充电常亮误灭。鼠标故障蓝闪优先, 闪烁期间不动。 */
void bt_multi_restore_charge_led(void)
{
    if (g_mouse_err_led) return;
    led_status(BSP_LED1_PIN, (g_charge_state == 1) ? BSP_LED1_ACTIVE : !BSP_LED1_ACTIVE);
}

static uint8_t g_hfp_live = 0;   /* HFP(经典语音)是否已建立; ble_app.c 事件通知更新 */

/* 当前槽是否真正"连接就绪"(槽位灯熄灭判据):
 * - HID 主通道 = BLE: 必须 BLE 真正连上才算就绪；经典 HFP 只负责麦克风，
 *   它先连上不能把"等 BLE 回连"的蓝闪灭掉（12-23 实测: BLE HID 槽 HFP 先连，
 *   灯被直接灭掉，但 BLE 一直没连、键鼠不可用）。
 * - HID 主通道 = 经典: 沿用 bt_host_linked()，任一宿主/经典 ACL 在即算就绪。 */
static uint8_t bt_multi_slot_ready(void)
{
    extern int bt_host_linked(void);
    { extern uint8_t key_config_hid_transport(void);
      extern ble_hid_env_t g_hid_env;
      if (key_config_hid_transport() == KEY_CONFIG_HID_BLE)
          return g_hid_env.is_connected ? 1 : 0; }
    return bt_host_linked() ? 1 : 0;
}

/* 切槽时清除旧槽的 HFP 存活标记, 避免新槽 BLE 一连上就误判 HFP 也已就绪 */
void bt_multi_reset_link_state(void)
{
    g_hfp_live = 0;
}

/* HFP 状态通知(ble_app.c 在 HFP connected/disconnected 时调用):
 * hfp_on=1 -> 熄灭模式指示(全链路 OK)
 * hfp_on=0 -> BLE 仍连则青色闪(等 HFP 重建); BLE 未连则由蓝/黄闪管 */
void bt_multi_on_hfp_state(uint8_t hfp_on)
{
    extern int bt_host_linked(void);
    g_hfp_live = hfp_on;
    /* HID 走 BLE 但 BLE 还没连上: HFP(麦克风)连上也未就绪，保持/恢复蓝闪等 BLE 回连 */
    { extern uint8_t key_config_hid_transport(void);
      extern ble_hid_env_t g_hid_env;
      if (key_config_hid_transport() == KEY_CONFIG_HID_BLE && !g_hid_env.is_connected) {
          if (bt_host_linked())
              bt_multi_led_start(g_cur_slot, RGB_COLOR_BLUE);
          return;
      } }
    /* 10-31: 原来用 g_hid_env.is_connected(BLE) 判据 —— 手机只走经典蓝牙，
     * BLE 永远不连 ⇒ 这里直接 return，HFP 就绪后槽位灯**永远不熄灭**。改判"任一宿主已连"。 */
    if (!bt_host_linked()) return;
    /* ★ 11-25 经典关闭时，HFP 状态变化不应再点亮"等 HFP"的青色 */
    { extern uint8_t key_config_bt_flags(void);
      if (!(key_config_bt_flags() & KEY_CONFIG_BT_CLASSIC_EN)) {
          bt_multi_led_stop();
          return;
      } }
    if (hfp_on)
        bt_multi_led_stop();
    else
        bt_multi_led_start(g_cur_slot, RGB_COLOR_CYAN);
}

/* ============================ 配对窗口 ============================ */
/* ⚠️ 方案B(每槽独立 BD_ADDR)整改: 旧的"配对模式防抢连拒绝列表"(收集其他槽位
 * + SDK 全部 bond 地址, 配对模式下一律断开)已整体移除。
 * 原因: 方案B 下每槽地址不同 —— 绑定在别的地址下的设备看不见本槽广播, 不存在
 * 抢配风险; 拒绝列表反而把用户想配进本槽的"已在别的槽配过的设备"挡在门外
 * (实测: 槽1 配完电脑, L2 想把它配进槽2 → PAIR window reject 被拒 / SMP 120)。
 * 当前槽位旧设备的防抢配由 bt_multi_apply_mode() 按本槽旧 IRK 删除旧 bond
 * 天然覆盖(bond 已删, 旧设备回连无法认证)。 */

uint8_t bt_multi_is_pairing_window(void)
{
    /* 只有显式 L 键配对模式才算"配对窗口"。空槽 C 键连接模式 = 连接模式,
     * 接受任何设备(已配对→记录/连接, 新设备→正常配对)。 */
    return (g_cur_mode == BT_MODE_PAIR);
}

/* ============================ 配对删除 ============================ */

/* 删除"指定本地 IRK"名下的所有 BLE bond（该 IRK 唯一对应本槽旧本机身份）。
 * 只按本槽旧 IRK 精确匹配，绝不会碰到其它槽(每槽 IRK 各不相同)。
 * SDK 删除后会重排 priority，所以逐条重新扫描。返回删除条数。 */
static int bt_multi_clear_bonds_by_irk(const ble_gap_sec_key_t *irk)
{
    extern conn_manager_pair_dev_t g_bond_info;
    int cleared = 0;
    for (int pass = 0; pass < MAX_PAIR_DEV; pass++) {
        int hit = -1;
        for (int i = 0; i < MAX_PAIR_DEV; i++) {
            if (!g_bond_info.priority[i]) continue;
            if (memcmp(g_bond_info.local_irk[i].key, irk->key, GAP_KEY_LEN) == 0) {
                hit = i;
                break;
            }
        }
        if (hit < 0) break;
        ble_gap_addr_t pa = g_bond_info.peer_addr[hit];
        rt_kprintf("[BTSLOT] slot%d 删除本槽旧身份 bond #%d (peer %02x:%02x:%02x:%02x:%02x:%02x)\n",
                   g_cur_slot, hit, pa.addr.addr[5], pa.addr.addr[4], pa.addr.addr[3],
                   pa.addr.addr[2], pa.addr.addr[1], pa.addr.addr[0]);
        uint8_t ret = connection_manager_delete_bond_by_local_irk(pa, irk);
        if (ret != 0) {
            rt_kprintf("[BTSLOT] delete by local irk failed ret=%d\n", ret);
            break;
        }
        cleared++;
    }
    return cleared;
}

/* 经典 linkkey 受协议栈按对端地址单条存储所限：只有该对端未被其它槽引用时
 * 才安排延迟删除，避免清空本槽时破坏其它槽的经典连接。 */
static void bt_multi_clear_classic_key(const uint8_t *addr)
{
    int other_slot = bt_multi_peer_in_other_slot(addr);
    if (other_slot) {
        rt_kprintf("[BTSLOT] peer also in slot%d, keep shared classic linkkey\n", other_slot);
        return;
    }
    /* ★★★ 11-28 延迟删除经典 linkkey：
     * 直接在这里删会在 BLE 初始化刚结束时撞上 SPP 的 SDP 请求 → 开机必崩
     * （spp_srv_client_sdp_req 空指针）。改成**栈完全就绪 5 秒后**删除。
     * 为什么仍要删：换址后电脑侧没有新地址对应的经典密钥，旧 key 只会让
     * page 被拒（实测 ACL 建不起来、键盘报文 NOT-READY 全丢）。
     * 删掉后由主机重新配对经典，双方重新协商 linkkey。 */
    memcpy(g_cls_key_del_addr, addr, 6);
    g_cls_key_del_pending = 1;
    rt_kprintf("[BTSLOT] 经典 linkkey 将在 5s 后删除(避开 SDP 初始化)\n");
}

/* ============================ 状态机 ============================ */

/* 上电读按键电平(active-low, 按下=0): 检测到按下即锁定生效。
 * ⚠️ 不做长时间复读确认 —— 用户"看到 RGB 亮即可松手", 短按(几十 ms)也必须识别;
 * 若用 mdelay 复读, 短按会在复读窗口内已松开 → 判定"无按键" → 走默认槽位,
 * 表现为"松开太快就异常"。上电到此时按键 pin 已配置上拉且电平稳定, 单次读取可靠。 */
static int key_pressed_at_boot(uint32_t pin)
{
    return (rt_pin_read(pin) == 0) ? 1 : 0;
}

/* 开机时是否有任一蓝牙切换/配对键(C1-C3 选槽, L1-L3 配对)被按住 */
int bt_multi_boot_key_pressed(void)
{
    int hit = 0;
#ifdef BSP_KEY_C1_PIN
    if (key_pressed_at_boot(BSP_KEY_C1_PIN)) hit = 1;
#endif
#ifdef BSP_KEY_C2_PIN
    if (key_pressed_at_boot(BSP_KEY_C2_PIN)) hit = 1;
#endif
#ifdef BSP_KEY_C3_PIN
    if (key_pressed_at_boot(BSP_KEY_C3_PIN)) hit = 1;
#endif
#ifdef BSP_KEY_L1_PIN
    if (key_pressed_at_boot(BSP_KEY_L1_PIN)) hit = 1;
#endif
#ifdef BSP_KEY_L2_PIN
    if (key_pressed_at_boot(BSP_KEY_L2_PIN)) hit = 1;
#endif
#ifdef BSP_KEY_L3_PIN
    if (key_pressed_at_boot(BSP_KEY_L3_PIN)) hit = 1;
#endif
    return hit;
}

void bt_multi_boot_select(void)
{
    uint8_t slot = 0;
    uint8_t mode = BT_MODE_CONNECT;

#ifdef BSP_KEY_C1_PIN
    if (key_pressed_at_boot(BSP_KEY_C1_PIN)) { slot = 1; mode = BT_MODE_CONNECT; }
#endif
#ifdef BSP_KEY_C2_PIN
    if (!slot && key_pressed_at_boot(BSP_KEY_C2_PIN)) { slot = 2; mode = BT_MODE_CONNECT; }
#endif
#ifdef BSP_KEY_C3_PIN
    if (!slot && key_pressed_at_boot(BSP_KEY_C3_PIN)) { slot = 3; mode = BT_MODE_CONNECT; }
#endif
#ifdef BSP_KEY_L1_PIN
    if (!slot && key_pressed_at_boot(BSP_KEY_L1_PIN)) { slot = 1; mode = BT_MODE_PAIR; }
#endif
#ifdef BSP_KEY_L2_PIN
    if (!slot && key_pressed_at_boot(BSP_KEY_L2_PIN)) { slot = 2; mode = BT_MODE_PAIR; }
#endif
#ifdef BSP_KEY_L3_PIN
    if (!slot && key_pressed_at_boot(BSP_KEY_L3_PIN)) { slot = 3; mode = BT_MODE_PAIR; }
#endif

    if (!slot) {
        slot = bt_slot_get_last();
        mode = BT_MODE_CONNECT;
        rt_kprintf("[BTSLOT] boot: no key -> last slot%d (connect)\n", slot);
    } else {
        rt_kprintf("[BTSLOT] boot: slot%d mode=%s\n", slot, mode ? "PAIR" : "CONNECT");
    }

    /* 连接模式但槽位无配对记录: 空槽连接模式 = 待配对(黄闪, 见 start_indication),
     * 接受任何设备(已配对→记录/连接, 新设备→正常配对), 连接成功由
     * on_connected/on_paired 记录到槽位, 自动补齐槽位地址。 */
    {
        uint8_t _a[6];
        if (mode == BT_MODE_CONNECT && !bt_slot_get_addr(slot, _a))
            rt_kprintf("[BTSLOT] slot%d empty: CONNECT accepts any device (connect), will record on connect\n", slot);
    }

    g_cur_slot = slot;
    g_cur_mode = mode;
    g_mode_applied = 0;

    /* ★★ 11-28 配对模式换址（对标多槽键盘的做法）：
     * 老主机手里是"旧地址 + 旧密钥"，地址一换它就根本找不到设备，
     * 不可能再静默抢占槽位；新设备则以新地址完成配对。
     * 时机必须在这里（BLE 身份回调 ble_request_public_address 之前）。
     * 同时清掉本槽的设备记录 —— 旧记录绑的是旧地址，已作废。 */
    if (mode == BT_MODE_PAIR) {
        /* 暂存本槽旧的设备记录地址(用于经典 linkkey 清理)与旧的本地 IRK
         * (换址前派生；apply_mode 里按旧 IRK 精确删除本槽旧身份的 BLE bond,
         *  不会影响其它槽)。 */
        g_pair_prev_valid = 0;
        g_pair_prev_irk_valid = 1;
        bt_slot_local_irk(slot, &g_pair_prev_irk);
        if (g_slot.slot_valid[slot - 1]) {
            memcpy(g_pair_prev_peer, g_slot.slot_addr[slot - 1], 6);
            g_pair_prev_valid = 1;
        }
        /* ★★★ 11-28 定案：配对模式**必须换址**（用户明确要求）。
         * 理由：不换址的话，电脑拿着旧记录会直接连上来，配对模式形同虚设。
         * 换址的代价是旧本机身份下的 bond 需要清掉；在 apply_mode 中按旧 IRK 精确删除，
         * 仅清本槽旧身份，绝不波及其它槽。 */
        bt_slot_rotate_self_addr(slot);
        if (g_slot.slot_valid[slot - 1] || g_slot.cls_lk_valid[slot - 1] ||
            g_slot.peer_cod[slot - 1] || g_slot.boot_pref[slot - 1] != BT_SLOT_BOOT_PREF_UNKNOWN) {
            bt_slot_clear(slot);   /* 连旧经典 key/COD/偏好一起清，避免残留被后续误用 */
            rt_kprintf("[BTSLOT] slot%d 旧设备记录已清除(地址已变, 旧配对作废)\n", slot);
        }
    }

    bt_slot_set_last(slot);
}

/* 运行中快捷切槽(L3+C1/C2/C3) —— 不重启。
 * 具体断链/换 BD_ADDR/换 IRK/重广播编排在 ble_app.c，那里能直接访问
 * 广播、BLE 连接态和经典回连状态机；这里只做入口转发。 */
int bt_multi_hotkey_switch(uint8_t slot)
{
    if (slot < 1 || slot > BT_SLOT_NUM) return 0;
    if (slot == g_cur_slot) {
        rt_kprintf("[BTSLOT] hotkey: already slot%d, keep current\n", slot);
        return 0;
    }
    { extern int ble_app_switch_slot_runtime(uint8_t slot);
      return ble_app_switch_slot_runtime(slot); }
}

/* 旧链路已断开后由 ble_app 调用：提交目标槽并落盘 last_slot。
 * 必须在重设 BD_ADDR/IRK、重开广播之前提交，后续白名单/键配置/指示都读 g_cur_slot。 */
void bt_multi_commit_hotkey_slot(uint8_t slot)
{
    if (slot < 1 || slot > BT_SLOT_NUM) return;
    g_cur_slot = slot;
    g_cur_mode = BT_MODE_CONNECT;
    g_mode_applied = 1;          /* 连接模式不做配对模式清 bond 流程 */
    bt_slot_set_last(slot);
    rt_kprintf("[BTSLOT] hotkey committed -> slot%d (connect, no reboot)\n", slot);
}

uint8_t bt_multi_get_slot(void) { return g_cur_slot; }
uint8_t bt_multi_get_mode(void) { return g_cur_mode; }

/* RGB 已初始化后调用(幂等): 未连接 -> 启动闪烁; 已连接 -> 保持熄灭。
 * 黄闪 = 待配对: 显式 L 键配对模式 + 空槽连接模式(C 键/开机, 无配对信息)。
 * 蓝闪 = 等回连: 连接模式且槽位已有配对设备(只等它回连)。
 * 配对成功后 on_paired 记录地址到槽位, 指示灯转青闪/灭。 */
void bt_multi_start_indication(void)
{
    /* v1.3.66: USB 麦克风模式蓝牙关停，不点槽位回连/配对灯 */
    { extern volatile uint8_t g_vk_bt_disabled;
      if (g_vk_bt_disabled) return; }

    if (g_ind_suppress) return;   /* 09-16: 待机拆卸中 —— 不要起闪烁定时器(否则 DEEP 进不去) */
    /* ★ 10-31 修"按按键槽位灯就闪"：原判据是 g_hid_env.is_connected(BLE)。
     * 手机只走经典蓝牙，BLE 从不连 ⇒ 每次按键从深睡唤醒都会走
     * ble_app_wakeup_advertise() → bt_multi_start_indication() → 重开"等回连蓝闪"，
     * 用户看到的正是"按一下键槽位灯闪一下"。
     * 改成按当前槽 HID 通道判断是否真正就绪(BLE HID 槽必须等 BLE 回连)。 */
    if (bt_multi_slot_ready()) {
        bt_multi_led_stop();
        return;
    }
    if (g_blink_slot) return;   /* 已在闪烁 */
    uint8_t addr[6];
    /* 08-29: 空槽连接模式(C 键/开机) = 待配对, 黄闪提示"可配对";
     * 槽位已有配对设备 = 等回连, 蓝闪。 */
    uint8_t pair_like = (g_cur_mode == BT_MODE_PAIR) || !bt_slot_get_addr(g_cur_slot, addr);
    bt_multi_led_start(g_cur_slot, pair_like ? RGB_COLOR_YELLOW : RGB_COLOR_BLUE);
}

/* BLE 栈就绪后调用(ble_hid_do_init 内, 广播前): L 键配对模式 -> 删除该槽位配对 */
void bt_multi_apply_mode(void)
{
    if (g_mode_applied) return;
    g_mode_applied = 1;
    /* 仅显式 L 键配对模式: 清完当前槽旧身份的 bond(旧设备回连无法认证, 天然防抢配)。
     * C 键连接模式(含空槽)不做任何处理: 空槽也接受已配对设备回连并记录到槽位。 */
    if (g_cur_mode == BT_MODE_PAIR) {
        { extern void bt_dump_bonds(const char *); bt_dump_bonds("PAIR mode entry"); }
        /* 1) BLE 侧: 只按"本槽换址前的旧 IRK"删除该槽旧身份的 bond。
         *    每槽 IRK 不同，因此不会碰到其它槽的任何数据；也不再做"整表清空"。
         *    旧记录地址若仍存在(用于经典 key 清理)。 */
        if (g_pair_prev_irk_valid) {
            int n = bt_multi_clear_bonds_by_irk(&g_pair_prev_irk);
            rt_kprintf("[BTSLOT] slot%d 清理旧身份 BLE bond: %d 条\n", g_cur_slot, n);
            g_pair_prev_irk_valid = 0;
        }
        /* 2) 经典侧: 只在本槽确有旧记录、且该对端未被其它槽引用时延迟删除 key */
        if (g_pair_prev_valid) {
            uint8_t old[6];
            memcpy(old, g_pair_prev_peer, 6);
            g_pair_prev_valid = 0;
            rt_kprintf("[BTSLOT] slot%d 清理旧记录 peer %02x:%02x:%02x:%02x:%02x:%02x\n",
                       g_cur_slot, old[5], old[4], old[3], old[2], old[1], old[0]);
            bt_multi_clear_classic_key(old);
        }
        if (g_cls_key_del_pending) {
            if (!g_cls_key_del_timer) {
                g_cls_key_del_timer = rt_timer_create("clskdel", cls_key_del_cb, RT_NULL,
                    rt_tick_from_millisecond(5000),
                    RT_TIMER_FLAG_ONE_SHOT | RT_TIMER_FLAG_SOFT_TIMER);
            }
            if (g_cls_key_del_timer) {
                rt_timer_control(g_cls_key_del_timer, RT_TIMER_CTRL_SET_TIME,
                                 &(rt_tick_t){rt_tick_from_millisecond(5000)});
                rt_timer_start(g_cls_key_del_timer);
            }
        }
        /* 本槽记录在此前 boot_select 已清除；保险再清一次(仅当前槽) */
        bt_slot_clear(g_cur_slot);
        { extern void bt_dump_bonds(const char *); bt_dump_bonds("after slot clear"); }
    }
}

/* ---- 事件回调 ---- */

/* 在 SDK bonded 列表中找与 addr 匹配的 identity 地址(比连接事件里的地址更稳)。
 * 只匹配属于当前槽位(对端地址 + 本槽本地 IRK)的 bond，不读取/引用其它槽。 */
static uint8_t find_identity_addr(const uint8_t *addr, uint8_t *out6)
{
    extern conn_manager_pair_dev_t g_bond_info;
    ble_gap_sec_key_t my_irk;
    bt_slot_local_irk(g_cur_slot, &my_irk);
    for (int i = 0; i < MAX_PAIR_DEV; i++) {
        if (!g_bond_info.priority[i]) continue;
        if (memcmp(addr, g_bond_info.peer_addr[i].addr.addr, 6) != 0) continue;
        if (memcmp(my_irk.key, g_bond_info.local_irk[i].key, GAP_KEY_LEN) != 0) continue;
        memcpy(out6, g_bond_info.peer_addr[i].addr.addr, 6);
        return 1;
    }
    return 0;
}

/* 配对刚完成时取 SDK 新写入的那条 bond 的对端 identity 地址。
 * 手机用可解析随机地址(RPA)连接时，连接事件里的 peer_addr 是随机地址
 * (例: 7b:c7:43:90:0e:9e)，而 bond 表里存的是 identity 地址
 * (例: 8c:aa:ce:ac:38:cf)；find_identity_addr(RPA) 永远查不到。
 * SDK 的 update_pair_infor 对最新配对条目的 priority 恒置为 1，据此取回
 * identity，避免槽位记录 RPA → 下次白名单地址不匹配导致手机回连失败。
 * 同样限定为当前槽本地 IRK 名下的 bond，不引用其它槽。 */
static uint8_t newest_bond_addr(uint8_t *out6)
{
    extern conn_manager_pair_dev_t g_bond_info;
    ble_gap_sec_key_t my_irk;
    bt_slot_local_irk(g_cur_slot, &my_irk);
    for (int i = 0; i < MAX_PAIR_DEV; i++) {
        if (!g_bond_info.priority[i]) continue;
        if (g_bond_info.priority[i] != 1) continue;
        if (memcmp(my_irk.key, g_bond_info.local_irk[i].key, GAP_KEY_LEN) != 0) continue;
        memcpy(out6, g_bond_info.peer_addr[i].addr.addr, 6);
        return 1;
    }
    return 0;
}

void bt_multi_on_connected(void)
{
    uint8_t addr[6];
    if (!find_identity_addr(g_hid_env.peer_addr, addr))
    {
        /* 已配对设备用 RPA 回连时控制器/事件可能给的是随机地址：连接模式下
         * 白名单只放当前槽记录的 identity，直接沿用本槽已记录的地址，避免把
         * 正确的 identity 覆盖成一次性的 RPA。 */
        uint8_t stored[6];
        if (g_cur_mode != BT_MODE_PAIR && bt_slot_get_addr(g_cur_slot, stored))
        {
            memcpy(addr, stored, 6);
            memcpy(g_hid_env.peer_addr, addr, 6);
        }
        else
        {
            memcpy(addr, g_hid_env.peer_addr, 6);
        }
    }
    /* 槽位数据隔离：
     *   ① 本槽已记录该地址 → 正常，不变更。
     *   ② 本槽为空/记录的是别的地址，但 SDK 里存在"对端地址 + 本槽本地 IRK"
     *      的 bond → 这是本槽自己的独立配对数据 → 记录到本槽。
     *   ③ bond 只属于别的槽(按别的槽 IRK 匹配) → 不记录，避免跨槽引用。
     *   ④ 都没有 → 记录到本槽(首次连接等待配对完成)。 */
    uint8_t cur_addr[6];
    int cur_has = (bt_slot_get_addr(g_cur_slot, cur_addr) &&
                   memcmp(cur_addr, addr, 6) == 0);
    const char *note = "";
    if (cur_has) {
        note = " (already recorded)";
    } else if (bt_slot_bond_exists(g_cur_slot, addr)) {
        bt_slot_set_addr(g_cur_slot, addr);
        note = " (recorded, own slot bond)";
    } else {
        uint8_t in_other = 0;
        for (int i = 0; i < BT_SLOT_NUM; i++) {
            if (i != g_cur_slot - 1 && bt_slot_bond_exists((uint8_t)(i + 1), addr)) {
                in_other = 1;
                break;
            }
        }
        if (in_other) note = " (belongs to another slot, not recorded)";
        else { bt_slot_set_addr(g_cur_slot, addr); note = " (recorded)"; }
    }
    rt_kprintf("[BTSLOT] connected -> slot%d addr %02x:%02x:%02x:%02x:%02x:%02x%s, LED %s\n",
               g_cur_slot, addr[5], addr[4], addr[3], addr[2], addr[1], addr[0],
               note,
               g_hfp_live ? "off (HFP alive)" : "cyan (wait HFP)");
    /* ★ 11-25 经典被配置关闭时**不要闪青**。
     * 青闪的语义是"已连上、等 HFP 建好"；经典关了 HFP 永远不会来，
     * 这盏灯就会一直闪到关机（用户实测："蓝牙关了但青灯还在闪"）。
     * 直接停灯 = 已连接且无需等待。 */
    { extern uint8_t key_config_bt_flags(void);
      if (!(key_config_bt_flags() & KEY_CONFIG_BT_CLASSIC_EN)) {
          bt_multi_led_stop();
          rt_kprintf("[BTSLOT] classic disabled -> LED off (no HFP to wait)\n");
          return;
      } }
    if (g_hfp_live)
        bt_multi_led_stop();   /* HFP 仍存活(语音中 BLE 断连重连): 保持关灯, 不闪青 */
    else
        bt_multi_led_start(g_cur_slot, RGB_COLOR_CYAN);   /* HFP 未建立: 青闪 */
}

void bt_multi_on_paired(void)
{
    uint8_t addr[6];
    if (!find_identity_addr(g_hid_env.peer_addr, addr))
    {
        if (!newest_bond_addr(addr))
            memcpy(addr, g_hid_env.peer_addr, 6);
        /* 配对后统一使用 bond 表里的 identity 地址，后续白名单/回连都靠它 */
        memcpy(g_hid_env.peer_addr, addr, 6);
    }
    /* 每个槽位独立保存本次配对结果：即使同一台设备已在别的槽保存过，
     * 这里也只写入当前槽；本次配对在 SDK bond 表里对应的是
     * (对端地址 + 本槽本地 IRK) 的新条目，与其它槽互不引用/共享。 */
    bt_slot_set_addr(g_cur_slot, addr);
    rt_kprintf("[BTSLOT] paired -> slot%d addr %02x:%02x:%02x:%02x:%02x:%02x, LED %s\n",
               g_cur_slot, addr[5], addr[4], addr[3], addr[2], addr[1], addr[0],
               g_hfp_live ? "off (HFP alive)" : "cyan (wait HFP)");
    /* ★ 11-25 与 bt_multi_on_connected 保持一致：经典被配置关闭时不要闪青。
     * 青闪的语义是"配对完成、等 HFP 建好"；经典关了 HFP 永远不会来，
     * 这盏灯会一直闪到关机（用户实测：配对模式下青灯常闪不停）。 */
    { extern uint8_t key_config_bt_flags(void);
      if (!(key_config_bt_flags() & KEY_CONFIG_BT_CLASSIC_EN)) {
          bt_multi_led_stop();
          rt_kprintf("[BTSLOT] classic disabled -> LED off after pairing\n");
          goto paired_led_done;
      } }
    if (g_hfp_live)
        bt_multi_led_stop();
    else
        bt_multi_led_start(g_cur_slot, RGB_COLOR_CYAN);   /* 配对完成, HFP 未建立: 青闪 */
paired_led_done:
    /* 配对完成 = 该槽位已就绪, 之后按连接模式对待:
     * 断连回连窗口只允许刚配对的新设备(白名单), 防其它已配对设备抢连 */
    g_cur_mode = BT_MODE_CONNECT;
    /* ★ 11-24 配对窗口关闭 ⇒ 收回"可被发现"，回到只允许寻呼的省电状态。
     * （配对期间是开着的，见 ble_app.c 里 stack-ready 时的判断） */
    { extern uint8_t bt_interface_set_scan_mode(uint8_t, uint8_t);
      bt_interface_set_scan_mode(0, 1); }
}

/* BR/EDR(经典蓝牙)配对+连接成功(HFP connected): 手机等设备走 BR/EDR 配对,
 * 不主动连 BLE —— 若仍按 BLE 配对窗口等待, 窗口永不结束, 已配对设备(蓝牙1/2)
 * 的 BLE 抢连会一直刷屏。这里记录地址并结束配对窗口, 让广播转白名单模式。 */
void bt_multi_on_br_paired(const uint8_t *addr)
{
    if (!bt_multi_is_pairing_window()) return;

    /* ★★ 11-27 与 bt_multi_on_connected 同一原则：**本槽已记录时先认账**。
     * 需求允许同一台电脑配多个槽；此时"该地址也出现在别的槽"是正常状态，
     * 不能因此把本次连接判成"别人的设备回连"而拒绝记录/不结束窗口。 */
    {
        uint8_t cur[6];
        if (bt_slot_get_addr(g_cur_slot, cur) && memcmp(cur, addr, 6) == 0) {
            rt_kprintf("[BTSLOT] BR/EDR conn from slot%d's own dev (already recorded), "
                       "pair window end\n", g_cur_slot);
            g_cur_mode = BT_MODE_CONNECT;
            bt_slot_save();
            bt_multi_led_stop();
            { extern uint8_t bt_interface_set_scan_mode(uint8_t, uint8_t);
              bt_interface_set_scan_mode(0, 1); }
            return;
        }
    }

    /* 槽位数据隔离：同一台设备已在别的槽保存过，也允许独立配到当前槽；
     * 这里只写当前槽记录，不读取/修改/清空其它槽的数据。 */
    bt_slot_set_addr(g_cur_slot, addr);
    g_cur_mode = BT_MODE_CONNECT;
    bt_slot_save();
    rt_kprintf("[BTSLOT] BR/EDR paired -> slot%d addr %02x:%02x:%02x:%02x:%02x:%02x, PAIR window end\n",
               g_cur_slot, addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
    bt_multi_led_stop();
    /* ★ 11-24 经典配对完成 ⇒ 同样收回"可被发现" */
    g_cur_mode = BT_MODE_CONNECT;
    { extern uint8_t bt_interface_set_scan_mode(uint8_t, uint8_t);
      bt_interface_set_scan_mode(0, 1); }
    /* ★ 11-23: 首次配对是手机发起(dir=1) ⇒ 设备为 slave ⇒ 空中鼠标拖慢。
     * 主动断一次让 auto-connect 以 master 身份重连，与"重启设备"等效。 */
    { extern void ble_app_post_pair_role_fix(void); ble_app_post_pair_role_fix(); }
}

/* ---- 连接过滤(白名单) ---- */

uint8_t bt_multi_white_list_enabled(void)
{
    uint8_t addr[6];
    if (g_cur_mode == BT_MODE_PAIR) return 0;      /* 配对模式: 任何设备都能连 */
    return bt_slot_get_addr(g_cur_slot, addr);     /* 连接模式且槽位有配对设备: 只允许它 */
}

void bt_multi_set_white_list(void)
{
    uint8_t addr[6];
    if (!bt_slot_get_addr(g_cur_slot, addr)) {
        rt_kprintf("[BTSLOT] whitelist: slot%d empty, no filter\n", g_cur_slot);
        return;
    }
    /* 优先用"对端地址 + 本槽本地 IRK"精确取本槽自己的那条 bond(含 addr_type，
     * RPA 设备也能正确匹配)；同一对端在别的槽有 bond 也不会被误取。 */
    extern conn_manager_pair_dev_t g_bond_info;
    ble_gap_addr_t target;
    uint8_t found = 0;
    int bi = bt_slot_bond_index(g_cur_slot, addr);
    if (bi >= 0) {
        target = g_bond_info.peer_addr[bi];
        found = 1;
    }
    if (!found) {
        memcpy(target.addr.addr, addr, 6);
        target.addr_type = 0;
    }
    ble_gap_white_list_t *wl = rt_malloc(sizeof(ble_gap_white_list_t) + sizeof(ble_gap_addr_t));
    if (!wl) return;
    wl->size = 1;
    wl->addr[0] = target;
    uint8_t ret = ble_gap_set_white_list(wl);
    rt_free(wl);
    {
        uint8_t irk_nz = 0;
        if (bi >= 0) {
            for (int k = 0; k < GAP_KEY_LEN; k++)
                if (g_bond_info.peer_irk[bi].key[k]) { irk_nz = 1; break; }
        }
        rt_kprintf("[BTSLOT] whitelist set: slot%d %02x:%02x:%02x:%02x:%02x:%02x "
                   "type=%d bi=%d peer_irk=%s (ret=%d)\n",
                   g_cur_slot, addr[5], addr[4], addr[3], addr[2], addr[1], addr[0],
                   target.addr_type, bi, irk_nz ? "yes" : "NO", ret);
    }
}



void bt_multi_on_disconnected(void)
{
    /* 断连后设备会重新广播等待回连/配对 -> 恢复槽位指示
     * (连接模式蓝闪 / 配对模式黄闪)。
     * 10-31: 判据改为"当前槽 HID 通道真正就绪" —— BLE HID 槽掉 BLE 后即使
     * 经典 HFP 还连着也要恢复蓝闪，提示键鼠通道未恢复。 */
    if (!bt_multi_slot_ready()) {
        bt_multi_start_indication();
    } else {
        bt_multi_led_stop();
    }
}
