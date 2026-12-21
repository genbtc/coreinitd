#include "exec_seq.h"
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <systemd/sd-event.h>
#include "event_loop.h"

struct ExecSeq {
    ExecSeq *next;
    const Unit *unit;
    const UnitStringList *list;
    char label[32];
    int timeout_sec;
    int stop_on_failure;

    ExecContext ctx;
    char result_buf[24], code_buf[24], status_buf[24];

    size_t index;           /* next list entry to run */
    int failures;
    int ignoring;           /* the running command has the '-' prefix */
    int timed_out;
    int skipped;            /* ExecCondition= exited 1-254: the unit is skipped, not failed */
    pid_t pid;              /* running command, or -1 */
    sd_event_source *timer;

    ExecSeqDone done;
    void *userdata;
    int *sync_flag;         /* set when the sequence finishes while exec_seq_start() is still running */
};

static ExecSeq *active_list = NULL;

static void unlink_seq(ExecSeq *seq) {
    for (ExecSeq **p = &active_list; *p; p = &(*p)->next) {
        if (*p == seq) {
            *p = seq->next;
            return;
        }
    }
}

static void disarm(ExecSeq *seq) {
    if (seq->timer) {
        sd_event_source_set_enabled(seq->timer, SD_EVENT_OFF);
        sd_event_source_unref(seq->timer);
        seq->timer = NULL;
    }
}

static void step(ExecSeq *seq);

static void finish(ExecSeq *seq) {
    if (seq->sync_flag)
        *seq->sync_flag = 1;
    disarm(seq);
    unlink_seq(seq);
    ExecSeqDone done = seq->done;
    void *ud = seq->userdata;
    int failures = seq->skipped ? EXEC_SEQ_SKIPPED : seq->failures;
    free(seq);
    if (done)
        done(ud, failures);
}

static int on_timeout(sd_event_source *s, uint64_t usec, void *userdata) {
    (void)s;
    (void)usec;
    ExecSeq *seq = userdata;

    sd_event_source_unref(seq->timer);
    seq->timer = NULL;

    if (seq->pid > 0) {
        fprintf(stderr, "[exec_seq] %s of %s timed out after %ds, killing PID %d\n",
                seq->label, seq->unit->name, seq->timeout_sec, (int)seq->pid);
        seq->timed_out = 1;
        if (kill(-seq->pid, SIGKILL) < 0)
            kill(seq->pid, SIGKILL);
        /* the SIGCHLD that follows is routed to exec_seq_reap() */
    }
    return 0;
}

/* Account for the result of the command that just ended; returns 1 if the sequence must stop. */
static int record_result(ExecSeq *seq, int ok) {
    if (ok)
        return 0;
    if (seq->ignoring) {
        fprintf(stderr, "[exec_seq] Ignoring failure of %s (prefix '-')\n", seq->label);
        return 0;
    }
    seq->failures++;
    return seq->stop_on_failure;
}

static void step(ExecSeq *seq) {
    size_t count = seq->list->count < UNIT_LIST_MAX ? seq->list->count : UNIT_LIST_MAX;

    while (seq->index < count) {
        const char *raw = seq->list->values[seq->index];
        size_t idx = seq->index++;

        if (!memchr(raw, '\0', UNIT_VALUE_LEN)) {
            fprintf(stderr, "[exec_seq] Ignoring unterminated %s entry %zu of %s\n",
                    seq->label, idx, seq->unit->name);
            seq->failures++;
            if (seq->stop_on_failure)
                break;
            continue;
        }

        ExecPrefix prefix;
        char command[UNIT_VALUE_LEN * 4];
        int prep = exec_prepare_command(seq->unit, raw, &prefix, command, sizeof(command));
        if (prep > 0)
            continue;                       /* empty entry */
        seq->ignoring = prefix.ignore_failure;
        if (prep < 0) {
            fprintf(stderr, "[exec_seq] Cannot expand specifiers in %s of %s\n", seq->label, seq->unit->name);
            if (record_result(seq, 0))
                break;
            continue;
        }

        fprintf(stderr, "[exec_hooks] %s %s: %s\n", seq->unit->name, seq->label, command);

        int status = 0;
        if (exec_try_builtin_command(command, &status)) {
            if (record_result(seq, status == 0))
                break;
            continue;
        }

        seq->ctx.exec_flags = prefix.flags;
        pid_t pid = exec_spawn_command(seq->unit, command, &seq->ctx);
        if (pid < 0) {
            if (record_result(seq, 0))
                break;
            continue;
        }

        seq->pid = pid;
        seq->timed_out = 0;

        uint64_t now;
        if (sd_event_now(event, CLOCK_MONOTONIC, &now) >= 0) {
            uint64_t limit = (uint64_t)(seq->timeout_sec > 0 ? seq->timeout_sec : 1) * 1000000ULL;
            if (sd_event_add_time(event, &seq->timer, CLOCK_MONOTONIC, now + limit, 0,
                                  on_timeout, seq) < 0)
                seq->timer = NULL;
        }
        return;                              /* wait for exec_seq_reap() */
    }

    finish(seq);
}

int exec_seq_reap(pid_t pid, int status) {
    for (ExecSeq *seq = active_list; seq; seq = seq->next) {
        if (seq->pid != pid)
            continue;

        seq->pid = -1;
        disarm(seq);

        int ok = !seq->timed_out && WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (!ok && !seq->timed_out) {
            if (WIFEXITED(status))
                fprintf(stderr, "[exec_hooks] %s exited with status %d\n", seq->label, WEXITSTATUS(status));
            else if (WIFSIGNALED(status))
                fprintf(stderr, "[exec_hooks] %s killed by signal %d\n", seq->label, WTERMSIG(status));
        }

        if (!ok && !seq->timed_out && !seq->ignoring && strcmp(seq->label, "ExecCondition") == 0 &&
            WIFEXITED(status) && WEXITSTATUS(status) >= 1 && WEXITSTATUS(status) <= 254) {
            seq->skipped = 1;                /* condition not met: stop here, without a failure */
            finish(seq);
            return 1;
        }

        if (record_result(seq, ok))
            finish(seq);
        else
            step(seq);
        return 1;
    }
    return 0;
}

int exec_seq_start(const Unit *unit, const UnitStringList *list, const char *label,
                   int timeout_sec, int stop_on_failure, const ExecContext *ctx,
                   ExecSeqDone done, void *userdata, ExecSeq **out) {
    if (out)
        *out = NULL;
    if (!unit || !list || !label)
        return -1;

    if (list->count == 0 || !event) {
        /* Nothing to run, or no event loop to drive a sequence: run it to completion now. */
        int failures = list->count == 0 ? 0
                     : exec_run_list(unit, list, label, timeout_sec, stop_on_failure, ctx);
        if (done)
            done(userdata, failures);
        return 0;
    }

    ExecSeq *seq = calloc(1, sizeof(*seq));
    if (!seq)
        return -1;

    seq->unit = unit;
    seq->list = list;
    snprintf(seq->label, sizeof(seq->label), "%s", label);
    seq->timeout_sec = timeout_sec;
    seq->stop_on_failure = stop_on_failure;
    seq->pid = -1;
    seq->done = done;
    seq->userdata = userdata;

    if (ctx) {
        seq->ctx = *ctx;
        if (ctx->service_result) {
            snprintf(seq->result_buf, sizeof(seq->result_buf), "%s", ctx->service_result);
            seq->ctx.service_result = seq->result_buf;
        }
        if (ctx->exit_code) {
            snprintf(seq->code_buf, sizeof(seq->code_buf), "%s", ctx->exit_code);
            seq->ctx.exit_code = seq->code_buf;
        }
        if (ctx->exit_status) {
            snprintf(seq->status_buf, sizeof(seq->status_buf), "%s", ctx->exit_status);
            seq->ctx.exit_status = seq->status_buf;
        }
    }

    seq->next = active_list;
    active_list = seq;

    int finished_inline = 0;
    seq->sync_flag = &finished_inline;
    step(seq);

    /* If step() already finished (and freed) the sequence, report that as NULL. */
    if (!finished_inline) {
        seq->sync_flag = NULL;
        if (out)
            *out = seq;
    }
    return 0;
}

void exec_seq_cancel(ExecSeq *seq) {
    if (!seq)
        return;

    for (ExecSeq *p = active_list; p; p = p->next) {
        if (p != seq)
            continue;
        if (seq->pid > 0) {
            if (kill(-seq->pid, SIGKILL) < 0)
                kill(seq->pid, SIGKILL);
        }
        disarm(seq);
        unlink_seq(seq);
        free(seq);
        return;
    }
}
