/**
 * @file    wrtc_ws.h
 * @brief   WebSocket 信令**客户端** —— 让板子主动连出公网（反向信令）
 * @author  oysh
 * @date    2026-11-01
 *
 * @par 为什么需要它（问题的本质）
 *
 * 板子现有的信令是 **HTTP server**（`https://<板子IP>:8000/api/offer`）。
 * 在局域网里浏览器能直接连它，所以一切都好。
 *
 * 一旦出了局域网：
 *
 * @code
 *   公网浏览器 ──X──► 板子 192.168.0.158:8000
 *                     ▲
 *                     └─ 板子在 NAT 后，没有公网 IP，外部**永远连不进**
 * @endcode
 *
 * 媒体层面已经有 STUN/TURN 兜底了，但**信令这一步就过不去** ——
 * SDP 换不了，后面 ICE/TURN 再好也用不上。
 *
 * @par 解法：反过来连
 *
 * @code
 *   板子 ──WS(出向)──► 公网服务器 ◄──WS── 浏览器
 *   (NAT 后，能出不能进)  (有公网 IP)
 * @endcode
 *
 * ★ 板子**不需要公网 IP** —— 它只是"连出去"，
 *   而所有 NAT 都允许出向连接。这是整套方案成立的基础。
 * ★ 顺带解决 NAT 映射保活：长连接本身就是心跳，
 *   NAT 表项不会因为空闲而过期。
 *
 * @par 为什么用 libcurl 而不是 Boost.Beast
 *
 * | | libcurl（本实现） | Boost.Beast |
 * |---|---|---|
 * | 语言 | C（与项目 30+ 个 `.c` 一致） | C++（项目目前**零个** `.cpp`） |
 * | 依赖 | **已在链接 `-lcurl`** | 需引入 Boost（Yocto 里从未构建） |
 * | 构建改动 | 无 | 要改 Makefile 支持 C/C++ 混编 |
 *
 * 两者在"写业务代码"上都很简单（帧掩码/分片/控制帧都由库处理），
 * 差别在**工程代价**。为了一处 WS 客户端改整个构建体系不划算。
 *
 * @par ★★ 前置条件：libcurl 必须编译进 ws 协议（踩过坑）
 *
 * `curl_ws_*` 函数符号**存在**并不代表能用 —— 那是 API 层；
 * `ws://` / `wss://` 是**协议处理器**，需要构建时 `--enable-websockets`。
 * poky 的 curl 配方默认没有这个选项，本项目用
 * `layers/meta-cam/recipes-support/curl/curl_%.bbappend` 打开。
 *
 * **判断依据只能是运行时协议表**（见 `tools/net/wrtc/curl_caps.c`）：
 *     supported protocols: file ftp ftps http https ws wss   ← 正确
 * 符号表里数到 `curl_ws_send` 却跑出 `CURLE_UNSUPPORTED_PROTOCOL`，
 * 就是这个前置条件没满足。
 *
 * @par ★★ 角色必须写在 URL query 里，不能只靠 hello 消息
 *
 * 服务端在 **HTTP 升级阶段**就用 `?role=` 分流设备/观看者（默认 `viewer`），
 * 应用层的 hello 救不回来。漏了这两个参数的症状是：
 * 握手 101 成功、`connected` 日志正常，但**永远收不到 welcome**，
 * 服务器侧显示 `viewer connected (wants device='')`。
 * 本文件在连接前统一拼上 `?role=device&id=<device_id>`。
 *
 * @par ★★ 已知限制（必须了解，否则会误判）
 *
 * **协商是同步做的，会短暂阻塞网络收发。**
 * `wrtc_negotiate()` 内部最多等 `WRTC_PROMISE_TIMEOUT_MS`(3s) +
 * `WRTC_GATHER_TIMEOUT_MS`(3s) = **最长约 6 秒**。
 * 这期间不读 socket，服务器发来的消息会在 TCP 缓冲里排队。
 *
 * 为什么可以接受：
 *   · 心跳超时是 45 秒（2.25 个周期），6 秒远小于它
 *   · 一台设备同时只有少数几个浏览器，排队不会堆积
 *
 * ⚠️ 若将来要支持**大量并发观看**，需要把协商挪到独立工作线程 +
 *    消息队列。现在刻意不做 —— 那会引入一整套线程生命周期管理，
 *    而当前场景（家庭/小型 IPC）用不上。
 */

#ifndef WRTC_WS_H_
#define WRTC_WS_H_

#include <stdint.h>

#include "lib/net/wrtc/wrtc_bridge.h"

/**
 * @brief WebSocket 信令客户端配置
 */
typedef struct
{
    /** 服务器地址，如 `ws://1.2.3.4:8443/ws` 或 `wss://1.2.3.4:8443/ws`
     *
     *  ★ 必须能解析出 host —— ⚠️ **本板没有 `/etc/resolv.conf`（实测）**，
     *    填域名会失败。当前请用 **IP**。
     *  ★ `wss://` 时**必须**同时给 `psz_ca_file`，理由见该字段注释。*/
    const char *psz_url;

    /** CA 证书文件路径（PEM）。`NULL` / 空串 = 不指定
     *
     * @par 为什么必须显式给，不能靠系统 CA
     *
     * 本板 rootfs 里**没有** `/etc/ssl/certs/ca-certificates.crt`
     * （Buildroot 精简镜像默认不带 ca-certificates 包）。
     * 不给这个字段时 curl 没有可信根 ⇒ 握手报
     * `SSL certificate problem: unable to get local issuer certificate`（CURLE_PEER_FAILED_VERIFICATION）。
     *
     * @par 给的是**服务端自签证书本身**，不是 CA bundle
     *
     * 服务端用自签证书 `srv.crt`（SAN 含服务端 IP），
     * 把它原样推到板子 `/userdata/webrtc/srv.crt`，
     * 再把本字段指向该路径即可 —— 自签证书自己就是自己的签发者，
     * 所以「信任根」和「叶证书」是同一个文件，curl 能正常串到链尾。
     *
     * @par ★ 不要用 `CURLOPT_SSL_VERIFYPEER=0` 绕过
     *
     * 那等于把 wss 降级成"加密但不认证"：中间人可以随便劫持，
     * 加密就只剩"防旁观"作用，而信令里带的是访问码和 SDP
     * （泄露 SDP 就能旁路推流）。既然能推一个 1.3 KB 的文件上去，
     * 就没理由关验证。
     *
     * @par ⚠️ 证书换了要同步
     *
     * 服务端重新生成证书后，板子这份**必须**跟着换，否则
     * 表现为突然全是 CURLE_PEER_FAILED_VERIFICATION。
     * 证书里 CN/SAN 是**服务端 IP**，若服务器换 IP 也需重签。*/
    const char *psz_ca_file;

    /** 设备预共享密钥（放到 HTTP 头 `X-Device-Token`）
     *
     *  ⚠️ 会出现在**内存**里，不要打进日志（本模块会打码）。*/
    const char *psz_token;

    /** 设备 ID（如 `cam-01`），服务器用它路由 offer
     *  ★ 多台设备必须不同，否则会互相抢连接。*/
    const char *psz_device_id;

    /** 要驱动的桥（协商时用）
     *  ★ 生命周期必须**长于**本客户端 —— 本模块不拥有它。*/
    wrtc_bridge_t *pst_bridge;

    /** 断线重连的最小/最大退避（毫秒）
     *
     *  ★ 退避上限不能太大：断网恢复后要尽快重连上。
     *    30 秒是经验值（等于一次常见的心跳周期）。
     *  ★ 传 0 用默认（1000 / 30000）。*/
    uint32_t u32_retry_min_ms;
    uint32_t u32_retry_max_ms;
} wrtc_ws_cfg_t;

/** 不透明句柄 */
typedef struct wrtc_ws_t wrtc_ws_t;

/**
 * @brief 创建客户端（**不连接**，需再调 `wrtc_ws_start`）
 * @return NULL = 参数非法或内存不足
 */
wrtc_ws_t *wrtc_ws_create(const wrtc_ws_cfg_t *pst_cfg);

/**
 * @brief 启动后台线程：连接 → 收消息 → 断线自动重连
 * @return 0 = 线程已启动；-1 = 失败
 *
 * ★ 本函数**不阻塞**：连接在后台线程里做。
 *   所以"连上了没"要看日志，不能看返回值。
 */
int32_t wrtc_ws_start(wrtc_ws_t *pst_ws);

/**
 * @brief 停止并等待后台线程退出（可重复调用）
 *
 * ★ 会尝试给服务器发 `close` 帧（尽力而为），然后 join 线程。
 */
void wrtc_ws_stop(wrtc_ws_t *pst_ws);

/**
 * @brief 销毁（内部先 stop）
 */
void wrtc_ws_destroy(wrtc_ws_t *pst_ws);

#endif /* WRTC_WS_H_ */
