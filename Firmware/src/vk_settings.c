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
    uint8_t  reserved[2];
    uint32_t check;
} vk_settings_blob_t;

_Static_assert(sizeof(vk_settings_blob_t) == 12, "vk_settings_blob_t layout changed");

static uint8_t s_usb_audio_mode = VK_USB_AUDIO_MODE_OFF;    /* 本次开机生效模式(0/1) */
static uint8_t s_usb_audio_pref = VK_USB_AUDIO_MODE_AUTO;   /* Flash 中的偏好(0/1/2) */

static uint32_t settings_check(const vk_settings_blob_t *b)
{
    return (b->magic ^ 0xA5C35A3Cu) + ((uint32_t)b->version << 8) + b->usb_audio_mode;
}

/* 把偏好写入 Flash 并回读校验；成功才更新 s_usb_audio_pref */
static int settings_persist(uint8_t pref)
{
    vk_settings_blob_t b;
    memset(&b, 0, sizeof(b));
    b.magic = VK_SETTINGS_MAGIC;
    b.version = VK_SETTINGS_VERSION;
    b.usb_audio_mode = pref;
    b.check = settings_check(&b);

    rt_flash_erase(VK_SETTINGS_FLASH_ADDR, VK_SETTINGS_PAGE_SIZE);
    rt_flash_write(VK_SETTINGS_FLASH_ADDR, (const uint8_t *)&b, sizeof(b));

    vk_settings_blob_t rb;
    memset(&rb, 0, sizeof(rb));
    rt_flash_read(VK_SETTINGS_FLASH_ADDR, (uint8_t *)&rb, sizeof(rb));
    if (rb.magic != VK_SETTINGS_MAGIC || rb.version != VK_SETTINGS_VERSION ||
        rb.usb_audio_mode != pref || rb.check != settings_check(&rb)) {
        rt_kprintf("[VKSET] save FAILED (pref=%u)\n", (unsigned)pref);
        return -2;
    }
    s_usb_audio_pref = pref;
    rt_kprintf("[VKSET] saved: usb_audio_pref=%u\n", (unsigned)pref);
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
        rt_kprintf("[VKSET] defaults: usb_audio_pref=AUTO (magic=0x%08x)\n", (unsigned)b.magic);
        return;
    }

    s_usb_audio_pref = b.usb_audio_mode;
    s_usb_audio_mode = (s_usb_audio_pref == VK_USB_AUDIO_MODE_ON)
                           ? VK_USB_AUDIO_MODE_ON : VK_USB_AUDIO_MODE_OFF;
    rt_kprintf("[VKSET] loaded: usb_audio_pref=%u\n", (unsigned)s_usb_audio_pref);
}

void vk_settings_boot_resolve_usb_audio_mode(int vbus_plugged, int boot_key_pressed)
{
    uint8_t pref = s_usb_audio_pref;
    uint8_t eff;

    if (boot_key_pressed) {
        /* 12-22: 开机按住蓝牙选槽/配对键(C1-C3/L1-L3) -> 本次一定走蓝牙模式(不因插着 USB 被抢成纯 USB),
         * 也不改动用户持久化偏好 */
        eff = VK_USB_AUDIO_MODE_OFF;
    } else if (!vbus_plugged) {
        /* 没插 USB：一定是原来的蓝牙模式；把插线时显式选过的偏好清回 AUTO，
         * 这样以后插着 USB 开机能回到默认的 USB 麦克风模式。 */
        eff = VK_USB_AUDIO_MODE_OFF;
        if (pref != VK_USB_AUDIO_MODE_AUTO) {
            if (settings_persist(VK_USB_AUDIO_MODE_AUTO) != 0)
                rt_kprintf("[VKSET] reset pref->AUTO failed\n");
        }
    } else {
        /* 12-22: 没按蓝牙键且插着 USB 开机 -> 直接进纯 USB 模式(原来的持久化 OFF 偏好不再阻止 USB) */
        eff = VK_USB_AUDIO_MODE_ON;
        (void)pref;
    }
    s_usb_audio_mode = eff;
    rt_kprintf("[VKSET] boot: vbus=%d key=%d pref=%u -> usb_audio_mode=%s\n",
               vbus_plugged ? 1 : 0, boot_key_pressed ? 1 : 0,
               (unsigned)s_usb_audio_pref, eff ? "ON" : "OFF");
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
    if (settings_persist(mode) != 0)
        return -2;
    s_usb_audio_mode = mode;
    rt_kprintf("[VKSET] active: usb_audio_mode=%s\n", mode ? "ON" : "OFF");
    return 0;
}