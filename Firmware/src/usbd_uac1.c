#include "usbd_core.h"
#include "usbd_uac1.h"
#include "usb_audio.h"
#include <string.h>

/* UAC1 class-specific request codes */
#define UAC_SET_CUR             0x01
#define UAC_GET_CUR             0x81
#define UAC_GET_MIN             0x82
#define UAC_GET_MAX             0x83
#define UAC_GET_RES             0x84

/* wIndex: high byte = Entity ID (FU = 2), low byte = Interface (AC = 0) -> 0x0200.
 * (v1.3.62 前误写成 0x0202，是旧的 AC 接口=2 布局遗留；现在 AC 是接口 0，
 *   Windows 发来的 FU 请求 wIndex=0x0200 会被旧判断 STALL。) */
#define UAC_FU_ENTITY_ID        2u
#define UAC_FU_WINDEX_MASK      0xFF00u  /* 只校验 Entity ID，接口号由核心分发保证 */

#define UAC_EP_SF_WVALUE        0x0100u  /* CS=1 SAMPLING_FREQ_CONTROL, ep 0 */

USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX static uint8_t s_iso_pkt[USBD_UAC1_FRAME_BYTES];

static volatile uint8_t s_stream_on = 0;
static volatile uint8_t s_suspended = 0;
static volatile uint32_t s_tx_err = 0;

static struct usbd_interface s_ac_intf;
static struct usbd_interface s_as_intf;
static struct usbd_endpoint s_uac_in_ep;

static void uac1_pump_next(uint8_t busid)
{
    vk_usb_audio_pcm_pull((int16_t *)s_iso_pkt, USBD_UAC1_FRAME_SAMPLES);
    int r = usbd_ep_start_write(busid, USBD_UAC1_EP_IN, s_iso_pkt, USBD_UAC1_FRAME_BYTES);
    if (r != 0)
        s_tx_err++;
}

static void uac1_stream_start(uint8_t busid)
{
    if (s_stream_on)
        return;
    s_stream_on = 1;
    vk_usb_audio_on_stream_state(1);
    rt_kprintf("[UAC] stream start\n");
    /* 先装一帧；后续每完成一帧就在 IN 完成回调里续下一帧，天然 1 帧/ms。 */
    uac1_pump_next(busid);
}

static void uac1_stream_stop(void)
{
    if (!s_stream_on)
        return;
    s_stream_on = 0;
    vk_usb_audio_on_stream_state(0);
    rt_kprintf("[UAC] stream stop\n");
}

/* Feature Unit selector numbers (wValue high byte)：1=Mute, 2=Volume */
#define UAC_FU_SEL_MUTE         1u
#define UAC_FU_SEL_VOLUME       2u

static int uac1_ac_request_impl(uint8_t busid, struct usb_setup_packet *setup, uint8_t **data, uint32_t *len)
{
    (void)busid;
    if ((setup->wIndex & UAC_FU_WINDEX_MASK) != (UAC_FU_ENTITY_ID << 8))
        return -1;

    const uint8_t sel = (uint8_t)(setup->wValue >> 8);
    const uint8_t ch  = (uint8_t)(setup->wValue & 0xFF);
    const uint8_t req = setup->bRequest;
    if (ch > 1)
        return -1;

    if (sel == UAC_FU_SEL_MUTE) {
        if (req == UAC_SET_CUR) {
            if (setup->wLength < 1 || *data == NULL)
                return -1;
            vk_usb_audio_set_host_mute(((*data)[0] != 0) ? 1 : 0);
            return 0;
        }
        uint8_t v;
        switch (req) {
        case UAC_GET_CUR: v = vk_usb_audio_get_host_mute() ? 1 : 0; break;
        case UAC_GET_MIN: v = 0; break;
        case UAC_GET_MAX:
        case UAC_GET_RES: v = 1; break;
        default: return -1;
        }
        (*data)[0] = v;
        *len = 1;
        return 0;
    }

    if (sel == UAC_FU_SEL_VOLUME) {
        if (req == UAC_SET_CUR) {
            if (setup->wLength < 2 || *data == NULL)
                return -1;
            int16_t vol = (int16_t)((uint16_t)(*data)[0] | ((uint16_t)(*data)[1] << 8));
            vk_usb_audio_set_host_volume(vol);
            return 0;
        }
        int16_t v;
        switch (req) {
        case UAC_GET_CUR: v = vk_usb_audio_get_host_volume(); break;
        case UAC_GET_MIN: v = VK_USB_AUDIO_VOL_MIN_Q8; break;
        case UAC_GET_MAX: v = VK_USB_AUDIO_VOL_MAX_Q8; break;
        case UAC_GET_RES: v = VK_USB_AUDIO_VOL_RES_Q8; break;
        default: return -1;
        }
        (*data)[0] = (uint8_t)((uint16_t)v & 0xFF);
        (*data)[1] = (uint8_t)(((uint16_t)v >> 8) & 0xFF);
        *len = 2;
        return 0;
    }

    return -1;
}

static int uac1_as_request_impl(uint8_t busid, struct usb_setup_packet *setup, uint8_t **data, uint32_t *len)
{
    (void)busid;
    uint8_t req = setup->bRequest;

    /* 采样率控制请求：wIndex = 端点地址 0x87，wValue = 0x0100 */
    if (setup->wValue != UAC_EP_SF_WVALUE || (setup->wIndex & 0xFFu) != USBD_UAC1_EP_IN)
        return -1;

    switch (req) {
    case UAC_SET_CUR: {
        if (setup->wLength < 3 || *data == NULL)
            return -1;
        uint32_t rate = (uint32_t)(*data)[0] | ((uint32_t)(*data)[1] << 8) | ((uint32_t)(*data)[2] << 16);
        if (rate != USBD_UAC1_RATE_HZ)
            return -1;   /* 仅支持 USBD_UAC1_RATE_HZ，其它速率 STALL（不改变当前流） */
        return 0;
    }
    case UAC_GET_CUR:
    case UAC_GET_MIN:
    case UAC_GET_MAX: {
        uint32_t rate = USBD_UAC1_RATE_HZ;
        (*data)[0] = (uint8_t)(rate & 0xFFu);
        (*data)[1] = (uint8_t)((rate >> 8) & 0xFFu);
        (*data)[2] = (uint8_t)((rate >> 16) & 0xFFu);
        *len = 3;
        return 0;
    }
    case UAC_GET_RES: {
        (*data)[0] = 0;
        (*data)[1] = 0;
        (*data)[2] = 0;
        *len = 3;
        return 0;
    }
    default:
        return -1;
    }
}

/* 调试：把每个 UAC 类请求的结果打到日志(COM4)，便于定位 Windows usbaudio 启动失败 */
static int uac1_ac_request(uint8_t busid, struct usb_setup_packet *setup, uint8_t **data, uint32_t *len)
{
    int rc = uac1_ac_request_impl(busid, setup, data, len);
    rt_kprintf("[UAC] AC bm=%02x req=%02x val=%04x idx=%04x len=%u -> %d\n",
               setup->bmRequestType, setup->bRequest, setup->wValue,
               setup->wIndex, setup->wLength, rc);
    return rc;
}

static int uac1_as_request(uint8_t busid, struct usb_setup_packet *setup, uint8_t **data, uint32_t *len)
{
    int rc = uac1_as_request_impl(busid, setup, data, len);
    rt_kprintf("[UAC] AS bm=%02x req=%02x val=%04x idx=%04x len=%u -> %d\n",
               setup->bmRequestType, setup->bRequest, setup->wValue,
               setup->wIndex, setup->wLength, rc);
    return rc;
}

static void uac1_notify(uint8_t busid, uint8_t event, void *arg)
{
    if (arg != RT_NULL) {
        const struct usb_interface_descriptor *ld = (const struct usb_interface_descriptor *)arg;
        rt_kprintf("[UAC] notify ev=%u iface=%u alt=%u\n", event, ld->bInterfaceNumber, ld->bAlternateSetting);
    } else {
        rt_kprintf("[UAC] notify ev=%u arg=null\n", event);
    }
    switch (event) {
    case USBD_EVENT_SET_INTERFACE: {
        if (arg != NULL) {
            /* 核心对 alt0/alt1 都会传入匹配到的接口描述符指针：
             * alt0 也有接口描述符（无端点），不能把 NULL 当作 alt0 判据。 */
            const struct usb_interface_descriptor *d = (const struct usb_interface_descriptor *)arg;
            if (d->bInterfaceNumber == USBD_UAC1_AS_IFACE) {
                if (d->bAlternateSetting == 1)
                    uac1_stream_start(busid);
                else
                    uac1_stream_stop();
            }
        } else {
            /* 兜底：个别路径无描述符指针时按停止处理（幂等）。 */
            uac1_stream_stop();
        }
        break;
    }
    case USBD_EVENT_CONFIGURED:
    case USBD_EVENT_RESET:
    case USBD_EVENT_DEINIT:
        s_suspended = 0;
        uac1_stream_stop();
        break;
    case USBD_EVENT_SUSPEND:
        s_suspended = 1;
        break;
    case USBD_EVENT_RESUME:
        s_suspended = 0;
        break;
    default:
        break;
    }
}

static void uac1_ep_in_complete(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    (void)ep;
    (void)nbytes;
    if (!s_stream_on)
        return;
    uac1_pump_next(busid);
}

void usbd_uac1_init(uint8_t busid, uintptr_t reg_base)
{
    (void)reg_base;
    s_stream_on = 0;
    s_suspended = 0;
    s_tx_err = 0;

    memset(&s_ac_intf, 0, sizeof(s_ac_intf));
    memset(&s_as_intf, 0, sizeof(s_as_intf));
    memset(&s_uac_in_ep, 0, sizeof(s_uac_in_ep));

    s_ac_intf.class_interface_handler = uac1_ac_request;
    s_as_intf.class_endpoint_handler = uac1_as_request;
    s_as_intf.notify_handler = uac1_notify;

    s_uac_in_ep.ep_addr = USBD_UAC1_EP_IN;
    s_uac_in_ep.ep_cb = uac1_ep_in_complete;

    /* 注册顺序决定 intf_num：CDC 0/1 之后依次为 AC=2、AS=3。 */
    usbd_add_interface(busid, &s_ac_intf);
    usbd_add_interface(busid, &s_as_intf);
    usbd_add_endpoint(busid, &s_uac_in_ep);
    rt_kprintf("[UAC] init ok ep=0x%02x mps=%u\n", USBD_UAC1_EP_IN, USBD_UAC1_EP_MPS);
}

uint8_t usbd_uac1_is_stream_on(void)
{
    return s_stream_on;
}

uint8_t usbd_uac1_is_suspended(void)
{
    return s_suspended;
}
