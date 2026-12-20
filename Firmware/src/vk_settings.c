#include "vk_settings.h"
#include "rtthread.h"
#include "drv_flash.h"
#include <string.h>

#define VK_SETTINGS_MAGIC      0x564B5345u   /* "VKSE" */
#define VK_SETTINGS_VERSION    1u
#define VK_SETTINGS_FLASH_ADDR 0x1232C000u   /* 独立 4KB 页，见 vk_settings.h 布局说明 */
#define VK_SETTINGS_PAGE_SIZE  4096u

typedef struct {
    uint32_t magic;
    uint8_t  version;
    uint8_t  usb_audio_mode;
    uint8_t  reserved[2];
    uint32_t check;
} vk_settings_blob_t;

_Static_assert(sizeof(vk_settings_blob_t) == 12, "vk_settings_blob_t layout changed");

static uint8_t s_usb_audio_mode = VK_USB_AUDIO_MODE_OFF;

static uint32_t settings_check(const vk_settings_blob_t *b)
{
    return (b->magic ^ 0xA5C35A3Cu) + ((uint32_t)b->version << 8) + b->usb_audio_mode;
}

void vk_settings_init(void)
{
    vk_settings_blob_t b;
    memset(&b, 0, sizeof(b));
    rt_flash_read(VK_SETTINGS_FLASH_ADDR, (uint8_t *)&b, sizeof(b));

    if (b.magic != VK_SETTINGS_MAGIC || b.version != VK_SETTINGS_VERSION ||
        b.check != settings_check(&b) ||
        (b.usb_audio_mode != VK_USB_AUDIO_MODE_OFF && b.usb_audio_mode != VK_USB_AUDIO_MODE_ON)) {
        /* 首次上电 / 旧固件升级 / 数据损坏：默认关，不回写（避免每次开机擦写）。 */
        s_usb_audio_mode = VK_USB_AUDIO_MODE_OFF;
        rt_kprintf("[VKSET] defaults: usb_audio_mode=OFF (magic=0x%08x)\n", (unsigned)b.magic);
        return;
    }

    s_usb_audio_mode = b.usb_audio_mode;
    rt_kprintf("[VKSET] loaded: usb_audio_mode=%s\n", s_usb_audio_mode ? "ON" : "OFF");
}

uint8_t vk_settings_get_usb_audio_mode(void)
{
    return s_usb_audio_mode;
}

int vk_settings_set_usb_audio_mode(uint8_t mode)
{
    if (mode != VK_USB_AUDIO_MODE_OFF && mode != VK_USB_AUDIO_MODE_ON)
        return -1;
    if (mode == s_usb_audio_mode)
        return 0;

    vk_settings_blob_t b;
    memset(&b, 0, sizeof(b));
    b.magic = VK_SETTINGS_MAGIC;
    b.version = VK_SETTINGS_VERSION;
    b.usb_audio_mode = mode;
    b.check = settings_check(&b);

    rt_flash_erase(VK_SETTINGS_FLASH_ADDR, VK_SETTINGS_PAGE_SIZE);
    rt_flash_write(VK_SETTINGS_FLASH_ADDR, (const uint8_t *)&b, sizeof(b));

    vk_settings_blob_t rb;
    memset(&rb, 0, sizeof(rb));
    rt_flash_read(VK_SETTINGS_FLASH_ADDR, (uint8_t *)&rb, sizeof(rb));
    if (rb.magic != VK_SETTINGS_MAGIC || rb.version != VK_SETTINGS_VERSION ||
        rb.usb_audio_mode != mode || rb.check != settings_check(&rb)) {
        rt_kprintf("[VKSET] save FAILED (mode=%u)\n", (unsigned)mode);
        return -2;
    }

    s_usb_audio_mode = mode;
    rt_kprintf("[VKSET] saved: usb_audio_mode=%s\n", mode ? "ON" : "OFF");
    return 0;
}
