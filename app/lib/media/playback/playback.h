/**
 * @file    playback.h
 * @brief   录像回放：按绝对时间读 fragmented MP4 → 输出 Annex-B 帧
 * @author  oysh
 * @date    2026-09-23
 *
 * ================================================================
 * 职责边界
 * ================================================================
 *
 *   本模块只做一件事：**给定绝对时间，吐出可以直接发 RTP 的帧**。
 *   调用方（RTSP 回放）只需四个调用就能驱动一次完整回放：
 *
 *       pb = playback_open(dir, t_start)
 *       while (0 == playback_read(pb, &frame)) { 发 RTP }
 *       playback_seek(pb, t_new)      // 客户端拖进度条
 *       playback_close(pb)
 *
 *   容器细节（fragmented MP4 定位、关键帧对齐、MP4→Annex-B、
 *   一段读完自动接下一段）全部由本模块消化，调用方看不到。
 *
 * ================================================================
 * 相比旧实现（cam_playback.c）的四处改进
 * ================================================================
 *
 * ① 【实例化】旧版用文件级 `static g_st_segs[4096]` 存索引，
 *    只能有一个全局目录。新版索引挂在句柄里 ——
 *    于是测试可以并发开多个实例、不同目录也能各管一套。
 *    （本项目纪律：模块不得用文件级可变状态。）
 *
 * ② 【支持带序号的文件名】旧版只认 `REC_YYYYMMDD_HHMMSS.mp4`。
 *    我们为避免"同秒内两次切片重名互相覆盖"加了序号后缀
 *    `REC_..._NNNN.mp4` —— 旧解析会全部漏掉。
 *    新版两种都认。
 *
 * ③ 【段时长以实测为准】旧版用 `t_end = t_start + RECORDER_SEG_SEC`
 *    （固定段长）算段的范围。这对常录成立，但**事件录像段长
 *    是 2~60 秒不等的**（触发时长决定），固定值会把时间轴算错：
 *    查询"某时刻有没有录像"可能命中错误段，或漏掉真实内容。
 *    新版在打开文件时读**真实时长**并回填索引。
 *
 * ④ 【时间基准用微秒】旧版用 `time_t`（秒）做全部时间运算。
 *    秒级精度对 seek 够用，但**帧时间戳必须更细**才能让
 *    RTP 时间戳平滑（33ms 一帧，秒精度下多帧会同戳）。
 *    新版对外统一 `u64_us`（微秒），内部按 90kHz 换算给 RTP。
 *
 * ================================================================
 * 关于事件录像（EVT_）是否入回放时间轴
 * ================================================================
 *
 * ★ 本模块【支持】索引 EVT_（旧版明确排除）。
 *   理由：事件录像是"用户最想看的那几分钟"，把它排除在回放之外
 *   是很奇怪的 —— 安防产品（海康/大华）的时间轴上都同时标出
 *   常录与事件段落，只是用不同颜色区分。
 *   所以本模块按前缀分类返回（见 playback_seg_kind_t），
 *   由调用方决定怎么呈现。是否纳入由 playback_open 的参数控制。
 */

#ifndef PLAYBACK_H_
#define PLAYBACK_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 常量
 * ================================================================ */

/** 索引表容量。按 300s 段长估算 4096 段 ≈ 14 天 */
#define PLAYBACK_SEG_MAX            (4096u)

/**
 * 目录字符串上限（含 '\0'）。
 *
 * ★★ 为什么必须【小于】PLAYBACK_PATH_MAX：
 *    索引里存的是完整路径 = 目录 + '/' + 文件名。
 *    dirent 的 d_name 最长 255 字节，所以完整路径最长
 *    PLAYBACK_DIR_MAX + 1 + 255。若两者相等，GCC 的
 *    -Wformat-truncation 会（正确地）指出可能截断 ——
 *    而截断的后果很隐蔽：索引指向不存在的路径，
 *    到播放时才失败。
 *    让 dir 上限 256、path 上限 512 后，
 *    256 + 1 + 255 = 512 可证明不越界。
 */
#define PLAYBACK_DIR_MAX            (256u)

/** 完整路径上限（含 '\0'）：目录(256) + '/' + 文件名(255) = 512 */
#define PLAYBACK_PATH_MAX           (512u)

/** 文件名前缀长度上限（"REC_" / "EVT_"）*/
#define PLAYBACK_PREFIX_MAX         (8u)

/* ================================================================
 * 2. 类型定义
 * ================================================================ */

/** 回放实例句柄（索引持有者；不透明，完整定义在 playback.c）*/
typedef struct playback_t playback_t;

/**
 * 回放会话句柄（一次播放；不透明）。
 *
 * ★★ 为什么实例与会话是【两个类型】而不是同一个：
 *    实例持有索引（只读、可多会话共享），会话持有打开的文件与
 *    输出缓冲（可变、一次只能播一路）。
 *    若合成一个类型，就会出现“两个会话共享同一份打开的文件状态”
 *    这种必然出错的事情 —— 而这个错误在类型层面就该被拦住。
 *    （我第一版写法里用了 (playback_t *) 强转来省一个类型 ——
 *      那正是把编译器的检查能力丢掉了。）*/
typedef struct playback_session_t playback_session_t;

/**
 * 索引项类别（供上层的不同呈现：时间轴颜色、回放优先级等）
 *
 * ★★ 注意：这个是【单值】枚举（描述"这一段是什么"），
 *    不是位掩码。检索时的位掩码见 PLAYBACK_INCLUDE_* 。
 *
 * ★ 为什么要把两者分开（这是踩出来的）：
 *    我第一版让 create 的 u32_include_kind 直接位或本枚举，即
 *    `NORMAL | EVENT`。但 NORMAL = 0 —— 位或的结果是 0|1 = 1，
 *    而实现内部用 bit1/bit2 判类别（0|1 只命中了 normal），
 *    于是"要常录+事件"被静默理解成"只要常录"，
 *    事件录像（EVT_）在索引里凭空消失。
 *    用 0 做位掩码成员是根本性的错 —— 它永远无法被 & 命中。
 *    所以显式引入独立的一套 1-bit 掩码常量。
 */
typedef enum
{
    PLAYBACK_KIND_NORMAL = 0,   /**< 常录 REC_（单值）*/
    PLAYBACK_KIND_EVENT  = 1    /**< 事件 EVT_（单值）*/
} playback_seg_kind_t;

/**
 * 检索掩码（供 playback_create 的 u32_include_kind 用）。
 *
 * ★ 必须是互不相交的 1 bit，才能用位或表达"都要"：
 *       PLAYBACK_INCLUDE_NORMAL | PLAYBACK_INCLUDE_EVENT  → 两者都要
 *   ★ 便捷别名 PLAYBACK_INCLUDE_ALL = 3 可直接用。
 */
#define PLAYBACK_INCLUDE_NORMAL     (1u)    /**< 纳入常录 */
#define PLAYBACK_INCLUDE_EVENT      (2u)    /**< 纳入事件 */
#define PLAYBACK_INCLUDE_ALL        (3u)    /**< 两者都要 */

/**
 * @brief   一段录像的元信息（供上层画时间轴 / 列录像）
 * @note    ★ 这是【只读快照】：playback_list_segments 把内部索引
 *            拷出来给调用方，调用方不需要也不应该持有内部指针。
 */
typedef struct
{
    char     str_file[PLAYBACK_PATH_MAX];   /**< 完整路径 */
    uint64_t u64_start_us;                  /**< 起始绝对时间（Unix 微秒）*/
    /** 时长（微秒）。
     *  ★ 打开文件后由【实测】回填；尚未打开过的段此值为 0。
     *    上层若需要精确时长，应先调用 playback_probe()。*/
    uint64_t u64_dur_us;
    uint8_t  u8_kind;                       /**< playback_seg_kind_t */
} playback_seg_info_t;

/**
 * @brief   读出的帧
 * @note    ★ pu8_data 指向会话【内部】缓冲，只在下一次 read/seek
 *            之前有效。调用方要留存必须自己拷贝 ——
 *            这是刻意的：回放帧本来就是"立刻发走"的语义，
 *            给调用方自己分配/释放只会多一次拷贝和一类泄漏来源。
 */
typedef struct
{
    const uint8_t *pu8_data;    /**< H.264/H.265 Annex-B（关键帧含 SPS/PPS）*/
    uint32_t       u32_len;     /**< 帧长度 */
    int32_t        s32_is_key;  /**< 1 = 含 IDR（调用方应重置解码器）*/
    uint64_t       u64_abs_us;  /**< 绝对时间戳（Unix 微秒），跨段连续 */
} playback_frame_t;

/* 会话句柄的别名（旧接口习惯用 cam_playback_t，保留兼容可读性）*/
typedef playback_session_t playback_session_handle_t;

/**
 * @brief   索引统计（供上层展示"有多少可回放内容"）
 */
typedef struct
{
    uint32_t u32_total;         /**< 索引到的段总数 */
    uint32_t u32_normal;        /**< 其中常录段数 */
    uint32_t u32_event;         /**< 其中事件段数 */
    uint64_t u64_first_us;      /**< 最早段起始时间；0 = 无录像 */
    uint64_t u64_last_us;       /**< 最新段起始时间；0 = 无录像 */
    uint64_t u64_total_dur_us;  /**< 已实测段的总时长（未探测的段不计）*/
    uint32_t u32_probed;        /**< 已实测时长的段数 */
} playback_stats_t;

/* ================================================================
 * 3. 生命周期
 * ================================================================ */

/**
 * @brief   创建回放实例：扫目录、解析文件名、按时间排序建索引
 * @param   str_dir    录像目录（须存在；不存在则索引为空，不算失败）
 * @param   u32_include_kind  纳入哪些类别：位或
 *                            （1 = 常录, 2 = 事件, 3 = 都要）
 * @return  成功: 句柄（须由 playback_destroy 释放）; 失败: NULL
 * @note    阻塞（要 readdir + stat 整个目录）。
 *
 *          ★ 为什么"目录不存在"不返回 NULL：
 *            产品刚上电、SD 卡还没挂载时目录就是不存在。
 *            此时让上层拿到一个"空索引但可用"的实例，
 *            比让它处理 NULL 更简单 —— 空索引下所有查询
 *            自然返回"无录像"，行为无害。
 *
 *          ★ 为什么用位或而不是 enum：
 *            将来可能加"标记段"（手动打点录像）、"AI 段"等类别，
 *            位或不用改已有枚举值的含义。
 */
playback_t *playback_create(const char *str_dir, uint32_t u32_include_kind);

/**
 * @brief   重新扫描目录刷新索引（运行中新增录像后调用）
 * @return  0: 成功; -1: 参数错误
 * @note    ★ 不销毁已有会话 —— 但正在回放的会话可能因索引变化
 *            而"续到别的段"，所以建议在无回放会话时调用。
 *          ★ 已实测过的段时长会保留（按文件名匹配），
 *            不会因为重扫而丢失精度。
 */
int32_t playback_rescan(playback_t *pst_pb);

/**
 * @brief   销毁实例
 * @param   pst_pb  句柄，可为 NULL（此时直接返回）
 * @note    ★ 前置条件：所有由本实例 open 出来的会话已关闭。
 */
void playback_destroy(playback_t *pst_pb);

/* ================================================================
 * 4. 索引查询
 * ================================================================ */

/**
 * @brief   取索引统计
 * @return  0: 成功; -1: 参数错误
 */
int32_t playback_get_stats(const playback_t *pst_pb, playback_stats_t *pst_out);

/**
 * @brief   列出索引到的段（供上层画时间轴）
 * @param   pst_out    输出数组
 * @param   u32_cap    数组容量
 * @return  >=0: 实际写入的段数（可能小于索引总数，说明 cap 不够）;
 *          -1:  参数错误
 * @note    ★ 返回写入数而不是总数，是为了让调用方知道"我给够了没"。
 *            想知道总数用 playback_get_stats。
 */
int32_t playback_list_segments(const playback_t *pst_pb,
                               playback_seg_info_t *pst_out, uint32_t u32_cap);

/**
 * @brief   探测某段的真实时长（读文件头，不读完整数据）
 * @param   u32_index  段下标（来自 list_segments 的顺序）
 * @param   pu64_dur_us 输出：时长（微秒）
 * @return  0: 成功; -1: 参数错误; -2: 打开文件失败
 * @note    ★ 为什么要单独提供：段时长只有打开文件才知道，
 *            而"画时间轴"不该把所有录像文件都打开一遍
 *            （几百个文件 × open+解析头 = 明显卡顿）。
 *            所以设计成"按需探测 + 结果缓存进索引"：
 *            时间轴可以先用不精确的估算画，用户点选某段时再探测。
 *          ★ 探测过的结果会写入索引，重复调用不再读文件。
 */
int32_t playback_probe(playback_t *pst_pb, uint32_t u32_index,
                       uint64_t *pu64_dur_us);

/**
 * @brief   查询某绝对时刻是否有录像
 * @param   u64_us  绝对时间（Unix 微秒）
 * @return  1: 有; 0: 无
 * @note    ★ 段时长未知时按"起点起的宽限期"判断（见实现注释），
 *            宁可误判为"有"也不要让用户点了却播不出来。
 */
int32_t playback_has(const playback_t *pst_pb, uint64_t u64_us);

/* ================================================================
 * 5. 回放会话
 * ================================================================ */

/**
 * @brief   开始回放：定位到包含 t_start 的段，停在该时刻前后的关键帧
 * @param   pst_pb    实例
 * @param   u64_start_us  目标绝对时间（Unix 微秒）
 * @return  成功: 会话句柄（须由 playback_close 释放）; 失败: NULL
 *
 *          ★ 定位到【前一个关键帧】而不是精确时刻：
 *            H.264 的 P 帧依赖前面的参考帧，从任意时刻开始解码
 *            会花屏。所以定位点会往前退到 IDR ——
 *            这是所有播放器的标准做法，代价是开始位置略有偏差
 *            （最多一个 GOP，本项目 1 秒）。
 *
 *          ★ 目标时刻落在段的空档（如两段之间的 0.2 秒缝隙）时，
 *            会选择【之后最近】的段，而不是失败 ——
 *            用户拖进度条拖到空档时，"往后播一点"比"直接报错"合理。
 */
playback_session_t *playback_open(playback_t *pst_pb, uint64_t u64_start_us);

/**
 * @brief   读下一帧
 * @param   pst_session  会话
 * @param   pst_frame    输出帧
 * @return  0:  读到一帧
 *          1:  所有录像播完（无可续段）
 *          -1:  参数错误或读失败
 * @note    ★ 内部自动续段：一段读到 EOF 时立刻打开下一段继续，
 *            调用方看不到"段边界"，拿到的 abs_us 天然连续。
 *
 *          ★★ 续段失败的语义是"播完"（返回 1）而不是"错误"（-1）：
 *             录像文件损坏/被删时，继续往后播下一段仍可能成功，
 *             但若失败就返回错误会让客户端认为"服务器坏了"。
 *             返回 1 让客户端正常结束播放，体验更好。
 */
int32_t playback_read(playback_session_t *pst_session,
                      playback_frame_t *pst_frame);

/**
 * @brief   跳转到新绝对时间（可跨文件）
 * @return  0: 成功; -1: 参数错误或该时刻无录像
 * @note    阻塞。
 */
int32_t playback_seek(playback_session_t *pst_session, uint64_t u64_seek_us);

/**
 * @brief   关闭会话
 * @param   pst_session  会话，可为 NULL
 */
void playback_close(playback_session_t *pst_session);

#ifdef __cplusplus
}
#endif

#endif /* PLAYBACK_H_ */
