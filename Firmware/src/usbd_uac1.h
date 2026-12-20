#ifndef __USBD_UAC1_H__
#define __USBD_UAC1_H__

#include <stdint.h>

/*
 * 最小 USB Audio Class 1.0 麦克风设备类（仅录音 / ISO IN）。
 *
 * 拓扑（与 TinyUSB/Arduino-ESP32 TUD_AUDIO10_MICROPHONE_DESCRIPTOR 最小拓扑一致）：
 *   Input Terminal(Mic, ID1) -> Output Terminal(USB Streaming, ID2)
 *   -> AS Interface 3 alt1 -> EP 0x87
 *   无 Feature Unit（避免 Windows usbaudio.sys 对 FU 控制位/长度的校验分支）。
 *
 * 复合设备接口编号（与 dfu_device.c 中 CDC 接口 0/1 顺序对应）：
 *   0 = AudioControl
 *   1 = AudioStreaming (alt0 零带宽 / alt1 48kHz mono 16bit ISO IN 96B/1ms)
 *   ※ v1.3.54 起把 Audio 功能放到最前面(接口 0/1)、CDC 顺延到 2/3：
 *     复合设备里若 Audio 不是首功能，usbccgp 给子 PDO 的描述符会重排接口号而
 *     不会改写 AC header 里的 baInterfaceNr，usbaudio.sys 解析失败 Code 10。
 *
 * 采样率固定 32 kHz、单声道、16 bit、ISO IN（每 1 ms 一帧 64 字节）。
 * ★ v1.3.86 根因：SF32LB52 MUSB 每个端点的 TX FIFO 只有 64 字节（只读固定分配）。
 *   48k mono 需要 96B/帧，写入 96B 时从第 65 字节起覆盖 FIFO 头部，主机收到的包变成
 *   [前32B][中32B][重复前32B] —— 每帧只推进 32 个新样本、末尾 16 样本重复，造成周期性
 *   1kHz 级谐波失真（"像失真/发闷/一炸一炸"）。改为 32k mono = 64B/帧，正好不超 FIFO。 */
#define USBD_UAC1_AC_IFACE          0u
#define USBD_UAC1_AS_IFACE          1u
#define USBD_UAC1_EP_IN             0x87u
#define USBD_UAC1_EP_MPS            64u
#define USBD_UAC1_RATE_HZ           32000u
#define USBD_UAC1_FRAME_SAMPLES     32u
#define USBD_UAC1_FRAME_BYTES       64u

/* 整段 UAC 描述符：IAD(8) + AC iface(9) + AC header(9) + IT(12) + FU(9) + OT(9)
 *   + AS alt0(9) + AS alt1[iface(9)+general(7)+fmt(11)+ep(9)+cs(7)] = 108B
 * IAD 必须紧挨在 AC 接口(该功能第一个接口)之前：Windows 靠它把 AC(0)+AS(1)
 * 归为一个 Audio 功能；否则复合设备里只会出现 CDC 串口、没有麦克风。
 * ★ Windows usbccgp 会给子功能驱动一份“部分配置描述符”：只含本功能的接口
 *   (此处 bNumInterfaces=2)，接口号保留原值。usbaudio.sys 校验
 *   1 + bInCollection == bNumInterfaces，故 AC header 必须 bInCollection=1、
 *   baInterfaceNr[0]=AS 接口号(1)。 (v1.3.55 曾把 CDC 接口伪装成 AS 并列进
 *   baInterfaceNr 试图通过整份描述符校验，结果破坏 CDC 的 usbser 绑定，已回退。)
 * ★ v1.3.62: 布局逐字节对齐 SiFli-SDK v2.5.2 官方可工作示例
 *   example/cherusb/device/audio_v1_mic（CherryUSB AUDIO_AC / AUDIO_AS 宏生成）：
 *   IAD bFunctionSubClass=0x01(AudioControl)、AC header wTotalLength=39(0x27)、
 *   IT(ID1) -> Feature Unit(ID2, bmaControls={0x03,0x03} 主通道+ch1 Mute|Volume)
 *   -> OT(ID3, source=2)、AS General bTerminalLink=3、CS EP bLockDelayUnits=0/wLockDelay=0。
 * ★ v1.3.63 根因修复（Code 10 / 0xC0000182）：AS 接口 alt0/alt1 的 bInterfaceClass
 *   之前误写成 0x0A(CDC Data，疑似从 CDC 描述符复制)，应为 0x01(Audio)。
 *   Windows usbaudio.sys!USBParseCreateInterfaceList 按 AC header 的 baInterfaceNr[0]=1
 *   找 InterfaceClass=1(Audio)+InterfaceSubClass=2(AudioStreaming) 找不到 → 返回 0xC0000182。 */
#define USBD_UAC1_DESC_TOTAL_LEN    108u

#define USBD_UAC1_IAD_DESC_BYTES \
    /* Interface Association: first iface 0, count 2, class Audio(0x01), sub AudioControl(0x01), proto 0 */ \
    0x08, 0x0B, 0x00, 0x02, 0x01, 0x01, 0x00, 0x00

#define USBD_UAC1_AC_DESC_BYTES \
    /* AudioControl Interface (iface 0, alt 0, 0 EP) */ \
    0x09, 0x04, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, \
    /* AC Header: bcdADC=1.00, wTotalLength=39 (9+12+9+9), bInCollection=1 -> AS iface 1 */ \
    0x09, 0x24, 0x01, 0x00, 0x01, 0x27, 0x00, 0x01, 0x01, \
    /* Input Terminal ID1: Microphone 0x0201, 1 channel, wChannelConfig=0x0000, iTerminal=0 */ \
    0x0C, 0x24, 0x02, 0x01, 0x01, 0x02, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, \
    /* Feature Unit ID2: source ID1, bControlSize=1, bmaControls(0)=0x03 Mute|Volume,
     * bmaControls(1)=0x03 Mute|Volume, iFeature=0 (9 bytes) */ \
    0x09, 0x24, 0x06, 0x02, 0x01, 0x01, 0x03, 0x03, 0x00, \
    /* Output Terminal ID3: USB Streaming 0x0101, source ID2 (Feature Unit) */ \
    0x09, 0x24, 0x03, 0x03, 0x01, 0x01, 0x00, 0x02, 0x00

#define USBD_UAC1_AS_ALT0_DESC_BYTES \
    /* AudioStreaming Interface alt 0 (zero-bandwidth): class Audio(0x01), sub AudioStreaming(0x02) */ \
    0x09, 0x04, 0x01, 0x00, 0x00, 0x01, 0x02, 0x00, 0x00

#define USBD_UAC1_AS_ALT1_DESC_BYTES \
    /* AudioStreaming Interface alt 1, 1 EP: class Audio(0x01), sub AudioStreaming(0x02) */ \
    0x09, 0x04, 0x01, 0x01, 0x01, 0x01, 0x02, 0x00, 0x00, \
    /* AS General: terminal link 3 (Output Terminal), bDelay=1, wFormatTag=PCM */ \
    0x07, 0x24, 0x01, 0x03, 0x01, 0x01, 0x00, \
    /* Type I Format: 1ch, 2B subframe, 16bit, 1 discrete rate: 32000 (0x00007D00) */ \
    0x0B, 0x24, 0x02, 0x01, 0x01, 0x02, 0x10, 0x01, 0x00, 0x7D, 0x00, \
    /* Standard AS Isochronous Audio Data Endpoint: 必须 9 字节(UAC1 规范在标准
     * 端点 7 字节后附加 bRefresh + bSynchAddress)；写 7 字节会被 usbaudio.sys
     * 判为配置非法 → 设备启动 Code 10 / STATUS_DEVICE_CONFIGURATION_ERROR (0xC0000182)。
     * ISO IN EP 0x87: ISO+async+data(0x05), 64B, 1ms, bRefresh=0, bSynchAddress=0 */ \
    0x09, 0x05, 0x87, 0x05, 0x40, 0x00, 0x01, 0x00, 0x00, \
    /* CS EP General: D0=Sampling Frequency Control, bLockDelayUnits=0, wLockDelay=0 (同官方示例) */ \
    0x07, 0x25, 0x01, 0x01, 0x00, 0x00, 0x00

#define USBD_UAC1_DESC_BYTES \
    USBD_UAC1_IAD_DESC_BYTES, \
    USBD_UAC1_AC_DESC_BYTES, \
    USBD_UAC1_AS_ALT0_DESC_BYTES, \
    USBD_UAC1_AS_ALT1_DESC_BYTES

void usbd_uac1_init(uint8_t busid, uintptr_t reg_base);
uint8_t usbd_uac1_is_stream_on(void);
uint8_t usbd_uac1_is_suspended(void);

#endif /* __USBD_UAC1_H__ */
