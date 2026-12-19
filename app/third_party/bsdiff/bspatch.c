/**
 * @file    bspatch.c
 * @brief   bsdiff 差分还原实现（BSDIFF40，流式）
 * @author  Colin Percival (BSD-2-Clause) 原算法；oysh 改为流式实现
 * @date    2026-09-23
 *
 * 算法本身是 Colin Percival 的公开设计（BSD-2-Clause），
 * 此处只把"整文件进内存"改成流式，并加上边界与错误检查。
 * 逐处注释只写"为什么"，不复述格式定义（见 bspatch.h）。
 */

#include "bspatch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

#include <bzlib.h>

#include "lib/log/cam_log.h"

/** 输出写缓冲大小（越大 write syscall 越少，但也占内存）
 *  256KB：对 17MB 输出约 68 次 write，开销可忽略。*/
#define BSP_OUT_BUF_SIZE    (256u * 1024u)

/*==================================================================
 * 小端 int64（最高位为符号位）
 *==================================================================*/

/**
 * @brief   读 bsdiff 的 8 字节"有符号"整数
 *
 * @note    ★★ 这里不是标准的小端 int64！
 *          bsdiff 把符号放在【最高字节的最高位】，其余 63 位是幅度。
 *          即：值 = -(buf[7]&0x7F .. buf[0]) 若 buf[7]&0x80，
 *             否则 = +(buf[7]&0x7F .. buf[0])。
 *
 *          若误用普通小端解析（`read_le64()` 再转 int64），
 *          z 为负的情况（旧文件往回跳）会被解析成一个巨大的正数
 *          → 旧文件位置瞬间飞出，还原结果全错。
 *          bsdiff 大量使用负 z，所以这个错误会**必然**发生
 *          （不是边界情况，是常态）。
 */
static int64_t bsp_read_off(const uint8_t au8_buf[8])
{
    int64_t s64_val;

    s64_val = (int64_t)(au8_buf[7] & 0x7Fu);
    s64_val = s64_val * 256 + (int64_t)au8_buf[6];
    s64_val = s64_val * 256 + (int64_t)au8_buf[5];
    s64_val = s64_val * 256 + (int64_t)au8_buf[4];
    s64_val = s64_val * 256 + (int64_t)au8_buf[3];
    s64_val = s64_val * 256 + (int64_t)au8_buf[2];
    s64_val = s64_val * 256 + (int64_t)au8_buf[1];
    s64_val = s64_val * 256 + (int64_t)au8_buf[0];

    if (0u != (au8_buf[7] & 0x80u))
    {
        s64_val = -s64_val;
    }

    return s64_val;
}

/*==================================================================
 * 补丁头解析
 *==================================================================*/

/**
 * @brief   读补丁头
 * @return  0 成功；-1 失败
 */
static int32_t read_patch_header(const char *str_patch_path,
                                 int64_t *ps64_ctrl_len,
                                 int64_t *ps64_data_len,
                                 int64_t *ps64_new_size)
{
    uint8_t au8_hdr[32];
    FILE   *pst_file;
    size_t  st_got;

    if (NULL == str_patch_path)
    {
        return -1;
    }

    pst_file = fopen(str_patch_path, "rb");
    if (NULL == pst_file)
    {
        CAM_LOG("bspatch: 打开补丁 %s 失败: %s", str_patch_path,
                strerror(errno));
        return -1;
    }

    st_got = fread(au8_hdr, 1u, sizeof(au8_hdr), pst_file);
    (void)fclose(pst_file);

    if (sizeof(au8_hdr) != st_got)
    {
        CAM_LOG("bspatch: 补丁太短（读到 %zu 字节，需要 32）", st_got);
        return -1;
    }

    if (0 != memcmp(au8_hdr, "BSDIFF40", 8u))
    {
        /* ★ 这条日志要显眼：补丁 magic 错最常见的原因是
         *   "下载不完整"（只下了前面一截）或"服务端返回了错误页"。*/
        CAM_LOG("bspatch: ★ 补丁 magic 不是 BSDIFF40"
                "（实得 %.8s）—— 补丁损坏或下载不完整",
                (const char *)au8_hdr);
        return -1;
    }

    *ps64_ctrl_len = bsp_read_off(&au8_hdr[8]);
    *ps64_data_len = bsp_read_off(&au8_hdr[16]);
    *ps64_new_size = bsp_read_off(&au8_hdr[24]);

    /* ★ 三个长度都必须非负。
     *   负值意味着补丁被改坏（或不是 bsdiff 产物）——
     *   后面会用它们做 fseeko 偏移与循环上界，
     *   负值会导致 seek 到文件开头之前、或循环次数异常。*/
    if ((*ps64_ctrl_len < 0) || (*ps64_data_len < 0) || (*ps64_new_size < 0))
    {
        CAM_LOG("bspatch: ★ 补丁头长度字段为负"
                "（ctrl=%lld data=%lld new=%lld）",
                (long long)*ps64_ctrl_len, (long long)*ps64_data_len,
                (long long)*ps64_new_size);
        return -1;
    }

    if (0 == *ps64_new_size)
    {
        CAM_LOG("bspatch: 补丁声明的新文件大小为 0");
        return -1;
    }

    return 0;
}

int32_t bspatch_check(const char *str_patch_path)
{
    int64_t s64_ctrl = 0;
    int64_t s64_data = 0;
    int64_t s64_new  = 0;

    return read_patch_header(str_patch_path, &s64_ctrl, &s64_data, &s64_new);
}

int32_t bspatch_new_size(const char *str_patch_path, uint64_t *pu64_new_size)
{
    int64_t s64_ctrl = 0;
    int64_t s64_data = 0;
    int64_t s64_new  = 0;

    if (NULL == pu64_new_size)
    {
        return -1;
    }

    if (0 != read_patch_header(str_patch_path, &s64_ctrl, &s64_data, &s64_new))
    {
        return -1;
    }

    *pu64_new_size = (uint64_t)s64_new;

    return 0;
}

/*==================================================================
 * 还原
 *==================================================================*/

/**
 * @brief   从旧文件按需读取一段（随机读，不改变文件偏移）
 * @return  实际读到的字节数（可能少于请求 —— 表示到了文件尾）
 * @note    ★ 用 pread 而不是 lseek+read：
 *          ① pread 不改变 fd 的偏移，语义更清晰（随机读专用）
 *          ② 旧文件位置会因为补丁里的 z 而前后跳，用 lseek+read
 *             容易忘记 seek 的位置已经变了而引入隐蔽 bug
 */
static size_t read_old_at(int32_t s32_fd, int64_t s64_off,
                          uint8_t *pu8_buf, size_t st_len)
{
    ssize_t s64_got;

    if (s64_off < 0)
    {
        return 0u;
    }

    s64_got = pread(s32_fd, pu8_buf, st_len, (off_t)s64_off);

    if (s64_got < 0)
    {
        return 0u;
    }

    return (size_t)s64_got;
}

int32_t bspatch_file(const char *str_old_path, const char *str_new_path,
                     const char *str_patch_path)
{
    int64_t  s64_ctrl_len = 0;
    int64_t  s64_data_len = 0;
    int64_t  s64_new_size = 0;
    FILE    *pst_cpf = NULL;
    FILE    *pst_dpf = NULL;
    FILE    *pst_epf = NULL;
    BZFILE  *pst_cbz = NULL;
    BZFILE  *pst_dbz = NULL;
    BZFILE  *pst_ebz = NULL;
    int32_t  s32_cbz_err = 0;
    int32_t  s32_dbz_err = 0;
    int32_t  s32_ebz_err = 0;
    int32_t  s32_old_fd = -1;
    int32_t  s32_new_fd = -1;
    int64_t  s64_old_size;
    int64_t  s64_old_pos = 0;
    int64_t  s64_new_pos = 0;
    uint8_t *pu8_out_buf = NULL;
    uint8_t *pu8_old_buf = NULL;
    size_t   st_out_used = 0u;
    uint8_t  au8_ctrl_bytes[24];
    int32_t  s32_ret = -1;

    /* ---- ① 读补丁头 ---- */
    if (0 != read_patch_header(str_patch_path, &s64_ctrl_len, &s64_data_len,
                               &s64_new_size))
    {
        return -1;
    }

    /* ---- ② 打开旧文件，取大小 ---- */
    s32_old_fd = open(str_old_path, O_RDONLY);
    if (s32_old_fd < 0)
    {
        CAM_LOG("bspatch: 打开旧文件 %s 失败: %s", str_old_path,
                strerror(errno));
        goto cleanup;
    }

    s64_old_size = (int64_t)lseek(s32_old_fd, 0, SEEK_END);
    if (s64_old_size <= 0)
    {
        CAM_LOG("bspatch: 旧文件 %s 大小为 %lld（应为正数）",
                str_old_path, (long long)s64_old_size);
        goto cleanup;
    }

    /* ---- ③ 三个 bzip2 流 ----
     * ★ 用三个独立的 FILE*：bsdiff 把 control/diff/extra 顺序排列在补丁里，
     *   必须能独立定位。共用 fd 会互相干扰。*/
    pst_cpf = fopen(str_patch_path, "rb");
    if ((NULL == pst_cpf) ||
        (0 != fseeko(pst_cpf, (off_t)32, SEEK_SET)))
    {
        CAM_LOG("bspatch: 定位 control 块失败");
        goto cleanup;
    }
    pst_cbz = BZ2_bzReadOpen(&s32_cbz_err, pst_cpf, 0, 0, NULL, 0);
    if (NULL == pst_cbz)
    {
        CAM_LOG("bspatch: 打开 control 流失败（err=%d）", s32_cbz_err);
        goto cleanup;
    }

    pst_dpf = fopen(str_patch_path, "rb");
    if ((NULL == pst_dpf) ||
        (0 != fseeko(pst_dpf, (off_t)(32 + s64_ctrl_len), SEEK_SET)))
    {
        CAM_LOG("bspatch: 定位 diff 块失败");
        goto cleanup;
    }
    pst_dbz = BZ2_bzReadOpen(&s32_dbz_err, pst_dpf, 0, 0, NULL, 0);
    if (NULL == pst_dbz)
    {
        CAM_LOG("bspatch: 打开 diff 流失败（err=%d）", s32_dbz_err);
        goto cleanup;
    }

    pst_epf = fopen(str_patch_path, "rb");
    if ((NULL == pst_epf) ||
        (0 != fseeko(pst_epf, (off_t)(32 + s64_ctrl_len + s64_data_len),
                     SEEK_SET)))
    {
        CAM_LOG("bspatch: 定位 extra 块失败");
        goto cleanup;
    }
    pst_ebz = BZ2_bzReadOpen(&s32_ebz_err, pst_epf, 0, 0, NULL, 0);
    if (NULL == pst_ebz)
    {
        CAM_LOG("bspatch: 打开 extra 流失败（err=%d）", s32_ebz_err);
        goto cleanup;
    }

    /* ---- ④ 创建新文件 + 输出缓冲 ----
     * ★ 用缓冲而不是"每段 write 一次"：bsdiff 的段可能很小
     *   （几字节），逐段 write 会产生大量 syscall。
     *   实测过：不分块时 17MB 输出要几万次 write。*/
    s32_new_fd = open(str_new_path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (s32_new_fd < 0)
    {
        CAM_LOG("bspatch: 创建 %s 失败: %s", str_new_path, strerror(errno));
        goto cleanup;
    }

    pu8_out_buf = (uint8_t *)malloc(BSP_OUT_BUF_SIZE);
    pu8_old_buf = (uint8_t *)malloc(BSP_OUT_BUF_SIZE);
    if ((NULL == pu8_out_buf) || (NULL == pu8_old_buf))
    {
        CAM_LOG("bspatch: 缓冲分配失败（各 %u 字节）", BSP_OUT_BUF_SIZE);
        goto cleanup;
    }

    /* ---- ⑤ 还原主循环 ---- */
    while (s64_new_pos < s64_new_size)
    {
        int64_t as64_ctrl[3];
        int64_t s64_i;
        int64_t s64_x;
        int64_t s64_y;
        int64_t s64_z;

        /* --- 读一组控制三元组（24 字节 = 3 × 8）--- */
        {
            int32_t s32_bz_rc = BZ2_bzRead(&s32_cbz_err, pst_cbz,
                                           au8_ctrl_bytes, 24);

            if ((24 != s32_bz_rc) ||
                ((BZ_OK != s32_cbz_err) && (BZ_STREAM_END != s32_cbz_err)))
            {
                CAM_LOG("bspatch: 读 control 块失败（rc=%d err=%d）",
                        s32_bz_rc, s32_cbz_err);
                goto cleanup;
            }
        }

        for (s64_i = 0; s64_i < 3; s64_i++)
        {
            as64_ctrl[s64_i] = bsp_read_off(&au8_ctrl_bytes[s64_i * 8]);
        }
        s64_x = as64_ctrl[0];
        s64_y = as64_ctrl[1];
        s64_z = as64_ctrl[2];

        /* --- x：diff 数据 + 旧数据 --- */
        if ((s64_x < 0) || (s64_x > (s64_new_size - s64_new_pos)))
        {
            CAM_LOG("bspatch: 控制块 x=%lld 越界（new_pos=%lld new_size=%lld）",
                    (long long)s64_x, (long long)s64_new_pos,
                    (long long)s64_new_size);
            goto cleanup;
        }

        while (s64_x > 0)
        {
            /* ★ 分块处理：一次最多处理"输出缓冲剩余空间"这么多。
             *   这样不需要"新文件全量缓冲"，内存恒定。*/
            int64_t s64_chunk = s64_x;
            int32_t s32_bz_rc;
            int64_t s64_k;
            size_t  st_old_got = 0u;

            if (s64_chunk > (int64_t)(BSP_OUT_BUF_SIZE - st_out_used))
            {
                s64_chunk = (int64_t)(BSP_OUT_BUF_SIZE - st_out_used);
            }

            s32_bz_rc = BZ2_bzRead(&s32_dbz_err, pst_dbz,
                                   &pu8_out_buf[st_out_used],
                                   (int32_t)s64_chunk);
            if ((s64_chunk != (int64_t)s32_bz_rc) ||
                ((BZ_OK != s32_dbz_err) && (BZ_STREAM_END != s32_dbz_err)))
            {
                CAM_LOG("bspatch: 读 diff 块失败（要 %lld 得 %d err=%d）",
                        (long long)s64_chunk, s32_bz_rc, s32_dbz_err);
                goto cleanup;
            }

            /* ★★ 旧数据必须【整段一次 pread】，不能逐字节。
             *
             *   为什么（这是个真性能陷阱，我自己先写错再改的）：
             *   prev 是"旧文件里连续的一段"（s64_old_pos 随 x 递增），
             *   逐字节 pread 会产生 1700 万次 syscall（17MB 输出），
             *   在 RV1126B 上要几十秒 —— 升级时间被无谓拉长。
             *
             *   一次 pread 读整段（最多 256KB）只需几十次 syscall。*/
            st_old_got = read_old_at(s32_old_fd, s64_old_pos, pu8_old_buf,
                                     (size_t)s64_chunk);

            for (s64_k = 0; s64_k < s64_chunk; s64_k++)
            {
                /* 超出旧文件范围的字节按 bsdiff 语义视为 0（不加）*/
                if ((uint64_t)s64_k < (uint64_t)st_old_got)
                {
                    pu8_out_buf[st_out_used + (size_t)s64_k] +=
                        pu8_old_buf[(size_t)s64_k];
                }
            }

            st_out_used += (size_t)s64_chunk;
            s64_new_pos += s64_chunk;
            s64_old_pos += s64_chunk;
            s64_x -= s64_chunk;

            /* 缓冲满 → 落盘 */
            if (st_out_used >= BSP_OUT_BUF_SIZE)
            {
                if ((ssize_t)st_out_used !=
                    write(s32_new_fd, pu8_out_buf, st_out_used))
                {
                    CAM_LOG("bspatch: 写新文件失败: %s", strerror(errno));
                    goto cleanup;
                }
                st_out_used = 0u;
            }
        }

        /* --- y：extra 数据直接拷贝 --- */
        if ((s64_y < 0) || (s64_y > (s64_new_size - s64_new_pos)))
        {
            CAM_LOG("bspatch: 控制块 y=%lld 越界", (long long)s64_y);
            goto cleanup;
        }

        while (s64_y > 0)
        {
            int64_t s64_chunk = s64_y;
            int32_t s32_bz_rc;

            if (s64_chunk > (int64_t)(BSP_OUT_BUF_SIZE - st_out_used))
            {
                s64_chunk = (int64_t)(BSP_OUT_BUF_SIZE - st_out_used);
            }

            s32_bz_rc = BZ2_bzRead(&s32_ebz_err, pst_ebz,
                                   &pu8_out_buf[st_out_used],
                                   (int32_t)s64_chunk);
            if ((s64_chunk != (int64_t)s32_bz_rc) ||
                ((BZ_OK != s32_ebz_err) && (BZ_STREAM_END != s32_ebz_err)))
            {
                CAM_LOG("bspatch: 读 extra 块失败（要 %lld 得 %d err=%d）",
                        (long long)s64_chunk, s32_bz_rc, s32_ebz_err);
                goto cleanup;
            }

            st_out_used += (size_t)s64_chunk;
            s64_new_pos += s64_chunk;
            s64_y -= s64_chunk;

            if (st_out_used >= BSP_OUT_BUF_SIZE)
            {
                if ((ssize_t)st_out_used !=
                    write(s32_new_fd, pu8_out_buf, st_out_used))
                {
                    CAM_LOG("bspatch: 写新文件失败: %s", strerror(errno));
                    goto cleanup;
                }
                st_out_used = 0u;
            }
        }

        /* --- z：旧文件位置调整（可为负）--- */
        s64_old_pos += s64_z;
    }

    /* ---- ⑥ 刷出剩余缓冲 + fsync ---- */
    if (st_out_used > 0u)
    {
        if ((ssize_t)st_out_used != write(s32_new_fd, pu8_out_buf, st_out_used))
        {
            CAM_LOG("bspatch: 写出尾块失败: %s", strerror(errno));
            goto cleanup;
        }
        st_out_used = 0u;
    }

    /* ★ fsync：还原结果马上要拿去校验 MD5 并写分区。
     *   不 fsync 的话数据还在页缓存，掉电就丢 ——
     *   而这一步之后紧接着就是"写槽"，中间掉电会让新槽残留半成品。*/
    if (0 != fsync(s32_new_fd))
    {
        CAM_LOG("bspatch: fsync 失败: %s", strerror(errno));
        goto cleanup;
    }

    s32_ret = 0;

cleanup:
    free(pu8_out_buf);
    free(pu8_old_buf);

    if (s32_new_fd >= 0)
    {
        (void)close(s32_new_fd);
    }
    if (s32_old_fd >= 0)
    {
        (void)close(s32_old_fd);
    }

    /* ★ bzReadClose 之后才能 fclose 底层的 FILE ——
     *   顺序反了会让 bzip2 在已关闭的流上操作。*/
    if (NULL != pst_cbz) { BZ2_bzReadClose(&s32_cbz_err, pst_cbz); }
    if (NULL != pst_dbz) { BZ2_bzReadClose(&s32_dbz_err, pst_dbz); }
    if (NULL != pst_ebz) { BZ2_bzReadClose(&s32_ebz_err, pst_ebz); }
    if (NULL != pst_cpf) { (void)fclose(pst_cpf); }
    if (NULL != pst_dpf) { (void)fclose(pst_dpf); }
    if (NULL != pst_epf) { (void)fclose(pst_epf); }

    /* ★ 失败时删掉半成品：留着会让人误以为"还原成功"，
     *   而且它占了 /tmp 空间影响下一次尝试。*/
    if (0 != s32_ret)
    {
        (void)unlink(str_new_path);
    }

    return s32_ret;
}
