/**
 * @file    dtls_srtp.h
 * @brief   DTLS ↔ SRTP 密钥对接（RFC 5764 §4.2）—— 关卡 4
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== 这个模块解决什么问题 ====================
 *
 *   关卡 3 拿到了 60 字节 keying material（一堆原始字节）
 *   关卡 1 需要一个 30 字节的 key（master_key ‖ master_salt）
 *
 *   中间的【翻译】就是本模块的全部职责：
 *
 *     DTLS 60B ──拆分──► send 30B ──► srtp_session_create()  ──► 发媒体
 *                    └─► recv 30B ──► srtp_session_create()  ──► 收媒体
 *
 * ==================== ⚠️⚠️ 最容易错的地方 ====================
 *
 * 【错误理解】（90% 的人第一次都这么想）：
 *
 *     client 的 (key+salt) ‖ server 的 (key+salt)
 *
 * 【正确布局】—— 按【类型】分组，不是按【方向】分组：
 *
 *     偏移    长度   内容                 谁用它
 *     ─────────────────────────────────────────────────────
 *     [ 0..15]  16   client_write_key    对端发→我们收
 *     [16..31]  16   server_write_key    我们发→对端收
 *     [32..45]  14   client_write_salt   前 16 字节 key 的盐
 *     [46..59]  14   server_write_salt   后 16 字节 key 的盐
 *
 * ⚠️ 注意 salt 在【后面】，且 14 字节（不是 16）—— 112 位是
 *    AES-CM 的规范长度（RFC 3711 §3.2.1）。
 *
 * ⚠️ 还要注意 key 与 salt 的【配对关系】：
 *       client_write_key(0..15) 配 client_write_salt(32..45)
 *       server_write_key(16..31) 配 server_write_salt(46..59)
 *    不是相邻的 30 字节！要跨过 16 字节去取自己的 salt。
 *
 * 【搞错的症状】：DTLS 握手【完全成功】，日志一切正常，
 *   但媒体【全部解不开】（对端报认证失败）。
 *   因为双方都以为自己算错了 —— 极难定位，容易误判成
 *   "加密算法不对"或"libsrtp 有问题"。
 *
 * ==================== 权威依据 ====================
 *
 * RFC 5764 §4.2 "The Use of DTLS-SRTP in WebRTC"：
 *
 *   keying_material = PRF(master_secret, "EXTRACTOR-dtls_srtp", ...)
 *                     = client_write_key ‖ server_write_key ‖
 *                       client_write_salt ‖ server_write_salt
 *
 * 参考实现（本项目已逐行对照，结论一致）：
 *   ~/go/pkg/mod/github.com/pion/srtp/v2@v2.0.18/keying.go:33-56
 *
 * ==================== 谁是 client / server ====================
 *
 * WebRTC 规范：**offer 方永远是 DTLS client**，answer 方是 server。
 * 本设备是 answer 方（SDP 里写 a=setup:passive）→ **我们是 server**。
 *
 * 所以：
 *   我们【发送】用 server_write_key/salt  （对端用 client_* 收）
 *   我们【接收】用 client_write_key/salt  （对端用 server_* 发）
 *
 * ★ 正好是"用对方的名字"—— 这个对称性可以用来记忆：
 *     每一方【发】用自己角色的 key，【收】用对方的 key。
 *
 * ==================== 与 SDP 指纹的关系 ====================
 *
 * keying material 是 DTLS 从【主密钥】派生的，而主密钥是靠证书
 * 私钥签名保护的。所以【指纹校验失败 = 密钥完全不同 = 媒体解不开】。
 * 浏览器会先校验 SDP a=fingerprint 再往下走，我们不用自己实现这一步。
 */

#ifndef DTLS_SRTP_H_
#define DTLS_SRTP_H_

#include <stdint.h>

#include "dtls_session.h"
#include "srtp_session.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/** 本设备在 DTLS 里的角色（WebRTC 规范：answer 方 = server）*/
typedef enum
{
    /** 我们是 DTLS server（★ 本项目用这个 —— 设备是 answer 方）*/
    DTLS_SRTP_ROLE_SERVER = 0,

    /** 我们是 DTLS client（保留给将来"设备主动连别人"的场景）*/
    DTLS_SRTP_ROLE_CLIENT = 1

} dtls_srtp_role_t;

/* ============================ 返回码 ============================ */

#define DTLS_SRTP_OK                (0)
#define DTLS_SRTP_ERR_PARAM         (-1)    /**< 参数错误（NULL / 长度不对）*/
#define DTLS_SRTP_ERR_PROFILE       (-2)    /**< 不支持的 cipher profile */
#define DTLS_SRTP_ERR_NO_SESSION    (-3)    /**< 没握手 / 导出失败 */
#define DTLS_SRTP_ERR_CREATE        (-4)    /**< srtp_session_create 失败 */
#define DTLS_SRTP_ERR_ORDER         (-5)    /**< ★ 自检失败：拆分顺序可疑 */

/** 自检失败原因字符串的推荐缓冲大小。
 *  ⚠️ 中文按 UTF-8 是【3 字节/字】，所以这个值要按"最坏字节数"给，
 *     不能按"多少个字"估。 */
#define DTLS_SRTP_REASON_MAX        (160u)

/* ============================ 主结构 ============================ */

/**
 * @brief DTLS-SRTP 会话对（一收一发）
 *
 * ★ 为什么要【两个】srtp_session？
 *   因为 SRTP 的两个方向用【不同的密钥】。合用一个会话在密码学上是错的
 *   （RFC 3711 §3.2.1 明确要求每个方向独立的 master key）。
 *   而且 ROC 是<每方向独立>的 —— 收发的包序号空间不同。
 */
typedef struct
{
    srtp_session_t  *pst_send;      /**< 发送方向（媒体）：用 server_write_* */
    srtp_session_t  *pst_recv;      /**< 接收方向（媒体）：用 client_write_* */

    /* ================================================================
     * ★★ 关卡 7：RTCP 专用的会话（两个方向）
     *
     * 为什么要【独立于媒体】的两个会话 —— 两个原因：
     *
     * ① **SSRC 查找策略不同（关键）**
     *    libsrtp 处理 RTCP 时用【包自己的 sender SSRC】查找 stream：
     *        stream = srtp_get_stream(ctx, hdr->ssrc);
     *    而 RTCP 的 sender SSRC 是【对端】的，不等于我们媒体的 SSRC
     *    → 查找失败 → srtp_err_status_no_ctx (13)。
     *
     *    所以 RTCP 会话必须用 `ssrc_any_outbound`（允许动态插入 stream）。
     *
     *    ⚠️ 症状极具迷惑性：RTP 发送一切正常，单独 RTCP 却总失败，
     *       看起来像"SRTCP 功能没编进去"。
     *
     * ② **索引空间独立（RFC 3711 §3.4）**
     *    SRTCP 有自己独立的 31 位索引计数器（与 RTP 的 SEQ 无关）。
     *    共用一个会话会让两个计数器互相干扰。
     *
     * ★ 密钥与媒体会话相同（同一方向的密钥），只是 SSRC 策略不同。
     *   这是允许的 —— 一个方向一套密钥，可以同时用于 RTP 和 RTCP。
     * ================================================================ */
    srtp_session_t  *pst_send_rtcp; /**< 发送 RTCP（设备→浏览器，如 RR/PLI）*/
    srtp_session_t  *pst_recv_rtcp; /**< 接收 RTCP（浏览器→设备，如 PLI/NACK/RR）*/

    uint32_t         u32_ssrc_local;    /**< 我们发送用的 SSRC */
    uint32_t         u32_ssrc_remote;   /**< 对端发送用的 SSRC（预留，第一版可能为 0）*/

    dtls_srtp_role_t en_role;
    srtp_cipher_profile_t en_profile;

    /** 拷贝一份原始 60 字节 —— 排障时能直接打出来比对，不用重握手。
     *  ★ 这是含【收发双方】密钥的敏感数据，destroy 时要抹掉。 */
    uint8_t          au8_keying_material[DTLS_SRTP_KEY_LEN_CM];
    uint32_t         u32_keying_len;

} dtls_srtp_pair_t;

/* ============================ API ============================ */

/**
 * @brief   从 DTLS 握手结果【自动】建立一对 SRTP 会话
 *
 * @param   pst_dtls     已完成 dtls_session_handshake() 的 DTLS 会话
 * @param   en_role      本设备在 DTLS 里的角色（设备端填 DTLS_SRTP_ROLE_SERVER）
 * @param   u32_ssrc     我们发送时用的 SSRC（必须是本端生成的随机值，不能是 0）
 * @param   u32_ssrc_remote
 *                       对端（浏览器）发送时用的 SSRC。★ 第一版可传 0 ——
 *                       此时接收会话用 wildcard（接受任意 SSRC），
 *                       因为浏览器 offer 里的 SSRC 要解析 SDP 才知道（关卡 5）。
 * @param   b_allow_repeat_tx
 *                       是否允许同 SEQ 重传（关卡 7 的 NACK 需要 1，第一版填 0）
 *
 * @return  成功: 会话对句柄（须由 dtls_srtp_pair_destroy 释放）
 *          失败: NULL
 *
 * @note    内部会调用 dtls_session_export_srtp_key() 导出密钥。
 *          ★ 必须先完成握手，否则返回 NULL。
 *          非阻塞。
 */
dtls_srtp_pair_t *dtls_srtp_pair_create_from_dtls(dtls_session_t *pst_dtls,
                                                  dtls_srtp_role_t en_role,
                                                  uint32_t u32_ssrc,
                                                  uint32_t u32_ssrc_remote,
                                                  int32_t b_allow_repeat_tx);

/**
 * @brief   从【已知的 60 字节】建立会话对（测试 / 离线场景用）
 *
 * @param   pu8_material 60 字节 keying material（布局见文件头注释）
 * @param   u32_len      长度，CM profile 必须 = 60，GCM 是 56
 * @param   其余参数同 dtls_srtp_pair_create_from_dtls
 *
 * @return  成功: 会话对；失败: NULL
 *
 * @note    ★ 为什么单独暴露这个接口（而不是只留 from_dtls 一个）：
 *          ① 单测可以喂【写死的已知密钥】，不依赖真实握手
 *          ② 可以和"对端导出的同一份 60 字节"对比 —— 做双向互通验证
 *          ③ 关卡 6 上板跑时，如果握手有问题，可以用它绕过 DTLS 隔离故障
 *          这是"纯逻辑与 I/O 分离"原则的体现（同 stun_server_handle_packet）。
 */
dtls_srtp_pair_t *dtls_srtp_pair_create_from_material(
                                        const uint8_t *pu8_material,
                                        uint32_t u32_len,
                                        dtls_srtp_role_t en_role,
                                        uint32_t u32_ssrc,
                                        uint32_t u32_ssrc_remote,
                                        srtp_cipher_profile_t en_profile,
                                        int32_t b_allow_repeat_tx);

/**
 * @brief   销毁会话对
 * @param   pst_pair 可为 NULL（安全）
 * @note    ★ 会把密钥材料抹零后再释放 —— 防止密钥残留在堆里
 *          （内存被换出到磁盘 / 被 core dump 时泄漏）。
 */
void dtls_srtp_pair_destroy(dtls_srtp_pair_t *pst_pair);

/* ============================ 拆分工具（可单独用/单测）============================ */

/**
 * @brief   按 RFC 5764 §4.2 从 60 字节中取出一个方向的 30 字节
 *
 * @param   pu8_material   60 字节 keying material
 * @param   u32_len        长度（CM=60 / GCM=56）
 * @param   b_for_send     1 = 取"我们发送"用的（server_* 或 client_*，看角色）
 *                         0 = 取"我们接收"用的
 * @param   en_role        我们的角色
 * @param   en_profile     cipher profile（决定 key/salt 长度）
 * @param   pu8_out        出参，30（CM）或 28（GCM）字节
 *                         布局 = master_key(16) ‖ master_salt(14/12)
 *
 * @return  DTLS_SRTP_OK 或错误码
 *
 * @note    ★ 输出布局是 libsrtp 要的格式（key 在前 salt 在后），
 *          而输入布局是 RFC 5764 的（key 分组、salt 分组）——
 *          所以这个函数【必须重排】，不能直接 memcpy。
 */
int32_t dtls_srtp_extract_direction_key(const uint8_t *pu8_material,
                                        uint32_t u32_len,
                                        int32_t b_for_send,
                                        dtls_srtp_role_t en_role,
                                        srtp_cipher_profile_t en_profile,
                                        uint8_t *pu8_out);

/**
 * @brief   自检：验证 60 字节材料的结构看起来是否合理
 *
 * @param   pu8_material  60 字节
 * @param   u32_len       长度
 * @param   psz_reason    失败原因出参（可为 NULL）
 *
 * @note    原因字符串缓冲建议用 DTLS_SRTP_REASON_MAX 字节。
 *          ⚠️ 中文在 UTF-8 下【每字 3 字节】，所以不要按"多少字"估大小 ——
 *             曾经按 64 字节估，结果一条原因就溢出，被 -Werror=format-truncation 拦住。
 *
 * @return  DTLS_SRTP_OK / DTLS_SRTP_ERR_*
 *
 * @note    ⚠️ 只能做【弱检查】—— 密钥是随机字节，没有任何
 *          "结构正确性"可以验证（不像 RTP 头有 version 字段）。
 *          这里只检查：
 *            ① 长度对得上 profile
 *            ② 全零 / 全同字节（几乎必然是导出失败或缓冲未填）
 *            ③ 两个方向的 key 不相等（相等 = 大概率取错偏移）
 *
 *          ★ 真正能证明"拆分正确"的只有一件事：
 *            【和对端独立导出/独立解密的结果对上】。见单测。
 *          所以这个函数【不能替代】端到端验证，只是廉价的早期筛查。
 */
int32_t dtls_srtp_sanity_check(const uint8_t *pu8_material, uint32_t u32_len,
                               char *psz_reason);

/**
 * @brief   打印密钥材料（调试用）
 * @param   psz_tag     前缀标签
 * @param   pu8_material 60 字节
 * @param   u32_len     长度
 * @note    ⚠️ 会输出真实密钥到日志 —— 【只在开发/排障时调用】，
 *          正式固件不要开（或加日志级别控制）。
 */
void dtls_srtp_dump_material(const char *psz_tag, const uint8_t *pu8_material,
                             uint32_t u32_len);

/**
 * @brief   把错误码转成可读字符串
 */
const char *dtls_srtp_strerror(int32_t s32_ret);

#ifdef __cplusplus
}
#endif

#endif /* DTLS_SRTP_H_ */
