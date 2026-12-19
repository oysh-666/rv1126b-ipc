/**
 * @file    aiq.c
 * @brief   Rockchip AIQ 3A 封装实现
 * @author  oysh
 * @date    2026-09-14
 *
 * ★ 本文件的设计依据全部来自 SDK 参考实现 app/rkipc/common/isp/rv1126b/isp.c
 *   的 sample_common_isp_init() / sample_common_isp_run() / rk_isp_deinit()。
 *   我做了三处裁剪（都标注了「裁剪」），其余保持与 rkipc 一致：
 *     1. 去掉 rk_param（ini 配置系统）依赖 —— 我们用命令行/固定默认值
 *     2. 去掉 FPN / 场景切换 / BTNR 等业务调参
 *     3. 单摄固定 cam_id，不做 camgroup（多摄）分支
 *
 * 为什么 AIQ 必须与采集同进程：见 aiq.h 顶部注释。
 *
 * 调用顺序（与 rkipc/src/rv1126b_ipc/main.c:212-216 一致）：
 *     main:  rk_isp_init();   ← 本文件的 aiq_init()
 *            rk_video_init(); ← 我们的 v4l2_capture_start()
 */

#include "lib/hal/isp/aiq.h"
#include "lib/log/cam_log.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ★ include 路径带 uAPI2/ 前缀，这样只需一个 -I 指向 rkaiq/ 根目录
 *   （与 rkipc 里的用法一致）：
 *     -I.../usr/include/rkaiq
 *   rkaiq 的头文件内部也是这种互相引用方式（如
 *   uAPI2/rk_aiq_user_api2_sysctl.h 里写的是 "common/rk_aiq.h"）。*/
#include <uAPI2/rk_aiq_user_api2_sysctl.h>
#include <uAPI2/rk_aiq_user_api2_isp.h>

/* ★ struct aiq_t 的定义已移到 aiq.h（公开），此处不再重复定义。*/

/* ================================================================
 * 内部：错误回调
 * ================================================================ */

/**
 * @brief   AIQ 内部错误回调（由 librkaiq 在出错时调用）
 * @param   pst_msg  错误信息
 * @return  XCamReturn
 * @note    ★ 运行在 librkaiq 的内部线程上，必须极短。
 *          原 rkipc 版本用 LOG 宏，我们换成 cam_log。
 */
static XCamReturn aiq_on_error(rk_aiq_err_msg_t *pst_msg)
{
    if (NULL != pst_msg)
    {
        /* ★ rk_aiq_err_msg_t 只有 err_code 一个字段（见 common/rk_aiq.h:58），
         *   没有消息字符串，所以只打错误码。*/
        CAM_LOG("[aiq] error: err_code=%d", pst_msg->err_code);
    }

    /* ★ 必须返回 XCAM_RETURN_NO_ERROR：返回错误会被 librkaiq 当成
     *   "用户要求终止" 处理，可能提前退出 3A 循环。*/
    return XCAM_RETURN_NO_ERROR;
}

/* ================================================================
 * 公共 API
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
 *          ★ 本函数内部会注册 AIQ 的 error 回调。
 */
int32_t aiq_init(aiq_t *pst_aiq, uint32_t u32_cam_id, const char *str_iq_path)
{
    rk_aiq_static_info_t st_static;
    int32_t              s32_ret;

    if (NULL == pst_aiq)
    {
        CAM_LOG("invalid params: pst_aiq is NULL");
        return -1;
    }

    (void)memset(pst_aiq, 0, sizeof(*pst_aiq));
    pst_aiq->u32_cam_id = u32_cam_id;

    /* ---------- ① 决定 IQ 文件目录 ---------- */
    if (NULL == str_iq_path)
    {
        str_iq_path = AIQ_IQ_PATH_DEFAULT;
    }

    (void)snprintf(pst_aiq->str_iq_path, sizeof(pst_aiq->str_iq_path),
                   "%s", str_iq_path);

    /* ---------- ② 枚举 sensor（拿 entity name）---------- */
    /* ★ rkaiq 靠这个名字去 /etc/iqfiles/ 找 <sensor>_<module>_<lens>.json。
     *   本项目实测 sensor name = "m00_b_imx415 3-001a"，
     *   而 module-name/lens-name 都是 "default"（见 dts 的
     *   rockchip,camera-module-name / -lens-name）
     *   => 会去找 imx415_default_default.json（板上已存在）。*/
    (void)memset(&st_static, 0, sizeof(st_static));
    rk_aiq_uapi2_sysctl_enumStaticMetasByPhyId((int)u32_cam_id, &st_static);

    if (st_static.sensor_info.phyId < 0)
    {
        /* ★ 与 rkipc 一致：phyId 为 -1 只告警不失败。
         *   rkipc 的注释表明这时仍可继续（sensor_name 可能已被填好）。*/
        CAM_LOG("[aiq] WARN: sensor phyId = %d (expected >= 0)",
                st_static.sensor_info.phyId);
    }

    (void)snprintf(pst_aiq->str_sensor, sizeof(pst_aiq->str_sensor),
                   "%s", st_static.sensor_info.sensor_name);

    CAM_LOG("[aiq] cam_id=%u, sensor='%s', iq_path='%s'",
            u32_cam_id, pst_aiq->str_sensor, pst_aiq->str_iq_path);

    if ('\0' == pst_aiq->str_sensor[0])
    {
        CAM_LOG("[aiq] FAILED: sensor name is empty (check dts / driver)");
        return -2;
    }

    /* ---------- ③ 预置场景（normal + day）---------- */
    /* ★ rkipc 在 init 前调 preInit_scene()，让 rkaiq 从 iqfile 里选
     *   "normal/day" 这套参数。不调用的话 rkaiq 用默认场景，
     *   在本项目实测下也能跑，但行为可能与调参文件不一致。*/
    s32_ret = rk_aiq_uapi2_sysctl_preInit_scene(pst_aiq->str_sensor,
                                                "normal", "day");
    if (s32_ret < 0)
    {
        /* 非致命：某些 iqfile 没有 scene 定义 */
        CAM_LOG("[aiq] WARN: preInit_scene(normal, day) failed: %d", s32_ret);
    }

    /* ---------- ④ 创建 3A 上下文 ---------- */
    pst_aiq->pst_ctx = rk_aiq_uapi2_sysctl_init(pst_aiq->str_sensor,
                                                pst_aiq->str_iq_path,
                                                aiq_on_error, NULL);
    if (NULL == pst_aiq->pst_ctx)
    {
        /* ★ 这里是原 rkaiq_3A_server 崩溃的位置（它没做 NULL 检查，
         *   把 NULL 传给后续 API 最终崩在 libc 的 __fileno）。
         *   初始化失败最常见的原因：
         *     - iq_path 不可写（librkaiq 要 fopen("/tmp/aiq%d.lock","w+")）
         *     - 找不到匹配 sensor 的 json
         *     - ISP 节点被占用（另一个进程已在用）*/
        CAM_LOG("[aiq] FAILED: sysctl_init returned NULL "
                "(check: 1) iq_path=%s readable  2) /tmp writable  "
                "3) no other process holds the ISP nodes)",
                pst_aiq->str_iq_path);
        return -3;
    }

    /* ---------- ⑤ 分配内部资源 ---------- */
    /* ★ width/height 传 0 —— 头文件注释写明这两个参数
     *   "just used to check internally"，rkipc 也传 0,0。
     *   传错反而可能导致 prepare 失败。*/
    s32_ret = rk_aiq_uapi2_sysctl_prepare(pst_aiq->pst_ctx, 0u, 0u,
                                          RK_AIQ_WORKING_MODE_NORMAL);
    if (0 != s32_ret)
    {
        CAM_LOG("[aiq] FAILED: sysctl_prepare: %d", s32_ret);
        rk_aiq_uapi2_sysctl_deinit(pst_aiq->pst_ctx);
        pst_aiq->pst_ctx = NULL;
        return -3;
    }

    CAM_LOG("[aiq] prepare ok (working_mode=NORMAL)");

    /* ---------- ⑥ 启动 3A 循环 ---------- */
    s32_ret = rk_aiq_uapi2_sysctl_start(pst_aiq->pst_ctx);
    if (0 != s32_ret)
    {
        CAM_LOG("[aiq] FAILED: sysctl_start: %d", s32_ret);
        rk_aiq_uapi2_sysctl_deinit(pst_aiq->pst_ctx);
        pst_aiq->pst_ctx = NULL;
        return -3;
    }

    pst_aiq->u32_started = 1u;

    CAM_LOG("[aiq] 3A started: sensor='%s' - AE/AWB/AF iterating",
            pst_aiq->str_sensor);

    return 0;
}

/**
 * @brief   停止并销毁 AIQ 3A
 * @param   pst_aiq  实例，可为 NULL（此时直接返回）
 * @return  无
 * @note    ★ 阻塞调用：会等待 3A 内部线程退出。
 *          ★ 必须在 v4l2_capture_stop() 【之后】调用。
 *          ★ 幂等：未初始化或已销毁时调用不报错。
 */
void aiq_deinit(aiq_t *pst_aiq)
{
    if (NULL == pst_aiq)
    {
        return;
    }

    if (NULL == pst_aiq->pst_ctx)
    {
        return;         /* 幂等 */
    }

    if (0u != pst_aiq->u32_started)
    {
        /* ★ keep_ext_hw_st = false：允许 rkaiq 复位外部器件
         *   （如 ircut/complementary sensor），与 rkipc 的 rk_isp_deinit 一致。*/
        (void)rk_aiq_uapi2_sysctl_stop(pst_aiq->pst_ctx, false);
        pst_aiq->u32_started = 0u;
    }

    rk_aiq_uapi2_sysctl_deinit(pst_aiq->pst_ctx);
    pst_aiq->pst_ctx = NULL;

    CAM_LOG("[aiq] deinit done");

    return;
}

/**
 * @brief   读取 AIQ 实际绑定到的 sensor 名字
 * @param   pst_aiq  实例，不可为 NULL
 * @return  静态字符串（形如 "m00_b_imx415 3-001a"）；未初始化时返回 ""
 * @note    非阻塞。★ 返回的是实例内部缓冲区，调用方不可释放。
 */
const char *aiq_get_sensor_name(const aiq_t *pst_aiq)
{
    if (NULL == pst_aiq)
    {
        return "";
    }

    return pst_aiq->str_sensor;
}

/**
 * @brief   查询 3A 是否已启动
 * @param   pst_aiq  实例，不可为 NULL
 * @return  1: 已启动; 0: 未启动
 * @note    非阻塞。
 */
int32_t aiq_is_started(const aiq_t *pst_aiq)
{
    if (NULL == pst_aiq)
    {
        return 0;
    }

    return (0u != pst_aiq->u32_started) ? 1 : 0;
}
