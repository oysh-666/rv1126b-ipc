/**
 * @file    curl_caps.c
 * @brief   打印板上 libcurl 的实际能力（版本 / 协议 / WebSocket API）
 *
 * @par 为什么需要它
 * 我在板上遇到 `curl_ws_*` 符号存在、但 `CURLE_UNSUPPORTED_PROTOCOL`
 * 的矛盾现象。这说明：
 *   · `curl_ws_send/recv` 这些**函数**编译进了库（API 层）
 *   · 但 **ws:// 协议本身**没启用（协议层，需构建时 `--enable-websockets`）
 *
 * ★ 教训：**符号存在 ≠ 功能可用**。判断能力要看运行时返回的协议表，
 *   不能只看 `nm` 有没有导出符号。
 */
#include <curl/curl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    curl_version_info_data *pst_info;
    const char *const *ppsz;
    int32_t b_has_ws = 0;
    int32_t b_has_wss = 0;

    (void)setvbuf(stdout, NULL, _IONBF, 0);

    if (0 != curl_global_init(CURL_GLOBAL_DEFAULT))
    {
        printf("curl_global_init failed\n");
        return 1;
    }

    pst_info = curl_version_info(CURLVERSION_NOW);
    if (NULL == pst_info)
    {
        printf("curl_version_info failed\n");
        return 1;
    }

    printf("libcurl version : %s\n", pst_info->version);
    printf("ssl version     : %s\n",
           (NULL != pst_info->ssl_version) ? pst_info->ssl_version : "(none)");

    printf("\nsupported protocols:\n   ");
    for (ppsz = pst_info->protocols; (NULL != ppsz) && (NULL != *ppsz);
         ppsz++)
    {
        printf("%s ", *ppsz);
        if (0 == strcmp(*ppsz, "ws"))  { b_has_ws = 1; }
        if (0 == strcmp(*ppsz, "wss")) { b_has_wss = 1; }
    }
    printf("\n");

    printf("\nWebSocket protocol support:\n");
    printf("  ws://  : %s\n", (0 != b_has_ws)  ? "YES" : "NO  <-- critical");
    printf("  wss:// : %s\n", (0 != b_has_wss) ? "YES" : "NO");

    printf("\nverdict: %s\n",
           (0 != b_has_ws)
               ? "libcurl can do WebSocket client (good)"
               : "libcurl CANNOT do ws:// -- needs rebuild with"
                 " --enable-websockets");

    curl_global_cleanup();
    return (0 != b_has_ws) ? 0 : 2;
}
