// sandbox.c — per-service sandboxing: mount/network namespaces, capability bounding set, no_new_privs
//
// Everything here runs in the forked child, just before exec, so it only affects that service. The
// mount features need root (CAP_SYS_ADMIN); without it the start fails with a clear message instead
// of silently running unsandboxed.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include "sandbox.h"

#ifndef PR_CAPBSET_READ
#define PR_CAPBSET_READ 23
#define PR_CAPBSET_DROP 24
#endif
#ifndef MS_REC
#define MS_REC 16384
#endif

#define FAIL(unit, ...) do { fprintf(stderr, "[sandbox] %s: ", (unit)->name); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)

/* ---- capabilities ----------------------------------------------------------------------------- */

static const char *const cap_names[] = {
    "CHOWN", "DAC_OVERRIDE", "DAC_READ_SEARCH", "FOWNER", "FSETID", "KILL", "SETGID", "SETUID", "SETPCAP",
    "LINUX_IMMUTABLE", "NET_BIND_SERVICE", "NET_BROADCAST", "NET_ADMIN", "NET_RAW", "IPC_LOCK", "IPC_OWNER",
    "SYS_MODULE", "SYS_RAWIO", "SYS_CHROOT", "SYS_PTRACE", "SYS_PACCT", "SYS_ADMIN", "SYS_BOOT", "SYS_NICE",
    "SYS_RESOURCE", "SYS_TIME", "SYS_TTY_CONFIG", "MKNOD", "LEASE", "AUDIT_WRITE", "AUDIT_CONTROL", "SETFCAP",
    "MAC_OVERRIDE", "MAC_ADMIN", "SYSLOG", "WAKE_ALARM", "BLOCK_SUSPEND", "AUDIT_READ", "PERFMON", "BPF",
    "CHECKPOINT_RESTORE",
};
#define N_CAPS ((int)(sizeof(cap_names) / sizeof(cap_names[0])))

int sandbox_capability_from_name(const char *name) {
    if (strncasecmp(name, "CAP_", 4) == 0)
        name += 4;
    for (int i = 0; i < N_CAPS; i++)
        if (strcasecmp(name, cap_names[i]) == 0)
            return i;
    return -1;
}

/* CapabilityBoundingSet=: words are capabilities to keep; a leading "~" turns a word into one to drop.
 * Only "~" words: everything except those. Nothing at all (empty assignment): no capabilities. */
static int capability_mask(const Unit *unit, uint64_t *keep) {
    uint64_t allow = 0, deny = 0;
    int have_allow = 0;
    for (size_t i = 0; i < unit->capability_bounding_set.count; i++) {
        const char *w = unit->capability_bounding_set.values[i];
        int neg = *w == '~';
        if (neg)
            w++;
        if (!*w)
            continue;
        int c = sandbox_capability_from_name(w);
        if (c < 0) {
            FAIL(unit, "CapabilityBoundingSet= has an unknown capability '%s'", w);
            errno = EINVAL;
            return -1;
        }
        if (neg)
            deny |= 1ULL << c;
        else {
            allow |= 1ULL << c;
            have_allow = 1;
        }
    }
    if (!have_allow && deny)
        allow = ~0ULL;
    *keep = allow & ~deny;
    return 0;
}

int sandbox_apply_privileges(const Unit *unit) {
    if (unit->capability_bounding_set_assigned) {
        uint64_t keep;
        if (capability_mask(unit, &keep) < 0)
            return -1;
        for (int cap = 0; cap < 64; cap++) {
            int in_set = prctl(PR_CAPBSET_READ, cap, 0, 0, 0);
            if (in_set < 0)
                break;                              /* past the last capability this kernel knows */
            if (!(keep & (1ULL << cap)) && in_set && prctl(PR_CAPBSET_DROP, cap, 0, 0, 0) < 0) {
                FAIL(unit, "CapabilityBoundingSet=: cannot drop capability %d: %s (needs CAP_SETPCAP)", cap, strerror(errno));
                return -1;
            }
        }
    }
    if (unit->no_new_privileges_set && unit->no_new_privileges && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) {
        FAIL(unit, "NoNewPrivileges=: %s", strerror(errno));
        return -1;
    }
    return 0;
}

/* ---- mounts ----------------------------------------------------------------------------------- */

typedef struct {
    char mp[512];
    unsigned long flags;        /* per-mount flags worth preserving on a remount */
} MountPoint;

static void unescape_mountinfo(char *s) {
    char *w = s;
    for (const char *r = s; *r; ) {
        if (r[0] == '\\' && r[1] >= '0' && r[1] <= '7' && r[2] >= '0' && r[2] <= '7' && r[3] >= '0' && r[3] <= '7') {
            *w++ = (char)(((r[1] - '0') << 6) | ((r[2] - '0') << 3) | (r[3] - '0'));
            r += 4;
        } else
            *w++ = *r++;
    }
    *w = '\0';
}

static unsigned long flags_from_options(const char *opts) {
    unsigned long f = 0;
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", opts);
    for (char *save, *o = strtok_r(tmp, ",", &save); o; o = strtok_r(NULL, ",", &save)) {
        if (strcmp(o, "nosuid") == 0) f |= MS_NOSUID;
        else if (strcmp(o, "nodev") == 0) f |= MS_NODEV;
        else if (strcmp(o, "noexec") == 0) f |= MS_NOEXEC;
        else if (strcmp(o, "noatime") == 0) f |= MS_NOATIME;
        else if (strcmp(o, "nodiratime") == 0) f |= MS_NODIRATIME;
        else if (strcmp(o, "relatime") == 0) f |= MS_RELATIME;
        else if (strcmp(o, "ro") == 0) f |= MS_RDONLY;
    }
    return f;
}

/* Mount points at or below `path` ("/" matches everything). Returns the count. */
static size_t list_mounts(const char *path, MountPoint *out, size_t max) {
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (!f)
        return 0;
    size_t n = 0, plen = strlen(path);
    char line[2048];
    while (n < max && fgets(line, sizeof(line), f)) {
        char *save, *tok;
        char *fields[7] = { 0 };
        int i = 0;
        for (tok = strtok_r(line, " ", &save); tok && i < 6; tok = strtok_r(NULL, " ", &save))
            fields[i++] = tok;
        if (i < 6)
            continue;
        char mp[512];
        snprintf(mp, sizeof(mp), "%s", fields[4]);
        unescape_mountinfo(mp);
        int under = strcmp(path, "/") == 0 || strcmp(mp, path) == 0 ||
                    (strncmp(mp, path, plen) == 0 && mp[plen] == '/');
        if (!under)
            continue;
        snprintf(out[n].mp, sizeof(out[n].mp), "%s", mp);
        out[n].flags = flags_from_options(fields[5]);
        n++;
    }
    fclose(f);
    return n;
}

static int excluded(const char *mp, const char *const *excl) {
    for (; excl && *excl; excl++) {
        size_t l = strlen(*excl);
        if (strcmp(mp, *excl) == 0 || (strncmp(mp, *excl, l) == 0 && mp[l] == '/'))
            return 1;
    }
    return 0;
}

/* Bind `path` onto itself and set or clear read-only on it and every mount below it. */
static int set_readonly(const Unit *unit, const char *path, int ro, const char *const *excl) {
    struct stat st;
    if (stat(path, &st) < 0)
        return errno == ENOENT ? 0 : -1;
    if (mount(path, path, NULL, MS_BIND | MS_REC, NULL) < 0) {
        FAIL(unit, "bind mount of %s: %s", path, strerror(errno));
        return -1;
    }
    MountPoint mps[512];
    size_t n = list_mounts(path, mps, 512);
    for (size_t i = 0; i < n; i++) {
        if (excluded(mps[i].mp, excl))
            continue;
        unsigned long flags = mps[i].flags & ~(unsigned long)MS_RDONLY;
        if (ro)
            flags |= MS_RDONLY;
        if (mount(NULL, mps[i].mp, NULL, MS_REMOUNT | MS_BIND | flags, NULL) < 0 && errno != EINVAL && errno != ENOENT) {
            FAIL(unit, "remount of %s: %s", mps[i].mp, strerror(errno));
            return -1;
        }
    }
    return 0;
}

static int mount_tmpfs(const Unit *unit, const char *where, const char *opts) {
    if (mount("tmpfs", where, "tmpfs", MS_NOSUID | MS_NODEV, opts) < 0) {
        FAIL(unit, "tmpfs on %s: %s", where, strerror(errno));
        return -1;
    }
    return 0;
}

static int is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

/* PrivateDevices=: a fresh /dev with only the harmless nodes. */
static int private_devices(const Unit *unit) {
    static const char *const nodes[] = { "null", "zero", "full", "random", "urandom", "tty" };
    char stage[] = "/run/.coreinitd-dev.XXXXXX";
    if (!is_dir("/run"))
        snprintf(stage, sizeof(stage), "/tmp/.coreinitd-dev.XXXXXX");
    if (!mkdtemp(stage)) {
        FAIL(unit, "PrivateDevices=: mkdtemp: %s", strerror(errno));
        return -1;
    }
    if (mount_tmpfs(unit, stage, "mode=755") < 0) {
        rmdir(stage);
        return -1;
    }
    char path[640], src[64];
    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", stage, nodes[i]);
        snprintf(src, sizeof(src), "/dev/%s", nodes[i]);
        int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
        if (fd >= 0)
            close(fd);
        if (access(src, F_OK) == 0 && mount(src, path, NULL, MS_BIND, NULL) < 0)
            fprintf(stderr, "[sandbox] %s: bind of %s failed: %s\n", unit->name, src, strerror(errno));
    }
    snprintf(path, sizeof(path), "%s/shm", stage);
    if (mkdir(path, 01777) == 0)
        mount_tmpfs(unit, path, "mode=1777");
    static const struct { const char *name, *target; } links[] = {
        { "fd", "/proc/self/fd" }, { "stdin", "/proc/self/fd/0" }, { "stdout", "/proc/self/fd/1" },
        { "stderr", "/proc/self/fd/2" },
    };
    for (size_t i = 0; i < sizeof(links) / sizeof(links[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", stage, links[i].name);
        if (symlink(links[i].target, path) < 0)
            fprintf(stderr, "[sandbox] %s: symlink %s: %s\n", unit->name, path, strerror(errno));
    }
    int r = mount(stage, "/dev", NULL, MS_MOVE, NULL);
    if (r < 0)
        FAIL(unit, "PrivateDevices=: moving the new /dev into place: %s", strerror(errno));
    rmdir(stage);
    return r;
}

static int path_arg(const Unit *unit, const char *raw, char *out, size_t len, int *optional) {
    *optional = 0;
    while (*raw == '-' || *raw == '+') {
        if (*raw == '-')
            *optional = 1;
        raw++;
    }
    if (raw[0] != '/' || snprintf(out, len, "%s", raw) >= (int)len) {
        FAIL(unit, "path '%s' must be absolute", raw);
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static int protect_home(const Unit *unit) {
    static const char *const homes[] = { "/home", "/root", "/run/user" };
    const char *mode = unit->protect_home;
    int tmpfs = strcasecmp(mode, "tmpfs") == 0;
    int ro = strcasecmp(mode, "read-only") == 0;
    int hidden = strcasecmp(mode, "yes") == 0 || strcasecmp(mode, "true") == 0 || strcmp(mode, "1") == 0;
    if (!tmpfs && !ro && !hidden)
        return 0;
    for (size_t i = 0; i < sizeof(homes) / sizeof(homes[0]); i++) {
        if (!is_dir(homes[i]))
            continue;
        if (ro) {
            if (set_readonly(unit, homes[i], 1, NULL) < 0)
                return -1;
            continue;
        }
        if (mount_tmpfs(unit, homes[i], tmpfs ? "mode=755" : "mode=000") < 0)
            return -1;
        if (mount(NULL, homes[i], NULL, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL) < 0)
            fprintf(stderr, "[sandbox] %s: cannot make %s read-only: %s\n", unit->name, homes[i], strerror(errno));
    }
    return 0;
}

static int protect_system(const Unit *unit) {
    const char *mode = unit->protect_system;
    if (!*mode || strcasecmp(mode, "no") == 0 || strcasecmp(mode, "false") == 0 || strcmp(mode, "0") == 0)
        return 0;
    if (strcasecmp(mode, "strict") == 0) {
        static const char *const api[] = { "/dev", "/proc", "/sys", NULL };
        return set_readonly(unit, "/", 1, api);
    }
    int full = strcasecmp(mode, "full") == 0;
    if (!full && strcasecmp(mode, "yes") != 0 && strcasecmp(mode, "true") != 0 && strcmp(mode, "1") != 0) {
        FAIL(unit, "ProtectSystem=%s is not no, yes, full or strict", mode);
        errno = EINVAL;
        return -1;
    }
    static const char *const dirs[] = { "/usr", "/boot", "/efi" };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
        if (set_readonly(unit, dirs[i], 1, NULL) < 0)
            return -1;
    return full ? set_readonly(unit, "/etc", 1, NULL) : 0;
}

static void bring_up_loopback(void) {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0)
        return;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "lo");
    if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
        ifr.ifr_flags |= IFF_UP;
        ioctl(s, SIOCSIFFLAGS, &ifr);
    }
    close(s);
}

int sandbox_wants_namespaces(const Unit *u) {
    const char *ps = u->protect_system, *ph = u->protect_home;
    int sys = *ps && strcasecmp(ps, "no") != 0 && strcasecmp(ps, "false") != 0 && strcmp(ps, "0") != 0;
    int home = *ph && strcasecmp(ph, "no") != 0 && strcasecmp(ph, "false") != 0 && strcmp(ph, "0") != 0;
    return u->private_tmp || u->private_devices || u->private_network || u->protect_kernel_tunables ||
           u->protect_control_groups || sys || home || u->read_write_paths.count || u->read_only_paths.count ||
           u->inaccessible_paths.count;
}

int sandbox_apply_namespaces(const Unit *unit) {
    if (!sandbox_wants_namespaces(unit))
        return 0;
    if (geteuid() != 0) {
        FAIL(unit, "PrivateTmp=/PrivateDevices=/PrivateNetwork=/Protect*=/ReadWritePaths= and friends need root");
        errno = EPERM;
        return -1;
    }

    int flags = CLONE_NEWNS | (unit->private_network ? CLONE_NEWNET : 0);
    if (unshare(flags) < 0) {
        FAIL(unit, "unshare: %s", strerror(errno));
        return -1;
    }
    if (unit->private_network)
        bring_up_loopback();
    if (mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL) < 0) {
        FAIL(unit, "making / a slave mount: %s", strerror(errno));
        return -1;
    }

    if (unit->private_devices && private_devices(unit) < 0)
        return -1;
    if (protect_home(unit) < 0 || protect_system(unit) < 0)
        return -1;
    if (unit->private_tmp) {
        static const char *const tmps[] = { "/tmp", "/var/tmp" };
        for (size_t i = 0; i < 2; i++)
            if (is_dir(tmps[i]) && mount_tmpfs(unit, tmps[i], "mode=1777") < 0)
                return -1;
    }
    if (unit->protect_kernel_tunables) {
        if (set_readonly(unit, "/proc/sys", 1, NULL) < 0 || set_readonly(unit, "/sys", 1, NULL) < 0)
            return -1;
    }
    if (unit->protect_control_groups && is_dir("/sys/fs/cgroup") && set_readonly(unit, "/sys/fs/cgroup", 1, NULL) < 0)
        return -1;

    char path[UNIT_VALUE_LEN];
    int optional;
    for (size_t i = 0; i < unit->read_only_paths.count; i++) {
        if (path_arg(unit, unit->read_only_paths.values[i], path, sizeof(path), &optional) < 0)
            return -1;
        if (set_readonly(unit, path, 1, NULL) < 0 && !optional)
            return -1;
    }
    for (size_t i = 0; i < unit->inaccessible_paths.count; i++) {
        if (path_arg(unit, unit->inaccessible_paths.values[i], path, sizeof(path), &optional) < 0)
            return -1;
        struct stat st;
        if (stat(path, &st) < 0) {
            if (optional || errno == ENOENT)
                continue;
            FAIL(unit, "InaccessiblePaths=%s: %s", path, strerror(errno));
            return -1;
        }
        if (S_ISDIR(st.st_mode)) {
            if (mount_tmpfs(unit, path, "mode=000") < 0 ||
                mount(NULL, path, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL) < 0)
                return -1;
        } else if (mount("/dev/null", path, NULL, MS_BIND, NULL) < 0) {
            FAIL(unit, "InaccessiblePaths=%s: %s", path, strerror(errno));
            return -1;
        }
    }
    for (size_t i = 0; i < unit->read_write_paths.count; i++) {
        if (path_arg(unit, unit->read_write_paths.values[i], path, sizeof(path), &optional) < 0)
            return -1;
        if (set_readonly(unit, path, 0, NULL) < 0 && !optional)
            return -1;
    }
    return 0;
}
