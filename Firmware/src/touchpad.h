#ifndef __TOUCHPAD_H__
#define __TOUCHPAD_H__

#include <stdint.h>

/* ============================================================================
 * 触摸板模拟（12-19）—— HID 触摸屏手势注入
 * ============================================================================
 * 目标场景: 刷抖音等短视频 —— 上滑下一个、下滑上一个、左/右滑切页、点击暂停/播放。
 *
 * 原理: 固件在 BLE HID / 经典 HID 的 Report Map 里新增一个
 *   Digitizer / Touch Screen 集合(Report ID 5, 7 字节输入报告):
 *     [0] Contact Count      (1=有手指, 0=无)
 *     [1] bit0 Tip Switch, bit1 In Range  (其余 6 位常量 0)
 *     [2..3] X (uint16 LE, 0..32767, 右侧大)
 *     [4..5] Y (uint16 LE, 0..32767, 下方大)
 *     [6] Contact Identifier (恒 0, 单指)
 * 主机(Android hid-multitouch)把它识别为触摸屏; 一次"手势"= 手指按下→若干移动帧→抬起,
 * 即一条完整的触摸事件序列, 主屏上的 App 收到的是原生触摸(不是鼠标指针)。
 *
 * 触发方式: 任意按键/手势槽把动作设为 KEY_ACTION_TOUCHPAD(action_type=5),
 *   keycode = 手势码(key_touchpad_gesture_t: 1 上滑 2 下滑 3 左滑 4 右滑 5 点击)。
 *   · C1~C3 / L1~L3 / EC 按下 常规模式: 按下沿(BUTTON_PRESSED)触发一次; 松开不打断
 *   · C/L/EC 手势模式: 单击/双击/长按槽识别完成即触发一次
 *   · EC 正转/反转/按压滚动: 每格(BUTTON_CLICKED)触发一次, 受冷却时间约束
 *   · 调试命令: msh 敲 `touchpad up|down|left|right|tap` 可直接触发
 * 触发后立即返回, 手势由后台线程 tp_gest 按时间轴分帧发送, 不阻塞主循环/按键响应。
 *
 * 参数(每槽独立存于 key_config_storage_t 尾部 tp_* 字段, 见 key_config.h):
 *   tp_enabled      总开关(0=关闭, 1=开启, 默认开)
 *   tp_travel_pct   滑动行程占屏宽/高的百分比 10..80(默认 45)
 *   tp_start_pct    起点位置百分比 50..90(默认 75; 反方向自动取 100-此值)
 *   tp_step_ms      滑动每帧间隔 4..50ms(默认 10)
 *   tp_duration_ms  滑动总时长 60..1000ms(默认 200)
 *   tp_tap_ms       点击按下保持 20..400ms(默认 60, 远小于系统长按阈值)
 *   tp_cooldown_ms  两次手势最小间隔 0..2000ms(默认 120)
 *   tp_hold_ms      按下后起始停留 0..200ms(默认 20, 让主机识别为拖动而非点击)
 *
 * 边界处理(详见 touchpad.c 内各注释):
 *   · 坐标越界: 行程被夹到"起点到对侧 5% 安全边"以内, 轨迹恒在屏幕 [5%,95%] 内,
 *     再统一 clamp 到 0..32767; 不贴边(避开系统手势导航区/曲面边缘)。
 *   · 非法手势码(非 1..5): 拒绝并(限频)打印 [TP] drop。
 *   · 总开关关闭 / HID 链路未就绪(未连或主机未订阅触摸通知): 拒绝, 不消耗冷却。
 *   · 手势进行中再次触发 / 冷却期内触发: 直接丢弃(不排队, 避免连点后补放旧手势)。
 *   · 断连 / 停用(air_mouse_stop): touchpad_abort() 置中止标志, 后台线程 ≤10ms 内
 *     停止后续帧并补发抬起(0), 不会让主机"手指卡在按下态"; 最迟一个 step(≤50ms)。
 *   · 参数在触发瞬间快照, 手势进行中改配置不影响本次手势。
 *   · 超出范围的参数值(getter 兜底 + 写入校验)回落默认值, 不会算出越界坐标。
 * ========================================================================== */

/* 返回值 */
#define TOUCHPAD_OK            0
#define TOUCHPAD_ERR_GESTURE  -1   /* 手势码非法(非 1..5) */
#define TOUCHPAD_ERR_DISABLED -2   /* 引擎未初始化或 tp_enabled=0 */
#define TOUCHPAD_ERR_NOLINK   -3   /* 当前 HID 通道未就绪(未连接/未订阅) */
#define TOUCHPAD_ERR_BUSY     -4   /* 上一条手势还在发送中 */
#define TOUCHPAD_ERR_COOLDOWN -5   /* 距上一条手势结束不足 tp_cooldown_ms */

/* 创建信号量 + 后台线程 tp_gest。在 main() 初始化阶段调用一次, 可重复调用。 */
void touchpad_init(void);

/* 按键/动作路径入口: 受 tp_enabled / 冷却 / HID 就绪 / 忙碌约束。非阻塞。
 * 12-21 v2: card = 触摸板参数所属卡片 0=C1 1=C2 2=C3 3=L1 4=L2 5=L3 6=EC(每卡独立)。 */
int  touchpad_trigger(uint8_t gesture, uint8_t card);

/* msh 自测入口: 忽略 tp_enabled 与冷却(仍要求 HID 就绪、非忙碌)。非阻塞。 */
int  touchpad_trigger_force(uint8_t gesture, uint8_t card);

/* 中止当前手势并补发抬起报文(断连/停用时调用, 任意线程安全, 可重复调用)。 */
void touchpad_abort(void);

int  touchpad_is_busy(void);
/* 手势码 -> "up"/"down"/"left"/"right"/"tap"/"?" */
const char *touchpad_gesture_name(uint8_t gesture);

#endif /* __TOUCHPAD_H__ */