/**
 * @file    dtls_session.h
 * @brief   DTLS 1.2 服务端会话 —— 包装 OpenSSL，用于 WebRTC 的密钥协商
 * @author  oysh
 * @date    2026-09-19
 *
 * ====================== DTLS 在 WebRTC 里的位置 ======================
 *
 *   ICE 打通 UDP 通路后（关卡 2）
 *        ↓
 *   DTLS 握手（本模块）—— 协商出【SRTP 密钥】
 *        ↓
 *   SRTP 加密媒体（关卡 1 已就绪）
 *
 * 三步缺一不可：ICE 找到路 → DTLS 谈密钥 → SRTP 传数据。
 *
 * ====================== 为什么用 OpenSSL 而不是自研 ======================
 *
 * DTLS = TLS 的 UDP 版本，握手涉及：ECDHE 密钥交换、X.509 证书、
 * RSA/ECDSA 签名、Finished 校验、cookie 防放大、重传定时器…
 * 手写是几万行且极易出安全漏洞。【大厂也都用 OpenSSL/BoringSSL】。
 *
 * 我们自研的是【协议逻辑】（哪些 flight、SDP 里写什么、密钥怎么分流），
 * 密码学原语交库 —— 这与关卡 1（libsrtp）、关卡 2（STUN 自研但用标准
 * 算法）的原则一致。
 *
 * ====================== 设备端只需 3 个 flight ======================
 *
 *   浏览器(client)                      设备(server, 本模块)
 *   ─────────────────────────────────────────────────────────
 *   ClientHello ────────────────────►
 *                                       ① ServerHello
 *                                          + Certificate
 *                                          + ServerKeyExchange
 *                                          + ServerHelloDone
 *             ◄────────────────────
 *   Certificate + ClientKeyExchange
 *   + CertificateVerify
 *   + ChangeCipherSpec + Finished ──►
 *                                       ② ChangeCipherSpec + Finished
 *             ◄────────────────────
 *                                       ③ 导出 SRTP keying material
 *
 * ★ 浏览器【必须是 client】（WebRTC 规范：设备是 setup:passive）
 *
 * ====================== ⚠️ DTLS 三个必踩的坑 ======================
 *
 *  ① Cookie 交换（防反射放大）
 *     DTLS 服务端必须先回 HelloVerifyRequest（带 cookie），
 *     客户端原样回带 cookie 后才继续 —— 防止攻击者伪造源 IP 做放大器。
 *     OpenSSL 需要 SSL_OP_COOKIE_EXCHANGE + 两个回调。
 *
 *  ② UDP 没有"连接"，但 OpenSSL 的 BIO 需要 connect()
 *     用 BIO_new_dgram + BIO_ctrl(BIO_CTRL_DGRAM_SET_CONNECTED) 把
 *     对端地址绑上去。否则 send/recv 行为诡异。
 *
 *  ③ 握手超时要用 DTLSv1_handle_timeout()
 *     DTLS 有重传机制（UDP 会丢包），必须定期调它。
 *     忘了调 → 握手卡死，且不报错。
 */

#ifndef DTLS_SESSION_H_
#define DTLS_SESSION_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/** SRTP keying material 长度（AES128_CM_HMAC_SHA1_80 需要 60 字节）
 *  = client_key(16) + server_key(16) + client_salt(14) + server_salt(14) */
#define DTLS_SRTP_KEY_LEN_CM        (60u)

/** AES-128-GCM 的 keying material 长度（56 字节）*/
#define DTLS_SRTP_KEY_LEN_GCM       (56u)

/** SHA-256 指纹的字符串最长长度（32 字节 → 95 个字符 "xx:xx:..." + NUL）*/
#define DTLS_FINGERPRINT_STR_MAX    (96u)

/**
 * @brief SRTP keying material 的导出标签（WebRTC 规定，不能改）
 * @note  RFC 5764 §4.2。这个字符串写错 → 导出的密钥全是垃圾，
 *        而握手本身会成功 —— 症状是"握手成功但媒体全解不开"。
 */
#define DTLS_SRTP_EXPORT_LABEL      "EXTRACTOR-dtls_srtp"

/** 握手默认超时（秒）*/
#define DTLS_HANDSHAKE_TIMEOUT_SEC  (30)

/* ============================ 返回码 ============================ */

#define DTLS_OK                     (0)
#define DTLS_ERR_PARAM              (-1)
#define DTLS_ERR_SSL_CTX            (-2)    /**< 创建 SSL_CTX 失败 */
#define DTLS_ERR_CERT               (-3)    /**< 加载证书/私钥失败 */
#define DTLS_ERR_SOCKET             (-4)
#define DTLS_ERR_HANDSHAKE          (-5)    /**< 握手失败 */
#define DTLS_ERR_TIMEOUT            (-6)
#define DTLS_ERR_EXPORT_KEY         (-7)    /**< 导出 keying material 失败 */
#define DTLS_ERR_BUSY               (-8)    /**< 已在运行 */

/* ============================ 统计 ============================ */

typedef struct
{
    uint64_t u64_handshake_attempts;    /**< 握手尝试次数 */
    uint64_t u64_handshake_ok;          /**< 成功次数 */
    uint64_t u64_handshake_failed;      /**< 失败次数 */
    uint64_t u64_cookie_sent;           /**< 发出 HelloVerifyRequest 次数 */
    uint64_t u64_timeouts;              /**< DTLS 重传超时次数 */
    uint64_t u64_key_exported;          /**< 成功导出密钥次数 */
} dtls_stats_t;

/* ============================ 日志回调 ============================ */

/**
 * @brief 日志回调
 * @note  与 stun_server 同样的设计：本模块不直接依赖 cam_log，
 *        以便在宿主机独立单测（cam_log 会去写 /userdata/log/）。
 */
typedef void (*dtls_log_fn)(const char *psz_line, void *p_user);

/* ============================ 句柄 ============================ */

typedef struct dtls_session_t dtls_session_t;

/* ============================ 生命周期 ============================ */

/**
 * @brief   创建 DTLS 服务端会话（不绑定 socket）
 *
 * @param   psz_cert_path   证书文件路径（PEM）。传 NULL 则【自动生成自签证书】
 *                          （调试友好，但每次启动指纹都变）
 * @param   psz_key_path    私钥文件路径（PEM）。与证书配对
 * @param   psz_srtp_profile
 *                          SRTP 保护配置，如 "SRTP_AES128_CM_SHA1_80"
 *                          传 NULL 用默认值（同上）
 *
 * @return  成功: 句柄; 失败: NULL
 *
 * @note    ⚠️ 必须在 start 之前调用 dtls_session_get_fingerprint 拿到指纹，
 *          写进 SDP 的 a=fingerprint。
 */
dtls_session_t *dtls_session_create(const char *psz_cert_path,
                                    const char *psz_key_path,
                                    const char *psz_srtp_profile);

/** 销毁（会自动 stop）*/
void dtls_session_destroy(dtls_session_t *pst_session);

/**
 * @brief   复位会话，使其可以重新握手（★ 浏览器刷新 / 换客户端重连用）
 *
 * @note    释放 SSL 对象与对端地址，回到"未握手"状态，证书/指纹不变。
 *
 *          ⚠️⚠️ 为什么必须有这个函数：
 *            dtls_session_handshake() 会把 SSL 对象挂到 socket 上，
 *            且【失败时也不清理】。于是该会话变成"一次性"的：
 *            第二次调用立刻返回 DTLS_ERR_BUSY，永久锁死。
 *
 *            症状（实测踩过）：
 *              · 第一个浏览器正常出画面
 *              · 换手机 / 刷新页面后画面永久卡住
 *              · 日志以 4.5 万行/秒刷 "DTLS 握手失败：会话已在握手或已握手"
 *
 *          ⚠️ 调用者必须在【同一个线程】里释放 ——
 *            如果握手正在别的线程里跑（内联在收包线程），
 *            在这里 SSL_free 会造成 use-after-free。
 */
void dtls_session_reset(dtls_session_t *pst_session);

/** 设置日志回调（需在 start 之前）*/
void dtls_session_set_log(dtls_session_t *pst_session, dtls_log_fn fn_log,
                          void *p_log_user);

/* ============================ 证书指纹 ============================ */

/**
 * @brief   取证书的 SHA-256 指纹（SDP 里 a=fingerprint 用）
 *
 * @param   pst_session     会话
 * @param   psz_out         输出缓冲
 * @param   u32_out_cap     容量，建议 DTLS_FINGERPRINT_STR_MAX
 *
 * @return  0: 成功; 负值: 失败
 *
 * @note    输出格式是【大写十六进制、冒号分隔】，如：
 *            AB:CD:EF:01:...
 *          ★ 这个格式必须与 SDP 里 a=fingerprint:sha-256 的写法一致。
 *            Chrome 会比对 SDP 里的指纹与 DTLS 握手中证书的指纹，
 *            不一致直接拒绝 —— 这是 WebRTC 的信任模型（无 CA）。
 */
int32_t dtls_session_get_fingerprint(const dtls_session_t *pst_session,
                                     char *psz_out, uint32_t u32_out_cap);

/* ============================ 握手 ============================ */

/**
 * @brief   在【已 bind 的 UDP socket】上完成一次 DTLS 握手（阻塞）
 *
 * @param   pst_session 会话
 * @param   s32_fd      UDP socket 描述符。★ 只 bind，【不要】connect ——
 *                      DTLSv1_listen() 内部要用它收发任意来源的 ClientHello
 *                      来完成 cookie 往返；绑定了地址反而收不到
 * @param   u32_timeout_sec 握手超时秒数，0 用默认值
 *
 * @return  DTLS_OK / DTLS_ERR_*
 *
 * @note    ★ 阻塞函数，正常情况 1-3 个 RTT（局域网 <50ms）。
 *          ⚠️ 单线程设计 —— 一次只服务一个客户端。多客户端需要
 *             每客户端一个 dtls_session_t（关卡 6 再考虑）。
 *
 *          【为什么要求 socket 已 connect】
 *            DTLS 的 cookie 校验、重传定时器都依赖固定的对端地址；
 *            用 recvfrom 处理任意来源会让 OpenSSL 的 BIO 状态错乱。
 *            调用方应在收到第一个 ClientHello 时 connect() 到该来源。
 */
int32_t dtls_session_handshake(dtls_session_t *pst_session, int32_t s32_fd,
                               uint32_t u32_timeout_sec);

/**
 * @brief   导出 SRTP keying material
 *
 * @param   pst_session     已握手成功的会话
 * @param   pu8_out         输出缓冲
 * @param   u32_out_len     需要的字节数（CM=60 / GCM=56）
 *
 * @return  0: 成功; 负值: 失败
 *
 * @note    ⚠️⚠️ 导出的是【双向合并】的密钥材料，拆分顺序见 RFC 5764 §4.2：
 *            client_key(16) ‖ server_key(16) ‖ client_salt(14) ‖ server_salt(14)
 *          ★ 是【按类型分组】，不是"client 的 key+salt ‖ server 的 key+salt"。
 *            搞错 → 握手成功但媒体全解不开（关卡 4 的典型失败）。
 *          ★ server_* 是【本设备发送】用的，client_* 是【接收】用的。
 *          ★ 导出后应立即用 dtls_session_destroy 释放会话，
 *            让 OpenSSL 清掉内部密钥状态（减少内存中密钥残留窗口）。
 */
int32_t dtls_session_export_srtp_key(dtls_session_t *pst_session,
                                     uint8_t *pu8_out, uint32_t u32_out_len);

/**
 * @brief   取协商出的 SRTP profile 名（调试用）
 * @return  常量字符串；未协商则返回 "(none)"
 */
const char *dtls_session_get_negotiated_srtp(const dtls_session_t *pst_session);

/** 读统计 */
int32_t dtls_session_get_stats(const dtls_session_t *pst_session,
                               dtls_stats_t *pst_stats);

/** 把返回码转成可读字符串 */
const char *dtls_session_strerror(int32_t s32_ret);

#ifdef __cplusplus
}
#endif

#endif /* DTLS_SESSION_H_ */