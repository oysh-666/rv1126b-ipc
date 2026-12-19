/**
 * @file    rtsp_server.h
 * @brief   手写 RTSP 服务端（RFC 2326）：信令 + RTP 推流
 * @author  oysh
 * @date    2026-09-16
 *
 * 架构：单线程事件循环（epoll）
 *   epoll 主线程  RTSP 信令（OPTIONS/DESCRIBE/SETUP/PLAY/PAUSE/TEARDOWN）
 *                 ＋ 非阻塞推流（每客户端输出队列 + RTP 打包 + TCP 交织）
 *
 * ★ 为什么是单线程而不是"每客户端一个发送线程"：
 *   那些线程之间没有真正的差异（都是"取帧 → 打包 → 发"，只是帧来源
 *   不同），却带来了线程管理、并发写同一条 TCP 连接、锁与锁序、
 *   join 阻塞等一整套复杂度（实测报过 "CSeq 4 expected, 0 received"）。
 *   单线程 + 非阻塞输出队列 + 每客户端 deadline 节拍，把这套复杂度
 *   整个去掉，并且天然做到"某客户端慢不牵涉别人"。
 *
 * ★ 前提：所有客户端 socket 必须非阻塞，且任何路径都不允许 sleep /
 *   阻塞等待 —— 否则一个卡住的客户端会停掉全站。
 *   详见 rtsp_server.c 顶部的线程模型说明。
 *
 * ★ 卡不住的保障：输出队列满时【丢掉该客户端】而不是无限积压，
 *   所以内存有界、慢客户端不会拖埪别人。（对端读得慢属于故障，
 *   会让它自己断连重连。）
 *
 * 传输方式：仅支持 TCP 交织（RTP over RTSP）。
 *   理由：嵌入式设备通常只有一个 UDP 端口可用（且 NAT 环境下 UDP 更易被
 *   丢弃）。TCP 交织用同一条 RTSP 连接，无需额外端口，也不用处理丢包。
 *   代价是延迟略高（队头阻塞），对 IPC 场景（1~2 秒延迟可接受）没问题。
 *
 * ★ 与实时帧源解耦：
 *   本模块不认识"编码器"或"帧池"，只从 stream_queue 拉已编码的码流。
 *   录像、其他推流协议可以接同一份队列，互不影响。
 *
 * ★ 关键帧同步：
 *   新客户端在拿到第一个 IDR 之前不能开始发 —— 从 P 帧起播解码器无法
 *   建立参考，表现为永久黑屏（VLC 显示"无图像"但不报错）。
 *   因此 PLAY 后发送线程会先丢弃非关键帧。
 */

#ifndef RTSP_SERVER_H_
#define RTSP_SERVER_H_

#include <stdint.h>

#include "lib/media/stream/stream_queue.h"

#ifdef __cplusplus
extern "C"
{
#endif

/** 默认 RTSP 端口 */
#define RTSP_DEFAULT_PORT       (554)

/** 最大并发客户端数。
 *  ★ 单线程模型下它不再是"线程数上限"，而是两个内存量的乘数：
 *      · 会话/参数集结构（每个几百字节）
 *      · 输出队列（每个 RTSP_TX_BUFFER_BYTES = 256KB，且只在 PLAY 后分配）
 *    8 个客户端 ⇒ 最坏 2MB 输出缓冲，对 1GB 内存的板子约 0.2%。
 *  ★ 真正起限制作用的是【CPU 与码率】：每客户端一份完整的 RTP 打包
 *    与拷贝开销，1080p 下建议实际使用不超过 4 路。*/
#define RTSP_MAX_CLIENTS        (8u)

/** 客户端路径最大长度 */
#define RTSP_MAX_PATH_BYTES     (128u)

typedef struct rtsp_server_t rtsp_server_t;

/**
 * @brief   服务端配置
 */
typedef struct
{
    uint16_t        u16_port;           /**< 监听端口，0 表示用 RTSP_DEFAULT_PORT */
    const char     *str_stream_path;    /**< 流路径，如 "/cam/main"；NULL 用默认值 */
    stream_queue_t *pst_stream_queue;   /**< 码流队列（从中取帧推流）*/
    int32_t         s32_is_h265;        /**< 0 = H.264, 1 = H.265 */

    /**
     * 视频帧率。0 表示用默认 30。
     *
     * ★ RTP 时间戳直接用【采集 PTS 相对首帧的累计值换算】，
     *   不再用按帧率合成的时钟（理由见 src_live_before_packetize）。
     *   本字段因此只用于两处：
     *     · 回放的传输节拍 tick = 1000/fps（限速到实时）
     *     · rtp_packetizer 的回退合成时钟（帧源无 PTS 时才走）
     */
    uint32_t        u32_fps;

    /* ================================================================
     * 时间回放（可选）
     * ================================================================
     * ★ 两个都要给才启用回放：p_playback 是 playback 实例
     *   （由 media_pipeline 建好传进来），str_playback_path 是
     *   URL 路径（默认 "/cam/playback"）。
     *
     * ★ 为什么由调用方传实例而不是在 rtsp 内部建：
     *   playback 实例持有整个录像目录的索引（扫盘 + 解析 + 排序），
     *   而录像目录是 media_pipeline 的配置。让 rtsp 去猜目录路径
     *   会把"录像在哪"这个知识复制到两个模块里，改一处忘一处。
     *
     * ★ p_playback 为 NULL 时：/cam/playback 的 DESCRIBE 返回 404，
     *   实时推流完全不受影响（回放是可选能力）。*/
    void           *p_playback;         /**< playback_t*；NULL = 不支持回放 */
    const char     *str_playback_path;  /**< 回放路径；NULL 用 "/cam/playback" */
} rtsp_server_config_t;

/**
 * @brief   创建服务端
 * @param   pst_config  配置，不可为 NULL
 * @return  成功: 句柄（须由 rtsp_server_destroy 释放）; 失败: NULL
 * @note    非阻塞。只创建监听 socket，不启动线程。
 */
rtsp_server_t *rtsp_server_create(const rtsp_server_config_t *pst_config);

/**
 * @brief   启动服务端
 * @param   pst_server  服务端
 * @return  0: 成功; -1: 参数错误; -2: 系统调用失败
 * @note    ★ 非阻塞：内部拉起 epoll 线程后立即返回，不占用调用线程。
 *          ★ 幂等：已启动时重复调用返回 0。
 */
int32_t rtsp_server_start(rtsp_server_t *pst_server);

/**
 * @brief   停止服务端
 * @param   pst_server  服务端，可为 NULL
 * @return  0: 成功; -1: 参数错误
 * @note    ★ 阻塞调用：会关闭所有客户端连接、等待 epoll 线程退出。
 *          ★ 幂等：未启动时调用返回 0。
 */
int32_t rtsp_server_stop(rtsp_server_t *pst_server);

/**
 * @brief   销毁服务端
 * @param   pst_server  服务端，可为 NULL
 * @note    ★ 若仍在运行，内部会先执行 stop。
 *          ★ 释放所有权：返回后句柄失效。
 */
void rtsp_server_destroy(rtsp_server_t *pst_server);

typedef struct
{
    uint32_t connected_clients;     /**< 当前 TCP 连接数 */
    uint32_t playing_clients;       /**< 正在推流的客户端数 */
    uint64_t total_connections;     /**< 累计接受过的连接数 */
    uint64_t total_describes;       /**< DESCRIBE 次数 */
    uint64_t total_setups;          /**< SETUP 次数 */
    uint64_t total_plays;           /**< PLAY 次数 */
    uint64_t total_frames_sent;     /**< 累计推流的帧数（所有客户端求和）*/
    uint64_t total_bytes_sent;      /**< 累计推流字节数 */
    uint64_t total_send_errors;     /**< 发送失败次数 */

    /**
     * 累计收到的【客户端 RTCP 包】（交织通道反向发来的 Receiver Report）。
     *
     * ★ 它的诊断价值：这是"客户端还活着、还在按 RFC 送保活"的
     *   直接证据。客户端异常断开前往往先停发 RTCP，
     *   所以"这个数停止增长"比"TCP 断开"更早预警。
     *
     * ★ 为什么是汇总值：RTSP 的主用途是推流，客户端每几秒一个 RR，
     *   逐个客户端展示会淹没日志；总数为 0 就说明不正常的。*/
    uint64_t total_rtcp_received;
} rtsp_server_stats_t;

/**
 * @brief   读取统计
 * @param   pst_server      服务端
 * @param   pst_out_stats   输出统计
 * @return  0: 成功; -1: 参数错误
 * @note    非阻塞。
 */
int32_t rtsp_server_get_stats(const rtsp_server_t *pst_server,
                              rtsp_server_stats_t *pst_out_stats);

#ifdef __cplusplus
}
#endif

#endif /* RTSP_SERVER_H_ */
