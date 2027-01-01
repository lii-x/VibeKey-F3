#ifndef __APP_SELFHEAL_H__
#define __APP_SELFHEAL_H__

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 开机 app 镜像自检 + 自愈（bootloader 不动）。
 *
 * 返回：
 *   0  = 镜像正常，或没有可用的 DFU 源（跳过）
 *  -1  = 镜像 CRC 不一致且重试次数用尽；调用方应进入 USB+OTA 安全模式
 *
 * 正常流程：
 *   1. 读 DFU 区头（magic/size）和尾部 CRC；
 *   2. 用前 64KB 比对确认 DFU 源就是当前 app 的同一份镜像（防止把旧镜像装回去）；
 *   3. 计算 app 区 CRC32，和 DFU 尾部 CRC 比对；
 *   4. 不一致时，把 DFU 区第一个 4KB 扇区读回、改回 OTA magic、原样写回，然后重启，
 *      让旧 bootloader 重新把 DFU 镜像复制到 app 区；
 *   5. 重试次数存 RTC backup，连续失败则返回 -1，由 main 进入安全模式。
 *
 * 设计约束：
 *   - 只改 DFU 区（0x121A0000）的第一个扇区，不擦写正在运行的 app 区；
 *   - 不依赖 bootloader 新增任何代码，旧 bootloader 就能重拷；
 *   - 重试次数用 RTC backup 保存，掉电后可能清零，最坏是多试几次，不会死循环。
 */
int vk_selfheal_check(void);

#ifdef __cplusplus
}
#endif

#endif /* __APP_SELFHEAL_H__ */
