/**
 * @file    wrtc_audio.c
 * @brief   下行音频（浏览器麦克风 → 板子喇叭）+ 上行音频推包
 * @author  oysh
 * @date    2026-11-01
 *
 * ★ 本文件从 `wrtc_bridge.c` 抽出（约 600 行），**逻辑未改**。
 *
 * @par 两条方向完全不同的音频路径（别搞混）
 *
 * @code
 *   ── 下行（对讲：板子听）─────────────────────────────────
 *   webrtcbin src pad ──wrtc_audio_on_pad_added──► rtpopusdepay
 *        → opusdec → audioconvert → audioresample → appsink
 *        ──wrtc_audio_on_speaker_sample──► speaker（ALSA）
 *
 *   ── 上行（监听：板子说）─────────────────────────────────
 *   audio_capture ──wrtc_bridge_push_audio──► appsrc
 *        → opusenc → rtpopuspay → webrtcbin
 * @endcode
 *
 * ★ 本文件只含**下行**的链 + 上行的**推包入口**（`wrtc_bridge_push_audio`）。
 *
 * @par ★★ 扬声器所有权（`u32_speaker_owner`）——「刷新页面后没声音」的根因
 *
 * 板子只有一路 ALSA 播放设备。多个浏览器同时开对讲会互相抢 ⇒
 * 用 `u32_speaker_owner` 记录"当前谁占着"。
 *
 * 问题：浏览器**关页面时不会通知我们**（见 wrtc_stats.c 的说明），
 *   会话变成僵尸却仍占着 speaker ⇒ 用户刷新页面重新连，
 *   新会话拿到的是"扬声器被占"⇒ `wrtc_audio_build_speaker()`
 *   返回非 0 ⇒ **静默降级为「只发不收」**。
 *
 *   表现：**画面正常，就是听不见板子的声音**，日志里一片正常
 *   （降级是设计内的正常路径，不报错）。这个 bug 查了很久。
 *
 * 两个补救（都在本文件 + wrtc_session.c 里）：
 *   ① `speaker_owner_is_stale()` —— 新会话来时检查占有者是否已死，
 *      死的就**直接抢走**。为什么必须"抢"：看门狗最快 10s 才动一次，
 *      而"刷新页面后立刻点开始"是最常见操作，等 10s 用户以为坏了。
 *   ② `wrtc_routes_offer()` 里先 `wrtc_session_reap_zombies(bridge, 1)`
 *      再 `wrtc_session_new()` —— **先回收再看门**。
 *
 * @par ★★ 为什么 appsrc 推音频要丢超大包
 *
 * 正常 Opus 包 ≤ 几百字节（20ms @ 32kbps ≈ 80B）。
 * 超过 MTU 量级（>1200B）说明上游传的根本不是 Opus ——
 * 推进 appsrc 只会让浏览器报解码错误、甚至整个 track 挂掉。
 * ⇒ 早丢早干净，并计数到 `u64_audio_bad`（可观测）。
 *
 * @par 参考文档
 *   `docs/问题排查记录.md`（问题 #25 对端活性、扬声器抢占）
 */

#include "lib/net/wrtc/wrtc_internal.h"
#include "lib/net/wrtc/wrtc_util.h"

/* ★ 音频通路的唯一样式来源（采样率/声道数/帧长）。
 *   见 audio_format.h 的说明 —— 不一致的症状全是"静默劣化"，不报错。*/
#include "lib/media/audio/audio_format.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lib/log/cam_log.h"

/**
 * @brief   判断"占有者"是否已经是个僵尸（可以被抢走扬声器）
 * @param   u32_id  要检查的会话 id（0 = 没人）
 * @return  1 = 已死（可抢）；0 = 还活着
 *
 * ★★ 为什么需要"抢"这个动作（不是等看门狗回收就行）：
 *    看门狗最快也要 10s 才动一次（WRTC_SESS_LOST_GRACE_MS），
 *    而**用户刷新页面后立刻重新点"开始"**是最常见的操作 ——
 *    等 10s 用户早就以为坏了。
 *    ⇒ 新会话来的时候顺手检查一下占有者，死的就直接接管。
 *
 * ⚠️ 调用者必须持有 bridge->st_lock（读 apst_sessions[]）。
 * ⚠️ 只读，不修改任何状态。
 */
static int32_t speaker_owner_is_stale(const wrtc_bridge_t *pst_bridge,
                                      uint32_t u32_id)
{
    uint32_t u32_i;

    if (0u == u32_id)
    {
        return 1;
    }

    for (u32_i = 0u; u32_i < WRTC_MAX_SESSIONS; u32_i++)
    {
        const wrtc_session_t *pst_sess = pst_bridge->apst_sessions[u32_i];

        if ((NULL != pst_sess) && (pst_sess->u32_id == u32_id))
        {
            return 0;       /* 会话还在数组里 ⇒ 不是残留 */
        }
    }

    /* ★ 占有者的 id 在数组里找不到 ⇒ 会话已被回收但 u32_speaker_owner
     *   没清干净（wrtc_session_free 里的清零存在竞态窗口）。
     *   此时那个会话已经不在了，谁也没在用扬声器，
     *   所以直接把所有权拿过来是安全的。*/
    CAM_LOG_ERR("[wrtc] !! speaker owner points to non-existent session %u (stale)"
            " - taking over",
            (unsigned)u32_id);
    return 1;
}

/* ============================ 扬声器下行 ============================ */

/** wrtc_audio_build_speaker 的前置声明（实现在 wrtc_audio_on_pad_added 之后）*/
int32_t wrtc_audio_build_speaker(wrtc_bridge_t *pst_bridge,
                                     wrtc_session_t *pst_sess);

/**
 * @brief   webrtcbin 的 pad-added 回调 —— 远端来了轨道
 *
 * @note    ★★ 这是**下行音频的入口**，也是整条下行链唯一的动态点。
 *
 *          触发时机：远端 set-remote-description 后，webrtcbin 为
 *          每一个"远端要发给我们"的 m-line 建一个 src pad。
 *          ⚠️ 它在 **GMainLoop 线程**里触发，不是 HTTP 线程 ——
 *             改会话状态时要注意（这里只做链接，不碰会话字段之外的东西）。
 *
 *          ★ 只处理 audio：视频方向我们是 sendonly（摄像头往外推），
 *            不会有远端视频进来。若将来做双向视频，这里要加分支。
 *
 *          ⚠️ caps 可能为 NULL：某些版本在 pad-added 时还没协商好 caps，
 *            这时要用 `gst_pad_query_caps()` 拿模板 caps 来判断类型。
 *            只看 `gst_pad_get_current_caps()` 会在部分环境下漏判。
 */
void wrtc_audio_on_pad_added(GstElement *pst_webrtc, GstPad *pst_pad,
                         gpointer p_user)
{
    wrtc_session_t  *pst_sess   = (wrtc_session_t *)p_user;
    GstCaps         *pst_caps   = NULL;
    GstCaps         *pst_own    = NULL;
    /* ⚠️ 必须是 const：GStreamer 1.20+ 的 gst_caps_get_structure()
     *    返回 const GstStructure*，用非 const 接会被 -Werror 拦下。*/
    const GstStructure *pst_struct;
    const gchar     *psz_media  = NULL;
    GstPad          *pst_sink;
    int32_t          b_is_audio = 0;

    (void)pst_webrtc;

    if ((NULL == pst_sess) || (NULL == pst_sess->pst_depay_a))
    {
        return;     /* 没建扬声器下行 → 不关心任何 src pad */
    }

    pst_caps = gst_pad_get_current_caps(pst_pad);
    if (NULL == pst_caps)
    {
        /* ★ 兜底：拿"可能的 caps"（模板）来判断类型。
         * ⚠️ 必须在用完后 unref —— 与 current_caps 同样是引用计数 +1。*/
        pst_own = gst_pad_query_caps(pst_pad, NULL);
        pst_caps = pst_own;
    }
    if (NULL == pst_caps)
    {
        CAM_LOG("[wrtc] pad-added: no caps (neither current nor template) - skipped");
        return;
    }

    /* webrtcbin 的 src pad caps 形如
     *   application/x-rtp, media=(string)audio, clock-rate=48000, encoding-name=OPUS
     * ⇒ 用 media 字段判断类型，而不是猜 pad 名字。*/
    pst_struct = gst_caps_get_structure(pst_caps, 0);
    if (NULL != pst_struct)
    {
        psz_media = gst_structure_get_string(pst_struct, "media");
    }

    if ((NULL != psz_media) && (0 == strcmp(psz_media, "audio")))
    {
        b_is_audio = 1;
    }

    CAM_LOG("[wrtc] session %u: pad-added (media=%s, caps=%s)",
            (unsigned)pst_sess->u32_id,
            (NULL != psz_media) ? psz_media : "<none>",
            (NULL != pst_struct) ? gst_structure_get_name(pst_struct) : "<none>");

    if (0 != b_is_audio)
    {
        pst_sink = gst_element_get_static_pad(pst_sess->pst_depay_a, "sink");

        if (NULL == pst_sink)
        {
            CAM_LOG_ERR("[wrtc] !! rtpopusdepay has no sink pad");
        }
        else if (GST_PAD_LINK_OK != gst_pad_link(pst_pad, pst_sink))
        {
            CAM_LOG_ERR("[wrtc] !! webrtcbin(src) -> rtpopusdepay link failed");
        }
        else
        {
            CAM_LOG_NOTICE("[wrtc] session %u: * downlink audio up"
                    " (webrtcbin src -> rtpopusdepay -> opusdec -> appsink"
                    " -> audio_playback persistent)",
                    (unsigned)pst_sess->u32_id);
        }

        if (NULL != pst_sink) { (void)gst_object_unref(pst_sink); }
    }

    if (NULL != pst_own)  { (void)gst_caps_unref(pst_own); }
    else if (NULL != pst_caps) { (void)gst_caps_unref(pst_caps); }

    return;
}

/**
 * @brief   appsink 的 new-sample 回调 —— 把解好的 PCM 交给常驻播放模块
 *
 * ★★ 这里是“下行音频的最后一步”，也是本文件里**唯一碰 ALSA 语义**的地方。
 *
 * ★★ 为什么不再是 alsasink（而是 appsink + 外部播放模块）：
 *    实测发现 —— **只要 alsasink 一开播，板子的麦克风采集就彻底停摆**
 *    （`cam_audio` 卡在 `snd_pcm_readi`，硬件指针不动；
 *      内核报 `rockchip-sai ... soc_component_trigger ... -12`）。
 *    真正的机制是 SAI 的启动顺序：
 *      纯采集时 SAI 被配成 RX-only，播放后加入要重配成 TX+RX 会失败。
 *    ⇒ 必须在**启动阶段**就把播放设备打开并保持 RUNNING。
 *    ⇒ 而 alsasink 会**自己打开设备**（每会话一个），做不到这一点。
 *    完整实验数据见 `speaker.h` 的文件头。
 *
 * ★ 因此本回调只做一件事：**把 PCM 推给播放模块**。
 *   音量的软件增益、mono→stereo 的声道展开、ALSA 写入、
 *   以及“没数据就写静音以保住 SAI 的 TX 通路”——全部由那边负责。
 *
 * ⚠️ 本回调跑在 GStreamer 的 streaming 线程：
 *    不分配内存、不打日志（前几帧除外）、不阻塞。
 */
static GstFlowReturn wrtc_audio_on_speaker_sample(GstAppSink *pst_sink, gpointer p_user)
{
    wrtc_session_t   *pst_sess = (wrtc_session_t *)p_user;
    audio_speaker_t *pst_pb;
    GstSample        *pst_sample;
    GstBuffer        *pst_buf;
    GstMapInfo        st_map;

    if (NULL == pst_sess)
    {
        return GST_FLOW_OK;
    }

    pst_pb = pst_sess->pst_speaker;
    if (NULL == pst_pb)
    {
        /* 播放模块没起来 —— 仍要把 sample 取走，
         * 否则 appsink 会堆积并反压整条链。*/
        pst_sample = gst_app_sink_pull_sample(pst_sink);
        if (NULL != pst_sample)
        {
            (void)gst_sample_unref(pst_sample);
        }
        return GST_FLOW_OK;
    }

    /* ★ pull_sample 把所有权交给我们 —— 下面必须 unref。
     *   GStreamer 1.20+ 提供了更省事的 `with_sample` 变体，
     *   但这里用经典写法以保持兼容。*/
    pst_sample = gst_app_sink_pull_sample(pst_sink);
    if (NULL == pst_sample)
    {
        /* NULL = EOS 或已停止；两种情况都不该继续推 */
        return GST_FLOW_EOS;
    }

    pst_buf = gst_sample_get_buffer(pst_sample);
    if ((NULL != pst_buf) && gst_buffer_map(pst_buf, &st_map, GST_MAP_READ))
    {
        /* ★ 只传**完整样本**：奇数长度时截掉尾巴。
         *   （capsfilter 已保证 S16LE，正常不会出现，
         *     但 streaming 线程上多一次判断比多一次越界划算。）*/
        if ((st_map.size >= sizeof(int16_t)) &&
            (0u == (st_map.size % sizeof(int16_t))))
        {
            uint32_t u32_samples = (uint32_t)(st_map.size / sizeof(int16_t));

            (void)audio_speaker_push(pst_pb, (const int16_t *)st_map.data,
                                      u32_samples);

            pst_sess->u64_audio_rx++;
            pst_sess->u64_rx_bytes += (uint64_t)st_map.size;

            /* ★ 限流打日志：前 5 包 + 之后每 250 包（≈ 5 秒一行）。
             *   这条日志是“PCM 真的到了播放模块”的唯一客观证据 ——
             *   没有它，“没声音”永远有两种解释（没收到 / 没放出来）。*/
            if ((pst_sess->u64_audio_rx <= 5u) ||
                (0u == (pst_sess->u64_audio_rx % 250u)))
            {
                CAM_LOG_NOTICE("[wrtc] * downlink PCM #%llu (%u samples, total %.1f KB)"
                        " -> handed to persistent playback",
                        (unsigned long long)pst_sess->u64_audio_rx,
                        (unsigned)u32_samples,
                        (double)pst_sess->u64_rx_bytes / 1024.0);
            }
        }

        gst_buffer_unmap(pst_buf, &st_map);
    }

    (void)gst_sample_unref(pst_sample);

    return GST_FLOW_OK;
}

/**
 * @brief   参考信号探针（挂在 capsfilter 的 src pad）—— 把"即将播放的 PCM"
 *          交给注册的回调（通常是 AEC 的参考信号输入）
 *
 * ★★ 为什么取在这里（audioconvert 之后 + 强制 16k/mono 的 capsfilter）
 *    而不是取 ALSA 入口：
 *
 *    参考信号必须与麦克风信号**同采样率同声道数**（16k mono）。
 *    ⚠️ 而且**必须显式钉死**：
 *       audioconvert 的 src 格式取决于下游愿意接什么，
 *       不指定的话不同 GStreamer 版本/协商顺序会给出不同结果。
 *       参考信号格式一旦漂了，AEC 只会"效果变差"，不会报错 ——
 *       所以这里必须钉死。
 *
 *    ★ 换成 audio_playback 之后这个取点的好处更多了：
 *      这里就是**送进播放模块的同一份数据**（只差一个软件增益），
 *      而 SpeexDSP 的自适应滤波器会自己吸收常数增益差异。
 *
 * ⚠️ 本回调跑在 GStreamer streaming 线程：只做一次 memcpy，
 *    不分配内存、不加锁、不打日志（前几帧除外）。
 */
static GstPadProbeReturn wrtc_audio_on_ref_buffer(GstPad *pst_pad,
                                       GstPadProbeInfo *pst_info,
                                       gpointer p_user)
{
    wrtc_session_t *pst_sess   = (wrtc_session_t *)p_user;
    wrtc_bridge_t  *pst_bridge;
    wrtc_ref_cb_t   fn_cb;
    void           *p_cb_user;
    GstBuffer      *pst_buf;
    GstMapInfo      st_map;

    (void)pst_pad;

    if (NULL == pst_sess)
    {
        return GST_PAD_PROBE_OK;
    }

    pst_bridge = (wrtc_bridge_t *)pst_sess->p_bridge;
    if (NULL == pst_bridge)
    {
        return GST_PAD_PROBE_OK;
    }

    /* ★ 原子读（与 wrtc_bridge_set_ref_sink 的写入配对）。
     *   没有接收方 → 直接返回，零开销。*/
    fn_cb     = __atomic_load_n(&pst_bridge->fn_ref_cb,  __ATOMIC_ACQUIRE);
    p_cb_user = __atomic_load_n(&pst_bridge->p_ref_user, __ATOMIC_ACQUIRE);

    if (NULL == fn_cb)
    {
        return GST_PAD_PROBE_OK;
    }

    pst_buf = GST_PAD_PROBE_INFO_BUFFER(pst_info);
    if (NULL == pst_buf)
    {
        return GST_PAD_PROBE_OK;
    }

    if (!gst_buffer_map(pst_buf, &st_map, GST_MAP_READ))
    {
        return GST_PAD_PROBE_OK;
    }

    /* ★ 只传**完整样本**：字节数不是 2 的倍数时截掉尾巴。
     *   （正常情况下 capsfilter 已保证是 S16LE，不会出现奇数长度，
     *     但 streaming 线程上多一次判断比多一次越界划算。）*/
    if ((st_map.size >= sizeof(int16_t)) &&
        (0u == (st_map.size % sizeof(int16_t))))
    {
        uint32_t u32_samples = (uint32_t)(st_map.size / sizeof(int16_t));

        fn_cb(p_cb_user, (const int16_t *)st_map.data, u32_samples);

        pst_sess->u64_ref_frames++;
        pst_sess->u64_ref_bytes += (uint64_t)st_map.size;

        if ((pst_sess->u64_ref_frames <= 3u) ||
            (0u == (pst_sess->u64_ref_frames % 500u)))
        {
            CAM_LOG_NOTICE("[wrtc] * reference #%llu: %u samples (total %.1f KB)"
                    " -> handed to callback (AEC reference input)",
                    (unsigned long long)pst_sess->u64_ref_frames,
                    (unsigned)u32_samples,
                    (double)pst_sess->u64_ref_bytes / 1024.0);
        }
    }

    gst_buffer_unmap(pst_buf, &st_map);

    return GST_PAD_PROBE_OK;
}

/**
 * @brief   建会话的扬声器下行链（浏览器麦克风 → 板子扬声器）
 *
 * 链路：webrtcbin(src_%u) → rtpopusdepay → opusdec
 *                       → audioconvert → 【capsfilter 16k/mono】(参考信号探针)
 *                       → appsink ──wrtc_audio_on_speaker_sample──► audio_playback
 *
 * ★★ 为什么 `audioconvert` 不能少（`audioresample` 已不需要）：
 *    opusdec 的输出格式**由协商决定**，不保证是 S16LE。
 *    audioconvert 把它规范化，capsfilter 再把 16k/mono/S16LE 钉死。
 *    ⚠️ 不需要 `audioresample` —— 现在**两个方向都是 16kHz**，
 *       重采样不仅多余，还会引入多相滤波的额外延迟。
 *       （播放侧原来要 48kHz 是因为 alsasink 自己协商；
 *         改成自研播放后我们说了算，直接就用 16k。）
 *    两者的失败表现都是 `not-negotiated` ——
 *    又是那种“协商全成功但扬声器没声音”的隐形故障。
 *    （上行时就因为 caps 少写一个字段踩过一次，见 media_audio_talk.h 之外的注释）
 *
 * ★★ 必须在 create-answer【之前】调用（哪怕此时不接 webrtcbin）：
 *    webrtcbin 生成 answer 时要看“audio m-line 上有没有接收方”
 *    才能把 direction 谈成 sendrecv；晚建会 answer 成 sendonly，
 *    浏览器就不发麦克风了。
 *
 * @return  0: 建好并持有扬声器; 非 0: 未建（降级为“只发不收”）
 */
int32_t wrtc_audio_build_speaker(wrtc_bridge_t *pst_bridge,
                                     wrtc_session_t *pst_sess)
{
    GstElement *pst_conv;
    GstElement *pst_filter;
    GstCaps    *pst_ref_caps;
    int32_t     b_take = 0;

    if (0 == pst_bridge->st_cfg.b_speaker_enable)
    {
        return -1;
    }

    /* ★★ 没有常驻播放模块就建不了下行 —— 必须拦住并说清原因。
     *
     * ★ 为什么这里是"硬依赖"而不是可以绕过：
     *   下行链末端的 appsink 只是把 PCM 交出去，**真正出声在播放模块**。
     *   没有播放模块 = 解了也没人播 = 用户听到的依然是"没声音"，
     *   而日志会显示整条链都建好了 —— 典型的"看起来都对但没效果"。
     *   ⇒ 宁可明确降级并告警，也不要留下这种假象。
     *
     * ⚠️ 正常情况不该走到这里：pipeline 在**打开采集之前**
     *    就会创建播放模块（否则 SAI 会被配成 RX-only，
     *    之后任何播放都打不开 —— 见 speaker.h 的文件头）。*/
    if (NULL == pst_bridge->st_cfg.pst_speaker)
    {
        CAM_LOG_ERR("[wrtc] !! no persistent playback module - speaker downlink skipped"
                " (send-only session)");
        CAM_LOG("[wrtc]    reason: downlink now uses appsink + audio_playback,"
                " and playback must be created by the pipeline"
                " before capture is opened");
        return -1;
    }

    /* ★ 所有权判断必须在锁里：wrtc_session_new 由 HTTP 线程调用，
     *   两个浏览器几乎同时连接时会并发到这里。
     *   ⚠️ 现在的原因**不再是"抢 ALSA 设备"**（设备已归播放模块全局独占），
     *      而是"两个会话同时往同一个环里推 PCM 会互相打断"
     *      （数据交错、听不清）。"对讲"语义上也只有一个人在说话。*/
    (void)pthread_mutex_lock(&pst_bridge->st_lock);
    if (0u == pst_bridge->u32_speaker_owner)
    {
        pst_bridge->u32_speaker_owner = pst_sess->u32_id;
        b_take = 1;
    }
    else if (0 != speaker_owner_is_stale(pst_bridge,
                                         pst_bridge->u32_speaker_owner))
    {
        /* ★ 只接管"归属指向已不存在的会话"这种残留。
         * ⚠️ 不在这里"抢占活着的会话" —— 让 wrtc_routes_offer 开头的
         *    预回收统一处理，避免两条路径各写一遍判据。*/
        pst_bridge->u32_speaker_owner = pst_sess->u32_id;
        b_take = 1;
    }
    else
    {
        CAM_LOG("[wrtc] session %u: speaker taken by session %u"
                " (still online) - send-only session",
                (unsigned)pst_sess->u32_id,
                (unsigned)pst_bridge->u32_speaker_owner);
    }
    (void)pthread_mutex_unlock(&pst_bridge->st_lock);

    if (0 == b_take)
    {
        return -2;
    }

    /* ---- 建元素 ----
     * ★ 比 alsasink 版少两个：audioresample（两方向同 16k，无需重采样）
     *   和 volume（增益移到播放模块里用整数乘法做）。*/
    pst_sess->pst_depay_a = gst_element_factory_make("rtpopusdepay", NULL);
    pst_sess->pst_dec_a   = gst_element_factory_make("opusdec", NULL);
    pst_conv              = gst_element_factory_make("audioconvert", NULL);
    pst_filter            = gst_element_factory_make("capsfilter", NULL);
    pst_sess->pst_sink_a  = gst_element_factory_make("appsink", NULL);

    if ((NULL == pst_sess->pst_depay_a) || (NULL == pst_sess->pst_dec_a) ||
        (NULL == pst_conv) || (NULL == pst_filter) ||
        (NULL == pst_sess->pst_sink_a))
    {
        CAM_LOG_ERR("[wrtc] !! speaker downlink element creation failed"
                " (opusdec/appsink plugin missing?) - send-only session");
        if (NULL != pst_sess->pst_depay_a)
        {
            (void)gst_object_unref(pst_sess->pst_depay_a);
            pst_sess->pst_depay_a = NULL;
        }
        if (NULL != pst_sess->pst_dec_a)
        {
            (void)gst_object_unref(pst_sess->pst_dec_a);
            pst_sess->pst_dec_a = NULL;
        }
        if (NULL != pst_conv)   { (void)gst_object_unref(pst_conv); }
        if (NULL != pst_filter) { (void)gst_object_unref(pst_filter); }
        if (NULL != pst_sess->pst_sink_a)
        {
            (void)gst_object_unref(pst_sess->pst_sink_a);
            pst_sess->pst_sink_a = NULL;
        }
        goto on_release;
    }

    /* ---- ★★ 参考信号格式钉死：16kHz / 单声道 / S16LE ----
     *
     * ★ 两个作用（缺一不可）：
     *   ① 给 audio_playback 定格式 —— 它**只接受单声道**
     *      （内部做 mono→stereo 展开），收到立体声会把它当单声道处理，
     *      结果是一半样本被错位重排 ⇒ 声音乱掉，但不报错。
     *   ② 给 AEC 定参考信号格式 —— 必须与麦克风**严格同格式**。
     *
     * ★ 为什么不靠协商：audioconvert 的 src 格式取决于下游愿意接什么，
     *   不同 GStreamer 版本/协商顺序得到的结果可能不同。
     *   格式漂了只会"效果变差"或"声音乱掉"，**没有任何报错**，极难定位。
     *
     * ⚠️ 这个采样率/声道数必须与 audio_aec.h 的 AUDIO_AEC_SAMPLE_RATE、
     *    speaker.h 的 AUDIO_SPEAKER_RATE、以及音频编码器
     *    保持一致。四处任一不一致都会出问题。
     *
     * ★ 2026-11-01：不再依赖"四处各自写 16000 + 注释提醒"
     *   —— 现在统一引用 `lib/media/audio/audio_format.h` 的
     *   `AUDIO_SAMPLE_RATE_HZ` / `AUDIO_CHANNELS_MONO`。
     *   下面的 `_Static_assert` 还把"wrtc 侧的默认采样率"也钉在一起，
     *   两侧不一致会在**编译期**报错，而不是等到现场听出回声。*/
    _Static_assert(AUDIO_SAMPLE_RATE_HZ == WRTC_AUDIO_RATE_DEFAULT,
                   "wrtc 默认采样率与音频通路不一致："
                   "改 audio_format.h 时 WRTC_AUDIO_RATE_DEFAULT 要同步改");
    _Static_assert(1u == AUDIO_CHANNELS_MONO,
                   "下行参考信号固定单声道；改多声道要同时改播放模块的展开逻辑");

    pst_ref_caps = gst_caps_new_simple("audio/x-raw",
                                       "format",   G_TYPE_STRING, "S16LE",
                                       "rate",     G_TYPE_INT,
                                       (gint)AUDIO_SAMPLE_RATE_HZ,
                                       "channels", G_TYPE_INT,
                                       (gint)AUDIO_CHANNELS_MONO,
                                       NULL);
    g_object_set(pst_filter, "caps", pst_ref_caps, NULL);
    gst_caps_unref(pst_ref_caps);

    /* ---- ★★ 配置 appsink ----
     *
     * ★ `emit-signals` = TRUE：否则 "new-sample" 信号根本不发，
     *   回调永不触发 ⇒ PM 全解出来但没人取 ⇒ 现象是"没声音"
     *   而日志里连一行下行 PCM 都没有。**这是最容易漏的一个属性。**
     *
     * ★ `sync` = FALSE：**必须关**。
     *   设 TRUE 的话 appsink 会按管道时钟**等到"该播放的时刻"**才交付，
     *   而我们的播放模块**自己就是时间轴**（它按 ALSA 节拍消费）。
     *   两者叠起来 = 双重节流，表现是"声音断断续续"或延迟越积越大。
     *
     * ★ `drop` = TRUE + `max-buffers`：appsink 内部也有一层队列。
     *   设 drop=TRUE 让它在满时丢**新**数据而不是阻塞 ——
     *   streaming 线程一旦被阻塞，整条下行链（包括 RTCP 反馈）都会卡住。
     *   ★ 真正的丢帧判据在播放模块的环里（见其文件头），
     *     这里只是兜底，正常不该触发。*/
    g_object_set(pst_sess->pst_sink_a,
                 "emit-signals", TRUE,
                 "sync",         FALSE,
                 "max-buffers",  (guint)100u,
                 "drop",         TRUE,
                 NULL);

    /* ---- 入 bin 并串起来 ----
     * ★ 先入 bin 再 link：失败路径只需清指针，
     *   元素生命周期永远归 pipeline 管（不可能漏 unref）。*/
    gst_bin_add_many(GST_BIN(pst_sess->pst_pipeline),
                     pst_sess->pst_depay_a, pst_sess->pst_dec_a,
                     pst_conv, pst_filter, pst_sess->pst_sink_a, NULL);

    if ((0 == gst_element_link(pst_sess->pst_depay_a, pst_sess->pst_dec_a)) ||
        (0 == gst_element_link(pst_sess->pst_dec_a,   pst_conv))    ||
        (0 == gst_element_link(pst_conv,              pst_filter))  ||
        (0 == gst_element_link(pst_filter,            pst_sess->pst_sink_a)))
    {
        CAM_LOG_ERR("[wrtc] !! speaker downlink link failed - send-only session");
        pst_sess->pst_depay_a = NULL;
        pst_sess->pst_dec_a   = NULL;
        pst_sess->pst_sink_a  = NULL;
        goto on_release;
    }

    pst_sess->b_speaker_owned = 1;
    pst_sess->pst_speaker    = pst_bridge->st_cfg.pst_speaker;

    /* ★ 接 appsink 的 "new-sample" —— PCM 从 GStreamer 交到播放模块的**唯一**通道。
     * ⚠️ 用 g_signal_connect（不是 _after）：我们要在 appsink 内部处理前拿到数据，
     *    而 GstAppSink 的信号是默认处理器拉取后才发的，顺序上无差别；
     *    选 connect 只是惯例。
     * ⚠️ p_user 传的是**会话**（不是播放模块）—— 回调里再从会话取
     *    pst_speaker。这样回调能顺便统计 per-session 的收包数
     *    （哪个浏览器在说话，一眼可见）。*/
    g_signal_connect(pst_sess->pst_sink_a, "new-sample",
                     G_CALLBACK(wrtc_audio_on_speaker_sample), pst_sess);

    /* ★ 参考信号探针：挂在 capsfilter（= 16k/mono）的 src pad 上。
     *   只有注册了 fn_ref_cb 才有意义，但探针本身挂上无开销
     *   （回调里第一件事就是判断 fn_ref_cb，为 NULL 直接返回）。
     * ★ 探针在 appsink **之前**，所以参考信号是"即将送播的 PCM"
     *   —— 这正是 AEC 需要的（与真正出声的信号只差一个软件增益，
     *     而 SpeexDSP 的自适应滤波器会自己吸收常数增益差异）。*/
    {
        GstPad *pst_ref_pad = gst_element_get_static_pad(pst_filter, "src");

        if (NULL != pst_ref_pad)
        {
            (void)gst_pad_add_probe(pst_ref_pad, GST_PAD_PROBE_TYPE_BUFFER,
                                    wrtc_audio_on_ref_buffer, pst_sess, NULL);
            (void)gst_object_unref(pst_ref_pad);

            CAM_LOG("[wrtc] session %u: reference probe attached"
                    " (capsfilter src -> 16kHz/mono/S16LE, %s)",
                    (unsigned)pst_sess->u32_id,
                    (NULL != pst_bridge->fn_ref_cb) ? "receiver registered"
                                                    : "no receiver (AEC not wired)");
        }
        else
        {
            CAM_LOG_ERR("[wrtc] !! capsfilter has no src pad (reference probe not attached)");
        }
    }

    CAM_LOG("[wrtc] session %u: speaker downlink built"
            " (rtpopusdepay->opusdec->audioconvert->[16k/mono]->appsink"
            " -> audio_playback persistent)",
            (unsigned)pst_sess->u32_id);

    return 0;

on_release:
    /* ★ 没建成必须把所有权还回去，否则后续会话永远拿不到扬声器 */
    (void)pthread_mutex_lock(&pst_bridge->st_lock);
    if (pst_bridge->u32_speaker_owner == pst_sess->u32_id)
    {
        pst_bridge->u32_speaker_owner = 0u;
    }
    (void)pthread_mutex_unlock(&pst_bridge->st_lock);

    return -3;
}

/* ============================ 音频推包 ============================ */

int32_t wrtc_bridge_push_audio(wrtc_bridge_t *pst_bridge,
                               const uint8_t *pu8_packet,
                               uint32_t       u32_len,
                               uint64_t       u64_pts_us)
{
    uint32_t u32_slot;
    int32_t  s32_ok = 0;

    if ((NULL == pst_bridge) || (NULL == pu8_packet) || (0u == u32_len))
    {
        return -1;
    }

    pst_bridge->u64_audio_tries++;

    /* ★ 超大包直接丢：正常 Opus 包 ≤ 几百字节（20ms@32kbps≈80B），
     *   超过 MTU 量级说明上游传了非 Opus 数据，
     *   推进 appsrc 只会让浏览器报解码错误 —— 早丢早干净。*/
    if (u32_len > WRTC_AUDIO_PACKET_MAX)
    {
        pst_bridge->u64_audio_dropped++;
        return -2;
    }

    /* ★★ 持锁遍历：会话表可能被 wrtc_routes_offer（HTTP 线程）与
     *    连接关闭路径同时改动。锁保证不会读到半初始化会话。*/
    (void)pthread_mutex_lock(&pst_bridge->st_lock);

    for (u32_slot = 0u; u32_slot < WRTC_MAX_SESSIONS; u32_slot++)
    {
        wrtc_session_t *pst_sess = pst_bridge->apst_sessions[u32_slot];
        GstBuffer      *pst_buf;
        GstFlowReturn   e_ret;
        uint64_t        u64_pts_ns;

        if (NULL == pst_sess)
        {
            continue;
        }

        /* ★ 三重条件缺一不可：
         *   ① 建了音频分支
         *   ② offer 里真有 audio 且已链接（否则推了没人接）
         *   ③ 管道还在跑                                                   */
        if ((NULL == pst_sess->pst_appsrc_a) ||
            (0 == pst_sess->b_has_audio) ||
            (NULL == pst_sess->pst_pipeline))
        {
            continue;
        }

        /* ★ 首包建立本会话的 PTS 基准（见 session_t 里的说明：
         *   不减基准会让晚加入的会话"等十几秒才出声"）*/
        if (0 == pst_sess->b_audio_base_set)
        {
            pst_sess->u64_audio_base_us = u64_pts_us;
            pst_sess->b_audio_base_set  = 1;
        }

        pst_buf = gst_buffer_new_allocate(NULL, u32_len, NULL);
        if (NULL == pst_buf)
        {
            continue;
        }

        (void)gst_buffer_fill(pst_buf, 0u, pu8_packet, u32_len);

        /* ★ 时间戳单位是【纳秒】，而输入是【微秒】—— 别漏乘 1000。
         * ★ duration 由 rtpopuspay 按 Opus 包自身推算，
         *   这里不设（设错反而会干扰 RTP 时间戳步进）。*/
        u64_pts_ns = (u64_pts_us - pst_sess->u64_audio_base_us) * 1000u;
        GST_BUFFER_PTS(pst_buf) = (GstClockTime)u64_pts_ns;

        /* ⚠️ appsrc 是 block=FALSE：下游堵塞时这里返回非 OK 并把
         *    旧数据丢掉，**不会阻塞采集线程**。失败只是本会话丢包，
         *    不能 break —— 其他会话可能还正常。*/
        e_ret = gst_app_src_push_buffer(GST_APP_SRC(pst_sess->pst_appsrc_a),
                                        pst_buf);
        if (GST_FLOW_OK == e_ret)
        {
            pst_sess->u64_audio_pushed++;
            pst_bridge->u64_audio_packets++;
            s32_ok++;
        }
        else
        {
            /* push_buffer 在失败时已接管 buffer 所有权（会自行释放），
             * 不要在这里 unref（否则 double free）。*/
            pst_bridge->u64_audio_dropped++;
            pst_bridge->u64_audio_push_fail++;

            /* ★ 前几次失败必须把原因喊出来：
             *   最常见是 GST_FLOW_NOT_NEGOTIATED —— appsrc 的 caps
             *   与 rtpopuspay 的 sink template 没谈成，
             *   表现就是“协商成功、音视频轨都收到了，但一个音频包也收不到”。*/
            if (pst_bridge->u64_audio_push_fail <= 5u)
            {
                CAM_LOG_ERR("[wrtc] !! audio push_buffer returned %d (%s)",
                        (int)e_ret,
                        (GST_FLOW_NOT_NEGOTIATED == e_ret)
                            ? "caps not negotiated: appsrc and rtpopuspay mismatch"
                            : ((GST_FLOW_FLUSHING == e_ret)
                               ? "pipeline is shutting down or not PLAYING"
                               : "rejected downstream"));
            }
        }
    }

    (void)pthread_mutex_unlock(&pst_bridge->st_lock);

    /* ---- 诊断：前 5 次 + 之后每 500 次打一行 ----
     * ★ 关键看「命中 N 会话」：
     *     命中 0 = 没有活跃会话或会话没链上音频（正常/待排查）
     *     命中 >0 但浏览器收不到 = 问题在 GStreamer 或网络侧 */
    if ((pst_bridge->u64_audio_tries <= 5u) ||
        (0u == (pst_bridge->u64_audio_tries % 500u)))
    {
        CAM_LOG("[wrtc] audio packet #%llu: %u bytes -> hit %d session(s)"
                " (push failed %llu, oversize dropped %llu)",
                (unsigned long long)pst_bridge->u64_audio_tries,
                (unsigned)u32_len, (int)s32_ok,
                (unsigned long long)pst_bridge->u64_audio_push_fail,
                (unsigned long long)pst_bridge->u64_audio_dropped);
    }

    return s32_ok;
}
