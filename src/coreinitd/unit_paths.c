#include "unit_paths.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void xdg_config_home(char *out, size_t len) {
    const char *x = getenv("XDG_CONFIG_HOME");
    const char *h = getenv("HOME");
    if (x && x[0] == '/')
        snprintf(out, len, "%s", x);
    else if (h && h[0] == '/')
        snprintf(out, len, "%s/.config", h);
    else
        out[0] = '\0';
}

static void add(char dirs[][UNIT_PATH_MAX], size_t *n, size_t max, const char *path, int always) {
    if (*n >= max || !path[0])
        return;
    for (size_t i = 0; i < *n; i++)
        if (strcmp(dirs[i], path) == 0)
            return;
    if (!always && !is_dir(path))
        return;
    snprintf(dirs[(*n)++], UNIT_PATH_MAX, "%s", path);
}

size_t unit_paths_build(UnitMode mode, const char *override, const char *configured,
                        char dirs[][UNIT_PATH_MAX], size_t max) {
    size_t n = 0;
    if (override && override[0]) {
        add(dirs, &n, max, override, 1);
        return n;
    }
    if (mode == UNIT_MODE_CONFIG) {
        add(dirs, &n, max, configured ? configured : "", 1);
        return n;
    }

    char cfg[256], path[UNIT_PATH_MAX];
    if (mode == UNIT_MODE_USER) {
        xdg_config_home(cfg, sizeof(cfg));
        if (cfg[0]) {
            snprintf(path, sizeof(path), "%s/coreinitd/user", cfg);
            add(dirs, &n, max, path, 1);
            snprintf(path, sizeof(path), "%s/systemd/user", cfg);
            add(dirs, &n, max, path, 0);
        }
        add(dirs, &n, max, "/etc/coreinitd/user", 0);
        add(dirs, &n, max, "/etc/systemd/user", 0);
        add(dirs, &n, max, "/usr/lib/coreinitd/user", 0);
    } else {
        add(dirs, &n, max, "/etc/coreinitd/system", 1);
        add(dirs, &n, max, "/usr/lib/coreinitd/system", 0);
    }
    return n;
}

const char *unit_paths_find(char dirs[][UNIT_PATH_MAX], size_t n, const char *unit_file) {
    char path[UNIT_PATH_MAX + 300];
    for (size_t i = 0; i < n; i++) {
        snprintf(path, sizeof(path), "%s/%s", dirs[i], unit_file);
        if (access(path, R_OK) == 0)
            return dirs[i];
    }
    return NULL;
}

int unit_paths_user_config(char *out, size_t len) {
    char cfg[256];
    xdg_config_home(cfg, sizeof(cfg));
    if (!cfg[0])
        return 0;
    snprintf(out, len, "%s/coreinitd/coreinitd.conf", cfg);
    return access(out, R_OK) == 0;
}
