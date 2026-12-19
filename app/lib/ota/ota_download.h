/**
 * @file    ota_download.h
 * @brief   OTA 的 HTTP 客户端能力（固件包下载 / 轻量文本 GET）
 * @author  oysh
 * @date    2026-09-23
 *
 * @par 两类能力放同一模块的理由
 * 它们共用同一套 curl 封装与超时/重定向/低速中断策略；HTTP 细节集中在
 * 一处，其他模块（如 ota_version）只调接口、不直接依赖 libcurl。
 *
 * @par ★ 为什么必须支持断点续传
 * 固件包 40~60MB，而现场常见"下载到一半断流"（弱网 / WiFi 漫游 /
 * 用户拔电）。没有续传就得**从零重下**，1Mbps 链路要 8 分钟，
 * 重试几次用户就放弃升级了。
 *
 * @par ★★ 断点状态为什么单独一个文件，而不用"文件实际大小"
 * 写入带缓冲，掉电时尾部几 KB 可能"已写进页缓存但未落盘"（文件大小
 * **大于**真实数据），或扇区级撕裂（尾部是垃圾）。用文件大小当断点
 * 会把垃圾当成已下载内容接在后面 → 包损坏，而校验要到最后一刻才发现。
 *
 * 所以状态文件"每 N MB 一次 + fsync"，故意**滞后于**实际写入：
 * 最坏是"重下最后几 MB"，而不是"包损坏"。频率取 1MB 是
 * "写放大 vs 重下量"的折中（见 OTA_DL_STATE_FLUSH_BYTES）。
 */

#ifndef OTA_DOWNLOAD_H_
#define OTA_DOWNLOAD_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 下载结果码
 *
 *  ★ 为什么要细分而不是统一个 -1：
 *    每种失败的**处置方式不同** ——
 *      ERR_NETWORK → 可重试（换个时间/网络）
 *      ERR_IO      → 检查存储（可能 SD 卡满/只读）
 *      ERR_ABORT   → 用户取消，别重试
 *      ERR_INVALID → 服务端返回的不是我们期望的内容（404/HTML 错误页），
 *                    重试无用，要查服务端配置
 *    统一成 -1 会让上层只能"一律重试"，浪费用户时间。*/
#define OTA_DL_OK              0    /**< 下载完成 */
#define OTA_DL_ERR_NETWORK   (-1)   /**< 网络错误（连接/超时/DNS）*/
#define OTA_DL_ERR_IO        (-2)   /**< 本地文件读写失败 */
#define OTA_DL_ERR_ABORT     (-3)   /**< 被进度回调中止 */
#define OTA_DL_ERR_INVALID   (-4)   /**< 服务端响应异常（HTTP >= 400 等）*/

/** 断点状态每积累多少字节落一次盘 */
#define OTA_DL_STATE_FLUSH_BYTES    (1024u * 1024u)

/**
 * @brief   下载进度回调
 * @param   u64_downloaded  已下载字节（含续传起点）
 * @param   u64_total       总字节；服务端未告知时为 0
 * @param   pv_arg          透传参数
 * @return  0 继续；非 0 中止（返回 OTA_DL_ERR_ABORT）
 * @note    ★ 回调会在**下载线程**里被频繁调用（每个网络分片一次）。
 *          实现里请不要做阻塞操作（写日志可以，但要避免每条都 fflush）。
 */
typedef int32_t (*ota_dl_progress_cb)(uint64_t u64_downloaded,
                                      uint64_t u64_total, void *pv_arg);

/**
 * @brief   下载 URL 到本地文件（支持断点续传）
 * @param   str_url       下载地址（http/https）
 * @param   str_save_path 保存路径
 * @param   str_state_path 断点状态文件路径；**传 NULL 则禁用续传**
 * @param   fn_progress   进度回调；可为 NULL
 * @param   pv_arg        传给回调的参数
 * @return  OTA_DL_OK 或 OTA_DL_ERR_*
 *
 * @note    ★ 下载成功后**不会**自动删除状态文件 ——
 *          由上层在"整包校验通过"后调 `ota_download_clear_state()` 删除。
 *          为什么：下载完 ≠ 包可用（可能被截断、被中间人改过）。
 *          若下载完就删状态，校验失败后重试会从零开始。
 *
 * @note    ★★ 服务器不支持 Range 时的处理：
 *          实现会在发现"续传请求被无视"（返回 200 而非 206）时
 *          **自动从头重下**并清空文件。
 *          这个行为必须有，因为：
 *            · 静态文件服务器（含 Python http.server）默认支持 Range
 *            · 但有些反向代理/动态接口不支持，会返回完整文件
 *          若不处理，续传时会得到"旧的前半段 + 完整的新文件"拼接
 *          → 包损坏且**无法察觉**（大小可能恰好对不上，也可能对上）。
 */
int32_t ota_download(const char *str_url, const char *str_save_path,
                     const char *str_state_path,
                     ota_dl_progress_cb fn_progress, void *pv_arg);

/**
 * @brief   删除断点状态文件（校验通过后调用）
 * @note    ★ 只删状态文件，**不删包** —— 包还要用来写分区。
 */
void ota_download_clear_state(const char *str_state_path);

/**
 * @brief   取当前断点偏移（已下载字节数）
 * @return  偏移；无状态文件时为 0
 */
uint64_t ota_download_get_state(const char *str_state_path);

/**
 * @brief   探测服务端是否支持 Range（断点续传）
 * @param   str_url  下载地址
 * @return  1 支持；0 不支持；-1 探测失败（网络问题）
 *
 * @note    ★ 为什么值得单独探测：续传失败会在下载到一半时才发现，
 *          而那时已经浪费了时间。提前探测能让上层决策
 *          （"服务器不支持续传 → 这次要么一次下完，要么别开始"）。
 * @note    实现方式：发一个 `Range: bytes=0-0` 请求，
 *          支持时返回 206，不支持时返回 200。
 */
int32_t ota_download_probe_range(const char *str_url);

/**
 * @brief   轻量 HTTP GET：取一小段文本（查版本号之类的元信息）
 * @param   str_url  完整 URL
 * @param   str_out  出参缓冲：响应文本（已去掉尾部 \\r \\n 空格）
 * @param   st_cap   缓冲容量
 * @return  0 成功；-1 失败（网络/HTTP 非 200/响应为空/缓冲不足）
 *
 * @note    ★ 响应体有上限（64KB）：这个接口只用于取几十字节的元信息，
 *          若服务端因为配错 URL 返回一个大文件，不能让它吃光内存。
 * @note    ★ 与 ota_download() 一样会校验 HTTP 状态码 ——
 *          curl 对 404 返回 CURLE_OK，只看 curl 结果会把
 *          "HTML 错误页"当成有效内容。
 */
int32_t ota_http_get_text(const char *str_url, char *str_out, size_t st_cap);

#ifdef __cplusplus
}
#endif

#endif /* OTA_DOWNLOAD_H_ */
