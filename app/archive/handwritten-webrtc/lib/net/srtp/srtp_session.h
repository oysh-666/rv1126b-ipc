/**
 * @file    srtp_session.h
 * @brief   SRTP 加解密会话（RFC 3711）—— 对 libsrtp 的薄封装
 * @author  oysh
 * @date    2026-09-19
 *
 * ============================ SRTP 是什么 ============================
 *
 * SRTP = RTP + 每包加密（AES-CTR）+ 每包认证（HMAC-SHA1）
 *
 *   明文 RTP:  [ RTP 头 12B ][ payload N B ]
 *   SRTP 包:   [ RTP 头 12B ][ 密文 payload N B ][ 认证标签 10B ]
 *                ^^^^^^^^^^^ 头保持明文（路由要用）
 *                                ^^^^^^^^^^^^^^ AES-CTR 逐包加密
 *                                                 ^^^^^^^^^^^^ 防篡改
 *
 * 【为什么不用 TLS】TLS 是【连续字节流】加密 —— 丢一个包后面全乱（队头阻塞）。
 * RTP 是【独立包】语义 —— 丢一个包只影响那一帧。SRTP 用 CTR 模式逐包
 * 独立加密，每包有独立的密钥流位置，丢包互不影响。
 *
 * ====================== 本项目用到的两个能力 =========================
 *
 *   发送侧：srtp_session_protect()    明文 RTP → SRTP（加密 + 盖戳）
 *   接收侧：srtp_session_unprotect()  SRTP → 明文 RTP（验证 + 解密）
 *
 * 【本项目第一版只用 protect】单向视频（设备 → 浏览器）。
 * unprotect 为关卡 9 双向音频预留，现在就写好接口，避免以后返工。
 *
 * ========================= 密钥从哪来 ==============================
 *
 *   关卡 1（当前）：密钥【写死】—— 只为验证加解密正确，不连真实对端
 *   关卡 4：密钥由 DTLS 握手导出（SSL_export_keying_material 之类）
 *
 * 本模块【不关心密钥怎么来的】—— 只要拿到 30 字节就干活。
 * 这是有意的解耦：先独立把 SRTP 调通，再接 DTLS。
 *
 * ======================= 重要：缓冲区要留够 =========================
 *
 * srtp_protect() 是【就地加密】，会在包的【尾部追加】认证标签。
 * libsrtp 要求调用方保证尾部有 SRTP_MAX_TRAILER_BYTES(144) 字节可写空间，
 * 否则它会越界写 —— 症状是堆破坏，随机崩溃，极难定位。
 *
 * ⚠️ 所以现有 rtp_h264.h 的 RTP_MAX_PACKET_BYTES 必须加大，
 *    见本文件末尾 SRTP_PACKET_BUF_BYTES 的说明。
 */

#ifndef SRTP_SESSION_H_
#define SRTP_SESSION_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/**
 * @brief SRTP 加密套件（cipher suite）
 * @note  ★ 数值必须与 RFC 5764 §4.1.2 / WebRTC 的 use_srtp 扩展一致 ——
 *           关卡 3 协商时要在 SDP/DTLS 里传这个数值，不能自己定。
 *        两者都在 RFC 3711 里定义，Chrome 都支持。
 */
typedef enum
{
    /** AES-128 计数器模式 + HMAC-SHA1-80（10 字节标签）
     *  ★ WebRTC 的【强制】套件，兼容性最好，第一版用这个 */
    SRTP_CIPHER_AES128_CM_HMAC_SHA1_80 = 0x0001,

    /** AEAD AES-128-GCM（16 字节标签，不需要单独的 HMAC）
     *  更新更安全，但要求对端也支持。留作后续切换。 */
    SRTP_CIPHER_AEAD_AES_128_GCM = 0x0007

} srtp_cipher_profile_t;

/** AES-128 的 master key 长度 */
#define SRTP_MASTER_KEY_BYTES       (16u)

/** AES-CM 的 master salt 长度（112 位 = 14 字节，不是 16！）*/
#define SRTP_MASTER_SALT_BYTES_CM   (14u)

/** AES-GCM 的 master salt 长度（96 位 = 12 字节）*/
#define SRTP_MASTER_SALT_BYTES_GCM  (12u)

/** ★ libsrtp 的 policy.key 需要一次给全：master_key ‖ master_salt
 *  ⚠️ 这不是 DTLS 导出的 60 字节！DTLS 导出的含【收发两个方向】，
 *     这里是【单方向】的。关卡 4 拆分时别搞混。 */
#define SRTP_KEY_MATERIAL_BYTES_CM  (SRTP_MASTER_KEY_BYTES + SRTP_MASTER_SALT_BYTES_CM)   /* 30 */
#define SRTP_KEY_MATERIAL_BYTES_GCM (SRTP_MASTER_KEY_BYTES + SRTP_MASTER_SALT_BYTES_GCM)  /* 28 */

/** 认证标签长度（加密后包尾多出的字节数）*/
#define SRTP_TAG_BYTES_CM           (10u)   /* HMAC-SHA1-80 → 80 bit = 10 字节 */
#define SRTP_TAG_BYTES_GCM          (16u)   /* 完整 128 bit GCM tag */

/**
 * @brief   ★★ libsrtp 要求的【缓冲区尾部预留量】= 144 字节
 *
 * 为什么不等于上面的标签长度？因为 libsrtp 还要支持 MKI
 * （Master Key Index，最多 128 字节）。头文件里写得很明确：
 *
 *   SRTP_MAX_TAG_LEN     = 16
 *   SRTP_MAX_MKI_LEN     = 128
 *   SRTP_MAX_TRAILER_LEN = 16 + 128 = 144
 *
 *   @warning This function assumes that it can write SRTP_MAX_TRAILER_LEN
 *   into the location in memory immediately following the RTP packet.
 *   Callers MUST ensure that this much writable memory is available.
 *
 * 本项目不用 MKI，实际只写 10 字节。但【必须按 144 预留】——
 * 这是 libsrtp 的契约，不遵守就是未定义行为。
 */
#define SRTP_MAX_TRAILER_BYTES      (144u)

/**
 * @brief   本项目 RTP 包缓冲区的推荐大小（含加密尾部 + 头富余）
 *
 * = 【现有 rtp_h264.h 的 RTP_MAX_PACKET_BYTES 要改成这个】
 *
 * 现有：RTP_HEADER_BYTES(12) + RTP_DEFAULT_MAX_PAYLOAD(1400) = 1412
 * 应改：1412 + SRTP_MAX_TRAILER_BYTES(144)                  = 1556
 *
 * ⚠️ 只改宏值即可，不改任何逻辑 —— 缓冲区开大无害（实际发送长度仍由
 *    srtp_session_protect 回填的 *pu32_len 决定）。
 */
#define SRTP_PACKET_BUF_BYTES       (12u + 1400u + SRTP_MAX_TRAILER_BYTES)   /* 1556 */

/** 重放窗口大小（接收侧用）。
 *  128 表示"最近 128 个包内不允许重复"，足够吸收网络乱序。
 *  太大浪费内存与检查时间，太小会把正常乱序误判为重放。 */
#define SRTP_REPLAY_WINDOW          (128u)

/* ============================ 统计 ============================ */

/**
 * @brief 会话统计（排障用）
 * @note  ★ 这些计数不加锁。单线程调用 protect/unprotect 时安全；
 *        多线程需要调用方自己保证串行化。
 */
typedef struct
{
    uint64_t protected_count;       /**< 成功加密的包数 */
    uint64_t protect_failed_count;  /**< 加密失败次数（正常应为 0）*/
    uint64_t unprotected_count;     /**< 成功解密的包数 */
    uint64_t auth_failed_count;     /**< 认证失败次数 ← ★ 被篡改/密钥不匹配 */
    uint64_t replay_failed_count;   /**< 重放拒绝次数 ← ★ 关卡 7 重传时会涨 */
    uint64_t too_short_count;       /**< 长度不足被拒的包数 */

    /* ---- SRTCP（关卡 7）---- */
    uint64_t protected_rtcp_count;      /**< 成功加密的 RTCP 包数 */
    uint64_t protect_rtcp_failed_count; /**< RTCP 加密失败次数 */
    uint64_t unprotected_rtcp_count;    /**< 成功解密的 RTCP 包数 */
    uint64_t auth_rtcp_failed_count;    /**< RTCP 认证失败 ← ★ 密钥/篡改问题 */
    uint64_t replay_rtcp_failed_count;  /**< RTCP 重放拒绝 ← ★ 正常（重复 RR）*/
} srtp_session_stats_t;

/* ============================ 接口 ============================ */

/** 会话句柄（不透明，内部藏 libsrtp 的上下文）*/
typedef struct srtp_session_t srtp_session_t;

/**
 * @brief   创建 SRTP 会话
 *
 * @param   en_profile      加密套件，第一版用 SRTP_CIPHER_AES128_CM_HMAC_SHA1_80
 * @param   u32_ssrc        本会话的 SSRC。★ 必须与 rtp_h264 打包器一致 ——
 *                          SSRC 参与密钥流计算（进 IV），不一致就解不开。
 * @param   pu8_key         密钥材料，长度见下表：
 *                            AES128_CM_HMAC_SHA1_80 → 30 字节
 *                            AEAD_AES_128_GCM       → 28 字节
 *                          布局：master_key(前 16) ‖ master_salt(后 14 或 12)
 *                          ★ 函数内部【拷贝一份】，调用方可以立刻释放原缓冲。
 * @param   b_allow_repeat_tx
 *                          ★ 关卡 7 的关键开关：
 *                            0 = 禁止同 SEQ 重传（严格，默认）
 *                            1 = 允许同 SEQ 重传（NACK 重传必需）
 *                          第一版填 0；做 NACK 时改 1。
 *                          注：重传的包 payload 必须与首次【完全相同】，
 *                              否则安全性被破坏。
 *
 * @return  成功: 会话句柄（须由 srtp_session_destroy 释放）
 *          失败: NULL（参数错误 / 内存不足 / libsrtp 初始化失败）
 *
 * @note    非阻塞。首次调用时会自动完成 libsrtp 的全局初始化
 *          （内部有一次性保护，多次创建会话安全）。
 */
srtp_session_t *srtp_session_create(srtp_cipher_profile_t en_profile,
                                    uint32_t u32_ssrc,
                                    const uint8_t *pu8_key,
                                    int32_t b_allow_repeat_tx);

/**
 * @brief   创建 SRTP 会话（可指定是否用于 RTCP）★ 关卡 7 新增
 *
 * @param   b_for_rtcp  0 = 媒体（RTP）；1 = 控制（RTCP）
 *
 * @note    ★★ 为什么 RTCP 需要【单独的会话】—— 这是实测踩到的一个大坑：
 *
 *   libsrtp 处理 RTCP 时会拿【RTCP 包自己的 sender SSRC】去查找 stream
 *   （见 libsrtp `srtp/srtp.c` 的 `srtp_protect_rtcp_mki()`：
 *    `stream = srtp_get_stream(ctx, hdr->ssrc)`）。
 *
 *   而 RTCP 包的 sender SSRC 是【对端（浏览器）】的 SSRC ——
 *   它当然不等于我们 `ssrc_specific` 指定的媒体 SSRC。
 *   于是查找失败 → 返回 `srtp_err_status_no_ctx`(13)。
 *
 *   症状极具迷惑性：
 *     · 我们的 RTP 发送完全正常（`srtp_protect` 用媒体 SSRC，匹配）
 *     · 单独解/加密 RTCP 却总是失败，错误码是 13（"没有上下文"）
 *     · 看起来像"SRTCP 没编译进去"，实际是 SSRC 查找策略不匹配
 *
 *   ★ 解法：RTCP 会话用 `ssrc_any_outbound` ——
 *     它允许 libsrtp 为"任意发送方 SSRC"动态插入一个 stream，
 *     于是无论浏览器用什么 SSRC 发 RTCP，都能正确处理。
 *
 *   ⚠️ 不能把媒体会话也改成 any_outbound：
 *     那会失去"SSRC 必须匹配"的校验，串流（喂错 SSRC 的包）不再被拦。
 *     所以必须【两个独立的会话】—— 密钥可以相同（同一方向的密钥），
 *     但 SSRC 策略不同。
 */
srtp_session_t *srtp_session_create_ex(srtp_cipher_profile_t en_profile,
                                       uint32_t u32_ssrc,
                                       const uint8_t *pu8_key,
                                       int32_t b_allow_repeat_tx,
                                       int32_t b_for_rtcp);

/**
 * @brief   销毁会话
 * @param   pst_session 会话，可为 NULL（安全）
 * @note    非阻塞。
 */
void srtp_session_destroy(srtp_session_t *pst_session);

/**
 * @brief   加密一个 RTP 包（就地）
 *
 * @param   pst_session 会话
 * @param   pu8_pkt     ★【就地修改】指向完整的 RTP 包（含 12 字节头）
 * @param   pu32_len    入参 = 当前包长（头 + payload）；
 *                      出参 = 加密后包长（原值 + 10 或 16）
 * @param   u32_capacity
 *                      pu8_pkt 缓冲区的【总容量】。函数会检查
 *                      *pu32_len + SRTP_MAX_TRAILER_BYTES <= capacity，
 *                      不满足直接返回 -1（宁可失败也不能越界写）。
 *
 * @return  0: 成功; -1: 参数错误 / 容量不足 / libsrtp 报错
 *
 * @note    ★ SEQ 与 SSRC 从【包头的字节】里读，不由本函数维护 ——
 *            这是与 libsrtp 一致的设计，也是 NACK 重传能工作的前提
 *            （重传时把缓冲里的原包再喂一次即可，不需要额外状态）。
 *          ★ 明确【不支持】多线程并发调用同一会话。
 */
int32_t srtp_session_protect(srtp_session_t *pst_session, uint8_t *pu8_pkt,
                             uint32_t *pu32_len, uint32_t u32_capacity);

/**
 * @brief   解密一个 SRTP 包（就地）
 *
 * @param   pst_session 会话
 * @param   pu8_pkt     指向收到的 SRTP 包
 * @param   pu32_len    入参 = 收到的包长；出参 = 解密后包长（原值 - 标签长）
 * @param   u32_capacity pu8_pkt 缓冲容量（解密不会变长，一般传 *pu32_len 即可）
 *
 * @return  0: 成功
 *         -1: 参数错误 / 长度不足
 *         -2: 认证失败（auth_fail）—— ★ 包被篡改或密钥不对，【必须丢弃】
 *         -3: 重放被拒（replay_fail）—— ★ 旧包/重传包
 *             关卡 7 做 NACK 时必须区分这种情况：它不是错误，
 *             而是"这个包我已经处理过了"，直接忽略即可
 *
 * @note    ★ 返回 -2 / -3 时【不能】把包交给解码器 —— 内容已经不可信。
 *          ★ 关卡 9（双向音频）才会真正用上本函数；现在可以先写不用。
 */
int32_t srtp_session_unprotect(srtp_session_t *pst_session, uint8_t *pu8_pkt,
                               uint32_t *pu32_len, uint32_t u32_capacity);

/* ================================================================
 * ★ SRTCP（RTCP 的加密版本）—— 关卡 7 新增
 * ================================================================ */

/**
 * @brief   加密一个 RTCP 包（就地）—— SRTCP
 *
 * @param   pst_session 会话
 * @param   pu8_pkt     ★【就地修改】指向完整的 RTCP 包（含 4 字节头）
 * @param   pu32_len    入参 = 当前包长；出参 = 加密后包长（**+14** 字节）
 * @param   u32_capacity pu8_pkt 缓冲容量
 *
 * @return  0: 成功; -1: 参数错误 / 容量不足 / libsrtp 报错
 *
 * @note    ★★ SRTP 与 SRTCP 的封装【完全不同】，不能混用：
 *
 *   | | SRTP | SRTCP |
 *   |---|---|---|
 *   | 尾部附加 | 认证标签 10B | **4B 索引 + 10B 标签 = 14B** |
 *   | 加密范围 | 整个 payload | payload（**头 8 字节保持明文**）|
 *   | 索引 | 无（靠 SEQ）| ★ 显式 32 位 E+SRTCP-index |
 *
 *   ⚠️ 为什么 SRTCP 要多 4 字节索引：
 *     RTCP 没有 SEQ 字段，接收侧无法判断"这是重放还是新包"，
 *     所以加密时把索引显式写进包里（最高位 E=1 表示已加密）。
 *
 *   ⚠️ **头 8 字节必须保持明文**：前 4 字节（V/P/RC/PT/长度）用于路由，
 *     第 5~8 字节是发送方 SSRC。libsrtp 会自动处理，不用手工跳过。
 *
 *   ⚠️ SRTP_MAX_TRAILER_BYTES(144) 对 SRTCP 也适用 —— 缓冲一样要留够。
 */
int32_t srtp_session_protect_rtcp(srtp_session_t *pst_session, uint8_t *pu8_pkt,
                                  uint32_t *pu32_len, uint32_t u32_capacity);

/**
 * @brief   解密一个 SRTCP 包（就地）—— SRTCP
 *
 * @param   pst_session 会话
 * @param   pu8_pkt     指向收到的 SRTCP 包
 * @param   pu32_len    入参 = 收到的包长；出参 = 解密后包长（**-14**）
 * @param   u32_capacity pu8_pkt 缓冲容量
 *
 * @return  0: 成功
 *         -1: 参数错误 / 长度不足
 *         -2: 认证失败（★ 必须丢弃，内容不可信）
 *         -3: 重放被拒（★ 对 RTCP 是正常的 —— 重复的 RR/PLI 忽略即可）
 *
 * @note    ★★ 这是【关卡 7 的关键前置】：浏览器发来的 PLI / NACK / RR
 *          全都是 SRTCP 加密的。不解密 → 收到的是一堆密文 →
 *          解析出垃圾 → 表现为"浏览器请求关键帧但我们没反应"。
 *
 *          ⚠️ 返回 -3（重放）时【不要】当错误 —— 浏览器可能因丢包
 *             重发同一个 RR，忽略即可（与 SRTP 侧的语义一致）。
 */
int32_t srtp_session_unprotect_rtcp(srtp_session_t *pst_session, uint8_t *pu8_pkt,
                                    uint32_t *pu32_len, uint32_t u32_capacity);

/** SRTCP 相比明文 RTCP 的固定开销：4 字节索引 + 10 字节认证标签 */
#define SRTCP_OVERHEAD_BYTES        (14u)

/**
 * @brief   按【内容】判断一个包是 RTCP 还是 RTP（★ 关卡 7 分流必需）
 *
 * @param   pu8_data  包数据
 * @param   u32_len   包长
 * @return  1 = RTCP; 0 = 不是 RTCP（当作 RTP/SRTP）
 *
 * @note    ★★ 为什么必须靠内容判断（而不是端口）：
 *            关卡 6 用了 a=rtcp-mux —— RTP 与 RTCP 【共用同一个 UDP 端口】
 *            （WebRTC 强制）。所以收包线程只能用内容区分。
 *
 *          **判据（RFC 5761 §4）**：
 *            · 第 0 字节低 2 位 == 2（版本号必须是 2）
 *            · 第 1 字节 ∈ [192, 223]  → RTCP
 *
 *          原理：RTP 的第 2 字节是 M(1位)+PT(7位)，**PT 只有 7 位**，
 *          最大值 127。而 RTCP 的第 2 字节是完整的 8 位 PT，
 *          已定义的类型（SR/RR/SDES/BYE/APP/RTPFB/PSFB/XR）全在 192~223。
 *
 *          ⚠️ 128~191 是冲突区（RFC 5761 说"理论上两者都可能"），
 *             实践中不会出现，我们按"不是 RTCP"处理（保守）。
 */
int32_t srtp_is_rtcp_packet(const uint8_t *pu8_data, uint32_t u32_len);

/**
 * @brief   读取当前会话的 ROC（Rollover Counter）
 *
 * @param   pst_session 会话
 * @param   pu32_roc    出参，当前回绕计数
 *
 * @return  0: 成功; -1: 参数错误
 *
 * @note    ROC 是 SEQ 每绕一圈回 65536 就 +1 的计数。
 *          按本项目码率 468 包/秒 → 65536/468 ≈ 140 秒绕一圈。
 *
 *          ★ 这个接口是【调试与单测专用】—— 正常业务代码不需要关心 ROC。
 *            它的价值在于：验证回绕行为时可以【直接断言数值】，
 *            而不是靠"密文能不能解开"来间接猜。
 *
 *          例：发 SEQ=65534/65535/0/1/2 五个包，每发一个查一次，
 *              应依次看到 ROC = 0/0/1/1/1。
 */
int32_t srtp_session_get_roc(srtp_session_t *pst_session, uint32_t *pu32_roc);

/**
 * @brief   手动设置 ROC（★ 关卡 4 用）
 *
 * @param   pst_session 会话
 * @param   u32_roc     要设置的 ROC 值
 *
 * @return  0: 成功; -1: 参数错误
 *
 * @note    为什么需要它：DTLS 导出的密钥可能对应一个【非零起点】的 ROC。
 *          没有这个接口，就只能靠"先发够 65536 个包"来把 ROC 推上去 ——
 *          那要等 140 秒。关卡 4 调试时会很需要。
 */
int32_t srtp_session_set_roc(srtp_session_t *pst_session, uint32_t u32_roc);

/**
 * @brief   读取统计（排障用，不重置）
 * @param   pst_session 会话
 * @param   pst_stats   出参，可为 NULL（则什么都不做）
 * @return  0: 成功; -1: 参数错误
 */
int32_t srtp_session_get_stats(srtp_session_t *pst_session,
                               srtp_session_stats_t *pst_stats);

/**
 * @brief   清零统计
 * @param   pst_session 会话
 */
void srtp_session_reset_stats(srtp_session_t *pst_session);

/**
 * @brief   把错误码转成可读字符串（日志用）
 * @param   s32_ret srtp_session_protect / unprotect 的返回值
 * @return  常量字符串，不需要释放
 */
const char *srtp_session_strerror(int32_t s32_ret);

#ifdef __cplusplus
}
#endif

#endif /* SRTP_SESSION_H_ */