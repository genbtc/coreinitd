#ifndef COREINITD_UNIT_PATHS_H
#define COREINITD_UNIT_PATHS_H
/*
 * Where unit files are searched. Without --user/--system (and without -u) the single configured
 * directory is used, as before. --user and --system use a search path in which the first
 * directory that has a unit of a given name wins.
 */
#include <stddef.h>

#define UNIT_PATH_MAX 512
#define UNIT_DIRS_MAX 8

typedef enum { UNIT_MODE_CONFIG, UNIT_MODE_USER, UNIT_MODE_SYSTEM } UnitMode;

/*
 * Fill dirs[] (each UNIT_PATH_MAX bytes) for `mode`. `override` (-u) or, in UNIT_MODE_CONFIG,
 * `configured` give the single directory. Search-path entries that do not exist are left out,
 * except that the first one is always kept so `enable` has somewhere to write. Returns the count.
 */
size_t unit_paths_build(UnitMode mode, const char *override, const char *configured,
                        char dirs[][UNIT_PATH_MAX], size_t max);

/* The directory of `dirs` holding the file `unit_file`, or NULL. */
const char *unit_paths_find(char dirs[][UNIT_PATH_MAX], size_t n, const char *unit_file);

/* Per-user config file ($XDG_CONFIG_HOME/coreinitd/coreinitd.conf); 0 if it does not exist. */
int unit_paths_user_config(char *out, size_t len);

#endif
