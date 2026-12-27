#define _GNU_SOURCE
#include "condition.h"

#include <ctype.h>
#include <dirent.h>
#include <fnmatch.h>
#include <glob.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <unistd.h>

static int is_number(const char *s, unsigned long *out) {
    char *end;
    if (!*s)
        return 0;
    unsigned long v = strtoul(s, &end, 10);
    if (*end)
        return 0;
    *out = v;
    return 1;
}

/* "[op]number[suffix]" with op one of = != < <= > >=; suffix K M G T for sizes. */
static int compare_number(unsigned long long actual, const char *spec, int sizes) {
    while (isspace((unsigned char)*spec))
        spec++;
    const char *op = "=";
    char opbuf[3] = "";
    size_t n = 0;
    while (spec[n] == '<' || spec[n] == '>' || spec[n] == '=' || spec[n] == '!')
        n++;
    if (n > 0 && n < 3) {
        memcpy(opbuf, spec, n);
        opbuf[n] = '\0';
        op = opbuf;
        spec += n;
    }
    while (isspace((unsigned char)*spec))
        spec++;
    char *end;
    unsigned long long want = strtoull(spec, &end, 10);
    if (end == spec)
        return 0;
    if (sizes) {
        switch (toupper((unsigned char)*end)) {
        case 'K': want <<= 10; break;
        case 'M': want <<= 20; break;
        case 'G': want <<= 30; break;
        case 'T': want <<= 40; break;
        default: break;
        }
    }
    if (strcmp(op, "<") == 0) return actual < want;
    if (strcmp(op, "<=") == 0) return actual <= want;
    if (strcmp(op, ">") == 0) return actual > want;
    if (strcmp(op, ">=") == 0) return actual >= want;
    if (strcmp(op, "!=") == 0) return actual != want;
    return actual == want;
}

static int path_is_mount_point(const char *path) {
    struct stat a, b;
    char parent[4096];
    if (lstat(path, &a) < 0 || !S_ISDIR(a.st_mode))
        return 0;
    if (strcmp(path, "/") == 0)
        return 1;
    if (snprintf(parent, sizeof(parent), "%s/..", path) >= (int)sizeof(parent) || stat(parent, &b) < 0)
        return 0;
    return a.st_dev != b.st_dev || a.st_ino == b.st_ino;
}

static int directory_not_empty(const char *path) {
    DIR *d = opendir(path);
    if (!d)
        return 0;
    int found = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' && (e->d_name[1] == '\0' || (e->d_name[1] == '.' && e->d_name[2] == '\0')))
            continue;
        if (e->d_name[0] == '.')
            continue;                    /* hidden entries do not count, as in systemd */
        found = 1;
        break;
    }
    closedir(d);
    return found;
}

static int user_matches(const char *value) {
    unsigned long id;
    if (is_number(value, &id))
        return id == getuid() || id == geteuid();
    if (strcmp(value, "@system") == 0)
        return getuid() < 1000 || geteuid() < 1000;
    struct passwd *pw = getpwnam(value);
    return pw && (pw->pw_uid == getuid() || pw->pw_uid == geteuid());
}

static int group_matches(const char *value) {
    gid_t gid;
    unsigned long id;
    if (is_number(value, &id)) {
        gid = (gid_t)id;
    } else {
        struct group *gr = getgrnam(value);
        if (!gr)
            return 0;
        gid = gr->gr_gid;
    }
    if (gid == getgid() || gid == getegid())
        return 1;
    gid_t groups[256];
    int n = getgroups((int)(sizeof(groups) / sizeof(groups[0])), groups);
    for (int i = 0; i < n; i++)
        if (groups[i] == gid)
            return 1;
    return 0;
}

static int environment_matches(const char *value) {
    const char *eq = strchr(value, '=');
    if (!eq)
        return getenv(value) != NULL;
    char name[256];
    size_t n = (size_t)(eq - value);
    if (n == 0 || n >= sizeof(name))
        return 0;
    memcpy(name, value, n);
    name[n] = '\0';
    const char *cur = getenv(name);
    return cur && strcmp(cur, eq + 1) == 0;
}

static int kernel_cmdline_matches(const char *value) {
    FILE *f = fopen("/proc/cmdline", "r");
    if (!f)
        return 0;
    char line[4096];
    int hit = 0;
    if (fgets(line, sizeof(line), f)) {
        size_t vl = strlen(value);
        int has_eq = strchr(value, '=') != NULL;
        char *save = NULL;
        for (char *tok = strtok_r(line, " \t\n", &save); tok && !hit; tok = strtok_r(NULL, " \t\n", &save)) {
            if (has_eq)
                hit = strcmp(tok, value) == 0;
            else
                hit = strcmp(tok, value) == 0 || (strncmp(tok, value, vl) == 0 && tok[vl] == '=');
        }
    }
    fclose(f);
    return hit;
}

static int architecture_matches(const char *value) {
    struct utsname u;
    if (uname(&u) < 0)
        return 0;
    const char *m = u.machine;
    const char *name = m;
    if (strcmp(m, "x86_64") == 0) name = "x86-64";
    else if (m[0] == 'i' && m[2] == '8' && m[3] == '6') name = "x86";
    else if (strcmp(m, "aarch64") == 0) name = "arm64";
    else if (strncmp(m, "arm", 3) == 0) name = "arm";
    else if (strcmp(m, "riscv64") == 0) name = "riscv64";
    else if (strcmp(m, "ppc64le") == 0) name = "ppc64-le";
    else if (strcmp(m, "s390x") == 0) name = "s390x";
    if (strcmp(value, "native") == 0)
        return 1;
    return strcasecmp(value, name) == 0;
}

static unsigned long long total_memory_bytes(void) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f)
        return 0;
    char line[256];
    unsigned long long kb = 0;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "MemTotal: %llu kB", &kb) == 1)
            break;
    fclose(f);
    return kb * 1024ULL;
}

/* ACPower=true/false: any "Mains" supply online. No supplies at all counts as on AC. */
static int ac_power_matches(const char *value) {
    int want = strcasecmp(value, "true") == 0 || strcasecmp(value, "yes") == 0 || strcmp(value, "1") == 0;
    DIR *d = opendir("/sys/class/power_supply");
    int have_supply = 0, online = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.')
                continue;
            char path[512], buf[32];
            snprintf(path, sizeof(path), "/sys/class/power_supply/%s/type", e->d_name);
            FILE *f = fopen(path, "r");
            if (!f)
                continue;
            if (fgets(buf, sizeof(buf), f) && strncmp(buf, "Mains", 5) == 0) {
                have_supply = 1;
                fclose(f);
                snprintf(path, sizeof(path), "/sys/class/power_supply/%s/online", e->d_name);
                f = fopen(path, "r");
                if (f && fgets(buf, sizeof(buf), f) && buf[0] == '1')
                    online = 1;
            }
            if (f)
                fclose(f);
        }
        closedir(d);
    }
    int on_ac = have_supply ? online : 1;
    return on_ac == want;
}

int condition_check_one(const char *name, const char *value) {
    struct stat st;

    if (strcasecmp(name, "PathExists") == 0)
        return stat(value, &st) == 0;
    if (strcasecmp(name, "PathExistsGlob") == 0) {
        glob_t g;
        int rc = glob(value, GLOB_NOSORT, NULL, &g);
        if (rc == 0)
            globfree(&g);
        return rc == 0;
    }
    if (strcasecmp(name, "PathIsDirectory") == 0)
        return stat(value, &st) == 0 && S_ISDIR(st.st_mode);
    if (strcasecmp(name, "PathIsSymbolicLink") == 0)
        return lstat(value, &st) == 0 && S_ISLNK(st.st_mode);
    if (strcasecmp(name, "PathIsMountPoint") == 0)
        return path_is_mount_point(value);
    if (strcasecmp(name, "PathIsReadWrite") == 0) {
        struct statvfs vfs;
        return statvfs(value, &vfs) == 0 && !(vfs.f_flag & ST_RDONLY);
    }
    if (strcasecmp(name, "DirectoryNotEmpty") == 0)
        return directory_not_empty(value);
    if (strcasecmp(name, "FileNotEmpty") == 0)
        return stat(value, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
    if (strcasecmp(name, "FileIsExecutable") == 0)
        return stat(value, &st) == 0 && S_ISREG(st.st_mode) && access(value, X_OK) == 0;
    if (strcasecmp(name, "User") == 0)
        return user_matches(value);
    if (strcasecmp(name, "Group") == 0)
        return group_matches(value);
    if (strcasecmp(name, "Host") == 0) {
        char host[256];
        return gethostname(host, sizeof(host)) == 0 && fnmatch(value, host, 0) == 0;
    }
    if (strcasecmp(name, "Environment") == 0)
        return environment_matches(value);
    if (strcasecmp(name, "KernelCommandLine") == 0)
        return kernel_cmdline_matches(value);
    if (strcasecmp(name, "Architecture") == 0)
        return architecture_matches(value);
    if (strcasecmp(name, "CPUs") == 0) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        return compare_number((unsigned long long)(n > 0 ? n : 1), value, 0);
    }
    if (strcasecmp(name, "Memory") == 0)
        return compare_number(total_memory_bytes(), value, 1);
    if (strcasecmp(name, "ACPower") == 0)
        return ac_power_matches(value);

    fprintf(stderr, "[condition] %s= is not implemented; treating it as false\n", name);
    return 0;
}

int condition_list_holds(const UnitStringList *list, const char *kind, char *why, size_t why_len) {
    int triggers = 0, trigger_hit = 0;
    char first_trigger[UNIT_VALUE_LEN + 16] = "";

    if (why && why_len)
        why[0] = '\0';
    for (size_t i = 0; list && i < list->count && i < UNIT_LIST_MAX; i++) {
        const char *entry = list->values[i];
        const char *eq = strchr(entry, '=');
        if (!eq)
            continue;
        char name[64];
        size_t nl = (size_t)(eq - entry);
        if (nl == 0 || nl >= sizeof(name))
            continue;
        memcpy(name, entry, nl);
        name[nl] = '\0';

        const char *value = eq + 1;
        int trigger = 0, negate = 0;
        for (;; value++) {
            if (*value == '|') trigger = 1;
            else if (*value == '!') negate = 1;
            else break;
        }

        int holds = condition_check_one(name, value);
        if (negate)
            holds = !holds;

        if (trigger) {
            triggers++;
            if (holds)
                trigger_hit = 1;
            else if (!first_trigger[0])
                snprintf(first_trigger, sizeof(first_trigger), "%s%s=%s", kind, name, eq + 1);
        } else if (!holds) {
            if (why)
                snprintf(why, why_len, "%s%s=%s", kind, name, eq + 1);
            return 0;
        }
    }
    if (triggers && !trigger_hit) {
        if (why)
            snprintf(why, why_len, "%s", first_trigger);
        return 0;
    }
    return 1;
}
