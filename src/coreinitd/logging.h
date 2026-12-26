// logging.h — capture of service output (StandardOutput=/StandardError= journal|syslog)
#ifndef COREINITD_LOGGING_H
#define COREINITD_LOGGING_H

#include "unit_loader.h"

/* 1 if one of the unit's output streams goes to the logging backend. */
int logging_unit_captures(const Unit *unit);

/* Parent side, before fork(): make sure the unit's capture pipe exists. */
void logging_prepare(const Unit *unit);

/* Child side: the write end of the unit's capture pipe, or -1. */
int logging_child_fd(const Unit *unit);

/* Read whatever is still waiting in the pipes (shutdown). */
void logging_shutdown(void);

/* "journal", "journal+console", "syslog" or "syslog+console". */
int logging_spec_is_capture(const char *spec);

/* Priority names ("err", "warning", "3") and facilities ("daemon", "local3"); -1 if unknown. */
int logging_parse_level(const char *text);
int logging_parse_facility(const char *text);

#endif
