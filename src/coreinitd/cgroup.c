#include "cgroup.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#ifndef CGROUP2_SUPER_MAGIC
#define CGROUP2_SUPER_MAGIC 0x63677270
#endif

static int root_path(char *buf, size_t len) {
    const char *env = getenv("COREINITD_CGROUP_ROOT");
    if (env && *env) {
        struct stat st;
        if (stat(env, &st) < 0 || !S_ISDIR(st.st_mode))
            return -1;
        snprintf(buf, len, "%s", env);
        return 0;
    }
    struct statfs fs;
    if (statfs("/sys/fs/cgroup", &fs) < 0 || (unsigned long)fs.f_type != (unsigned long)CGROUP2_SUPER_MAGIC)
        return -1;
    snprintf(buf, len, "/sys/fs/cgroup");
    return 0;
}

int cgroup_available(void) {
    char root[256];
    return root_path(root, sizeof(root)) == 0;
}

int cgroup_unit_path(const Unit *unit, char *buf, size_t len) {
    char root[256];
    if (!unit || root_path(root, sizeof(root)) < 0)
        return -1;
    char leaf[160];
    size_t n = 0;
    const char *base = strrchr(unit->name, '/');
    base = base ? base + 1 : unit->name;
    for (const char *p = base; *p && n + 1 < sizeof(leaf); p++)
        leaf[n++] = (isalnum((unsigned char)*p) || *p == '.' || *p == '_' || *p == '-' || *p == '@') ? *p : '_';
    leaf[n] = '\0';
    if (n == 0 || leaf[0] == '.')
        return -1;
    int r = snprintf(buf, len, "%s/coreinitd.slice/%s", root, leaf);
    return (r < 0 || (size_t)r >= len) ? -1 : 0;
}

static int write_file(const char *dir, const char *name, const char *value) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    size_t len = strlen(value);
    ssize_t w = write(fd, value, len);
    int err = errno;
    close(fd);
    if (w != (ssize_t)len) {
        errno = err;
        return -1;
    }
    return 0;
}

static int limit_set(const char *v) { return v && *v; }

int cgroup_unit_has_limits(const Unit *u) {
    return limit_set(u->memory_max) || limit_set(u->memory_high) || limit_set(u->cpu_quota) ||
           limit_set(u->cpu_weight) || limit_set(u->tasks_max);
}

/* "512M", "2G", "1048576", "infinity" -> the string cgroup2 wants. Returns 0 on success. */
static int parse_bytes(const char *text, char *out, size_t len) {
    if (strcasecmp(text, "infinity") == 0) {
        snprintf(out, len, "max");
        return 0;
    }
    char *end;
    errno = 0;
    unsigned long long v = strtoull(text, &end, 10);
    if (end == text || errno)
        return -1;
    unsigned long long mult = 1;
    switch (toupper((unsigned char)*end)) {
    case '\0': break;
    case 'K': mult = 1024ULL; end++; break;
    case 'M': mult = 1024ULL * 1024; end++; break;
    case 'G': mult = 1024ULL * 1024 * 1024; end++; break;
    case 'T': mult = 1024ULL * 1024 * 1024 * 1024; end++; break;
    default: return -1;
    }
    if (*end || (mult > 1 && v > (~0ULL) / mult))
        return -1;
    snprintf(out, len, "%llu", v * mult);
    return 0;
}

static void apply_limit(const char *dir, const Unit *unit, const char *key, const char *file, const char *value) {
    if (!limit_set(value))
        return;
    char buf[64];
    if (parse_bytes(value, buf, sizeof(buf)) < 0 || write_file(dir, file, buf) < 0)
        fprintf(stderr, "[cgroup] %s: cannot apply %s=%s: %s\n", unit->name, key, value,
                errno ? strerror(errno) : "bad value");
}

void cgroup_prepare(const Unit *unit) {
    char dir[512], root[256], slice[512];
    if (cgroup_unit_path(unit, dir, sizeof(dir)) < 0 || root_path(root, sizeof(root)) < 0)
        return;
    snprintf(slice, sizeof(slice), "%s/coreinitd.slice", root);
    if (mkdir(slice, 0755) < 0 && errno != EEXIST) {
        fprintf(stderr, "[cgroup] cannot create %s: %s; using process groups\n", slice, strerror(errno));
        return;
    }
    /* make the controllers available to the children (best effort: absent files / already enabled) */
    if (cgroup_unit_has_limits(unit)) {
        write_file(root, "cgroup.subtree_control", "+memory +cpu +pids");
        write_file(slice, "cgroup.subtree_control", "+memory +cpu +pids");
    }
    if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
        fprintf(stderr, "[cgroup] cannot create %s: %s; using process groups\n", dir, strerror(errno));
        return;
    }
    apply_limit(dir, unit, "MemoryMax", "memory.max", unit->memory_max);
    apply_limit(dir, unit, "MemoryHigh", "memory.high", unit->memory_high);
    if (limit_set(unit->tasks_max)) {
        char buf[64];
        if (strcasecmp(unit->tasks_max, "infinity") == 0)
            snprintf(buf, sizeof(buf), "max");
        else
            snprintf(buf, sizeof(buf), "%lu", strtoul(unit->tasks_max, NULL, 10));
        if (write_file(dir, "pids.max", buf) < 0)
            fprintf(stderr, "[cgroup] %s: cannot apply TasksMax=%s: %s\n", unit->name, unit->tasks_max, strerror(errno));
    }
    if (limit_set(unit->cpu_weight)) {
        if (write_file(dir, "cpu.weight", unit->cpu_weight) < 0)
            fprintf(stderr, "[cgroup] %s: cannot apply CPUWeight=%s: %s\n", unit->name, unit->cpu_weight, strerror(errno));
    }
    if (limit_set(unit->cpu_quota)) {
        /* "50%" of one CPU: 50000 out of a 100000us period; "200%" is two CPUs */
        char *end;
        double pct = strtod(unit->cpu_quota, &end);
        char buf[64];
        if (end == unit->cpu_quota || *end != '%' || pct <= 0)
            fprintf(stderr, "[cgroup] %s: bad CPUQuota=%s\n", unit->name, unit->cpu_quota);
        else {
            snprintf(buf, sizeof(buf), "%lu 100000", (unsigned long)(pct * 1000.0));
            if (write_file(dir, "cpu.max", buf) < 0)
                fprintf(stderr, "[cgroup] %s: cannot apply CPUQuota=%s: %s\n", unit->name, unit->cpu_quota, strerror(errno));
        }
    }
}

void cgroup_enter(const Unit *unit) {
    char dir[512];
    if (cgroup_unit_path(unit, dir, sizeof(dir)) < 0)
        return;
    char pid[32];
    snprintf(pid, sizeof(pid), "%d", (int)getpid());
    (void)write_file(dir, "cgroup.procs", pid);   /* best effort: no cgroup, no problem */
}

static int each_pid(const char *dir, int sig, int count_only) {
    char path[512];
    snprintf(path, sizeof(path), "%s/cgroup.procs", dir);
    FILE *f = fopen(path, "re");
    if (!f)
        return 0;
    int n = 0;
    long pid;
    while (fscanf(f, "%ld", &pid) == 1) {
        if (pid <= 1 || pid == (long)getpid())
            continue;
        n++;
        if (!count_only)
            kill((pid_t)pid, sig);
    }
    fclose(f);
    return n;
}

int cgroup_kill(const Unit *unit, int sig) {
    char dir[512];
    if (cgroup_unit_path(unit, dir, sizeof(dir)) < 0)
        return 0;
    if (sig == SIGKILL) {
        char probe[600];
        snprintf(probe, sizeof(probe), "%s/cgroup.kill", dir);
        if (access(probe, W_OK) == 0 && write_file(dir, "cgroup.kill", "1") == 0)
            return each_pid(dir, 0, 1);
    }
    return each_pid(dir, sig, 0);
}

int cgroup_count(const Unit *unit) {
    char dir[512];
    if (cgroup_unit_path(unit, dir, sizeof(dir)) < 0)
        return 0;
    return each_pid(dir, 0, 1);
}

void cgroup_release(const Unit *unit) {
    char dir[512];
    if (cgroup_unit_path(unit, dir, sizeof(dir)) < 0)
        return;
    if (rmdir(dir) < 0 && errno == ENOTEMPTY)
        return;
}
