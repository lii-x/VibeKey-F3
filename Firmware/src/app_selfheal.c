/*
 * app_selfheal.c — 开机 app 镜像自检 + 自愈（不修改 bootloader）
 *
 * 背景
 * ----
 * 现场发现：同版本 OTA 后，部分设备启动到 BLE 初始化时在 appm_add_svc:539 断言。
 * 反汇编确认该断言要求 appm_add_svc_func_list[0] == NULL，也就是 app 镜像
 * 0x1211EEE4 处被读成 0。该地址在 1,099,688 字节镜像的 95% 处，属于尾部扇区。
 *
 * bootloader 的 OTA 安装代码（Firmware/bootloader/board/main.c）在把 DFU 区
 * 复制到 app 区时忽略了 g_flash_erase()/g_flash_write() 的返回值，复制完也不校验，
 * 尾部某个 4KB 页写失败就会留下“前半段新、尾部 0/旧”的混合镜像。
 *
 * 本模块在 app 启动早期（BLE 初始化之前）做：
 *   1. 读 DFU 区头 + 尾部 CRC；
 *   2. 用前 64KB 比对，确认 DFU 源就是当前 app 的同一份镜像（防止误装旧镜像）；
 *   3. 计算 app 区 CRC32，和 DFU 尾部 CRC 比对；
 *   4. 不一致时，把 DFU 区第一个 4KB 扇区读回、把 magic 改回 OTA_MAGIC、原样写回，
 *      然后 NVIC_SystemReset()，让旧 bootloader 重新复制整份镜像；
 *   5. 重试次数存 RTC backup，连续失败返回 -1，由 main 进入 USB+OTA 安全模式。
 *
 * 为什么只改 DFU 区
 * -----------------
 * app 正在从 0x12020000 运行，直接擦写 app 区可能擦到正在执行的代码；
 * 而 DFU 区（0x121A0000）只是 OTA 源镜像，不参与执行，改它的第一个扇区是安全的。
 * 旧 bootloader 只认 DFU 区开头的 magic，所以“改回 magic”就能让它重拷，不需要
 * 给 bootloader 增加任何代码。
 *
 * 注意
 * ----
 * - DFU 区第一个扇区 = 8 字节头 + 前 4088 字节固件体；重写时必须原样保留，
 *   否则 bootloader 复制出来的镜像开头就坏了。
 * - 如果重写这个扇区时掉电，DFU 源镜像的开头会损坏，但当前 app 仍在运行；
 *   下次启动自检会因 size/CRC 无效而跳过，不会变砖，只是需要重新 OTA。
 * - 重试次数用 RTC backup（index 6，枚举里未使用）；掉电后可能清零，最坏是
 *   多试几次，不会死循环。
 */

#include <rtthread.h>
#include <stdint.h>
#include "bf0_hal.h"
#include "bf0_hal_hlp.h"
#include "drv_flash.h"
#include "app_selfheal.h"

/* ---- 与 dfu_device.c / bootloader 保持一致的 flash 布局 ---- */
#define VK_APP_BASE             0x12020000UL   /* HCPU_FLASH_CODE_START_ADDR */
#define VK_APP_REGION_SIZE      0x00180000UL   /* HCPU_FLASH_CODE_SIZE */
#define VK_DFU_BASE             0x121A0000UL   /* DFU_DOWNLOAD_REGION_START_ADDR */
#define VK_DFU_MAX_BODY         (0x00180000UL - 0x1000UL)
#define VK_OTA_MAGIC            0x4F544100UL   /* "OTA\0" */
#define VK_DFU_HDR_SIZE         8UL            /* magic + fw_size */
#define VK_DFU_SECTOR_SIZE      4096UL
#define VK_MATCH_PREFIX         0x10000UL      /* 64KB：确认 DFU 源与当前 app 同源 */
#define VK_SAFE_REPAIR_OFFSET   0x000E0000UL   /* 只原地修 >= 0x120E0000 的尾部：
                                                * 这一段之上没有自愈代码/flash 驱动/
                                                * memcpy/malloc（它们都在 0x120D 以下），
                                                * 擦写不会踩到正在执行的代码。 */

/* ---- 重试状态 ---- */
#define VK_SIG_BACKUP_IDX       5              /* 当前镜像签名：换固件时重置重试计数 */
#define VK_SELFHEAL_BACKUP_IDX  6              /* RTC backup 枚举里 5/6 未使用 */
#define VK_RETRY_MAGIC          0x53460000UL   /* "SF" + 16 位重试次数 */
#define VK_MAX_RETRY            3

static uint8_t  s_dfu_sector[VK_DFU_SECTOR_SIZE] __attribute__((aligned(4)));
static uint32_t s_repair_fail_off;
static int      s_repair_fail_step;   /* 1=erase, 2=write, 3=verify */

extern const char *vk_fw_version(void);

/* 确认 DFU 源镜像里含有“当前运行 app 的版本号”。
 * 仅靠前 64KB 比对不够：1.3.4 和 1.3.5 的前 64KB 可能完全相同，但版本号不同。
 * 如果 sftool 刚烧了新 app、DFU 区还留着旧版本，前 64KB 会误判为同源，
 * 自愈就会把旧镜像装回去。这里用版本号做第二道闸。 */
static int vk_dfu_has_running_version(const uint8_t *src, uint32_t size)
{
    const char *ver = vk_fw_version();
    uint32_t vlen = 0;

    if (!ver)
        return 0;
    while (vlen < 32 && ver[vlen])
        vlen++;
    if (vlen < 3 || vlen >= 32)
        return 0;

    for (uint32_t i = 0; i + vlen <= size; i++)
    {
        uint32_t k = 0;
        while (k < vlen && src[i + k] == (uint8_t)ver[k])
            k++;
        if (k == vlen)
            return 1;
    }
    return 0;
}

/* 直接按字节读 32 位，避免非对齐访问/编译器生成 memcpy */
static uint32_t vk_rd32(uint32_t addr)
{
    const uint8_t *p = (const uint8_t *)addr;
    return (uint32_t)p[0]
           | ((uint32_t)p[1] << 8)
           | ((uint32_t)p[2] << 16)
           | ((uint32_t)p[3] << 24);
}

/* 把 DFU 区第一个扇区读回、改回 magic、写回。
 * 只返回 0 成功；失败时调用方进入安全模式（不要继续启动 BLE）。 */
static int vk_rearm_ota_magic(void)
{
    const uint8_t *dfu = (const uint8_t *)VK_DFU_BASE;

    /* 先把整个扇区（头 + 前 4088 字节固件体）保存到 RAM */
    for (uint32_t i = 0; i < VK_DFU_SECTOR_SIZE; i++)
        s_dfu_sector[i] = dfu[i];

    /* 只改头 4 字节；size 字段和固件体原样保留 */
    s_dfu_sector[0] = (uint8_t)(VK_OTA_MAGIC & 0xFFU);
    s_dfu_sector[1] = (uint8_t)((VK_OTA_MAGIC >> 8) & 0xFFU);
    s_dfu_sector[2] = (uint8_t)((VK_OTA_MAGIC >> 16) & 0xFFU);
    s_dfu_sector[3] = (uint8_t)((VK_OTA_MAGIC >> 24) & 0xFFU);

    if (rt_flash_erase(VK_DFU_BASE, (int)VK_DFU_SECTOR_SIZE) != 0)
    {
        rt_kprintf("[SELFHEAL] re-arm: erase DFU sector failed\n");
        return -1;
    }

    if (rt_flash_write(VK_DFU_BASE, s_dfu_sector, (int)VK_DFU_SECTOR_SIZE)
        != (int)VK_DFU_SECTOR_SIZE)
    {
        rt_kprintf("[SELFHEAL] re-arm: write DFU sector failed\n");
        return -1;
    }

    if (vk_rd32(VK_DFU_BASE) != VK_OTA_MAGIC)
    {
        rt_kprintf("[SELFHEAL] re-arm: verify magic failed (0x%08x)\n", vk_rd32(VK_DFU_BASE));
        return -1;
    }

    return 0;
}

/* 找到 app 区与 DFU 源第一个不一致的字节；都一致返回 size。
 * 12-31 方案A：两区基址都 4 字节对齐（app 0x12020000 / DFU 源 0x121A0008），
 * 直接按对齐 32-bit 读取比较（原 vk_rd32 每字 4 次字节读 + 函数调用，1MB 约 85ms，
 * 改直接 LDR 后预计 20~30ms）；头部/尾部不足 4 字节仍按字节。 */
static uint32_t vk_first_mismatch(const uint8_t *a, const uint8_t *b, uint32_t size)
{
    uint32_t i = 0;
    while (i < size && (((uintptr_t)(a + i) | (uintptr_t)(b + i)) & 3u))
    {
        if (a[i] != b[i])
            return i;
        i++;
    }
    for (; i + 4 <= size; i += 4)
    {
        uint32_t wa = *(const volatile uint32_t *)(const void *)(a + i);
        uint32_t wb = *(const volatile uint32_t *)(const void *)(b + i);
        if (wa != wb)
        {
            for (uint32_t k = 0; k < 4; k++)
            {
                if (a[i + k] != b[i + k])
                    return i + k;
            }
        }
    }
    for (; i < size; i++)
    {
        if (a[i] != b[i])
            return i;
    }
    return size;
}

/* 原地修复：只重写 >= first 所在扇区到镜像末尾的坏扇区。
 *
 * 为什么可以原地写：这段代码在 0x12059748（前段），rt_flash_erase/write 在 RAM，
 * memcpy/malloc/rt_kprintf 都在 0x120D 以下；而这里只擦 >= 0x120E0000 的扇区，
 * 不会擦到任何正在使用的代码。BLE/音频线程此时还没启动，也不会有 ISR 使用尾部代码。
 */
static int vk_repair_tail(uint32_t first, uint32_t size)
{
    const uint8_t *app = (const uint8_t *)VK_APP_BASE;
    const uint8_t *src = (const uint8_t *)(VK_DFU_BASE + VK_DFU_HDR_SIZE);
    uint32_t off = first & ~(VK_DFU_SECTOR_SIZE - 1);

    for (; off < size; off += VK_DFU_SECTOR_SIZE)
    {
        uint32_t chunk = (size - off) > VK_DFU_SECTOR_SIZE
                         ? VK_DFU_SECTOR_SIZE : (size - off);
        int same = 1;

        for (uint32_t i = 0; i < chunk; i++)
        {
            if (app[off + i] != src[off + i])
            {
                same = 0;
                break;
            }
        }
        if (same)
            continue;

        for (uint32_t i = 0; i < chunk; i++)
            s_dfu_sector[i] = src[off + i];

        int ok = 0;
        s_repair_fail_off = off;
        for (int attempt = 0; attempt < 2 && !ok; attempt++)
        {
            if (rt_flash_erase(VK_APP_BASE + off, (int)VK_DFU_SECTOR_SIZE) != 0)
            {
                s_repair_fail_step = 1;
                continue;
            }
            if (rt_flash_write(VK_APP_BASE + off, s_dfu_sector, (int)chunk) != (int)chunk)
            {
                s_repair_fail_step = 2;
                continue;
            }

            ok = 1;
            for (uint32_t i = 0; i < chunk; i++)
            {
                if (app[off + i] != s_dfu_sector[i])
                {
                    ok = 0;
                    s_repair_fail_step = 3;
                    break;
                }
            }
        }

        if (!ok)
            return -s_repair_fail_step;
    }
    return 0;
}

int vk_selfheal_check(void)
{
    uint32_t magic = vk_rd32(VK_DFU_BASE);
    uint32_t size  = vk_rd32(VK_DFU_BASE + 4);
    const uint8_t *app = (const uint8_t *)VK_APP_BASE;
    const uint8_t *src = (const uint8_t *)(VK_DFU_BASE + VK_DFU_HDR_SIZE);
    uint32_t crc_stored;
    uint32_t state;
    uint32_t retry;
    uint32_t first;
    uint32_t sig;

    /* 没有 DFU 源 / OTA 还没被 bootloader 消费：不处理，避免和 OTA 流程打架。
     * bootloader 安装完会把 magic 写成 0；所以 magic==0 才是“上次已复制过”的状态。 */
    if (magic != 0)
    {
        if (magic != 0xFFFFFFFFUL)
            rt_kprintf("[SELFHEAL] skip: DFU magic=0x%08x (not consumed yet)\n", magic);
        return 0;
    }

    if (size < VK_MATCH_PREFIX || size > VK_DFU_MAX_BODY)
    {
        rt_kprintf("[SELFHEAL] skip: DFU size=%u invalid\n", size);
        return 0;
    }

    /* 12-31 方案A：每次开机仍做全量校验（方案B 的 RTC 标记实测跨冷启动不保留，已移除）。
     * 全量一致时直接 OK，跳过 64KB 前缀重复比对与版本串扫描；不一致时再走原来的两道闸
     * （前缀 < 64KB 视为不同源直接跳过；否则要求 DFU 源里能找到当前版本号），通过后才
     * 按 first 做尾部修复。仍用全量比对作为最终判据，不依赖 CRC（warm-boot 下 CRC 曾出固定错值）。 */
    crc_stored = vk_rd32(VK_DFU_BASE + VK_DFU_HDR_SIZE + size);
    first = vk_first_mismatch(app, src, size);

    if (first != size)
    {
        /* 防止把旧的/别人的 DFU 镜像装回去：前 64KB 必须和当前 app 完全一致。 */
        if (first < VK_MATCH_PREFIX)
        {
            rt_kprintf("[SELFHEAL] skip: DFU source differs from running app at +0x%x\n", first);
            return 0;
        }
        /* 第二道闸：DFU 源里必须能找到当前 app 的版本号（防同前 64KB 的跨版本误判）。 */
        if (!vk_dfu_has_running_version(src, size))
        {
            rt_kprintf("[SELFHEAL] skip: DFU source version != running version (%s)\n", vk_fw_version());
            return 0;
        }
    }

    if (first == size)
    {
        /* 正常启动：清掉可能残留的重试计数 */
        HAL_Set_backup(VK_SELFHEAL_BACKUP_IDX, 0);
        rt_kprintf("[SELFHEAL] app image identical to DFU source (%u bytes, dfu_crc=0x%08x), OK\n",
                   size, crc_stored);
        return 0;
    }

    /* 换了一版固件（size/前三条向量变化）就重置重试计数；
     * 否则上一版留下的 retry=3 会让新固件一次都不重试，直接进安全模式。 */
    sig = size ^ vk_rd32(VK_APP_BASE)
          ^ (vk_rd32(VK_APP_BASE + 4) << 1)
          ^ (vk_rd32(VK_APP_BASE + 8) << 2);
    if (HAL_Get_backup(VK_SIG_BACKUP_IDX) != sig)
    {
        HAL_Set_backup(VK_SIG_BACKUP_IDX, sig);
        HAL_Set_backup(VK_SELFHEAL_BACKUP_IDX, 0);
    }

    state = HAL_Get_backup(VK_SELFHEAL_BACKUP_IDX);
    retry = ((state & 0xFFFF0000UL) == VK_RETRY_MAGIC) ? (state & 0xFFFFUL) : 0;

    rt_kprintf("[SELFHEAL] app image MISMATCH at app+0x%x (sector 0x%x), size=%u retry=%u dfu_crc=0x%08x\n",
               first, first & ~(VK_DFU_SECTOR_SIZE - 1), size, retry, crc_stored);
    rt_kprintf("[SELFHEAL] first diff byte: app=0x%02x dfu=0x%02x\n", app[first], src[first]);

    if (first >= VK_SAFE_REPAIR_OFFSET)
    {
        /* 尾部坏：先尝试由当前 app 直接从未损坏的 DFU 源把坏扇区写回来。 */
        s_repair_fail_step = 0;
        s_repair_fail_off = 0;
        rt_kprintf("[SELFHEAL] trying in-place tail repair from DFU source...\n");
        int rr = vk_repair_tail(first, size);
        if (rr == 0 && vk_first_mismatch(app, src, size) == size)
        {
            HAL_Set_backup(VK_SELFHEAL_BACKUP_IDX, 0);
            rt_kprintf("[SELFHEAL] in-place repair OK, reboot\n");
            rt_thread_mdelay(50);
            NVIC_SystemReset();
        }
        rt_kprintf("[SELFHEAL] in-place repair failed (rr=%d step=%d off=0x%x), fallback to bootloader retry\n",
                   rr, s_repair_fail_step, s_repair_fail_off);
        /* 不直接放弃：原地写失败可能只是不能从运行区擦写，
         * 回退到 bootloader 重拷路径再试。 */
    }
    else
    {
        rt_kprintf("[SELFHEAL] mismatch too early (0x%x), fall back to bootloader retry\n", first);
    }

    if (retry >= VK_MAX_RETRY)
    {
        rt_kprintf("[SELFHEAL] retry limit reached -> safe mode (USB+OTA only)\n");
        return -1;
    }

    if (vk_rearm_ota_magic() != 0)
    {
        rt_kprintf("[SELFHEAL] re-arm failed -> safe mode (USB+OTA only)\n");
        return -1;
    }

    HAL_Set_backup(VK_SELFHEAL_BACKUP_IDX, VK_RETRY_MAGIC | (retry + 1));
    rt_kprintf("[SELFHEAL] re-armed OTA magic, reboot to retry (%u/%u)\n",
               retry + 1, VK_MAX_RETRY);
    rt_thread_mdelay(50);       /* 让 UART 日志先发完 */
    NVIC_SystemReset();

    return 0;                   /* 不会走到这里 */
}
