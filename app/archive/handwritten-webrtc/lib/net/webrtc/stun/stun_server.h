/**
 * @file    stun_server.h
 * @brief   STUN 服务器（UDP socket 层）—— ICE-lite 用
 * @author  oysh
 * @date    2026-09-19
 *
 * ============================ 为什么需要它 ============================
 *
 * stun_message.c 只做"字节进、字节出"，不碰网络。本模块负责：
 *   ① 绑定 UDP 端口
 *   ② 收包 → 识别 → 回响应
 *   ③ 把【非 STUN 包】交给上层回调
 *
 * ====================== ⭐ 关键：和 SRTP 共用端口 ======================
 *
 * 浏览器只会往一个候选地址（IP:端口）发包，这个包里既有 STUN 检查
 * 又有 SRTP 媒体 —— 这是 ICE 的硬性要求（RFC 8445 §7）。
 *
 * 所以本模块【不能独占端口】，必须分流：
 *
 *   UDP 包 ──► recvfrom ─┬─ 是 STUN？ ──► 回 Binding Response
 *                        └─ 否 ────────► fn_recv 回调 ──► SRTP/DTLS
 *                                                          （关卡 6 接上）
 *
 * 【为什么把 handle_packet 和 socket 循环分开】
 *   与 rtp_h264.c 的 emit_packet() + send 回调同一套路：
 *   纯逻辑部分可以脱离 socket 单测（见 app/tools/stun_server_probe.c）。
 *
 * ==================== 安全提醒：MI 校验必须做 ====================
 *
 * 如果设了 ice_pwd：
 *   · 请求的 MESSAGE-INTEGRITY 校验失败 → 【静默丢弃，不响应】
 *     （否则等于给攻击者一个反射放大器和端口探测器）
 *   · 响应的 MESSAGE-INTEGRITY 必须生成
 *     （Chrome 会校验；不带 MI 的响应会被直接丢弃）
 * 如果没设 ice_pwd：两者都跳过。这只适合本地调试，不要用于真实场景。
 */

#ifndef STUN_SERVER_H_
#define STUN_SERVER_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 返回码 ============================ */

/**
 * @brief 收到的是【非 STUN】包
 * @note  ★ 这是个特殊值，不是错误 —— 表示"这个包不归我管"，
 *          调用方应把它转给媒体层（关卡 6 会用来喂 SRTP）。
 *          与 STUN_OK(0) 和普通负错误码区分开。
 */
#define STUN_SRV_NOT_STUN       (-100)

/** 端口默认值（IANA 分配给 STUN 的标准端口，但 WebRTC 用随机端口）*/
#define STUN_SRV_DEFAULT_PORT   (3478u)

/** ICE 密码最长长度（SDP a=ice-pwd 的 ice-char 串，实际约 22~32 字符）*/
#define STUN_SRV_MAX_PWD_BYTES  (256u)

/* ============================ 统计 ============================ */

typedef struct
{
    uint64_t u64_recv_total;          /**< 收到的 UDP 包总数 */
    uint64_t u64_stun_total;          /**< 其中是 STUN 的 */
    uint64_t u64_non_stun_total;      /**< 非 STUN（转给回调的）*/
    uint64_t u64_not_binding_total;   /**< STUN 但不是 Binding Request */
    uint64_t u64_bad_integrity_total; /**< ★ MI 校验失败 —— 非 0 意味着可能有人在探测 */
    uint64_t u64_resp_sent;           /**< 成功回出的响应数 */
    uint64_t u64_resp_failed_total;   /**< 构造/发送响应失败 */
} stun_server_stats_t;

/* ============================ 回调 ============================ */

/**
 * @brief 收到非 STUN 包时的回调（关卡 6 用来喂 SRTP）
 * @param pu8_data      包内容
 * @param u32_len       长度
 * @param pu8_src_ip    源 IP（4 字节 IPv4 或 16 字节 IPv6）
 * @param u16_src_port  源端口（主机字节序）
 * @param p_user        用户上下文
 * @note  ★ 在【工作线程】里被调用 —— 实现方要自己保证线程安全。
 *        ★ 不要在这个回调里做耗时操作（会拖慢 STUN 响应）。
 */
typedef void (*stun_recv_fn)(const uint8_t *pu8_data, uint32_t u32_len,
                             const uint8_t *pu8_src_ip, uint16_t u16_src_port,
                             void *p_user);

/**
 * @brief 日志回调（可选）
 * @param psz_line 一行日志（已格式化，不含换行）
 * @param p_user   用户上下文
 * @note  ★ 为什么用回调而不是直接调 cam_log：
 *          stun_server.c 要能在【宿主机上独立单测】，
 *          而 cam_log 会去写 /userdata/log/（开发机没这个目录）。
 *          集成时把 cam_log 包一层传进来即可。
 */
typedef void (*stun_server_log_fn)(const char *psz_line, void *p_user);

/* ============================ 句柄 ============================ */

typedef struct stun_server_t stun_server_t;

/* ============================ 生命周期 ============================ */

/**
 * @brief   创建并绑定 STUN 服务器（不启动线程）
 *
 * @param   u16_port    监听端口。传 0 则让内核分配（创建后可用
 *                      stun_server_get_port 查出来）
 * @param   psz_bind_ip 绑定地址。NULL 或 "" → 0.0.0.0（所有网卡）。
 *                      ⚠️ 板子有 eth0 + usb0(adb)，绑 0.0.0.0 是对的
 *                      （ICE 的候选地址过滤在 SDP 层做，不在这一层）
 * @param   fn_recv     非 STUN 包的回调，可为 NULL
 * @param   p_recv_user 回调上下文
 *
 * @return  成功: 句柄; 失败: NULL
 *
 * @note    非阻塞。绑定失败时 errno 里有原因（端口被占 / 权限）。
 *          ⚠️ 端口 < 1024 需要 root。
 */
stun_server_t *stun_server_create(uint16_t u16_port, const char *psz_bind_ip,
                                  stun_recv_fn fn_recv, void *p_recv_user);

/**
 * @brief   销毁（会自动 stop）
 */
void stun_server_destroy(stun_server_t *pst_server);

/**
 * @brief   设置日志回调（需在 start 之前调用）
 */
void stun_server_set_log(stun_server_t *pst_server, stun_server_log_fn fn_log,
                         void *p_log_user);

/**
 * @brief   设置 ICE 密码（对应 SDP 的 a=ice-pwd:）
 *
 * @param   psz_pwd 密码字符串。★ 就是这个字符串本身，不是它的 hash。
 *                  传 NULL 或 "" 则关闭 MI 校验与签名。
 * @return  0: 成功; -1: 参数错误（密码过长或句柄为空）
 *
 * @note    ⚠️ 必须在 start 之前或 stop 之后调用 —— 运行中改会导致
 *          当前正在处理的包用错密钥。本函数内部会检查并返回 -1。
 */
int32_t stun_server_set_ice_pwd(stun_server_t *pst_server, const char *psz_pwd);

/**
 * @brief   启动工作线程
 * @return  0: 成功; -1: 失败（已启动 / pthread_create 失败）
 */
int32_t stun_server_start(stun_server_t *pst_server);

/**
 * @brief   停止工作线程（会等待线程退出，最多等 ~1 秒）
 * @return  0: 成功; -1: 失败
 */
int32_t stun_server_stop(stun_server_t *pst_server);

/**
 * @brief   取实际绑定端口（创建时传 0 的情况下有用）
 */
uint16_t stun_server_get_port(const stun_server_t *pst_server);

/**
 * @brief   读统计（不重置）
 */
int32_t stun_server_get_stats(const stun_server_t *pst_server,
                              stun_server_stats_t *pst_stats);

/* ============================ 纯逻辑（可脱离 socket 单测）============================ */

/**
 * @brief   处理一个收到的 UDP 包，必要时生成响应
 *
 * @param   pst_server     服务器（提供 ice_pwd 与统计）
 * @param   pu8_in         收到的数据
 * @param   u32_in_len     长度
 * @param   pu8_src_ip     源 IP（4 字节 IPv4）
 * @param   u16_src_port   源端口（主机字节序）
 * @param   pu8_out        输出缓冲
 * @param   u32_out_cap    输出容量（建议 >= 256）
 * @param   pu32_out_len   出参：响应长度。★ 出错时为 0
 *
 * @return  STUN_OK           生成了响应（*pu32_out_len > 0）
 *          STUN_SRV_NOT_STUN 不是 STUN 包（*pu32_out_len = 0）→ 调用方转给媒体层
 *          其他负值          是 STUN 包但处理失败 → 【应静默丢弃，不要响应】
 *
 * @note    ★ 这个函数不碰 socket，可在宿主机上完整单测。
 *          ★ 返回值语义是刻意设计的：
 *            "不是 STUN" 和 "是 STUN 但坏了" 必须区分 ——
 *            前者要转发，后者要丢弃。
 */
int32_t stun_server_handle_packet(stun_server_t *pst_server,
                                  const uint8_t *pu8_in, uint32_t u32_in_len,
                                  const uint8_t *pu8_src_ip,
                                  uint16_t u16_src_port,
                                  uint8_t *pu8_out, uint32_t u32_out_cap,
                                  uint32_t *pu32_out_len);

#ifdef __cplusplus
}
#endif

#endif /* STUN_SERVER_H_ */