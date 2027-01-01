#include "vk_settings.h"
#include "rtthread.h"
#include "drv_flash.h"
#include <string.h>

#define VK_SETTINGS_MAGIC      0x564B5345u   /* "VKSE" */
#define VK_SETTINGS_VERSION    2u            /* v2: usb_audio_mode 支持 AUTO(2) */
/* 12-21: 挪到 0x1232E000 —— 原 0x1232C000 与 MOUSE_BIAS_FLASH_ADDR 同页,
 * 任一方擦写都会把另一方的数据抹掉（表现为 USB 模式偏好/零偏互相丢失）。 */
#define VK_SETTINGS_FLASH_ADDR 0x1232E000u   /* 独立 4KB 页，见 vk_settings.h 布局说明 */
#define VK_SETTINGS_PAGE_SIZE  4096u

typedef struct {
    uint32_t magic;
    uint8_t  version;
    uint8_t  usb_audio_mode;    /* 持久化偏好：0=显式关 1=显式开 2=AUTO(按 VBUS 默认) */
    uint8_t  post_ota_bt_once;  /* 12-23 一次性标志：1=下次开机强制蓝牙模式(OTA 重启恢复)，开机消费后清零 */
    uint8_t  reserved;
    uint32_t check;
} vk_settings_blob_t;

_Static_assert(sizeof(vk_settings_blob_t) == 12, "vk_settings_blob_t layout changed");

static uint8_t s_usb_audio_mode = VK_USB_AUDIO_MODE_OFF;    /* 本次开机生效模式(0/1) */
static uint8_t s_usb_audio_pref = VK_USB_AUDIO_MODE_AUTO;   /* Flash 中的偏好(0/1/2) */
static uint8_t s_post_ota_bt_once = 0;                      /* Flash 中未消费的 OTA 重启回蓝牙标志 */

static uint32_t settings_check(const vk_settings_blob_t *b)
{
    return (b->magic ^ 0xA5C35A3Cu) + ((uint32_t)b->version << 8) + b->usb_audio_mode;
}

/* 把偏好与一次性 OTA 标志写入 Flash 并回读校验；成功才更新内存状态 */
static int settings_persist(uint8_t pref, uint8_t post_ota_bt_once)
{
    vk_settings_blob_t b;
    memset(&b, 0, sizeof(b));
    b.magic = VK_SETTINGS_MAGIC;
    b.version = VK_SETTINGS_VERSION;
    b.usb_audio_mode = pref;
    b.post_ota_bt_once = post_ota_bt_once ? 1 : 0;
    b.check = settings_check(&b);

    rt_flash_erase(VK_SETTINGS_FLASH_ADDR, VK_SETTINGS_PAGE_SIZE);
    rt_flash_write(VK_SETTINGS_FLASH_ADDR, (const uint8_t *)&b, sizeof(b));

    vk_settings_blob_t rb;
    memset(&rb, 0, sizeof(rb));
    rt_flash_read(VK_SETTINGS_FLASH_ADDR, (uint8_t *)&rb, sizeof(rb));
    if (rb.magic != VK_SETTINGS_MAGIC || rb.version != VK_SETTINGS_VERSION ||
        rb.usb_audio_mode != pref || rb.post_ota_bt_once != (uint8_t)(post_ota_bt_once ? 1 : 0) ||
        rb.check != settings_check(&rb)) {
        rt_kprintf("[VKSET] save FAILED (pref=%u ota_bt=%u)\n",
                   (unsigned)pref, (unsigned)(post_ota_bt_once ? 1 : 0));
        return -2;
    }
    s_usb_audio_pref = pref;
    s_post_ota_bt_once = post_ota_bt_once ? 1 : 0;
    rt_kprintf("[VKSET] saved: usb_audio_pref=%u post_ota_bt_once=%u\n",
               (unsigned)pref, (unsigned)s_post_ota_bt_once);
    return 0;
}

void vk_settings_init(void)
{
    vk_settings_blob_t b;
    memset(&b, 0, sizeof(b));
    rt_flash_read(VK_SETTINGS_FLASH_ADDR, (uint8_t *)&b, sizeof(b));

    if (b.magic != VK_SETTINGS_MAGIC || b.version != VK_SETTINGS_VERSION ||
        b.check != settings_check(&b) || b.usb_audio_mode > VK_USB_AUDIO_MODE_AUTO) {
        /* 首次上电 / 旧固件升级(v1) / 数据损坏：偏好=AUTO，不回写（避免每次开机擦写）。 */
        s_usb_audio_pref = VK_USB_AUDIO_MODE_AUTO;
        s_usb_audio_mode = VK_USB_AUDIO_MODE_OFF;
        s_post_ota_bt_once = 0;
        rt_kprintf("[VKSET] defaults: usb_audio_pref=AUTO (magic=0x%08x)\n", (unsigned)b.magic);
        return;
    }

    s_usb_audio_pref = b.usb_audio_mode;
    s_usb_audio_mode = (s_usb_audio_pref == VK_USB_AUDIO_MODE_ON)
                           ? VK_USB_AUDIO_MODE_ON : VK_USB_AUDIO_MODE_OFF;
    s_post_ota_bt_once = b.post_ota_bt_once ? 1 : 0;
    rt_kprintf("[VKSET] loaded: usb_audio_pref=%u post_ota_bt_once=%u\n",
               (unsigned)s_usb_audio_pref, (unsigned)s_post_ota_bt_once);
}

void vk_settings_boot_resolve_usb_audio_mode(int vbus_plugged, int boot_key_pressed)
{
    uint8_t pref = s_usb_audio_pref;
    uint8_t eff;
    uint8_t ota_bt_pending = s_post_ota_bt_once;
    uint8_t clear_ota_flag = 0;
    uint8_t new_pref = pref;

    if (ota_bt_pending) {
        /* 12-23: OTA 重启恢复 —— OTA 前处于蓝牙模式，即使此时 VBUS 仍插着(OTA 走 USB)，
         * 本次开机也回到蓝牙模式，bt_multi_boot_select 会沿用 bt_slot 的 last_slot。
         * 一次性标志，消费后清除；不改用户持久化偏好。 */
        eff = VK_USB_AUDIO_MODE_OFF;
        clear_ota_flag = 1;
    } else if (boot_key_pressed) {
        /* 12-22: 开机按住蓝牙选槽/配对键(C1-C3/L1-L3) -> 本次一定走蓝牙模式(不因插着 USB 被抢成纯 USB),
         * 也不改动用户持久化偏好 */
        eff = VK_USB_AUDIO_MODE_OFF;
    } else if (!vbus_plugged) {
        /* 没插 USB：一定是原来的蓝牙模式；把插线时显式选过的偏好清回 AUTO，
         * 这样以后插着 USB 开机能回到默认的 USB 麦克风模式。 */
        eff = VK_USB_AUDIO_MODE_OFF;
        new_pref = VK_USB_AUDIO_MODE_AUTO;
    } else {
        /* 12-22: 没按蓝牙键且插着 USB 开机 -> 直接进纯 USB 模式(原来的持久化 OFF 偏好不再阻止 USB) */
        eff = VK_USB_AUDIO_MODE_ON;
    }
    s_usb_audio_mode = eff;

    if (clear_ota_flag || new_pref != pref) {
        if (settings_persist(new_pref, 0) != 0)
            rt_kprintf("[VKSET] boot persist failed (clear_ota=%u pref=%u->%u)\n",
                       (unsigned)clear_ota_flag, (unsigned)pref, (unsigned)new_pref);
    }
    rt_kprintf("[VKSET] boot: vbus=%d key=%d pref=%u ota_bt=%u -> usb_audio_mode=%s\n",
               vbus_plugged ? 1 : 0, boot_key_pressed ? 1 : 0,
               (unsigned)s_usb_audio_pref, (unsigned)ota_bt_pending, eff ? "ON" : "OFF");
}

uint8_t vk_settings_get_usb_audio_mode(void)
{
    return s_usb_audio_mode;
}

int vk_settings_set_usb_audio_mode(uint8_t mode)
{
    if (mode != VK_USB_AUDIO_MODE_OFF && mode != VK_USB_AUDIO_MODE_ON)
        return -1;
    /* 生效模式没变且偏好已经是显式值 / AUTO 默认值：不需要擦写 Flash */
    if (mode == s_usb_audio_mode &&
        (s_usb_audio_pref == VK_USB_AUDIO_MODE_AUTO || s_usb_audio_pref == mode))
        return 0;
    if (settings_persist(mode, s_post_ota_bt_once) != 0)
        return -2;
    s_usb_audio_mode = mode;
    rt_kprintf("[VKSET] active: usb_audio_mode=%s\n", mode ? "ON" : "OFF");
    return 0;
}

void vk_settings_request_bt_after_ota(void)
{
    /* 只有当前确实运行在蓝牙模式(生效模式=0)才需要恢复；纯 USB 麦克风模式 OTA 后保持 USB。 */
    if (s_usb_audio_mode == VK_USB_AUDIO_MODE_ON) {
        rt_kprintf("[VKSET] post-OTA: stay USB mode (no flag)\n");
        return;
    }
    if (s_post_ota_bt_once) {
        rt_kprintf("[VKSET] post-OTA: bt-once flag already set\n");
        return;
    }
    if (settings_persist(s_usb_audio_pref, 1) != 0) {
        rt_kprintf("[VKSET] post-OTA: set bt-once flag FAILED\n");
        return;
    }
    rt_kprintf("[VKSET] post-OTA: next boot -> BT mode (last bt slot)\n");
}