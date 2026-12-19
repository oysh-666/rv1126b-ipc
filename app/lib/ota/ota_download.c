/**
 * @file    ota_download.c
 * @brief   OTA 固件包下载实现（libcurl）
 * @author  oysh
 * @date    2026-09-23
 */

#include "lib/ota/ota_download.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <curl/curl.h>

#include "lib/log/cam_log.h"

/*==================================================================
 * 下载上下文
 *==================================================================*/

/** 单次下载的上下文（把 curl 回调需要的东西打成一包）*/
typedef struct
{
    FILE              *pst_fp;          /**< 输出文件句柄；**NULL 表示丢弃响应体** */
    const char        *str_state_path;  /**< 断点状态文件；NULL=禁续传 */
    uint64_t           u64_downloaded;  /**< 已下载（含续传起点）*/
    uint64_t           u64_flushed_at;  /**< 上次落断点的位置 */
    uint64_t           u64_total;       /**< 服务端告知的总长；0=未知 */
    ota_dl_progress_cb fn_progress;
    void              *pv_arg;
    int32_t            s32_abort;       /**< 回调要求中止 */
    int32_t            s32_http_status; /**< 最近一次响应的 HTTP 状态码 */
    int32_t            s32_saw_partial; /**< 是否见到 206（证明服务端支持 Range）*/
} dl_ctx_t;

/**
 * @brief   丢弃响应体的写回调（只关心响应头时用）
 * @return  始终返回收到的字节数（表示"已全部消费"）
 *
 * @note    ★★ 必须**显式**设置回调，不能把 WRITEDATA 设成 NULL 来"丢数据"：
 *          libcurl < 7.75 在两者都未设时会退回**默认回调
 *          fwrite(..., stdout)**，把响应体写进标准输出
 *          （本机 7.68 实测直接段错误）。"NULL 表示丢弃"不是可依赖的语义。
 *          历史细节见 lib/ota/README.md。
 */
static size_t on_write_discard(void *pv_data, size_t st_size, size_t st_nmemb,
                               void *pv_user)
{
    (void)pv_data;
    (void)pv_user;

    return st_size * st_nmemb;      /* 全部消费掉 */
}

/*==================================================================
 * 断点状态文件
 *==================================================================*/

uint64_t ota_download_get_state(const char *str_state_path)
{
    FILE     *pst_file;
    uint64_t  u64_off = 0u;
    char      ac_buf[64];

    if (NULL == str_state_path)
    {
        return 0u;
    }

    pst_file = fopen(str_state_path, "r");
    if (NULL == pst_file)
    {
        return 0u;      /* 无状态 = 从零开始，属正常情况 */
    }

    if (NULL != fgets(ac_buf, sizeof(ac_buf), pst_file))
    {
        char *pc_end = NULL;
        unsigned long long u64_val;

        /* ★★ 先看首字符是不是 '-'。
         *
         *   为什么不能只靠 strtoull 的 errno：
         *   `strtoull("-123", ...)` 在 glibc 上**不报错**（errno 保持 0），
         *   而是把负号当作"取反"处理，返回 2^64-123 ≈ 1.8e19。
         *   于是"状态文件里是负数"会变成一个**天文数字的断点**：
         *     · curl 发 Range: bytes=18446744073709551493- → 服务端 416
         *     · 或直接算出错误的偏移，写出坏包
         *   必须显式拒掉负号。*/
        if ('-' == ac_buf[0])
        {
            CAM_LOG("ota_dl: resume offset is negative, treated as 0: \"%s\"", ac_buf);
        }
        else
        {
            errno = 0;
            u64_val = strtoull(ac_buf, &pc_end, 10);

            /* 严格校验：必须是"至少一个数字 + 完整消费 + 无溢出" */
            if ((NULL != pc_end) && (pc_end != ac_buf) && (0 == errno))
            {
                u64_off = (uint64_t)u64_val;
            }
            else
            {
                CAM_LOG("ota_dl: resume state file is corrupt, treated as 0: \"%s\"",
                        ac_buf);
            }
        }
    }

    (void)fclose(pst_file);

    return u64_off;
}

/**
 * @brief   写断点状态（先写临时文件再 rename，保证原子）
 * @return  0 成功；-1 失败
 * @note    ★ 必须原子：状态文件损坏的后果是"看似有有效偏移、
 *          实际指向包中间某个随机位置"，续传会拼出坏包。
 */
static int32_t save_state(const char *str_state_path, uint64_t u64_off)
{
    char  ac_tmp[512];
    FILE *pst_file;

    if (NULL == str_state_path)
    {
        return -1;
    }

    (void)snprintf(ac_tmp, sizeof(ac_tmp), "%s.tmp", str_state_path);

    pst_file = fopen(ac_tmp, "w");
    if (NULL == pst_file)
    {
        CAM_LOG("ota_dl: create %s failed: %s", ac_tmp, strerror(errno));
        return -1;
    }

    if (fprintf(pst_file, "%llu\n", (unsigned long long)u64_off) <= 0)
    {
        (void)fclose(pst_file);
        (void)unlink(ac_tmp);
        return -1;
    }

    /* ★★ fflush + fsync 之后再 rename。
     *
     *   只做 rename 是不够的 —— rename 只保证"目录项切换"原子，
     *   不保证**文件内容**已落盘。掉电后可能出现
     *   "文件名是新的、内容还是空的" → 断点变成 0（退化为重下，尚可接受）
     *   或更糟：内容是不完整的数字 → 被解析成一个**错误的中间偏移**。
     *
     *   fsync 的代价是每次约几毫秒，而我们只每 1MB 调一次，可忽略。*/
    if (0 != fflush(pst_file))
    {
        (void)fclose(pst_file);
        (void)unlink(ac_tmp);
        return -1;
    }
    if (0 != fsync(fileno(pst_file)))
    {
        CAM_LOG("ota_dl: fsync %s failed: %s", ac_tmp, strerror(errno));
        (void)fclose(pst_file);
        (void)unlink(ac_tmp);
        return -1;
    }

    (void)fclose(pst_file);

    if (0 != rename(ac_tmp, str_state_path))
    {
        CAM_LOG("ota_dl: rename %s -> %s failed: %s",
                ac_tmp, str_state_path, strerror(errno));
        (void)unlink(ac_tmp);
        return -1;
    }

    return 0;
}

void ota_download_clear_state(const char *str_state_path)
{
    if (NULL == str_state_path)
    {
        return;
    }

    (void)unlink(str_state_path);

    /* ★ 一并清掉可能的 .tmp：
     *   save_state 在写 .tmp 后若断电，会留下残留。
     *   不清的话下次续传会从**旧的** .tmp 恢复 —— 但那个值已经
     *   被我们主动作废（因为整包校验失败）→ 会把坏包当成断点续传的起点。*/
    {
        char ac_tmp[512];

        (void)snprintf(ac_tmp, sizeof(ac_tmp), "%s.tmp", str_state_path);
        (void)unlink(ac_tmp);
    }

    return;
}

/*==================================================================
 * curl 回调
 *==================================================================*/

/**
 * @brief   数据写入回调（curl 每收到一段就调一次）
 */
static size_t on_write(void *pv_data, size_t st_size, size_t st_nmemb,
                       void *pv_user)
{
    dl_ctx_t *pst_ctx = (dl_ctx_t *)pv_user;
    size_t    st_bytes = st_size * st_nmemb;

    if ((NULL == pst_ctx) || (0u == st_bytes))
    {
        return st_bytes;    /* 0 字节不算错误 */
    }

    if ((NULL == pst_ctx->pst_fp) ||
        (st_bytes != fwrite(pv_data, 1u, st_bytes, pst_ctx->pst_fp)))
    {
        /* 返回"不是要求的字节数"会让 curl 报 write error 并终止。
         * ★ 这是磁盘满/只读时唯一能及时停下来的方式 ——
         *   不返回短写的话，curl 会一直下载并把数据丢掉。*/
        CAM_LOG("ota_dl: write file failed: %s", strerror(errno));
        return 0u;
    }

    pst_ctx->u64_downloaded += st_bytes;

    /* 每积累 1MB 落一次断点 */
    if ((NULL != pst_ctx->str_state_path) &&
        ((pst_ctx->u64_downloaded - pst_ctx->u64_flushed_at) >=
         OTA_DL_STATE_FLUSH_BYTES))
    {
        (void)save_state(pst_ctx->str_state_path, pst_ctx->u64_downloaded);
        pst_ctx->u64_flushed_at = pst_ctx->u64_downloaded;
    }

    if (NULL != pst_ctx->fn_progress)
    {
        if (0 != pst_ctx->fn_progress(pst_ctx->u64_downloaded,
                                      pst_ctx->u64_total, pst_ctx->pv_arg))
        {
            pst_ctx->s32_abort = 1;
            return 0u;      /* 同上：返回 0 让 curl 终止 */
        }
    }

    return st_bytes;
}

/**
 * @brief   响应头回调（解析状态码与长度）
 */
static size_t on_header(char *pc_buf, size_t st_size, size_t st_nmemb,
                        void *pv_user)
{
    dl_ctx_t *pst_ctx = (dl_ctx_t *)pv_user;
    size_t    st_bytes = st_size * st_nmemb;
    char      ac_line[256];

    if ((NULL == pst_ctx) || (st_bytes >= sizeof(ac_line)))
    {
        return st_bytes;    /* 头过长则忽略，不影响下载 */
    }

    (void)memcpy(ac_line, pc_buf, st_bytes);
    ac_line[st_bytes] = '\0';

    /* ★★ 状态行解析必须仔细。
     *
     *   为什么不能只看一次（`ac_line + 9` 直接 atoi）：
     *   HTTP 状态行的格式是 "HTTP/1.1 206 Partial Content"，
     *   状态码从**第 9 个字符**开始（"HTTP/" 5 + "1.1" 3 + 空格 1）。
     *   但 HTTP/2 的响应行可能不同，且 curl 有时会在同一次
     *   响应里回调多个头块（重定向时）。
     *   稳妥做法：找到第一个空格，再解析其后的数字。*/
    if (0 == strncmp(ac_line, "HTTP/", 5u))
    {
        char *pc_space = strchr(ac_line, ' ');

        if (NULL != pc_space)
        {
            int32_t s32_code = atoi(pc_space + 1);

            pst_ctx->s32_http_status = s32_code;

            /* 206 = 服务端接受 Range，返回的是部分内容 */
            if (206 == s32_code)
            {
                pst_ctx->s32_saw_partial = 1;
            }
        }
        return st_bytes;
    }

    /* Content-Length：200（完整响应）时的总长 */
    if (0 == strncasecmp(ac_line, "Content-Length:", 15u))
    {
        /* ★ 只在"没见过 206"时用它当总长。
         *   206 响应也带 Content-Length，但那是**这一段**的长度，
         *   不是总长（总长在 Content-Range 里）。
         *   若这里不判断，续传时会把"剩余部分长度"当成总长，
         *   进度显示会错（虽然不影响下载正确性）。*/
        if (0 == pst_ctx->s32_saw_partial)
        {
            pst_ctx->u64_total = strtoull(ac_line + 15, NULL, 10);
        }
        return st_bytes;
    }

    /* Content-Range: bytes 1000-59999999/60000000 → 总长取 '/' 之后 */
    if (0 == strncasecmp(ac_line, "Content-Range:", 14u))
    {
        char *pc_slash = strrchr(ac_line, '/');

        if (NULL != pc_slash)
        {
            pst_ctx->u64_total = strtoull(pc_slash + 1, NULL, 10);
        }
        return st_bytes;
    }

    return st_bytes;
}

/*==================================================================
 * 对外接口
 *==================================================================*/

/**
 * @brief   一次 curl 传输
 * @param   pst_curl  已配置好的 curl 句柄
 * @param   pst_ctx   上下文
 * @param   u64_resume_from  续传起点（0 = 从头）
 * @return  CURLE_* 结果码
 */
static CURLcode do_transfer(CURL *pst_curl, dl_ctx_t *pst_ctx,
                            uint64_t u64_resume_from)
{
    CURLcode e_res;

    pst_ctx->u64_downloaded = u64_resume_from;
    pst_ctx->u64_flushed_at = u64_resume_from;
    pst_ctx->s32_http_status = 0;
    pst_ctx->s32_saw_partial = 0;

    if (0u != u64_resume_from)
    {
        (void)curl_easy_setopt(pst_curl, CURLOPT_RESUME_FROM_LARGE,
                               (curl_off_t)u64_resume_from);
    }
    else
    {
        /* ★ 显式置 0：curl 句柄可能被复用（上面的重试路径），
         *   不清零会把上一次的 Range 带过来。*/
        (void)curl_easy_setopt(pst_curl, CURLOPT_RESUME_FROM_LARGE,
                               (curl_off_t)0);
    }

    e_res = curl_easy_perform(pst_curl);

    return e_res;
}

/**
 * @brief   配置 curl 句柄的通用选项
 */
static void config_curl(CURL *pst_curl, dl_ctx_t *pst_ctx, const char *str_url)
{
    (void)curl_easy_setopt(pst_curl, CURLOPT_URL, str_url);
    (void)curl_easy_setopt(pst_curl, CURLOPT_WRITEFUNCTION, on_write);
    (void)curl_easy_setopt(pst_curl, CURLOPT_WRITEDATA, pst_ctx);
    (void)curl_easy_setopt(pst_curl, CURLOPT_HEADERFUNCTION, on_header);
    (void)curl_easy_setopt(pst_curl, CURLOPT_HEADERDATA, pst_ctx);

    /* ★ NOSIGNAL：本实现可能从非主线程调用（OTA 在后台线程跑）。
     *   不设的话 curl 会用 SIGALRM 做超时，在多线程进程里会
     *   把信号投递给**任意**线程 → 随机崩溃或打断别的网络操作。*/
    (void)curl_easy_setopt(pst_curl, CURLOPT_NOSIGNAL, 1L);

    (void)curl_easy_setopt(pst_curl, CURLOPT_FOLLOWLOCATION, 1L);

    /* ★ 限制重定向次数：防止被恶意 302 循环拖死 */
    (void)curl_easy_setopt(pst_curl, CURLOPT_MAXREDIRS, 5L);

    (void)curl_easy_setopt(pst_curl, CURLOPT_CONNECTTIMEOUT, 15L);

    /* 总超时设为 0 = 不限制。
     * ★ 为什么不设总超时：60MB 在弱网下可能超过任何固定的合理值。
     *   靠下面的"低速检测"来处理真正卡死的情况更准确。*/
    (void)curl_easy_setopt(pst_curl, CURLOPT_TIMEOUT, 0L);

    /* ★★ 低速中断：30 秒内平均速度低于 1KB/s 就中断。
     *
     *   这是**唯一**能可靠发现"连接还在但实际已死"的机制：
     *   TCP 连接在没有数据交互时不会立刻报错（keepalive 要 2 小时），
     *   若不设这个，下载会**永远挂在那里**。
     *   现场表现为"升级卡在 45%"，日志里什么都没有。*/
    (void)curl_easy_setopt(pst_curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    (void)curl_easy_setopt(pst_curl, CURLOPT_LOW_SPEED_TIME, 30L);

    (void)curl_easy_setopt(pst_curl, CURLOPT_USERAGENT,
                           "rk-ota/1.0 (RV1126B IPC)");

    /* ★ 不设 FAILONERROR。
     *   设了之后 curl 遇到 4xx/5xx 直接返回错误码，
     *   我们会**拿不到** HTTP 状态码（拿不到就分不清"404 页面不存在"
     *   和"网络断了"）。改为自己看 s32_http_status 判断。*/
    (void)curl_easy_setopt(pst_curl, CURLOPT_FAILONERROR, 0L);

    return;
}

int32_t ota_download(const char *str_url, const char *str_save_path,
                     const char *str_state_path,
                     ota_dl_progress_cb fn_progress, void *pv_arg)
{
    dl_ctx_t  st_ctx;
    CURL     *pst_curl;
    CURLcode  e_res;
    uint64_t  u64_resume;
    int32_t   s32_ret;

    if ((NULL == str_url) || (NULL == str_save_path))
    {
        return OTA_DL_ERR_IO;
    }

    (void)memset(&st_ctx, 0, sizeof(st_ctx));
    st_ctx.str_state_path = str_state_path;
    st_ctx.fn_progress    = fn_progress;
    st_ctx.pv_arg         = pv_arg;

    /* ---- ① 读断点 ---- */
    u64_resume = ota_download_get_state(str_state_path);

    /* ★★ 断点有效性检查：断点不能超过文件实际大小。
     *
     *   什么情况下会出现：
     *     状态文件写成功（1MB 粒度）但**文件本身**因掉电丢了一部分
     *     —— 状态说"已下载 8MB"，实际文件只有 6MB。
     *   此时若按 8MB 续传，服务端从 8MB 开始发，
     *   而我们文件里 6~8MB 是空洞（或垃圾）→ **包损坏**。
     *
     *   校验方法：文件实际大小 >= 断点。不满足则把断点下调到文件大小
     *   （服务端会重发 6~8MB，不会损坏）。*/
    if (0u != u64_resume)
    {
        FILE  *pst_probe = fopen(str_save_path, "rb");
        off_t  s64_real = -1;

        if (NULL != pst_probe)
        {
            if (0 == fseeko(pst_probe, 0, SEEK_END))
            {
                s64_real = ftello(pst_probe);
            }
            (void)fclose(pst_probe);
        }

        if (s64_real < 0)
        {
            /* 文件不存在（可能被清理过）→ 断点作废，从零开始 */
            CAM_LOG("ota_dl: target file missing, ignoring resume offset"
                    "%llu",
                    (unsigned long long)u64_resume);
            u64_resume = 0u;
        }
        else if ((uint64_t)s64_real < u64_resume)
        {
            CAM_LOG_NOTICE("ota_dl: * resume offset %llu > file size %lld (data lost on power cut?) -> clamp the offset to the"
                    "file size",
                    (unsigned long long)u64_resume, (long long)s64_real);
            u64_resume = (uint64_t)s64_real;
        }
    }

    CAM_LOG("ota_dl: start download %s -> %s (offset"
            "%llu)",
            str_url, str_save_path, (unsigned long long)u64_resume);

    /* ---- ② 打开输出文件 ---- */
    st_ctx.pst_fp = fopen(str_save_path, (0u != u64_resume) ? "ab" : "wb");
    if (NULL == st_ctx.pst_fp)
    {
        CAM_LOG("ota_dl: open %s failed: %s", str_save_path, strerror(errno));
        return OTA_DL_ERR_IO;
    }

    /* ---- ③ 初始化 curl ---- */
    if (0 != curl_global_init(CURL_GLOBAL_DEFAULT))
    {
        CAM_LOG("ota_dl: curl_global_init failed");
        (void)fclose(st_ctx.pst_fp);
        return OTA_DL_ERR_NETWORK;
    }

    pst_curl = curl_easy_init();
    if (NULL == pst_curl)
    {
        CAM_LOG("ota_dl: curl_easy_init failed");
        (void)fclose(st_ctx.pst_fp);
        return OTA_DL_ERR_NETWORK;
    }

    config_curl(pst_curl, &st_ctx, str_url);

    /* ---- ④ 执行，最多两轮 ---- */
    e_res = do_transfer(pst_curl, &st_ctx, u64_resume);

    /* ★★ 服务端不支持 Range 的识别与恢复。
     *
     *   特征：我们发了 Range 请求，但服务端返回 200（完整内容）
     *         而不是 206。此时 curl 会把**整个文件**从头发来，
     *         而我们的 fd 是以 append 打开的 → 结果文件 =
     *         旧的残缺前半段 + 完整的新文件 → **损坏**。
     *
     *   所以必须检测并**从头重下**。*/
    if ((0u != u64_resume) &&
        ((CURLE_RANGE_ERROR == e_res) || (200 == st_ctx.s32_http_status)))
    {
        CAM_LOG_NOTICE("ota_dl: * server does not support Range (HTTP %d), restart from"
                "0",
                st_ctx.s32_http_status);

        /* 清空文件 */
        (void)fclose(st_ctx.pst_fp);
        st_ctx.pst_fp = fopen(str_save_path, "wb");
        if (NULL == st_ctx.pst_fp)
        {
            CAM_LOG("ota_dl: reopen %s failed", str_save_path);
            (void)curl_easy_cleanup(pst_curl);
            return OTA_DL_ERR_IO;
        }

        /* 断点状态也要清 —— 否则下次还会走续传路径再撞一次 */
        ota_download_clear_state(str_state_path);
        st_ctx.str_state_path = NULL;   /* 本次不再写断点 */

        e_res = do_transfer(pst_curl, &st_ctx, 0u);
    }

    /* ---- ⑤ 判断结果 ---- */
    {
        int32_t s32_http = st_ctx.s32_http_status;

        if (0 != st_ctx.s32_abort)
        {
            s32_ret = OTA_DL_ERR_ABORT;
            CAM_LOG("ota_dl: aborted by callback (%llu bytes"
                    "downloaded)",
                    (unsigned long long)st_ctx.u64_downloaded);
        }
        else if ((s32_http >= 400) && (s32_http <= 599))
        {
            /* ★★ HTTP 错误必须在 curl 结果之前判断。
             *
             *   因为 CURLOPT_FAILONERROR 没开，curl 对 404/500 会返回
             *   CURLE_OK（它认为"传输成功"，只是内容是个错误页）。
             *   若不先判状态码，会把**HTML 错误页当成固件包**保存下来，
             *   然后在"写分区"阶段才发现 —— 那时已经浪费了整轮时间，
             *   而且日志会指向"包格式错误"，误导排查方向。*/
            s32_ret = OTA_DL_ERR_INVALID;

            if (416 == s32_http)
            {
                /* ★ 416 单独说清楚：这是最容易被误判成"网络问题"的情况。
                 *   `Range: bytes=<size>-` 且 size 恰好=文件总长时，
                 *   服务器按 RFC 7233 返回 416。
                 *   根因通常是**本地残留了上一次的下载断点**。*/
                CAM_LOG_NOTICE("ota_dl: * HTTP 416 Range Not Satisfiable (offset %llu is already at EOF) -- usually a stale"
                        "resume point left over by a previous upgrade; remove %s and"
                        "retry",
                        (unsigned long long)u64_resume,
                        (NULL != str_state_path) ? str_state_path : "(未启用)");
            }
            else
            {
                CAM_LOG_NOTICE("ota_dl: * server returned HTTP %d -- usually a wrong URL (404) or a server misconfiguration,"
                        "retrying will not help",
                        s32_http);
            }
        }
        else if (CURLE_OK != e_res)
        {
            s32_ret = OTA_DL_ERR_NETWORK;
            CAM_LOG("ota_dl: transfer failed: %s (%d), %llu bytes downloaded (resume point"
                    "kept)",
                    curl_easy_strerror(e_res), (int32_t)e_res,
                    (unsigned long long)st_ctx.u64_downloaded);
        }
        else
        {
            s32_ret = OTA_DL_OK;

            /* 落一次最终断点，便于上层核对 */
            if (NULL != st_ctx.str_state_path)
            {
                (void)save_state(st_ctx.str_state_path, st_ctx.u64_downloaded);
            }

            CAM_LOG("ota_dl: download done, %llu bytes%s",
                    (unsigned long long)st_ctx.u64_downloaded,
                    (0u != st_ctx.u64_total)
                        ? "" : " (server sent no total length)");
        }
    }

    (void)curl_easy_cleanup(pst_curl);

    /* ★ 关闭前 fsync：让数据真正落盘。
     *   不 fsync 的话，fclose 只是把数据交给页缓存，
     *   紧接着的"校验/写分区"读的是缓存（一致），
     *   但**掉电后**文件可能不完整 → 下次启动看到"下载完了但包是坏的"。*/
    if (0 != fsync(fileno(st_ctx.pst_fp)))
    {
        CAM_LOG("ota_dl: fsync failed: %s", strerror(errno));
    }
    (void)fclose(st_ctx.pst_fp);

    return s32_ret;
}

int32_t ota_download_probe_range(const char *str_url)
{
    dl_ctx_t st_ctx;
    CURL    *pst_curl;
    CURLcode e_res;
    int32_t  s32_ret;

    if (NULL == str_url)
    {
        return -1;
    }

    (void)memset(&st_ctx, 0, sizeof(st_ctx));

    if (0 != curl_global_init(CURL_GLOBAL_DEFAULT))
    {
        return -1;
    }

    pst_curl = curl_easy_init();
    if (NULL == pst_curl)
    {
        return -1;
    }

    /* ★ 不用 CURLOPT_RESUME_FROM（那要求同时给 SIZE），
     *   直接发 "Range: bytes=0-0" 手动探。
     *   只取 1 字节，开销最小。*/
    {
        struct curl_slist *pst_headers = NULL;

        pst_headers = curl_slist_append(pst_headers, "Range: bytes=0-0");

        (void)curl_easy_setopt(pst_curl, CURLOPT_URL, str_url);
        (void)curl_easy_setopt(pst_curl, CURLOPT_HTTPHEADER, pst_headers);

        /* ★★ 只要响应头，不要响应体 —— 用**显式的丢弃回调**。
         *
         *   ⚠️ 不能把 WRITEFUNCTION/WRITEDATA 留成 NULL！
         *      libcurl < 7.75 在两者都为 NULL 时会退回"fwrite 到 stdout"，
         *      把响应体往标准输出里写（本机 7.68 实测会段错误）。
         *      原因详见 on_write_discard 的注释。*/
        (void)curl_easy_setopt(pst_curl, CURLOPT_WRITEFUNCTION,
                               on_write_discard);
        (void)curl_easy_setopt(pst_curl, CURLOPT_WRITEDATA, &st_ctx);

        (void)curl_easy_setopt(pst_curl, CURLOPT_HEADERFUNCTION, on_header);
        (void)curl_easy_setopt(pst_curl, CURLOPT_HEADERDATA, &st_ctx);

        (void)curl_easy_setopt(pst_curl, CURLOPT_NOSIGNAL, 1L);
        (void)curl_easy_setopt(pst_curl, CURLOPT_CONNECTTIMEOUT, 15L);
        (void)curl_easy_setopt(pst_curl, CURLOPT_TIMEOUT, 30L);
        (void)curl_easy_setopt(pst_curl, CURLOPT_FOLLOWLOCATION, 1L);

        e_res = curl_easy_perform(pst_curl);

        curl_slist_free_all(pst_headers);
    }

    if (CURLE_OK != e_res)
    {
        s32_ret = -1;
        CAM_LOG("ota_dl: Range probe failed: %s", curl_easy_strerror(e_res));
    }
    else if (206 == st_ctx.s32_http_status)
    {
        s32_ret = 1;
    }
    else if (200 == st_ctx.s32_http_status)
    {
        s32_ret = 0;
    }
    else
    {
        /* ★ 其它状态码（404/403/5xx）既不是"支持"也不是"不支持" ——
         *   返回 -1 让上层知道"探测本身没走通"，而不是误判为"不支持续传"。*/
        s32_ret = -1;
        CAM_LOG("ota_dl: Range probe got HTTP %d (expect 200/206)",
                st_ctx.s32_http_status);
    }

    (void)curl_easy_cleanup(pst_curl);

    return s32_ret;
}

/*==================================================================
 * 轻量文本 GET（查版本号之类的元信息）
 *==================================================================*/

/** 文本响应上下文 */
typedef struct
{
    char   *pc_buf;     /**< 累积的响应文本（malloc；无内容时为 NULL）*/
    size_t  st_len;     /**< 已累积字节数 */
} text_ctx_t;

/** 文本响应的上限：这个接口只用来取几十字节，
 *  超过说明 URL 配错（返回了个大文件）——不能让它吃光内存。*/
#define OTA_HTTP_TEXT_MAX       (64u * 1024u)

static size_t on_write_text(void *pv_data, size_t st_size, size_t st_nmemb,
                            void *pv_user)
{
    text_ctx_t *pst_ctx = (text_ctx_t *)pv_user;
    size_t      st_bytes = st_size * st_nmemb;
    char       *pc_new;

    if ((NULL == pst_ctx) || (0u == st_bytes))
    {
        return st_bytes;
    }

    /* 返回短写 → curl 按协议中止传输，并把结果标成写入错误 */
    if ((pst_ctx->st_len + st_bytes) > OTA_HTTP_TEXT_MAX)
    {
        CAM_LOG("ota_dl: text response exceeds %u bytes, aborted (wrong URL?)",
                (uint32_t)OTA_HTTP_TEXT_MAX);
        return 0u;
    }

    pc_new = (char *)realloc(pst_ctx->pc_buf, pst_ctx->st_len + st_bytes + 1u);
    if (NULL == pc_new)
    {
        CAM_LOG("ota_dl: out of memory for the text response");
        return 0u;
    }

    pst_ctx->pc_buf = pc_new;
    (void)memcpy(&pst_ctx->pc_buf[pst_ctx->st_len], pv_data, st_bytes);
    pst_ctx->st_len += st_bytes;
    pst_ctx->pc_buf[pst_ctx->st_len] = '\0';

    return st_bytes;
}

int32_t ota_http_get_text(const char *str_url, char *str_out, size_t st_cap)
{
    text_ctx_t st_ctx;
    CURL      *pst_curl;
    CURLcode   e_res;
    long       s64_http = 0;

    if ((NULL == str_url) || (NULL == str_out) || (0u == st_cap))
    {
        CAM_LOG("ota_dl: get_text with invalid param");
        return -1;
    }

    str_out[0] = '\0';
    (void)memset(&st_ctx, 0, sizeof(st_ctx));

    if (0 != curl_global_init(CURL_GLOBAL_DEFAULT))
    {
        CAM_LOG("ota_dl: curl_global_init failed");
        return -1;
    }

    pst_curl = curl_easy_init();
    if (NULL == pst_curl)
    {
        CAM_LOG("ota_dl: curl_easy_init failed");
        return -1;
    }

    (void)curl_easy_setopt(pst_curl, CURLOPT_URL, str_url);
    (void)curl_easy_setopt(pst_curl, CURLOPT_WRITEFUNCTION, on_write_text);
    (void)curl_easy_setopt(pst_curl, CURLOPT_WRITEDATA, &st_ctx);

    /* 元信息查询要"快失败"：连不上就没必要耗着 */
    (void)curl_easy_setopt(pst_curl, CURLOPT_NOSIGNAL, 1L);
    (void)curl_easy_setopt(pst_curl, CURLOPT_FOLLOWLOCATION, 1L);
    (void)curl_easy_setopt(pst_curl, CURLOPT_MAXREDIRS, 5L);
    (void)curl_easy_setopt(pst_curl, CURLOPT_CONNECTTIMEOUT, 10L);
    (void)curl_easy_setopt(pst_curl, CURLOPT_TIMEOUT, 15L);
    (void)curl_easy_setopt(pst_curl, CURLOPT_USERAGENT,
                           "rk-ota/1.0 (RV1126B IPC)");

    e_res = curl_easy_perform(pst_curl);
    (void)curl_easy_getinfo(pst_curl, CURLINFO_RESPONSE_CODE, &s64_http);
    (void)curl_easy_cleanup(pst_curl);

    /* ★ 必须看 HTTP 状态码：curl 对 404 返回 CURLE_OK
     *   （它认为"传输成功"，只是内容是错误页）。*/
    if ((CURLE_OK != e_res) || (200 != s64_http) || (NULL == st_ctx.pc_buf))
    {
        CAM_LOG("ota_dl: GET %s failed (%s, HTTP %ld)",
                str_url, curl_easy_strerror(e_res), s64_http);
        free(st_ctx.pc_buf);
        return -1;
    }

    while ((st_ctx.st_len > 0u) &&
           ((' ' == st_ctx.pc_buf[st_ctx.st_len - 1u]) ||
            ('\t' == st_ctx.pc_buf[st_ctx.st_len - 1u]) ||
            ('\n' == st_ctx.pc_buf[st_ctx.st_len - 1u]) ||
            ('\r' == st_ctx.pc_buf[st_ctx.st_len - 1u])))
    {
        st_ctx.pc_buf[--st_ctx.st_len] = '\0';
    }

    if (0u == st_ctx.st_len)
    {
        CAM_LOG("ota_dl: GET %s returned empty content", str_url);
        free(st_ctx.pc_buf);
        return -1;
    }

    if (st_ctx.st_len >= st_cap)
    {
        CAM_LOG("ota_dl: response (%zu bytes) does not fit the buffer (%zu)",
                st_ctx.st_len, st_cap);
        free(st_ctx.pc_buf);
        return -1;
    }

    (void)memcpy(str_out, st_ctx.pc_buf, st_ctx.st_len + 1u);
    free(st_ctx.pc_buf);

    return 0;
}
