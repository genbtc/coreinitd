#ifndef COREINITD_EXEC_SEQ_H
#define COREINITD_EXEC_SEQ_H

#include <sys/types.h>
#include "unit_loader.h"
#include "exec_hooks.h"

/*
 * Asynchronous Exec*= command sequences driven by the sd-event loop.
 *
 * exec_run_list() (exec_hooks.c) blocks the manager while commands run. A sequence runs the same
 * commands (prefixes, specifiers, builtins, per-command timeout, process-group kill) one after
 * another without blocking: the next command starts when the previous one is reaped, so other
 * services, the control socket and timers keep running. Without an event loop (unit tests) it
 * falls back to the blocking runner and completes before exec_seq_start() returns.
 */
typedef struct ExecSeq ExecSeq;

/* Passed to the done callback instead of a failure count when an ExecCondition= command exited
 * with a status of 1-254: the unit is skipped (not an error). */
#define EXEC_SEQ_SKIPPED (-1)

/* Called once, with the number of failed commands (those not ignored by '-'). The sequence is
 * freed after the callback returns; the callback must not call exec_seq_cancel() on it. */
typedef void (*ExecSeqDone)(void *userdata, int failures);

/*
 * Start a sequence over `list` of `unit` (both must outlive it). `ctx` is copied.
 * Returns 0 on success: *out is the running sequence, or NULL if it already completed (the done
 * callback has then run before this function returned, also when the list is empty).
 * Returns -1 on error (nothing ran, no callback).
 */
int exec_seq_start(const Unit *unit, const UnitStringList *list, const char *label,
                   int timeout_sec, int stop_on_failure, const ExecContext *ctx,
                   ExecSeqDone done, void *userdata, ExecSeq **out);

/* Abort a running sequence without calling its callback; kills the current command's group. */
void exec_seq_cancel(ExecSeq *seq);

/* Feed a reaped child to the sequences. Returns 1 if `pid` belonged to one. */
int exec_seq_reap(pid_t pid, int status);

#endif
