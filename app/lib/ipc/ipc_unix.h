/**
 * @file    ipc_unix.h
 * @brief   UNIX domain datagram transport with kernel-verified sender identity
 * @author  oysh
 * @date    2026-10-16
 *
 * @par Design: SOCK_DGRAM + SO_PASSCRED + abstract namespace
 *
 * @code
 *   receiver: setsockopt(SO_PASSCRED) + bind()
 *   sender  : sendto()          (no bind needed, kernel auto-binds)
 * @endcode
 *
 * Three properties this buys us, none of which a flat text file provides:
 *
 * @code
 *   1. sender identity is filled in by the KERNEL (SCM_CREDENTIALS)
 *      -> pid/uid/gid cannot be forged by a non-privileged sender
 *   2. no filesystem node is created (abstract namespace lives in the kernel)
 *      -> nothing to clean up; a crash can never leave a stale socket that
 *         makes the next bind() fail with EADDRINUSE
 *   3. message boundaries are preserved (datagram, not stream)
 *      -> no length-prefix framing to get wrong
 * @endcode
 *
 * @note    AF_UNIX SOCK_DGRAM on Linux is reliable and ordered, unlike UDP.
 *          The only backpressure risk is a full receive queue, which would
 *          block the sender -- guarded here with SO_SNDTIMEO.
 */

#ifndef IPC_UNIX_H_
#define IPC_UNIX_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** result codes */
#define IPC_OK              0
#define IPC_TIMEOUT         1       /**< no message within the timeout */
#define IPC_ERR           (-1)

/** payload upper bound (a heartbeat is < 32 bytes; 256 is generous) */
#define IPC_UNIX_MSG_MAX    256u

/** endpoint name upper bound (abstract namespace limit is 107) */
#define IPC_UNIX_NAME_MAX   64u

/**
 * @brief   One received datagram plus the sender identity from the kernel
 * @note    `b_has_cred == 0` means the peer did not get credentials attached,
 *          which must never happen when SO_PASSCRED is on -- treat it as an
 *          error rather than trusting the payload's self-declared pid.
 */
typedef struct
{
    uint8_t  au8_data[IPC_UNIX_MSG_MAX];
    uint32_t u32_len;
    int32_t  b_has_cred;
    int32_t  s32_peer_pid;
    uint32_t u32_peer_uid;
    uint32_t u32_peer_gid;
} ipc_msg_t;

/**
 * @brief   A bound endpoint
 * @note    The same handle covers both roles: the receiver binds its own
 *          name and reads from it, a sender binds its own name (so replies
 *          are possible later) and writes to the receiver's name.
 */
typedef struct
{
    int32_t s32_fd;                     /**< -1 when the endpoint is closed */
    char    ac_name[IPC_UNIX_NAME_MAX];
} ipc_ep_t;

/**
 * @brief   Create and bind an endpoint
 * @param   pst_ep     endpoint (initialised to closed on failure)
 * @param   str_name   name in the abstract namespace, e.g. "cam_mgr"
 * @return  IPC_OK / IPC_ERR
 *
 * @note    Enables SO_PASSCRED and a 200 ms send timeout on the socket.
 */
int32_t ipc_ep_open(ipc_ep_t *pst_ep, const char *str_name);

/**
 * @brief   Send one datagram to a named peer
 * @return  IPC_OK / IPC_ERR (peer absent, queue full, payload too big)
 */
int32_t ipc_ep_send(const ipc_ep_t *pst_ep, const char *str_peer,
                    const void *pv_data, uint32_t u32_len);

/**
 * @brief   Receive one datagram
 * @param   s32_timeout_ms  <= 0 waits forever
 * @return  IPC_OK / IPC_TIMEOUT / IPC_ERR
 */
int32_t ipc_ep_recv(const ipc_ep_t *pst_ep, ipc_msg_t *pst_msg,
                    int32_t s32_timeout_ms);

/**
 * @brief   Close the endpoint and release its name
 * @note    The abstract-namespace name disappears with the socket, so the
 *          same name can be bound again immediately (no residual node).
 */
void ipc_ep_close(ipc_ep_t *pst_ep);

#ifdef __cplusplus
}
#endif

#endif /* IPC_UNIX_H_ */
