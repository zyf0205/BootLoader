#include "boot_policy.h"

/* 启动原因决策, 优先级从高到低:
 *   1. APP 主动请求升级 (软件重入 API)
 *   2. 用户按住升级按键
 *   3. APP 无效 (无固件/校验失败), 尝试恢复备份，失败则留在升级模式
 *   4. 一切正常 -> 直接跳转 APP
 * 策略与输入解耦, 决策分支集中且无硬件依赖 */
boot_reason_t BootPolicy_Select(uint8_t app_requested,
                                uint8_t key_held,
                                uint8_t app_valid)
{
    if (app_requested)
        return BOOT_REASON_APP_REQUEST;
    if (key_held)
        return BOOT_REASON_KEY;
    if (!app_valid)
        return BOOT_REASON_INVALID_APP;
    return BOOT_REASON_NORMAL;
}

uint8_t BootPolicy_AllowUpgrade(uint8_t app_valid,
                                uint16_t installed_ver,
                                uint16_t incoming_ver)
{
    /* 防降级: 已装固件完好时, 拒绝比其更旧的版本 (版本来自已验签的
     * manifest, 不再依赖文件名)。
     * - APP 无效 (recovery/首次烧写): 放行任意版本, 保证可救砖
     * - 任一版本未知 (0): 放行, 避免误拦无版本信息的情况 */
    if (!app_valid || installed_ver == 0 || incoming_ver == 0)
        return 1;
    return (incoming_ver >= installed_ver) ? 1 : 0;
}
