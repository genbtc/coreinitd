#include "enable.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "dependency.h"
#include "unit_loader.h"

int enable_is_verb(const char *word) {
    return word && (strcmp(word, "enable") == 0 || strcmp(word, "disable") == 0 ||
                    strcmp(word, "is-enabled") == 0);
}

typedef enum { ACT_ENABLE, ACT_DISABLE, ACT_QUERY } Action;

/* "foo" -> "foo.service"; names with a known suffix are kept. Rejects path separators. */
static int unit_file_name(const char *arg, char *out, size_t len) {
    if (!arg || !*arg || strchr(arg, '/') || arg[0] == '.')
        return -1;
    static const char *suffixes[] = { ".service", ".socket", ".timer", ".target" };
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(*suffixes); i++) {
        size_t n = strlen(arg), s = strlen(suffixes[i]);
        if (n > s && strcmp(arg + n - s, suffixes[i]) == 0)
            return snprintf(out, len, "%s", arg) < (int)len ? 0 : -1;
    }
    return snprintf(out, len, "%s.service", arg) < (int)len ? 0 : -1;
}

/* Handle one list of targets (WantedBy= or RequiredBy=). Returns the number of links present
 * afterwards (enable) or removed (disable)/found (query); -1 on error. */
static int process_list(const char *unit_dir, const char *unit, const UnitStringList *list,
                        const char *suffix, Action act, int *errors) {
    int hits = 0;
    size_t cursor = 0;
    char target[UNIT_VALUE_LEN];

    while (dependency_next_name(list, &cursor, target, sizeof(target))) {
        if (strchr(target, '/') || target[0] == '.' || !dependency_is_target(target)) {
            fprintf(stderr, "%s: ignoring %s: only *.target names are supported\n", unit, target);
            continue;
        }

        char dir[1024], link[1100], dest[300];
        snprintf(dir, sizeof(dir), "%s/%s%s", unit_dir, target, suffix);
        snprintf(link, sizeof(link), "%s/%s", dir, unit);
        snprintf(dest, sizeof(dest), "../%s", unit);

        struct stat st;
        int exists = lstat(link, &st) == 0;

        if (act == ACT_QUERY) {
            hits += exists;
        } else if (act == ACT_ENABLE) {
            if (exists) {
                hits++;
                continue;
            }
            if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
                fprintf(stderr, "Failed to create %s: %s\n", dir, strerror(errno));
                (*errors)++;
                continue;
            }
            if (symlink(dest, link) < 0) {
                fprintf(stderr, "Failed to create %s: %s\n", link, strerror(errno));
                (*errors)++;
                continue;
            }
            printf("Created symlink %s -> %s\n", link, dest);
            hits++;
        } else if (exists) {
            if (unlink(link) < 0) {
                fprintf(stderr, "Failed to remove %s: %s\n", link, strerror(errno));
                (*errors)++;
                continue;
            }
            printf("Removed %s\n", link);
            hits++;
            rmdir(dir);                      /* only succeeds when it is now empty */
        }
    }
    return hits;
}

int enable_command(const char *unit_dir, int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "%s: expected at least one unit name\n", argc > 0 ? argv[0] : "enable");
        return 1;
    }

    Action act = strcmp(argv[0], "enable") == 0 ? ACT_ENABLE
               : strcmp(argv[0], "disable") == 0 ? ACT_DISABLE : ACT_QUERY;

    Unit *unit = malloc(sizeof(*unit));
    if (!unit) {
        fprintf(stderr, "out of memory\n");
        return 1;
    }

    int rc = 0;
    int all_enabled = 1;
    for (int i = 1; i < argc; i++) {
        char file[256], path[1100];
        if (unit_file_name(argv[i], file, sizeof(file)) < 0) {
            fprintf(stderr, "%s: invalid unit name\n", argv[i]);
            rc = 1;
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s", unit_dir, file);
        if (load_unit(path, unit) != 0) {
            fprintf(stderr, "%s: cannot load %s\n", argv[i], path);
            rc = 1;
            all_enabled = 0;
            continue;
        }

        int errors = 0;
        int wants = process_list(unit_dir, file, &unit->wanted_by, ".wants", act, &errors);
        int reqs = process_list(unit_dir, file, &unit->required_by, ".requires", act, &errors);
        if (errors)
            rc = 1;

        if (act == ACT_ENABLE && unit->wanted_by.count == 0 && unit->required_by.count == 0)
            printf("%s has no [Install] WantedBy=/RequiredBy=; nothing to enable\n", file);
        if (act == ACT_QUERY && (wants + reqs) == 0)
            all_enabled = 0;
    }

    if (act == ACT_QUERY) {
        puts(all_enabled && rc == 0 ? "enabled" : "disabled");
        rc = all_enabled && rc == 0 ? 0 : 1;
    }
    free(unit);
    return rc;
}
