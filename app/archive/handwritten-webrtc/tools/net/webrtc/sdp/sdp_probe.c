/**
 * @file    sdp_probe.c
 * @brief   SDP 解析/生成的实际演练 —— 输入一份 offer，输出我们的 answer
 * @author  oysh
 * @date    2026-09-20
 *
 * 用法：
 *   ./sdp_probe <offer文件> [证书文件]
 *
 * 示例：
 *   ./sdp_probe sample_chrome_offer.sdp
 *   ./sdp_probe /tmp/real_offer.sdp /tmp/dtls.crt
 *
 * ==================== 这个程序解决什么问题 ====================
 *
 * 单测证明了"格式处理正确"，但没证明"跨模块拼起来能用"：
 *
 *   关卡 2 的 stun_server  → 提供 ice-ufrag / ice-pwd
 *   关卡 3 的 dtls_session → 提供 a=fingerprint（★ 必须用真实证书算）
 *   本关卡                 → 解析 offer 拿 PT/SSRC，生成 answer
 *
 * ★ 特别是指纹：如果 answer 里的指纹与 DTLS 实际用的证书不一致，
 *   浏览器的 SDP 校验会失败 —— 但那个报错发生在浏览器侧，
 *   我们这边【什么都看不到】，极难定位。
 *
 *   所以这里用 dtls_session_create() 真的加载证书并算指纹，
 *   保证 answer 里的值和后面握手用的证书是同一张。
 */

#include "dtls_session.h"
#include "sdp_builder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================ 读取文件 ============================ */

static char *read_file(const char *psz_path)
{
    FILE   *pst_f;
    long    l_size;
    char   *psz_buf;

    pst_f = fopen(psz_path, "rb");
    if (NULL == pst_f)
    {
        (void)fprintf(stderr, "打不开文件：%s\n", psz_path);
        return NULL;
    }

    (void)fseek(pst_f, 0L, SEEK_END);
    l_size = ftell(pst_f);
    (void)fseek(pst_f, 0L, SEEK_SET);

    if ((l_size <= 0L) || (l_size > (long)SDP_OFFER_MAX_BYTES))
    {
        (void)fprintf(stderr, "文件大小异常：%ld 字节\n", l_size);
        (void)fclose(pst_f);
        return NULL;
    }

    psz_buf = (char *)malloc((size_t)l_size + 1u);
    if (NULL == psz_buf)
    {
        (void)fclose(pst_f);
        return NULL;
    }

    if (fread(psz_buf, 1u, (size_t)l_size, pst_f) != (size_t)l_size)
    {
        free(psz_buf);
        (void)fclose(pst_f);
        return NULL;
    }
    psz_buf[l_size] = '\0';
    (void)fclose(pst_f);

    return psz_buf;
}

/* ============================ main ============================ */

int main(int argc, char **argv)
{
    const char         *psz_offer_path;
    const char         *psz_cert_path;
    char               *psz_offer_text;
    sdp_offer_t         st_offer;
    sdp_answer_params_t st_params;
    char                asz_answer[SDP_ANSWER_BUF_BYTES];
    char                asz_ufrag[64];
    char                asz_pwd[64];
    char                asz_fp[DTLS_FINGERPRINT_STR_MAX];
    dtls_session_t     *pst_dtls = NULL;
    uint32_t            u32_ssrc;
    uint32_t            u32_best_cand = 0xFFFFFFFFu;
    uint32_t            u32_i;
    int32_t             s32_ret;

    /* ---- 参数 ---- */
    if (argc < 2)
    {
        (void)fprintf(stderr,
                      "用法: %s <offer文件> [证书文件]\n"
                      "  例: %s sample_chrome_offer.sdp\n"
                      "      %s /tmp/real_offer.sdp /tmp/dtls.crt\n",
                      argv[0], argv[0], argv[0]);
        return 1;
    }

    psz_offer_path = argv[1];
    psz_cert_path  = (argc > 2) ? argv[2] : NULL;

    printf("==============================================================\n");
    printf("  SDP 演练：解析 offer → 生成 answer\n");
    printf("==============================================================\n");

    /* ================================================================
     * ① 读 + 解析 offer
     * ================================================================ */
    printf("\n[1] 读取并解析 %s\n", psz_offer_path);

    psz_offer_text = read_file(psz_offer_path);
    if (NULL == psz_offer_text)
    {
        return 1;
    }

    s32_ret = sdp_parse_offer(psz_offer_text, &st_offer);
    if (SDP_OK != s32_ret)
    {
        (void)fprintf(stderr, "❌ 解析失败：%s (%d)\n", sdp_strerror(s32_ret),
                      s32_ret);
        free(psz_offer_text);
        return 1;
    }
    printf("    ✅ 解析成功\n");

    sdp_dump_offer(&st_offer);

    /* ================================================================
     * ② 挑一个可用的对端 candidate
     * ================================================================ */
    printf("\n[2] 挑选对端候选地址（过滤 loopback / link-local / IPv6）\n");

    for (u32_i = 0; u32_i < st_offer.u32_candidate_count; u32_i++)
    {
        const sdp_candidate_t *pst_c = &st_offer.ast_candidates[u32_i];

        /* 只考虑 UDP 的 RTP 组件（component 1）—— 第一版不做 RTCP 分离 */
        if ((0 != strcmp(pst_c->asz_transport, "udp")) ||
            (1u != pst_c->u32_component_id))
        {
            continue;
        }

        if (!sdp_is_usable_candidate_ip(pst_c->asz_ip))
        {
            continue;
        }

        /* 取优先级最高的 */
        if ((0xFFFFFFFFu == u32_best_cand) ||
            (pst_c->u32_priority >
             st_offer.ast_candidates[u32_best_cand].u32_priority))
        {
            u32_best_cand = u32_i;
        }
    }

    if (0xFFFFFFFFu == u32_best_cand)
    {
        printf("    ⚠️ 没有找到可用的候选地址（只有 loopback/IPv6？）\n");
        printf("       → 这种情况下浏览器无法连到我们\n");
    }
    else
    {
        const sdp_candidate_t *pst_c = &st_offer.ast_candidates[u32_best_cand];

        printf("    ✅ 选中 [%u] %s:%u  prio=%u\n", (unsigned)u32_best_cand,
               pst_c->asz_ip, (unsigned)pst_c->u16_port,
               (unsigned)pst_c->u32_priority);
        printf("       （这是浏览器【发】包用的地址；我们还要往它发\n");
        printf("         STUN connectivity check —— 关卡 2 的活）\n");
    }

    /* ================================================================
     * ③ 从 DTLS 拿真实指纹
     * ================================================================ */
    printf("\n[3] 生成我方参数\n");

    if (NULL != psz_cert_path)
    {
        /* 传入的证书路径形如 /tmp/dtls.crt → 私钥推为 /tmp/dtls.key
         * （gen_dtls_cert.py 的输出就是这样配对的）*/
        char asz_key_path[512];
        const char *psz_dot;

        (void)snprintf(asz_key_path, sizeof(asz_key_path), "%s", psz_cert_path);
        psz_dot = strrchr(asz_key_path, '.');
        if (NULL != psz_dot)
        {
            (void)snprintf((char *)psz_dot,
                           sizeof(asz_key_path) - (size_t)(psz_dot - asz_key_path),
                           ".key");
        }

        printf("    加载证书 %s + 私钥 %s\n", psz_cert_path, asz_key_path);
        pst_dtls = dtls_session_create(psz_cert_path, asz_key_path, NULL);
    }

    if (NULL == pst_dtls)
    {
        /* 没给证书 / 加载失败 → 自动生成一张（调试路径）
         * ★ 自动生成的证书每次启动都不同 → 指纹每次都变。
         *   这对"手工测一次"没问题，但浏览器若缓存了旧的 SDP 就会失败。
         *   正式部署必须用固定的证书文件。 */
        printf("    （未提供证书或加载失败 → 自动生成自签证书）\n");
        pst_dtls = dtls_session_create(NULL, NULL, NULL);
    }

    if (NULL == pst_dtls)
    {
        (void)fprintf(stderr, "❌ 创建 DTLS 会话失败 —— 拿不到指纹\n");
        free(psz_offer_text);
        return 1;
    }

    if (DTLS_OK !=
        dtls_session_get_fingerprint(pst_dtls, asz_fp, sizeof(asz_fp)))
    {
        (void)fprintf(stderr, "❌ 取指纹失败\n");
        dtls_session_destroy(pst_dtls);
        free(psz_offer_text);
        return 1;
    }

    /* ICE 凭据（正式实现里由关卡 2 的 stun_server 生成并持有）*/
    if (SDP_OK != sdp_gen_ice_cred(asz_ufrag, sizeof(asz_ufrag), 0))
    {
        (void)fprintf(stderr, "❌ 生成 ufrag 失败\n");
        dtls_session_destroy(pst_dtls);
        free(psz_offer_text);
        return 1;
    }
    if (SDP_OK != sdp_gen_ice_cred(asz_pwd, sizeof(asz_pwd), 1))
    {
        (void)fprintf(stderr, "❌ 生成 pwd 失败\n");
        dtls_session_destroy(pst_dtls);
        free(psz_offer_text);
        return 1;
    }

    u32_ssrc = sdp_gen_ssrc();

    printf("    我方 ufrag : %s\n", asz_ufrag);
    printf("    我方 pwd   : %s\n", asz_pwd);
    printf("    我方 SSRC  : %u\n", u32_ssrc);
    printf("    ★ 指纹     : %s\n", asz_fp);
    printf("       ↑ 这张指纹必须与接下来 DTLS 握手用的证书【完全一致】，\n");
    printf("         否则浏览器的 SDP 校验会失败（而我们在本地看不到任何错）\n");

    /* ================================================================
     * ④ 生成 answer
     * ================================================================ */
    printf("\n[4] 生成 answer SDP\n");

    memset(&st_params, 0, sizeof(st_params));
    st_params.psz_ice_ufrag   = asz_ufrag;
    st_params.psz_ice_pwd     = asz_pwd;
    st_params.psz_fingerprint = asz_fp;

    /* ★ PT 用 offer 里的（实测 Chrome 给 108）—— 不能硬编码 96 */
    st_params.u8_payload_type = st_offer.u8_payload_type;

    /* ★ 策略 A：如实声明真实 profile（实测码流是 640028，不是 offer 说的 42e01f）
     *   若 Chrome 拒 answer，改成 st_offer.asz_profile_level_id 走策略 B。 */
    st_params.psz_profile_level_id = "640028";

    /* 参数集：正式实现要从来关卡 0 的 video_encoder 缓存里取 */
    st_params.psz_sprop_parameter_sets =
        "Z2QAKKwbGqB4AiflhAAAAwAEAAADAPI8IBCoAA==,aO4xshsA";

    st_params.u32_ssrc           = u32_ssrc;
    st_params.psz_cname          = "rv1126b-ipc";
    st_params.psz_candidate_ip   = "192.168.0.158";
    st_params.u16_candidate_port = 42000u;
    st_params.psz_msid           = "cam0";

    memset(asz_answer, 0, sizeof(asz_answer));
    s32_ret = sdp_build_answer(&st_params, asz_answer, sizeof(asz_answer));
    if (SDP_OK != s32_ret)
    {
        (void)fprintf(stderr, "❌ 生成 answer 失败：%s\n", sdp_strerror(s32_ret));
        dtls_session_destroy(pst_dtls);
        free(psz_offer_text);
        return 1;
    }

    printf("    ✅ 生成成功（%u 字节）\n", (unsigned)strlen(asz_answer));

    /* ================================================================
     * ⑤ 自检：answer 必须能被自己解析（格式自洽）
     * ================================================================ */
    printf("\n[5] 自洽性检查（用我们的解析器回读 answer）\n");
    {
        sdp_offer_t st_back;

        s32_ret = sdp_parse_offer(asz_answer, &st_back);
        if (SDP_OK == s32_ret)
        {
            printf("    ✅ 回读成功\n");

            /* ★ 关键字段必须一致 */
            if (st_back.u8_payload_type != st_params.u8_payload_type)
            {
                printf("    ❌ PT 不一致：%u vs %u\n",
                       (unsigned)st_back.u8_payload_type,
                       (unsigned)st_params.u8_payload_type);
            }
            if (0 != strcmp(st_back.asz_fingerprint, asz_fp))
            {
                printf("    ❌ 指纹不一致！\n      回读: %s\n      期望: %s\n",
                       st_back.asz_fingerprint, asz_fp);
            }
            else
            {
                printf("    ✅ 指纹一致\n");
            }
            if (0 != strcmp(st_back.asz_ice_ufrag, asz_ufrag))
            {
                printf("    ❌ ufrag 不一致\n");
            }
            else
            {
                printf("    ✅ ICE 凭据一致\n");
            }
        }
        else
        {
            printf("    ❌ 回读失败：%s\n", sdp_strerror(s32_ret));
        }
    }

    /* ================================================================
     * ⑥ 打印 answer 全文
     * ================================================================ */
    printf("\n[6] answer SDP 全文（★ 换行按原样，\\r\\n）\n");
    printf("--------------------------------------------------------------\n");
    {
        /* 把 CRLF 可视化，避免"看起来对但换行不对" */
        const char *p = asz_answer;

        while ('\0' != *p)
        {
            if (('\r' == p[0]) && ('\n' == p[1]))
            {
                (void)printf("\n");
                p += 2;
                continue;
            }
            if (('\r' == p[0]) || ('\n' == p[0]))
            {
                (void)printf("[裸换行0x%02X!]", (unsigned)(uint8_t)*p);
                p++;
                continue;
            }
            (void)putchar(*p);
            p++;
        }
    }
    printf("--------------------------------------------------------------\n");

    /* 顺手写一份到文件，方便后续手工测试（curl 发给 Chrome 等）*/
    {
        FILE *pst_f = fopen("/tmp/answer_generated.sdp", "wb");

        if (NULL != pst_f)
        {
            (void)fwrite(asz_answer, 1u, strlen(asz_answer), pst_f);
            (void)fclose(pst_f);
            printf("\n已写出 /tmp/answer_generated.sdp\n");
        }
    }

    printf("\n==============================================================\n");
    printf(" 下一步（关卡 6）\n");
    printf("==============================================================\n");
    printf("  · 用 st_offer.u32_ssrc (%u) 建【接收】SRTP 会话\n",
           st_offer.u32_ssrc);
    printf("  · 用 st_offer.asz_ice_ufrag/pwd 校验浏览器的 STUN 检查\n");
    printf("  · 用 st_offer.asz_fingerprint 校验浏览器的 DTLS 证书\n");
    printf("==============================================================\n");

    /* ---- 清理 ---- */
    dtls_session_destroy(pst_dtls);
    free(psz_offer_text);

    return 0;
}
