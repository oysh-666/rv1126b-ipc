/**
 * @file    hb.h
 * @brief   Heartbeat protocol: publishers report liveness, cam_mgr subscribes
 * @author  oysh
 * @date    2026-10-16
 *
 * @par Why a heartbeat at all
 * Process death is already covered with zero latency by SIGCHLD + waitpid
 * (only when cam_mgr forked the child). A heartbeat adds the one thing that
 * cannot be obtained any other way:
 *
 * @code
 *   "the process is still running, but its main loop stopped making progress"
 * @endcode
 *
 * So the beat MUST be emitted from the main business loop, never from a
 * dedicated ticker thread -- a ticker would keep reporting "healthy" while the
 * loop is stuck, which is exactly the failure we want to catch.
 *
 * @par Wire format
 * @code
 *   u32 magic | u32 seq | u64 mono_ms | char role[16]
 * @endcode
 * The sender pid is NOT in the payload: it comes from SCM_CREDENTIALS, so a
 * process cannot claim to be someone else.
 *
 * @par Clock choice
 * Timestamps use CLOCK_MONOTONIC. This board has no RTC (the system clock
 * reads 2021-01-01), so wall-clock comparisons would be meaningless and would
 * break the moment NTP steps the clock.
 *
 * @par Staleness
 * A peer is stale when `now_mono - last_beat_mono > HB_PEER_TIMEOUT_MS`.
 * The timeout is 3.5 beat periods: long enough to survive one missed beat
 * (scheduling hiccup, flash write stall), short enough to recover quickly.
 */

#ifndef HB_H_
#define HB_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** publisher name (fixed size on the wire) */
#ifndef HB_ROLE_NAME_MAX
#define HB_ROLE_NAME_MAX        16u
#endif

/** Beat period; publishers call hb_pub_beat() at this rate.
 *  Overridable at compile time so tests can run without real-time delays. */
#ifndef HB_BEAT_PERIOD_MS
#define HB_BEAT_PERIOD_MS       1000u
#endif

/** Subscriber considers a peer dead after this much silence.
 *  Overridable for the same reason as HB_BEAT_PERIOD_MS. */
#ifndef HB_PEER_TIMEOUT_MS
#define HB_PEER_TIMEOUT_MS      3500u
#endif

/** how many peers the subscriber tracks (media_main, ota_main, ...) */
#ifndef HB_PEER_MAX
#define HB_PEER_MAX             4u
#endif

/** payload marker, little-endian 'HBT1' */
#define HB_MAGIC                0x31544248u

/** name the subscriber binds. Overridable so a test never collides with a
 *  real cam_mgr that happens to be running on the same machine. */
#ifndef HB_MGR_NAME
#define HB_MGR_NAME             "cam_mgr.hb"
#endif

/** endpoint name a publisher uses for its own role */
#ifndef HB_ROLE_EP_PREFIX
#define HB_ROLE_EP_PREFIX       "hb_"
#endif

/** peer liveness as seen by the subscriber */
typedef enum
{
    HB_STATE_UNKNOWN = 0,       /**< never heard from */
    HB_STATE_ALIVE,
    HB_STATE_STALE,             /**< silent longer than HB_PEER_TIMEOUT_MS */
} hb_state_t;

/** on-the-wire beat */
typedef struct __attribute__((packed))
{
    uint32_t u32_magic;
    uint32_t u32_seq;
    uint64_t u64_mono_ms;
    char     ac_role[HB_ROLE_NAME_MAX];
} hb_beat_t;

/** what the subscriber knows about one peer */
typedef struct
{
    char       ac_role[HB_ROLE_NAME_MAX];
    int32_t    s32_pid;         /**< from SCM_CREDENTIALS (kernel-verified) */
    uint32_t   u32_seq;         /**< last sequence number seen */
    uint64_t   u64_last_ms;     /**< CLOCK_MONOTONIC time of the last beat */
    hb_state_t e_state;
    uint32_t   u32_beats;       /**< total beats accepted */
    uint32_t   u32_anomalies;   /**< pid change / seq regression count */
} hb_peer_t;

/*==================================================================
 * Publisher side (media_main, ota_main)
 *==================================================================*/

/**
 * @brief   Start publishing beats as `str_role`
 * @param   str_role  role name, e.g. "media_main"
 * @return  IPC_OK / IPC_ERR
 * @note    Safe to call once per process; binds its own endpoint so the
 *          manager could send commands back later.
 */
int32_t hb_pub_open(const char *str_role);

/**
 * @brief   Emit one beat
 * @note    Call from the MAIN LOOP. A send failure (manager not yet up) is
 *          logged once and then suppressed -- losing beats during a restart
 *          window is expected, not an error worth flooding the log with.
 */
void hb_pub_beat(void);

/** @brief Stop publishing (closes the endpoint) */
void hb_pub_close(void);

/*==================================================================
 * Subscriber side (cam_mgr)
 *==================================================================*/

/**
 * @brief   Start listening for beats
 * @return  IPC_OK / IPC_ERR
 */
int32_t hb_sub_open(void);

/**
 * @brief   Drain pending beats and refresh staleness for all peers
 * @param   s32_timeout_ms  how long to wait for a beat (0 = non-blocking)
 * @return  number of beats accepted; -1 on error
 *
 * @note    Call this at least every HB_PEER_TIMEOUT_MS so that a peer going
 *          silent is noticed within one timeout window.
 */
int32_t hb_sub_poll(int32_t s32_timeout_ms);

/**
 * @brief   Look up a peer by role
 * @return  peer, or NULL when that role has never been heard from
 */
const hb_peer_t *hb_sub_find(const char *str_role);

/** @brief Stop listening (closes the endpoint) */
void hb_sub_close(void);

/**
 * @brief   Monotonic milliseconds since an unspecified epoch
 * @note    Exposed so cam_mgr can time its own health window with the same
 *          clock the heartbeat uses.
 */
uint64_t hb_mono_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* HB_H_ */
