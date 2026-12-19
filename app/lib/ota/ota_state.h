/**
 * @file    ota_state.h
 * @brief   OTA 升级阶段持久化（断电续升的依据）
 * @author  oysh
 * @date    2026-09-23
 *
 * 升级是"多步骤 + 会重启设备"的流程，任何一步都可能断电。
 * 没有持久化阶段就会：重新下载（浪费流量）、重复写盘（浪费 eMMC），
 * 最糟的是"镜像还没写完就切槽"（切过去起不来）。
 *
 * ★★ 必须"写 .tmp + fsync + rename"（见 ota_file.h）：
 *    直接 fopen(path,"w") 会**先截断再写**，掉电后状态文件变空
 *    → 丢失全部进度。
 *
 * ★ 内容非法时**整体拒绝**（不能"尽量解析"）：带着可疑状态续升
 *   会写到错误的槽，比从头开始危险得多。
 *
 * 文件布局（都在 OTA_DIR 下）：
 * @code
 *   ota_state      阶段,target_slot,url
 *   last_ota.log   每次升级的完整日志（系统日志会被轮转冲掉）
 * @endcode
 */


#ifndef OTA_STATE_H_
#define OTA_STATE_H_

#include <stdint.h>

#include "lib/ota/ota_layout.h"      /* OTA_DIR —— 状态文件都在这里 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief   升级阶段
 *
 * ★ 顺序即流程顺序，且**必须保持数值递增** ——
 *   代码里靠 `phase > OTA_PHASE_IDLE && phase < OTA_PHASE_DONE`
 *   判断"是否处于中间态"。
 *   若有人插入新阶段时打乱顺序，会出现"已完成的升级被判为未开始"。
 */
typedef enum
{
    OTA_PHASE_IDLE         = 0,   /**< 无升级 */
    OTA_PHASE_DOWNLOAD     = 1,   /**< 下载中（可断点续传）*/
    OTA_PHASE_VERIFY       = 2,   /**< 校验包（MD5 + 签名）*/
    OTA_PHASE_WRITE_UBOOT  = 3,   /**< 写 uboot 到目标槽（★ 新增）*/
    OTA_PHASE_WRITE_BOOT   = 4,   /**< 写 boot 到目标槽 */
    OTA_PHASE_WRITE_ROOTFS = 5,   /**< 写 rootfs 到目标槽 */
    OTA_PHASE_SWITCH       = 6,   /**< 切槽（写 misc，之后必然重启）*/
    OTA_PHASE_DONE         = 7,   /**< 完成，待重启 */
} ota_phase_t;

/** 状态文件里 url 的最大长度（含终止符）*/
#define OTA_STATE_URL_MAX   256u

/** 槽位字符（与 ota_slot.h 保持一致，此处重复定义是为了
 *  让 ota_state 不依赖 ota_slot —— 状态机不知道槽位是怎么实现的）*/
#define OTA_STATE_SLOT_A    'a'
#define OTA_STATE_SLOT_B    'b' 

/**
 * @brief   升级状态
 * @note    ★ 用固定长度数组而不是 `char *url`：
 *          旧实现用 strdup + free，在"load 失败返回"的路径上
 *          很容易漏 free（或漏置 NULL 后误 free）。固定数组
 *          让结构体可以按值拷贝、按值传递，没有所有权问题。
 */
typedef struct
{
    int32_t s32_phase;                        /**< ota_phase_t */
    char    c_target_slot;                    /**< 目标槽 'a'/'b' */
    char    ac_url[OTA_STATE_URL_MAX];        /**< 固件包地址（下载续传用）*/
} ota_state_t;

/**
 * @brief   写一行 OTA 升级日志（同时进 last_ota.log 与系统日志）
 * @note    ★ 为什么要单独一个日志文件：
 *          升级过程跨重启，系统日志（debug.log）会被轮转冲掉，
 *          而 last_ota.log 是"每次升级一个文件"的完整记录。
 *          现场报"升级失败"时，第一件事就是看这个文件。
 */
void ota_state_log(const char *str_fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

/**
 * @brief   保存状态（原子写）
 * @return  0 成功；-1 失败
 */
int32_t ota_state_save(const ota_state_t *pst_state);

/**
 * @brief   加载状态
 * @return  0 成功；-1 无状态文件/内容非法
 * @note    ★ 内容非法（比如 target_slot 不是 a/b）时必须返回失败，
 *          而不是"尽量解析出一个值"。带着坏状态继续升级会写到错误的槽。
 */
int32_t ota_state_load(ota_state_t *pst_state);

/**
 * @brief   清除状态（升级完成/取消）
 */
void ota_state_clear(void);

/**
 * @brief   是否处于升级中间态（需要续升）
 * @return  1 是；0 否（无状态、已 DONE、或内容非法）
 */
int32_t ota_state_is_pending(void);

/**
 * @brief   阶段名（日志用，永不返回 NULL）
 */
const char *ota_state_phase_name(int32_t s32_phase);

/**
 * @brief   取当前阶段的"下一步骤"阶段
 * @param   s32_phase  当前阶段
 * @return  下一阶段；DONE 之后返回 DONE
 * @note    ★ 用它替代 `phase + 1`：阶段编号是持久化格式的一部分，
 *          不希望"编号必须连续"这个隐含假设散落在各处。
 */
int32_t ota_state_next_phase(int32_t s32_phase);

#ifdef __cplusplus
}
#endif

#endif /* OTA_STATE_H_ */
