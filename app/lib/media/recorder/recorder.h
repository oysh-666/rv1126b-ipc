/**
 * @file    recorder.h
 * @brief   常录模块：H.264/H.265 → MP4 循环录制（REC_ 前缀，24/7）
 * @author  oysh
 * @date    2026-09-23
 *
 * ================================================================
 * 与事件录像的分工
 * ================================================================
 *
 *   常录（本模块，REC_）  ：24/7 不断写，写满配额删最旧
 *   事件录像（event_rec，EVT_）：平时不写，移动触发才写
 *
 * 两者并存。配额回收由本模块统一负责（它能看到整个目录），
 * 且【先删 REC_ 后删 EVT_】—— 事件录像代表"发生过的事"，更值得保留。
 *
 * ================================================================
 * 四个关键设计决策（都是踩过坑换来的）
 * ================================================================
 *
 * ① fragmented MP4（frag_keyframe + default_base_moof）
 *    普通 MP4 的 moov 在文件末尾，中途断电/被杀 → 文件完全不可读。
 *    fragmented 模式每个关键帧写一个 moof+mdat 片段、自带索引，
 *    任何时刻中断，已写部分都能播放。
 *    ★ 绝不能用 empty_moov：那样文件头 moov 是空壳无 trak，
 *      中断后 ffprobe 报 "Invalid data" + "No start code"。
 *
 * ② PTS 必须平滑 = frame_count × (90000/fps)
 *    用采集时间戳会让 mp4 的 stts 表每帧一个 entry，
 *    时长累积偏差（旧项目实测 duration 偏大 7 倍）。
 *    固定帧率的源就该给固定间隔 —— 这是摄像头行业标准做法。
 *
 * ③ 关键帧判断必须扫 NAL，不能信编码器的 is_key
 *    MPP 的 KEY_OUTPUT_INTRA 在本 SDK 上恒为 0（实测 303 帧报 keys=0，
 *    而 ffprobe 扫同一码流得到 11 个 IDR）。
 *    判错的后果：fragmented 模式不落 fragment → 文件只有几十字节。
 *
 * ④ 切片用【帧计数】而非墙上时间
 *    旧项目实测采集 timestamp 每秒只涨 0.3s（非真实流逝时间），
 *    用它判断切片会切出时长错乱的段。
 */

#ifndef RECORDER_H_
#define RECORDER_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ================================================================
 * 1. 默认配置
 * ================================================================ */

/** 单段时长（秒）。4K@8Mbps ≈ 1MB/s，300s ≈ 300MB，远低于 vfat 4GB 单文件上限 */
#define RECORDER_SEG_SEC_DEFAULT        (300u)

/** 循环录制空间上限（字节）。超过则删最旧
 *
 *  ★ 为什么是 20GB（实测卡容量 58.2GB）：
 *    留出约 38GB 余量，好处有三：
 *      ① vfat 分区接近写满时性能与碎片显著变差（FAT 表膨胀、
 *         连续空间难找），尤其录像这种大文件连续写
 *      ② 用户可能往同一张卡里放别的东西，留空间避免互相挤占
 *      ③ 卡满时才触发的 ENOSPC 是"录像中断"级别的故障，
 *         配额远小于卡容量可以让循环覆盖**总是先于卡满发生**
 *
 *  ⚠️ 这个值与卡容量是【解耦】的：换成 8GB 卡时，配额 20GB 会
 *     大于卡容量 → enforce_quota 永远认为"未超限"→ 循环覆盖失效，
 *     一直写到卡满报 ENOSPC 才停。
 *     按容量百分比算需要 statvfs（属 storage 模块的职责，暂未做）。
 *     → 换小卡时必须显式传 `--record-max-mb`。
 */
#define RECORDER_MAX_BYTES_DEFAULT      (20ULL * 1024ULL * 1024ULL * 1024ULL)

/** 普通录像文件名前缀 */
#define RECORDER_PREFIX_NORMAL          "REC_"

/** 事件录像文件名前缀（配额回收时受保护，最后才删）*/
#define RECORDER_PREFIX_EVENT           "EVT_"

/** 单文件字节上限（vfat 硬限 4GB，留 1MB 余量）*/
#define RECORDER_MAX_FILE_BYTES         (4ULL * 1024ULL * 1024ULL * 1024ULL - \
                                         1024ULL * 1024ULL)

/** 路径字符串长度上限（含 '\0'）*/
#define RECORDER_PATH_MAX               (256)

/* ================================================================
 * 2. 配置
 * ================================================================ */

/** 常录实例句柄（不透明，完整定义在 recorder.c）*/
typedef struct recorder_t recorder_t;

/**
 * @brief   常录配置
 */
typedef struct
{
    /** 段文件名前缀，如 "REC_"（常录）/ "EVT_"（事件录像）。
     *
     * ★★ 为什么允许配置而不是写死：
     *    配额回收策略是【全局】的 —— 它扫目录、按前缀把文件分成
     *    "常录"与"事件"两类，先删常录、后删事件（事件代表"发生过的
     *    事"，更值得保留）。
     *    事件录像若不能写自己的前缀，就只能另写一套 muxer ——
     *    那是两套 NAL 扫描/PTS 平滑/掉电安全逻辑，两套 bug 面。
     *    所以这里开放前缀，让事件录像直接复用本模块的写入逻辑。
     *
     * ★ 长度上限 8（含 '\0'）：配额回收靠前缀比对，太长没意义。
     * ★ 空字符串视为用默认 "REC_"。*/
    char     str_prefix[8];

    /**
     * 录像目录。
     *  ★★ 调用方必须保证它【已存在且可写】—— 本模块【不会创建目录】。
     *     理由：根文件系统是只读 squashfs，mkdir 必然失败；
     *     而失败的真实原因往往是"SD 卡没挂载"。
     *     自己去 mkdir 只会掩盖问题、把错误推迟到写文件时。
     *     所以目录的挂载/建立是 init 脚本的职责，本模块只做检查。*/
    char     str_dir[RECORDER_PATH_MAX];

    uint32_t u32_width;         /**< 视频宽（写入 MP4 的 codecpar）*/
    uint32_t u32_height;        /**< 视频高 */
    uint32_t u32_fps;           /**< 帧率，决定 PTS 步长与切片帧数 */
    uint32_t u32_seg_sec;       /**< 单段时长（秒）；0 用默认 */
    uint64_t u64_max_bytes;     /**< 空间配额（字节）；0 用默认 */

    /** 0 = H.264, 1 = H.265。决定 codecpar 里的 codec_id */
    int32_t  s32_is_h265;
} recorder_config_t;

/**
 * @brief   录制统计
 */
typedef struct
{
    uint32_t u32_cur_frames;    /**< 当前段已写帧数 */
    uint64_t u64_total_frames;  /**< 累计写入帧数（跨段）*/
    uint64_t u64_total_bytes;   /**< 累计写入字节数 */
    uint64_t u64_segments;      /**< 已完成的段数 */
    uint64_t u64_quota_deleted; /**< 因配额删除的文件数 */
    uint32_t u32_seg_sec;       /**< 当前生效的段时长 */
    uint64_t u64_max_bytes;     /**< 当前生效的配额 */
    int32_t  s32_active;        /**< 1 = 正在录 */
} recorder_stats_t;

/* ================================================================
 * 3. 跨实例协调
 * ================================================================ */

/**
 * @brief   扫描 Annex-B 码流，判断是否含 IDR 关键帧
 * @param   pu8_data    帧数据（Annex-B），不可为 NULL
 * @param   u32_size    字节数
 * @param   s32_is_h265 0 = H.264（IDR = type 5）; 1 = H.265（IDR = 19/20）
 * @return  1 = 含 IDR; 0 = 不含或参数错
 * @note    ★★ 为什么把它导出（本模块内部也要用）：
 *            MPP 的 KEY_OUTPUT_INTRA 在本 SDK 上【恒为 0】——
 *            实测 303 帧码流报 keys=0，而 ffprobe 扫同一份数据
 *            得到 11 个 IDR。
 *            任何需要判断关键帧的模块（事件录像要给预录缓冲打
 *            key 标记，否则 dump 找不到 IDR 起点 → fragmented MP4
 *            不落 fragment → 文件只有 28 字节）都必须用这个函数，
 *            【绝不能】自己再写一份 —— 两份实现必然有一份会漏掉
 *            "SPS+PPS+IDR 三个 NAL 连排"或"3/4 字节起始码混排"这类细节。
 */
int32_t recorder_probe_keyframe(const uint8_t *pu8_data, uint32_t u32_size,
                                int32_t s32_is_h265);

/**
 * @brief   查询某个路径是否正被某个实例写入
 * @param   str_path  完整路径
 * @return  1 = 正在写入（任何实例）; 0 = 否
 * @note    ★★ 为什么需要这个：配额回收要删最旧文件，但
 *            unlink 一个【已打开】的文件不会失败 —— fd 依然有效，
 *            数据写进一个"已无目录项"的 inode，文件一关闭就彻底
 *            消失。表现出来就是【录像静默丢失、零报错】。
 *
 *          ★ 本模块内部已在 seg_open/seg_close 时【自动】登记与注销，
 *            且 enforce_quota 会自动跳过 —— 所以调用方通常不需要
 *            调用本函数。它暴露出来是为了：
 *              · 让上层能自检（如事件录像想知道自己是否被保护）
 *              · 单测里验证保护机制真的生效
 *
 *          ★ 保护是【进程级、跨实例】的：常录实例的配额回收
 *            会跳过事件实例正在写的 EVT_ 文件，反之亦然。
 *            这正是两个实例共用同一目录时不互相破坏的关键。
 */
int32_t recorder_is_path_active(const char *str_path);

/* ================================================================
 * 3. 生命周期
 * ================================================================ */

/**
 * @brief   创建常录实例
 * @param   pst_config  配置，不可为 NULL
 * @return  成功: 句柄（须由 recorder_destroy 释放）; 失败: NULL
 * @note    非阻塞。只保存配置，不碰文件系统 —— 目录检查与首段在 start 里做。
 */
recorder_t *recorder_create(const recorder_config_t *pst_config);

/**
 * @brief   销毁实例（若在录则先收尾关闭）
 * @param   pst_recorder  句柄，可为 NULL
 */
void recorder_destroy(recorder_t *pst_recorder);

/**
 * @brief   开始录像（检查目录、清配额、开首段）
 * @return  0: 成功（已在录时也返回 0，幂等）; -1: 参数错误; -2: 目录不可用或打开输出文件失败
 * @note    阻塞（扫配额、打开文件）。
 *          ★ 目录不可写时明确失败，而不是静默不录 ——
 *            后者会让"录像功能坏了"在很久之后才被发现。
 */
int32_t recorder_start(recorder_t *pst_recorder);

/**
 * @brief   停止录像（关闭当前段，写 trailer）
 * @return  0: 成功; -1: 参数错误
 * @note    阻塞。★ 必须调用，否则最后一个段没有 trailer/fragment 索引。
 */
int32_t recorder_stop(recorder_t *pst_recorder);

/* ================================================================
 * 4. 喂数据
 * ================================================================ */

/**
 * @brief   送入一帧码流（Annex-B）
 * @param   pst_recorder  句柄，不可为 NULL
 * @param   pu8_data      帧数据，不可为 NULL
 * @param   u32_size      字节数，须 > 0
 * @param   s32_is_key    外部关键帧标志（仅供参考，内部会扫 NAL 确认）
 * @return  0:  成功
 *          -1:  参数错误或未开始录像
 *          -2:  写文件失败（磁盘满/被拔出），调用方应考虑停止录像
 * @note    ★ 非阻塞（除切片时会短暂阻塞：关闭旧段+开新段）。
 *          ★ 线程安全（内部有锁）—— 录像消费者线程与查询线程会并发。
 *          ★ 内部会按帧数自动切片，无需调用方关心。
 */
int32_t recorder_feed(recorder_t *pst_recorder, const uint8_t *pu8_data,
                      uint32_t u32_size, int32_t s32_is_key);

/**
 * @brief   强制切换新段
 * @return  0: 成功; -1: 未在录像; -2: 新段打开失败
 * @note    用途：OTA 升级前落盘、或调试时快速验证切片逻辑。
 */
int32_t recorder_rotate(recorder_t *pst_recorder);

/* ================================================================
 * 5. 查询
 * ================================================================ */

/**
 * @brief   是否正在录制
 * @return  1 = 录制中; 0 = 未录
 */
int32_t recorder_is_active(const recorder_t *pst_recorder);

/**
 * @brief   读取统计
 * @return  0: 成功; -1: 参数错误
 */
int32_t recorder_get_stats(const recorder_t *pst_recorder,
                           recorder_stats_t *pst_out);

#ifdef __cplusplus
}
#endif

#endif /* RECORDER_H_ */
