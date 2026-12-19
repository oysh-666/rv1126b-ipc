/**
 * @file    hb.c
 * @brief   Heartbeat protocol implementation
 * @author  oysh
 * @date    2026-10-16
 *
 * See hb.h for the rationale. Transport is provided by ipc_unix.
 */

#include "lib/ipc/hb.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "lib/log/cam_log.h"
#include "lib/ipc/ipc_unix.h"

/** publisher state (one per process, hence file-scope) */
static ipc_ep_t  gs_st_pub;
static uint32_t  gs_u32_seq;
static char      gs_ac_role[HB_ROLE_NAME_MAX];
static int32_t   gs_b_pub_open;
static int32_t   gs_b_send_warned;  /**< log the first failure only */

/** subscriber state */
static ipc_ep_t  gs_st_sub;
static int32_t   gs_b_sub_open;
static hb_peer_t gs_ast_peers[HB_PEER_MAX];
static uint32_t  gs_u32_peer_cnt;

uint64_t hb_mono_ms(void)
{
    struct timespec st_ts;

    if (0 != clock_gettime(CLOCK_MONOTONIC, &st_ts))
    {
        return 0u;
    }

    return ((uint64_t)st_ts.tv_sec * 1000u) +
           ((uint64_t)st_ts.tv_nsec / 1000000u);
}

/*==================================================================
 * Publisher
 *==================================================================*/

int32_t hb_pub_open(const char *str_role)
{
    char ac_ep[HB_ROLE_NAME_MAX + 8u];

    if (NULL == str_role)
    {
        CAM_LOG("hb: pub_open with null role");
        return IPC_ERR;
    }

    if ((0u == str_role[0]) || (strlen(str_role) >= HB_ROLE_NAME_MAX))
    {
        CAM_LOG("hb: role name must be 1..%u chars", HB_ROLE_NAME_MAX - 1u);
        return IPC_ERR;
    }

    /* own endpoint: lets the manager reply to this role later */
    (void)snprintf(ac_ep, sizeof(ac_ep), "%s%s", HB_ROLE_EP_PREFIX, str_role);
    if (IPC_OK != ipc_ep_open(&gs_st_pub, ac_ep))
    {
        return IPC_ERR;
    }

    (void)snprintf(gs_ac_role, sizeof(gs_ac_role), "%s", str_role);
    gs_u32_seq       = 0u;
    gs_b_pub_open    = 1;
    gs_b_send_warned = 0;

    CAM_LOG("hb: publisher up (role=%s)", gs_ac_role);

    return IPC_OK;
}

void hb_pub_beat(void)
{
    hb_beat_t st_beat;

    if (0 == gs_b_pub_open)
    {
        return;
    }

    (void)memset(&st_beat, 0, sizeof(st_beat));
    st_beat.u32_magic   = HB_MAGIC;
    st_beat.u32_seq     = ++gs_u32_seq;
    st_beat.u64_mono_ms = hb_mono_ms();
    (void)snprintf(st_beat.ac_role, sizeof(st_beat.ac_role), "%s",
                   gs_ac_role);

    if (IPC_OK == ipc_ep_send(&gs_st_pub, HB_MGR_NAME, &st_beat,
                              (uint32_t)sizeof(st_beat)))
    {
        gs_b_send_warned = 0;
        return;
    }

    /* manager not up yet, or its queue is full: expected around restarts.
     * ipc_unix already logged the reason; only note it once per outage. */
    if (0 == gs_b_send_warned)
    {
        gs_b_send_warned = 1;
        CAM_LOG("hb: beat to %s failed (manager down?)", HB_MGR_NAME);
    }

    return;
}

void hb_pub_close(void)
{
    if (0 == gs_b_pub_open)
    {
        return;
    }

    ipc_ep_close(&gs_st_pub);
    gs_b_pub_open = 0;
    gs_ac_role[0] = '\0';

    return;
}

/*==================================================================
 * Subscriber
 *==================================================================*/

/**
 * @brief   Find a peer slot by role, or reuse an empty/oldest one
 * @return  peer pointer, or NULL when out of slots
 */
static hb_peer_t *peer_slot(const char *str_role)
{
    uint32_t u32_i;
    uint32_t u32_oldest = 0u;

    for (u32_i = 0u; u32_i < gs_u32_peer_cnt; u32_i++)
    {
        if (0 == strcmp(gs_ast_peers[u32_i].ac_role, str_role))
        {
            return &gs_ast_peers[u32_i];
        }
        if (gs_ast_peers[u32_i].u64_last_ms <
            gs_ast_peers[u32_oldest].u64_last_ms)
        {
            u32_oldest = u32_i;
        }
    }

    if (gs_u32_peer_cnt < HB_PEER_MAX)
    {
        return &gs_ast_peers[gs_u32_peer_cnt++];
    }

    /* table full: evict the least recently seen role */
    CAM_LOG("hb: peer table full, evicting %s",
            gs_ast_peers[u32_oldest].ac_role);

    return &gs_ast_peers[u32_oldest];
}

/**
 * @brief   Handle one received beat
 * @return  1 accepted; 0 rejected (malformed or unverifiable)
 *
 * @note    The return value matters: hb_sub_poll()'s contract is "beats
 *          accepted", and a caller that cannot tell noise from progress would
 *          treat a burst of garbage as a healthy peer.
 */
static int32_t on_beat(const ipc_msg_t *pst_msg)
{
    const hb_beat_t *pst_beat;
    hb_peer_t       *pst_peer;
    uint64_t         u64_now;

    if (pst_msg->u32_len != sizeof(hb_beat_t))
    {
        CAM_LOG("hb: bad beat size %u (expect %u)", pst_msg->u32_len,
                (uint32_t)sizeof(hb_beat_t));
        return 0;
    }

    pst_beat = (const hb_beat_t *)pst_msg->au8_data;

    if (HB_MAGIC != pst_beat->u32_magic)
    {
        CAM_LOG("hb: bad magic 0x%08X", pst_beat->u32_magic);
        return 0;
    }

    if (pst_beat->ac_role[HB_ROLE_NAME_MAX - 1u] != '\0')
    {
        CAM_LOG("hb: role not terminated");
        return 0;
    }

    /* without kernel credentials the pid is unverifiable -- refuse it */
    if (0 == pst_msg->b_has_cred)
    {
        CAM_LOG("hb: beat from %s has no credentials, dropped",
                pst_beat->ac_role);
        return 0;
    }

    pst_peer = peer_slot(pst_beat->ac_role);
    if (NULL == pst_peer)
    {
        return 0;
    }

    u64_now = hb_mono_ms();

    if (0 == pst_peer->u32_beats)
    {
        CAM_LOG("hb: peer %s online (pid=%d)", pst_beat->ac_role,
                pst_msg->s32_peer_pid);
    }
    else if (pst_peer->s32_pid != pst_msg->s32_peer_pid)
    {
        /* same role, new pid: the service was restarted */
        pst_peer->u32_anomalies++;
        CAM_LOG("hb: peer %s restarted (pid %d -> %d)", pst_beat->ac_role,
                pst_peer->s32_pid, pst_msg->s32_peer_pid);
    }
    else if (pst_beat->u32_seq <= pst_peer->u32_seq)
    {
        /* sequence must strictly increase; going backwards means the sender
         * reset without changing pid, which should be impossible */
        pst_peer->u32_anomalies++;
        CAM_LOG("hb: peer %s seq regressed (%u -> %u)", pst_beat->ac_role,
                pst_peer->u32_seq, pst_beat->u32_seq);
    }
    else
    {
        /* normal beat: nothing to report */
    }

    (void)snprintf(pst_peer->ac_role, sizeof(pst_peer->ac_role), "%s",
                   pst_beat->ac_role);
    pst_peer->s32_pid    = pst_msg->s32_peer_pid;
    pst_peer->u32_seq    = pst_beat->u32_seq;
    pst_peer->u64_last_ms = u64_now;
    pst_peer->e_state    = HB_STATE_ALIVE;
    pst_peer->u32_beats++;

    return 1;
}

/**
 * @brief   Refresh HB_STATE_ALIVE / HB_STATE_STALE for every known peer
 * @return  number of peers that transitioned to stale in this call
 */
static int32_t refresh_staleness(void)
{
    uint64_t u64_now = hb_mono_ms();
    uint32_t u32_i;
    int32_t  s32_new_stale = 0;

    for (u32_i = 0u; u32_i < gs_u32_peer_cnt; u32_i++)
    {
        hb_peer_t *pst_peer = &gs_ast_peers[u32_i];

        if ((u64_now - pst_peer->u64_last_ms) > HB_PEER_TIMEOUT_MS)
        {
            if (HB_STATE_STALE != pst_peer->e_state)
            {
                s32_new_stale++;
                CAM_LOG_NOTICE("hb: * peer %s stale (%u ms silent, pid=%d)",
                        pst_peer->ac_role,
                        (uint32_t)(u64_now - pst_peer->u64_last_ms),
                        pst_peer->s32_pid);
            }
            pst_peer->e_state = HB_STATE_STALE;
        }
    }

    return s32_new_stale;
}

int32_t hb_sub_open(void)
{
    if (IPC_OK != ipc_ep_open(&gs_st_sub, HB_MGR_NAME))
    {
        return IPC_ERR;
    }

    gs_u32_peer_cnt = 0u;
    (void)memset(gs_ast_peers, 0, sizeof(gs_ast_peers));
    gs_b_sub_open = 1;

    CAM_LOG("hb: subscriber up (%s)", HB_MGR_NAME);

    return IPC_OK;
}

int32_t hb_sub_poll(int32_t s32_timeout_ms)
{
    ipc_msg_t st_msg;
    int32_t   s32_ret;
    int32_t   s32_beats = 0;

    if (0 == gs_b_sub_open)
    {
        return -1;
    }

    /* Drain everything queued, but only wait for the first one: keeps the
     * manager loop responsive when several peers beat at once. */
    s32_ret = ipc_ep_recv(&gs_st_sub, &st_msg, s32_timeout_ms);
    if (IPC_ERR == s32_ret)
    {
        return -1;
    }

    while (IPC_OK == s32_ret)
    {
        if (0 != on_beat(&st_msg))
        {
            s32_beats++;
        }

        s32_ret = ipc_ep_recv(&gs_st_sub, &st_msg, 0);
    }

    (void)refresh_staleness();

    return s32_beats;
}

const hb_peer_t *hb_sub_find(const char *str_role)
{
    uint32_t u32_i;

    if (NULL == str_role)
    {
        return NULL;
    }

    for (u32_i = 0u; u32_i < gs_u32_peer_cnt; u32_i++)
    {
        if (0 == strcmp(gs_ast_peers[u32_i].ac_role, str_role))
        {
            return &gs_ast_peers[u32_i];
        }
    }

    return NULL;
}

void hb_sub_close(void)
{
    if (0 == gs_b_sub_open)
    {
        return;
    }

    ipc_ep_close(&gs_st_sub);
    gs_b_sub_open = 0;

    return;
}
