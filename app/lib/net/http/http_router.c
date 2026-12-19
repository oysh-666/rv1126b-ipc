/**
 * @file    http_router.c
 * @brief   HTTP 路由表（实现）
 * @author  oysh
 * @date    2026-11-01
 *
 * 设计理由（为什么用 :param 而不是正则、为什么不需要自动重排）见 http_router.h。
 */

#include "lib/net/http/http_router.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================ 内部类型 ============================ */

/**
 * 一段路径。
 * 预先把模式切成段，避免每次匹配都重新扫描模式串。
 */
typedef struct
{
    const char *psz_begin;      /**< 指向模式串内部（模式串常驻，不复制）*/
    uint32_t    u32_len;
    int32_t     b_is_param;     /**< 1 = 这一段是 ":name" */
} http_seg_t;

#define HTTP_MAX_SEGS   (8u)

typedef struct
{
    int32_t        s32_used;
    char           sz_method[HTTP_REQ_METHOD_MAX];
    const char    *psz_pattern;     /**< 拥有（strdup 的副本）*/
    http_seg_t     ast_seg[HTTP_MAX_SEGS];
    uint32_t       u32_seg_count;
    int32_t        b_trailing_slash;/**< 模式是否以 '/' 结尾 */
    http_handler_fn fn_handle;
    void          *p_user;
} http_route_t;

struct http_router_t
{
    http_route_t *past_routes;
    uint32_t      u32_max;
    uint32_t      u32_count;
    uint32_t      u32_used;
};

/* ============================ 内部工具 ============================ */

static void to_upper(char *psz_str)
{
    while ('\0' != *psz_str)
    {
        if ((*psz_str >= 'a') && (*psz_str <= 'z'))
        {
            *psz_str = (char)(*psz_str - 'a' + 'A');
        }
        psz_str++;
    }
}

/**
 * @brief   把模式串切段（就地记录偏移，不复制）
 * @return  0: 成功; -1: 段数过多
 *
 * "/api/candidate/:sid" → 3 段：
 *     "api"  "candidate"  ":sid"
 *
 * ★ 前导 '/' 被跳过；末尾 '/' 单独记一个标志（"/a/" 与 "/a" 不应等价）
 */
static int32_t split_pattern(const char *psz_pattern, http_seg_t *past_seg,
                             uint32_t u32_max, uint32_t *pu32_count,
                             int32_t *pb_trailing_slash)
{
    const char *p_scan = psz_pattern;
    uint32_t    u32_n  = 0u;

    *pu32_count        = 0u;
    *pb_trailing_slash = 0;

    if ('/' != *p_scan)
    {
        return -1;      /* 模式必须以 '/' 开头 */
    }

    p_scan++;           /* 跳过前导 '/' */

    while ('\0' != *p_scan)
    {
        const char *p_slash = strchr(p_scan, '/');
        uint32_t    u32_len;

        if (NULL == p_slash)
        {
            u32_len = (uint32_t)strlen(p_scan);
        }
        else
        {
            u32_len = (uint32_t)(p_slash - p_scan);
        }

        if (0u == u32_len)
        {
            /* 连续的 '/' 或末尾 '/' */
            if (NULL != p_slash)
            {
                *pb_trailing_slash = ('\0' == p_slash[1]) ? 1 : 0;
                p_scan = p_slash + 1;
                continue;
            }
            break;
        }

        if (u32_n >= u32_max)
        {
            return -1;
        }

        past_seg[u32_n].psz_begin = p_scan;
        past_seg[u32_n].u32_len   = u32_len;
        past_seg[u32_n].b_is_param = (':' == p_scan[0]) ? 1 : 0;
        u32_n++;

        if (NULL == p_slash)
        {
            break;
        }

        p_scan = p_slash + 1;

        if ('\0' == *p_scan)
        {
            *pb_trailing_slash = 1;
        }
    }

    *pu32_count = u32_n;

    return 0;
}

/**
 * @brief   取路径的第 u32_index 段（就地，不复制）
 * @return  1 = 有此段; 0 = 没有（路径段数不足）
 */
static int32_t path_segment(const char *psz_path, uint32_t u32_index,
                            const char **ppsz_begin, uint32_t *pu32_len,
                            int32_t *pb_trailing_slash)
{
    const char *p_scan = psz_path;
    uint32_t    u32_i  = 0u;

    *pb_trailing_slash = 0;

    if ('/' != *p_scan)
    {
        return 0;
    }

    p_scan++;

    while ('\0' != *p_scan)
    {
        const char *p_slash = strchr(p_scan, '/');
        uint32_t    u32_len;

        if (NULL == p_slash)
        {
            u32_len = (uint32_t)strlen(p_scan);
        }
        else
        {
            u32_len = (uint32_t)(p_slash - p_scan);
        }

        if (0u == u32_len)
        {
            if (NULL != p_slash)
            {
                p_scan = p_slash + 1;

                if ('\0' == *p_scan)
                {
                    *pb_trailing_slash = 1;
                    break;
                }
                continue;
            }
            break;
        }

        if (u32_i == u32_index)
        {
            *ppsz_begin = p_scan;
            *pu32_len   = u32_len;

            if ((NULL != p_slash) && ('\0' == p_slash[1]))
            {
                *pb_trailing_slash = 1;
            }

            return 1;
        }

        u32_i++;

        if (NULL == p_slash)
        {
            break;
        }

        p_scan = p_slash + 1;
    }

    return 0;
}

/** 数一个路径有多少段（用于快速排除段数不符的候选）*/
static uint32_t count_path_segments(const char *psz_path,
                                    int32_t *pb_trailing_slash)
{
    uint32_t u32_n = 0u;
    uint32_t u32_i = 0u;
    const char *psz_begin = NULL;
    uint32_t    u32_len = 0u;

    *pb_trailing_slash = 0;

    while (0 != path_segment(psz_path, u32_i, &psz_begin, &u32_len,
                             pb_trailing_slash))
    {
        u32_n++;
        u32_i++;
    }

    return u32_n;
}

/**
 * @brief   两条路由的"逐段结构"是否相同（参数名不同也算相同）
 *
 * 用于注册期冲突检测：`/api/x/:sid` 与 `/api/x/:id` 的匹配集合完全相同，
 * 后者永远命中不了 —— 与其静默失效，不如注册时就报错。
 */
static int32_t same_structure(const http_route_t *pst_a,
                              const http_route_t *pst_b)
{
    uint32_t u32_i;

    if (pst_a->u32_seg_count != pst_b->u32_seg_count)
    {
        return 0;
    }
    if (pst_a->b_trailing_slash != pst_b->b_trailing_slash)
    {
        return 0;
    }

    for (u32_i = 0u; u32_i < pst_a->u32_seg_count; u32_i++)
    {
        const http_seg_t *pst_sa = &pst_a->ast_seg[u32_i];
        const http_seg_t *pst_sb = &pst_b->ast_seg[u32_i];

        if (pst_sa->b_is_param != pst_sb->b_is_param)
        {
            return 0;
        }

        if (0 == pst_sa->b_is_param)
        {
            if ((pst_sa->u32_len != pst_sb->u32_len) ||
                (0 != memcmp(pst_sa->psz_begin, pst_sb->psz_begin,
                             pst_sa->u32_len)))
            {
                return 0;
            }
        }
        /* 两边都是参数段：名字不参与比较，结构相同 */
    }

    return 1;
}

/* ============================ 对外接口 ============================ */

http_router_t *http_router_create(uint32_t u32_max_routes)
{
    http_router_t *pst_router;

    if (0u == u32_max_routes)
    {
        return NULL;
    }

    pst_router = (http_router_t *)calloc(1u, sizeof(*pst_router));
    if (NULL == pst_router)
    {
        return NULL;
    }

    pst_router->past_routes =
        (http_route_t *)calloc(u32_max_routes, sizeof(http_route_t));
    if (NULL == pst_router->past_routes)
    {
        free(pst_router);
        return NULL;
    }

    pst_router->u32_max = u32_max_routes;

    return pst_router;
}

void http_router_destroy(http_router_t *pst_router)
{
    uint32_t u32_i;

    if (NULL == pst_router)
    {
        return;
    }

    for (u32_i = 0u; u32_i < pst_router->u32_max; u32_i++)
    {
        free((void *)pst_router->past_routes[u32_i].psz_pattern);
        pst_router->past_routes[u32_i].psz_pattern = NULL;
    }

    free(pst_router->past_routes);
    free(pst_router);

    return;
}

int32_t http_router_add(http_router_t *pst_router, const char *psz_method,
                        const char *psz_pattern, http_handler_fn fn_handle,
                        void *p_user)
{
    http_route_t *pst_route;
    http_seg_t    ast_seg[HTTP_MAX_SEGS];
    uint32_t      u32_seg_count = 0u;
    int32_t       b_trailing    = 0;
    size_t        st_plen;
    uint32_t      u32_i;

    if ((NULL == pst_router) || (NULL == psz_method) ||
        (NULL == psz_pattern) || (NULL == fn_handle))
    {
        return -1;
    }

    if (pst_router->u32_count >= pst_router->u32_max)
    {
        return -1;
    }

    if (0 != split_pattern(psz_pattern, ast_seg, HTTP_MAX_SEGS,
                           &u32_seg_count, &b_trailing))
    {
        return -1;
    }

    /* ---- 冲突检测 ----
     * ★ 先把候选填进一个临时 route_t，才能复用 same_structure()。
     *   （结构比较只看 method/段结构/尾斜杠，与 pattern 指针无关）*/
    {
        http_route_t st_probe;

        (void)memset(&st_probe, 0, sizeof(st_probe));
        (void)snprintf(st_probe.sz_method, sizeof(st_probe.sz_method), "%s",
                       psz_method);
        to_upper(st_probe.sz_method);
        (void)memcpy(st_probe.ast_seg, ast_seg, sizeof(ast_seg));
        st_probe.u32_seg_count    = u32_seg_count;
        st_probe.b_trailing_slash = b_trailing;

        for (u32_i = 0u; u32_i < pst_router->u32_max; u32_i++)
        {
            const http_route_t *pst_other = &pst_router->past_routes[u32_i];

            if (0 == pst_other->s32_used)
            {
                continue;
            }
            if (0 != strcmp(pst_other->sz_method, st_probe.sz_method))
            {
                continue;
            }

            /* ★ same_structure 返回 **1 = 相同**、0 = 不同。
             *   ⚠️ 这里曾是反的（写成 `0 != ... → continue`），
             *      于是"相同"被当成"不同"跳过，冲突检测从未触发过。
             *      单测抓到了它 —— 两条断言同时红。*/
            if (0 == same_structure(pst_other, &st_probe))
            {
                continue;       /* 结构不同，不是冲突 */
            }

            return -2;      /* 结构冲突：后者永远命中不了 */
        }
    }

    /* ---- 找空槽（允许中间有空洞：destroy 不重排，add 不假设连续）---- */
    pst_route = NULL;
    for (u32_i = 0u; u32_i < pst_router->u32_max; u32_i++)
    {
        if (0 == pst_router->past_routes[u32_i].s32_used)
        {
            pst_route = &pst_router->past_routes[u32_i];
            break;
        }
    }
    if (NULL == pst_route)
    {
        return -1;
    }

    st_plen = strlen(psz_pattern);

    (void)memset(pst_route, 0, sizeof(*pst_route));
    (void)snprintf(pst_route->sz_method, sizeof(pst_route->sz_method), "%s",
                   psz_method);
    to_upper(pst_route->sz_method);

    pst_route->psz_pattern = (const char *)malloc(st_plen + 1u);
    if (NULL == pst_route->psz_pattern)
    {
        return -1;
    }
    (void)memcpy((void *)pst_route->psz_pattern, psz_pattern, st_plen + 1u);

    /* ★ 段偏移必须重算 —— ast_seg[] 里存的是**指向 psz_pattern 的指针**，
     *   上面传进来的是调用者的字符串（可能已在栈上销毁）。*/
    (void)split_pattern(pst_route->psz_pattern, pst_route->ast_seg,
                        HTTP_MAX_SEGS, &pst_route->u32_seg_count,
                        &pst_route->b_trailing_slash);

    pst_route->fn_handle = fn_handle;
    pst_route->p_user    = p_user;
    pst_route->s32_used  = 1;

    pst_router->u32_count++;
    pst_router->u32_used++;

    return 0;
}

int32_t http_router_match(http_router_t *pst_router, http_req_t *pst_req,
                          http_resp_t *pst_resp)
{
    uint32_t u32_i;

    if ((NULL == pst_router) || (NULL == pst_req) || (NULL == pst_resp))
    {
        return -1;
    }

    /* ★ 清空参数：同一 req 复用多次时不串参数 */
    pst_req->u32_param_count = 0u;

    for (u32_i = 0u; u32_i < pst_router->u32_max; u32_i++)
    {
        http_route_t *pst_route = &pst_router->past_routes[u32_i];
        uint32_t      u32_s;
        int32_t       b_hit = 1;
        int32_t       b_path_trailing = 0;

        if (0 == pst_route->s32_used)
        {
            continue;
        }
        if (0 != strcmp(pst_route->sz_method, pst_req->sz_method))
        {
            continue;
        }

        /* ---- 段数快速排除 ---- */
        if (count_path_segments(pst_req->sz_path, &b_path_trailing) !=
            pst_route->u32_seg_count)
        {
            continue;
        }
        if (b_path_trailing != pst_route->b_trailing_slash)
        {
            continue;
        }

        /* ---- 逐段比对 ---- */
        for (u32_s = 0u; u32_s < pst_route->u32_seg_count; u32_s++)
        {
            const http_seg_t *pst_seg = &pst_route->ast_seg[u32_s];
            const char       *psz_pseg = NULL;
            uint32_t          u32_plen = 0u;
            int32_t           b_tmp = 0;

            if (0 == path_segment(pst_req->sz_path, u32_s, &psz_pseg,
                                  &u32_plen, &b_tmp))
            {
                b_hit = 0;
                break;
            }

            if (0 != pst_seg->b_is_param)
            {
                /* 参数段：捕获值（跳过模式里的 ':'）*/
                if (pst_req->u32_param_count >= HTTP_REQ_MAX_PARAMS)
                {
                    b_hit = 0;
                    break;
                }

                {
                    http_param_t *pst_p =
                        &pst_req->ast_param[pst_req->u32_param_count];

                    /* 名字：去掉之前的 ':' */
                    {
                        uint32_t u32_nlen = pst_seg->u32_len - 1u;

                        if (u32_nlen >= sizeof(pst_p->sz_name))
                        {
                            u32_nlen = (uint32_t)sizeof(pst_p->sz_name) - 1u;
                        }
                        (void)memcpy(pst_p->sz_name, pst_seg->psz_begin + 1,
                                     u32_nlen);
                        pst_p->sz_name[u32_nlen] = '\0';
                    }

                    /* 值 */
                    if (u32_plen >= sizeof(pst_p->sz_value))
                    {
                        u32_plen = (uint32_t)sizeof(pst_p->sz_value) - 1u;
                    }
                    (void)memcpy(pst_p->sz_value, psz_pseg, u32_plen);
                    pst_p->sz_value[u32_plen] = '\0';

                    pst_req->u32_param_count++;
                }
            }
            else
            {
                /* 静态段：必须逐字节相等 */
                if ((pst_seg->u32_len != u32_plen) ||
                    (0 != memcmp(pst_seg->psz_begin, psz_pseg, u32_plen)))
                {
                    b_hit = 0;
                    break;
                }
            }
        }

        if (0 == b_hit)
        {
            pst_req->u32_param_count = 0u;     /* 回滚本次已捕获的参数 */
            continue;
        }

        /* ---- 命中：调回调 ---- */
        {
            int32_t s32_ret = pst_route->fn_handle(pst_route->p_user, pst_req,
                                                   pst_resp);

            if (0 == s32_ret)
            {
                return 0;
            }
            if (1 == s32_ret)
            {
                return 1;
            }
        }

        /* 回调返回 -1：继续找下一个路由（参数须回滚）*/
        pst_req->u32_param_count = 0u;
    }

    return -1;
}

uint32_t http_router_count(const http_router_t *pst_router)
{
    return (NULL != pst_router) ? pst_router->u32_count : 0u;
}
