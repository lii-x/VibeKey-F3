#ifndef __KEY_CONFIG_H__
#define __KEY_CONFIG_H__

#include <stdint.h>
#include "button.h"

#define KEY_CONFIG_MAGIC       0x4B455943   // "KEYC"
#define KEY_CONFIG_VERSION     3            // v3: 增加 KEY L1 空中鼠标配置(模式+灵敏度)
                                            /* ⚠️ 09-03 加摇一摇字段时【刻意未升到 v4】:
                                             * key_config_init 用 version != KEY_CONFIG_VERSION
                                             * 判定, 升版会把用户全部槽的自定义键配置/休眠
                                             * 全部重置为默认。新字段沿用 sleep_min、air_mouse_dir
                                             * 的"尾部追加 + 擦除态兜底"策略平滑迁移。 */
/* ★ 2026-10-21: 随 Flash 布局压到 4MB 整体下移 0x300000(原 0x12628000)。
 * 现紧跟 KVDB_BLE(0x12324000~0x12328000) 之后。
 * ⚠️ 这是【绝对地址】, 不由 ptab 生成 —— 布局再变时必须同步改这里,
 *    否则写到芯片范围外 ⇒ 每次开机键配置与配对信息全丢(表现为"一直回配对模式")。 */
#define KEY_CONFIG_FLASH_ADDR  0x12328000
#define KEY_CONFIG_NUM_KEYS    3
#define KEY_CONFIG_SLOT_NUM    4            /* 0~2=蓝牙槽1~3(08-27), 3=USB 独立槽(12-21) */
#define KEY_CONFIG_SLOT_USB    3
#define KEY_CONFIG_SLOT_STRIDE 0x1000       /* 每槽独立 4KB 页, 互不干扰 */
/* 槽位 flash 布局(08-27, 与 BT_SLOT 共存; 地址已随 4MB 布局下移):
 *   槽1: 0x12328000
 *   BT_SLOT: 0x12329000
 *   槽2: 0x1232A000  槽3: 0x1232B000
 *   MOUSE_BIAS: 0x1232C000
 *   USB 槽(槽4): 0x1232D000   ← 12-21 新增独立第 4 槽
 *   VK_SETTINGS: 0x1232E000   ← 12-21 从 C000 挪走, 避免与 MOUSE_BIAS 同页互相擦除
 * 每槽独立一页, 单槽写入只擦自己的页, 不影响其他槽。 */
#define KEY_CONFIG_USB_FLASH_ADDR 0x1232D000u

typedef struct {
    int32_t pin;
    button_action_t action;
} button_event_t;

typedef enum {
    KEY_ACTION_NONE       = 0,
    KEY_ACTION_KEYBOARD   = 1,
    KEY_ACTION_MOUSE      = 2,
    KEY_ACTION_MULTIMEDIA = 3,
    /* 空中鼠标开关(K/EC/C/L 键均可配置; C/L 手势每触发切换一次;
     * 默认仍为 KEY L1 的默认动作)。 */
    KEY_ACTION_AIRMOUSE   = 4,
    /* 12-19: 触摸板模拟 —— 向主机注入 HID 触摸屏(Digitizer/Touch Screen)手势。
     * keycode 取下面的 key_touchpad_gesture_t (1=上滑 2=下滑 3=左滑 4=右滑 5=点击),
     * modifier/rgb 字段不用。一次触发 = 一条完整手势(按下→移动→抬起)，
     * 由 touchpad.c 的后台线程按时间轴分帧发出，不阻塞主循环。 */
    KEY_ACTION_TOUCHPAD   = 5,
} key_action_type_t;

/* ---- 12-19: 触摸板手势码(key_config_t.keycode 取值, 仅 ACTION_TOUCHPAD 有效) ----
 * 方向以【手指在屏幕上的移动方向】命名, 屏幕坐标系 X 向右、Y 向下:
 *   上滑 UP   : 手指从屏幕下方划向上方(Y 减小) → 抖音"下一个视频"
 *   下滑 DOWN : 手指从屏幕上方划向下方(Y 增大) → 抖音"上一个视频"
 *   左滑 LEFT : 手指从屏幕右侧划向左侧(X 减小)
 *   右滑 RIGHT: 手指从屏幕左侧划向右侧(X 增大)
 *   点击 TAP  : 在屏幕正中央按下并快速抬起(位于中心, 不会命中抖音右侧点赞区)
 * 数值与 touchpad.h 的 touchpad_gesture_t 一一对应。 */
typedef enum {
    KEY_CONFIG_TP_GESTURE_UP    = 1,
    KEY_CONFIG_TP_GESTURE_DOWN  = 2,
    KEY_CONFIG_TP_GESTURE_LEFT  = 3,
    KEY_CONFIG_TP_GESTURE_RIGHT = 4,
    KEY_CONFIG_TP_GESTURE_TAP   = 5,
    /* 12-21: 自定义轨迹 —— 网页端用鼠标在触摸板模拟框里录制坐标点序列(每槽独立, 存于
     * 结构体尾部 tp_custom_* @348..511), 固件按 tp_custom_interval_ms 逐点回放。 */
    KEY_CONFIG_TP_GESTURE_CUSTOM = 6,
} key_touchpad_gesture_t;

#define KEY_CONFIG_TP_GESTURE_MIN   KEY_CONFIG_TP_GESTURE_UP
#define KEY_CONFIG_TP_GESTURE_MAX   KEY_CONFIG_TP_GESTURE_CUSTOM

/* 自定义轨迹: 最多 40 个采样点(x,y 各 uint16, 0..32767), 点间隔 4..100ms */
#define KEY_CONFIG_TP_CUSTOM_MAX             40
#define KEY_CONFIG_TP_CUSTOM_INTERVAL_MIN    4
#define KEY_CONFIG_TP_CUSTOM_INTERVAL_MAX    100
#define KEY_CONFIG_TP_CUSTOM_INTERVAL_DEFAULT 10

/* ---- 12-21 v2: 触摸板参数/自定义轨迹改为【每个按键卡片独立】----
 * 卡片编号(与网页端/UF2 配置一致):
 *   0=C1 1=C2 2=C3 3=L1 4=L2 5=L3 6=EC(编码器参数卡)
 *   7..14=EC 各动作块独立自定义轨迹卡(参数仍沿用 6=EC 的独立参数):
 *     7=常规滚动上(旋转上)  8=按压滚动上
 *     9=按下(常规)         10=按压滚动下     11=常规滚动下(旋转下)
 *     12=按下·单击         13=按下·双击       14=按下·长按
 * 每张卡一份 profile(176B), 追加在 key_config_storage_t @512..3151:
 *   [0]enabled(固定1, 魔数同时用 [14]=0xA5 判定本 profile 是否写过)
 *   [1]travel [2]start [3]step [4..5]duration(LE16) [6..7]tap [8..9]cooldown [10..11]hold
 *   [12]custom_count [13]custom_interval [14..15]pad(0xA5 magic)
 *   [16..175]custom_pts 40×2 uint16 LE
 * 未写过(擦除态/旧固件数据: magic!=0xA5) -> 运行时回落到旧的整槽共用 tp_* 字段,
 * 保证升级后既有配置/旧上位机写入仍然生效；EC 的 7..14 未写过时自定义轨迹回落
 * 6=EC 卡的旧共享轨迹，升级后原有 EC 自定义轨迹仍然可用。 */
#define KEY_CONFIG_TP_CARD_NUM     15
#define KEY_CONFIG_TP_CARD_C1      0
#define KEY_CONFIG_TP_CARD_C2      1
#define KEY_CONFIG_TP_CARD_C3      2
#define KEY_CONFIG_TP_CARD_L1      3
#define KEY_CONFIG_TP_CARD_L2      4
#define KEY_CONFIG_TP_CARD_L3      5
#define KEY_CONFIG_TP_CARD_EC      6
#define KEY_CONFIG_TP_CARD_EC_CW        7   /* 常规滚动上 / 旋转上 */
#define KEY_CONFIG_TP_CARD_EC_CW_PRESS  8   /* 按压滚动上(手势模式) */
#define KEY_CONFIG_TP_CARD_EC_PRESS     9   /* 按下(常规模式) */
#define KEY_CONFIG_TP_CARD_EC_CCW_PRESS 10  /* 按压滚动下(手势模式) */
#define KEY_CONFIG_TP_CARD_EC_CCW       11  /* 常规滚动下 / 旋转下 */
#define KEY_CONFIG_TP_CARD_EC_TAP       12  /* 按下·手势单击 */
#define KEY_CONFIG_TP_CARD_EC_DBL       13  /* 按下·手势双击 */
#define KEY_CONFIG_TP_CARD_EC_LNG       14  /* 按下·手势长按 */
#define KEY_CONFIG_TP_PROFILE_MAGIC 0xA5

typedef struct {
    uint8_t  enabled;              /* 0:[0] 固定 1 */
    uint8_t  travel_pct;           /* 1:[1] 10..80 */
    uint8_t  start_pct;            /* 2:[2] 50..90 */
    uint8_t  step_ms;              /* 3:[3] 4..50 */
    uint16_t duration_ms;          /* 4..5 */
    uint16_t tap_ms;               /* 6..7 */
    uint16_t cooldown_ms;          /* 8..9 */
    uint16_t hold_ms;              /* 10..11 */
    uint8_t  custom_count;         /* 12 */
    uint8_t  custom_interval_ms;   /* 13 */
    uint8_t  magic;                /* 14: KEY_CONFIG_TP_PROFILE_MAGIC 表示该卡已独立写入 */
    uint8_t  pad;                  /* 15 */
    uint16_t custom_pts[KEY_CONFIG_TP_CUSTOM_MAX * 2];  /* 16..175: 160B */
} key_tp_profile_t;                /* sizeof = 176 */

typedef struct {                   /* 运行时取出的已校验参数(拼上旧整槽回落) */
    uint8_t  enabled;
    uint8_t  travel_pct;
    uint8_t  start_pct;
    uint8_t  step_ms;
    uint16_t duration_ms;
    uint16_t tap_ms;
    uint16_t cooldown_ms;
    uint16_t hold_ms;
    uint8_t  custom_count;
    uint8_t  custom_interval_ms;
    const uint16_t *custom_pts;    /* 指向 flash 内存镜像(只读) */
} key_config_tp_params_t;

/* 触摸板模拟参数默认值与合法范围(12-19) */
#define KEY_CONFIG_TP_OFF                    0
#define KEY_CONFIG_TP_ON                     1
#define KEY_CONFIG_TP_ENABLED_DEFAULT        KEY_CONFIG_TP_ON
#define KEY_CONFIG_TP_TRAVEL_PCT_DEFAULT     45   /* 滑动行程 = 屏宽/高的 45% */
#define KEY_CONFIG_TP_TRAVEL_PCT_MIN         10
#define KEY_CONFIG_TP_TRAVEL_PCT_MAX         80
#define KEY_CONFIG_TP_START_PCT_DEFAULT      75   /* 起始点 = 75% 处(反方向自动取 25%) */
#define KEY_CONFIG_TP_START_PCT_MIN          50
#define KEY_CONFIG_TP_START_PCT_MAX          90
#define KEY_CONFIG_TP_STEP_MS_DEFAULT        10   /* 滑动帧间隔 10ms(100Hz) */
#define KEY_CONFIG_TP_STEP_MS_MIN            4
#define KEY_CONFIG_TP_STEP_MS_MAX            50
#define KEY_CONFIG_TP_DURATION_MS_DEFAULT    200  /* 滑动总时长 200ms */
#define KEY_CONFIG_TP_DURATION_MS_MIN        60
#define KEY_CONFIG_TP_DURATION_MS_MAX        1000
#define KEY_CONFIG_TP_TAP_MS_DEFAULT         60   /* 点击按下保持 60ms(远小于长按 500ms) */
#define KEY_CONFIG_TP_TAP_MS_MIN             20
#define KEY_CONFIG_TP_TAP_MS_MAX             400
#define KEY_CONFIG_TP_COOLDOWN_MS_DEFAULT    120  /* 两次手势最小间隔 120ms */
#define KEY_CONFIG_TP_COOLDOWN_MS_MIN        0
#define KEY_CONFIG_TP_COOLDOWN_MS_MAX        2000
#define KEY_CONFIG_TP_HOLD_MS_DEFAULT        20   /* 按下后先停留 20ms 再移动(让主机识别为拖动) */
#define KEY_CONFIG_TP_HOLD_MS_MIN            0
#define KEY_CONFIG_TP_HOLD_MS_MAX            200

typedef struct {
    uint8_t action_type;
    uint8_t modifier;
    uint8_t keycode;
    uint8_t reserved;
    uint8_t rgb_enabled;    /* 0=关, 1=开（每键 WS2812B 底光）*/
    uint8_t rgb_r;          /* 颜色 R 分量 0-255 */
    uint8_t rgb_g;          /* 颜色 G 分量 0-255 */
    uint8_t rgb_b;          /* 颜色 B 分量 0-255 */
    uint8_t rgb_brightness; /* 亮度 0-100 (%) */
} key_config_t;

/* 空中鼠标按键交互模式 */
typedef enum {
    AIR_MOUSE_MODE_TOGGLE = 0,   /* 单击切换: 单击开 -> 再单击关 */
    AIR_MOUSE_MODE_HOLD   = 1,   /* 按住移动: 按下立即激活, 松开立即停止 */
    AIR_MOUSE_MODE_TAP_HOLD = 2, /* 短按/长按: 按下立即常规激活并开始移动;
                                  * 短按(<800ms 松开)保持移动(已激活时再短按关闭);
                                  * 长按(>=800ms)进入持续按下(不自动退出),
                                  * 松开立即结束持续按下并触发释放 */
} air_mouse_mode_t;

/* KEY L1 空中鼠标灵敏度档位 */
typedef enum {
    AIR_MOUSE_SPEED_SLOW   = 0,
    AIR_MOUSE_SPEED_MEDIUM = 1,
    AIR_MOUSE_SPEED_FAST   = 2,
} air_mouse_speed_t;

/* KEY L1 空中鼠标方向(09-01): IMU 位移 → 光标位移的映射。
 * 4 档【旋转】变换(09-01 由"镜像翻转"方案改为角度旋转 —— 用户反馈翻转档位
 * 不直观/混乱)。以用户实测正确的"正常"档(0°)为基准, 其余档相对该姿态旋转:
 *   0 0°(正常)   ( dx,  dy)                    用户默认握姿(设备侧握)
 *   1 旋转 90°   ( dx,  dy)->(-dy,  dx)         09-01 四方向实测反推: 上/下/左 三向命中
 *   2 旋转 180°  ( dx,  dy)->(-dx, -dy)         倒过来拿(唯一确定)
 *   3 旋转 270°  ( dx,  dy)->( dy, -dx)         与 90° 严格反向, 实测选对的一档
 * 解决"手持方向不同 / 握姿不同导致光标往反方向跑"的问题，由上位机写入。
 * ⚠️ 注意这是【旋转】不是镜像: 90°/270° 会交换 X/Y 轴方向(横竖握切换)。 */
typedef enum {
    AIR_MOUSE_DIR_0   = 0,   /* 0° 正常(用户默认握姿基准) */
    AIR_MOUSE_DIR_90  = 1,   /* 90°(顺时针) */
    AIR_MOUSE_DIR_180 = 2,   /* 180° 反向 */
    AIR_MOUSE_DIR_270 = 3,   /* 270°(即逆时针 90°) */
} air_mouse_dir_t;

#define KEY_CONFIG_AIR_MOUSE_DIR_DEFAULT  AIR_MOUSE_DIR_0

/* 摇一摇灵敏度档位(09-03)。三档对应不同的【加速度阈值(mg)】与【触发所需峰值数】:
 *   0 轻摇: 幅度小也要能触发, 但更容易被走动/拿起误触
 *   1 适中: 默认档
 *   2 用力: 必须明显甩动才触发, 最不容易误触
 * 具体阈值见 main.c 的 shake_sens_params[]。 */
typedef enum {
    SHAKE_SENS_LIGHT  = 0,
    SHAKE_SENS_MEDIUM = 1,
    SHAKE_SENS_STRONG = 2,
} shake_sens_t;

#define KEY_CONFIG_SHAKE_SENS_DEFAULT  SHAKE_SENS_MEDIUM
#define KEY_CONFIG_SHAKE_OFF           0
#define KEY_CONFIG_SHAKE_ON            1

typedef struct {
    uint32_t magic;
    uint8_t version;
    uint8_t num_keys;
    uint8_t air_mouse_mode;     /* air_mouse_mode_t: 0=toggle, 1=hold, 2=tap_hold */
    uint8_t air_mouse_speed;    /* 0=slow, 1=medium, 2=fast */
    key_config_t keys[KEY_CONFIG_NUM_KEYS];
    /* 08-27: 连接态空闲休眠时间(分钟)。0=永不; 45~240=空闲该时长后自动休眠。
     * 0xFFFF(旧固件数据未写此字段/擦除态) 视为未设置 -> 加载默认 45。 */
    uint16_t sleep_min;
    /* 09-01: 空中鼠标方向(见 air_mouse_dir_t)。放在 sleep_min【之后】:
     * 原结构体有效长度 38B + 2B padding = sizeof 40，新增 1B 后为 39B + 1B padding
     * = sizeof 仍为 40 —— READ 回包长度与既有字段偏移【完全不变】, 旧上位机兼容。
     * 旧 flash 数据此处为 0xFF(擦除态)/残留值 -> key_config_init 兜底为"正常"。 */
    uint8_t air_mouse_dir;
    /* ---- 09-03 摇一摇(Shake)配置 ----
     * ⚠️ 布局说明(READ 回包是【结构体内存布局】, 含 padding):
     *   air_mouse_dir @38, shake_enabled @39(吃掉原 padding), shake_sens @40,
     *   shake_key @41..49(9B), 尾部 padding 50..51 → sizeof 从 40 变 52。
     *   READ 回包长度自动跟随 sizeof, 旧上位机读 40B 只是读不到新字段, 安全。
     * ⚠️ WRITE payload 是【紧凑布局, 无 padding】, 偏移与结构体不同:
     *   payload[31]=dir [32]=shake_enabled [33]=shake_sens [34..42]=shake_key
     *   (payload 索引 + 8 = buf 索引), 见 dfu_device.c。
     * ⚠️ 旧 flash 数据此处为 0xFF(擦除态):
     *   shake_enabled=0xFF -> 兜底为"关"(功能默认关闭, 升级后行为不变);
     *   shake_sens=0xFF    -> 兜底为"适中";
     *   shake_key 非 0/1/3 的 action_type -> 兜底为"未设置"(不发键)。 */
    uint8_t shake_enabled;      /* 0=关, 1=开(其余值按关处理) */
    uint8_t shake_sens;         /* 0=轻, 1=适中, 2=用力(其余值按适中处理) */
    key_config_t shake_key;     /* 触发后发出的快捷键(键盘组合键 / 多媒体键) */
    /* ---- 09-05 L2/L3 侧键快捷键(上位机可改) ----
     * ⚠️ 尾部追加(与 sleep_min/air_mouse_dir/摇一摇 同策略): offset 0..49 完全
     * 不变, 旧 flash 数据读入后新字段为 0xFF(擦除态) -> key_config_init 兜底为
     * "鼠标键"(L2=左键 L3=右键, 即历史硬编码行为), 不升 KEY_CONFIG_VERSION。
     * action_type 语义: MOUSE=鼠标键(keycode 1/2/4=左/右/中, 按住保持);
     * KEYBOARD/MULTIMEDIA=快捷键(按下触发, PRESSED/RELEASED); NONE=无动作。
     * ⚠️ READ 回包长度随 sizeof 从 52 变 68(l2_key@50 l3_key@59);
     * WRITE payload(紧凑布局)从 43 变 61: payload[43..51]=L2 [52..60]=L3
     * (payload 索引+8=buf 索引), 见 dfu_device.c。
     * ⚠️ L2/L3 无 RGB 硬件(WS2812B 仅 3 颗对应 C1-C3), rgb_* 字段存而不用。 */
    key_config_t l2_key;        /* KEY L2(默认鼠标左键) */
    key_config_t l3_key;        /* KEY L3(默认鼠标右键) */
    /* ---- 09-05: KEY L1 侧键(默认 KEY_ACTION_AIRMOUSE=空中鼠标开关, 与历史
     * 硬编码行为一致; 也可改键盘/多媒体/无动作)。迁移策略与 L2/L3 相同:
     * 尾部追加, 旧 flash 数据读到 0xFF -> 兜底为空中鼠标。
     * ⚠️ READ 回包 52→68→80(l1_key@68..76, sizeof 对齐后 80);
     * WRITE payload 43→61→70: payload[61..69]=L1(payload 索引+8=buf 索引)。 */
    key_config_t l1_key;        /* KEY L1(默认空中鼠标开关) */
    /* ---- 09-05: EC 编码器三手势(上位机可改) ----
     * ec_cw=顺时针一步(默认鼠标滚轮上) ec_press=按下(默认鼠标中键)
     * ec_ccw=逆时针一步(默认鼠标滚轮下)。
     * ⚠️ MOUSE 动作键码扩展(仅 EC 三键): 1/2/4=左/右/中键之外,
     *   0x05=滚轮上 0x06=滚轮下(配置层伪键码, main.c 映射为滚轮报告);
     *   ec_press 的 MOUSE 仅允许 1/2/4(按下手势映射滚轮无意义, 不允许)。
     * 迁移策略同 L 键: 尾部追加, 旧 flash 数据读到 0xFF -> 兜底为历史行为。
     * ⚠️ READ 回包 80→104(ec_cw@77 ec_press@86 ec_ccw@95, 无新增尾部对齐);
     * WRITE payload 70→97: payload[70..78]/[79..87]/[88..96](索引+8=buf 索引)。 */
    key_config_t ec_cw_key;     /* 编码器顺时针一步 */
    key_config_t ec_press_key;  /* 编码器按下 */
    key_config_t ec_ccw_key;    /* 编码器逆时针一步 */
    /* ---- 09-05: C 键三手势(上位机可改) ----
     * keys[3] 仍是【单击】动作(偏移 0..33 不动); 双击/长按尾部追加, 每键各一份:
     *   c1_dbl@104 c1_lng@113 c2_dbl@122 c2_lng@131 c3_dbl@140 c3_lng@149,
     *   显式 padding @158..159 -> sizeof 104 -> 160。
     * 迁移策略与 L/EC 键相同: 不升 KEY_CONFIG_VERSION, 旧 flash 数据读到
     * 0xFF(擦除态) -> key_config_init 兜底为"未设置"(KEY_ACTION_NONE)。
     * ⚠️ 09-07 模式字段另放 @160..162(旧 160B 之外), 见下。
     * ⚠️ 手势键无 RGB 硬件联动(rgb_* 字段存而不用, 底光仍挂在 keys[] 单击上)。 */
    key_config_t c1_dbl_key;    /* C1 双击 */
    key_config_t c1_lng_key;    /* C1 长按 */
    key_config_t c2_dbl_key;    /* C2 双击 */
    key_config_t c2_lng_key;    /* C2 长按 */
    key_config_t c3_dbl_key;    /* C3 双击 */
    key_config_t c3_lng_key;    /* C3 长按 */
    /* 显式尾 padding: 结构体含 uint32_t(4B 对齐), 104+54=158 非自然对齐 ->
     * 编译器隐式补 2B 到 160; 显式声明使布局确定。 */
    uint8_t reserved_tail[2];
    /* ---- 09-07: C 键显式模式(上位机"模式"下拉落盘) ----
     * 每键 1B: 0=常规/直通, 1=手势。固件按此判定, 【不再】看双击/长按是否设置
     * (旧 c_gesture_mode 的"任一已设置即手势"判定删除 —— 上位机写默认配置时
     * 双击/长按块是"合法 NONE", 曾被误判成手势模式, 导致按下无反应只能单击)。
     * 常规模式语义: 按下即发按下/松开即发松开, 用 keys[] (主键), 无视手势配置;
     * 手势模式语义: 单击=下方 c*_tap_key【独立存储】(不再复用 keys[]!), 
     * 双击/长按 = c*_dbl/lng 按配置分发(双击窗 ~300ms、长按 800ms)。
     * 0xFF(旧固件 flash 只写了 160B, 本区必为擦除态) -> key_config_get_c_mode
     * 按旧规则派生兜底: 双击或长按配了【真实动作】(非 NONE) -> 手势, 否则常规。
     * ⚠️ 放 reserved_tail【之后】(offset 160..162)是有意的: 旧固件写满 160B 的
     * 槽页在 160..163 恒为 0xFF, 派生兜底确定可靠; 若放 158..160 会误读旧
     * reserved_tail 残留(可能为 0) -> 旧手势配置被静默打成直通。 */
    uint8_t c1_mode;    /* C1 模式: 0=常规(直通) 1=手势 */
    uint8_t c2_mode;    /* C2 模式 */
    uint8_t c3_mode;    /* C3 模式 */
    /* 显式 padding @163(结构体 160+3=163 非 4 倍数, 补齐到 164; 紧凑 payload 里
     * 对应 1B 占位, 设备忽略)。 */
    uint8_t reserved_mode_pad;
    /* ---- 09-07: 手势"单击"独立存储(每键 9B) ----
     * keys[](主键, @8..34) = 常规(直通)模式动作; 手势模式的"单击"若复用 keys[]
     * 会导致"改手势单击把常规键也改了"(用户实测问题) —— 这里为单击单独存一块,
     * 手势模式单击只读它。0xFF/NONE = 单击未设置(点按无动作), 与双击/长按独立。
     * 旧数据(0xFF)读到 NONE: 升级后手势模式单击需在上位机重新设置(新语义)。
     * ⚠️ READ 回包 164->192(c1_tap@164 c2_tap@173 c3_tap@182, 尾 pad@191);
     * WRITE payload(紧凑布局) 156->184: payload[156]=@163 占位(设备忽略),
     *   payload[157..165]=c1_tap [166..174]=c2_tap [175..183]=c3_tap
     *   (buf[165..173]/[174..182]/[183..191], 见 dfu_device.c)。 */
    key_config_t c1_tap_key;    /* C1 手势·单击 */
    key_config_t c2_tap_key;    /* C2 手势·单击 */
    key_config_t c3_tap_key;    /* C3 手势·单击 */
    /* 显式尾 padding: 164+27=191 非 4 的倍数 -> 补 1B 到 192(上位机 READ 按 192 读) */
    uint8_t reserved_tap_pad;
    /* ---- 09-07: L1/L2/L3 三键【模式 + 三手势】—— 与 C 键同架构, 尾部追加 ----
     * 背景: 用户要求"L 键那三个键也能像 C 键那样选模式"(常规/手势)。
     *   常规(直通): L1=空中鼠标开关(或配置的键)/鼠标按住保持等 —— 完全保持
     *   09-05 以来的行为, 无视下方手势配置(存而不用);
     *   手势: 单击=独立 l*_tap_key, 双击/长按 = l*_dbl/lng 按配置分发
     *   (双击窗 300ms / 长按 800ms, 与 C 键同一套时机)。
     * 布局(全在旧固件 192B 写界【之外】, 旧槽页此区恒为 0xFF 擦除态 ->
     *   key_config_get_l_mode 派生兜底可靠):
     *   l1_mode@192 l2_mode@193 l3_mode@194(0=常规 1=手势)
     *   l1_dbl@195 l1_lng@204 l2_dbl@213 l2_lng@222 l3_dbl@231 l3_lng@240
     *   l1_tap@249 l2_tap@258 l3_tap@267  -> sizeof 192 -> 276(尾无需补 pad, 276%4=0)
     * 合法动作: 同 C 键手势(NONE/键盘/多媒体 + MOUSE 键码 1..6=左/右/中/滚轮上下),
     *   【L1 额外允许 AIRMOUSE】(用户要求: L1 手势里也要能开关空中鼠标, 每触发
     *   切换一次, 与 EC 旋转语义一致); L2/L3 手势不允许 AIRMOUSE。
     * WRITE payload(紧凑布局, struct=payload+7 同尾区规则):
     *   payload[184]=reserved_tap_pad@191 占位(设备忽略) payload[185..187]=模式
     *   [188..241]=l1_dbl..l3_lng(6x9B) [242..268]=l1_tap..l3_tap(3x9B)
     *   payload 总长 184 -> 269(帧 277B); READ 回包 192 -> 276B。
     *   旧上位机(payload<=184B)不带此块 -> 不进入分支, L 模式/手势保持现值。 */
    uint8_t l1_mode;    /* L1 模式: 0=常规(保持现行为) 1=手势 */
    uint8_t l2_mode;    /* L2 模式 */
    uint8_t l3_mode;    /* L3 模式 */
    key_config_t l1_dbl_key;    /* L1 双击 */
    key_config_t l1_lng_key;    /* L1 长按 */
    key_config_t l2_dbl_key;    /* L2 双击 */
    key_config_t l2_lng_key;    /* L2 长按 */
    key_config_t l3_dbl_key;    /* L3 双击 */
    key_config_t l3_lng_key;    /* L3 长按 */
    key_config_t l1_tap_key;    /* L1 手势·单击(独立于 l1_key 常规键) */
    key_config_t l2_tap_key;    /* L2 手势·单击 */
    key_config_t l3_tap_key;    /* L3 手势·单击 */
    /* ---- 09-07: EC 按下【模式 + 三手势】—— 与 C/L 键同架构, 尾部追加 ----
     * 背景: 上位机 EC 编码器 UI 支持"按下"选模式 —— 常规(直通)用 ec_press_key
     * 主键(历史行为: 中键/键/空中鼠标等); 手势=单击/双击/长按三手势独立配置
     * (与 C/L 键同一套 UI/语义)。旋转(cw/ccw)是离散步进, 无手势概念。
     * 布局(全在旧固件 276B 写界【之外】, 旧槽页此区恒为 0xFF 擦除态 ->
     *   key_config_get_ec_press_mode 派生兜底可靠, 与 C/L 模式同策略):
     *   ec_press_mode@276(0=常规 1=手势)
     *   ec_press_dbl@277..285 ec_press_lng@286..294 ec_press_tap@295..303
     *   -> sizeof 276 -> 304(304%4=0, 无需尾 padding)。
     * 合法动作: 与 EC 常规键同集(NONE/键盘/多媒体/MOUSE 键码 1..6 +
     *   AIRMOUSE —— 空中鼠标每触发切换一次, 语义同 EC 旋转/L1 手势);
     * 手势"单击"用独立 tap 块(与常规键 ec_press_key 分开, 改手势单击不影响常规)。
     * ⚠️ READ 回包 276 -> 304; WRITE payload(紧凑布局) 269 -> 297:
     *   payload[269]=模式 payload[270..296]=dbl/lng/tap(3x9B), 见 dfu_device.c。 */
    uint8_t ec_press_mode;      /* EC 按下模式: 0=常规(直通) 1=手势 */
    key_config_t ec_press_dbl_key;  /* EC 按下·双击 */
    key_config_t ec_press_lng_key;  /* EC 按下·长按 */
    key_config_t ec_press_tap_key;  /* EC 按下·手势单击(独立于 ec_press_key 常规键) */
    /* ---- 10-05: EC 按压滚动(手势模式: 按住旋钮时旋转) ----
     * 背景(用户需求): 手势模式下 EC 编码器要区分【常规滚动】(不按住旋转)与
     *   【按压滚动】(按住旋钮旋转), 且**只要发生按压滚动, 就清零 EC 按下手势状态**
     *   (单击判定窗/定时器) —— 本次按压周期内不再触发单击/双击/长按, 避免"按住
     *   旋钮旋转"松手时被识别成点按。
     * 字段划分:
     *   常规滚动上/下 = ec_cw_key / ec_ccw_key(沿用 09-05 字段, 语义不变);
     *   按压滚动上/下 = ec_cw_press_key / ec_ccw_press_key(本块新增)。
     * 合法动作: 与 EC 旋转键同集(key_config_eckey_valid rotation=1):
     *   NONE/键盘/多媒体/MOUSE 键码 1..6(5/6=滚轮上/下) + AIRMOUSE。
     * 行为实现见 main.c(enc_event_handler + 主循环 EC 分支)。
     * 布局(全在旧固件 304B 写界【之外】, 旧槽页此区恒为 0xFF 擦除态):
     *   ec_cw_press@304..312 ec_ccw_press@313..321 -> 322, 显式补 2B 对齐
     *   -> sizeof 304 -> 324(324%4=0)。
     * 迁移: 未写入/非法(0xFF) 时 getter 【回落对应的常规滚动键】—— 行为与常规滚动
     *   一致, 不会出现"按住旋转反而什么都不做"的退化; 显式 action=NONE 则尊重
     *   用户选择(按压滚动=无动作, 但仍抑制单击/双击/长按)。
     * ⚠️ READ 回包 304 -> 324; WRITE payload(紧凑布局) 297 -> 315:
     *   payload[297..305]=ec_cw_press [306..314]=ec_ccw_press, 见 dfu_device.c。 */
    key_config_t ec_cw_press_key;   /* 按压滚动·上 */
    key_config_t ec_ccw_press_key;  /* 按压滚动·下 */
    /* 显式尾 padding: 304+18=322 非 4 的倍数 -> 补 2B 到 324(上位机 READ 按 324 读) */
    uint8_t reserved_ecscroll_pad[2];
    /* ---- 11-24: HID 传输通道（**每槽独立**）----
     * 0 = BLE HID（GATT 报告），1 = 经典 HID（BR/EDR 中断通道）。
     * 背景: 同一套键鼠在 macOS 上只能走经典（BLE HID 需 macOS 侧配对与 GATT 支持），
     *   而 Windows 走经典更稳（SCO 期间 BLE 空口会被饿死）；用户希望按槽区分。
     * 未写入(0xFF)/越界 ⇒ 按【经典】处理，与既有行为完全一致，不会因升级而变。
     * ⚠️ 与 reserved 不同，这是**真实字段**：READ 回包 324 → 328，
     *   WRITE 紧凑 payload 315 → 316（末字节）。 */
    uint8_t hid_transport;          /* @324: 0=BLE, 1=经典 */
    uint8_t reserved_hid_pad[3];    /* 补到 328(4 的倍数) */
    /* ---- 11-24: 蓝牙开关（**每槽独立**）----
     * bit0 = 经典蓝牙(BR/EDR) 使能；bit1 = BLE 使能。
     * 0xFF/未写入 ⇒ 按 0x03（都开）处理，与升级前行为一致。
     * ⚠️ 只在**启动时**按当前槽位的值决定要不要拉起对应协议栈；
     *   已连接的链路不会被中途拆掉（避免保存配置的瞬间把自己弄断）。
     * 关闭 BLE 后配置只能走 USB —— 这是无法回避的，UI 需明确提示。 */
    uint8_t bt_en_flags;            /* @328: bit0 经典, bit1 BLE */
    uint8_t reserved_bt_pad[3];     /* 补到 332(4 的倍数) */
    /* ---- 12-19: 触摸板模拟参数（**每槽独立**）----
     * 背景: KEY_ACTION_TOUCHPAD 动作向手机注入 HID 触摸屏手势(上/下滑/左/右滑/点击),
     *   主要给刷抖音等短视频用。手势的触发方式/事件输出见 touchpad.c 文件头;
     *   这里只存"手势长什么样"的参数(全部 0xFF 擦除态兜底为默认值)。
     * 布局(全在旧固件 332B 读界【之外】, 旧槽页此区恒为 0xFF 擦除态):
     *   tp_enabled@332 tp_travel_pct@333 tp_start_pct@334 tp_step_ms@335
     *   tp_duration_ms@336..337 tp_tap_ms@338..339 tp_cooldown_ms@340..341
     *   tp_hold_ms@342..343 reserved_tp_pad[4]@344..347 -> sizeof 348(348%4=0)。
     * READ 回包 332 -> 348; WRITE 紧凑 payload(无 padding) 317 -> 329:
     *   payload[317]=enabled [318]=travel [319]=start [320]=step
     *   [321..322]=duration [323..324]=tap [325..326]=cooldown [327..328]=hold
     *   (payload 索引 + 8 = buf 索引, 见 dfu_device.c)。
     * 旧上位机(payload<=317B)不带此块 -> 固件不进入解析分支, 保持现值(双向兼容)。 */
    uint8_t  tp_enabled;            /* 0=全局关闭触摸板手势 1=开启(默认) */
    uint8_t  tp_travel_pct;         /* 滑动行程(屏宽/高百分比) 10..80, 默认 45 */
    uint8_t  tp_start_pct;          /* 起始位置(屏宽/高百分比) 50..90, 默认 75 */
    uint8_t  tp_step_ms;            /* 滑动每帧间隔 ms 4..50, 默认 10 */
    uint16_t tp_duration_ms;        /* 滑动总时长 ms 60..1000, 默认 200 */
    uint16_t tp_tap_ms;             /* 点击按下保持 ms 20..400, 默认 60 */
    uint16_t tp_cooldown_ms;        /* 两次手势最小间隔 ms 0..2000, 默认 120 */
    uint16_t tp_hold_ms;            /* 按下后起始停留 ms 0..200, 默认 20 */
    /* 12-19: HID 模式（整槽独立，重连/重启生效）
     *   0 = 键鼠模式（默认）：HID 描述符不含 Touch Screen 集合 → 键盘/鼠标/多媒体全部正常
     *       （Android 若描述符带触摸屏集合，内核 hid-multitouch 会接管整台设备并忽略鼠标）；
     *   1 = 触摸板模式：HID 描述符带 Touch Screen 集合（Report ID 5）→ 触摸手势可用
     *       （同一台设备的鼠标会被 Android 忽略，键盘/多媒体仍可用）。
     *   旧槽页擦除态 0xFF → 兜底为 0（键鼠模式，保持升级后原有键鼠功能）。 */
    uint8_t  hid_mode;
    uint8_t  reserved_tp_pad[3];    /* 补到 348(4 的倍数) */
    /* ---- 12-21: 触摸板自定义轨迹（**每槽独立**）----
     * 网页端"触摸板模拟"框用鼠标录制, 动作 KEY_ACTION_TOUCHPAD + keycode=6(CUSTOM) 时回放。
     * 布局(全在旧固件 348B 读界之外, 旧槽页此区恒为 0xFF 擦除态):
     *   tp_custom_count@348 (点数 0..40, 0=未录制)
     *   tp_custom_interval_ms@349 (4..100, 默认 10)
     *   reserved_custom_pad@350..351
     *   tp_custom_pts@352..511 (40 点 × (x,y) uint16 LE, 共 160B) -> sizeof 512
     * READ 回包 348 -> 512; WRITE 紧凑 payload[330..493] 共 164B:
     *   [330]=count [331]=interval [332..333]=占位 [334..493]=pts (payload 索引 + 8 = buf 索引)。 */
    uint8_t  tp_custom_count;
    uint8_t  tp_custom_interval_ms;
    uint8_t  reserved_custom_pad[2];
    uint16_t tp_custom_pts[KEY_CONFIG_TP_CUSTOM_MAX * 2];   /* [i*2]=x [i*2+1]=y */
    /* 12-21 v2: 每卡独立 profile (15 × 176B = 2640B) @512..3151 -> sizeof 3152
     * 7..14 为 EC 各动作块独立自定义轨迹(参数沿用 6=EC 卡)。 */
    key_tp_profile_t tp_profiles[KEY_CONFIG_TP_CARD_NUM];
} key_config_storage_t;

#define KEY_CONFIG_HID_MODE_KM   0   /* 键鼠模式: 无触摸屏集合 */
#define KEY_CONFIG_HID_MODE_TP   1   /* 触摸板模式: 带触摸屏集合 */
#define KEY_CONFIG_HID_MODE_DEFAULT KEY_CONFIG_HID_MODE_KM

#define KEY_CONFIG_BT_CLASSIC_EN  0x01
#define KEY_CONFIG_BT_BLE_EN      0x02
#define KEY_CONFIG_BT_ALL         0x03
#define KEY_CONFIG_BT_DEFAULT     KEY_CONFIG_BT_ALL

#define KEY_CONFIG_HID_BLE      0
#define KEY_CONFIG_HID_CLASSIC  1
#define KEY_CONFIG_HID_DEFAULT  KEY_CONFIG_HID_CLASSIC   /* 与 11-24 之前的固件行为一致 */

/* 休眠时间默认值/档位(08-27) */
#define KEY_CONFIG_SLEEP_MIN_DEFAULT  45    /* 默认(也是最小档): 45 分钟 */
#define KEY_CONFIG_SLEEP_MIN_NEVER    0     /* 永不自动休眠 */
#define KEY_CONFIG_SLEEP_MIN_MAX      240   /* 上限: 4 小时 */

void key_config_init(void);
uint8_t key_config_active_slot(void);              /* 当前生效槽 0~3(USB 麦克风模式=3) */
key_config_storage_t *key_config_get(void);       /* 当前蓝牙槽位的配置 */
/* 当前槽位的 HID 通道偏好(0=BLE 1=经典)。未写入/非法值回落到默认(经典)。 */
uint8_t key_config_hid_transport(void);
/* 当前槽位的蓝牙开关位(bit0 经典 / bit1 BLE)。未写入/非法 ⇒ 0x03(都开)。 */
uint8_t key_config_bt_flags(void);
void key_config_save(void);                       /* 保存当前槽位 */
void key_config_reset(void);                      /* 重置当前槽位为默认 */
key_config_storage_t *key_config_get_slot(uint8_t slot);  /* 指定槽 0~2 (CONF 协议用) */
void key_config_save_slot(uint8_t slot);
void key_config_reset_slot(uint8_t slot);
uint16_t key_config_get_sleep_min(void);   /* 当前槽休眠分钟(0=永不), power.c 用 */
uint8_t key_config_get_air_mouse_dir(void);/* 当前槽空中鼠标方向 0~3(09-01), main.c 位移映射用; 非法值兜底为"正常" */
/* 09-03 摇一摇: 每次调用都校验(不只加载时), 运行中被旧上位机误写 0xFF 也安全 */
uint8_t key_config_get_shake_enabled(void); /* 当前槽摇一摇开关 0/1 */
uint8_t key_config_get_shake_sens(void);    /* 当前槽灵敏度 0~2, 非法值兜底为"适中" */
const key_config_t *key_config_get_shake_key(void);  /* 当前槽快捷键; action_type 非法时返回 NULL */
/* 09-05 L2/L3 侧键快捷键: 返回当前槽配置; 非法(action_type 越界/MOUSE 但 keycode
 * 非 1/2/4)时返回 NULL, 调用方(main.c)按"鼠标键默认位"(L2=左/L3=右)兜底。
 * 加载/写入路径已兜底, 这里只做运行期防御(与 shake 同策略)。 */
int key_config_lkey_valid(const key_config_t *k);    /* L2/L3 键配置合法性(0/1) */
const key_config_t *key_config_get_l2_key(void);
const key_config_t *key_config_get_l3_key(void);
/* 09-05: KEY L1 —— 合法动作 = L2/L3 的集合 + KEY_ACTION_AIRMOUSE(默认);
 * 非法时返回 NULL, main.c 按"空中鼠标"兜底。 */
int key_config_l1key_valid(const key_config_t *k);   /* L1 键配置合法性(0/1) */
const key_config_t *key_config_get_l1_key(void);
/* 09-05: EC 编码器三手势。MOUSE 伪键码: 普通键 1/2/4; 旋转键另允许
 * 0x05=滚轮上 0x06=滚轮下; 按下键仅 1/2/4。非法返回 NULL, main.c 按历史行为兜底
 * (cw=滚轮上 press=中键 ccw=滚轮下)。 */
int key_config_eckey_valid(const key_config_t *k, int rotation);  /* rotation: 1=旋转键 0=按下键 */
const key_config_t *key_config_get_ec_cw_key(void);
const key_config_t *key_config_get_ec_press_key(void);
const key_config_t *key_config_get_ec_ccw_key(void);
/* 09-05: C 键三手势(双击/长按)。合法动作 = NONE/键盘/多媒体/AIRMOUSE + MOUSE 键码 1..6
 * (与 L 键一致, 12-21 起允许 AIRMOUSE)。非法返回 NULL,
 * main.c 对 NULL 按"未设置"处理(不触发, 且该手势不参与手势模式判定)。
 * idx: 0=C1 1=C2 2=C3。 */
int key_config_ckey_valid(const key_config_t *k);
const key_config_t *key_config_get_c_dbl_key(uint8_t idx);   /* 双击动作; 未设置/非法 -> NULL */
const key_config_t *key_config_get_c_lng_key(uint8_t idx);   /* 长按动作; 未设置/非法 -> NULL */
const key_config_t *key_config_get_c_tap_key(uint8_t idx);   /* 手势模式"单击"动作(独立于 keys[] 常规键); 未设置/非法 -> NULL */
/* 09-07: C 键显式模式(上位机落盘)。返回 0=常规(直通) 1=手势。
 * 0xFF(旧固件数据未写此字段) -> 按旧规则派生: 双击/长按任一配了真实动作
 * (非 NONE) -> 手势; 都未配 -> 常规。每次调用实时校验, 运行中被旧上位机
 * 误写 0xFF 也安全。 */
uint8_t key_config_get_c_mode(uint8_t idx);   /* idx: 0=C1 1=C2 2=C3 */
/* 09-07: L1/L2/L3 模式 + 三手势 —— 与 C 键同架构(上位机"模式"下拉落盘)。
 * idx: 0=L1 1=L2 2=L3。合法动作 = C 键手势集(含 AIRMOUSE, L1/L2/L3 一致);
 * 非法/未设置 -> NULL(调用方不触发), mode 0xFF(旧数据) -> 按 dbl/lng 真实动作派生。 */
int key_config_lgesture_valid(const key_config_t *k, int allow_airmouse); /* 12-21 起参数保留但统一允许 */
uint8_t key_config_get_l_mode(uint8_t idx);   /* 0=常规 1=手势; 0xFF旧数据→派生 */
const key_config_t *key_config_get_l_dbl_key(uint8_t idx);
const key_config_t *key_config_get_l_lng_key(uint8_t idx);
const key_config_t *key_config_get_l_tap_key(uint8_t idx);   /* 手势模式"单击"动作(独立于 l*_key 常规键) */
/* 09-07: EC 按下【模式 + 三手势】—— 与 C/L 键同架构。手势合法动作 = EC 常规键
 * 同集(NONE/键盘/多媒体/MOUSE 键码 1..6 + AIRMOUSE —— 空中鼠标每触发切换一次)。
 * mode 0xFF(旧固件只写 276B, 本区恒擦除态) -> 按 dbl/lng 真实动作派生(同 C/L)。 */
int key_config_ecpressgesture_valid(const key_config_t *k);   /* EC 按下手势块合法性(0/1) */
uint8_t key_config_get_ec_press_mode(void);                   /* 0=常规(直通) 1=手势; 0xFF 旧数据 -> 派生 */
const key_config_t *key_config_get_ec_press_dbl_key(void);    /* 按下·双击; 未设置/非法 -> NULL */
const key_config_t *key_config_get_ec_press_lng_key(void);    /* 按下·长按; 未设置/非法 -> NULL */
const key_config_t *key_config_get_ec_press_tap_key(void);    /* 按下·手势单击(独立于 ec_press_key); 未设置/非法 -> NULL */
/* 10-05: EC 按压滚动上/下(手势模式"按住旋钮旋转")。合法集同 EC 旋转键
 * (key_config_eckey_valid rotation=1)。⚠️ 未写入(旧数据 0xFF)/非法时
 * 【回落对应的常规滚动键】(ec_cw_key / ec_ccw_key) —— 保证"按住旋转"仍有动作,
 * 不会出现"按住旋转反而什么都不做"的退化; 显式 action=NONE 则尊重用户选择。 */
const key_config_t *key_config_get_ec_cw_press_key(void);     /* 按压滚动·上; 未设置 -> 回落 ec_cw_key */
const key_config_t *key_config_get_ec_ccw_press_key(void);    /* 按压滚动·下; 未设置 -> 回落 ec_ccw_key */
/* ---- 12-19: 触摸板模拟参数 getter ----
 * 每个 getter 都【每次调用重新校验】: 运行中被旧上位机写成 0xFF/越界也只会回落默认值,
 * 不会把非法数值(如 travel=255)算进屏幕坐标。 */
uint8_t  key_config_get_tp_enabled(void);      /* 1=开启(0xFF/非法兜底为开) 0=关闭 */
uint8_t  key_config_get_tp_travel_pct(void);   /* 10..80 */
uint8_t  key_config_get_tp_start_pct(void);    /* 50..90 */
uint8_t  key_config_get_tp_step_ms(void);      /* 4..50 */
uint16_t key_config_get_tp_duration_ms(void);  /* 60..1000 */
uint16_t key_config_get_tp_tap_ms(void);       /* 20..400 */
uint16_t key_config_get_tp_cooldown_ms(void);  /* 0..2000 */
uint16_t key_config_get_tp_hold_ms(void);      /* 0..200 */
uint8_t  key_config_get_hid_mode(void);        /* 0=键鼠模式(默认) 1=触摸板模式; 1 以外的值兜底 0 */
/* 12-21: 自定义轨迹 getter(每次都校验, 非法/擦除态兜底: count=0 interval=10) */
uint8_t  key_config_get_tp_custom_count(void);
uint8_t  key_config_get_tp_custom_interval_ms(void);
const uint16_t *key_config_get_tp_custom_pts(void);
/* 12-21 v2: 取指定槽指定卡片的有效触摸板参数(已做范围校验; 该卡未写过则回落旧整槽参数) */
void key_config_get_tp_card_params(uint8_t slot, uint8_t card, key_config_tp_params_t *out);
/* 12-21 v2: CONF 协议用 —— 把槽内卡片 profile 校验后拷贝到 out(已写过: 原样校验; 未写过: 用旧整槽值拼一个) */
void key_config_tp_card_fill(uint8_t slot, uint8_t card, key_tp_profile_t *out);
/* 12-21 v2: 写入某槽某卡片 profile(范围校验后落内存, 不立即擦写 flash; 随后 CMD_WRITE 统一保存) */
int key_config_tp_card_set(uint8_t slot, uint8_t card, const key_tp_profile_t *in);
/* 触摸板手势码是否合法(1..6) */
int key_config_tp_gesture_valid(uint8_t keycode);
void key_config_apply_rgb(void);   /* 把 3 颗 WS2812B 置为熄灭（底光为瞬时指示，空闲/上电/写配置后全灭）*/

void key_init(void);
void key_reinit_after_deep(void);  /* 深睡唤醒后重建按键 pin+IRQ（供 power_resume_from_deep 调用）*/
void key_enable_deep_wakeup(void);  /* 进 DEEP 前使能按键 AON per-pin 下降沿唤醒（7 键均有通道 PIN0-20=PA24-44）*/
void key_disable_deep_wakeup(void); /* 唤醒后关闭按键 AON per-pin 唤醒（交还 HPSYS GPIO 中断）*/

#endif
