/**
 * @file    sdp_builder.h
 * @brief   SDP 生成与解析（RFC 4566 + RFC 8866）—— 关卡 5
 * @author  oysh
 * @date    2026-09-20
 *
 * ==================== SDP 在 WebRTC 里的位置 ====================
 *
 *   ICE 找到路（关卡2）→ DTLS 谈密钥（关卡3）→ SRTP 加密（关卡1/4）
 *            ↑
 *   这一切的【参数】都要靠 SDP 交换：
 *
 *     offer（浏览器）  ──►  我们的解析器  ──► 拿到 PT / SSRC / ufrag / pwd
 *                                              ↓
 *                        我们的生成器  ──►  answer（含我们的 candidate/指纹）
 *
 * ==================== ⚠️ SDP 最大的坑：它不是"协议"而是"文本" ====================
 *
 * SDP 没有二进制格式、没有长度前缀、没有校验 —— 就是一堆 `key=value` 文本行。
 * 这带来三个后果：
 *
 *   ① 【字段顺序基本无意义】（除了 v/o/s/t 必须在前），媒体级属性
 *      可以任意排列。所以解析【不能靠位置】，必须靠 key 匹配。
 *
 *   ② 【换行符有 CRLF 和 LF 两种】。Chrome 发的是 `\r\n`，
 *      但我们自己生成时若只写 `\n`，Chrome 可能报语法错误。
 *      → 生成端【必须用 \r\n】，解析端【两者都要接受】。
 *
 *   ③ 【同一 key 可以出现多次】（a=rtpmap 每个 payload type 一次）。
 *      所以"找 a=rtpmap"这种逻辑必须遍历全部匹配，不能只取第一个。
 *
 * ==================== 我们要从 offer 里取什么 ====================
 *
 *   字段                       用途                              关卡
 *   ───────────────────────────────────────────────────────────────────
 *   m=video ... <PT列表>       选一个 H.264 的 PT                5（本模块）
 *   a=rtpmap:<PT> H264/90000   确认该 PT 是 H.264                5
 *   a=fmtp:<PT> ...            看 packetization-mode / profile   5
 *   a=ssrc:<n> ...             ★ 对端发送用的 SSRC → 建接收会话   4/5
 *   a=ice-ufrag / ice-pwd      ★ 校验 STUN 的 MESSAGE-INTEGRITY   2/5
 *   a=fingerprint              ★ 校验 DTLS 证书（防中间人）        3/5
 *   a=setup                    actpass/active/passive → 我们选 passive 5
 *   a=candidate                ★ 对端地址 → 主动发 STUN 检查       2/5
 *   a=mid / a=group:BUNDLE     多路复用，第一版单流可忽略          5
 *
 * ==================== ⚠️ 首个 SSRC 不是唯一答案 ====================
 *
 * Chrome 的 offer 里 `a=ssrc:` 会有【好几行】，同一个 SSRC 重复出现
 * （cname / msid / mslabel / label 各一行），而且可能有两个 SSRC
 * （一个是媒体，一个是 RTX 重传）：
 *
 *   a=ssrc-group:FID 1234567890 987654321     ← FID = 1234567890 是主，987654321 是 RTX
 *   a=ssrc:1234567890 cname:...               ┐
 *   a=ssrc:1234567890 msid:...                ├ 主 SSRC 的属性
 *   a=ssrc:987654321 cname:...                ┘ RTX 的 SSRC
 *
 * ★ 取【媒体 SSRC】的正确做法：
 *   ① 有 a=ssrc-group:FID → 取它列出的【第一个】SSRC（那是主媒体流）
 *   ② 没有 FID → 取第一个出现的 a=ssrc 的编号
 *
 *   取错（比如拿到 RTX 的 SSRC）→ 收到的是重传包，主媒体流全被丢弃，
 *   症状是"画面完全不出来"或"偶尔闪一下"。
 */

#ifndef SDP_BUILDER_H_
#define SDP_BUILDER_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/** 返回码 */
#define SDP_OK                      (0)
#define SDP_ERR_PARAM               (-1)    /**< 参数错误（NULL / 容量不足）*/
#define SDP_ERR_PARSE               (-2)    /**< 文本格式不对（缺 m= 行等）*/
#define SDP_ERR_NO_VIDEO            (-3)    /**< 没有 m=video 段 */
#define SDP_ERR_NO_H264             (-4)    /**< 没有 H.264 payload type */
#define SDP_ERR_TOO_BIG             (-5)    /**< 输出缓冲不够 */

/** ICE 凭据长度（RFC 5245 §15.4：ufrag 至少 4 字符，pwd 至少 22）*/
#define SDP_ICE_UFRAG_MAX           (256u)
#define SDP_ICE_PWD_MAX             (256u)

/** 指纹字符串（"AB:CD:..." 32 字节 → 95 字符）*/
#define SDP_FINGERPRINT_MAX         (128u)

/** 一行 SDP 的最大长度。
 *  ★ 实测 Chrome 的 a=fmtp / a=candidate 行长可达 200+ 字节，
 *    留 512 稳妥（RFC 4566 没规定上限，但 impl 一般按行缓冲）。 */
#define SDP_LINE_MAX                (512u)

/** candidate 字符串最大长度（一个 a=candidate: 行的值部分）*/
#define SDP_CANDIDATE_MAX           (256u)

/** 解析出的 candidate 上限（host + srflx + tcp 各种加起来）*/
#define SDP_MAX_CANDIDATES          (16u)

/** fmtp 参数里各字段的最大长度 */
#define SDP_FMTP_VALUE_MAX          (128u)

/* ============================ 候选地址 ============================ */

/**
 * @brief 解析后的 ICE candidate
 *
 * @note  a=candidate:<foundation> <component-id> <transport> <priority>
 *                        <ip> <port> typ <type> [raddr <ip>] [rport <port>] ...
 *
 *        例：
 *        a=candidate:1467250027 1 udp 2122260223 192.168.1.100 54321 typ host
 *                    foundation  comp  xport  priority    ip          port  type
 */
typedef struct
{
    char     asz_foundation[32];
    uint32_t u32_component_id;      /**< 1=RTP, 2=RTCP */
    char     asz_transport[8];      /**< "udp" / "tcp" */
    uint32_t u32_priority;
    char     asz_ip[SDP_CANDIDATE_MAX];  /**< ★ 用字符串存 —— 可能是 IPv4 或 IPv6 */
    uint16_t u16_port;
    char     asz_type[16];          /**< "host" / "srflx" / "prflx" / "relay" */
    char     asz_raddr[64];         /**< 仅 srflx/relay 有（反射前的地址）*/
    uint16_t u16_rport;             /**< 仅 srflx/relay 有 */

} sdp_candidate_t;

/* ============================ 解析结果 ============================ */

/**
 * @brief 从 offer 里提取的、我们真正需要的信息
 *
 * @note  ★ 只放"必须用到的字段" —— 不做通用 SDP 解析器。
 *        理由：通用解析器要处理所有 RFC 4566 字段（几十个），
 *        而我们只用 WebRTC 单视频流的子集。做大了全是维护负担，
 *        且真正的复杂度在"字段组合的正确性"而非"字段数量"。
 */
typedef struct
{
    /* ---- 会话级 ---- */
    char     asz_ice_ufrag[SDP_ICE_UFRAG_MAX];
    char     asz_ice_pwd[SDP_ICE_PWD_MAX];
    char     asz_fingerprint[SDP_FINGERPRINT_MAX];  /**< 含 "sha-256 " 前缀之后的部分 */
    char     asz_fingerprint_alg[32];               /**< "sha-256"（Chrome 都给这个）*/
    char     asz_setup[16];                         /**< "actpass" / "active" / "passive" */

    /* ---- 视频媒体段 ---- */
    int32_t  b_has_video;
    char     asz_media_proto[32];   /**< "UDP/TLS/RTP/SAVPF" */
    uint8_t  u8_payload_type;       /**< ★ 我们该用的 PT（实测 Chrome 用 108）*/
    uint8_t  u8_payload_type_rtx;   /**< RTX 的 PT（0 = offer 里没有 rtx）
                                     *   ★ 别和 u32_ssrc_rtx 搞混：那是"重传流的
                                     *     源标识"，这是"重传包用的载荷类型"。*/
    uint32_t u32_clock_rate;        /**< 90000 */
    char     asz_encoding[32];      /**< "H264" */

    /* ---- H.264 参数（来自 a=fmtp）---- */
    int32_t  b_level_asymmetry_allowed;
    int32_t  u32_packetization_mode;
    char     asz_profile_level_id[16];  /**< ★ offer 里声明的（实测 42e01f，是假的）*/

    /* ---- SSRC ---- */
    uint32_t u32_ssrc;              /**< ★ 对端【发送】用的媒质 SSRC（建接收会话要用）*/
    uint32_t u32_ssrc_rtx;          /**< RTX 的 SSRC（有 FID 才能拿到）*/
    char     asz_cname[128];

    /* ---- 对端候选地址 ---- */
    uint32_t        u32_candidate_count;
    sdp_candidate_t ast_candidates[SDP_MAX_CANDIDATES];

    /* ---- RTCP mux ---- */
    int32_t  b_rtcp_mux;

    /* ================================================================
     * ★★★ 关卡 9：transport-cc（拥塞控制的前提）
     *
     * ⚠️⚠️ 这两个字段决定"能不能做拥塞控制"：
     *
     *   · 浏览器 offer 里**一定**会有 transport-cc（Chrome/Firefox 都有）。
     *     它给的是一行：
     *       `a=extmap:<id> http://www.ietf.org/id/draft-holmer-...-01`
     *                        （或 tools.ietf.org 的变体）
     *       `a=rtcp-fb:<pt> transport-cc`
     *
     *   · `u8_twcc_ext_id` = 那行 extmap 里的 <id>
     *     ★ 我们必须用**同一个 ID** 往 RTP 头里写 twcc 序号，
     *       否则浏览器读到的位置不对 → TWCC 反馈数据全是垃圾
     *       → 拥塞控制基于错误输入做决策（比不做还糟）。
     * ================================================================ */

    /** ★ transport-cc 的扩展 ID（0 = offer 里没声明 → 不能做拥塞控制）*/
    uint8_t  u8_twcc_ext_id;

    /** ★ 是否声明了 `a=rtcp-fb:<pt> transport-cc`。
     *  两个条件（extmap + rtcp-fb）都满足才该启用拥塞控制。*/
    int32_t  b_rtcp_fb_twcc;

    /** ★ 浏览器 offer 里用的 URI 原样值（answer 要回显它）。
     *  ⚠️ 存在的两种拼法见 sdp_builder.c 里的说明。*/
    char     asz_twcc_uri[128];

    /* ================================================================
     * ★★★ 关卡 10：音频段（双向音频）
     *
     * ⚠️⚠️ 为什么这些字段**必须**从「同一个 m= 段」里取：
     *
     *   真实 Chrome offer 的段顺序是 **audio 在前、video 在后**：
     *
     *       m=audio 9 UDP/TLS/RTP/SAVPF 111 63 9 0 8 110
     *       a=mid:0
     *       a=rtpmap:111 opus/48000/2
     *       a=ssrc:1111111 cname:...
     *       m=video 9 UDP/TLS/RTP/SAVPF 96 97 98
     *       a=mid:1
     *       a=rtpmap:96 H264/90000
     *       a=ssrc:2222222 cname:...
     *
     *   ⚠️ 而本解析器的属性处理（`a=rtpmap` / `a=ssrc` / `a=fmtp`）
     *      **原本不检查段归属** —— 于是后解析的值会覆盖先解析的：
     *
     *        · `u8_payload_type` → 被 audio 的 111 覆盖（video 该用 96）
     *        · `u32_ssrc`        → 被 audio 的 1111111 覆盖
     *
     *      → 后果：视频用错 PT（浏览器按未知编码丢弃）
     *        + 接收 SRTP 会话拿到错 SSRC（认证失败）
     *        → **画面完全没有，而 ICE/DTLS/SRTP 日志全绿**
     *
     *   ★ 所以加音频段的第一件事就是引入「当前段类型」状态，
     *     让每个媒体级属性都写入正确的目标结构。
     *     （这是一个**纯新增**的检查，对只有 video 段的 offer
     *       行为完全不变 —— 零回归。）
     * ================================================================ */

    /** 是否 offer 里有 audio 段 */
    int32_t  b_has_audio;

    /** ★ 音频段用的 PT（Opus 通常是 111）*/
    uint8_t  u8_audio_payload_type;

    /** ★ 音频段的编码名（"opus"，大小写不敏感）*/
    char     asz_audio_encoding[32];

    /** ★ 音频段的 RTP 时钟率（★ RFC 7587 规定 Opus 恒为 48000）*/
    uint32_t u32_audio_clock_rate;

    /** ★ 音频段的 mid（BUNDLE 组里 audio 通常是 "0"）*/
    char     asz_audio_mid[16];

    /** ★ 视频段的 mid（加了 audio 后 BUNDLE 有两项，必须分开记）*/
    char     asz_video_mid[16];

    /** ★ 对端音频媒体 SSRC（浏览器发音频给我们时用）*/
    uint32_t u32_audio_ssrc;

    /** 音频段的对端 cname（调试用）*/
    char     asz_audio_cname[128];

    /** ★ 音频段的 transport-cc 扩展 ID。
     *
     *  ⚠️ 为什么分开记（虽然通常与视频段相同）：
     *     BUNDLE 组内 extmap 一般会话级统一，但**规范不保证**。
     *     若音频段自己声明了就用它的（见解析器）。
     *     为 0 表示该段没声明 —— 那时退回用视频段的值。*/
    uint8_t  u8_audio_twcc_ext_id;

} sdp_offer_t;

/* ============================ 生成用的输入 ============================ */

/**
 * @brief 生成 answer 需要的所有信息
 *
 * @note  ★ 这是个"参数包"，不是解析结果 —— 数据来源跨了好几个模块：
 *          · ice_ufrag / ice_pwd  → 关卡 2 的 stun_server 生成
 *          · fingerprint          → 关卡 3 的 dtls_session_get_fingerprint()
 *          · payload_type         → 从 offer 解析出来（本模块）
 *          · ssrc                 → 我们自己生成（本模块辅助函数）
 */
typedef struct
{
    /* ---- ICE（关卡 2）---- */
    const char *psz_ice_ufrag;      /**< 我方的（4~256 字符）*/
    const char *psz_ice_pwd;        /**< 我方的（22~256 字符）*/

    /* ---- 证书指纹（关卡 3）---- */
    const char *psz_fingerprint;    /**< "AB:CD:..." 大写十六进制，不含 "sha-256 " */

    /* ---- 媒体（从 offer 取）---- */
    uint8_t     u8_payload_type;    /**< 用 offer 里的 PT（108）*/
    const char *psz_profile_level_id;
                                    /**< ★ 策略 A：填真实的 "640028"
                                     *   策略 B（退路）：填 offer 里的 "42e01f" */

    /* ---- H.264 参数集（关卡 0 拿到，SDP 要带上）---- */
    const char *psz_sprop_parameter_sets;
                                    /**< Base64 的 "SPS,PPS"。
                                     *   ★ 可以为 NULL —— 那时不生成 sprop 字段，
                                     *     靠码流带内参数集兜底（播放器开机时靠 IDR 前的 SPS/PPS）。
                                     *     实测 Chrome 能接受缺 sprop 的 answer。 */

    /* ---- 我们自己的 SSRC ---- */
    uint32_t    u32_ssrc;           /**< 我方发送用的 SSRC（不能为 0）*/
    const char *psz_cname;          /**< 随机字符串，标识"同一个源"*/

    /* ---- 我方候选地址（关卡 2 收集）---- */
    const char *psz_candidate_ip;   /**< 板子 IP，如 "192.168.0.158" */
    uint16_t    u16_candidate_port; /**< 我们的 UDP 端口 */

    /* ---- msid（Chrome 需要，否则不显示流）---- */
    const char *psz_msid;           /**< 流标识，可 NULL（则用默认值）*/

    /* ================================================================
     * ★★ 关卡 9：transport-cc（传输层拥塞控制）
     * ================================================================ */

    /** 是否在 answer 里声明 transport-cc。
     *
     *  ⚠️ 必须同时声明 `a=rtcp-fb:<pt> transport-cc` 和
     *     `a=extmap:<id> <uri>` —— **两个都缺一不可**，
     *     少任何一个浏览器都不会发 TWCC（且没有任何报错）。
     *
     *  ★ 而且应该只在**浏览器 offer 里确实声明了** transport-cc 时才设 1。
     *    否则浏览器不会处理我们发的 twcc 头扩展 → 白占 2 字节带宽。
     *    调用方用 `sdp_offer_t` 里的解析结果来决定。*/
    int32_t     b_enable_twcc;

    /** transport-cc 的 RTP 头扩展 ID（★ 必须与浏览器 offer 里给的一致）。
     *
     *  ⚠️ 不一致的后果：浏览器会把我们的扩展当**未知字段**忽略，
     *     于是 TWCC 反馈里的序号全是错的（它按自己的 ID 读到了垃圾）
     *     → 拥塞控制基于错误数据做出错误决策。
     *
     *  ⚠️ 绝不能用 15（保留给多字节扩展格式）。*/
    uint8_t     u8_twcc_ext_id;

    /** transport-cc 的 URI（★ 回显 offer 里的原样值）。
     *
     *  ⚠️ 不要自己"规范化" —— RFC 8843 要求 answer 与 offer 一致，
     *     自己改成另一种拼法可能让浏览器认为不匹配。
     *     传 NULL 时用默认的 draft URI。*/
    const char     *psz_twcc_uri;

    /* ================================================================
     * ★★★ 关卡 10：音频段（双向音频）
     *
     * ★ 为什么 answer 要带 audio 段（而不是干脆不写）：
     *   浏览器 offer 里声明了 audio → 它期待 answer 里有对应的 m=audio。
     *   若 answer 缺少该段，Chrome 会把那个 m-line **拒绝（port=0）**，
     *   于是：
     *     · 用户的音频 track 变成"未连接"状态（页面上能看到）
     *     · BUNDLE 组的协商可能失败（Chrome 会检查 mid 匹配）
     *   → 所以要么两边都做，要么两边都不做。
     *
     * ★ 本项目的方向：**设备 → 浏览器** 单向音频（IPC 麦克风）。
     *   ★ 注意：单向音频的 SDP 方向属性仍是 `a=sendonly`
     *     （我们只发），所以 answer 里 audio 段也用 sendonly。
     *     ⚠️ 但双向音频（将来做对讲）需要改成 `a=sendrecv`。
     * ================================================================ */

    /** 是否在 answer 里包含音频段。
     *
     *  ⚠️ 应该只在 `offer.b_has_audio` 为真时设 1 ——
     *     offer 没有 audio 段而我们答有，Chrome 会认为协商失败。*/
    int32_t     b_enable_audio;

    /** ★ 音频的 PT（用 offer 里的，通常是 111）*/
    uint8_t     u8_audio_payload_type;

    /** ★ 我们音频发送用的 SSRC（★ 与视频的 SSRC **必须不同**）。
     *
     *  ⚠️⚠️ 相同会出问题：
     *     · 接收端（浏览器）用 SSRC 区分不同的流，
     *       相同 SSRC 会让它认为"音视频是同一条流"
     *     · SRTP 侧的 ssrc_specific 匹配会混乱
     *     · RTCP SR 无法区分音视频的时钟
     *   （这两种情况都可能"看起来能工作"，但行为不可预期。）*/
    uint32_t    u32_audio_ssrc;

    /** 音频段的 mid（★ 必须与 offer 里 audio 段的 mid 一致）。
     *  ⚠️ 传 NULL 时用默认 "0"。*/
    const char *psz_audio_mid;

    /** 视频段的 mid（★ 必须与 offer 里 video 段的 mid 一致）。
     *  ⚠️ 传 NULL 时用默认 "0"（兼容关卡 9 的单段场景）。
     *
     *  ★★ 关于 BUNDLE 的顺序：
     *      `a=group:BUNDLE <mid1> <mid2>` 的顺序**应与 m= 行一致**
     *      （RFC 8843 §7.3.3 建议；Chrome 按此校验）。
     *      本项目 answer 里 **audio 段在前、video 段在后**
     *      （与 Chrome offer 的顺序相同，减少歧义）。*/
    const char *psz_video_mid;

} sdp_answer_params_t;

/* ============================ 解析 API ============================ */

/**
 * @brief   解析浏览器发来的 offer
 *
 * @param   psz_sdp    SDP 文本（NUL 结尾）。★ CRLF 和 LF 都接受。
 * @param   pst_out    解析结果输出
 *
 * @return  SDP_OK / SDP_ERR_*
 *
 * @note    ★ 纯函数，不碰网络 —— 可脱机单测（同 stun_server_handle_packet）。
 *
 *          解析策略是【宽容优先】：
 *            · 字段顺序无关（按 key 匹配，不按位置）
 *            · 未知字段直接跳过（Chrome 会加一堆我们不认识的 a= 行）
 *            · 缺 sprop / 缺 candidate 不算错（可能是分批发来的）
 *          但对【必需的字段】（m=video / H.264 PT / ufrag / pwd / fingerprint）
 *          缺失就报错 —— 因为缺了这些根本没法继续。
 */
int32_t sdp_parse_offer(const char *psz_sdp, sdp_offer_t *pst_out);

/**
 * @brief   判断某个本地地址是否是"可用的候选地址"
 *
 * @param   psz_ip  IP 字符串
 *
 * @return  1 = 可用；0 = 应过滤掉
 *
 * @note    ★★ 这一步不做，浏览器就连不上：
 *
 *          板子上有两个网络接口：
 *            eth0    192.168.0.158   ← 浏览器能访问
 *            usb0    192.168.42.129  ← adb 用的，浏览器访问不到！
 *
 *          如果两个都报成 candidate，浏览器可能挑中 usb0 那条 → 连不上。
 *
 *          过滤规则：
 *            · 排除 127.0.0.0/8（loopback）
 *            · 排除 169.254.0.0/16（link-local，通常无路由）
 *            · 排除 0.0.0.0
 *            · ★ 排除 usb0 网段（需要调用方传进来，或用 asz_allow_prefix）
 */
int32_t sdp_is_usable_candidate_ip(const char *psz_ip);

/**
 * @brief   生成随机 SSRC
 * @return  非零的 32 位随机数（SSRC=0 是 RFC 3550 保留值）
 */
uint32_t sdp_gen_ssrc(void);

/**
 * @brief   生成随机 ICE ufrag / pwd
 *
 * @param   psz_out     输出缓冲
 * @param   u32_cap     容量
 * @param   b_is_pwd    1 = 生成 pwd（更长，44 字符）；0 = ufrag（8 字符）
 *
 * @return  SDP_OK / SDP_ERR_PARAM
 *
 * @note    RFC 5245 §15.4 的字符集要求：必须是 ice-char =
 *          ALPHA / DIGIT / "+" / "/"。这里只用字母数字，安全。
 *          ★ ufrag ≥ 4 字符，pwd ≥ 22 字符 —— 太短会被 Chrome 拒。
 */
int32_t sdp_gen_ice_cred(char *psz_out, uint32_t u32_cap, int32_t b_is_pwd);

/* ============================ 生成 API ============================ */

/**
 * @brief   生成 answer SDP
 *
 * @param   pst_params  参数包（见上）
 * @param   psz_out     输出缓冲
 * @param   u32_cap     容量（建议 SDP_ANSWER_BUF_BYTES）
 *
 * @return  SDP_OK / SDP_ERR_*
 *
 * @note    ★ 输出是【CRLF 换行】—— 必须。Chrome 对 LF-only 的 answer
 *          容忍度不明（有些版本会报语法警告），用 CRLF 最保险。
 *
 *          ★ 生成方向是 sendonly（我们只发视频，不收）。第一版不做双向。
 */
int32_t sdp_build_answer(const sdp_answer_params_t *pst_params, char *psz_out,
                         uint32_t u32_cap);

/** answer 的推荐缓冲大小（实测 Chrome answer 约 700~1200 字节，留富余）*/
#define SDP_ANSWER_BUF_BYTES        (4096u)

/** offer 的解析缓冲上限（超过则拒绝，防 DoS）*/
#define SDP_OFFER_MAX_BYTES         (16384u)

/* ============================ 调试 ============================ */

/**
 * @brief   把解析结果打成可读文本（排障用）
 */
void sdp_dump_offer(const sdp_offer_t *pst_offer);

/**
 * @brief   错误码转字符串
 */
const char *sdp_strerror(int32_t s32_ret);

#ifdef __cplusplus
}
#endif

#endif /* SDP_BUILDER_H_ */
