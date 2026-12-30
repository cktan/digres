/*-------------------------------------------------------------------------
 *
 * procsignal.c
 *	  Routines for interprocess signaling
 *
 *
 * Portions Copyright (c) 1996-2025, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 * Portions Copyright (c) 2026, CK Tan: the changes for digres,
 * under the MIT License (https://github.com/cktan/digres/blob/main/LICENSE)
 *
 * IDENTIFICATION
 *	  src/backend/storage/ipc/procsignal.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <mutex>

#include "libpq/libpq-be.h"
#include "miscadmin.h"
#include "port/pg_bitutils.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/proc.h"
#include "storage/session_registry.h"
#include "storage/sinval.h"
#include "utils/control_block.h"
#include "tcop/tcopprot.h"
#include "utils/memutils.h"
#include "utils/timeout.h"
#include "utils/wait_event.h"

/*
 * Send a query cancellation signal to backend.
 *
 * Note: This is called from a backend process before authentication.  The
 * session is found by its record, whose cancel key is read under
 * shmem->cancel_key_mutex (session_set_cancel_key()).  PIDs are reused, so a
 * signal sent by PID is racy anyway, although OS's avoid reusing PIDs too
 * soon; the record is the session's alone, so an ended one is interrupted
 * harmlessly.
 */
void SendCancelRequest(int backendPID, const uint8 *cancel_key,
                       int cancel_key_len) {
  session_ref_t record;
  bool match;

  if (backendPID == 0) {
    ereport(LOG, (errmsg("invalid cancel request with PID 0")));
    return;
  }

  record = session_by_pid(backendPID);
  if (record == nullptr) {
    ereport(LOG, (errmsg("PID %d in cancel request did not match any process",
                         backendPID)));
    return;
  }
  {
    /* The session sets its key under this mutex. */
    std::lock_guard<std::mutex> lock(shmem->cancel_key_mutex);

    match =
        record->cancel_key_length != 0 &&
        record->cancel_key_length == cancel_key_len &&
        timingsafe_bcmp(record->cancel_key, cancel_key, cancel_key_len) == 0;
  }
  if (match) {
    /* Found a match; signal that backend to cancel current op */
    ereport(DEBUG2,
            (errmsg_internal(
                "processing cancel request: sending SIGINT to process %d",
                backendPID)));

    session_interrupt(record, INTERRUPT_CANCEL);
  } else {
    /* Right PID, wrong key: no way, Jose */
    ereport(LOG,
            (errmsg("wrong key in cancel request for process %d", backendPID)));
  }
}

/* This thread's handler of each interrupt bit, NULL for none. */
static thread_local /*LOCAL*/ interrupt_handler_t interrupt_handlers[32];

/* Make handler the one this thread runs for bit. */
void SetInterruptHandler(uint32 bit, interrupt_handler_t handler) {
  Assert(bit != 0 && (bit & (bit - 1)) == 0);
  interrupt_handlers[pg_rightmost_one_pos32(bit)] = handler;
}

/* Run this thread's handlers of bits now. */
void InterruptSelf(uint32 bits) {
  while (bits != 0) {
    interrupt_handler_t handler =
        interrupt_handlers[pg_rightmost_one_pos32(bits)];

    bits &= bits - 1;
    if (handler != NULL)
      handler();
  }
}

/*
 * Leave bits pending for this thread, to run at its next wait or
 * CHECK_FOR_INTERRUPTS(): for a handler whose work may not be done where
 * it runs.
 */
void InterruptSelfLater(uint32 bits) { sm_interrupt(sm_thread_self(), bits); }

/*
 * Do the connection check that is due, as ProcessInterrupts() does, but
 * raise no error: a lost client sets ClientConnectionLost, and one still
 * there arms the next check.
 */
static void check_client_connection(void) {
  CheckClientConnectionPending = false;
  if (tcb->guc.client_connection_check_interval <= 0 || NULL == MyProcPort)
    return;

  /* Not pq_check_connection(), whose wait event set may raise an error. */
  struct pollfd p = {MyProcPort->sock, POLLRDHUP, 0};

  if (0 < poll(&p, 1, 0) &&
      0 != (p.revents & (POLLRDHUP | POLLHUP | POLLERR))) {
    ClientConnectionLost = true;
    InterruptPending = true;
  } else
    enable_timeout_after(CLIENT_CONNECTION_CHECK_TIMEOUT,
                         tcb->guc.client_connection_check_interval);
}

/*
 * Whether this thread is to stop work in sm that cannot be retried, such
 * as a bulk load's final sort, or a write that waits for another
 * transaction (sm_sys.h's sm_set_stop_fn): whether ProcessInterrupts()
 * would raise an error.  It runs inside sm, so it raises none.
 * 1. A quit stops it, and stays pending: its handler ends the server.
 * 2. Take a pending ALARM and run its handler: a timeout due sets its flag
 *    or raises a cancel.  Then take a cancel and an end, whose handlers
 *    set flags too.  None is left pending: it would end sm's next wait.
 * 3. With interrupts held off, stop nothing, as ProcessInterrupts() acts
 *    on nothing then.
 * 4. Do a connection check that is due.
 * 5. Stop for an end, a lost client, a transaction's timeout, or a cancel
 *    not held off.  The flags stay for the next CHECK_FOR_INTERRUPTS().
 */
bool InterruptsStopWork(void) {
  if (0 != (sm_pending() & INTERRUPT_QUIT))
    return true;
  InterruptSelf(sm_take(INTERRUPT_ALARM));
  InterruptSelf(sm_take(INTERRUPT_CANCEL | INTERRUPT_DIE));
  if (InterruptHoldoffCount != 0 || CritSectionCount != 0)
    return false;
  if (CheckClientConnectionPending)
    check_client_connection();
  return ProcDiePending || ClientConnectionLost ||
         (TransactionTimeoutPending && tcb->guc.TransactionTimeout > 0) ||
         (QueryCancelPending && QueryCancelHoldoffCount == 0);
}

/* Run the handler of each bit pending for this thread, taking them. */
void DeliverInterrupts(void) {
  if (MyInterrupts->load(std::memory_order_relaxed) == 0)
    return;
  InterruptSelf(sm_take(INTERRUPT_ALL));
}

/*
 * The interrupt bits of what a signal asked of a process, for the
 * postmaster, which still speaks to its children in signals, and the SQL
 * functions that send them.  0 for a signal that has no bit.
 */
uint32 InterruptsOfSignal(int sig) {
  switch (sig) {
  case SIGINT:
    return INTERRUPT_CANCEL;
  case SIGTERM:
    return INTERRUPT_DIE;
  case SIGQUIT:
    return INTERRUPT_QUIT;
  case SIGHUP:
    return INTERRUPT_RELOAD;
  default:
    return 0;
  }
}
