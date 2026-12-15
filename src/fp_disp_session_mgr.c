/*
 * SPDX-FileCopyrightText: 2026 ENDUROSAT EAD
 * SPDX-License-Identifier: LicenseRef-EnduroSat-1.0
 */

/**
 * @addtogroup fp
 * @{
 *
 * @file fp_disp_session_mgr.c
 * @brief Implementation of the Function Protocol Dispatcher generic session pool management.
 *
 * @}
 *
 */

#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <stdatomic.h>
#include "fp_defs.h"
#include "fp_disp.h"
#include "fp_disp_client.h"
#include "fp_disp_server.h"
#include "fp_internal.h"
#include "fp_disp_session_mgr.h"

/*
***************************************************************************************************
* INTERNAL DEFINES
***************************************************************************************************
*/

/*
***************************************************************************************************
* INTERNAL TYPES DEFINITION
***************************************************************************************************
*/

/** @brief Session-specific information extracted from the system context at runtime */
typedef struct
{
    fp_disp_session_base_t    *p_session_pool;  /**< pointer to the session-specific pool storage */
    fp_disp_session_metrics_t *p_metrics;       /**< pointer to the session-speicifc metrics structure */
    fp_lock_section_t          section_lock_id; /**< ID of the section lock to use when accessing the session-specific data */
    uint16_t                   max_session_cnt; /**< number of allocated sessions of a given type */
} fp_disp_session_data_t;

/*
***************************************************************************************************
* EXTERNAL VARIABLES DEFINITION
***************************************************************************************************
*/

/*
***************************************************************************************************
* INTERNAL (STATIC) ROUTINES DECLARATION
***************************************************************************************************
*/

/** @brief Provide session-type-specific data from the provided system context
 *
 *  @param[in] p_sys_ctx system-specific context containing the session pools and related locks
 *  @param[in] sess_type session type
 *  @param[in] p_sess_data a pointer to the user buffer where to return the session data
 *
 */
static inline void fp_disp_session_mgr_get_session_data(fp_dispatch_sys_context_t *const p_sys_ctx,
                                                        const fp_disp_session_type_t     sess_type,
                                                        fp_disp_session_data_t *const    p_sess_data);

/** @brief Provide a correctly aligned base pointer based on the session type given
 *
 *  Since server and client sessions have a different structure size, using the fp_disp_session_base_t type to
 *  dereference the session pool by index will lead to incorrect results and the actual size of the underlying
 *  structure must be accounted for. This function uses the correct specialized pointer depending on session type
 *  to calculate the address of the base field correctly.
 *
 *  @param[in] p_session_pool pointer to the beginning of the session pool which contains sessions of type @ref sess_type
 *  @param[in] sess_type types of sessions contained in the pool
 *  @param[in] sess_idx index of the corresponding session to be provided to the user
 *
 *  @return a correctly aligned base pointer depending on the session type
 */
static inline fp_disp_session_base_t *fp_disp_session_mgr_get_base_ptr(uint8_t *const               p_session_pool,
                                                                       const fp_disp_session_type_t sess_type,
                                                                       const uint16_t               sess_idx);

/** @brief Increment a scalar variable up to a given limit
 *  @param[out] p_var pointer to the variable to modify
 *  @param[in] max maximum number to increment to
 *
 *  @note The function will not modify @ref p_var if it already is equal to @ref max.
 */
static void inc_up_to(uint32_t *const p_var, const uint32_t max);

/** @brief Decrement a scalar variable if not zero
 *  @param[out] p_var pointer to the variable to modify
 *
 *  @note The function will not modify @ref p_var if it already zero.
 */
static void safe_dec(uint32_t *const p_var);

/** @brief Perform initialization of all base session parameters
 *
 *  @param[out] p_session pointer to the session structure
 */
static void base_init_session(fp_disp_session_base_t *const p_session);

/** @brief Call the session tracking function but also ensuring validity of all pointers
 *
 *  @param[in] p_sys_ctx system-specific context containing the session pools and related locks
 *  @param[in] p_session pointer to the session structure
 */
static void track_session(fp_dispatch_sys_context_t *const p_sys_ctx,
                          fp_disp_session_base_t *const    p_sess);

/** @brief Mark a client session for the second tracking phase (called under the client-session lock)
 *
 *  @param[in] p_sess pointer to the client session
 *  @param[in] action what the tracker does with the session once the lock is released
 */
static void defer_session(fp_disp_session_base_t *const     p_sess,
                          const fp_session_deferred_action_t action);

/** @brief Mark a session whose close could not take its section lock, so that the session tracker
 *         retries the close (called without the session's section lock)
 *
 *  Marks the session @ref FP_SESSION_STATE_DEFERRED with @ref FP_SESSION_DEFERRED_CLOSE when it is
 *  @ref FP_SESSION_STATE_OPENED (owned by the thread that opened it), or when it is an
 *  @ref FP_SESSION_STATE_ACTIVE server session (the tracker only ever closes those, so a concurrent close
 *  either wins the state change or finds the session closed). Leaves alone a session already deferred
 *  (its retry is already due), an inactive one, and an active client session (only the tracker closes
 *  those, from @ref FP_SESSION_STATE_DEFERRED). An opened session also drops its p_comm_params: the
 *  thread whose close failed owns them again once it returns, so the retried p_close gets NULL.
 *
 *  @param[in] p_sess pointer to the session whose close failed
 *  @param[in] sess_type type of the session
 */
static void defer_failed_close(fp_disp_session_base_t *const p_sess,
                               const fp_disp_session_type_t  sess_type);

/** @brief Carry out the deferred action of one session (called without any fp lock held)
 *
 *  @param[in] p_sys_ctx pointer to a valid FP system context
 *  @param[in] p_sess pointer to a session in state @ref FP_SESSION_STATE_DEFERRED
 */
static void run_deferred_session(fp_dispatch_sys_context_t *const p_sys_ctx,
                                 fp_disp_session_base_t *const    p_sess);

/** @brief Carry out the deferred actions of all sessions of one pool in state @ref FP_SESSION_STATE_DEFERRED
 *         (phase 2 of the session tracking, called without any fp lock held)
 *
 *  @param[in] p_sys_ctx pointer to a valid FP system context
 *  @param[in] p_sess_data pointer to the session pool data
 *  @param[in] sess_type type of the sessions in the pool
 */
static void run_deferred_sessions(fp_dispatch_sys_context_t *const    p_sys_ctx,
                                  const fp_disp_session_data_t *const p_sess_data,
                                  const fp_disp_session_type_t        sess_type);

/*
***************************************************************************************************
* INTERNAL (STATIC) VARIABLES DEFINITION/DECLARATION
***************************************************************************************************
*/

/*
***************************************************************************************************
* EXTERNAL (NON STATIC) ROUTINES DEFINITION
***************************************************************************************************
*/
void fp_disp_session_mgr_init(fp_dispatch_sys_context_t *const p_sys_ctx)
{
    static const fp_disp_session_attributes_t *p_attr_map_per_type[FP_DISP_SESSION_TYPE_MAX] = {
        [FP_DISP_SESSION_TYPE_CLIENT] = &fp_disp_client_sess_attrib,
        [FP_DISP_SESSION_TYPE_SERVER] = &fp_disp_server_sess_attrib
    };

    if (NULL != p_sys_ctx)
    {
        // Initialize the session callbacks structure
        memset(&p_sys_ctx->session_callbacks, 0, sizeof(fp_user_session_callbacks_t));

        for (uint8_t sess_type_id = 0; sess_type_id < FP_DISP_SESSION_TYPE_MAX; sess_type_id++)
        {
            fp_disp_session_data_t sess_data;
            fp_disp_session_mgr_get_session_data(p_sys_ctx, (fp_disp_session_type_t)sess_type_id, &sess_data);

            FP_ARCH_TRACE_DEBUG("Session pool init: type=%u, count=%u", sess_type_id, sess_data.max_session_cnt);

            sess_data.p_metrics->open_session_cnt      = 0;
            sess_data.p_metrics->active_session_cnt    = 0;
            sess_data.p_metrics->closed_session_cnt    = 0;
            sess_data.p_metrics->timed_out_session_cnt = 0;

            fp_disp_session_base_t *p_sess;

            for (uint16_t sess_idx = 0; sess_idx < sess_data.max_session_cnt; sess_idx++)
            {
                p_sess = fp_disp_session_mgr_get_base_ptr((uint8_t *)sess_data.p_session_pool, (fp_disp_session_type_t)sess_type_id, sess_idx);

                base_init_session(p_sess);

                // initialize session-specific vtable interfaces
                p_sess->p_session_attr = (const void *)p_attr_map_per_type[sess_type_id];

                (*((const fp_disp_session_attributes_t *)p_sess->p_session_attr)->p_init_func)(p_sess);
            }
        }
    }
    else
    {
        FP_ARCH_TRACE_ERROR("Invalid argument: p_sys_ctx=%p in fp_disp_session_mgr_init", p_sys_ctx);
    }
}

fp_disp_session_base_t *fp_disp_session_mgr_open_session(fp_dispatch_sys_context_t *const p_sys_ctx,
                                                         void                            *p_comm_params,
                                                         const fp_disp_session_type_t     sess_type)
{
    fp_disp_session_base_t *p_sess = NULL;

    if ((NULL == p_sys_ctx) || (sess_type >= FP_DISP_SESSION_TYPE_MAX))
    {
        FP_ARCH_TRACE_ERROR("Invalid argument: p_sys_ctx=%p, sess_type=%u (max=%u) in fp_disp_session_mgr_open_session",
                            p_sys_ctx, sess_type, FP_DISP_SESSION_TYPE_MAX);

        return NULL;
    }

    fp_disp_session_data_t sess_data;
    fp_disp_session_mgr_get_session_data(p_sys_ctx, sess_type, &sess_data);

    FP_ARCH_TRACE_DEBUG("Session open request: type=%u", sess_type);

    void *p_section_lock = p_sys_ctx->p_section_locks[sess_data.section_lock_id];

    if (!fp_arch_lock_section(p_section_lock))
    {
        FP_ARCH_TRACE_ERROR("Lock acquire failed: type=session_mgr, handle=%p, context=session_open, sess_type=%u",
                            p_section_lock, sess_type);

        return NULL;
    }

    fp_disp_session_base_t *p_sess_entry;

    for (uint16_t sess_idx = 0; sess_idx < sess_data.max_session_cnt; sess_idx++)
    {
        p_sess_entry = fp_disp_session_mgr_get_base_ptr((uint8_t *)sess_data.p_session_pool, sess_type, sess_idx);

        if (FP_SESSION_STATE_INACTIVE == atomic_load(&p_sess_entry->state))
        {
            atomic_store(&p_sess_entry->state, FP_SESSION_STATE_OPENED);

            if (sess_data.p_metrics->open_session_cnt < UINT32_MAX)
            {
                sess_data.p_metrics->open_session_cnt++;
            }

            if (sess_data.p_metrics->active_session_cnt < UINT32_MAX)
            {
                sess_data.p_metrics->active_session_cnt++;
            }

            // pass communication parameters to the session
            p_sess_entry->p_comm_params = p_comm_params;
            p_sess                      = p_sess_entry;

            // Call the user-provided open session handler if it exists and a session was successfully opened
            if (NULL != p_sys_ctx->session_callbacks.p_open)
            {
                bool user_open_session_success = (*p_sys_ctx->session_callbacks.p_open)(p_sess);

                if (!user_open_session_success)
                {
                    FP_ARCH_TRACE_DEBUG("Session open failed: user_callback_failed, session_id=%p, type=%u",
                                        p_sess, sess_type);

                    fp_disp_session_mgr_close_session(p_sys_ctx, p_sess);

                    p_sess = NULL;
                }
            }

            break;
        }
    }

    fp_arch_unlock_section(p_section_lock);

    return p_sess;
}

fp_disp_session_base_t *fp_disp_session_mgr_find_session(fp_dispatch_sys_context_t *const p_sys_ctx,
                                                         const fp_disp_session_type_t     sess_type,
                                                         const fp_msg_hdr_t *const        p_msg_hdr)
{
    fp_disp_session_base_t *p_sess = NULL;

    if ((NULL == p_sys_ctx) || (NULL == p_msg_hdr) || (sess_type >= FP_DISP_SESSION_TYPE_MAX))
    {
        FP_ARCH_TRACE_ERROR("Invalid argument: p_sys_ctx=%p, p_msg_hdr=%p, sess_type=%u (max=%u) in fp_disp_session_mgr_find_session",
                            p_sys_ctx, p_msg_hdr, sess_type, FP_DISP_SESSION_TYPE_MAX);

        return NULL;
    }

    fp_disp_session_data_t sess_data = { 0 };
    fp_disp_session_mgr_get_session_data(p_sys_ctx, sess_type, &sess_data);

    void *p_section_lock = p_sys_ctx->p_section_locks[sess_data.section_lock_id];

    if (!fp_arch_lock_section(p_section_lock))
    {
        FP_ARCH_TRACE_ERROR("Lock acquire failed: type=session_mgr, handle=%p, context=session_find, sess_type=%u",
                            p_section_lock, sess_type);

        return NULL;
    }

    fp_disp_session_base_t             *p_sess_iter;
    const fp_disp_session_attributes_t *p_sess_attr;

    for (uint16_t sess_idx = 0; sess_idx < sess_data.max_session_cnt; sess_idx++)
    {
        p_sess_iter = fp_disp_session_mgr_get_base_ptr((uint8_t *)sess_data.p_session_pool, sess_type, sess_idx);
        p_sess_attr = (const fp_disp_session_attributes_t *)p_sess_iter->p_session_attr;

        fp_arch_assert((NULL != p_sess_attr) && (NULL != p_sess_attr->p_is_matching));

        const fp_session_state_t state = atomic_load(&p_sess_iter->state);

        // a deferred session still takes the response it is being delivered; any other deferred session
        // is about to be closed (e.g. timed out) and must not take a late response
        if ((FP_SESSION_STATE_INACTIVE != state) &&
            ((FP_SESSION_STATE_DEFERRED != state) || (FP_SESSION_DEFERRED_DELIVER == p_sess_iter->deferred_action)) &&
            (NULL != p_sess_attr) &&
            (NULL != p_sess_attr->p_is_matching) &&
            ((*p_sess_attr->p_is_matching)(p_sess_iter, p_msg_hdr)))
        {
            p_sess = p_sess_iter;
            break;
        }
    }

    fp_arch_unlock_section(p_section_lock);

    return p_sess;
}

void fp_disp_session_mgr_close_session(fp_dispatch_sys_context_t *const p_sys_ctx,
                                       fp_disp_session_base_t *const    p_session)
{
    if ((NULL == p_sys_ctx) || (NULL == p_session) ||
        ((NULL != p_session) &&
         ((NULL == p_session->p_session_attr) ||
          (NULL == ((const fp_disp_session_attributes_t *)p_session->p_session_attr)->p_init_func))))
    {
        FP_ARCH_TRACE_ERROR("Invalid argument: p_sys_ctx=%p, p_session=%p, p_session_attr=%p in fp_disp_session_mgr_close_session",
                            p_sys_ctx, p_session, (p_session ? p_session->p_session_attr : NULL));

        return;
    }

    fp_disp_session_data_t              sess_data     = { 0 };
    const fp_disp_session_attributes_t *p_sess_attrib = (const fp_disp_session_attributes_t *)p_session->p_session_attr;

    fp_disp_session_mgr_get_session_data(p_sys_ctx, p_sess_attrib->sess_type, &sess_data);

    FP_ARCH_TRACE_DEBUG("Session close: session_id=%p, request='%u:%lu:%u', type=%u",
                        p_session, p_session->req_fp_hdr.iface_id, p_session->req_fp_hdr.func_id, p_session->req_fp_hdr.cmd_id, p_sess_attrib->sess_type);

    void *p_section_lock = p_sys_ctx->p_section_locks[sess_data.section_lock_id];

    if (!fp_arch_lock_section(p_section_lock))
    {
        FP_ARCH_TRACE_ERROR("Lock acquire failed: type=session_mgr, handle=%p, context=session_close, session_id=%p",
                            p_section_lock, p_session);

        // nothing has run yet: the session tracker retries the whole close (see defer_failed_close)
        defer_failed_close(p_session, p_sess_attrib->sess_type);

        return;
    }

    // holding the lock while the tracker's locked scan is in progress means this thread is the tracker:
    // a close from its locked phase would run the release handler under the lock
    fp_arch_break_assert(!((FP_DISP_SESSION_TYPE_CLIENT == p_sess_attrib->sess_type) && p_sys_ctx->client_track_locked));

    // Call the user-provided close session handler if it exists
    if (NULL != p_sys_ctx->session_callbacks.p_close)
    {
        (*p_sys_ctx->session_callbacks.p_close)(p_session);
    }

    // the transport has released the session: take the release handler and the parameters it reports
    // while p_comm_params is still assigned (base_init_session clears it)
    fp_session_released_handler_t p_released_handler = NULL;
    void *const                   p_comm_params      = p_session->p_comm_params;

    if (NULL != p_sess_attrib->p_release_func)
    {
        p_released_handler = (*p_sess_attrib->p_release_func)(p_session);
    }

    base_init_session(p_session);

    (*p_sess_attrib->p_init_func)(p_session);

    inc_up_to(&sess_data.p_metrics->closed_session_cnt, UINT32_MAX);
    safe_dec(&sess_data.p_metrics->active_session_cnt);

    fp_arch_unlock_section(p_section_lock);

    // application code runs without the lock (see fp_session_released_handler_t)
    if (NULL != p_released_handler)
    {
        (*p_released_handler)(p_comm_params);
    }
}

void fp_disp_session_mgr_track_sessions(fp_dispatch_sys_context_t *const p_sys_ctx)
{
    fp_arch_break_assert(NULL != p_sys_ctx);

    if (NULL == p_sys_ctx)
    {
        FP_ARCH_TRACE_ERROR("Invalid argument: p_sys_ctx=%p in fp_disp_session_mgr_track_sessions", p_sys_ctx);

        return;
    }

    for (uint8_t sess_type_id = 0; sess_type_id < FP_DISP_SESSION_TYPE_MAX; sess_type_id++)
    {
        fp_disp_session_data_t sess_data;
        fp_disp_session_mgr_get_session_data(p_sys_ctx, (fp_disp_session_type_t)sess_type_id, &sess_data);

        void *p_section_lock = p_sys_ctx->p_section_locks[sess_data.section_lock_id];
        bool  is_client      = (FP_DISP_SESSION_TYPE_CLIENT == (fp_disp_session_type_t)sess_type_id);

        // phase 1, under the lock: decide what happens to each session; client sessions that need
        // application code are only marked (DEFERRED)
        if (fp_arch_lock_section(p_section_lock))
        {
            p_sys_ctx->client_track_locked = is_client;

            for (uint16_t sess_idx = 0; sess_idx < sess_data.max_session_cnt; sess_idx++)
            {
                fp_disp_session_base_t *const p_sess = fp_disp_session_mgr_get_base_ptr((uint8_t *)sess_data.p_session_pool, (fp_disp_session_type_t)sess_type_id, sess_idx);

                track_session(p_sys_ctx, p_sess);
            }

            p_sys_ctx->client_track_locked = false;

            fp_arch_unlock_section(p_section_lock);
        }
        else
        {
            FP_ARCH_TRACE_ERROR("Lock acquire failed: type=session_mgr, handle=%p, context=session_track, sess_type=%u",
                                p_section_lock, sess_type_id);
        }

        // phase 2, without the lock: carry out the deferred actions (for a server session, only the
        // retry of a close that could not take the lock)
        run_deferred_sessions(p_sys_ctx, &sess_data, (fp_disp_session_type_t)sess_type_id);
    }
}

void fp_disp_session_mgr_register_callbacks(fp_dispatch_sys_context_t *const         p_sys_ctx,
                                            const fp_user_session_callbacks_t *const p_callbacks)
{
    if (NULL == p_sys_ctx)
    {
        FP_ARCH_TRACE_ERROR("Invalid argument: p_sys_ctx=%p in fp_disp_session_mgr_register_callbacks", p_sys_ctx);
        return;
    }

    if (NULL == p_callbacks)
    {
        // Clear all callbacks
        memset(&p_sys_ctx->session_callbacks, 0, sizeof(fp_user_session_callbacks_t));
    }
    else
    {
        // Copy the callbacks
        p_sys_ctx->session_callbacks = *p_callbacks;
    }
}
/*
***************************************************************************************************
* INTERNAL (STATIC) ROUTINES DEFINITION
***************************************************************************************************
*/
static inline void fp_disp_session_mgr_get_session_data(fp_dispatch_sys_context_t *const p_sys_ctx,
                                                        const fp_disp_session_type_t     sess_type,
                                                        fp_disp_session_data_t *const    p_sess_data)
{
    fp_arch_assert((NULL != p_sys_ctx) && (NULL != p_sess_data) && (sess_type < FP_DISP_SESSION_TYPE_MAX));
    static_assert(FP_DISP_SESSION_TYPE_MAX == 2, "The code below may need to be changed to account for other types of sessions");

    if (FP_DISP_SESSION_TYPE_SERVER == sess_type)
    {
        p_sess_data->p_session_pool  = (fp_disp_session_base_t *)p_sys_ctx->server_session_pools;
        p_sess_data->p_metrics       = &p_sys_ctx->server_metrics;
        p_sess_data->section_lock_id = FP_LOCK_SECTION_SERVER_SESSION;
        p_sess_data->max_session_cnt = MAX_SERVER_SESSIONS_COUNT;
    }
    else
    { // FP_DISP_SESSION_TYPE_CLIENT
        p_sess_data->p_session_pool  = (fp_disp_session_base_t *)p_sys_ctx->client_session_pools;
        p_sess_data->p_metrics       = &p_sys_ctx->client_metrics;
        p_sess_data->section_lock_id = FP_LOCK_SECTION_CLIENT_SESSION;
        p_sess_data->max_session_cnt = MAX_CLIENT_SESSIONS_COUNT;
    }
}

static inline fp_disp_session_base_t *fp_disp_session_mgr_get_base_ptr(uint8_t *const               p_session_pool,
                                                                       const fp_disp_session_type_t sess_type,
                                                                       const uint16_t               sess_idx)
{
    fp_arch_assert(sess_type < FP_DISP_SESSION_TYPE_MAX);
    static_assert(FP_DISP_SESSION_TYPE_MAX == 2, "The code below may need to be changed to account for other types of sessions");

    if (FP_DISP_SESSION_TYPE_SERVER == sess_type)
    {
        return (fp_disp_session_base_t *)&((fp_disp_server_session_t *)p_session_pool)[sess_idx];
    }
    else
    {
        return (fp_disp_session_base_t *)&((fp_disp_client_session_t *)p_session_pool)[sess_idx];
    }
}

static void inc_up_to(uint32_t *const p_var, const uint32_t max)
{
    fp_arch_assert(NULL != p_var);

    if (*p_var < max)
    {
        ++(*p_var);
    }
}

static void safe_dec(uint32_t *const p_var)
{
    fp_arch_assert(NULL != p_var);

    if (*p_var > 0)
    {
        (*p_var)--;
    }
}

static void base_init_session(fp_disp_session_base_t *const p_session)
{
    fp_arch_assert(NULL != p_session);

    p_session->req_fp_hdr.cmd_id   = UINT16_MAX;
    p_session->req_fp_hdr.iface_id = UINT16_MAX;
    p_session->req_fp_hdr.func_id  = UINT32_MAX;
    p_session->req_fp_hdr.status   = FP_CMD_STATUS_MAX;
    atomic_store(&p_session->state, FP_SESSION_STATE_INACTIVE);
    p_session->timeout         = 0;
    p_session->p_comm_params   = NULL;
    p_session->deferred_action = (uint8_t)FP_SESSION_DEFERRED_NONE;
    fp_arch_stop_timer(&p_session->timer_hnd);
}

static void track_session(fp_dispatch_sys_context_t *const p_sys_ctx,
                          fp_disp_session_base_t *const    p_sess)
{
    fp_arch_break_assert(NULL != p_sess);

    if ((NULL != p_sess) && (FP_SESSION_STATE_ACTIVE == atomic_load(&p_sess->state)))
    {
        // leave standard timeout session tracking active by default unless overridden by user-tracking handler
        fp_session_track_action_t track_action = FP_DISP_TRACK_ACTION_KEEP_SESSION_ACTIVE;

        // Call the user-provided tracking function first to handle the communication session (e.g. specific reception handling)
        if (NULL != p_sys_ctx->session_callbacks.p_track)
        {
            track_action = (*p_sys_ctx->session_callbacks.p_track)(p_sess);
        }

        const bool is_client = (FP_DISP_SESSION_TYPE_CLIENT == ((const fp_disp_session_attributes_t *)(p_sess->p_session_attr))->sess_type);

        if ((FP_DISP_TRACK_ACTION_DELIVER == track_action) &&
            ((false == is_client) || (NULL == p_sys_ctx->session_callbacks.p_deliver)))
        {
            // nothing could deliver the response: keep tracking, the session times out as usual
            FP_ARCH_TRACE_ERROR("Track action DELIVER needs a client session and a p_deliver callback: session_id=%p",
                                p_sess);
            fp_arch_break_assert(false);

            track_action = FP_DISP_TRACK_ACTION_KEEP_SESSION_ACTIVE;
        }

        if (FP_DISP_TRACK_ACTION_DELIVER == track_action)
        {
            // the response is dispatched after the lock is released (p_deliver)
            defer_session(p_sess, FP_SESSION_DEFERRED_DELIVER);
        }
        else if (FP_DISP_TRACK_ACTION_CLOSE_SESSION == track_action)
        {
            // user tracking confirmed that the session can be closed; a client session is closed after the
            // lock is released, so that its release handler does not run under the lock
            if (is_client)
            {
                defer_session(p_sess, FP_SESSION_DEFERRED_CLOSE);
            }
            else
            {
                fp_disp_session_mgr_close_session(p_sys_ctx, p_sess);
            }
        }
        else
        {
            // the session is still open, so track timeouts...
            p_track_session_t p_track_session = ((const fp_disp_session_attributes_t *)(p_sess->p_session_attr))->p_track_session;

            fp_arch_break_assert(NULL != p_track_session);

            if (NULL != p_track_session)
            {
                (*p_track_session)(p_sys_ctx, p_sess);
            }
        }
    }
}

static void defer_session(fp_disp_session_base_t *const     p_sess,
                          const fp_session_deferred_action_t action)
{
    fp_arch_assert(NULL != p_sess);
    fp_arch_assert((FP_SESSION_DEFERRED_NONE < action) && (FP_SESSION_DEFERRED_MAX > action));

    p_sess->deferred_action = (uint8_t)action;
    atomic_store(&p_sess->state, FP_SESSION_STATE_DEFERRED);
}

static void defer_failed_close(fp_disp_session_base_t *const p_sess,
                               const fp_disp_session_type_t  sess_type)
{
    fp_arch_assert(NULL != p_sess);

    fp_session_state_t state = atomic_load(&p_sess->state);

    if ((FP_SESSION_STATE_OPENED != state) &&
        !((FP_SESSION_STATE_ACTIVE == state) && (FP_DISP_SESSION_TYPE_SERVER == sess_type)))
    {
        // DEFERRED: run_deferred_session set CLOSE before this close, so the next pass retries it;
        // INACTIVE: nothing to close; an ACTIVE client session is only closed from DEFERRED
        return;
    }

    // an opened session belongs to the thread whose close failed, and that thread treats its communication
    // parameters as its own again once it returns (a refused request, a finished synchronous request), with
    // no notice of this deferral: the retried close must not hand them to p_close
    if (FP_SESSION_STATE_OPENED == state)
    {
        p_sess->p_comm_params = NULL;
    }

    // the action is set before the state: the tracker reads the action once it sees DEFERRED. A server
    // session closed by the tracker meanwhile is no longer ACTIVE, so the exchange fails and the action,
    // meaningful only in DEFERRED, is never read.
    p_sess->deferred_action = (uint8_t)FP_SESSION_DEFERRED_CLOSE;

    if (atomic_compare_exchange_strong(&p_sess->state, &state, FP_SESSION_STATE_DEFERRED))
    {
        FP_ARCH_TRACE_DEBUG("Session close deferred after lock failure: session_id=%p, request='%u:%lu:%u', type=%u",
                            p_sess, p_sess->req_fp_hdr.iface_id, p_sess->req_fp_hdr.func_id, p_sess->req_fp_hdr.cmd_id, sess_type);
    }
}

static void run_deferred_sessions(fp_dispatch_sys_context_t *const    p_sys_ctx,
                                  const fp_disp_session_data_t *const p_sess_data,
                                  const fp_disp_session_type_t        sess_type)
{
    // Only fp_disp_session_mgr_track_sessions clears the DEFERRED state, and sessions are only allocated
    // from INACTIVE, so reading the pool here is safe. DEFERRED is set, action written before the state:
    // - under the client-session lock, by the tracker or by the async response path (ACTIVE client only);
    // - without the lock, by a close that could not take it (defer_failed_close: OPENED sessions, which
    //   their opener owns, and ACTIVE server sessions, through a compare-exchange).
    // A session left DEFERRED by an earlier pass (its close could not take the lock), or marked after
    // this pass's locked phase, is closed by this pass or the next.
    for (uint16_t sess_idx = 0; sess_idx < p_sess_data->max_session_cnt; sess_idx++)
    {
        fp_disp_session_base_t *const p_sess = fp_disp_session_mgr_get_base_ptr((uint8_t *)p_sess_data->p_session_pool, sess_type, sess_idx);

        if (FP_SESSION_STATE_DEFERRED == atomic_load(&p_sess->state))
        {
            run_deferred_session(p_sys_ctx, p_sess);
        }
    }
}

static void run_deferred_session(fp_dispatch_sys_context_t *const p_sys_ctx,
                                 fp_disp_session_base_t *const    p_sess)
{
    fp_arch_assert((NULL != p_sys_ctx) && (NULL != p_sess));

    const fp_disp_session_attributes_t *p_sess_attrib = (const fp_disp_session_attributes_t *)p_sess->p_session_attr;

    switch ((fp_session_deferred_action_t)p_sess->deferred_action)
    {
        case FP_SESSION_DEFERRED_DELIVER:
        {
            fp_session_track_action_t deliver_action = FP_DISP_TRACK_ACTION_KEEP_SESSION_ACTIVE;

            if (NULL != p_sys_ctx->session_callbacks.p_deliver)
            {
                deliver_action = (*p_sys_ctx->session_callbacks.p_deliver)(p_sess);
            }

            if (FP_DISP_TRACK_ACTION_CLOSE_SESSION != deliver_action)
            {
                // not delivered (e.g. the frame did not match): keep tracking; the timeout still applies
                p_sess->deferred_action = (uint8_t)FP_SESSION_DEFERRED_NONE;
                atomic_store(&p_sess->state, FP_SESSION_STATE_ACTIVE);

                return;
            }

            break;
        }

        case FP_SESSION_DEFERRED_TIMEOUT:
        {
            if (NULL != p_sess_attrib->p_timeout_func)
            {
                (*p_sess_attrib->p_timeout_func)(p_sess);
            }

            break;
        }

        case FP_SESSION_DEFERRED_CLOSE:
        {
            break;
        }

        default:
        {
            FP_ARCH_TRACE_ERROR("Invalid deferred action: session_id=%p, action=%u", p_sess, p_sess->deferred_action);
            fp_arch_break_assert(false);

            break;
        }
    }

    // the application has been told; whatever happens below, nothing above runs again for this session
    p_sess->deferred_action = (uint8_t)FP_SESSION_DEFERRED_CLOSE;

    FP_ARCH_TRACE_DEBUG("Session close (deferred): session_id=%p, request='%u:%lu:%u'",
                        p_sess, p_sess->req_fp_hdr.iface_id, p_sess->req_fp_hdr.func_id, p_sess->req_fp_hdr.cmd_id);

    // a close that cannot take the lock leaves the session DEFERRED/CLOSE: the next pass retries it
    fp_disp_session_mgr_close_session(p_sys_ctx, p_sess);
}
