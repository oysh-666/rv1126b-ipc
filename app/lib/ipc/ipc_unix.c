/**
 * @file    ipc_unix.c
 * @brief   UNIX domain datagram transport implementation
 * @author  oysh
 * @date    2026-10-16
 *
 * See ipc_unix.h for the design rationale. This file only deals with
 * sockets and credentials, never with message semantics.
 */

/* struct ucred and SCM_CREDENTIALS are GNU extensions: glibc only exposes
 * them under __USE_GNU, which _GNU_SOURCE turns on. Must precede every
 * include, so it sits above the include block on purpose. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "lib/ipc/ipc_unix.h"

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <poll.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "lib/log/cam_log.h"

/** capped send wait: a full receive queue must not stall the caller */
#define IPC_SND_TIMEOUT_MS      200

/**
 * @brief   Build an abstract-namespace sockaddr
 * @param   pst_addr  output address
 * @param   str_name  endpoint name
 * @return  address length; -1 on bad name
 *
 * @note    Abstract namespace = sun_path[0] == '\0'. No file is created and
 *          the name is released automatically when the socket closes.
 */
static int32_t ipc_build_addr(struct sockaddr_un *pst_addr, const char *str_name)
{
    size_t st_len;

    if ((NULL == pst_addr) || (NULL == str_name))
    {
        return -1;
    }

    st_len = strlen(str_name);
    if ((0u == st_len) || (st_len >= sizeof(pst_addr->sun_path)))
    {
        CAM_LOG("ipc: bad name (len=%u)", (uint32_t)st_len);
        return -1;
    }

    (void)memset(pst_addr, 0, sizeof(*pst_addr));
    pst_addr->sun_family = AF_UNIX;
    (void)memcpy(&pst_addr->sun_path[1], str_name, st_len);

    return (int32_t)(offsetof(struct sockaddr_un, sun_path) + 1u + st_len);
}

int32_t ipc_ep_open(ipc_ep_t *pst_ep, const char *str_name)
{
    struct sockaddr_un st_addr;
    struct timeval     st_tv;
    int32_t            s32_on = 1;
    int32_t            s32_len;

    if (NULL == pst_ep)
    {
        CAM_LOG("ipc: open with null endpoint");
        return IPC_ERR;
    }

    pst_ep->s32_fd    = -1;
    pst_ep->ac_name[0] = '\0';

    s32_len = ipc_build_addr(&st_addr, str_name);
    if (s32_len < 0)
    {
        return IPC_ERR;
    }

    /* SOCK_CLOEXEC: this descriptor must not survive into a process the
     * manager starts, or the abstract name stays bound after the manager
     * dies and a restart cannot bind it again. */
    pst_ep->s32_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (pst_ep->s32_fd < 0)
    {
        CAM_LOG("ipc: socket failed: %s", strerror(errno));
        return IPC_ERR;
    }

    /* kernel attaches SCM_CREDENTIALS to every received message */
    if (0 != setsockopt(pst_ep->s32_fd, SOL_SOCKET, SO_PASSCRED, &s32_on,
                        sizeof(s32_on)))
    {
        CAM_LOG("ipc: SO_PASSCRED failed: %s", strerror(errno));
        (void)close(pst_ep->s32_fd);
        pst_ep->s32_fd = -1;
        return IPC_ERR;
    }

    st_tv.tv_sec  = IPC_SND_TIMEOUT_MS / 1000;
    st_tv.tv_usec = (IPC_SND_TIMEOUT_MS % 1000) * 1000;
    (void)setsockopt(pst_ep->s32_fd, SOL_SOCKET, SO_SNDTIMEO, &st_tv,
                     sizeof(st_tv));

    if (0 != bind(pst_ep->s32_fd, (struct sockaddr *)&st_addr,
                  (socklen_t)s32_len))
    {
        /* EADDRINUSE here means another process already owns this name */
        CAM_LOG("ipc: bind(%s) failed: %s", str_name, strerror(errno));
        (void)close(pst_ep->s32_fd);
        pst_ep->s32_fd = -1;
        return IPC_ERR;
    }

    (void)snprintf(pst_ep->ac_name, sizeof(pst_ep->ac_name), "%s", str_name);

    return IPC_OK;
}

int32_t ipc_ep_send(const ipc_ep_t *pst_ep, const char *str_peer,
                    const void *pv_data, uint32_t u32_len)
{
    struct sockaddr_un st_addr;
    ssize_t            s64_sent;
    int32_t            s32_len;

    if ((NULL == pst_ep) || (pst_ep->s32_fd < 0) ||
        (NULL == pv_data) || (0u == u32_len))
    {
        CAM_LOG("ipc: send with bad param");
        return IPC_ERR;
    }

    if (u32_len > IPC_UNIX_MSG_MAX)
    {
        CAM_LOG("ipc: payload %u exceeds max %u", u32_len, IPC_UNIX_MSG_MAX);
        return IPC_ERR;
    }

    s32_len = ipc_build_addr(&st_addr, str_peer);
    if (s32_len < 0)
    {
        return IPC_ERR;
    }

    s64_sent = sendto(pst_ep->s32_fd, pv_data, u32_len, 0,
                      (struct sockaddr *)&st_addr, (socklen_t)s32_len);
    if (s64_sent != (ssize_t)u32_len)
    {
        /* ENOENT: peer not running. EAGAIN: its queue is full (both normal
         * during a restart window) -- the caller decides how loud to be. */
        CAM_LOG("ipc: sendto(%s) failed: %s", str_peer, strerror(errno));
        return IPC_ERR;
    }

    return IPC_OK;
}

int32_t ipc_ep_recv(const ipc_ep_t *pst_ep, ipc_msg_t *pst_msg,
                    int32_t s32_timeout_ms)
{
    uint8_t         au8_ctrl[CMSG_SPACE(sizeof(struct ucred))];
    struct iovec    st_iov;
    struct msghdr   st_msg;
    struct pollfd   st_pfd;
    struct cmsghdr *pst_cm;
    ssize_t         s64_got;
    int32_t         s32_pr;

    if ((NULL == pst_ep) || (NULL == pst_msg) || (pst_ep->s32_fd < 0))
    {
        CAM_LOG("ipc: recv with bad param");
        return IPC_ERR;
    }

    (void)memset(pst_msg, 0, sizeof(*pst_msg));

    st_pfd.fd      = pst_ep->s32_fd;
    st_pfd.events  = POLLIN;
    st_pfd.revents = 0;

    s32_pr = poll(&st_pfd, 1u, s32_timeout_ms);
    if (0 == s32_pr)
    {
        return IPC_TIMEOUT;
    }
    if (s32_pr < 0)
    {
        if (EINTR == errno)
        {
            return IPC_TIMEOUT;     /* caller's loop re-runs; not an error */
        }
        CAM_LOG("ipc: poll failed: %s", strerror(errno));
        return IPC_ERR;
    }

    (void)memset(&st_msg, 0, sizeof(st_msg));
    st_iov.iov_base = pst_msg->au8_data;
    st_iov.iov_len  = sizeof(pst_msg->au8_data);
    st_msg.msg_iov        = &st_iov;
    st_msg.msg_iovlen     = 1u;
    st_msg.msg_control    = au8_ctrl;
    st_msg.msg_controllen = sizeof(au8_ctrl);

    s64_got = recvmsg(pst_ep->s32_fd, &st_msg, 0);
    if (s64_got < 0)
    {
        CAM_LOG("ipc: recvmsg failed: %s", strerror(errno));
        return IPC_ERR;
    }
    pst_msg->u32_len = (uint32_t)s64_got;

    for (pst_cm = CMSG_FIRSTHDR(&st_msg); NULL != pst_cm;
         pst_cm = CMSG_NXTHDR(&st_msg, pst_cm))
    {
        if ((SOL_SOCKET == pst_cm->cmsg_level) &&
            (SCM_CREDENTIALS == pst_cm->cmsg_type))
        {
            struct ucred st_cred;

            (void)memcpy(&st_cred, CMSG_DATA(pst_cm), sizeof(st_cred));
            pst_msg->b_has_cred    = 1;
            pst_msg->s32_peer_pid  = (int32_t)st_cred.pid;
            pst_msg->u32_peer_uid  = (uint32_t)st_cred.uid;
            pst_msg->u32_peer_gid  = (uint32_t)st_cred.gid;
        }
    }

    return IPC_OK;
}

void ipc_ep_close(ipc_ep_t *pst_ep)
{
    if (NULL == pst_ep)
    {
        return;
    }

    if (pst_ep->s32_fd >= 0)
    {
        (void)close(pst_ep->s32_fd);
    }
    pst_ep->s32_fd     = -1;
    pst_ep->ac_name[0] = '\0';

    return;
}
