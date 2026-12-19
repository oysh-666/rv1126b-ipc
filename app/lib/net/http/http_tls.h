/**
 * @file    http_tls.h
 * @brief   TLS 传输层 —— 给 WebRTC 信令 HTTP 服务加 HTTPS
 *
 * ============================ 为什么要它 ============================
 *
 * 浏览器把 `getUserMedia()`（麦克风/摄像头）**只在"安全上下文"里提供**：
 *
 *     https://192.168.0.158:8000   ✅  navigator.mediaDevices 存在
 *     http://192.168.0.158:8000    ❌  navigator.mediaDevices 是 undefined
 *     http://localhost:8000        ✅  特例（流量不出本机，无中间人可能）
 *
 * ★★ 注意：这跟"媒体是否加密"是两回事。
 *     WebRTC 的媒体流早就用 DTLS-SRTP 加密了，但那只保护【媒体这一段】，
 *     保护不了"页面 JS 是不是被中途改过"。明文 HTTP 下攻击者可以
 *     改掉返回的 JS，塞一段偷偷把麦克风推走的代码 ——
 *     而你看到的界面完全正常。所以浏览器要的是
 *     **机密性 + 完整性 + 真实性**，缺一不可。
 *
 *     ⇒ 这就是为什么自签名证书**也能开麦**：
 *        "安全上下文"只要求 scheme 是 https，不要求 CA 验证通过。
 *        浏览器会跳"连接不安全"警告，但 mediaDevices 是存在的。
 *        （但 iOS Safari 比 Chrome 严格，见下面"iOS 特别说明"。）
 *
 * ★ iPhone 用户没法用 `adb reverse`（那是 Android 独有的），
 *   也够不到本机开发机（VM 在 NAT 后面），所以**必须**走这条路。
 *
 * ============================ iOS 特别说明 ============================
 *
 * ⚠️ iOS Safari 对自签证书比桌面 Chrome 严格得多：
 *    · 桌面 Chrome：点"高级 → 继续访问"就能用
 *    · iOS Safari：**很可能连警告页都不给，直接拒绝**
 *
 * ⇒ 给 iPhone 用的**可靠**做法是把自签 CA 装进 iPhone：
 *      ① 浏览器打开 `https://<板子IP>:8000/ca.crt` 下载
 *         （本模块会把证书同时以 PEM 文件形式提供出来）
 *      ② 设置 → 通用 → VPN与设备管理 → 安装描述文件
 *      ③ **设置 → 通用 → 关于本机 → 证书信任设置 → 打开该证书**
 *         （★ 第 ③ 步最容易漏，只装不信任是没用的）
 *
 *   ★ 这也是为什么本模块会把证书**写到文件**并返回路径 ——
 *     只生成在内存里的话，iPhone 根本没法下载安装。
 *
 * ============================ 证书里的 SAN 是必须的 ============================
 *
 * ★★ `subjectAltName` 必须包含 `IP:192.168.0.158`（或域名）。
 *    现代浏览器**完全不看 CN 了**，只认 SAN。
 *    不带 SAN 的证书会被直接拒绝，连"继续访问"的机会都没有。
 *
 * ⚠️ IP 的 SAN 值必须是**4 字节二进制**（`GEN_IPADD` + OCTET_STRING），
 *    不能塞字符串 —— 塞字符串会生成一个语法正确但语义错误的证书，
 *    浏览器报"证书无效"且不会告诉你为什么。
 */

#ifndef HTTP_TLS_H_
#define HTTP_TLS_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ============================ 常量 ============================ */

/** 证书默认存放目录（板子上持久化的位置）
 *
 * ⚠️ 路径里带 `wrtc` 是**历史遗留**：这个目录在板子上已经存在并且
 *    存着正在生效的证书。模块改名成 http_tls 时**刻意没有改路径** ——
 *    改了就得让每台已部署的机器重新装一次证书（iPhone 上还要手动信任），
 *    代价远大于"名字不好看"。
 *    ⇒ 这是"兼容性优先于整齐"的一次刻意取舍，不是忘了改。
 */
#define HTTP_TLS_CERT_DIR_DEFAULT   "/userdata/wrtc"

/** 生成的自签证书文件名（在 cert_dir 下）*/
#define HTTP_TLS_CERT_FILE_NAME     "srv.crt"
#define HTTP_TLS_KEY_FILE_NAME      "srv.key"

/** 记住"上次签发时用的 SAN"的旁路文件。
 *  ★★ 存在的理由：板子 IP 是 DHCP 拿的，换网络/重启路由器就会变。
 *     证书里的 SAN 一旦和新 IP 对不上，Safari 会**直接拒绝**
 *     （连"继续访问"都不给），而现象是"昨天还能用，今天突然不行"——
 *     极难联想到是证书的问题。
 *  ⇒ 启动时比对，不一致就重新签发自签证书。*/
#define HTTP_TLS_SAN_FILE_NAME      "srv.san"

/** 证书主体里的组织名 / 通用名 */
#define HTTP_TLS_ORG                "rv1126b-ipc"
#define HTTP_TLS_CN                 "rv1126b-ipc"

/* ============================ 类型 ============================ */

typedef struct http_tls_t http_tls_t;

/** 从已建立的连接里协商出来的 TLS 会话句柄（对调用方是不透明指针）*/
typedef void *http_tls_conn_t;

/* ============================ 生命周期 ============================ */

/**
 * @brief   创建 TLS 上下文
 *
 * @param   psz_cert_dir  证书目录（NULL = HTTP_TLS_CERT_DIR_DEFAULT）。
 *                        目录下已有 srv.crt / srv.key 就加载它们；
 *                        否则自动生成一对并**写盘**。
 * @param   psz_alt_name  证书的 SAN 标识。
 *                        · 传 IP（如 "192.168.0.158"）→ 自动识别成 IP SAN
 *                        · 传域名（如 "cam.local"）→ 自动识别成 DNS SAN
 *                        · 留空 → 用证书目录推断失败，则只放 CN（⚠️ 浏览器会拒）
 *
 * @return  NULL: 失败
 *
 * @note    ★ 私钥用 **EC P-256** 而不是 RSA：
 *            生成快 100 倍（毫秒 vs 秒级）。板子是 Cortex-A7，
 *            用 RSA-2048 生成一次要好几秒，启动会明显变慢。
 *
 *          ★ 有效期 100 年（`+100 year`）：板子没有 RTC，
 *            开机时间经常是 1970 或 2021，绝对时间设不对会立刻过期。
 *            `X509_gmtime_adj(notBefore, 0)` 是"从现在起"，
 *            而"现在"就是板子的（不准的）时钟 —— 用相对时间最稳。
 */
http_tls_t *http_tls_create(const char *psz_cert_dir, const char *psz_alt_name);

/** 销毁（允许 NULL）*/
void http_tls_destroy(http_tls_t *pst_tls);

/** 取证书文件的完整路径（用于提示用户去 iPhone 下载安装）。失败返回 NULL */
const char *http_tls_get_cert_path(const http_tls_t *pst_tls);

/* ============================ 连接级接口 ============================ */

/**
 * @brief   在一个已 accept 的 TCP 连接上完成 TLS 握手（服务端）
 *
 * @param   s32_fd  已连接的 socket（调用方仍持有它的所有权）
 * @return  会话句柄；NULL = 握手失败（调用方应关闭 fd）
 *
 * @note    ★★ 握手是**阻塞**的，所以调用方必须已经设好 SO_RCVTIMEO ——
 *            否则一个只连不发数据的客户端会永久占住这个线程。
 *            （`http_server` 的 conn_thread 在握手**之前**就设了 10 秒超时。）
 *
 *          ⚠️ 超时/对端提前关闭时 `SSL_accept` 返回 WANT_READ，
 *            这里统一当作失败返回 —— 对本场景是对的：
 *            正常的浏览器握手不会超过 10 秒。
 */
http_tls_conn_t http_tls_accept(http_tls_t *pst_tls, int32_t s32_fd);

/** 读（语义同 recv：>0 字节数，0 对端关闭，<0 出错）*/
int32_t http_tls_read(http_tls_conn_t p_conn, uint8_t *pu8_buf,
                      uint32_t u32_cap);

/** 写（语义同 send：返回实际写入字节数，<0 出错）*/
int32_t http_tls_write(http_tls_conn_t p_conn, const uint8_t *pu8_buf,
                       uint32_t u32_len);

/**
 * @brief   关闭 TLS 会话（会做一次单向 shutdown）
 * @note    ★ 只关 TLS 层，**不关 fd** —— fd 的所有权仍归调用方，
 *            由它统一 close，避免两处都关导致的双重关闭。
 *          ⚠️ 用 `SSL_shutdown` 单次调用（不循环等对端回应）：
 *             我们每次响应都是 `Connection: close`，
 *             等对端 echo 回来只会白占一个线程的等待时间。
 */
void http_tls_close(http_tls_conn_t p_conn);

/* ============================ 与 http_server 对接 ============================ */

/**
 * @brief   默认的 I/O 函数指针表（直接给 `http_server_enable_tls()` 用）
 *
 * ★★★ 这个函数存在的**唯一意义**：让 `http_server` 不必知道 OpenSSL。
 *
 *   数据流是：
 *
 *       http_server.c  ──(http_tls_io_t 抽象)──>  http_conn.c
 *                                                        │
 *                              ┌─────────────────────────┘
 *                              ▼
 *                     http_tls_default_io() 提供的三个函数指针
 *                              │
 *                              ▼
 *                     http_tls_read / write / close  (OpenSSL)
 *
 *   `http_server.c` 里**一行 OpenSSL 都没有**。单测传一个内存实现
 *   就能跑通 HTTPS 路径，不需要真证书。
 *
 * @return  指向静态表的指针（不要 free）
 */
const struct http_tls_io *http_tls_default_io(void);

/**
 * @brief   `http_server_enable_tls()` 需要的 accept 工厂函数
 *
 * ★ 为什么要这一层包装：`http_server` 要求的工厂签名是
 *   `void *(*)(int32_t fd, void *p_user)`（这样它能保持与 TLS
 *   实现无关），而 `http_tls_accept()` 的第一参数是上下文类型。
 *   这个薄包装把两者对上：
 *
 *       http_server_enable_tls(srv, http_tls_accept_ctx, pst_tls,
 *                              http_tls_default_io());
 *
 * @param   p_user  `http_tls_t *`
 * @return  会话句柄；NULL = 握手失败
 *
 * @note    ⚠️ 调用方必须**在握手前**设好 SO_RCVTIMEO。
 *            `http_server` 已经这么做了（见 `http_server.c` 的 conn_thread）。
 */
void *http_tls_accept_ctx(int32_t s32_fd, void *p_user);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_TLS_H_ */
