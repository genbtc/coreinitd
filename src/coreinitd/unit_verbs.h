#ifndef COREINITD_UNIT_VERBS_H
#define COREINITD_UNIT_VERBS_H

#include <stdio.h>
#include <stddef.h>
#include "unit_loader.h"

/*
 * Registry of the unit-file verbs (keys) coreinitd knows about, and how far
 * each one is implemented. It drives the warnings printed with --verbose when
 * a unit file uses something coreinitd does not handle yet, and doubles as the
 * project's TODO list for unit-file compatibility: to implement a verb, add
 * its parsing/runtime support and flip its entry in unit_verbs.c.
 */

typedef enum {
    VERB_IMPLEMENTED,    /* parsed and acted on (the note may list limits) */
    VERB_PARSED_ONLY,    /* parsed and stored, but the runtime ignores it */
    VERB_UNIMPLEMENTED   /* a real systemd verb coreinitd does not parse yet */
} VerbStatus;

typedef enum {
    VERB_CLASS_OK,             /* nothing to report */
    VERB_CLASS_PARSED_ONLY,
    VERB_CLASS_UNIMPLEMENTED,
    VERB_CLASS_WRONG_SECTION,  /* known, but valid in another section */
    VERB_CLASS_UNKNOWN,        /* not a verb coreinitd (or systemd) knows */
    VERB_CLASS_NO_SECTION      /* key outside any known [Section] */
} VerbClass;

/* Verbose diagnostics switch (--verbose). Off by default. */
void coreinitd_set_verbose(int on);
int coreinitd_verbose(void);

/* "Unit", "Service", ... (or "?" for unknown sections). */
const char *unit_section_name(UnitSection section);

/*
 * Classify `key` found in `section`. For anything other than VERB_CLASS_OK a
 * human-readable explanation is written to `msg` (it starts after "KEY= ").
 */
VerbClass unit_verb_classify(UnitSection section, const char *key, char *msg, size_t msg_len);

/* Is `key` a hardening option (ignoring it weakens the unit's sandbox)? */
int unit_verb_is_security(const char *key);

/* Print the whole registry (--list-verbs). */
void unit_verbs_print_table(FILE *out);

#endif
