#ifndef COREINITD_ENABLE_H
#define COREINITD_ENABLE_H

/* 1 for the offline verbs handled by enable.c: enable, disable, is-enabled. */
int enable_is_verb(const char *word);

/*
 * `coreinitd enable|disable|is-enabled UNIT...`: manage the [Install] section of unit files in
 * `unit_dir` without a running daemon. enable creates <unit_dir>/<target>.wants/<unit> (WantedBy=)
 * and <unit_dir>/<target>.requires/<unit> (RequiredBy=) as relative symlinks to ../<unit>;
 * disable removes them; is-enabled prints "enabled"/"disabled" (exit 0/1).
 * Returns the process exit code.
 */
int enable_command(const char *unit_dir, int argc, char **argv);

#endif
