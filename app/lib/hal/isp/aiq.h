/**
 * @file    aiq.h
 * @brief   Rockchip AIQ 3A 封装（AE/AWB/AF），与采集同进程运行
 * @author  oysh
 * @date    2026-09-14
 *
 * ★ 为什么必须同进程：
 *
 *   Rockchip SDK 的参考实现（app/rkipc）里，3A 是在【采集进程内】调用的：
 *
 *       rk_aiq_uapi2_sysctl_init()    建立 3A 上下文
 *       rk_aiq_uapi2_sysctl_prepare() 分配内部资源
 *       rk_aiq_uapi2_sysctl_start()   启动 3A 循环（librkaiq 内部线程）
 *
 *   而 SDK 的启动脚本 buildroot/board/rockchip/rv1126b/fs-overlay-ipc/
 *   etc/init.d/S99rkipc 第 8 行是 `killall rkaiq_3A_server` —— 说明
 *   【独立 3A server】与【同进程 3A】是二选一，不能共存。
 *
 * ★ 拆成两个进程会怎样（实测）：
 *
 *   独立 rkaiq_3A_server + 我们的采集程序会争抢同一个 rkisp_mainpath。
 *   采集进程一 open 采集节点，3A server 就收不到 statistics → AE 停止迭代。
 *
 *     只有 rkaiq_3A_server 跑：exposure = 2047（正常值，画面亮）
 *     加上采集程序在跑：      exposure = 225（固定不动，画面全黑 mean=17）
 *
 * ★ 调用顺序（照抄 rkipc/src/rv1126b_ipc/main.c:212-216）：
 *
 *       rk_isp_init(cam_id, iq_path);   // 内含 init + prepare + start
 *       rk_video_init();                // 之后才启动采集
 *
 *   即 【AIQ 先 start，采集后 STREAMON】。
 *
 * 典型用法：
 *
 *     aiq_t st_aiq;
 *
 *     if (0 != aiq_init(&st_aiq, 0u, "/etc/iqfiles"))
 *     {
 *         return -1;
 *     }
 *
 *     (void)v4l2_capture_start(pst_cap);      // AIQ 已就绪后才开流
 *     // ... 运行中 ...
 *     (void)v4l2_capture_stop(pst_cap);
 *
 *     aiq_deinit(&st_aiq);
 */

#ifndef AIQ_H_
#define AIQ_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 常量
 * ================================================================ */

/** IQ 调参文件默认目录（rkaiq 按 <sensor>_<module>_<lens>.json 在此查找）*/
#define AIQ_IQ_PATH_DEFAULT     "/etc/iqfiles"

/** sensor entity name 最大长度（含 '\0'）*/
#define AIQ_SENSOR_NAME_MAX     (64)

/* ================================================================
 * 2. 类型定义
 * ================================================================ */

/** AIQ 上下文句柄（librkaiq 的不透明指针）
 *  ★ 用与 rkaiq 头文件相同的 include guard，避免重复 typedef
 *    （rk_aiq_user_api2_sysctl.h 里用的是 RK_AIQ_SYS_CTX_T）。*/
#ifndef RK_AIQ_SYS_CTX_T
#define RK_AIQ_SYS_CTX_T
typedef struct rk_aiq_sys_ctx_s rk_aiq_sys_ctx_t;
#endif

/**
 * @brief   AIQ 3A 实例
 * @note    ★ 结构体公开（不用不透明指针），原因：
 *            调用方只需在栈上按值分配即可，不需要 malloc/free 配对。
 *            这也让 aiq_init() 不需要返回指针，省掉一次内存所有权转移。
 *          ★ 成员仅供 aiq.c 使用，调用方不要直接读写。
 */
struct aiq_t
{
    rk_aiq_sys_ctx_t *pst_ctx;                            /**< librkaiq 上下文；NULL = 未初始化 */
    uint32_t          u32_cam_id;                         /**< 摄像头 ID（rkisp phyId）*/
    uint32_t          u32_started;                        /**< 1 = 3A 已启动 */
    char              str_sensor[AIQ_SENSOR_NAME_MAX];    /**< sensor entity name */
    char              str_iq_path[128];                   /**< IQ 调参文件目录 */
};

typedef struct aiq_t aiq_t;

/* ================================================================
 * 3. 生命周期
 * ================================================================ */

/**
 * @brief   创建并启动 AIQ 3A
 * @param   pst_aiq     输出实例，不可为 NULL
 * @param   u32_cam_id  摄像头 ID（对应 rkisp 的 phyId，单摄填 0）
 * @param   str_iq_path IQ 调参文件目录；传 NULL 用 AIQ_IQ_PATH_DEFAULT
 * @return  0:  成功。3A 循环已在 librkaiq 内部线程中运行
 *          -1:  参数错误
 *          -2:  枚举 sensor 失败（设备树/驱动问题）
 *          -3:  创建 3A 上下文失败（多为 iqfile 不匹配）
 * @note    ★ 阻塞调用（内部要打开设备、加载 json、启动线程，约几百 ms）。
 *          ★ 必须在 v4l2_capture_start() 【之前】调用 —— 与 rkipc 顺序一致
 *            （AIQ 先 start，采集后 STREAMON）。
 *          ★ 本函数内部会覆盖 AIQ 的日志级别（ff1），并注册 error 回调。
 */
int32_t aiq_init(aiq_t *pst_aiq, uint32_t u32_cam_id, const char *str_iq_path);

/**
 * @brief   停止并销毁 AIQ 3A
 * @param   pst_aiq  实例，可为 NULL（此时直接返回）
 * @return  无
 * @note    ★ 阻塞调用：会等待 3A 内部线程退出。
 *          ★ 必须在 v4l2_capture_stop() 【之后】调用 —— 先停采集再停 3A，
 *            否则 3A 可能在采集设备已关闭时还在读 statistics。
 *          ★ 幂等：未初始化或已销毁时调用不报错。
 *          ★ 释放内存所有权：本函数返回后 pst_aiq 即失效。
 */
void aiq_deinit(aiq_t *pst_aiq);

/* ================================================================
 * 4. 查询（调试用）
 * ================================================================ */

/**
 * @brief   读取 AIQ 实际绑定到的 sensor 名字
 * @param   pst_aiq  实例，不可为 NULL
 * @return  静态字符串（形如 "m00_b_imx415 3-001a"）；未初始化时返回 ""
 * @note    非阻塞。★ 返回的是实例内部缓冲区，调用方不可释放。
 *          这个值用于核对 rkaiq 会在 /etc/iqfiles/ 下找哪个 json。
 */
const char *aiq_get_sensor_name(const aiq_t *pst_aiq);

/**
 * @brief   查询 3A 是否已启动
 * @param   pst_aiq  实例，不可为 NULL
 * @return  1: 已启动; 0: 未启动
 * @note    非阻塞。
 */
int32_t aiq_is_started(const aiq_t *pst_aiq);

#ifdef __cplusplus
}
#endif

#endif /* AIQ_H_ */
