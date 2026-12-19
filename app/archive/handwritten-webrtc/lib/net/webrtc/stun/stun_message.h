/**
 * @file    stun_message.h
 * @brief   STUN 报文解析与构造（RFC 5389）—— 纯自研，不依赖第三方库
 * @author  oysh
 * @date    2026-09-19
 *
 * ============================ STUN 是干什么的 ============================
 *
 * 浏览器要通过 UDP 直连板子，但它不知道板子在哪。ICE 用它"互相找到对方"：
 *
 *   浏览器                          设备（本模块）
 *     │── Binding Request ─────────►│  ① 解析：谁发的？从哪个 IP:端口？
 *     │   (20字节头 + 属性)          │
 *     │◄─ Binding Response ─────────│  ② 回包：XOR-MAPPED-ADDRESS = 对方地址
 *     │   (含 XOR-MAPPED-ADDRESS)    │
 *     │                              │
 *     │  此后浏览器认定通路可用 → 开始发 SRTP
 *
 * ★ 设备端是 ICE-lite：只需【响应】，不需要主动发起检查。
 *
 * ========================= 报文结构（20 字节头）=========================
 *
 *   偏移  长度  字段
 *   ─────────────────────────────────────────────────────
 *    0     2    Message Type
 *    2     2    Message Length   属性区总长（不含这 20 字节头），须 4 对齐
 *    4     4    Magic Cookie     固定 0x2112A442，用来认出 STUN 包
 *    8     12   Transaction ID   ★ 响应必须原样回显
 *   ─────────────────────────────────────────────────────
 *   20     ...  属性区：每个属性 = TLV
 *                2 字节 Type + 2 字节 Length + Value + padding
 *
 * ⚠️ 属性的 Length【不含】Type/Length 自身，也【不含】padding；
 *    但 Value 必须补齐到 4 字节对齐（padding 填 0）。
 *
 * ====================== Message Type 的位布局（反直觉）======================
 *
 * Type 不是简单的高低字节，而是 method 与 class 交织在 14 bit 里
 * （RFC 5389 §6，为兼容老 RFC 3489）：
 *
 *   bit: 13..9  |  8  |  7..5  |  4  |  3..0
 *        method | class| method |class| method
 *         高位   |  C1  |  中    | C0  |  低位
 *
 * 所以：Binding(0x001) + Request(C=0)          → 0x0001
 *       Binding(0x001) + Success Response(C=2) → 0x0101
 *       Binding(0x001) + Error Response(C=3)   → 0x0111
 *
 * 本模块用到的三个常量已算好，见下方宏。
 */

#ifndef STUN_MESSAGE_H_
#define STUN_MESSAGE_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 基础常量 ============================ */

/** Magic Cookie（RFC 5389 §6）：识别 STUN 包的标志 */
#define STUN_MAGIC_COOKIE           (0x2112A442u)

/** 报文头固定 20 字节 */
#define STUN_HEADER_BYTES           (20u)

/** 属性头固定 4 字节（2 字节 Type + 2 字节 Length）*/
#define STUN_ATTR_HEADER_BYTES      (4u)

/** Transaction ID 12 字节（96 bit）*/
#define STUN_TXID_BYTES             (12u)

/** MESSAGE-INTEGRITY 属性整体占 24 字节（4 头 + 20 值）*/
#define STUN_MI_ATTR_BYTES          (24u)

/** FINGERPRINT 属性整体占 8 字节（4 头 + 4 值）*/
#define STUN_FP_ATTR_BYTES          (8u)

/** HMAC-SHA1 输出 20 字节 */
#define STUN_HMAC_BYTES             (20u)

/** 接收缓冲建议大小。ICE 的 STUN 包通常 < 200 字节，1500 足够 */
#define STUN_MAX_PACKET_BYTES       (1500u)

/* ============================ Message Type ============================ */

#define STUN_TYPE_BINDING_REQUEST       (0x0001u)
#define STUN_TYPE_BINDING_SUCCESS_RESP  (0x0101u)
#define STUN_TYPE_BINDING_ERROR_RESP    (0x0111u)

/* ============================ 属性 Type ============================ */

#define STUN_ATTR_MAPPED_ADDRESS        (0x0001u)   /**< 老式，不用 */
#define STUN_ATTR_USERNAME              (0x0006u)
#define STUN_ATTR_MESSAGE_INTEGRITY     (0x0008u)   /**< ★ ICE 身份校验 */
#define STUN_ATTR_ERROR_CODE            (0x0009u)
#define STUN_ATTR_REALM                 (0x0014u)
#define STUN_ATTR_NONCE                 (0x0015u)
#define STUN_ATTR_XOR_MAPPED_ADDRESS    (0x0020u)   /**< ★ 响应必带 */
#define STUN_ATTR_PRIORITY              (0x0024u)   /**< ICE：候选优先级 */
#define STUN_ATTR_USE_CANDIDATE         (0x0025u)   /**< ICE：提名 */
#define STUN_ATTR_SOFTWARE              (0x8022u)   /**< 可选，便于调试 */
#define STUN_ATTR_FINGERPRINT           (0x8028u)   /**< 防误判 */
#define STUN_ATTR_ICE_CONTROLLED        (0x8029u)
#define STUN_ATTR_ICE_CONTROLLING       (0x802Au)

/* ============================ 地址族 ============================ */

#define STUN_FAMILY_IPV4                (0x01u)
#define STUN_FAMILY_IPV6                (0x02u)

/* ============================ 错误码 ============================ */

#define STUN_OK                     (0)
#define STUN_ERR_PARAM              (-1)    /**< 入参为空/非法 */
#define STUN_ERR_TOO_SHORT          (-2)    /**< 长度不足 20 字节 */
#define STUN_ERR_BAD_MAGIC          (-3)    /**< Magic Cookie 不对，不是 STUN 包 */
#define STUN_ERR_LEN_MISMATCH       (-4)    /**< 头的 Length 与实收长度不符 */
#define STUN_ERR_BAD_ATTR           (-5)    /**< 属性区格式错误（越界/未对齐）*/
#define STUN_ERR_NOT_FOUND          (-6)    /**< 属性不存在，或已遍历完 */
#define STUN_ERR_BAD_FINGERPRINT    (-7)    /**< FINGERPRINT 校验失败 */
#define STUN_ERR_BAD_INTEGRITY      (-8)    /**< MESSAGE-INTEGRITY 校验失败 */
#define STUN_ERR_NO_SPACE           (-9)    /**< 输出缓冲不足 */
#define STUN_ERR_NOT_REQUEST        (-10)   /**< 不是 Binding Request */

/* ============================ 报文视图 ============================ */

/**
 * @brief STUN 报文视图（就地解析，不拷贝数据）
 * @note  ★ pu8_buf 指向【调用方的】缓冲区，本结构不拥有内存。
 *          调用方必须保证在该结构使用期间缓冲区有效。
 */
typedef struct
{
    uint16_t       u16_type;        /**< Message Type，见 STUN_TYPE_* */
    uint16_t       u16_length;      /**< 属性区长度（不含 20 字节头）*/
    uint32_t       u32_magic;       /**< 应恒等于 STUN_MAGIC_COOKIE */
    uint8_t        au8_txid[STUN_TXID_BYTES];  /**< Transaction ID */

    /* ---- 内部字段，勿改 ---- */
    const uint8_t *pu8_buf;         /**< 整包首字节（不拥有）*/
    uint32_t       u32_buf_len;     /**< 整包实际长度 */
} stun_msg_t;

/**
 * @brief 属性视图（同样不拷贝）
 */
typedef struct
{
    uint16_t       u16_type;            /**< 属性类型 */
    uint16_t       u16_len;             /**< 值的字节数（不含 padding）*/
    const uint8_t *pu8_value;           /**< 值首字节（不拥有）*/
    uint32_t       u32_value_offset;    /**< 值相对【整包】首字节的偏移（算 MI 时要用）*/
} stun_attr_t;

/* ============================ 解析 ============================ */

/**
 * @brief   快速判断一个 UDP 包是否像 STUN 包
 * @param   pu8_buf 数据
 * @param   u32_len 长度
 * @return  1 = 像；0 = 不像
 * @note    只检查长度和 Magic Cookie，不做完整校验。用于 UDP 端口复用
 *          （同一端口可能同时收 STUN / RTP / DTLS，要靠这个区分）。
 */
int32_t stun_msg_is_stun(const uint8_t *pu8_buf, uint32_t u32_len);

/**
 * @brief   解析 STUN 报文头
 * @param   pu8_buf 收到的 UDP 数据
 * @param   u32_len 实际长度
 * @param   pst_msg 出参，填充报文视图
 * @return  STUN_OK / STUN_ERR_TOO_SHORT / STUN_ERR_BAD_MAGIC / STUN_ERR_LEN_MISMATCH
 * @note    ★ 只解析头，不遍历属性（属性用 stun_msg_attr_next 按需读）。
 *          ★ 会检查 u16_length 是否 4 对齐、以及 20+length 是否超实际长度。
 */
int32_t stun_msg_parse(const uint8_t *pu8_buf, uint32_t u32_len,
                       stun_msg_t *pst_msg);

/**
 * @brief   取下一个属性（迭代器）
 * @param   pst_msg      已解析的报文
 * @param   pu32_offset  入参 = 当前偏移（首次传 0）；出参 = 下一个位置的偏移
 * @param   pst_attr     出参，属性视图
 * @return  STUN_OK = 取到一个属性
 *          STUN_ERR_NOT_FOUND = 已遍历完（正常结束，不是错误）
 *          STUN_ERR_BAD_ATTR  = 格式错误
 * @note    用法：
 *              uint32_t off = 0; stun_attr_t a;
 *              while (stun_msg_attr_next(&m, &off, &a) == STUN_OK) { ... }
 */
int32_t stun_msg_attr_next(const stun_msg_t *pst_msg, uint32_t *pu32_offset,
                           stun_attr_t *pst_attr);

/**
 * @brief   查找指定类型的属性（取第一个匹配）
 * @param   pst_msg  已解析的报文
 * @param   u16_type 属性类型
 * @param   pst_attr 出参
 * @return  STUN_OK / STUN_ERR_NOT_FOUND
 */
int32_t stun_msg_find_attr(const stun_msg_t *pst_msg, uint16_t u16_type,
                           stun_attr_t *pst_attr);

/* ============================ 校验 ============================ */

/**
 * @brief   校验 FINGERPRINT（RFC 5389 §15.5）
 * @param   pu8_buf 整包
 * @param   u32_len 整包长度（含 20 字节头）
 * @return  STUN_OK / STUN_ERR_NOT_FOUND（没这个属性）/ STUN_ERR_BAD_FINGERPRINT
 * @note    算法：CRC32(从包头到 FINGERPRINT 之前) XOR 0x5354554e
 *          ⚠️ 计算时包头里的 Length 要临时改成【含 FINGERPRINT】的值（+8）。
 *             这个"算的时候算进去、但不参与数据"的不对称是规范故意的。
 *          0x5354554e 用 ASCII 读就是 "STUN" —— 异或它避免与应用层 CRC32 撞车。
 */
int32_t stun_check_fingerprint(const uint8_t *pu8_buf, uint32_t u32_len);

/**
 * @brief   校验 MESSAGE-INTEGRITY（RFC 5389 §15.4）
 * @param   pu8_buf     整包
 * @param   u32_len     整包长度
 * @param   pu8_key     密钥（★ ICE 里就是 SDP 的 a=ice-pwd 字符串本身，不是它的 hash）
 * @param   u32_key_len 密钥长度
 * @return  STUN_OK / STUN_ERR_NOT_FOUND / STUN_ERR_BAD_INTEGRITY / STUN_ERR_PARAM
 * @note    算法：HMAC-SHA1(key, 从包头到 MESSAGE-INTEGRITY 之前)
 *          ⚠️⚠️ 最容易错的地方：计算时包头里的 Length 要临时改成
 *              【当前偏移 - 20 + 24】—— 即"含 MI 属性自身的 24 字节"，
 *              但参与 HMAC 的【数据】里又不含 MI 的那 24 字节。
 *              这个不对称是 90% 的实现第一次写错的地方。
 */
int32_t stun_check_integrity(const uint8_t *pu8_buf, uint32_t u32_len,
                             const uint8_t *pu8_key, uint32_t u32_key_len);

/**
 * @brief   从 XOR-MAPPED-ADDRESS 属性解出真实地址
 * @param   pst_attr        属性（type 必须是 STUN_ATTR_XOR_MAPPED_ADDRESS）
 * @param   au8_txid        报文里的 Transaction ID（异或密钥的一部分）
 * @param   pu8_ip_out      出参：IPv4 传 4 字节缓冲；IPv6 传 16 字节
 * @param   pu16_port_out   出参：端口（主机字节序）
 * @param   ps32_is_ipv6    出参：1 = IPv6，0 = IPv4（可为 NULL）
 * @return  STUN_OK / STUN_ERR_PARAM / STUN_ERR_BAD_ATTR（值长度不对）
 * @note    异或规则（RFC 5389 §15.2）：
 *            端口 ^= (0x2112A442 >> 16) = 0x2112
 *            IPv4 ^= {0x21,0x12,0xA4,0x42}
 *            IPv6 ^= {0x21,0x12,0xA4,0x42} ‖ txid[0..11]
 *          ⚠️ 值布局是 1 字节 0 + 1 字节 family + 2 字节端口 + IP，
 *             前面的偏移别算错（family 占 1 字节，不是 2）。
 */
int32_t stun_attr_get_xor_addr(const stun_attr_t *pst_attr,
                               const uint8_t au8_txid[STUN_TXID_BYTES],
                               uint8_t *pu8_ip_out, uint16_t *pu16_port_out,
                               int32_t *ps32_is_ipv6);

/* ============================ 构造响应 ============================ */

/**
 * @brief   构造 Binding Success Response
 *
 * @param   pst_req         收到并已解析的 Binding Request
 * @param   pu8_src_ip      对方的源 IP（★ 来自 recvfrom 的 sockaddr，不是报文里的）
 * @param   u16_src_port    对方的源端口（主机字节序）
 * @param   pu8_key         密钥，用于生成 MESSAGE-INTEGRITY。
 *                          传 NULL 或 u32_key_len=0 则不生成该属性。
 *                          ⚠️ ICE 场景【必须】生成 —— Chrome 的 connectivity check
 *                          一定带 MI，且会校验响应的 MI；缺了会丢弃响应。
 * @param   u32_key_len     密钥长度
 * @param   psz_software    SOFTWARE 属性内容（可为 NULL 则不添加）
 * @param   pu8_out         输出缓冲
 * @param   u32_out_cap     输出缓冲容量。建议 >= 256 字节
 * @param   pu32_out_len    出参：生成的包长度
 *
 * @return  STUN_OK / STUN_ERR_PARAM / STUN_ERR_NOT_REQUEST / STUN_ERR_NO_SPACE
 *
 * @note    生成的属性顺序（很重要）：
 *             XOR-MAPPED-ADDRESS → SOFTWARE → MESSAGE-INTEGRITY → FINGERPRINT
 *          ★ MESSAGE-INTEGRITY 必须在 FINGERPRINT 之前，反过来是非法报文。
 *          ★ Transaction ID 从请求里原样回显 —— 不回显对端会直接丢弃。
 */
int32_t stun_build_binding_response(const stun_msg_t *pst_req,
                                    const uint8_t *pu8_src_ip,
                                    uint16_t u16_src_port,
                                    const uint8_t *pu8_key, uint32_t u32_key_len,
                                    const char *psz_software,
                                    uint8_t *pu8_out, uint32_t u32_out_cap,
                                    uint32_t *pu32_out_len);

/* ============================ 内部工具（仅供单测）============================ */

/**
 * @brief   SHA-1 摘要
 * @note    ★ 暴露出来只为单测能独立验证（标准向量：sha1("abc") =
 *          a9993e364706816aba3e25717850c26c9cd0d89d）。
 *          正常业务代码不需要直接调用。
 */
void stun_sha1(const uint8_t *pu8_data, uint32_t u32_len, uint8_t au8_out[20]);

/**
 * @brief   HMAC-SHA1
 * @note    ★ 同上，仅供单测。
 */
void stun_hmac_sha1(const uint8_t *pu8_key, uint32_t u32_key_len,
                    const uint8_t *pu8_data, uint32_t u32_data_len,
                    uint8_t au8_out[20]);

/**
 * @brief   CRC-32（IEEE 802.3，多项式 0xEDB88320 反射）
 * @note    ★ 同上，仅供单测。标准向量：crc32("123456789") = 0xCBF43926
 */
uint32_t stun_crc32(const uint8_t *pu8_data, uint32_t u32_len);

#ifdef __cplusplus
}
#endif

#endif /* STUN_MESSAGE_H_ */