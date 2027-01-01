/*
 * SPDX-FileCopyrightText: 2019-2025 SiFli Technologies(Nanjing) Co., Ltd
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "usbd_core.h"
#include "usbd_cdc_acm.h"
#include "usbd_uac1.h"
#include "usbd_vkhid.h"
#include "usb_audio.h"
#include "vk_settings.h"
#include "rtthread.h"
#include "board.h"
#include "drv_flash.h"
#include "key_config.h"
#include "ws2812b.h"
#include "ble_led_service.h"
#include "ble_app.h"   /* app_get_battery_percent / app_battery_valid（电量经 CDC INFO 上报） */
#include "ble_ota_service.h"   /* 12-23: BLE OTA 入口(ota_ble_begin/push/abort) 与回调 */
#include "bt_slot.h"   /* bt_multi_get_slot: 当前蓝牙槽位 1~3（CDC INFO 上报） */

#define CDC_IN_EP  0x85
#define CDC_OUT_EP 0x02
/* CDC OUT 单次读取请求长度: 512 = FS MPS(64)*8 = HS MPS(512)*1。
 * 不能写 2048：当一次 OTA 的数据流(8B 头 + 固件体 + 4B CRC)长度是 MPS 的整数倍、
 * 但不是 2048 的整数倍时(1.3.46 即 1016832 = 496*2048 + 1024)，末尾 1024B 填不满
 * 最后一次 2048 请求且没有短包/ZLP 结束它，控制器不会回调 bulk_out，设备只收到
 * total-1024 后空闲超时。512 请求每个 512B 整包/任何短包都能完成，不会吞尾。 */
#define CDC_OUT_RX_LEN 512u
#define CDC_INT_EP 0x86
#define USBD_VID   0x38f4
/* 复合固件（CDC 配置/OTA + UAC1 麦克风）使用独立 PID，避免与仅 CDC 固件的
 * 0xF3A0 共用设备/驱动缓存；枚举调试过程：0xF3A1=缺 IAD、0xF3A2=单声道
 * wChannelConfig=0 非法且 FU 仅静音（Windows Code 10），均已弃用。
 * 0xF3A3 = IAD + 7 字节音频端点（缺 bRefresh/bSynchAddress）→ Windows Code 10
 * 0xF3A4 = IAD + 9 字节音频 ISO 端点 + FU 主通道 Mute/Volume + CS EP 采样率控制位
 *          （首次到达时 app 自愈回滚中，devnode 停在失败态；换 0xF3A5 复测同一描述符）
 * 0xF3A5 = 与 0xF3A4 相同音频描述符的干净复测
 * 注意：改了配置/音频描述符必须换 PID，否则 Windows 沿用旧 PID 失败 devnode，
 * 不会再重试 StartDevice（同 PID 重刷后状态/错误码原样残留，很难误以为没修好）。
 * 0xF3A7 = v1.3.53 无 Feature Unit 最小 UAC1 拓扑 → 仍 Code 10
 * 0xF3A8 = v1.3.54 Audio 移到接口 0/1（CDC 2/3）→ 仍 Code 10（排除“AC 必须首接口”）
 * 0xF3A9 = v1.3.55 验证用：CDC 接口类伪装 AS 并列入 baInterfaceNr → 仍 Code 10，且破坏 usbser
 * 0xF3AA = v1.3.56 回退为 Audio 0/1 + 正常 CDC（已确认 usbccgp 给 usbaudio 的是部分描述符）
 * 0xF3AB~0xF3AE = v1.3.57~1.3.60 临时「纯 UAC 单功能(无 CDC)」对照实验固件：
 *         IT+OT 无 FU / IT+FU+OT / 7 字节 ISO EP，全部仍 Code 10 0xC0000182
 *         → 排除复合描述符/CDC 干扰，问题在单功能 UAC1 描述符或 Windows usbaudio 本身。
 * 0xF3AF = v1.3.61 恢复正式复合固件（Audio 0/1 + CDC 2/3，9 字节 ISO EP，无 FU）
 * 0xF3B0 = v1.3.62 UAC1 描述符逐字节对齐 SiFli-SDK 官方 audio_v1_mic 示例：
 *          IAD sub=0x01、+Feature Unit(ID2, bmaControls 03 03)、OT=ID3、CS EP lockDelay=0
 * 0xF3B1 = v1.3.63 修复 AS 接口(alt0/alt1) bInterfaceClass 误写 0x0A(CDC Data)
 *          → 改回 0x01(Audio)：usbaudio.sys USBParseCreateInterfaceList 按
 *          class=1,subclass=2 查 baInterfaceNr[0]=1 找不到 → 0xC0000182(Code 10)。
 * 0xF3B2 = v1.3.66 新增 HID 接口(接口 4, 中断 IN 0x84)：USB 麦克风模式下蓝牙关停，
 *          键鼠/多媒体/触摸板经 USB HID 上报（与 BT 通道同一套 Report ID）。
 * 0xF3B4 = v1.3.86 UAC1 输出从 48k/96B 改为 32k/64B（MUSB 端点 TX FIFO 仅 64B，
 *          96B 会回卷成 [A32,B32,A32] 造成周期性失真）；换了描述符必须换 PID。
 * 仍为开发占位值，量产前申请正式 PID。 */
#define USBD_PID   0xF3B4
/* 12-22: 蓝牙模式复合设备(无 UAC: CDC + HID) 独立 PID，避免 Windows 按旧 VID/PID 缓存带麦克风的描述符 */
#define USBD_PID_NO_UAC 0xF3B6
#define USBD_MAX_POWER 100
#define USB_CONFIG_INTERFACES 5   /* UAC AC(0) + UAC AS(1) + CDC comm/data(2/3) + HID(4) */
#define USB_CONFIG_SIZE (9 + CDC_ACM_DESCRIPTOR_LEN + USBD_UAC1_DESC_TOTAL_LEN + USBD_VKHID_DESC_TOTAL_LEN)
/* 配置描述符里 HID 描述符(9B)的起始偏移：配置头(9)+CDC+UAC+HID 接口描述符(9) */
#define VK_CFG_HID_DESC_OFF (9 + CDC_ACM_DESCRIPTOR_LEN + USBD_UAC1_DESC_TOTAL_LEN + 9)
/* 12-22: 蓝牙模式不注册 UAC 也不注册 USB HID(键鼠走蓝牙 HID)，仅 CDC comm/data(0/1) 两个接口 */
#define USB_CONFIG_INTERFACES_NO_UAC 2
#define USB_CONFIG_SIZE_NO_UAC (9 + CDC_ACM_DESCRIPTOR_LEN)

#ifdef CONFIG_USB_HS
    #define CDC_MAX_MPS 512
#else
    #define CDC_MAX_MPS 64
#endif

#define OTA_MAGIC   0x4F544100
#define CONF_MAGIC  0x434F4E46
/* ★ 2026-10-21: Flash 布局由 8MB 压缩到 4MB(见 boards/sf32lb52-vibekey/ptab.json)。
 * 新布局(base 0x12000000): ftab 0x000000/32K · bootloader 0x010000/64K ·
 *   应用 0x020000/1.5MB · DFU 0x1A0000/1.5MB · KVDB_DFU 0x320000/16K · KVDB_BLE 0x324000/16K。
 * 整表止于 0x328000(≈3.16MB), 4MB 芯片尚余约 0.86MB。 */
#define OTA_TARGET_ADDR 0x121A0000  /* = DFU_DOWNLOAD_REGION 起点(ptab: 0x12000000 + 0x1A0000) */
#define OTA_REGION_END  0x12320000  /* = 起点 + 0x180000(1.5MB); OTA 镜像(含 8 字节头 + 4 字节 CRC)不得越过, 否则擦写会抹掉 KVDB 区 */
#define OTA_BODY_MAX_SIZE (0x180000 - 0x1000)  /* = DFU 区(1.5MB) - 1 扇区余量; 与 bootloader 对 fw_size 的上限保持一致 */

#define CONF_CMD_READ  0x01
#define CONF_CMD_WRITE 0x02
#define CONF_CMD_RESET 0x03
#define CONF_CMD_LED   0x04
#define CONF_CMD_INFO  0x05   /* 设备信息查询：返回 "VibeKey-F3|<版本>|<电量>|<槽位>\n" */
#define CONF_CMD_RGB_APPLY 0x06 /* 单键 RGB 实时预览：payload = idx,enabled,r,g,b,brightness */
#define CONF_CMD_RGB_CLEAR_ALL 0x07 /* ★ 12-19: 三颗按键灯(C1/C2/C3)一帧全灭：payload 空 */
#define CONF_CMD_DEV_SETTINGS  0x08 /* 设备级设置：无 payload=读取；1B=USB 音频模式 0/1（不随槽位） */
#define CONF_CMD_TP_GET        0x09 /* 12-21 v2: 读某卡独立触摸板 profile: payload=[card], 回 176B */
#define CONF_CMD_TP_SET        0x0A /* 12-21 v2: 写某卡独立触摸板 profile: payload=[card][176B], 回状态 1B (不单独擦写, 随 CMD_WRITE 保存) */
#define CONF_CMD_AIR_CAL       0x0B /* 空中鼠标陀螺仪校准: payload=[op], 回 8B 状态(见 main.c air_mouse_cal_conf_cmd) */

/* 设备身份信息（App 端握手据此确认是 VibeKey-F3）。
 * ★ 版本规则：**每次编译必须 +1**（1.3.5 -> 1.3.6 -> 1.3.7 ...），不要复用版本号。
 *   原因：OTA 自愈的版本闸、发布文件 naming、网页端版本比较都依赖版本号；
 *   同版本不同构建容易让 DFU 源/缓存/升级判断混淆。 */
#define VIBEKEY_MODEL      "VibeKey-F3"
#define VIBEKEY_FW_VERSION "2.0.15"

/* 启动日志里打印版本，刷机后一眼确认跑的是哪一版（避免刷错镜像还以为是新代码） */
const char *vk_fw_version(void) { return VIBEKEY_FW_VERSION; }

#ifdef CONFIG_USBDEV_ADVANCE_DESC

static const uint8_t device_descriptor[] =
{
    USB_DEVICE_DESCRIPTOR_INIT(USB_2_0, 0xEF, 0x02, 0x01, USBD_VID, USBD_PID, 0x0100, 0x01)
};
/* 非 const：usbd_vkhid_init() 按当前 HID 模式(KM/TP)改写 HID 描述符的 wDescriptorLength */
static uint8_t config_descriptor[] =
{
    USB_CONFIG_DESCRIPTOR_INIT(USB_CONFIG_SIZE, USB_CONFIG_INTERFACES, 0x01, USB_CONFIG_BUS_POWERED, USBD_MAX_POWER),
    USBD_UAC1_DESC_BYTES,
    CDC_ACM_DESCRIPTOR_INIT(0x02, CDC_INT_EP, CDC_OUT_EP, CDC_IN_EP, CDC_MAX_MPS, 0x02),
    USBD_VKHID_DESC_BYTES
};
/* 12-22: 蓝牙模式(usb_audio_mode=OFF) 的复合描述符 —— 不包含 UAC，电脑上不出现 USB 麦克风 */
static const uint8_t device_descriptor_no_uac[] =
{
    USB_DEVICE_DESCRIPTOR_INIT(USB_2_0, 0xEF, 0x02, 0x01, USBD_VID, USBD_PID_NO_UAC, 0x0100, 0x01)
};
static uint8_t config_descriptor_no_uac[] =
{
    USB_CONFIG_DESCRIPTOR_INIT(USB_CONFIG_SIZE_NO_UAC, USB_CONFIG_INTERFACES_NO_UAC, 0x01, USB_CONFIG_BUS_POWERED, USBD_MAX_POWER),
    CDC_ACM_DESCRIPTOR_INIT(0x00, CDC_INT_EP, CDC_OUT_EP, CDC_IN_EP, CDC_MAX_MPS, 0x02)
};
static uint8_t s_usb_with_uac = 1;   /* 1=纯 USB 模式(含 UAC 麦克风); 0=蓝牙模式(仅 CDC+HID) */
static const uint8_t *device_descriptor_callback(uint8_t s) { (void)s; return s_usb_with_uac ? device_descriptor : device_descriptor_no_uac; }
static const uint8_t *config_descriptor_callback(uint8_t s) { (void)s; return s_usb_with_uac ? config_descriptor : config_descriptor_no_uac; }
static const uint8_t device_quality_descriptor[] =
{
    0x0a, USB_DESCRIPTOR_TYPE_DEVICE_QUALIFIER,
    0x00, 0x02, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00,
};
static const char *string_descriptors[] =
{
    (const char[]){ 0x09, 0x04 },
    "SiFli", "VibeKey-F3", "2022123456",
};
static const uint8_t *device_quality_descriptor_callback(uint8_t s) { (void)s; return device_quality_descriptor; }
static const char *string_descriptor_callback(uint8_t s, uint8_t i)
{
    if (i >= (sizeof(string_descriptors) / sizeof(char *))) return NULL;
    return string_descriptors[i];
}
const struct usb_descriptor cdc_descriptor =
{
    .device_descriptor_callback = device_descriptor_callback,
    .config_descriptor_callback = config_descriptor_callback,
    .device_quality_descriptor_callback = device_quality_descriptor_callback,
    .string_descriptor_callback = string_descriptor_callback
};
#endif

USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX uint8_t read_buffer[2048];
volatile bool ep_tx_busy_flag = false;

/* USB 总线/寄存器句柄（cdc_acm_enable/disable 与 conf 回包共用），提前声明使全文件可见 */
static uint8_t g_busid;
static uintptr_t g_reg_base;

static uint8_t flash_queue[131072];
static volatile uint32_t q_head, q_tail, q_count;
static volatile uint32_t ota_total_size, ota_received;
static volatile uint8_t ota_started, ota_complete;
static rt_sem_t q_sem;
static uint8_t ota_header[8];
static volatile uint8_t ota_erase_done;
static volatile uint8_t ep_read_paused;
/* 型号校验：OTA 收尾激活前，从新固件体流式匹配本机型号标识串。
 * 不匹配（选错固件文件）则拒绝写 magic 激活，直接 reboot 回旧固件，避免变砖。
 * 采用流式状态机，跨数据块边界也能正确匹配，无需回读 Flash。 */
/* 固件专属标识: 仅本设备固件镜像的 rodata 含此串; 普通文件/其他板子固件不含,
 * 用于 OTA 收尾校验, 防止选错文件变砖。切勿改成常见字符串(如 "VibeKey-F3")。 */
#define OTA_MODEL_TAG       "VIBEKEYF3-FWIMG-7F3A9C21"
#define OTA_MODEL_TAG_LEN   24
static volatile int    ota_model_state;
static volatile uint8_t ota_model_found;
static uint32_t q_count_peak;   /* 诊断: 接收队列峰值, 用于判断是否溢出覆盖了未读数据 */
static volatile int    ota_model_best;        /* 诊断: 流式扫描中达到的最长部分匹配长度 */
static volatile uint32_t ota_model_best_off;  /* 诊断: 该最长匹配在固件流中的起始偏移 */
static uint8_t ep_busid;
static volatile uint8_t ota_stop;
static volatile uint8_t conf_busy;
/* ★ 12-20 会话代次 + 最近收包时刻：
 * - ota_gen: 每次新开会话/中途重开都 +1。flash 线程处理一块前记下 gen，处理完（或
 *   擦除完）若发现 gen 变了，说明主机已重开 OTA 会话 —— 丢弃这块旧数据，别把
 *   上一会话的 chunk 算进新会话的 ota_received（否则新流偏移错位、永远等不齐）。
 * - ota_last_rx_tick: 最近一次收到 OTA 数据的时刻，供 ota_idle_check() 判空闲超时。 */
static volatile uint32_t ota_gen;
static volatile rt_tick_t ota_last_rx_tick;
/* flash 线程正在擦/写/处理一块时为 1（仅在线程上下文修改）。重开会话只在它空闲时执行，
 * 避免在 4KB 逐字节处理/CRC 累积过程中被 ISR 从中间清掉新会话的状态。 */
static volatile uint8_t ota_flash_busy;

/* ★ 12-23 BLE OTA: 会话入口归属(同一时刻只允许一个入口持有会话) + 逐扇区擦除进度。
 * - OTA_OWNER_USB: USB CDC 起始包(OTA_MAGIC)开启, 行为与旧版完全一致。
 * - OTA_OWNER_BLE: ota_ble_begin() 开启, 与 USB 共用 flash_queue / ota_flash_task,
 *   但校验失败时不复位(发 ERROR 后旧固件继续跑), 成功时先发 DONE 再复位。
 * - ota_erase_end: 已擦除到的相对偏移(扇区对齐)。旧实现一次性擦整区(可达 1.5MB),
 *   会长时间阻塞 XIP; BLE 并发时单次阻塞必须 ≤ 一个 4KB 扇区, 故改为随写指针按需擦。 */
#define OTA_OWNER_NONE 0
#define OTA_OWNER_USB  1
#define OTA_OWNER_BLE  2
static volatile uint8_t ota_owner = OTA_OWNER_NONE;
static volatile uint32_t ota_erase_end;

/* OTA 端到端 CRC32(IEEE 802.3, zlib 兼容): 覆盖固件体, 尾部 4 字节为发送方附带的 CRC。
 * 设备端收齐后校验, bootloader 安装前也校验, 防止坏文件被装成砖。 */
static volatile uint32_t ota_crc_running;
static uint8_t ota_crc_trailer[4];
/* ★ 11-17: 滚动记录"流的最后 4 字节"。
 * 原实现只在绝对偏移 [total-4, total) 处捕获 CRC，一旦主机多发几个字节
 * （实测多 8 字节：recv=1077448 vs total=1077440），取到的就不是 CRC 而是数据，
 * 必然 mismatch；而且 ota_crc_trailer[off-(total-4)] 的偏移会**越界写**到相邻静态变量。
 * 改为：每个字节都推进滚动窗口，收齐后拿"真正的流末尾 4 字节"去比对，
 * 同时对越界做钳位（防御性）。 */
static uint32_t ota_tail32 = 0;

/* CRC-32 (poly 0xEDB88320, init 0xFFFFFFFF, final XOR 0xFFFFFFFF), 与 Python zlib.crc32 完全一致 */
static uint32_t ota_crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++)
    {
        crc ^= buf[i];
        for (int k = 0; k < 8; k++)
            crc = (crc & 1) ? (0xEDB88320U ^ (crc >> 1)) : (crc >> 1);
    }
    return crc;
}

/* RGB 实时预览：usbd_cdc_acm_bulk_out 跑在 ISR 上下文，而 WS2812B 驱动
 * (rgb_led_show -> rt_device_control) 内部会取互斥量 rgb_drv，ISR 里取互斥量
 * 会触发 rt_mutex_take 断言并 fatal error。故所有 RGB 下发必须转到线程上下文。
 * 这里用消息队列把请求从 ISR 投到专用线程 rgbapp 处理。 */
#define RGB_REQ_MQ_SIZE 8
static struct rt_messagequeue *rgb_mq;

/* 开机安全模式标志（main.c 定义）：本文件多处据此裁剪外设/拒绝配置命令。 */
extern volatile uint8_t g_boot_safe_mode;

typedef struct {
    uint8_t type;   /* 0 = 单键实时预览; 1 = 按当前配置全部应用 */
    uint8_t idx;
    uint8_t en;
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t bri;
} rgb_req_t;

/* ---- CONF 命令处理线程 ----
 * 原实现在 USB ISR(bulk_out) 内同步处理全部 CONF 命令，其中 WRITE/RESET 调用
 * key_config_save()->rt_flash_erase/write（内部取互斥量），在 ISR 中调用会触发
 * rt_mutex_take 断言/fatal error 并破坏内核状态；且 ISR 内直接 usbd_ep_start_write
 * 回包对 MUSB 不安全，源 buffer(g_key_config/栈数组)在 cacheable RAM 时 DMA 还会
 * 读错或触发总线错误，表现为“读取/写入后 USB 整个用不了”。
 * 现改为：ISR 仅把 OUT 包拷贝投递到 conf_mq，由本线程统一处理（含落盘与回包）。
 * 回包统一走 nocache 缓冲 conf_tx_buf，保证 HS 下 cache 一致性且 DMA 生命周期安全。
 * 09-03 (BLE 改建键配置)：BLE GATT 0xFF03 回调收到的命令帧【同样】投进本消息
 * 队列 —— USB 与 BLE 共用 conf_task 的解析/落盘逻辑, 回包按 src 路由
 * (USB→CDC IN 端点; BLE→0xFF04 notify), 保证双通道行为一致。*/
#define CONF_PKT_MAX   512   /* 12-21: 384→512 —— 触摸板自定义轨迹追加后
                               * WRITE 帧 = 8 + 330 + 164 = 502B; READ 回包
                               * = sizeof(key_config_storage_t) = 512B。
                               * 12-19 时代 384 = 8 + 329B payload(337B), READ 348B。 */
/* 命令消息来源: USB CDC bulk_out(ISR) / BLE GATT 0xFF03 回调(协议栈线程) */
#define CONF_SRC_USB    0
#define CONF_SRC_BLE    1
typedef struct {
    uint32_t len;
    uint8_t  src;          /* CONF_SRC_USB / CONF_SRC_BLE */
    uint8_t  conn_idx;     /* BLE 连接索引(src=BLE 时有效, 回包 notify 目标) */
    uint8_t  buf[CONF_PKT_MAX];
} conf_pkt_t;

static struct rt_messagequeue *conf_mq;
/* 09-05: 64→128 —— READ 回包 = sizeof(key_config_storage_t) 由 52 增至 68
 * (L2/L3 尾部追加), 原 64B 缓冲会溢出; 余量留给后续字段扩展。
 * 09-05: 128→192 —— READ 回包 104→158(C 键三手势尾部追加 6×9B)。
 * 09-07: 192→288 —— READ 回包 192→276(L1/L2/L3 模式+三手势尾部追加 9×9B+3B)。
 * 09-07: 288→320 —— READ 回包 276→304(EC 按下模式+三手势尾部追加 3×9B+1B)。
 * 10-05: 320→336 —— READ 回包 304→324(EC 按压滚动尾部追加 2×9B), 320 会溢出。
 * 12-19: 336→384 —— READ 回包 324→348(触摸板模拟参数尾部追加 12B+4B 对齐), 336 会溢出;
 *        同文件 CONF_PKT_MAX 同步放大(WRITE 帧 8+329=337B)。 */
USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX static uint8_t conf_tx_buf[CONF_PKT_MAX];

/* ============================================================================
 * 串口日志经 USB 转发（11-24）
 * ============================================================================
 * 需求：Mac/无外露串口的场景下拿不到调试口，希望网页端能直接看设备日志。
 *
 * 做法：把 RT-Thread 的控制台重定向到一个"镜像设备"——
 *   · 原样转给 rt_hw_console_output()（UART 输出不变，老流程不受影响）
 *   · 同时把字节压进环形缓冲
 *   · 网页端发 CONF_CMD_LOG(0x07) 打开后，转发线程把缓冲分片写进 CDC IN
 *
 * 为什么用"互斥模式"而不是在协议流里插包：
 *   网页端的通信是"发一帧 → 清空缓冲 → 等固定长度"的请求-应答模型，
 *   中间插入的日志会让应答错位。所以约定：**开日志期间网页端停止轮询**，
 *   此时 CDC IN 上全是纯文本，页面直接按文本渲染即可。
 * OTA 期间强制不转发（固件流不能掺字节）。
 * ========================================================================== */
#define CONF_CMD_LOG     0x07
#define USB_LOG_RING_SZ  8192u
#define USB_LOG_CHUNK    512u

static uint8_t  s_log_ring[USB_LOG_RING_SZ];
static volatile uint16_t s_log_w = 0, s_log_r = 0;
static volatile uint8_t  s_log_on = 0;
static volatile uint8_t  s_usb_ready = 0;   /* cdc_acm_init 完成前不许发 IN 包 */
static rt_device_t       s_log_dev   = RT_NULL;
/* ★ 原控制台设备（UART）。切换前保存，之后由 logmux_write 直接写它 ——
 * 不能用 rt_hw_console_output()：本 SDK 里它是 2 字节的**空弱符号**
 * （nm 实测 0x12067730 大小 2），切了控制台就等于把 UART 输出掐断。 */
static rt_device_t       s_old_console = RT_NULL;
static char              s_uart_name[16] = "uart1";   /* 原控制台设备名，用于切回 */
static rt_sem_t          s_log_sem   = RT_NULL;   /* 有数据就唤醒转发线程（事件驱动） */
static volatile uint8_t  s_log_dropped = 0;       /* 环形溢出过：给页面补一行提示 */

USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX static uint8_t s_log_tx[USB_LOG_CHUNK];

static void usb_log_push(const char *s, rt_size_t n)
{
    if (!s_log_on || !s) return;
    /* 日志可能同时来自线程与中断（ULOG_USING_ISR_LOG=1），
     * 环形索引必须原子更新，否则会互相踩写导致字节错乱。 */
    rt_base_t lvl = rt_hw_interrupt_disable();
    rt_bool_t pushed = RT_FALSE;
    for (rt_size_t i = 0; i < n; i++) {
        uint16_t next = (uint16_t)((s_log_w + 1u) % USB_LOG_RING_SZ);
        if (next == s_log_r) { s_log_dropped = 1; break; }  /* 满：丢弃但记账 */
        s_log_ring[s_log_w] = (uint8_t)s[i];
        s_log_w = next;
        pushed = RT_TRUE;
    }
    rt_hw_interrupt_enable(lvl);

    /* 事件驱动：有数据立刻唤醒，不再等 30ms 轮询。
     * rt_sem_release 可在中断里调用（ULOG_USING_ISR_LOG=1）。 */
    if (pushed && s_log_sem) rt_sem_release(s_log_sem);
}

/* 控制台镜像设备的 write：先照常输出到原控制台，再镜像到 USB 缓冲 */
static rt_size_t logmux_write(rt_device_t dev, rt_off_t pos, const void *buf, rt_size_t size)
{
    (void)dev; (void)pos;
    if (buf && size) {
        /* 原 UART 输出：直接写回切换前保存的串口设备。
         * （rt_hw_console_output 在本 SDK 是空实现，调它等于静音 —— 11-24 踩过：
         *   切完控制台 UART 立刻没输出，日志停在 [BOOT] start。） */
        if (s_old_console) rt_device_write(s_old_console, 0, buf, size);
        usb_log_push((const char *)buf, size);
    }
    return size;
}

static rt_err_t logmux_open(rt_device_t dev, rt_uint16_t oflag) { (void)dev; (void)oflag; return RT_EOK; }
static rt_err_t logmux_close(rt_device_t dev) { (void)dev; return RT_EOK; }

static rt_size_t logmux_read(rt_device_t dev, rt_off_t pos, void *buffer, rt_size_t size)
{
    (void)dev; (void)pos; (void)buffer; (void)size;
    return 0;
}

/* 低优先级转发线程：攒够一片就往 CDC 写一片 */
static void usb_log_thread(void *arg)
{
    (void)arg;
    while (1) {
        /* 事件驱动：等"有新数据"，20ms 兜底超时用于状态检查 */
        if (s_log_sem) rt_sem_take(s_log_sem, rt_tick_from_millisecond(20));
        else           rt_thread_mdelay(20);

        if (!s_log_on || !s_usb_ready) { s_log_r = s_log_w; continue; }
        if (ota_started) { s_log_r = s_log_w; continue; } /* OTA 期间绝不插字节 */

        /* 一次醒来尽量把积压发完（最多连发 16 片 ≈ 8KB），
         * 避免高频日志时"每 30ms 只发一片"造成的持续落后。 */
        for (int burst = 0; burst < 16 && s_log_r != s_log_w; burst++) {
            uint16_t n = 0;
            while (s_log_r != s_log_w && n < USB_LOG_CHUNK) {
                s_log_tx[n++] = s_log_ring[s_log_r];
                s_log_r = (uint16_t)((s_log_r + 1u) % USB_LOG_RING_SZ);
            }
            usbd_ep_start_write(g_busid, CDC_IN_EP, s_log_tx, n);
            /* 等这一片发完再取下一片，避免覆盖 s_log_tx */
            uint32_t guard = 0;
            while (ep_tx_busy_flag && guard++ < 30) rt_thread_mdelay(1);
            if (ep_tx_busy_flag) {
                /* 端点迟迟发不出去 = 宿主没在读（页面关了/拔线了）。
                 * 自动关闭转发，避免线程空转 + 缓冲一直被写满。 */
                s_log_on = 0;
                s_log_r = s_log_w = 0;
                rt_kprintf("[LOG] USB log fwd auto OFF (host not reading)\n");
                break;
            }
            /* 溢出过就在两片之间补一行提示，让页面知道中间有丢失 */
            if (s_log_dropped && s_log_r == s_log_w) {
                static const char kDrop[] = "\n[... 日志过快，中间有部分丢失 ...]\n";
                s_log_dropped = 0;
                usbd_ep_start_write(g_busid, CDC_IN_EP, (const uint8_t *)kDrop, sizeof(kDrop) - 1);
                guard = 0;
                while (ep_tx_busy_flag && guard++ < 30) rt_thread_mdelay(1);
            }
        }
    }
}

/* 注册镜像设备并接管控制台。必须在 bt/日志大量输出之前调用。 */
void usb_log_init(void)
{
    if (s_log_dev) return;

    s_log_dev = (rt_device_t)rt_malloc(sizeof(struct rt_device));
    if (!s_log_dev) return;
    rt_memset(s_log_dev, 0, sizeof(struct rt_device));

    s_log_dev->type      = RT_Device_Class_Char;
    s_log_dev->init      = RT_NULL;
    s_log_dev->open      = logmux_open;
    s_log_dev->close     = logmux_close;
    s_log_dev->read      = logmux_read;
    s_log_dev->write     = logmux_write;
    s_log_dev->control   = RT_NULL;

    if (!s_log_sem) s_log_sem = rt_sem_create("usblog", 0, RT_IPC_FLAG_FIFO);

    rt_device_register(s_log_dev, "logmux", RT_DEVICE_FLAG_STREAM);

    /* ★★ 11-25 **不再开机接管控制台**（重要改动）。
     * 之前一上电就 rt_console_set_device("logmux")，导致此后每一行 rt_kprintf
     * 都改走设备框架的 UART 写（原来走 ROM 的轮询写）。蓝牙栈每秒几十行日志，
     * 整体时序被改变 —— 实测 USB 只收到 4 个 OUT 包就再无后续。
     * 现在改为**按需接管**：只有网页端真正打开日志时才切换，关闭后立刻切回 UART。
     * 平时行为与改动前完全一致（这也是最不容易引入回归的做法）。 */
    rt_device_t uart = rt_console_get_device();
    if (uart && uart->parent.name) {
        rt_strncpy(s_uart_name, uart->parent.name, sizeof(s_uart_name) - 1);
    }
    s_old_console = uart;

    rt_thread_t tid = rt_thread_create("logfwd", usb_log_thread, RT_NULL, 1024, 26, 10);
    if (tid) rt_thread_startup(tid);

    rt_kprintf("[LOG] USB log fwd ready (console NOT taken over yet), cmd=0x%02x\n", CONF_CMD_LOG);
}

/* 等待上一次 IN 传输结束，避免覆盖正在 DMA 的缓冲或端点状态机错乱 */
static void conf_in_write(const uint8_t *data, uint32_t len)
{
    /* 等待上一次 IN 传输结束，避免覆盖正在 DMA 的缓冲或端点状态机错乱 */
    while (ep_tx_busy_flag)
        rt_thread_mdelay(1);
    usbd_ep_start_write(g_busid, CDC_IN_EP, data, len);
}



/* 回包路由(09-03): USB → CDC IN 端点; BLE → 0xFF04 notify。
 * conf_tx_buf 由 conf_task 单线程串行使用, 不存在并发写。 */
static void conf_send_reply(const conf_pkt_t *pkt, const uint8_t *data, uint16_t len)
{
    if (pkt->src == CONF_SRC_BLE)
        ble_led_cfg_reply(pkt->conn_idx, data, len);
    else
        conf_in_write(data, len);
}

/* 状态回包: USB 保持历史 8B 帧协议(首字节=code); BLE 只发 1B, 干净且省空口。 */
static void conf_status_reply(const conf_pkt_t *pkt, uint8_t code)
{
    conf_tx_buf[0] = code;
    if (pkt->src == CONF_SRC_BLE)
        conf_send_reply(pkt, conf_tx_buf, 1);
    else
        conf_send_reply(pkt, conf_tx_buf, 8);
}

/* ★ 11-25 供 main.c 判断"主机是否还在用 USB"。
 * 记录**最近一次通信时刻**（tick），而不是布尔量：
 *   · 布尔量会被一次 DTR=0 误清零（Web Serial 打开端口时的控制线状态不可靠）
 *   · 时刻值可以表达"多久没说话了"，既能保持在线，也能在真拔线后超时关断 */
volatile rt_tick_t g_usb_last_rx_tick = 0;
/* ★ 11-25 "本轮生命周期内主机用过 USB" 的粘性标志：
 * 一旦置位，vbus 线程就**不再按 VBUS/超时关断 USB**。
 * 代价：拔线后控制器一直开着（几 mA）；收益：不供电但能通信的主机不会被误杀。
 * 反复踩坑后选择"宁可费电也不要断线"——这类主机本来就是长期插着用的。 */
volatile int g_usb_host_ever = 0;
/* ★ 11-25 诊断计数：设备到底"收没收到 OUT 包"与"包有没有进到 conf_task"。
 * out != conf ⇒ 中间环节(队列/回调分支)丢了；out 不涨 ⇒ OUT 端点真的没数据。 */
volatile uint32_t g_usb_out_cnt  = 0;

/* 供 main.c 的 USB 看门狗判断"现在能不能软复位"（OTA 期间绝对不能） */
int usb_ota_in_progress(void) { return ota_started ? 1 : 0; }
volatile uint32_t g_usb_conf_cnt = 0;

/* 11-25: INFO 里要拼事件历史，先声明（实现见下方 usb_hist 部分） */
const char *usb_hist_get(void);

static void conf_task_entry(void *param)
{
    conf_pkt_t pkt;
    while (1)
    {
        if (rt_mq_recv(conf_mq, &pkt, sizeof(pkt), RT_WAITING_FOREVER) == RT_EOK)
        {
            g_usb_conf_cnt++;
            g_usb_last_rx_tick = rt_tick_get();
            g_usb_host_ever = 1;

            uint32_t magic = *(uint32_t *)&pkt.buf[0];
            if (magic != CONF_MAGIC)
                continue;
            uint8_t cmd = pkt.buf[4];
            uint16_t data_len = *(uint16_t *)&pkt.buf[6];
            /* 08-27: 每槽独立键配置。slot 复用 buf[5](原恒 0): 0~2=槽1~3, 3=USB 独立槽,
             * 越界按槽1处理。READ/WRITE/RESET 均按指定槽操作, 上位机可改任意
             * 槽(运行时无需切槽/重启)。旧上位机(buf[5]=0)默认操作槽1, 兼容。 */
            uint8_t slot = pkt.buf[5];

            /* ★ 11-24 串口日志开关（0x07，payload 1 字节：1=开 0=关）
             * 放在安全模式守卫之前 —— 万一设备状态异常，日志正是排查手段。 */
            if (cmd == CONF_CMD_LOG && data_len >= 1)
            {
                /* 12-25: 安全模式跳过 usb_log_init()（不建 logmux/转发线程），
                 * 日志只走 UART 控制台；开日志命令直接拒绝，避免假装成功。 */
                if (g_boot_safe_mode) {
                    conf_status_reply(&pkt, 0x01);
                    continue;
                }
                uint8_t want = (pkt.buf[8] != 0) ? 1 : 0;
                if (want && !s_log_on) {
                    /* 打开时才接管控制台（rt_console_set_device 会 close 旧设备，需重开） */
                    if (s_uart_name[0]) {
                        rt_device_t old = rt_console_set_device("logmux");
                        if (old) {
                            s_old_console = old;
                            rt_device_open(s_old_console, RT_DEVICE_OFLAG_RDWR | RT_DEVICE_FLAG_STREAM);
                        }
                    }
                } else if (!want && s_log_on) {
                    /* 关闭时切回 UART，恢复原来的输出通道 */
                    if (s_uart_name[0]) rt_console_set_device(s_uart_name);
                }
                s_log_on = want;
                if (s_log_on) { s_log_w = s_log_r = 0; }   /* 从干净的起点开始 */
                rt_kprintf("[LOG] USB log fwd %s\n", s_log_on ? "ON" : "OFF");
                conf_status_reply(&pkt, 0x00);
                continue;
            }

            /* ★★ 11-23 安全模式：只放行 INFO 查询，其余配置命令一律拒绝。
             * 安全模式下 rgb_led_init()/LED 设备节点均未创建，上位机若下发
             * RGB 预览/按键配置，rgbapp 线程会 rt_device_control(NULL) →
             * 断言失败 + 该线程栈溢出（实测 SCB_CFSR_UFSR:0x10 STKOF）。
             * 升级只需要 INFO（读版本确认）和 OTA 数据帧（走 USB ISR，不经这里）。 */
            { extern volatile uint8_t g_boot_safe_mode;
              if (g_boot_safe_mode && cmd != CONF_CMD_INFO)
              {
                  rt_kprintf("[SAFE] conf cmd 0x%02x ignored (no peripherals)\n", cmd);
                  conf_status_reply(&pkt, 0x01);      /* 0x01 = 拒绝 */
                  continue;
              } }

            /* ★ 12-23: OTA 会话(USB 或 BLE)进行中拒绝会写 flash 的 CONF 命令,
             * 避免与 ota_flash_task 争用 flash(互相拉长单次阻塞); READ/INFO/LED/RGB/TP 照常放行。 */
            if (ota_started && (cmd == CONF_CMD_WRITE || cmd == CONF_CMD_RESET))
            {
                rt_kprintf("[OTA] conf cmd 0x%02x rejected (OTA active)\n", cmd);
                conf_status_reply(&pkt, 0x01);
                continue;
            }

            /* 设备级设置（0x08，整机唯一，不随蓝牙槽位）：
             *   payload 空       -> 仅读取
             *   payload 1 字节   -> 设置 USB 音频模式 0=关 1=开（持久化到独立 Flash 页）
             * 回包 8 字节：[0]=协议版本(1) [1]=能力/状态位 [2]=当前模式 [3]=结果(0 成功/1 非法/2 保存失败)
             * 旧上位机不认该命令 -> 无影响；新上位机对旧固件 -> 收不到合法回包后把开关置灰。 */
            if (cmd == CONF_CMD_DEV_SETTINGS)
            {
                uint8_t result = 0;
                if (data_len >= 1)
                {
                    uint8_t want = pkt.buf[8];
                    if (ota_started)
                    {
                        result = 1;   /* 12-23: OTA 进行中不写 flash(设置落盘), 直接报非法 */
                    }
                    else if (want > VK_USB_AUDIO_MODE_ON)
                    {
                        result = 1;
                    }
                    else
                    {
                        int r = vk_settings_set_usb_audio_mode(want);
                        if (r == 0)
                            vk_usb_audio_on_mode_changed(want);
                        else
                            result = 2;
                    }
                }
                memset(conf_tx_buf, 0, 8);
                conf_tx_buf[0] = 1;
                conf_tx_buf[1] = vk_usb_audio_get_caps();
                conf_tx_buf[2] = vk_settings_get_usb_audio_mode();
                conf_tx_buf[3] = result;
                conf_send_reply(&pkt, conf_tx_buf, 8);
                continue;
            }

            if (cmd == CONF_CMD_TP_GET)
            {
                uint8_t card = (data_len >= 1) ? pkt.buf[8] : 0xFF;
                if (card == 0xFF && pkt.src == CONF_SRC_BLE)
                {
                    /* ★ 2.0.0 基线起：card=0xFF 批量读全部 15 张卡独立 profile。
                     * 一次写请求 → 设备连续回 15 帧 176B notify（4 批变 1 次往返）。
                     * TX 窗口暂时不足时短等 2ms 重试，绝不静默丢帧；不增加任何定时广播，
                     * 只在主机主动读配置时突发发送，连接参数/功耗策略完全不变。
                     * 旧上位机不会发 0xFF；旧固件收到 0xFF 会立即回 1B 状态 0x01，
                     * 新上位机据此毫秒级回退到逐卡批量读取。 */
                    for (uint8_t c = 0; c < KEY_CONFIG_TP_CARD_NUM; ++c)
                    {
                        key_tp_profile_t prof;
                        key_config_tp_card_fill(slot, c, &prof);
                        int sent = 0;
                        for (int tries = 0; tries < 80 && !sent; ++tries)
                        {
                            sent = ble_led_cfg_reply(pkt.conn_idx, (const uint8_t *)&prof, sizeof(prof));
                            if (!sent)
                                rt_thread_mdelay(2);
                        }
                        if (!sent)
                            break;   /* 连接已断/窗口异常：放弃，主机超时后会回退逐卡读 */
                    }
                }
                else if (card >= KEY_CONFIG_TP_CARD_NUM)
                {
                    conf_status_reply(&pkt, 0x01);
                }
                else
                {
                    key_tp_profile_t prof;
                    key_config_tp_card_fill(slot, card, &prof);
                    memcpy(conf_tx_buf, &prof, sizeof(prof));
                    conf_send_reply(&pkt, conf_tx_buf, sizeof(prof));
                }
                continue;
            }
            else if (cmd == CONF_CMD_TP_SET)
            {
                uint8_t card = (data_len >= 1) ? pkt.buf[8] : 0xFF;
                if (card >= KEY_CONFIG_TP_CARD_NUM || data_len < (1 + sizeof(key_tp_profile_t)))
                {
                    conf_status_reply(&pkt, 0x01);
                }
                else
                {
                    key_tp_profile_t prof;
                    memcpy(&prof, &pkt.buf[9], sizeof(prof));   /* pkt.buf+9 非对齐, memcpy 安全 */
                    conf_status_reply(&pkt, key_config_tp_card_set(slot, card, &prof) == 0 ? 0x00 : 0x01);
                }
                continue;
            }

            if (cmd == CONF_CMD_AIR_CAL)
            {
                extern int air_mouse_cal_conf_cmd(uint8_t op, uint8_t *out, int out_len);
                uint8_t op = (data_len >= 1) ? pkt.buf[8] : 0;
                if (g_boot_safe_mode)
                {
                    conf_status_reply(&pkt, 0x01);
                    continue;
                }
                uint8_t st[8];
                memset(st, 0, sizeof(st));
                air_mouse_cal_conf_cmd(op, st, (int)sizeof(st));
                memcpy(conf_tx_buf, st, sizeof(st));
                conf_send_reply(&pkt, conf_tx_buf, sizeof(st));
                continue;
            }

            if (cmd == CONF_CMD_READ)
            {
                /* 12-21 v2: READ 仍只回旧兼容区前 512B (BLE 348B); 每卡独立 profile 走 0x09 单独读,
                 * 避免把 CONF_PKT_MAX/串口缓冲整体拉大到 1744B。 */
                key_config_storage_t *cfg = key_config_get_slot(slot);
                uint16_t rdlen = (pkt.src == CONF_SRC_BLE) ? 348u : 512u;
                memcpy(conf_tx_buf, cfg, rdlen);
                conf_send_reply(&pkt, conf_tx_buf, rdlen);
            }
            else if (cmd == CONF_CMD_WRITE && data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t)))
            {
                key_config_storage_t *cfg = key_config_get_slot(slot);
                /* 0=toggle 1=hold 2=tap_hold(短按/长按); 非法值忽略, 保留现值 */
                if (pkt.buf[8] <= AIR_MOUSE_MODE_TAP_HOLD)
                    cfg->air_mouse_mode = pkt.buf[8];
                cfg->air_mouse_speed = pkt.buf[9];
                memcpy(cfg->keys, pkt.buf + 10, KEY_CONFIG_NUM_KEYS * sizeof(key_config_t));
                /* 08-27: payload 尾部 2 字节 sleep_min(LE16)。旧上位机(payload=29B,
                 * 无此字段)写入时不覆盖当前值, 保持兼容。新格式 payload=31B。
                 * ⚠️ 用 memcpy 读(不能用 *(uint16_t*)&pkt.buf[37]: buf 在结构体 offset 4,
                 * +37=奇数地址, Cortex-M 非对齐访问可能读错值)。 */
                if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 2))
                {
                    uint16_t sm;
                    memcpy(&sm, pkt.buf + 10 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t), sizeof(sm));
                    if (sm == 0 || (sm >= KEY_CONFIG_SLEEP_MIN_DEFAULT && sm <= KEY_CONFIG_SLEEP_MIN_MAX))
                        cfg->sleep_min = sm;   /* 0=永不; 45~240 合法; 其余非法值忽略 */
                    else if (sm == 0xFFFF)
                        cfg->sleep_min = KEY_CONFIG_SLEEP_MIN_DEFAULT;
                }
                /* 09-01: 鼠标方向(1 字节)紧跟 sleep_min 之后, 即 buf[39]。
                 * payload 布局: [8]=mode [9]=speed [10..36]=keys(27B)
                 *               [37..38]=sleep_min(LE16) [39]=dir
                 * 旧上位机(payload=31B, 无 dir)写入时不覆盖当前值, 保持兼容。
                 * 新格式 payload=32B。dir 语义(09-01): 0=0° 1=90° 2=180° 3=270° 旋转。
                 * 非法值(>3)忽略, 不改配置。 */
                if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3))
                {
                    uint8_t dir = pkt.buf[10 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 2];
                    if (dir <= AIR_MOUSE_DIR_270)
                        cfg->air_mouse_dir = dir;   /* 0~3 合法; 其余忽略 */
                }
                /* 09-03: 摇一摇三字段, 紧跟 dir 之后。
                 * ⚠️ payload 是【紧凑布局、无 padding】, 偏移与结构体内存布局【不同】:
                 *    结构体(READ 回包): dir@38 en@39 sens@40 key@41..49 (keys[3]后有1B padding)
                 *    payload (WRITE)  : dir@31 en@32 sens@33 key@34..42 (紧凑, 无 padding)
                 *    buf 索引 = payload 索引 + 8 → buf[39]=dir buf[40]=en buf[41]=sens
                 *                                  buf[42..50]=key
                 *    新格式 payload 长度 = 43。旧上位机(payload=32B, 无摇一摇字段)
                 *    写入时不覆盖当前值, 保持兼容。
                 * ⚠️ 三个字段都做合法性校验, 非法值一律【忽略】(保留现有值)而不是
                 *    写入后靠 getter 兜底 —— 上位机改造期间可能短暂发来 0xFF,
                 *    写入即污染 flash, 而 getter 兜底只在内存里兜, 重启后仍读到脏值。 */
                if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11))
                {
                    uint8_t  en   = pkt.buf[10 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3];
                    uint8_t  sens = pkt.buf[10 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 4];
                    uint8_t *kp   = &pkt.buf[10 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 5];
                    if (en == KEY_CONFIG_SHAKE_OFF || en == KEY_CONFIG_SHAKE_ON)
                        cfg->shake_enabled = en;
                    if (sens <= SHAKE_SENS_STRONG)
                        cfg->shake_sens = sens;
                    /* 快捷键: action_type 只认 NONE/键盘/多媒体。鼠标动作本功能
                     * 不支持(摇一摇发单击意义不大), 0xFF 等脏值整块忽略。 */
                    if (kp[0] == KEY_ACTION_NONE || kp[0] == KEY_ACTION_KEYBOARD ||
                        kp[0] == KEY_ACTION_MULTIMEDIA)
                    {
                        memcpy(&cfg->shake_key, kp, sizeof(key_config_t));
                    }
                }
                /* 09-05: L2/L3 侧键快捷键 —— 尾部追加块(payload 紧凑布局):
                 *   buf[51..59]=L2  buf[60..68]=L3 (payload[43..51]/[52..60], 索引+8)
                 * 偏移 = 10 + 27(keys) + 2(sleep) + 1(dir) + 1(en) + 1(sens) + 9(shake_key)。
                 * 新 payload 长度 = 61。旧上位机(43B)不带此块 -> 不进入分支, L2/L3
                 * 保持现值(与摇一摇字段的兼容策略一致, 双向安全)。
                 * 校验(逐键独立, 与 shake_key 同策略): action_type 合法且 MOUSE 时
                 * keycode ∈{1,2,4} 才落盘; 非法值整键忽略(保留现值, 绝不污染 flash)。 */
                if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 18))
                {
                    uint8_t *l2 = &pkt.buf[10 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11];
                    uint8_t *l3 = l2 + sizeof(key_config_t);
                    key_config_t lk;
                    memcpy(&lk, l2, sizeof(lk));
                    if (key_config_lkey_valid(&lk))
                        memcpy(&cfg->l2_key, &lk, sizeof(lk));
                    memcpy(&lk, l3, sizeof(lk));
                    if (key_config_lkey_valid(&lk))
                        memcpy(&cfg->l3_key, &lk, sizeof(lk));
                }
                /* 09-05: KEY L1 —— 追加在 L2/L3 之后: buf[69..77] (payload[61..69])。
                 * 新 payload 长度 = 70。合法动作比 L2/L3 多一个 AIRMOUSE(默认)。 */
                if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 27))
                {
                    uint8_t *l1 = &pkt.buf[10 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 18];
                    key_config_t lk;
                    memcpy(&lk, l1, sizeof(lk));
                    if (key_config_l1key_valid(&lk))
                        memcpy(&cfg->l1_key, &lk, sizeof(lk));
                }
                /* 09-05: EC 编码器三手势 —— 追加在 L1 之后:
                 *   buf[78..86]=ec_cw  buf[87..95]=ec_press  buf[96..104]=ec_ccw
                 * 新 payload 长度 = 97。MOUSE 伪键码: 旋转键 0x05/0x06=滚轮上/下,
                 * 按下键仅 1/2/4(滚轮无意义, key_config_eckey_valid 拒绝)。 */
                if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 27 + 27))
                {
                    uint8_t *ec = &pkt.buf[10 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 27];
                    key_config_t lk;
                    memcpy(&lk, ec, sizeof(lk));
                    if (key_config_eckey_valid(&lk, 1))
                        memcpy(&cfg->ec_cw_key, &lk, sizeof(lk));
                    memcpy(&lk, ec + sizeof(key_config_t), sizeof(lk));
                    if (key_config_eckey_valid(&lk, 0))
                        memcpy(&cfg->ec_press_key, &lk, sizeof(lk));
                    memcpy(&lk, ec + 2 * sizeof(key_config_t), sizeof(lk));
                    if (key_config_eckey_valid(&lk, 1))
                        memcpy(&cfg->ec_ccw_key, &lk, sizeof(lk));
                }
                /* 09-05: C 键三手势(双击/长按) —— 追加在 EC 之后, 每键两块共 6 块:
                 *   buf[105..113]=c1_dbl  buf[114..122]=c1_lng
                 *   buf[123..131]=c2_dbl  buf[132..140]=c2_lng
                 *   buf[141..149]=c3_dbl  buf[150..158]=c3_lng
                 * 偏移基准 = 10+27(keys)+2(sleep)+1(dir)+1(en)+1(sens)+9(shake_key)
                 *            +9(L2)+9(L3)+9(L1)+27(EC) = buf[105]。
                 * 新 payload 长度 = 151。旧上位机(97B)不带此块 -> 不进入分支,
                 * 双击/长按保持现值(双向兼容, 与 L/EC 块策略一致)。
                 * 校验(逐键独立): key_config_ckey_valid(NONE/键盘/多媒体 + MOUSE
                 * 键码 1..6); 非法值整键忽略(保留现值, 绝不污染 flash)。
                 * 09-07: C 键显式模式 + 手势"单击"独立块追加其后 —— 紧凑 payload
                 * 与结构体相差 7B(结构体 keys[3] 后有 1B padding), 故:
                 *   payload[151..152]=reserved_tail@158..159 占位(设备忽略)
                 *   payload[153..155]=c1..c3_mode(buf[161..163], 结构体 @160..162)
                 *   payload[156]=reserved_mode_pad@163 占位(设备忽略)
                 *   payload[157..165]=c1_tap(buf[165..173], 结构体 @164..172)
                 *   payload[166..174]=c2_tap  payload[175..183]=c3_tap
                 * 新 payload 长度 = 184。旧上位机(151B/156B)不带后续块 -> 不进入
                 * 对应分支, 手势/模式/单击块保持现值(双向兼容)。 */
                if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 27 + 27 + 54))
                {
                    uint8_t *cg = &pkt.buf[10 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 27 + 27];
                    key_config_t lk;
                    memcpy(&lk, cg, sizeof(lk));
                    if (key_config_ckey_valid(&lk))
                        memcpy(&cfg->c1_dbl_key, &lk, sizeof(lk));
                    memcpy(&lk, cg + 1 * sizeof(key_config_t), sizeof(lk));
                    if (key_config_ckey_valid(&lk))
                        memcpy(&cfg->c1_lng_key, &lk, sizeof(lk));
                    memcpy(&lk, cg + 2 * sizeof(key_config_t), sizeof(lk));
                    if (key_config_ckey_valid(&lk))
                        memcpy(&cfg->c2_dbl_key, &lk, sizeof(lk));
                    memcpy(&lk, cg + 3 * sizeof(key_config_t), sizeof(lk));
                    if (key_config_ckey_valid(&lk))
                        memcpy(&cfg->c2_lng_key, &lk, sizeof(lk));
                    memcpy(&lk, cg + 4 * sizeof(key_config_t), sizeof(lk));
                    if (key_config_ckey_valid(&lk))
                        memcpy(&cfg->c3_dbl_key, &lk, sizeof(lk));
                    memcpy(&lk, cg + 5 * sizeof(key_config_t), sizeof(lk));
                    if (key_config_ckey_valid(&lk))
                        memcpy(&cfg->c3_lng_key, &lk, sizeof(lk));
                    /* 09-07: 显式模式 —— buf[161..163](cg 后 2B 占位 reserved_tail) */
                    if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 27 + 27 + 54 + 5))
                    {
                        uint8_t *cm = &pkt.buf[10 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t)
                                               + 3 + 11 + 27 + 27 + 54 + 2];
                        uint8_t v = cm[0];
                        if (v == 0 || v == 1)
                            cfg->c1_mode = v;
                        v = cm[1];
                        if (v == 0 || v == 1)
                            cfg->c2_mode = v;
                        v = cm[2];
                        if (v == 0 || v == 1)
                            cfg->c3_mode = v;
                    }
                    /* 09-07: 手势"单击"独立块 —— buf[165..191](cg 后 2B reserved_tail
                     * + 3B 模式 + 1B padding @164 占位, 即 buf[164])。 */
                    if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 27 + 27 + 54 + 5 + 1 + 27))
                    {
                        uint8_t *ct = &pkt.buf[10 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t)
                                               + 3 + 11 + 27 + 27 + 54 + 2 + 3 + 1];
                        memcpy(&lk, ct, sizeof(lk));
                        if (key_config_ckey_valid(&lk))
                            memcpy(&cfg->c1_tap_key, &lk, sizeof(lk));
                        memcpy(&lk, ct + 1 * sizeof(key_config_t), sizeof(lk));
                        if (key_config_ckey_valid(&lk))
                            memcpy(&cfg->c2_tap_key, &lk, sizeof(lk));
                        memcpy(&lk, ct + 2 * sizeof(key_config_t), sizeof(lk));
                        if (key_config_ckey_valid(&lk))
                            memcpy(&cfg->c3_tap_key, &lk, sizeof(lk));
                    }
                    /* 09-07: L1/L2/L3 模式 + 三手势 —— 全在旧 192B 写界之外
                     * (结构体 @192..275, 见 key_config.h; buf = 结构体偏移 + 1):
                     *   buf[193..195]=l1..l3_mode  buf[196..249]=l1_dbl..l3_lng(6x9B,
                     *   排列 l1_dbl@196 l1_lng@205 l2_dbl@214 l2_lng@223
                     *          l3_dbl@232 l3_lng@241)  buf[250..276]=l1_tap..l3_tap
                     *   (l1_tap@250 l2_tap@259 l3_tap@268)
                     * 紧凑 payload(设备按 data_len 阈值判定, 见 worker):
                     *   payload[184]=@191 pad 占位(忽略) [185..187]=模式
                     *   [188..241]=dbl/lng [242..268]=tap —— payload 总长 269。
                     * 校验(逐块独立): L1(idx0)手势允许 AIRMOUSE, L2/L3 不允许;
                     * 非法整块忽略(保留现值, 绝不污染 flash)。 */
                    if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 27 + 27 + 54 + 5 + 1 + 27 + 4))
                    {
                        uint8_t *lm = &pkt.buf[10 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t)
                                               + 3 + 11 + 27 + 27 + 54 + 2 + 3 + 1 + 27 + 1];
                        uint8_t v = lm[0];
                        if (v == 0 || v == 1)
                            cfg->l1_mode = v;
                        v = lm[1];
                        if (v == 0 || v == 1)
                            cfg->l2_mode = v;
                        v = lm[2];
                        if (v == 0 || v == 1)
                            cfg->l3_mode = v;
                        if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 27 + 27 + 54 + 5 + 1 + 27 + 4 + 54))
                        {
                            uint8_t *lb = lm + 3;   /* buf[196]: l1_dbl..l3_lng 六块 */
                            key_config_t *dst[6] = {
                                &cfg->l1_dbl_key, &cfg->l1_lng_key,
                                &cfg->l2_dbl_key, &cfg->l2_lng_key,
                                &cfg->l3_dbl_key, &cfg->l3_lng_key,
                            };
                            for (int i = 0; i < 6; i++)
                            {
                                memcpy(&lk, lb + i * sizeof(key_config_t), sizeof(lk));
                                if (key_config_lgesture_valid(&lk, 1))   /* 12-21: L1/L2/L3 手势均允许 */
                                    memcpy(dst[i], &lk, sizeof(lk));
                            }
                            if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 27 + 27 + 54 + 5 + 1 + 27 + 4 + 54 + 27))
                            {
                                uint8_t *lt = lb + 6 * sizeof(key_config_t);   /* buf[250]: tap 三块 */
                                memcpy(&lk, lt, sizeof(lk));
                                if (key_config_lgesture_valid(&lk, 1))
                                    memcpy(&cfg->l1_tap_key, &lk, sizeof(lk));
                                memcpy(&lk, lt + 1 * sizeof(key_config_t), sizeof(lk));
                                if (key_config_lgesture_valid(&lk, 1))
                                    memcpy(&cfg->l2_tap_key, &lk, sizeof(lk));
                                memcpy(&lk, lt + 2 * sizeof(key_config_t), sizeof(lk));
                                if (key_config_lgesture_valid(&lk, 1))
                                    memcpy(&cfg->l3_tap_key, &lk, sizeof(lk));
                            }
                        }
                        /* 09-07: EC 按下【模式 + 三手势】—— 全在旧 276B 写界之外
                         * (结构体 @276..303, 见 key_config.h; buf = 结构体偏移 + 1):
                         *   buf[277]=ec_press_mode  buf[278..286]=ec_press_dbl
                         *   buf[287..295]=ec_press_lng  buf[296..304]=ec_press_tap
                         * 紧凑 payload(设备按 data_len 阈值判定, 见 worker):
                         *   payload[269]=模式 payload[270..296]=dbl/lng/tap(3x9B)
                         *   —— payload 总长 269 -> 297(帧 305B)。
                         * 校验(逐块独立): 同 EC 常规键(key_config_ecpressgesture_valid
                         *   = eckey_valid: NONE/键盘/多媒体/MOUSE 键码 1..6 + AIRMOUSE);
                         * 非法整块忽略(保留现值, 绝不污染 flash)。 */
                        if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 27 + 27 + 54 + 5 + 1 + 27 + 4 + 54 + 27 + 1))
                        {
                            uint8_t *em = cg + 172;   /* cg=buf[105](结构体@104) -> em=buf[277](结构体@276) */
                            uint8_t v = em[0];
                            if (v == 0 || v == 1)
                                cfg->ec_press_mode = v;
                            if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 27 + 27 + 54 + 5 + 1 + 27 + 4 + 54 + 27 + 1 + 27))
                            {
                                uint8_t *eb = em + 1;   /* buf[278]: dbl/lng/tap 三块 */
                                memcpy(&lk, eb, sizeof(lk));
                                if (key_config_ecpressgesture_valid(&lk))
                                    memcpy(&cfg->ec_press_dbl_key, &lk, sizeof(lk));
                                memcpy(&lk, eb + 1 * sizeof(key_config_t), sizeof(lk));
                                if (key_config_ecpressgesture_valid(&lk))
                                    memcpy(&cfg->ec_press_lng_key, &lk, sizeof(lk));
                                memcpy(&lk, eb + 2 * sizeof(key_config_t), sizeof(lk));
                                if (key_config_ecpressgesture_valid(&lk))
                                    memcpy(&cfg->ec_press_tap_key, &lk, sizeof(lk));
                            }
                            /* 10-05: EC 按压滚动上/下 —— 全在旧 304B 写界之外
                             * (结构体 @304..321, 见 key_config.h; buf = 结构体偏移 + 1):
                             *   buf[305..313]=ec_cw_press  buf[314..322]=ec_ccw_press
                             * 紧凑 payload(设备按 data_len 阈值判定, 见 worker):
                             *   payload[297..305]=ec_cw_press [306..314]=ec_ccw_press
                             *   —— payload 总长 297 -> 315(帧 8+315=323B)。
                             * 校验(逐块独立): 同 EC 旋转键(key_config_eckey_valid
                             *   rotation=1: NONE/键盘/多媒体/MOUSE 键码 1..6 + AIRMOUSE);
                             * 非法整块忽略(保留现值, 绝不污染 flash)。
                             * ⚠️ 旧上位机(payload<=297B)不带此块 -> 不进入分支,
                             *   按压滚动保持现值(双向兼容)。 */
                            if (data_len >= (2 + KEY_CONFIG_NUM_KEYS * sizeof(key_config_t) + 3 + 11 + 27 + 27 + 54 + 5 + 1 + 27 + 4 + 54 + 27 + 1 + 27 + 18))
                            {
                                /* ec_press_dbl/lng/tap 之后紧接两块:
                                 * em=buf[277](结构体@276) -> +1(模式) +3*9(手势) = buf[305] */
                                uint8_t *es = em + 1 + 3 * sizeof(key_config_t);   /* buf[305] = 结构体 @304 */
                                memcpy(&lk, es, sizeof(lk));
                                if (key_config_eckey_valid(&lk, 1))
                                    memcpy(&cfg->ec_cw_press_key, &lk, sizeof(lk));
                                memcpy(&lk, es + sizeof(key_config_t), sizeof(lk));
                                if (key_config_eckey_valid(&lk, 1))
                                    memcpy(&cfg->ec_ccw_press_key, &lk, sizeof(lk));
                            }
                        }
                    }
                }
                /* ★ 11-24: HID 通道（每槽）—— 紧凑 payload 第 316 字节
                 * （payload[315]，紧跟 EC 按压滚动的 [297..314]）。
                 * 旧上位机不带这个字节 ⇒ 不进入本分支，保持 flash 现值。
                 * 只接受 0/1，其它值一律忽略（绝不把 0xFF 写进去）。 */
                if (data_len >= 316)
                {
                    uint8_t t = pkt.buf[8 + 315];
                    if (t <= KEY_CONFIG_HID_CLASSIC)
                        cfg->hid_transport = t;
                }

                /* ★ 11-24: 蓝牙开关（每槽）—— 紧凑 payload 第 317 字节。
                 * bit0=经典 bit1=BLE，只接受 0~3（0xFF 一律忽略）。 */
                if (data_len >= 317)
                {
                    uint8_t f = pkt.buf[8 + 316];
                    if (f <= KEY_CONFIG_BT_ALL)
                        cfg->bt_en_flags = f;
                }

                /* ★ 12-19: 触摸板模拟参数（每槽）—— 紧凑 payload[317..328]，共 12B；
                 * 紧跟蓝牙开关(payload[316])之后，payload 总长 317 -> 329(帧 8+329=337B)。
                 * buf = payload + 8：buf[325]=enabled buf[326]=travel buf[327]=start
                 *   buf[328]=step buf[329..330]=duration(LE16) buf[331..332]=tap(LE16)
                 *   buf[333..334]=cooldown(LE16) buf[335..336]=hold(LE16)
                 * 结构体内存布局(READ)见 key_config.h tp_* @332..347（READ 含 padding,
                 * WRITE 是紧凑布局, 两者偏移不同, 勿混用）。
                 * 旧上位机(payload<=317B)不带此块 -> 不进入本分支, 保持现值(双向兼容)。
                 * 校验策略同前面各块: 逐项范围校验, 越界一律【忽略】(保留现值), 绝不把
                 * 0xFF 写进 flash; 旧槽页的 0xFF 则由 key_config.c 加载兜底 + getter 再兜。 */
                if (data_len >= 329)
                {
                    uint8_t *tp = &pkt.buf[8 + 317];
                    uint8_t  v8;
                    uint16_t v16;

                    v8 = tp[0];   /* enabled */
                    if (v8 == KEY_CONFIG_TP_OFF || v8 == KEY_CONFIG_TP_ON)
                        cfg->tp_enabled = v8;
                    v8 = tp[1];   /* travel_pct */
                    if (v8 >= KEY_CONFIG_TP_TRAVEL_PCT_MIN && v8 <= KEY_CONFIG_TP_TRAVEL_PCT_MAX)
                        cfg->tp_travel_pct = v8;
                    v8 = tp[2];   /* start_pct */
                    if (v8 >= KEY_CONFIG_TP_START_PCT_MIN && v8 <= KEY_CONFIG_TP_START_PCT_MAX)
                        cfg->tp_start_pct = v8;
                    v8 = tp[3];   /* step_ms */
                    if (v8 >= KEY_CONFIG_TP_STEP_MS_MIN && v8 <= KEY_CONFIG_TP_STEP_MS_MAX)
                        cfg->tp_step_ms = v8;
                    memcpy(&v16, tp + 4, 2);   /* duration_ms */
                    if (v16 >= KEY_CONFIG_TP_DURATION_MS_MIN && v16 <= KEY_CONFIG_TP_DURATION_MS_MAX)
                        cfg->tp_duration_ms = v16;
                    memcpy(&v16, tp + 6, 2);   /* tap_ms */
                    if (v16 >= KEY_CONFIG_TP_TAP_MS_MIN && v16 <= KEY_CONFIG_TP_TAP_MS_MAX)
                        cfg->tp_tap_ms = v16;
                    memcpy(&v16, tp + 8, 2);   /* cooldown_ms */
                    if (v16 <= KEY_CONFIG_TP_COOLDOWN_MS_MAX)
                        cfg->tp_cooldown_ms = v16;
                    memcpy(&v16, tp + 10, 2);  /* hold_ms */
                    if (v16 <= KEY_CONFIG_TP_HOLD_MS_MAX)
                        cfg->tp_hold_ms = v16;
                    /* 12-19: HID 模式(payload[329], 结构体 @344 原 reserved_tp_pad[0]):
                     * 0=键鼠模式 1=触摸板模式; 只接受 0/1, 其它忽略保持现值。
                     * 旧上位机 payload<=329B 不带 -> 保持现值(双向兼容)。 */
                    if (data_len >= 330)
                    {
                        v8 = tp[12];
                        if (v8 == KEY_CONFIG_HID_MODE_KM || v8 == KEY_CONFIG_HID_MODE_TP)
                            cfg->hid_mode = v8;
                    }
                }

                /* ★ 12-21: 触摸板自定义轨迹 —— 紧凑 payload[330..493] 共 164B:
                 *   [330]=count [331]=interval_ms [332..333]=占位
                 *   [334..493]=40 点 × (x,y) uint16 LE (160B)
                 * 旧上位机(payload<=330B)不带 -> 保持现值, 不污染 flash。 */
                if (data_len >= 494)
                {
                    const uint8_t *cp = &pkt.buf[8 + 330];
                    uint8_t cnt = cp[0];
                    uint8_t iv  = cp[1];
                    if (cnt <= KEY_CONFIG_TP_CUSTOM_MAX)
                        cfg->tp_custom_count = cnt;
                    if (iv >= KEY_CONFIG_TP_CUSTOM_INTERVAL_MIN && iv <= KEY_CONFIG_TP_CUSTOM_INTERVAL_MAX)
                        cfg->tp_custom_interval_ms = iv;
                    memcpy(cfg->tp_custom_pts, cp + 4, KEY_CONFIG_TP_CUSTOM_MAX * 2 * sizeof(uint16_t));
                    rt_kprintf("[KEYCONFIG] tp custom count=%u iv=%ums\n",
                               (unsigned)cfg->tp_custom_count, (unsigned)cfg->tp_custom_interval_ms);
                }

                /* 11-25 诊断：确认 WRITE 真的解析到了尾部两个字节
                 * （payload 长度不足/固件版本旧 时这里不会出现预期值）；
                 * 12-19 追加打印触摸板参数与 HID 模式, 便于确认上位机是否下发到 330B。 */
                rt_kprintf("[KEYCONFIG] write slot%d len=%u -> hid=%d bt=%d mode=%d tp=%d/%d/%d/%d/%u/%u/%u/%u\n",
                           slot + 1, (unsigned)data_len,
                           (int)cfg->hid_transport, (int)cfg->bt_en_flags,
                           (int)cfg->hid_mode,
                           (int)cfg->tp_enabled, (int)cfg->tp_travel_pct, (int)cfg->tp_start_pct,
                           (int)cfg->tp_step_ms, (unsigned)cfg->tp_duration_ms,
                           (unsigned)cfg->tp_tap_ms, (unsigned)cfg->tp_cooldown_ms,
                           (unsigned)cfg->tp_hold_ms);

                key_config_save_slot(slot);
                rgb_req_t req = { .type = 1 };
                rt_mq_send(rgb_mq, &req, sizeof(req));
                conf_status_reply(&pkt, 0x00);
            }
            else if (cmd == CONF_CMD_RESET)
            {
                key_config_reset_slot(slot);
                key_config_save_slot(slot);
                rgb_req_t req = { .type = 1 };
                rt_mq_send(rgb_mq, &req, sizeof(req));
                conf_status_reply(&pkt, 0x00);
            }
            else if (cmd == CONF_CMD_RGB_APPLY && data_len >= 6)
            {
                uint8_t idx = pkt.buf[8];
                uint8_t en  = pkt.buf[9];
                uint8_t r   = pkt.buf[10];
                uint8_t g   = pkt.buf[11];
                uint8_t b   = pkt.buf[12];
                uint8_t bri = pkt.buf[13];
                /* 10-04: 固件回包从 1 字节改 **2 字节** [0]=0x00 已受理
                 * [1]=实际生效的 bri。让上位机能区分"命令被接受"与"被丢弃"，
                 * 否则永远显示成功、问题完全不可见。 */
                if (idx < KEY_CONFIG_NUM_KEYS)
                {
                    uint8_t eff_bri = rgb_led_cap_brightness(bri);
                    rgb_req_t req = { .type = 0, .idx = idx, .en = en,
                                      .r = r, .g = g, .b = b, .bri = bri };
                    (void)rt_mq_send(rgb_mq, &req, sizeof(req));
                    conf_tx_buf[0] = 0x00;
                    conf_tx_buf[1] = eff_bri;
                    conf_send_reply(&pkt, conf_tx_buf, 2);
                }
                else
                {
                    conf_status_reply(&pkt, 0x01);   /* idx 非法 -> 明确报错 */
                }
            }
            else if (cmd == CONF_CMD_RGB_CLEAR_ALL)
            {
                /* ★ 12-19: 三颗按键灯一帧全灭（"全部熄灭"专用）。
                 * 原来上位机要发 3 条 RGB_APPLY(各占一个 40ms tick) + 3 帧 PWM，
                 * BLE 通道上肉眼可见慢半拍；这里一条命令 → 一帧全 0 同时灭三颗。 */
                rgb_req_t req = { .type = 2 };
                (void)rt_mq_send(rgb_mq, &req, sizeof(req));
                conf_status_reply(&pkt, 0x00);
            }
            else if (cmd == CONF_CMD_LED && data_len >= 1)
            {
                ble_led_set_state(pkt.buf[8]);
                conf_status_reply(&pkt, 0x00);
            }
            else if (cmd == CONF_CMD_INFO)
            {
                /* 回包格式: "VibeKey-F3|<版本>|<电量>|<槽位>\n"
                 * 电量: 0~100 为真实百分比；未就绪(开机首读前)返回 255 哨兵，上位机按"未知"处理。
                 * 槽位: 1~3 为当前激活的蓝牙槽位，4 为 USB 独立槽（USB 麦克风模式）；
                 * 方便上位机首次连接时自动同步显示。
                 * (09-03 BLE 通道也靠它拿真实槽位 —— ble_config_worker 先 INFO 再按槽读写) */
                int bat = app_battery_valid() ? (int)app_get_battery_percent() : 255;
                /* ★ 11-25 双重校验：app_battery_valid() 在电量驱动还没跑完第一轮时会
                 * 误报"有效"，此时 percent 就是 255(未初始化) —— 实测日志
                 * "VibeKey-F3|1.3.6|255|1"，5 秒后才变 100。
                 * 越界一律回哨兵 255，两端(上位机 PortDetector / 网页 parseInfo)
                 * 都已把非 0~100 当"未知"，不会再显示 255%。 */
                if (bat < 0 || bat > 100) bat = 255;
                /* 12-21: 1~3=当前蓝牙槽, 4=USB 独立槽(设备处于 USB 麦克风模式时) */
                int slot = (vk_settings_get_usb_audio_mode() == VK_USB_AUDIO_MODE_ON)
                               ? (KEY_CONFIG_SLOT_USB + 1)
                               : (int)bt_multi_get_slot();
                /* ★ 11-25 尾部追加 USB 诊断计数（第 5 个字段）。
                 * 客户端按 '|' 分段取前 4 段，多出的字段天然被忽略，不破坏兼容。
                 * 用途：USB 假死时改用 **BLE 通道**读 INFO，就能看到 out/conf 停在哪 ——
                 * 这是唯一能在"USB 已经不能通信"之后仍拿到证据的途径。
                 * out = OUT 端点收到的包数；conf = 真正进到 conf_task 的包数。 */
                extern volatile uint32_t g_usb_out_cnt, g_usb_conf_cnt;
                extern volatile uint32_t g_usb_ev_reset, g_usb_ev_susp, g_usb_ev_resm,
                                        g_usb_ev_conf, g_usb_ev_err;
                /* ★ 11-25 一次性格式化（原来分两步拼接，第二步 rt_snprintf 截断时
                 * 返回值是"本应写入的长度"，导致 info_len 多 1 字节 —— 实测上位机
                 * 每次都多收到一个 0x00 尾字节）。 */
                int info_len = rt_snprintf((char *)conf_tx_buf, sizeof(conf_tx_buf),
                                           "%s|%s|%d|%d|out=%u,conf=%u|R%u,S%u,W%u,C%u,E%u|H=%s\n",
                                           VIBEKEY_MODEL, VIBEKEY_FW_VERSION, bat, slot,
                                           (unsigned)g_usb_out_cnt, (unsigned)g_usb_conf_cnt,
                                           (unsigned)g_usb_ev_reset, (unsigned)g_usb_ev_susp,
                                           (unsigned)g_usb_ev_resm, (unsigned)g_usb_ev_conf,
                                           (unsigned)g_usb_ev_err,
                                           usb_hist_get());
                if (info_len > (int)sizeof(conf_tx_buf) - 1)
                    info_len = (int)sizeof(conf_tx_buf) - 1;   /* 截断保护 */
                conf_send_reply(&pkt, conf_tx_buf, (uint16_t)info_len);
            }
        }
    }
}

/* 09-03 (BLE 改建键配置): BLE GATT 0xFF03 回调(协议栈线程)收到命令帧后调用,
 * 拷贝投进 conf_mq —— 与 USB ISR 投递同构, 保证 flash 写/回包都发生在
 * conf_task 线程上下文。命令格式与 USB 线上完全一致(magic+cmd+slot+len+payload),
 * conf_task 无需区分来源即可解析; 仅回包按 src 路由。 */
int conf_ble_submit(uint8_t conn_idx, const uint8_t *buf, uint16_t len)
{
    if (buf == NULL || len < 8 || len > CONF_PKT_MAX)
        return -1;
    if (conf_mq == NULL)   /* USB 模块未初始化(理论上开机即建, 防御) */
        return -1;
    conf_pkt_t pkt;
    pkt.len = len;
    pkt.src = CONF_SRC_BLE;
    pkt.conn_idx = conn_idx;
    memcpy(pkt.buf, buf, len);
    /* rt_mq_send 满时阻塞 —— 队列深 4、命令低频(BLE 改建键配置为人手操作),
     * 且调用方是线程上下文(非 ISR), 阻塞可接受; 极端情况由上层超时兜底。 */
    if (rt_mq_send(conf_mq, &pkt, sizeof(pkt)) != RT_EOK)
    {
        rt_kprintf("[CONF] BLE submit failed (len=%u)\n", len);
        return -1;
    }
    return 0;
}

static void rgb_apply_task(void *param)
{
    rgb_req_t req;
    while (1)
    {
        if (rt_mq_recv(rgb_mq, &req, sizeof(req), RT_WAITING_FOREVER) == RT_EOK)
        {
            if (req.type == 0)
            {
                if (req.idx < KEY_CONFIG_NUM_KEYS)
                {
                    /* ★ C1/C2/C3 亮度硬上限 15%（10-04 产品要求，硬件主动降低）。
                     * 钳的是**亮度参数 bri**，不是下面的颜色值 ——
                     * 因为 rgb_led_show() 收到的是"已缩放"的输出，若在那儿再压一次
                     * 就成双重降幅（bri=15 → 38 → 6 ≈ 2.4%，肉眼全黑，10-04 实测踩过）。
                     * 上位机即使传 100，也会在此被压到 15，软件层绕不过。
                     * ⚠️ 只作用于 C1/C2/C3；状态灯走 ble_led_service→rgb_led_set_color，不经此处。 */
                    uint8_t bri = rgb_led_cap_brightness(req.bri);
                    uint32_t rr = ((uint32_t)req.r * bri) / 100;
                    uint32_t gg = ((uint32_t)req.g * bri) / 100;
                    uint32_t bb = ((uint32_t)req.b * bri) / 100;
                    /* ★ 12-19: 手动预览占用该像素 15s：期间 bt_slot 槽位指示闪烁
                     * (300ms 青/黑，只写当前激活槽那颗，槽3=C3) 不再覆盖刚点的颜色。
                     * 这是"手动测试点 C3 有时不亮/自己灭"的根因修复。 */
                    { extern void bt_multi_preview_hold(uint8_t idx);
                      bt_multi_preview_hold(req.idx); }
                    /* 12-25: 上位机点亮 = 接管该像素，物理按键/槽位闪烁不再覆盖；
                     * 只有上位机后续下发熄灭才释放。en=0 或颜色全黑都按熄灭处理。 */
                    if (req.en) {
                        uint32_t color = (rr << 16) | (gg << 8) | bb;
                        if (color != 0) rgb_led_host_show(req.idx, color);
                        else            rgb_led_host_off(req.idx);
                    } else {
                        rgb_led_host_off(req.idx);
                    }
                }
            }
            else if (req.type == 2)
            {
                /* 三颗同帧全灭：先占住三个像素(15s)防止槽位指示闪烁立刻又把当前槽
                 * 那颗写亮，再一帧发全 0 —— 三颗严格同一时刻熄灭。 */
                extern void bt_multi_preview_hold(uint8_t idx);
                bt_multi_preview_hold(0);
                bt_multi_preview_hold(1);
                bt_multi_preview_hold(2);
                rgb_led_clear_all();
            }
            else
            {
                key_config_apply_rgb();
            }
        }
    }
}

uint8_t ota_check_complete(void) { return ota_complete; }

static void q_write(const uint8_t *data, uint32_t len)
{
    /* 溢出保护: 环形队列满时不再覆盖未读数据(q_tail 之后), 多余字节直接丢弃。
     * 丢弃会导致固件流损坏(CRC/型号校验失败、安全 ABORT 防变砖), 但绝不发生
     * "静默覆盖" 使旧字节被新字节替换却总长不变 —— 那种错位最难排查。
     * 正常路径靠下方临界区 + bulk_out 流控 + USB 背压, 这里只是最后一道闸。 */
    /* ★ 12-20 用关中断做互斥，不能用 rt_enter_critical():
     * rt_enter_critical() 只锁调度器、立刻又把 PRIMASK 放开（scheduler.c:407-432），
     * 挡不住 USB ISR —— 本函数本身就在 ISR 里跑，和线程里的 q_read 并发时，
     * q_read 的 `q_count -= to_read`(load-modify-store) 若被 ISR 的 `q_count += len`
     * 从中间打断，会丢掉一次计数更新：环形队列里已有字节但 q_count 偏小 →
     * 固件流静默少一截 → ota_received 永远差几百字节到不了 total，
     * 设备停在 OTA 态等数据（表现为"升级没动静/卡死"）。关中断才能真互斥。 */
    rt_base_t lvl = rt_hw_interrupt_disable();
    uint32_t room = sizeof(flash_queue) - q_count;
    if (len > room)
        len = room;
    for (uint32_t i = 0; i < len; i++)
    {
        flash_queue[q_head] = data[i];
        q_head = (q_head + 1) % sizeof(flash_queue);
    }
    q_count += len;
    if (q_count > q_count_peak)
        q_count_peak = q_count;
    rt_hw_interrupt_enable(lvl);
    rt_sem_release(q_sem);
}

static uint32_t q_read(uint8_t *dst, uint32_t max_len)
{
    rt_base_t lvl = rt_hw_interrupt_disable();   /* 与 ISR q_write 真互斥(见 q_write 注释) */
    uint32_t to_read = (q_count < max_len) ? q_count : max_len;
    for (uint32_t i = 0; i < to_read; i++)
    {
        dst[i] = flash_queue[q_tail];
        q_tail = (q_tail + 1) % sizeof(flash_queue);
    }
    q_count -= to_read;
    rt_hw_interrupt_enable(lvl);
    return to_read;
}

/* ★ 11-25 诊断：统计 USB 事件次数。
 * 用途：Mac 上 OUT 端点停住后，可经 **BLE 通道**读 INFO 拿到这些计数，
 * 判断是"被主机挂起(SUSPEND)"、"发生过 RESET"、还是"控制器报错(ERROR)"。 */
volatile uint32_t g_usb_ev_reset = 0, g_usb_ev_susp = 0, g_usb_ev_resm = 0;
volatile uint32_t g_usb_ev_conf = 0, g_usb_ev_err  = 0;
/* ★ 11-25 复位后未重新配置的检测（配合 main.c 的恢复逻辑）：
 * 总线复位会清掉端点武装，只有 CONFIGURED 才会重新武装。
 * 实测 Mac/无 VBUS 的 PC 上出现 "R2,C1" —— 第二次复位后主机再没来配置，
 * OUT 从此收不到数据。这里记录"最近一次复位时刻"，由 vbus 线程判断超时。 */
volatile rt_tick_t g_usb_reset_tick   = 0;
volatile uint8_t   g_usb_configured   = 0;

/* ★ 11-25 事件历史环：记录"谁在什么时候动了 USB"。
 * 只记最近 8 条，格式 <事件字母><秒数>;  例如 "S1,C1,R2,P4,R5"
 *   S=usb_start  P=usb_stop  R=总线复位  C=配置完成  W=恢复  U=挂起  E=控制器错误
 * 通过 INFO 回包第 7 段输出，USB 死了也能用 BLE 读。 */
/* 用定长数组存，取用时再拼字符串（避免依赖 strncat 等不一定存在的库函数） */
static struct { char c; uint16_t sec; } s_hist[8];
static int s_hist_n = 0;   /* 已记录条数(≤8) */
static int s_hist_i = 0;   /* 下一次写入位置 */

void usb_hist(char code)
{
    s_hist[s_hist_i].c = code;
    s_hist[s_hist_i].sec = (uint16_t)(rt_tick_get() * 1000UL / RT_TICK_PER_SECOND / 1000);
    s_hist_i = (s_hist_i + 1) % 8;
    if (s_hist_n < 8) s_hist_n++;
}

const char *usb_hist_get(void)
{
    static char buf[80];
    int off = 0;
    buf[0] = 0;
    for (int k = 0; k < s_hist_n; k++) {
        int idx = (s_hist_i - s_hist_n + k + 8) % 8;
        off += rt_snprintf(buf + off, sizeof(buf) - off, "%c%u;",
                           s_hist[idx].c, (unsigned)s_hist[idx].sec);
        if (off >= (int)sizeof(buf) - 8) break;
    }
    return buf;
}

/* ★★ 11-25 分片重组缓冲。
 * 症状：网页写入 317 字节 payload（整帧 325B）后，设备端 data_len 正确(317)，
 * 但尾部字节读出来是上一帧残留 —— 主机会把一次写拆成多个 USB 包，
 * 我们的回调按"收到即当作完整帧"处理，于是尾部 5 字节还在路上就被丢弃了。
 * 现在先攒够 8+data_len 再投递；魔数不对时逐字节滑动重新同步。 */
static uint8_t  s_asm_buf[CONF_PKT_MAX + 16];
static uint32_t s_asm_len = 0;

static void usbd_event_handler(uint8_t busid, uint8_t event)
{
    if (event == USBD_EVENT_CONFIGURED)
    {
        g_usb_ev_conf++;
        usb_hist('C');
        g_usb_configured = 1;
        g_usb_reset_tick = 0;          /* 已重新配置，撤销待恢复标记 */
        ep_tx_busy_flag = false;
        usbd_ep_start_read(busid, CDC_OUT_EP, read_buffer, CDC_OUT_RX_LEN);
    }
    else if (event == USBD_EVENT_RESET)
    {
        /* 总线复位：清发送忙标志，OUT 接收会在随后的 CONFIGURED 事件中重新武装，
         * 避免 reset 后设备收不到数据 / 串口打不开。*/
        g_usb_ev_reset++;
        usb_hist('R');
        s_asm_len = 0;                 /* 复位后残留的半帧必须丢弃 */
        g_usb_configured = 0;
        g_usb_reset_tick = rt_tick_get();
        ep_tx_busy_flag = false;
        /* ★★ 11-25 复位时**立刻重新武装 OUT**，不等主机再发 SET_CONFIGURATION。
         * 依据实测：Mac 和"不供电"的主机上出现 R2/C1（复位了但没重新配置），
         * 端点从此未武装 ⇒ 数据永远收不到；而 R4/C2 的会话一切正常。
         * 这类复位多半是电气抖动引起的"假复位"——主机那边仍认为设备已配置、
         * 继续用原地址发数据，只是我们把自己的端点状态清零了。
         * 因此这里直接重开接收：真复位（地址回 0）时这一手也无害，
         * 因为主机不会再用旧地址发数据。 */
        usbd_ep_start_read(busid, CDC_OUT_EP, read_buffer, CDC_OUT_RX_LEN);
    }
    else if (event == USBD_EVENT_SUSPEND)
    {
        g_usb_ev_susp++; usb_hist('U');
    }
    else if (event == USBD_EVENT_RESUME)
    {
        g_usb_ev_resm++; usb_hist('W');
        /* ★ 恢复后重建 OUT 接收：主机挂起期间端点状态可能已被控制器清掉，
         * 不重新武装就会出现"恢复后第一包之后再无数据"。 */
        ep_tx_busy_flag = false;
        usbd_ep_start_read(busid, CDC_OUT_EP, read_buffer, CDC_OUT_RX_LEN);
    }
    else if (event == USBD_EVENT_ERROR)
    {
        g_usb_ev_err++; usb_hist('E');
    }
}

/* ★ 11-25 把收到的字节喂进组装缓冲，按 data_len 切帧后投递。
 * 独立成函数是因为它要处理"续帧"：一帧被拆包后，后续小包可能只有 3~5 字节，
 * 原来的 `nbytes >= 8` 判断会把它们挡在门外（实测：尾部 5 字节被丢，
 * 于是 payload 尾部读出来是上一帧残留）。 */
static void conf_asm_feed(uint8_t busid, const uint8_t *data, uint32_t nbytes)
{
    /* ★ 11-26 防写穿：OUT 端点是按 2048 字节武装的，一次回调最多可能给
     * 2048 字节，而组装缓冲只有 CONF_PKT_MAX+16=352 —— 不夹紧就是一次
     * 静态缓冲区溢出，会踩坏相邻全局变量（表现为别处莫名其妙的野指针）。 */
    if (nbytes > sizeof(s_asm_buf)) nbytes = sizeof(s_asm_buf);
    if (s_asm_len + nbytes > sizeof(s_asm_buf))
        s_asm_len = 0;                       /* 异常累积，丢弃重来 */
    memcpy(s_asm_buf + s_asm_len, data, nbytes);
    s_asm_len += nbytes;

    uint32_t off = 0;
    while (s_asm_len - off >= 8)
    {
        uint32_t m = *(uint32_t *)&s_asm_buf[off];
        if (m != CONF_MAGIC) { off++; continue; }        /* 失步：滑动重同步 */
        uint16_t dl = *(uint16_t *)&s_asm_buf[off + 6];
        if (dl > CONF_PKT_MAX - 8) { off++; continue; }  /* 长度非法：当作假魔数 */
        uint32_t need = 8u + dl;
        if (s_asm_len - off < need) break;               /* 没收全，等下一包 */

        conf_pkt_t pkt;
        pkt.len = need;
        pkt.src = CONF_SRC_USB;
        pkt.conn_idx = 0;
        memcpy(pkt.buf, s_asm_buf + off, need);
        rt_mq_send(conf_mq, &pkt, sizeof(pkt));
        off += need;
    }

    if (off > 0)
    {
        uint32_t rest = s_asm_len - off;
        if (rest) memmove(s_asm_buf, s_asm_buf + off, rest);
        s_asm_len = rest;
    }
    usbd_ep_start_read(busid, CDC_OUT_EP, read_buffer, CDC_OUT_RX_LEN);
}

void usbd_cdc_acm_bulk_out(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    uint32_t magic = (nbytes >= 8) ? *(uint32_t *)&read_buffer[0] : 0;
    if (!ota_started) g_usb_out_cnt++;      /* 11-25 诊断：OUT 包计数 */

    /* ★ 12-23: BLE OTA 进行中 —— USB 口绝不能再向固件队列灌数据。
     * CONF 命令照常走组装器(写 flash 的命令由 conf_task 拒绝); USB 起始包直接拒收并留痕。 */
    if (ota_started && ota_owner == OTA_OWNER_BLE)
    {
        if (magic == OTA_MAGIC)
        {
            rt_kprintf("[OTA] USB OTA start rejected: BLE OTA in progress (recv=%u/%u)\r\n",
                       (unsigned)ota_received, (unsigned)ota_total_size);
            usbd_ep_start_read(busid, CDC_OUT_EP, read_buffer, CDC_OUT_RX_LEN);
            return;
        }
        conf_asm_feed(busid, read_buffer, nbytes);
        return;
    }

    /* ★ 11-25 续帧：正在组装一帧时，后续字节一律走组装器（可能不足 8 字节） */
    if (!ota_started && s_asm_len > 0)
    {
        conf_asm_feed(busid, read_buffer, nbytes);
        return;
    }

    if (!ota_started && !conf_busy && nbytes >= 8)
    {
        if (magic == OTA_MAGIC)
        {
            uint32_t ts = *(uint32_t *)&read_buffer[4];
            /* 上界检查: OTA 镜像 = 8 字节头 + ts, 扇区对齐后不得越过 OTA_REGION_END,
             * 否则后续 rt_flash_erase 会抹掉 DFU 区外的 Flash(FS/配置区)。
             * 越界时直接拒绝: 不进入 OTA 态、不擦写、不重启, 设备维持正常使 PC 端可感知。 */
            /* HIGH-2: 固件体 = ts, 另含 PC 端追加的尾部 4 字节 CRC, 越界检查按 ts+4 计 */
            uint32_t erase_size = (ts + 8 + 4 + 4095) & ~4095;
            if (ts > OTA_BODY_MAX_SIZE || erase_size > (OTA_REGION_END - OTA_TARGET_ADDR))
            {
                rt_kprintf("[OTA] size overflow, ABORT. body=%u > %u or erase=%u > region=%u\r\n",
                           ts, OTA_BODY_MAX_SIZE, erase_size, OTA_REGION_END - OTA_TARGET_ADDR);
                usbd_ep_start_read(busid, CDC_OUT_EP, read_buffer, CDC_OUT_RX_LEN);
                return;
            }
            /* HIGH-2: 固件体大小 = ts, 另含尾部 4 字节 CRC(由 PC 端追加), 故需多收 4 字节 */
            ota_total_size = ts + 4;
            ota_received = 0;
            ota_started = 1;
            ota_erase_done = 0;
            ota_erase_end = 0;              /* 12-23: 新会话从第一个扇区重新按需擦 */
            ota_owner = OTA_OWNER_USB;      /* 12-23: 会话归属 USB */
            ota_model_state = 0;
            ota_model_found = 0;
            ota_model_best = 0;
            ota_model_best_off = 0;
            ota_crc_running = 0xFFFFFFFF;   /* CRC32 初值 */
            ota_tail32 = 0;                 /* 11-17: 滚动尾清零 */
            ota_crc_trailer[0] = ota_crc_trailer[1] = ota_crc_trailer[2] = ota_crc_trailer[3] = 0;
            ota_gen++;                      /* 12-20: 新会话代次(flash 线程据此识别旧块) */
            ota_last_rx_tick = rt_tick_get();
            memcpy(ota_header, read_buffer, 8);
            rt_kprintf("OTA: start, size=%d\r\n", ota_total_size);
            q_write(read_buffer + 8, nbytes - 8);
            usbd_ep_start_read(busid, CDC_OUT_EP, read_buffer, CDC_OUT_RX_LEN);
            return;
        }
        else if (magic == CONF_MAGIC)
        {
            conf_asm_feed(busid, read_buffer, nbytes);
            return;
        }
    }

    if (ota_started && nbytes > 0)
    {
        ota_last_rx_tick = rt_tick_get();   /* 12-20: 会话活跃时间戳(供空闲超时自恢复) */
        /* 流控前置: 队列余量不足时立即暂停 USB 读取, 避免下面 q_write 覆盖尚未被
         * 消费线程读出的数据(环形队列 q_head 越过 q_tail 会静默覆盖, 使固件流错位、
         * 型号串/CRC 被破坏却总长不变, 极难排查)。原逻辑在 q_write 之后才查, 高速
         * USB 下会越界。这里用更紧的余量(4KB)提前暂停, 靠 USB 背压(NCK)让 PC 端写阻塞。 */
        if (q_count >= sizeof(flash_queue) - 4096)
        {
            ep_busid = busid;
            ep_read_paused = 1;
            return;
        }
        /* 防御：OTA 进行中若收到控制包（典型为 PC 端 CONF 查询），
         * 绝不能当固件字节入队，否则污染固件流使 CRC 校验失败、升级回退旧固件。
         * - 若整包恰好是一个完整的 CONF 命令(长度=8+data_len)，丢弃该包并照常处理它；
         * - 若长度不符（与被固件字节粘连/分片），无法安全剥离 → 拒绝激活、保留旧固件防变砖。 */
        /* ★ 11-17 / 12-20: OTA 进行中又出现起始包(OTA_MAGIC) —— 两种来源:
         *   ① 起始包被重复投递(ota_received==0)：丢掉这 8 字节，防止 recv 比 total 多 8；
         *   ② 网页端上次中途失败/取消后，设备留在 ota_started 等数据，用户点重试重新发
         *      起始包：以前这里会把它当固件字节入队 → 整个流偏移/永远等不齐 → 必须重插 USB。
         * 现在统一按"重开会话"处理：校验新长度 → 清空旧会话(队列/计数/擦除标记) → 从头开始。
         * flash 线程会用 ota_gen 识别并丢弃上一会话残块，不会把旧 chunk 算进新会话。 */
        if (magic == OTA_MAGIC && ota_started && ota_owner == OTA_OWNER_USB)
        {
            uint32_t ts2 = *(uint32_t *)&read_buffer[4];
            uint32_t erase2 = (ts2 + 8 + 4 + 4095) & ~4095;
            int hdr_ok = (ts2 > 0 && ts2 <= OTA_BODY_MAX_SIZE &&
                          erase2 <= (OTA_REGION_END - OTA_TARGET_ADDR));
            /* 12-23: 普通固件数据块也可能恰好以 OTA_MAGIC(00 41 54 4F) 开头（例如本镜像
             * 252408 偏移的 512 字节块）。不能只凭 magic 就当 restart 并整块丢弃，还要
             * 确认头后紧跟合法固件向量表（或这是单独的 8 字节起始头）。否则继续按固件
             * 数据入队，避免少 512 字节后永远等不齐。 */
            int vec_ok = 0;
            if (nbytes == 8)
            {
                vec_ok = 1;
            }
            else if (nbytes >= 16)
            {
                uint32_t sp = *(uint32_t *)&read_buffer[8];
                uint32_t rst = (*(uint32_t *)&read_buffer[12]) & ~1u;
                vec_ok = (sp >= 0x20000000u && sp <= 0x30000000u &&
                          rst >= 0x12000000u && rst <= 0x13FFFFFFu);
            }
            if (hdr_ok && vec_ok)
            {
                /* ota_received==0 是原有的"重复起始包"场景；其余情况必须等 flash 线程空闲
                 * 才能安全清旧会话(否则会把新会话的 CRC/计数/队列从处理中途清乱)。 */
                if (ota_received == 0 || !ota_flash_busy)
                {
                    rt_kprintf("[OTA] restart session (prev recv=%u/%u, new size=%u, nbytes=%u)\r\n",
                               (unsigned)ota_received, (unsigned)ota_total_size,
                               (unsigned)(ts2 + 4), (unsigned)nbytes);
                    rt_base_t lvl = rt_hw_interrupt_disable();
                    q_head = q_tail = q_count = 0;   /* 丢弃旧会话残留在队列里的字节 */
                    ota_total_size = ts2 + 4;
                    ota_received = 0;
                    ota_erase_done = 0;              /* 通知 flash 线程重新按需擦除 OTA 区 */
                    ota_erase_end = 0;               /* 12-23: 逐扇区擦进度归零 */
                    ota_model_state = 0;
                    ota_model_found = 0;
                    ota_model_best = 0;
                    ota_model_best_off = 0;
                    ota_crc_running = 0xFFFFFFFF;
                    ota_tail32 = 0;
                    ota_crc_trailer[0] = ota_crc_trailer[1] = ota_crc_trailer[2] = ota_crc_trailer[3] = 0;
                    memcpy(ota_header, read_buffer, 8);
                    ep_read_paused = 0;
                    ota_gen++;
                    rt_hw_interrupt_enable(lvl);
                    if (nbytes > 8) q_write(read_buffer + 8, nbytes - 8);
                }
                else
                {
                    /* flash 线程正忙: 丢弃这个起始包, 等空闲超时把旧会话清掉后重试即可 */
                    rt_kprintf("[OTA] restart ignored (flash busy, recv=%u/%u)\r\n",
                               (unsigned)ota_received, (unsigned)ota_total_size);
                }
                usbd_ep_start_read(busid, CDC_OUT_EP, read_buffer, CDC_OUT_RX_LEN);
                return;
            }
            /* 非真实起始包：仅记录一次，继续走下面的 q_write 当作固件数据 */
            rt_kprintf("[OTA] OTA_MAGIC-like data chunk kept as firmware (ts=%u, nbytes=%u)\r\n",
                       (unsigned)ts2, (unsigned)nbytes);
        }

        if (magic == CONF_MAGIC)
        {
            uint16_t dlen = *(uint16_t *)&read_buffer[6];
            uint8_t cmd = read_buffer[4];
            /* 12-24: 固件数据块本身可能恰好以 CONF_MAGIC 开头（本镜像文件偏移 252920
             * 正好落在 USB OTA 512B 分块起点：504 + 493*512，紧随其后 data_len=0x2000，
             * 导致 nbytes(512) != 8+data_len 进入原 ABORT 分支并在 ISR 里 rt_thread_mdelay
             * 触发断言崩溃）。只有长度与命令字都合法的完整 CONF 帧才当控制包丢弃；
             * 否则按固件数据入队，绝不从 USB OUT 回调(ISR)里 sleep/复位。 */
            if (nbytes == (uint32_t)8 + dlen &&
                dlen <= CONF_PKT_MAX - 8 &&
                cmd >= CONF_CMD_READ && cmd <= CONF_CMD_TP_SET)
            {
                conf_pkt_t pkt;
                uint32_t cp = (nbytes > CONF_PKT_MAX) ? CONF_PKT_MAX : nbytes;
                pkt.len = cp;
                pkt.src = CONF_SRC_USB;      /* 09-03: 回包路由来源标记 */
                pkt.conn_idx = 0;
                memcpy(pkt.buf, read_buffer, cp);
                rt_mq_send(conf_mq, &pkt, sizeof(pkt));
                rt_kprintf("[OTA] dropped stray CONF packet (len=%u), firmware stream intact\r\n", nbytes);
                usbd_ep_start_read(busid, CDC_OUT_EP, read_buffer, CDC_OUT_RX_LEN);
                return;
            }
            rt_kprintf("[OTA] CONF_MAGIC-like data chunk kept as firmware (len=%u, dlen=%u, cmd=0x%02X)\r\n",
                       (unsigned)nbytes, (unsigned)dlen, (unsigned)cmd);
        }
        q_write(read_buffer, nbytes);
    }

    if (ota_started && q_count >= sizeof(flash_queue) - 16384)
    {
        ep_busid = busid;
        ep_read_paused = 1;
        return;
    }
    usbd_ep_start_read(busid, CDC_OUT_EP, read_buffer, CDC_OUT_RX_LEN);
}

void usbd_cdc_acm_bulk_in(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    /* ★ 11-23 删掉 `CDC IN: nbytes=%d` 打印。
     * 这是 USB 发送完成回调（中断上下文），上位机每次查询状态都会回一帧
     * (nbytes=23 就是 INFO 回复 "VibeKey-F3|x.y.z|电量|槽位\n")，于是每查一次
     * 打印一行 —— 上位机轮询时日志被完全刷屏。
     * 更重要的是：在端点回调里调 rt_kprintf 是同步串口输出，会拖慢 USB 完成
     * 处理、拉高中断延迟，对 OTA 吞吐和 HID 发送都有影响。调试期已结束，删除。 */
    if ((nbytes % usbd_get_ep_mps(busid, ep)) == 0 && nbytes)
        usbd_ep_start_write(busid, CDC_IN_EP, NULL, 0);
    else
        ep_tx_busy_flag = false;
}

struct usbd_endpoint cdc_out_ep = { .ep_addr = CDC_OUT_EP, .ep_cb = usbd_cdc_acm_bulk_out };
struct usbd_endpoint cdc_in_ep  = { .ep_addr = CDC_IN_EP,  .ep_cb = usbd_cdc_acm_bulk_in };
static struct usbd_interface intf0, intf1;

/* 保存 busid/reg_base，供 usb_start/usb_stop 只在控制器层 enable/disable，
 * 避免每次插拔都重新注册接口/端点（重复注册会让 USB 描述符错乱、枚举失败）。*/

/* 一次性注册接口/端点 + 创建 RGB 线程。开机调用一次，插拔 USB 时不再重跑。*/
void cdc_acm_init(uint8_t busid, uintptr_t reg_base)
{
    extern volatile uint8_t g_vk_bt_disabled;
    g_busid = busid;
    g_reg_base = reg_base;
#ifdef CONFIG_USBDEV_ADVANCE_DESC
    /* 12-22: 蓝牙模式(g_vk_bt_disabled==0)不向主机注册 UAC 音频接口/端点/描述符，
     * 电脑设备管理器里不会出现 USB 麦克风；USB 只保留 CDC(配置/OTA/日志) + HID。
     * 纯 USB 模式保持原有 5 接口(UAC+CDC+HID)不变。 */
    s_usb_with_uac = g_vk_bt_disabled ? 1 : 0;
#endif
#ifdef CONFIG_USBDEV_ADVANCE_DESC
    usbd_desc_register(busid, &cdc_descriptor);
#else
    usbd_desc_register(busid, cdc_descriptor);
#endif
    /* ★ v1.3.54: 注册顺序与描述符顺序一致 —— UAC 在前(intf_num 0=AC/1=AS)，
     * CDC 在后(2=comm/3=data)。 */
    if (s_usb_with_uac) {
        usbd_uac1_init(busid, reg_base);
    }
    usbd_add_interface(busid, usbd_cdc_acm_init_intf(busid, &intf0));
    usbd_add_interface(busid, usbd_cdc_acm_init_intf(busid, &intf1));
    usbd_add_endpoint(busid, &cdc_out_ep);
    usbd_add_endpoint(busid, &cdc_in_ep);
    /* ★ v1.3.66: HID 接口(接口 4, EP 0x84) —— 麦克风模式下作为键鼠出口。
     * 须在 UAC/CDC 接口之后注册，add_interface 的序号才与配置描述符的接口号一致。
     * 12-22: 蓝牙模式下键鼠走蓝牙 HID，USB 不注册 HID 接口(也不发 HID 描述符)。
     * 12-25: 原 UAC/VKHID 两条 "skipped: bluetooth mode" 在安全模式下措辞误导，
     *        合并为一行并按实际模式区分。 */
    if (s_usb_with_uac) {
        usbd_vkhid_init(busid, reg_base, &config_descriptor[VK_CFG_HID_DESC_OFF]);
    } else {
        extern volatile uint8_t g_boot_safe_mode;
        rt_kprintf("[USB] %s: CDC+OTA only (no UAC/VK HID)\n",
                   g_boot_safe_mode ? "safe mode" : "bluetooth mode");
    }
    s_usb_ready = 1;            /* 日志转发线程从这里开始才允许写 IN 端点 */

    /* RGB 实时预览线程（ISR 不能直接调 WS2812B 驱动，经消息队列转发）。
     * 12-25: 安全模式只保留 CDC+OTA —— 不建 rgbmq/rgbapp（无灯效，省线程与内存；
     * 安全模式下 conf 命令除 INFO 外一律拒绝，不会走到 rgb_mq_send）。 */
    if (!g_boot_safe_mode) {
        rgb_mq = rt_mq_create("rgbmq", sizeof(rgb_req_t), RGB_REQ_MQ_SIZE, RT_IPC_FLAG_FIFO);
        /* ★ 11-23 栈 1KB → 2KB：崩溃现场该线程水位已到 87%，且出现过 STKOF 栈溢出。
         * RGB 下发里会走 ws2812b 驱动的 device_control（内部有格式化/遍历），
         * 1KB 明显不够。 */
        rt_thread_t rgb_tid = rt_thread_create("rgbapp", rgb_apply_task, RT_NULL, 2048, 15, 10);
        if (rgb_tid)
            rt_thread_startup(rgb_tid);
    }

    /* CONF 命令处理线程（ISR 只投递，避免 ISR 内 flash 写/回包导致 USB 挂死）*/
    conf_mq = rt_mq_create("confmq", sizeof(conf_pkt_t), 4, RT_IPC_FLAG_FIFO);
    rt_thread_t conf_tid = rt_thread_create("conftask", conf_task_entry, RT_NULL, 2048, 14, 10);
    if (conf_tid)
        rt_thread_startup(conf_tid);
}

/* 插上 Type-C：只初始化 USB 控制器（接口/端点已一次性注册）。*/
void cdc_acm_enable(void)
{
    ep_tx_busy_flag = false;
    /* ★ 12-23: BLE OTA 会话进行中插上 USB 不能清 ota_started —— 会话归属 BLE,
     * 清了会让 ota_flash_task 丢弃后续块(队列里已有数据), 升级半途而废。 */
    if (ota_owner != OTA_OWNER_BLE)
        ota_started = 0;
    usbd_initialize(g_busid, g_reg_base, usbd_event_handler);
}

/* 拔掉 Type-C：只停用控制器并关时钟。*/
void cdc_acm_disable(void)
{
    usbd_deinitialize(g_busid);
}

volatile uint8_t dtr_enable = 0;
void usbd_cdc_acm_set_dtr(uint8_t busid, uint8_t intf, bool dtr)
{
    dtr_enable = dtr ? 1 : 0;
    /* ★ 11-25 主机把 DTR 拉起来 = 它真的打开了这个串口。
     * **只刷新时刻，不在 dtr=0 时清零** —— Web Serial 打开端口时发的控制线状态
     * 不可靠（实测会带 dtr=0），一旦清零，vbus 线程下一拍就把 USB 关了，
     * 表现正是"读完一次配置就无响应"。真拔线的情形交给超时判断。 */
    if (dtr) { g_usb_last_rx_tick = rt_tick_get(); g_usb_host_ever = 1; }
}

static uint8_t wbuf[8192];

void ep_resume_read(void)
{
    if (ep_read_paused && q_count < sizeof(flash_queue) - 16384)
    {
        ep_read_paused = 0;
        usbd_ep_start_read(ep_busid, CDC_OUT_EP, read_buffer, CDC_OUT_RX_LEN);
    }
}

void ota_flash_task_stop(void)
{
    ota_stop = 1;
    if (q_sem)
        rt_sem_release(q_sem);
}

/* ★ 12-20: OTA 会话空闲超时自恢复。由 main.c 的 1s 软定时器 charge_poll_cb 调用。
 * 触发场景: 网页端/上位机在发出起始包后中途失败或断开(串口写异常、页面刷新/关标签页等)，
 * 设备已进入 ota_started=1 但再也收不到固件字节；之后页面每 5s 一次的 INFO 查询全被当作
 * stray CONF 丢弃(日志 "[OTA] dropped stray CONF packet (len=8)")，设备永远停在 OTA 态，
 * 直到拔插 USB(cdc_acm_enable 才会清 ota_started)—— 这就是"有概率卡住、好像没在搬运"的根因。
 * 这里 8s 内既没有新 OTA 字节、队列也空了、flash 线程也不忙，就判定会话已死：
 * 清掉会话状态(不写 magic，旧固件不动)并重新武装 OUT 端点，主机下一次查询/重试即可，
 * 无需拔插。恢复后网页再点一次"开始升级"会走 restart session 分支从 0 重新开始。 */
void ota_idle_check(void)
{
    if (!ota_started || ota_complete) return;
    rt_tick_t last = ota_last_rx_tick;
    if (last == 0) return;
    /* 12-23: BLE 会话超时放宽到 BLE_OTA_IDLE_TIMEOUT_MS(等信用窗口时主机可能短暂停发) */
    uint32_t timeout_ms = (ota_owner == OTA_OWNER_BLE) ? BLE_OTA_IDLE_TIMEOUT_MS : 8000u;
    if ((rt_tick_get() - last) < rt_tick_from_millisecond(timeout_ms)) return;
    if (q_count > 0 || ota_flash_busy) return;   /* 还有数据在处理/正在擦写: 算活跃 */

    rt_base_t lvl = rt_hw_interrupt_disable();
    if (!ota_started || ota_complete || q_count > 0 || ota_flash_busy)
    {
        rt_hw_interrupt_enable(lvl);
        return;
    }
    uint32_t got = ota_received, total = ota_total_size;
    uint8_t owner = ota_owner;
    ota_started = 0;
    ota_erase_done = 0;
    ota_erase_end = 0;
    ota_received = 0;
    ota_total_size = 0;
    ota_owner = OTA_OWNER_NONE;
    q_head = q_tail = q_count = 0;
    ep_read_paused = 0;
    ota_gen++;
    rt_hw_interrupt_enable(lvl);

    rt_kprintf("[OTA] idle timeout (%s recv=%u/%u), session aborted, old fw kept, ready for retry\r\n",
               owner == OTA_OWNER_BLE ? "BLE" : "USB", (unsigned)got, (unsigned)total);
    if (owner == OTA_OWNER_BLE)
        ble_ota_on_timeout();
    if (g_usb_configured)
        usbd_ep_start_read(g_busid, CDC_OUT_EP, read_buffer, CDC_OUT_RX_LEN);
}

/* 12-23: 清空 OTA 会话状态(不写 magic, 旧固件不动)。用于 BLE 会话失败收尾;
 * 内部自行关中断, 调用者不得已在临界区里。 */
static void ota_session_clear(void)
{
    rt_base_t lvl = rt_hw_interrupt_disable();
    ota_started = 0;
    ota_erase_done = 0;
    ota_erase_end = 0;
    ota_received = 0;
    ota_total_size = 0;
    ota_owner = OTA_OWNER_NONE;
    q_head = q_tail = q_count = 0;
    ep_read_paused = 0;
    ota_gen++;
    rt_hw_interrupt_enable(lvl);
}

void ota_flash_task(int typec_pin)
{
    ota_stop = 0;
    q_head = q_tail = q_count = 0;
    ota_started = 0;
    ota_erase_done = 0;
    ota_erase_end = 0;
    ota_received = 0;
    ota_owner = OTA_OWNER_NONE;
    ep_read_paused = 0;
    ota_flash_busy = 0;
    ota_gen = 0;
    ota_last_rx_tick = 0;
    q_sem = rt_sem_create("ota", 0, RT_IPC_FLAG_FIFO);

    rt_kprintf("OTA: flash task ready, target=0x%08x\r\n", OTA_TARGET_ADDR);

    uint32_t write_off = 0;

    while (!ota_stop)
    {
        /* 永久等待，不用 500ms 超时轮询：
         * - 数据路径：q_write()（USB ISR）每次入队都 rt_sem_release，来数据必醒；
         * - 退出路径：ota_flash_task_stop() 置 ota_stop 后也 release，必醒；
         * - ep_resume_read() 在每写完一块后调用，无需超时兜底。
         * ⚠️ 带超时的 sem_take = 常驻 500ms OS 定时器 = DEEP 待机期每 0.5s 被
         * LPTIM1 拽醒一次（2026-07-30 实测 135 次伪唤醒的唯一来源），故必须 FOREVER。 */
        rt_sem_take(q_sem, RT_WAITING_FOREVER);

        while (q_count > 0)
        {
            if (!ota_started) break;              /* 12-20: 会话已被空闲超时/重开清掉 */
            uint32_t gen = ota_gen;               /* 12-20: 本块所属会话代次 */
            ota_flash_busy = 1;
            if (!ota_erase_done && ota_started)
            {
                /* 仅擦除 OTA 区并定位写指针; 此刻【不】写 magic。
                 * magic(ota_header) 延后到全部固件体收齐、reboot 之前才写入,
                 * 以确保"传输中途断电"时 DFU 区没有合法 magic,
                 * bootloader 不会把半截固件装进运行区 → 避免变砖、可安全重试。
                 * ★ 12-23: 不再一次性擦整区(最大 1.5MB, 长时间阻塞 XIP);
                 * 这里只擦第一扇区(8B 头 + 首个数据块), 其余扇区随 write_off 按需擦(见下)。 */
                rt_flash_erase(OTA_TARGET_ADDR, 4096);
                if (gen != ota_gen) { ota_flash_busy = 0; continue; }  /* 擦除期间主机重开了会话: 交给新会话重新擦 */
                ota_erase_end = 4096;
                ota_erase_done = 1;
                write_off = 8;
            }

            rt_tick_t t_a = rt_tick_get(), t_b, t_c, t_d, t_e;
            uint32_t chunk = (q_count > 4096) ? 4096 : q_count;
            if (chunk == 0) { ota_flash_busy = 0; break; }
            chunk = q_read(wbuf, chunk);
            t_b = rt_tick_get();
            if (chunk == 0) { ota_flash_busy = 0; break; }
            if (gen != ota_gen) { ota_flash_busy = 0; continue; }      /* 上一会话残块: 丢弃, 不计入新会话偏移/CRC */
            /* 流式处理: 型号匹配(原逻辑) + CRC32(仅固件体) + 捕获尾部 4 字节 CRC */
            {
                uint32_t base = ota_received;   /* 本块首个字节的全局偏移 */
                for (uint32_t i = 0; i < chunk; i++)
                {
                    uint8_t c = wbuf[i];
                    /* 型号匹配(命中后本块剩余字节仍需走 CRC, 故不 break) */
                    if (!ota_model_found) {
                        if (c == (uint8_t)OTA_MODEL_TAG[ota_model_state]) {
                            uint32_t match_start = base + i - ota_model_state; /* ota_model_state 为匹配前长度 */
                            ota_model_state++;
                            if (ota_model_state > ota_model_best) {
                                ota_model_best = ota_model_state;
                                ota_model_best_off = match_start;
                            }
                            if (ota_model_state >= OTA_MODEL_TAG_LEN)
                                ota_model_found = 1;
                        } else {
                            if (c == (uint8_t)OTA_MODEL_TAG[0])
                                ota_model_state = 1;
                            else
                                ota_model_state = 0;
                        }
                    }
                    /* CRC32: 仅固件体字节(偏移 < ota_total_size-4)参与 */
                    uint32_t off = base + i;
                    if (off < ota_total_size - 4) {
                        ota_crc_running = ota_crc32_update(ota_crc_running, &c, 1);
                    } else {
                        /* 兼容旧逻辑但**钳位**，防越界写 */
                        uint32_t ti = off - (ota_total_size - 4);
                        if (ti < 4) ota_crc_trailer[ti] = c;
                    }
                    /* 滚动保存"流末尾 4 字节"(小端累积) */
                    ota_tail32 = (ota_tail32 >> 8) | ((uint32_t)c << 24);
                }
            }
            t_c = rt_tick_get();
            {
                /* ★ 12-23 按需逐扇区擦: 本块写到的扇区先擦好(扇区对齐上取整), 单次只擦一个 4KB。
                 * 上界 = 声明长度 + 8B 头后对齐的擦除上界(与 START 校验同一公式), 绝不越出 DFU 区;
                 * 旧逻辑允许写"声明长度之外的多余尾部字节"(流末尾 4B 滚动 CRC 兼容), 这里只写区内部分。 */
                uint32_t region_end_rel = (ota_total_size + 8u + 4095u) & ~4095u;
                uint32_t wr_len = chunk;
                if (write_off + wr_len > region_end_rel)
                    wr_len = (write_off < region_end_rel) ? (region_end_rel - write_off) : 0;
                uint32_t need_end = (write_off + wr_len + 4095u) & ~4095u;
                if (need_end > region_end_rel)
                    need_end = region_end_rel;
                while (ota_erase_end < need_end)
                {
                    rt_flash_erase(OTA_TARGET_ADDR + ota_erase_end, 4096);
                    if (gen != ota_gen) break;
                    ota_erase_end += 4096;
                }
                if (gen != ota_gen) { ota_flash_busy = 0; continue; }  /* 按需擦除期间重开: 不计入新会话 */
                t_d = rt_tick_get();
                if (wr_len > 0)
                    rt_flash_write(OTA_TARGET_ADDR + write_off, wbuf, wr_len);
                t_e = rt_tick_get();
            }
            if (gen != ota_gen) { ota_flash_busy = 0; continue; }  /* 写入期间重开: 不计入新会话(新会话会重擦) */
            write_off += chunk;
            ota_received += chunk;

            ep_resume_read();
            ota_flash_busy = 0;

            /* 12-23: BLE 会话每写完一块推进信用窗口(按 16KB/8KB 步进补发 CREDIT) */
            if (ota_owner == OTA_OWNER_BLE)
            {
                /* 12-23 吞吐诊断: 每块耗时分解(q_read/crc/erase/write), 前 8 块逐块打, 之后每 64 块汇总 */
                static uint32_t pf_n, pf_chunk, pf_qread, pf_crc, pf_erase, pf_write, pf_loop;
                static uint32_t pf_loop_max, pf_erase_max;
                uint32_t d_q = (uint32_t)(t_b - t_a), d_c = (uint32_t)(t_c - t_b);
                uint32_t d_e = (uint32_t)(t_d - t_c), d_w = (uint32_t)(t_e - t_d);
                uint32_t d_tot = (uint32_t)(t_e - t_a);
                pf_n++; pf_chunk += chunk; pf_qread += d_q; pf_crc += d_c; pf_erase += d_e; pf_write += d_w; pf_loop += d_tot;
                if (d_tot > pf_loop_max) pf_loop_max = d_tot;
                if (d_e > pf_erase_max) pf_erase_max = d_e;
                if (pf_n <= 8)
                    rt_kprintf("[OTA PERF] #%u chunk=%u qread=%u crc=%u erase=%u write=%u tot=%u qcnt=%u\n",
                               (unsigned)pf_n, (unsigned)chunk, (unsigned)d_q, (unsigned)d_c,
                               (unsigned)d_e, (unsigned)d_w, (unsigned)d_tot, (unsigned)q_count);
                else if ((pf_n & 0x3Fu) == 0)
                    rt_kprintf("[OTA PERF] n=%u avg_chunk=%u avg_qread=%u avg_crc=%u avg_erase=%u avg_write=%u avg_tot=%u max_tot=%u max_erase=%u\n",
                               (unsigned)pf_n, (unsigned)(pf_chunk / pf_n), (unsigned)(pf_qread / pf_n),
                               (unsigned)(pf_crc / pf_n), (unsigned)(pf_erase / pf_n), (unsigned)(pf_write / pf_n),
                               (unsigned)(pf_loop / pf_n), (unsigned)pf_loop_max, (unsigned)pf_erase_max);
                ble_ota_on_progress(ota_ble_acked());
            }

            if (ota_received >= ota_total_size)
            {
                if (!ota_model_found)
                {
                    /* 型号不匹配：极可能是选错了固件文件。
                     * 拒绝激活(不写 magic)，直接 reboot 回到旧固件，避免变砖。 */
                    rt_kprintf("[OTA] model mismatch, ABORT. expect '%s' recv=%u total=%u q_peak=%u state=%u best=%d best_off=%u\r\n",
                               OTA_MODEL_TAG, ota_received, ota_total_size, q_count_peak, ota_model_state, ota_model_best, ota_model_best_off);
                    if (ota_owner == OTA_OWNER_BLE)
                    {
                        /* 12-23: BLE 会话失败【不重启】: 清会话(不写 magic)并通知主机 MODEL_MISMATCH,
                         * 旧固件继续运行, 主机可换文件后重新 START。 */
                        ota_session_clear();
                        ble_ota_on_fail(BLE_OTA_ERR_MODEL_MISMATCH);
                        break;
                    }
                    /* 12-23: OTA 走 USB，重启时 VBUS 仍插着；若 OTA 前是蓝牙模式，
                     * 置一次性标志让下次开机回蓝牙(上次蓝牙槽)，而不是被 VBUS 抢进 USB 槽。 */
                    vk_settings_request_bt_after_ota();
                    rt_thread_mdelay(200);
                    NVIC_SystemReset();
                }
                /* HIGH-2: 校验 CRC32(固件体) 与发送方追加的尾部 4 字节是否一致;
                 * 不一致说明传输损坏/文件错误, 拒绝激活(不写 magic), 避免坏文件变砖。 */
                uint32_t crc_calc = ota_crc_running ^ 0xFFFFFFFF;
                uint32_t crc_fixed = ((uint32_t)ota_crc_trailer[0])
                                   | ((uint32_t)ota_crc_trailer[1] << 8)
                                   | ((uint32_t)ota_crc_trailer[2] << 16)
                                   | ((uint32_t)ota_crc_trailer[3] << 24);
                /* 11-17: 优先用"流末尾 4 字节"(ota_tail32) 作为 CRC。
                 * 主机若多发/少发若干字节，按固定偏移取 CRC 必错；
                 * 而 CRC 本来就追加在流的最末尾，用滚动尾才是正解。
                 * 两条都试，任一命中即通过（保持向后兼容）。 */
                uint32_t crc_stored = ota_tail32;
                if (crc_calc != crc_stored && crc_calc == crc_fixed)
                {
                    rt_kprintf("[OTA] CRC ok via fixed trailer (tail=%08x fixed=%08x)\n",
                               crc_stored, crc_fixed);
                    crc_stored = crc_calc;   /* 走旧路径也认 */
                }
                if (crc_calc != crc_stored)
                {
                    /* 诊断(08-27): q_peak 接近队列容量说明曾接近背压极限;
                     * recv/total 不一致说明流不完整; trailer 首字节用于对比错位程度 */
                    rt_kprintf("[OTA] CRC mismatch, ABORT (keep old fw). calc=0x%08x stored=0x%08x\r\n",
                               crc_calc, crc_stored);
                    rt_kprintf("[OTA] diag: q_peak=%u/%u recv=%u total=%u trailer=%02x%02x%02x%02x\r\n",
                               q_count_peak, (unsigned)sizeof(flash_queue),
                               ota_received, ota_total_size,
                               ota_crc_trailer[0], ota_crc_trailer[1],
                               ota_crc_trailer[2], ota_crc_trailer[3]);
                    if (ota_owner == OTA_OWNER_BLE)
                    {
                        /* 12-23: BLE 会话 CRC 失败不重启: 清会话 + 通知主机, 旧固件继续运行 */
                        ota_session_clear();
                        ble_ota_on_fail(BLE_OTA_ERR_CRC_MISMATCH);
                        break;
                    }
                    vk_settings_request_bt_after_ota();
                    rt_thread_mdelay(200);
                    NVIC_SystemReset();
                }
                /* 收齐且校验通过后才写 magic 激活: 断电安全的最后一道闸。
                 * 此时固件体已完整落盘, 即使之后立即断电, 重启也会装好新固件。 */
                rt_flash_write(OTA_TARGET_ADDR, ota_header, 8);
                /* 12-23: 重启前记录"下次开机回蓝牙模式(上次蓝牙槽)"的一次性标志；
                 * 若 OTA 前已是纯 USB 模式则不动，重启后仍进 USB 槽。 */
                vk_settings_request_bt_after_ota();
                rt_kprintf("OTA: complete, %d bytes, CRC OK, magic set, rebooting...\r\n", ota_received);
                if (ota_owner == OTA_OWNER_BLE)
                {
                    /* 12-23: 先通知主机 DONE, 留 300ms 让 notify 发出再复位 */
                    ble_ota_on_complete();
                    rt_thread_mdelay(300);
                }
                else
                {
                    rt_thread_mdelay(200);
                }
                NVIC_SystemReset();
            }
        }
    }

    rt_kprintf("[USB] OTA task stopped\r\n");
    if (q_sem)
    {
        rt_sem_delete(q_sem);
        q_sem = RT_NULL;
    }
}

/* ============================================================================
 * 12-23: BLE OTA 核心入口 —— 与 USB CDC 共用 DFU 区 / flash_queue / ota_flash_task。
 * 协议层(ble_ota_service.c)只在"偏移连续 + 信用窗口内"时调用 ota_ble_push;
 * 这里不再做分包流控, 只保证单会话归属与边界。
 * ========================================================================== */
int ota_ble_begin(uint32_t body_size)
{
    uint32_t erase_size = (body_size + 8u + 4u + 4095u) & ~4095u;
    if (body_size == 0 || body_size > OTA_BODY_MAX_SIZE ||
        erase_size > (OTA_REGION_END - OTA_TARGET_ADDR))
        return BLE_OTA_ERR_BAD_SIZE;
    if (q_sem == RT_NULL)
        return BLE_OTA_ERR_BUSY;                 /* flash 线程未就绪 */
    if (ota_started && ota_owner == OTA_OWNER_USB)
        return BLE_OTA_ERR_BUSY;                 /* USB OTA 进行中 */
    if (ota_started && ota_owner == OTA_OWNER_BLE && ota_received != 0 && ota_flash_busy)
        return BLE_OTA_ERR_BUSY;                 /* 上一会话尚在落盘, 稍后重试 */

    rt_base_t lvl = rt_hw_interrupt_disable();
    q_head = q_tail = q_count = 0;
    ota_total_size = body_size + 4u;             /* 固件体 + 4B CRC 尾(与 USB 流一致) */
    ota_received = 0;
    ota_erase_done = 0;
    ota_erase_end = 0;
    ota_model_state = 0;
    ota_model_found = 0;
    ota_model_best = 0;
    ota_model_best_off = 0;
    ota_crc_running = 0xFFFFFFFF;
    ota_tail32 = 0;
    ota_crc_trailer[0] = ota_crc_trailer[1] = ota_crc_trailer[2] = ota_crc_trailer[3] = 0;
    /* 头部与 USB 起始包完全一致: [OTA_MAGIC][u32 body_len]; 激活时原样写回 DFU 区 */
    uint32_t magic = OTA_MAGIC;
    memcpy(ota_header, &magic, 4);
    memcpy(ota_header + 4, &body_size, 4);
    ota_owner = OTA_OWNER_BLE;
    ota_started = 1;
    ota_gen++;
    ota_last_rx_tick = rt_tick_get();
    rt_hw_interrupt_enable(lvl);

    rt_kprintf("[OTA] BLE session start, body=%u (+4 CRC), total=%u\r\n",
               (unsigned)body_size, (unsigned)(body_size + 4u));
    return 0;
}

uint32_t ota_ble_push(const uint8_t *data, uint32_t len)
{
    if (!ota_started || ota_owner != OTA_OWNER_BLE || !data || len == 0)
        return 0;
    ota_last_rx_tick = rt_tick_get();            /* 会话活跃时间戳(供空闲超时) */
    /* q_write 满时会截断; BLE 层在调用前已按信用窗口限流, 这里再兜一次:
     * 空间不够就整包拒收(不入队任何字节), 让主机等新 CREDIT 重发。 */
    if (q_count + len > sizeof(flash_queue))
        return 0;
    q_write(data, len);
    return len;
}

uint32_t ota_ble_acked(void)
{
    uint32_t body = (ota_total_size > 4u) ? (uint32_t)(ota_total_size - 4u) : 0u;
    uint32_t r = ota_received;
    return (r > body) ? body : r;
}

void ota_ble_abort(void)
{
    if (ota_started && ota_owner == OTA_OWNER_BLE)
    {
        rt_kprintf("[OTA] BLE session abort (recv=%u/%u), old fw kept\r\n",
                   (unsigned)ota_received, (unsigned)ota_total_size);
        ota_session_clear();
    }
}

int ota_ble_is_active(void)
{
    return ota_started && ota_owner == OTA_OWNER_BLE;
}

uint32_t ota_ble_body_size(void)
{
    return (ota_total_size > 4u) ? (uint32_t)(ota_total_size - 4u) : 0u;
}
