// bionilux LD_PRELOAD hooks (glibc side).
//
// Responsibilities, in order of importance:
//
//   1. Guest path semantics. Every path an application hands to the C library
//      is resolved against the configured rootfs (BIONILUX_ROOTFS), so a
//      Debian user space sees its own /usr, /etc and /var instead of the
//      host's. A path that does not exist inside the rootfs fails there
//      instead of silently resolving against the host.
//   2. Keep children on the loader path, so a rerouted child of a guest
//      process starts inside the same guest.
//   3. Report the guest's own path from /proc/self/exe, getcwd() and
//      readlink().
//   4. Present a root identity, because apt and dpkg refuse to run otherwise.
//   5. Android workarounds (getifaddrs without netlink).
//
// Boundary: these are ordinary libc symbols. They cover anything an
// application calls through the PLT, including programs built with
// _FORTIFY_SOURCE (the __*_chk and __open_2 entry points are hooked too).
// They cannot cover calls the C library makes to itself through hidden
// aliases — NSS, locale and timezone lookups are the notable cases. Those are
// reached with environment variables where glibc offers one.
//
// See docs/ROOTFS.md for the mapping rules this file implements.

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <ifaddrs.h>
#include <limits.h>
#include <link.h>
#include <net/if.h>
#include <netinet/in.h>
#include <spawn.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <utime.h>

extern char **environ;
extern void __chk_fail(void) __attribute__((noreturn));

// ── debug ──────────────────────────────────────────────────────────
static int bionilux_debug(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *v = getenv("BIONILUX_DEBUG");
        cached = (v && *v) ? 1 : 0;
    }
    return cached;
}

#define DBG(...) do { \
    if (bionilux_debug()) fprintf(stderr, "[BIONILUX HOOK] " __VA_ARGS__); \
} while (0)

// Resolve the next definition of `name` into `var`, cached.
#define REAL(var, name) \
    do { if (!(var)) (var) = (__typeof__(var))dlsym(RTLD_NEXT, name); } while (0)

// ── configuration ──────────────────────────────────────────────────
// Keep runtime identity even when a tool calls clearenv() (notably env -i).
// These are configuration paths/flags only, never arbitrary user environment.
static struct { const char *key; char *entry; } bn_context[] = {
    {"BIONILUX_ROOTFS=", NULL}, {"BIONILUX_PREFIX=", NULL},
    {"BIONILUX_RUNTIME_DIR=", NULL}, {"BIONILUX_HOST_PATHS=", NULL},
    {"BIONILUX_ANDROID_PATHS=", NULL}, {"BIONILUX_BOX64=", NULL},
    {"BIONILUX_PRELOAD=", NULL}, {"BIONILUX_LOADER=", NULL},
    {"BIONILUX_NATIVE_LIB_DIR=", NULL},
    {"BIONILUX_GUEST_PATH=", NULL}, {"BIONILUX_GUEST_HOME=", NULL},
    {"BIONILUX_GUEST_TMP=", NULL}, {"BIONILUX_GUEST_CWD=", NULL},
    {"BIONILUX_FAKE_ROOT=", NULL}, {"BIONILUX_LENIENT=", NULL},
    {"BIONILUX_BINARY_PATH=", NULL}, {"BIONILUX_DNS=", NULL},
    {"BIONILUX_DNS_SERVERS=", NULL}, {"BIONILUX_DNS_BUDGET_MS=", NULL},
    {"BIONILUX_TARGET_EXE=", NULL}, {"BIONILUX_GUEST_SESSION=", NULL},
    {"BIONILUX_PROCESS_SCOPE=", NULL}
};

// A minimal exec environment still needs private transport to the launcher,
// but that transport must not become application-visible environment.  These
// are the only non-context defaults the launcher can add on a rerouted exec.
#define BN_ENV_KEEP "BIONILUX_INTERNAL_ENV_KEEP="
static const char *bn_rootfs(void);
static const char *bn_env_defaults[] = {
    "LD_PRELOAD=", "LOCPATH=", "SSL_CERT_FILE=", "SSL_CERT_DIR=", "PWD="
};

static int bn_env_has(char *const envp[], const char *key) {
    size_t len = strlen(key);
    for (size_t i = 0; envp && envp[i]; i++)
        if (!strncmp(envp[i], key, len)) return 1;
    return 0;
}

static int bn_env_kept(const char *keep, const char *key) {
    size_t len = strlen(key) - 1;
    for (const char *p = keep; p && *p;) {
        const char *end = strchr(p, ':');
        if (!end) return 0;
        if ((size_t)(end - p) == len && !strncmp(p, key, len)) return 1;
        p = end + 1;
    }
    return 0;
}

static void bn_restore_exec_environment(void) {
    const char *value = getenv("BIONILUX_INTERNAL_ENV_KEEP");
    if (!value || !bn_rootfs()) return;
    for (size_t i = 0; i < sizeof bn_context / sizeof bn_context[0]; i++)
        if (bn_env_has(environ, bn_context[i].key) && !bn_context[i].entry) return;
    char *keep = strdup(value);
    if (!keep) return; // Retain working runtime state on allocation failure.
    for (size_t i = 0; i < sizeof bn_context / sizeof bn_context[0]; i++) {
        char name[64];
        size_t len = strlen(bn_context[i].key) - 1;
        memcpy(name, bn_context[i].key, len); name[len] = 0;
        if (!bn_env_kept(keep, bn_context[i].key)) unsetenv(name);
    }
    for (size_t i = 0; i < sizeof bn_env_defaults / sizeof bn_env_defaults[0]; i++) {
        char name[64];
        size_t len = strlen(bn_env_defaults[i]) - 1;
        memcpy(name, bn_env_defaults[i], len); name[len] = 0;
        if (!bn_env_kept(keep, bn_env_defaults[i])) unsetenv(name);
    }
    unsetenv("BIONILUX_INTERNAL_ENV_KEEP");
    free(keep);
}

static const char *bn_env(const char *name) {
    const char *v = getenv(name);
    if (v) return *v ? v : NULL;
    size_t len = strlen(name);
    for (size_t i = 0; i < sizeof bn_context / sizeof bn_context[0]; i++) {
        if (bn_context[i].entry && strlen(bn_context[i].key) == len + 1 &&
            !strncmp(bn_context[i].key, name, len)) {
            v = bn_context[i].entry + len + 1;
            return *v ? v : NULL;
        }
    }
    return NULL;
}

static const char *bn_rootfs(void) {
    static const char *cached;
    static int init;
    if (!init) { cached = bn_env("BIONILUX_ROOTFS"); init = 1; }
    return cached;
}

static int bn_flag(const char *name) {
    const char *v = bn_env(name);
    return (v && strcmp(v, "0") != 0) ? 1 : 0;
}

static int bn_fake_root(void) {
    static int cached = -1;
    if (cached < 0) cached = bn_flag("BIONILUX_FAKE_ROOT");
    return cached;
}

static int bn_lenient(void) {
    static int cached = -1;
    if (cached < 0) cached = bn_flag("BIONILUX_LENIENT");
    return cached;
}

// The identity the guest is told it has. Declared here because stat() reports
// it as the owner of every file; the setuid()/setgid() family assigns it, and
// the reasoning is documented in the fake root section further down.
static _Atomic uid_t bn_vruid, bn_veuid, bn_vsuid;
static _Atomic gid_t bn_vrgid, bn_vegid, bn_vsgid;

// The host owns every file as the app's own uid, so a file the guest itself
// created reports that uid rather than the guest's identity. Any caller that
// compares a file's owner with its own — git's "dubious ownership" check,
// dpkg, tar — would then refuse to touch its own working tree. Report the
// virtual identity instead, which is also what chown() promised when it
// accepted the change, so the guest's view of ownership stays consistent.
#define BN_VIRT_STAT(st)                       \
    do {                                       \
        if (bn_fake_root()) {                  \
            (st).st_uid = bn_vruid;            \
            (st).st_gid = bn_vrgid;            \
        }                                      \
    } while (0)

// ── path mapping ───────────────────────────────────────────────────
//
// Rules, mirroring src/launcher/rootfs.rs:
//   * only absolute paths are rewritten
//   * /proc, /sys and /dev stay with the host kernel (/dev/shm excepted)
//   * paths already inside the rootfs, or inside the launcher's own install
//     prefix, are left alone so nothing is prefixed twice
//   * a path missing from the rootfs is still rewritten, so the kernel
//     reports ENOENT instead of exposing the host's file of that name

// True when `path` is exactly `prefix` or lives directly below it.
static int bn_under(const char *path, const char *prefix) {
    if (!path || !prefix || !*prefix) return 0;
    size_t n = strlen(prefix);
    if (strncmp(path, prefix, n) != 0) return 0;
    return path[n] == '\0' || path[n] == '/';
}

static int bn_under_any(const char *path, const char *const *prefixes, size_t count) {
    for (size_t i = 0; i < count; i++)
        if (bn_under(path, prefixes[i])) return 1;
    return 0;
}

static const char *const BN_HOST_VIRTUAL[] = { "/proc", "/sys", "/dev" };
static const char *const BN_HOST_VIRTUAL_EXCEPTIONS[] = { "/dev/shm" };

// Host directories the guest reaches through their own absolute path, as set
// by the launcher from --host-path / BIONILUX_HOST_PATHS. These are Android
// paths that must not be prefixed with the rootfs: public storage and the host
// application's private data directory.
static int bn_under_host_paths(const char *path) {
    static char *list;
    static int init;
    if (!init) {
        init = 1;
        const char *v = bn_env("BIONILUX_HOST_PATHS");
        if (v && *v) list = strdup(v);
    }
    if (!list) return 0;

    const char *p = list;
    for (;;) {
        const char *end = strchr(p, ':');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        char item[PATH_MAX];
        if (n > 0 && n < sizeof item) {
            memcpy(item, p, n);
            item[n] = '\0';
            if (bn_under(path, item)) return 1;
        }
        if (!end) return 0;
        p = end + 1;
    }
}

// True when the path must reach the kernel unchanged.
static int bn_passthrough(const char *path) {
    if (!path || path[0] != '/') return 1;
    const char *root = bn_rootfs();
    if (!root) return 1;

    size_t nvirt = sizeof BN_HOST_VIRTUAL / sizeof BN_HOST_VIRTUAL[0];
    size_t nexc = sizeof BN_HOST_VIRTUAL_EXCEPTIONS / sizeof BN_HOST_VIRTUAL_EXCEPTIONS[0];
    if (!bn_under_any(path, BN_HOST_VIRTUAL_EXCEPTIONS, nexc) &&
        bn_under_any(path, BN_HOST_VIRTUAL, nvirt))
        return 1;

    if (bn_under(path, root)) return 1;
    if (bn_under(path, bn_env("BIONILUX_PREFIX"))) return 1;
    if (bn_under(path, bn_env("BIONILUX_RUNTIME_DIR"))) return 1;
    if (bn_under(path, bn_env("BIONILUX_PRELOAD"))) return 1;
    if (bn_under_host_paths(path)) return 1;
    return 0;
}

// Collapse "." and ".." lexically. Symlinks are deliberately not followed
// here: the kernel does that afterwards, using the physical path. ".." is
// clamped at the root, so no amount of traversal escapes the guest.
static void bn_normalize(const char *in, char *out, size_t size) {
    if (size < 2) { if (size) out[0] = '\0'; return; }
    int absolute = (in && in[0] == '/');
    size_t floor = absolute ? 1u : 0u;
    size_t o = 0;
    if (absolute) out[o++] = '/';

    const char *p = in ? in : "";
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *seg = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - seg);

        if (len == 1 && seg[0] == '.') continue;
        if (len == 2 && seg[0] == '.' && seg[1] == '.') {
            if (o > floor) {
                if (out[o - 1] == '/') o--;
                while (o > floor && out[o - 1] != '/') o--;
            } else if (!absolute) {
                if (o && o + 1 < size) out[o++] = '/';
                if (o + 2 < size) { out[o++] = '.'; out[o++] = '.'; }
            }
            continue;
        }
        if (o > floor && o + 1 < size) out[o++] = '/';
        size_t copy = len;
        if (o + copy + 1 > size) copy = size - o - 1;
        memcpy(out + o, seg, copy);
        o += copy;
    }
    size_t input_len = in ? strlen(in) : 0;
    const char *last = in ? strrchr(in, '/') : NULL;
    last = last ? last + 1 : in;
    int directory = input_len && (in[input_len - 1] == '/' ||
        (last && (!strcmp(last, ".") || !strcmp(last, ".."))));
    if (directory && o > 1 && out[o - 1] != '/' && o + 1 < size) out[o++] = '/';
    if (o == 0) out[o++] = absolute ? '/' : '.';
    out[o < size ? o : size - 1] = '\0';
}

// A failure path must be impossible to open *or create*. A named sentinel in
// the rootfs can exist (or be created by O_CREAT), and an empty path succeeds
// for some *at calls with AT_EMPTY_PATH. This absolute name is PATH_MAX bytes
// long and has one overlong component, so the kernel rejects every lookup.
// Return static storage rather than truncating it into the caller's buffer.
static const char bn_invalid_path[PATH_MAX + 1] = {
    [0] = '/', [1 ... PATH_MAX - 1] = 'x', [PATH_MAX] = '\0'
};

// Mapping helpers preserve their path-or-buffer interface on success. On
// overflow they return this guaranteed failing name, never an unmapped host
// path or a usable truncated name. Callers must use the returned pointer.
static const char *bn_unrepresentable(const char *path) {
    DBG("map: %s -> unrepresentable path\n", path ? path : "(null)");
    errno = ENAMETOOLONG;
    return bn_invalid_path;
}

// Rewrite `path` into `buf`, returning either `buf`, `path`, or a failure name.
static const char *bn_map(const char *path, char *buf, size_t size) {
    const char *root = bn_rootfs();
    if (!root || !path || !*path || bn_passthrough(path)) return path;

    char norm[PATH_MAX];
    // bn_normalize() truncates silently; a truncated guest path would alias a
    // different guest file, so treat it as unrepresentable instead.
    if (strlen(path) >= sizeof norm) return bn_unrepresentable(path);
    bn_normalize(path, norm, sizeof norm);

    int written = snprintf(buf, size, "%s%s", root, norm);
    if (written <= 0 || (size_t)written >= size) return bn_unrepresentable(path);

    if (bn_lenient() && access(buf, F_OK) != 0) return path;
    DBG("map: %s -> %s\n", path, buf);
    return buf;
}

// Rewrite a physical host path back into the guest's view of it.
static const char *bn_unmap(const char *path, char *buf, size_t size) {
    const char *root = bn_rootfs();
    if (!root || !path || !bn_under(path, root)) return path;
    const char *rest = path + strlen(root);
    if (*rest == '\0') rest = "/";
    int written = snprintf(buf, size, "%s", rest);
    // Report the absent guest name rather than the physical path the caller
    // already holds: the guest can only turn it into a failing lookup.
    if (written <= 0 || (size_t)written >= size) return bn_unrepresentable(path);
    return buf;
}

// True when any component of a relative path is "..".
static int bn_has_dotdot(const char *path) {
    const char *p = path;
    while (*p) {
        while (*p == '/') p++;
        const char *seg = p;
        while (*p && *p != '/') p++;
        if (p - seg == 2 && seg[0] == '.' && seg[1] == '.') return 1;
    }
    return 0;
}

// The process's physical working directory, bypassing our own unmapping hook.
static int bn_physical_cwd(char *buf, size_t size) {
    typedef char *(*fn_t)(char *, size_t);
    static _Thread_local fn_t real;
    REAL(real, "getcwd");
    return real && real(buf, size) != NULL;
}

static ssize_t resolve_fd_path(int fd, char *buf, size_t size);

// Physical directory a path argument is resolved against.
static int bn_dir_base(int dirfd, char *buf, size_t size) {
    if (dirfd == AT_FDCWD) return bn_physical_cwd(buf, size);
    return resolve_fd_path(dirfd, buf, size) > 0;
}

// Resolve a path argument the way the guest means it.
//
// The subtle case is a relative path containing "..". Handing it to the kernel
// resolves it against the *physical* working directory, so from guest / a path
// like ../foo would climb out of the rootfs and reach the host. Resolving such
// paths against the guest working directory first — with ".." clamped at the
// guest root — keeps the traversal inside the guest.
//
// Relative paths without ".." cannot escape the physical working directory,
// which is already inside the rootfs, so they are passed through untouched.
static const char *bn_resolve(int dirfd, const char *path, char *buf, size_t size) {
    if (!path || !*path) return path;
    if (path[0] == '/') return bn_map(path, buf, size);
    if (!bn_rootfs()) return path;

    int dotdot = bn_has_dotdot(path);
    // A component-wise walk (GNU mkdir -p, for example) starts at guest /
    // and eventually reaches an authorized host mount. Even a plain relative
    // component must switch to that host directory at the mount boundary.
    // Passing it through would instead create a shadow tree below rootfs/data.
    if (!dotdot) {
        char physical[PATH_MAX], logical_buf[PATH_MAX], joined[PATH_MAX];
        if (!bn_dir_base(dirfd, physical, sizeof physical)) return path;
        const char *logical = bn_unmap(physical, logical_buf, sizeof logical_buf);
        if (logical == physical) return path;
        int n = snprintf(joined, sizeof joined, "%s/%s", logical, path);
        // Returning `path` here would hand the kernel a path whose mapping we
        // could not even compute; fail closed like the rest of the mapper.
        if (n <= 0 || (size_t)n >= sizeof joined) return bn_unrepresentable(path);
        char norm[PATH_MAX];
        bn_normalize(joined, norm, sizeof norm);
        if (!bn_under_host_paths(norm)) return path;
        n = snprintf(buf, size, "%s", norm);
        if (n <= 0 || (size_t)n >= size) return bn_unrepresentable(path);
        return buf;
    }

    char base[PATH_MAX];
    if (!bn_dir_base(dirfd, base, sizeof base)) return path;

    char logical_base[PATH_MAX];
    const char *logical = bn_unmap(base, logical_base, sizeof logical_base);
    if (logical == base) {
        if (bn_passthrough(base)) return path;
        logical = "/";
    }

    char joined[PATH_MAX];
    int n = snprintf(joined, sizeof joined, "%s/%s", logical, path);
    // A relative path with ".." is only contained because it was resolved here
    // first; if that resolution does not fit, passing `path` through lets the
    // kernel climb out of the rootfs from the physical working directory.
    if (n <= 0 || (size_t)n >= sizeof joined) return bn_unrepresentable(path);

    char norm[PATH_MAX];
    bn_normalize(joined, norm, sizeof norm);
    return bn_map(norm, buf, size);
}

// ── rerouting ──────────────────────────────────────────────────────
static int is_launcher(const char *path, const char *launcher) {
    return launcher && path && strcmp(path, launcher) == 0;
}

// The Android system linker, which an app process may execve even though it
// may not execve the launcher it owns: SELinux grants execute_no_trans on
// apk_data_file only. The linker maps the launcher instead.
static const char *system_linker(void) {
    static _Thread_local char found[PATH_MAX];
    static _Thread_local int resolved;
    if (!resolved) {
        const char *candidates[] = { "/system/bin/linker64", "/system/bin/linker" };
        for (size_t i = 0; i < sizeof candidates / sizeof *candidates; i++) {
            // The public access() is hooked and maps guest paths into the
            // rootfs, where the host linker does not exist. The syscall sees
            // the host path.
            if (syscall(SYS_faccessat, AT_FDCWD, candidates[i], X_OK, 0) == 0) {
                snprintf(found, sizeof found, "%s", candidates[i]);
                break;
            }
        }
        resolved = 1;
    }
    return found[0] ? found : NULL;
}

// A caller may supply a minimal child environment. Keep only the runtime's
// own configuration when absent from envp; never inherit arbitrary host values.
static char **strip_ld_preload(char *const envp[]) {
    // Linux treats NULL envp like { NULL }. Both still need private rootfs
    // transport for the launcher; on_init restores the requested empty guest
    // environment after caching that context. Dropping transport escapes the
    // guest and does not keep the launcher from adding its own defaults.
    char *empty[] = {NULL};
    if (!envp) envp = empty;
    size_t envc = 0;
    while (envp[envc]) envc++;
    const char *preload = NULL;
    for (size_t i = 0; i < envc; i++)
        if (!strncmp(envp[i], "LD_PRELOAD=", 11)) preload = envp[i] + 11;
    int minimal = bn_rootfs() && !bn_env_has(envp, "BIONILUX_ROOTFS=");
    size_t keep_size = sizeof BN_ENV_KEEP;
    if (minimal) {
        for (size_t k = 0; k < sizeof bn_context / sizeof bn_context[0]; k++)
            if (bn_env_has(envp, bn_context[k].key)) keep_size += strlen(bn_context[k].key);
        for (size_t k = 0; k < sizeof bn_env_defaults / sizeof bn_env_defaults[0]; k++)
            if (bn_env_has(envp, bn_env_defaults[k])) keep_size += strlen(bn_env_defaults[k]);
    }
    size_t slots = envc + sizeof bn_context / sizeof bn_context[0] + 3;
    size_t extra = preload ? sizeof "BIONILUX_INTERNAL_PRELOAD=" + strlen(preload) : 0;
    char **ev = malloc(slots * sizeof *ev + extra + (minimal ? keep_size : 0));
    if (!ev) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < envc; i++)
        if (strncmp(envp[i], "LD_PRELOAD=", 11) != 0 &&
            strncmp(envp[i], "BIONILUX_INTERNAL_PRELOAD=", sizeof "BIONILUX_INTERNAL_PRELOAD=" - 1) != 0 &&
            (!minimal || strncmp(envp[i], BN_ENV_KEEP, sizeof BN_ENV_KEEP - 1))) ev[j++] = envp[i];
    if (preload) {
        char *saved = (char *)(ev + slots);
        snprintf(saved, extra, "BIONILUX_INTERNAL_PRELOAD=%s", preload);
        ev[j++] = saved;
    }
    if (minimal) {
        char *saved = (char *)(ev + slots) + extra;
        memcpy(saved, BN_ENV_KEEP, sizeof BN_ENV_KEEP - 1);
        char *out = saved + sizeof BN_ENV_KEEP - 1;
        for (size_t k = 0; k < sizeof bn_context / sizeof bn_context[0]; k++) {
            const char *key = bn_context[k].key;
            if (!bn_env_has(envp, key)) continue;
            size_t len = strlen(key) - 1;
            memcpy(out, key, len); out += len; *out++ = ':';
        }
        for (size_t k = 0; k < sizeof bn_env_defaults / sizeof bn_env_defaults[0]; k++) {
            const char *key = bn_env_defaults[k];
            if (!bn_env_has(envp, key)) continue;
            size_t len = strlen(key) - 1;
            memcpy(out, key, len); out += len; *out++ = ':';
        }
        *out = 0;
        ev[j++] = saved;
    }
    for (size_t key = 0; key < sizeof bn_context / sizeof bn_context[0]; key++) {
        size_t len = strlen(bn_context[key].key);
        int provided = 0;
        for (size_t i = 0; i < envc; i++)
            if (!strncmp(envp[i], bn_context[key].key, len)) { provided = 1; break; }
        if (provided) continue;
        char *entry = bn_context[key].entry;
        for (size_t i = 0; environ && environ[i]; i++)
            if (!strncmp(environ[i], bn_context[key].key, len)) { entry = environ[i]; break; }
        if (entry) ev[j++] = entry;
    }
    ev[j] = NULL;
    return ev;
}

static int bn_check_interpreter(const char *script, unsigned depth);

// As with glibc execvpe(), search the caller's PATH, not envp's PATH.
static int bn_which(const char *name, const char *path, char *out, size_t size) {
    if (!name || !*name) { errno = ENOENT; return 0; }
    if (!path) path = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";
    int denied = 0;
    for (const char *p = path; ; ) {
        const char *end = strchr(p, ':');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        int n = len ? snprintf(out, size, "%.*s/%s", (int)len, p, name)
                    : snprintf(out, size, "./%s", name);
        if (n > 0 && (size_t)n < size) {
            if (bn_check_interpreter(out, 0) == 0 || errno == ENOEXEC) return 1;
            switch (errno) {
                case EACCES: denied = 1; break;
                case ENOENT: case ENOTDIR: case ESTALE: case ENODEV: case ETIMEDOUT: break;
                default: return 0;
            }
        }
        if (!end) break;
        p = end + 1;
    }
    errno = denied ? EACCES : ENOENT;
    return 0;
}

// Fail before replacing the caller if the kernel-level shebang interpreter
// cannot execute. env's optional program is deliberately left to env itself.
static int bn_check_interpreter(const char *script, unsigned depth) {
    typedef int (*open_fn)(const char *, int, ...);
    static _Thread_local open_fn real_open;
    REAL(real_open, "open");
    char mapped[PATH_MAX], line[PATH_MAX];
    const char *physical = bn_resolve(AT_FDCWD, script, mapped, sizeof mapped);
    if (access(physical, X_OK) != 0) return -1;
    struct stat st;
    if (stat(physical, &st) != 0) return -1;
    if (!S_ISREG(st.st_mode)) { errno = EACCES; return -1; }
    int fd = real_open ? real_open(physical, O_RDONLY | O_CLOEXEC | O_NONBLOCK) : -1;
    if (fd < 0) return -1;
    ssize_t got;
    do { got = read(fd, line, sizeof line - 1); } while (got < 0 && errno == EINTR);
    int saved = errno;
    close(fd);
    if (got < 0) { errno = saved; return -1; }
    if (got >= 4 && !memcmp(line, "\177ELF", 4)) return 0;
    if (got < 2 || line[0] != '#' || line[1] != '!') { errno = ENOEXEC; return -1; }
    if (depth >= 4) { errno = ELOOP; return -1; }
    line[got] = '\0';
    char *start = line + 2;
    while (*start == ' ' || *start == '\t') start++;
    char *end = start;
    while (*end && *end != ' ' && *end != '\t' && *end != '\r' && *end != '\n') end++;
    *end = '\0';
    if (!*start) { errno = ENOEXEC; return -1; }
    char legacy[PATH_MAX];
    const char *prefix = bn_env("BIONILUX_PREFIX");
    if (!bn_rootfs() && prefix) {
        const char *rest = NULL;
        if (!strncmp(start, "/bin/", 5)) rest = start + 5;
        else if (!strncmp(start, "/usr/bin/", 9)) rest = start + 9;
        if (rest) {
            int n = snprintf(legacy, sizeof legacy, "%s/bin/%s", prefix, rest);
            if (n < 0 || (size_t)n >= sizeof legacy) { errno = ENAMETOOLONG; return -1; }
            start = legacy;
        }
    }
    return bn_check_interpreter(start, depth + 1);
}

// Build [launcher, target, argv[1..]] with a stripped envp.
// Returns 1 when the call was rerouted, 0 when it should be handed to the
// kernel untouched, and -1 when `target` cannot be resolved at all — a bare
// name that is not in the guest's PATH must not fall through to libc, which
// would then search the host's.
static int reroute(int search_path, const char *target, char *const argv[], char *const envp[],
                   const char **launcher, char ***nargv, char ***nenvp) {
    *launcher = bn_env("BIONILUX_BINARY_PATH");
    if (!*launcher || !target || is_launcher(target, *launcher)) return 0;

    char resolved[PATH_MAX];
    if (!strchr(target, '/')) {
        if (search_path) {
            if (!bn_which(target, getenv("PATH"), resolved, sizeof resolved)) return -1;
        } else {
            int n = snprintf(resolved, sizeof resolved, "./%s", target);
            if (n < 0 || (size_t)n >= sizeof resolved) { errno = ENAMETOOLONG; return -1; }
        }
        target = resolved;
    }

    // Report pre-exec errors to the caller, not as a launcher child exit.
    int shell_fallback = 0;
    // The probe must use the mapped path: an absolute guest path does not
    // exist on the host.
    if (strchr(target, '/')) {
        char buf[PATH_MAX];
        const char *probe = bn_resolve(AT_FDCWD, target, buf, sizeof buf);
        if (access(probe, X_OK) != 0) return -1;
        struct stat st;
        if (stat(probe, &st) != 0) return -1;
        if (!S_ISREG(st.st_mode)) { errno = EACCES; return -1; }
        typedef int (*open_fn)(const char *, int, ...);
        static _Thread_local open_fn real_open;
        REAL(real_open, "open");
        int fd = real_open ? real_open(probe, O_RDONLY | O_CLOEXEC | O_NONBLOCK) : -1;
        if (fd >= 0) {
            unsigned char magic[4];
            ssize_t got;
            do { got = read(fd, magic, sizeof magic); } while (got < 0 && errno == EINTR);
            close(fd);
            if (got >= 2 && magic[0] == '#' && magic[1] == '!') {
                if (bn_check_interpreter(probe, 0) != 0) {
                    if (errno != ENOEXEC || search_path != 1) return -1;
                    shell_fallback = 1;
                }
            }
            if (got >= 0 && !(got >= 2 && magic[0] == '#' && magic[1] == '!') &&
                !(got == 4 && memcmp(magic, "\177ELF", 4) == 0)) {
                if (search_path != 1) { errno = ENOEXEC; return -1; }
                shell_fallback = 1;
            }
        }
    }

    size_t argc = 0;
    while (argv && argv[argc]) argc++;
    size_t n = argc ? argc : 1;

    const char *original_argv0 = shell_fallback ? "/bin/sh" : (argc ? argv[0] : "");
    size_t target_len = strlen(target) + 1;
    size_t argv0_len = strlen(original_argv0) + 1;
    char **av = malloc((n + 6) * sizeof *av + target_len + argv0_len);
    char **ev = strip_ld_preload(envp);
    if (!av || !ev) { free(av); free(ev); errno = ENOMEM; return -1; }

    av[0] = (char *)*launcher;
    av[1] = "--argv0";
    av[2] = (char *)(av + n + 6);
    memcpy(av[2], original_argv0, argv0_len);
    av[3] = "--";
    // Both strings may originate in a caller's stack; own them until exec/spawn.
    av[4] = av[2] + argv0_len;
    memcpy(av[4], target, target_len);
    size_t offset = 4;
    if (shell_fallback) { av[5] = av[4]; av[4] = "/bin/sh"; offset++; }
    for (size_t i = 1; i < argc; i++) av[i + offset] = argv[i];
    av[n + offset] = NULL;

    *nargv = av;
    *nenvp = ev;
    DBG("Routing through bionilux: %s\n", target);
    return 1;
}

static int real_execve(const char *p, char *const a[], char *const e[]) {
    typedef int (*fn_t)(const char *, char *const[], char *const[]);
    static _Thread_local fn_t fn;
    REAL(fn, "execve");
    return fn(p, a, e);
}

// Prefix an Android system linker without ever treating argv[0] as a filename.
static char **bn_linker_argv(const char *linker, const char *path, char *const argv[]) {
    size_t n = 0;
    while (argv && argv[n]) n++;
    char **shifted = calloc(n + 3, sizeof *shifted);
    if (!shifted) return NULL;
    shifted[0] = (char *)linker;
    shifted[1] = (char *)path;
    for (size_t i = 1; i < n; i++) shifted[i + 1] = argv[i];
    return shifted;
}

static int run_rerouted(const char *launcher, char **av, char **ev) {
    // On Android the launcher in app data cannot be execve'd; the system
    // linker maps it instead. Its first argument names the executable to map,
    // independent of the caller's argv[0]. The launcher then observes its own
    // path in argv[0], while /proc/self/exe still names the system linker.
    const char *linker = system_linker();
    if (linker) {
        char **shifted = bn_linker_argv(linker, launcher, av);
        if (!shifted) { free(av); free(ev); errno = ENOMEM; return -1; }
        int r = real_execve(linker, shifted, ev);
        int e = errno;
        free(shifted); free(av); free(ev);
        errno = e;
        return r;
    }
    int r = real_execve(launcher, av, ev);
    int e = errno;
    free(av); free(ev);
    errno = e;
    return r;
}

static int exec_launcher(const char *path, char *const argv[], char *const envp[]) {
    char **clean = strip_ld_preload(envp);
    if (!clean) { errno = ENOMEM; return -1; }
    const char *linker = system_linker();
    int r;
    if (linker) {
        char **shifted = bn_linker_argv(linker, path, argv);
        if (!shifted) { free(clean); errno = ENOMEM; return -1; }
        r = real_execve(linker, shifted, clean);
        free(shifted);
    } else {
        r = real_execve(path, argv, clean);
    }
    int e = errno;
    free(clean);
    errno = e;
    return r;
}

// ── exec* family ───────────────────────────────────────────────────
int execve(const char *path, char *const argv[], char *const envp[]) {
    DBG("HOOK execve(%s)\n", path);
    if (is_launcher(path, bn_env("BIONILUX_BINARY_PATH")))
        return exec_launcher(path, argv, envp);
    const char *l; char **av, **ev;
    int r = reroute(0, path, argv, envp, &l, &av, &ev);
    if (r < 0) return -1;
    if (r) return run_rerouted(l, av, ev);
    return real_execve(path, argv, envp);
}

int execv(const char *path, char *const argv[]) {
    return execve(path, argv, environ);
}

int execvp(const char *file, char *const argv[]) {
    typedef int (*fn_t)(const char *, char *const[]);
    static _Thread_local fn_t real;
    REAL(real, "execvp");
    DBG("HOOK execvp(%s)\n", file);
    if (is_launcher(file, bn_env("BIONILUX_BINARY_PATH")))
        return exec_launcher(file, argv, environ);
    const char *l; char **av, **ev;
    int r = reroute(1, file, argv, environ, &l, &av, &ev);
    if (r < 0) return -1;
    if (r) return run_rerouted(l, av, ev);
    return real(file, argv);
}

// execvpe() is a separate public symbol, not an alias of execvp(): it searches
// the caller's PATH (envp supplies only the child's environment). GNU make calls it for every
// recipe, handing each child its own environment, so leaving it to libc made
// make's direct-exec path — the one used whenever a command has no shell
// metacharacter — resolve on the host and fail with ENOENT. That is what broke
// a recursive kernel build as `make: /usr/bin/make: No such file or directory`.
int execvpe(const char *file, char *const argv[], char *const envp[]) {
    if (is_launcher(file, bn_env("BIONILUX_BINARY_PATH")))
        return exec_launcher(file, argv, envp);
    const char *l; char **av, **ev;
    int r = reroute(1, file, argv, envp, &l, &av, &ev);
    if (r < 0) return -1;
    if (r) return run_rerouted(l, av, ev);

    typedef int (*fn_t)(const char *, char *const[], char *const[]);
    static _Thread_local fn_t real;
    REAL(real, "execvpe");
    if (real) return real(file, argv, envp);
    errno = ENOSYS;
    return -1;
}

// va_list -> argv. Pointer so the caller's position advances on aarch64
// (va_list is a struct, not an array). Caller frees.
static char **va_to_argv(const char *arg0, va_list *app) {
    size_t n = 1;
    va_list copy;
    va_copy(copy, *app);
    while (va_arg(copy, const char *)) n++;
    va_end(copy);

    char **argv = malloc((n + 1) * sizeof *argv);
    if (!argv) return NULL;

    argv[0] = (char *)arg0;
    for (size_t i = 1; i < n; i++) argv[i] = va_arg(*app, char *);
    argv[n] = NULL;
    return argv;
}

int execl(const char *path, const char *arg0, ...) {
    va_list ap; va_start(ap, arg0);
    char **argv = va_to_argv(arg0, &ap);
    va_end(ap);
    if (!argv) { errno = ENOMEM; return -1; }
    int r = execve(path, argv, environ);
    int e = errno; free(argv); errno = e;
    return r;
}

int execlp(const char *file, const char *arg0, ...) {
    va_list ap; va_start(ap, arg0);
    char **argv = va_to_argv(arg0, &ap);
    va_end(ap);
    if (!argv) { errno = ENOMEM; return -1; }
    int r = execvp(file, argv);
    int e = errno; free(argv); errno = e;
    return r;
}

int execle(const char *path, const char *arg0, ...) {
    va_list ap; va_start(ap, arg0);
    char **argv = va_to_argv(arg0, &ap);
    (void)va_arg(ap, char *);  // consume trailing NULL
    char *const *envp = va_arg(ap, char *const *);
    va_end(ap);
    if (!argv) { errno = ENOMEM; return -1; }
    int r = execve(path, argv, envp);
    int e = errno; free(argv); errno = e;
    return r;
}

// /proc/self/fd/N -> real path. -1 for memfd/(deleted) or on error.
static ssize_t resolve_fd_path(int fd, char *buf, size_t size) {
    // The physical path is required here, so bypass our own readlinkat hook:
    // it rewrites the target into the guest's view, and a caller that resolves
    // a relative argument against this result would then hand a logical path
    // to code that expects a host path.
    typedef ssize_t (*fn_t)(int, const char *, char *, size_t);
    static _Thread_local fn_t real; REAL(real, "readlinkat");
    if (!real) return -1;
    char link[64];
    int n = snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    if (n < 0 || (size_t)n >= sizeof link) return -1;
    ssize_t r = real(AT_FDCWD, link, buf, size);
    if (r <= 0 || (size_t)r >= size) return -1;
    buf[r] = '\0';
    if (strstr(buf, " (deleted)")) return -1;
    if (strncmp(buf, "memfd:", 6) == 0) return -1;
    return r;
}

int fexecve(int fd, char *const argv[], char *const envp[]) {
    typedef int (*fn_t)(int, char *const[], char *const[]);
    static _Thread_local fn_t real;
    REAL(real, "fexecve");
    if (bn_env("BIONILUX_BINARY_PATH")) {
        char path[PATH_MAX];
        if (resolve_fd_path(fd, path, sizeof path) > 0)
            return execve(path, argv, envp);
    }
    if (real) return real(fd, argv, envp);
    errno = ENOSYS; return -1;
}

int execveat(int dirfd, const char *path, char *const argv[],
             char *const envp[], int flags) {
    typedef int (*fn_t)(int, const char *, char *const[], char *const[], int);
    static _Thread_local fn_t real;
    REAL(real, "execveat");
    if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) { errno = EINVAL; return -1; }
    if (bn_env("BIONILUX_BINARY_PATH")) {
        if (!*path) {
            if (flags & AT_EMPTY_PATH) return fexecve(dirfd, argv, envp);
        } else {
            char mapped[PATH_MAX];
            const char *target = bn_resolve(dirfd, path, mapped, sizeof mapped);
            if (flags & AT_SYMLINK_NOFOLLOW) {
                struct stat st;
                if (fstatat(dirfd, target, &st, AT_SYMLINK_NOFOLLOW) != 0) return -1;
                if (S_ISLNK(st.st_mode)) { errno = ELOOP; return -1; }
            }
            if (*target == '/' || dirfd == AT_FDCWD) return execve(target, argv, envp);
            char base[PATH_MAX], joined[PATH_MAX];
            if (resolve_fd_path(dirfd, base, sizeof base) > 0) {
                int n = snprintf(joined, sizeof joined, "%s/%s", base, target);
                if (n < 0 || (size_t)n >= sizeof joined) { errno = ENAMETOOLONG; return -1; }
                return execve(joined, argv, envp);
            }
        }
    }
    if (real) return real(dirfd, path, argv, envp, flags);
    errno = ENOSYS; return -1;
}

// ── posix_spawn* ───────────────────────────────────────────────────
typedef int (*spawn_fn)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                        const posix_spawnattr_t *, char *const[], char *const[]);

static spawn_fn spawn_plain(void) {
    static _Thread_local spawn_fn fn;
    REAL(fn, "posix_spawn");
    return fn;
}

static int spawn_impl(int search_path, pid_t *pid, const char *path,
                      const posix_spawn_file_actions_t *fa, const posix_spawnattr_t *attr,
                      char *const argv[], char *const envp[]) {
    spawn_fn plain = spawn_plain();
    if (!plain) return ENOSYS;
    DBG("HOOK spawn(p=%d, %s)\n", search_path, path ? path : "(null)");

    if (is_launcher(path, bn_env("BIONILUX_BINARY_PATH"))) {
        char **clean = strip_ld_preload(envp);
        if (!clean) return ENOMEM;
        const char *linker = system_linker();
        int r;
        if (linker) {
            char **shifted = bn_linker_argv(linker, path, argv);
            if (!shifted) { free(clean); return ENOMEM; }
            r = plain(pid, linker, fa, attr, shifted, clean);
            free(shifted);
        } else {
            r = plain(pid, path, fa, attr, argv, clean);
        }
        int e = errno; free(clean); errno = e;
        return r;
    }

    const char *l; char **av, **ev;
    int re = reroute(search_path ? 2 : 0, path, argv, envp, &l, &av, &ev);
    if (re < 0) return errno;
    if (re) {
        const char *linker = system_linker();
        char **shifted = linker ? bn_linker_argv(linker, l, av) : NULL;
        if (linker && !shifted) { free(av); free(ev); return ENOMEM; }
        int r = plain(pid, linker ? linker : l, fa, attr, shifted ? shifted : av, ev);
        int e = errno; free(shifted); free(av); free(ev); errno = e;
        return r;
    }

    if (search_path) {
        typedef int (*fn_t)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                            const posix_spawnattr_t *, char *const[], char *const[]);
        static _Thread_local fn_t real;
        REAL(real, "posix_spawnp");
        if (real) return real(pid, path, fa, attr, argv, envp);
        return ENOSYS;
    }
    return plain(pid, path, fa, attr, argv, envp);
}

int posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa,
                const posix_spawnattr_t *attr, char *const argv[], char *const envp[]) {
    return spawn_impl(0, pid, path, fa, attr, argv, envp);
}

int posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *fa,
                 const posix_spawnattr_t *attr, char *const argv[], char *const envp[]) {
    return spawn_impl(1, pid, file, fa, attr, argv, envp);
}

// ── open family ────────────────────────────────────────────────────
// O_TMPFILE does not include O_CREAT but still takes a mode argument.
static int open_uses_mode(int flags) {
#ifdef O_TMPFILE
    if ((flags & O_TMPFILE) == O_TMPFILE) return 1;
#endif
    return (flags & O_CREAT) != 0;
}

typedef int (*open_fn)(const char *, int, ...);
typedef int (*openat_fn)(int, const char *, int, ...);

int open(const char *path, int flags, ...) {
    static _Thread_local open_fn real; REAL(real, "open");
    char buf[PATH_MAX];
    const char *t = bn_resolve(AT_FDCWD, path, buf, sizeof buf);
    if (open_uses_mode(flags)) {
        va_list ap; va_start(ap, flags);
        mode_t mode = va_arg(ap, mode_t); va_end(ap);
        return real(t, flags, mode);
    }
    return real(t, flags);
}

int open64(const char *path, int flags, ...) {
    static _Thread_local open_fn real; REAL(real, "open64");
    char buf[PATH_MAX];
    const char *t = bn_resolve(AT_FDCWD, path, buf, sizeof buf);
    if (open_uses_mode(flags)) {
        va_list ap; va_start(ap, flags);
        mode_t mode = va_arg(ap, mode_t); va_end(ap);
        return real(t, flags, mode);
    }
    return real(t, flags);
}

// _FORTIFY_SOURCE rewrites open() with a literal path into __open_2.
int __open_2(const char *path, int flags) {
    static _Thread_local open_fn real; REAL(real, "__open_2");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), flags);
}

int __open64_2(const char *path, int flags) {
    static _Thread_local open_fn real; REAL(real, "__open64_2");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), flags);
}

int creat(const char *path, mode_t mode) {
    return open(path, O_CREAT | O_WRONLY | O_TRUNC, mode);
}

// dlopen() takes a path, and the dynamic loader then reads it with its own
// syscalls, which no preload can see. An absolute path — how a language
// runtime loads an extension module from its @INC / sys.path, and how PAM, NSS
// plugins and SASL mechanisms are opened — would therefore be searched on the
// *host*. Mapping it here is what makes those loads find the guest's copy.
void *dlopen(const char *filename, int flags) {
    typedef void *(*fn_t)(const char *, int);
    static _Thread_local fn_t real; REAL(real, "dlopen");
    if (!real) { errno = ENOSYS; return NULL; }
    if (!filename || !*filename || !bn_rootfs()) return real(filename, flags);
    DBG("dlopen: %s flags=0x%x\n", filename, flags);
    // DEEPBIND puts libc ahead of the preload in a plugin's symbol scope,
    // disabling guest paths and DNS for that plugin (Julia's bundled libcurl
    // is one real example). A rootfs depends on interposition, so keep the
    // ordinary loader scope while it is enabled. No-rootfs use is unchanged.
    flags &= ~RTLD_DEEPBIND;
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, filename, buf, sizeof buf), flags);
}

int creat64(const char *path, mode_t mode) {
    return open64(path, O_CREAT | O_WRONLY | O_TRUNC, mode);
}

int openat(int dirfd, const char *path, int flags, ...) {
    static _Thread_local openat_fn real; REAL(real, "openat");
    char buf[PATH_MAX];
    const char *t = bn_resolve(dirfd, path, buf, sizeof buf);
    if (open_uses_mode(flags)) {
        va_list ap; va_start(ap, flags);
        mode_t mode = va_arg(ap, mode_t); va_end(ap);
        return real(dirfd, t, flags, mode);
    }
    return real(dirfd, t, flags);
}

int openat64(int dirfd, const char *path, int flags, ...) {
    static _Thread_local openat_fn real; REAL(real, "openat64");
    char buf[PATH_MAX];
    const char *t = bn_resolve(dirfd, path, buf, sizeof buf);
    if (open_uses_mode(flags)) {
        va_list ap; va_start(ap, flags);
        mode_t mode = va_arg(ap, mode_t); va_end(ap);
        return real(dirfd, t, flags, mode);
    }
    return real(dirfd, t, flags);
}

int __openat_2(int dirfd, const char *path, int flags) {
    static _Thread_local openat_fn real; REAL(real, "__openat_2");
    char buf[PATH_MAX];
    const char *t = bn_resolve(dirfd, path, buf, sizeof buf);
    return real(dirfd, t, flags);
}

int __openat64_2(int dirfd, const char *path, int flags) {
    static _Thread_local openat_fn real; REAL(real, "__openat64_2");
    char buf[PATH_MAX];
    const char *t = bn_resolve(dirfd, path, buf, sizeof buf);
    return real(dirfd, t, flags);
}

// stdio entry points. Applications call these directly; glibc's own internal
// callers cannot be intercepted, so both layers matter.
FILE *fopen(const char *path, const char *mode) {
    typedef FILE *(*fn_t)(const char *, const char *);
    static _Thread_local fn_t real; REAL(real, "fopen");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), mode);
}

FILE *fopen64(const char *path, const char *mode) {
    typedef FILE *(*fn_t)(const char *, const char *);
    static _Thread_local fn_t real; REAL(real, "fopen64");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), mode);
}

FILE *freopen(const char *path, const char *mode, FILE *stream) {
    typedef FILE *(*fn_t)(const char *, const char *, FILE *);
    static _Thread_local fn_t real; REAL(real, "freopen");
    if (!path) return real(NULL, mode, stream);
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), mode, stream);
}

DIR *opendir(const char *path) {
    typedef DIR *(*fn_t)(const char *);
    static _Thread_local fn_t real; REAL(real, "opendir");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf));
}

// ── stat / access ──────────────────────────────────────────────────
// Managed runtimes may explicitly resolve e.g. chmod from a libc handle.
// That bypasses ELF interposition even though the program is dynamically
// linked. Redirect only our path/identity wrappers, and only libc handles;
// RTLD_NEXT must remain untouched because every REAL() lookup relies on it.
typedef void *(*bn_dlsym_fn)(void *, const char *);
__attribute__((visibility("hidden"))) bn_dlsym_fn bn_real_dlsym;

__attribute__((used, visibility("hidden")))
bn_dlsym_fn bn_dlsym_init(void) {
    bn_dlsym_fn real = __atomic_load_n(&bn_real_dlsym, __ATOMIC_ACQUIRE);
    if (!real) {
#if defined(__x86_64__)
        real = (bn_dlsym_fn)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
#elif defined(__aarch64__)
        real = (bn_dlsym_fn)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17");
#endif
        __atomic_store_n(&bn_real_dlsym, real, __ATOMIC_RELEASE);
    }
    return real;
}

// Special handles depend on the caller's return address. Tail forwarding
// them from assembly preserves RTLD_NEXT's actual caller, rather than making
// it incorrectly search after this preload for every DSO in the process.
#if defined(__x86_64__)
__asm__(
    ".text\n.p2align 4\n.globl dlsym\n.type dlsym,@function\ndlsym:\n"
    "test %rdi,%rdi\nje 1f\ncmp $-1,%rdi\nje 1f\njmp bn_dlsym_dispatch\n"
    "1: mov bn_real_dlsym(%rip),%rax\ntest %rax,%rax\nje 2f\njmp *%rax\n"
    "2: push %rdi\npush %rsi\nsub $8,%rsp\ncall bn_dlsym_init\nadd $8,%rsp\npop %rsi\npop %rdi\njmp *%rax\n"
    ".size dlsym,.-dlsym\n"
);
#elif defined(__aarch64__)
__asm__(
    ".text\n.p2align 4\n.globl dlsym\n.type dlsym,%function\ndlsym:\n"
    "cbz x0,1f\ncmn x0,#1\nb.eq 1f\nb bn_dlsym_dispatch\n"
    "1: adrp x9,bn_real_dlsym\nldr x9,[x9,:lo12:bn_real_dlsym]\ncbz x9,2f\nbr x9\n"
    "2: stp x0,x1,[sp,#-32]!\nstp x29,x30,[sp,#16]\nbl bn_dlsym_init\nmov x9,x0\nldp x29,x30,[sp,#16]\nldp x0,x1,[sp],#32\nbr x9\n"
    ".size dlsym,.-dlsym\n"
);
#endif

__attribute__((used, visibility("hidden")))
void *bn_dlsym_dispatch(void *handle, const char *name) {
    bn_dlsym_fn real = bn_dlsym_init();
    static _Thread_local int active;
    if (!real) return NULL;
    void *result = real(handle, name);
    if (!result || active || handle == RTLD_NEXT || handle == RTLD_DEFAULT || !bn_rootfs()) return result;
    int saved = errno;
    active = 1;
    Dl_info implementation;
    if (dladdr(result, &implementation) && implementation.dli_fname) {
        // A lookup on another DSO can still resolve a dependency's libc
        // implementation, as Julia's symbol resolver does for mkstemp.
        // Judge the resolved definition, not merely the requested handle.
        const char *leaf = strrchr(implementation.dli_fname, '/');
        leaf = leaf ? leaf + 1 : implementation.dli_fname;
        if (!strcmp(leaf, "libc.so.6")) {
            // Only substitute symbols actually defined by this preload. This
            // also covers temporary-file and spawn APIs without maintaining a
            // second, inevitably incomplete list of the interposed functions.
            void *hook = real(RTLD_DEFAULT, name);
            Dl_info own, selected;
            if (hook && dladdr((void *)&bn_resolve, &own) && dladdr(hook, &selected) && own.dli_fbase == selected.dli_fbase) {
                DBG("libc lookup redirected: %s\n", name);
                result = hook;
            }
        }
    }
    active = 0;
    errno = saved;
    return result;
}

#include "compat_shadow.inc.c"

// Older glibc binaries (including .NET's System.Native) call the versioned
// __xstat ABI rather than stat. Its hidden libc implementation does not pass
// through our public stat hook. Forward the version unchanged so unsupported
// ABI versions still fail instead of interpreting the wrong struct layout.
#define BN_XSTAT(name, type) \
int name(int version, const char *path, type *st) { \
    typedef int (*fn_t)(int, const char *, type *); \
    static _Thread_local fn_t real; REAL(real, #name); \
    if (!real) { errno = ENOSYS; return -1; } \
    char buf[PATH_MAX]; \
    const char *t = bn_resolve(AT_FDCWD, path, buf, sizeof buf); \
    int rc = real(version, t, st); \
    if (rc == 0) { BN_VIRT_STAT(*st); BN_SHADOW_NLINK(*st, AT_FDCWD, t); } \
    return rc; \
}
BN_XSTAT(__xstat, struct stat)
BN_XSTAT(__lxstat, struct stat)
BN_XSTAT(__xstat64, struct stat64)
BN_XSTAT(__lxstat64, struct stat64)
#undef BN_XSTAT

#define BN_FXSTAT(name, type) \
int name(int version, int fd, type *st) { \
    typedef int (*fn_t)(int, int, type *); \
    static _Thread_local fn_t real; REAL(real, #name); \
    if (!real) { errno = ENOSYS; return -1; } \
    int rc = real(version, fd, st); \
    if (rc == 0) BN_VIRT_STAT(*st); \
    return rc; \
}
BN_FXSTAT(__fxstat, struct stat)
BN_FXSTAT(__fxstat64, struct stat64)
#undef BN_FXSTAT

#define BN_FXSTATAT(name, type) \
int name(int version, int fd, const char *path, type *st, int flags) { \
    typedef int (*fn_t)(int, int, const char *, type *, int); \
    static _Thread_local fn_t real; REAL(real, #name); \
    if (!real) { errno = ENOSYS; return -1; } \
    char buf[PATH_MAX]; \
    const char *t = bn_resolve(fd, path, buf, sizeof buf); \
    int rc = real(version, fd, t, st, flags); \
    if (rc == 0) { BN_VIRT_STAT(*st); BN_SHADOW_NLINK(*st, fd, t); } \
    return rc; \
}
BN_FXSTATAT(__fxstatat, struct stat)
BN_FXSTATAT(__fxstatat64, struct stat64)
#undef BN_FXSTATAT

int stat(const char *path, struct stat *st) {
    typedef int (*fn_t)(const char *, struct stat *);
    static _Thread_local fn_t real; REAL(real, "stat");
    char buf[PATH_MAX];
    const char *t = bn_resolve(AT_FDCWD, path, buf, sizeof buf);
    int rc = real(t, st);
    if (rc == 0) { BN_VIRT_STAT(*st); BN_SHADOW_NLINK(*st, AT_FDCWD, t); }
    return rc;
}

int lstat(const char *path, struct stat *st) {
    typedef int (*fn_t)(const char *, struct stat *);
    static _Thread_local fn_t real; REAL(real, "lstat");
    char buf[PATH_MAX];
    const char *t = bn_resolve(AT_FDCWD, path, buf, sizeof buf);
    int rc = real(t, st);
    if (rc == 0) { BN_VIRT_STAT(*st); BN_SHADOW_NLINK(*st, AT_FDCWD, t); }
    return rc;
}

int stat64(const char *path, struct stat64 *st) {
    typedef int (*fn_t)(const char *, struct stat64 *);
    static _Thread_local fn_t real; REAL(real, "stat64");
    char buf[PATH_MAX];
    const char *t = bn_resolve(AT_FDCWD, path, buf, sizeof buf);
    int rc = real(t, st);
    if (rc == 0) { BN_VIRT_STAT(*st); BN_SHADOW_NLINK(*st, AT_FDCWD, t); }
    return rc;
}

int lstat64(const char *path, struct stat64 *st) {
    typedef int (*fn_t)(const char *, struct stat64 *);
    static _Thread_local fn_t real; REAL(real, "lstat64");
    char buf[PATH_MAX];
    const char *t = bn_resolve(AT_FDCWD, path, buf, sizeof buf);
    int rc = real(t, st);
    if (rc == 0) { BN_VIRT_STAT(*st); BN_SHADOW_NLINK(*st, AT_FDCWD, t); }
    return rc;
}

int fstatat(int dirfd, const char *path, struct stat *st, int flags) {
    typedef int (*fn_t)(int, const char *, struct stat *, int);
    static _Thread_local fn_t real; REAL(real, "fstatat");
    char buf[PATH_MAX];
    const char *t = bn_resolve(dirfd, path, buf, sizeof buf);
    int rc = real(dirfd, t, st, flags);
    if (rc == 0) { BN_VIRT_STAT(*st); BN_SHADOW_NLINK(*st, dirfd, t); }
    return rc;
}

int fstatat64(int dirfd, const char *path, struct stat64 *st, int flags) {
    typedef int (*fn_t)(int, const char *, struct stat64 *, int);
    static _Thread_local fn_t real; REAL(real, "fstatat64");
    char buf[PATH_MAX];
    const char *t = bn_resolve(dirfd, path, buf, sizeof buf);
    int rc = real(dirfd, t, st, flags);
    if (rc == 0) { BN_VIRT_STAT(*st); BN_SHADOW_NLINK(*st, dirfd, t); }
    return rc;
}

// A descriptor the guest opened must report the same owner as the path it
// opened, or a program that stats a file both ways sees two different owners.
int fstat(int fd, struct stat *st) {
    typedef int (*fn_t)(int, struct stat *);
    static _Thread_local fn_t real; REAL(real, "fstat");
    int rc = real(fd, st);
    if (rc == 0) BN_VIRT_STAT(*st);
    return rc;
}

int fstat64(int fd, struct stat64 *st) {
    typedef int (*fn_t)(int, struct stat64 *);
    static _Thread_local fn_t real; REAL(real, "fstat64");
    int rc = real(fd, st);
    if (rc == 0) BN_VIRT_STAT(*st);
    return rc;
}

int access(const char *path, int mode) {
    char buf[PATH_MAX];
#if defined(__x86_64__)
    // Android's x86_64 app filter allows the *at system calls used by bionic.
    return syscall(SYS_faccessat, AT_FDCWD, bn_resolve(AT_FDCWD, path, buf, sizeof buf), mode);
#else
    typedef int (*fn_t)(const char *, int);
    static _Thread_local fn_t real; REAL(real, "access");
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), mode);
#endif
}

// glibc checks effective credentials inside euidaccess()/eaccess(). Its
// internal file checks do not pass through the path hooks, so map the path here.
//
// GNU make uses eaccess() to decide whether a recipe command is executable.
// When it says no, make reports "No such file or directory" and gives up
// without ever forking — observed as a recipe failing with no clone in its
// syscall trace. That broke make's direct-exec path (any recipe or $(shell ...)
// command without shell metacharacters) and with it a kernel build. Mapping the
// path here lets the real eaccess() stat the physical file, which exists.
#ifdef __x86_64__
static int bn_equal_access_credentials(void) {
    // Use the kernel identities because the preload can report virtual root.
    return syscall(SYS_getuid) == syscall(SYS_geteuid) &&
           syscall(SYS_getgid) == syscall(SYS_getegid);
}
#endif

int euidaccess(const char *path, int mode) {
#ifdef __x86_64__
    // glibc's equal-credentials fast path calls the hidden legacy access.
    if (bn_equal_access_credentials()) return access(path, mode);
#endif
    typedef int (*fn_t)(const char *, int);
    static _Thread_local fn_t real; REAL(real, "euidaccess");
    if (!real) { errno = ENOSYS; return -1; }
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), mode);
}

int eaccess(const char *path, int mode) {
#ifdef __x86_64__
    if (bn_equal_access_credentials()) return access(path, mode);
#endif
    typedef int (*fn_t)(const char *, int);
    static _Thread_local fn_t real; REAL(real, "eaccess");
    if (!real) return euidaccess(path, mode);
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), mode);
}

// glibc's stat()/lstat() wrappers are implemented with the statx syscall on
// current kernels, and coreutils calls statx directly when it is available.
int statx(int dirfd, const char *path, int flags, unsigned int mask,
          struct statx *st) {
    typedef int (*fn_t)(int, const char *, int, unsigned int, struct statx *);
    static _Thread_local fn_t real;
    REAL(real, "statx");
    if (!real) { errno = ENOSYS; return -1; }
    char buf[PATH_MAX];
    int rc = real(dirfd, bn_resolve(dirfd, path, buf, sizeof buf), flags, mask, st);
    if (rc == 0 && bn_fake_root()) {
        st->stx_uid = bn_vruid;
        st->stx_gid = bn_vrgid;
    }
    return rc;
}

int faccessat(int dirfd, const char *path, int mode, int flags) {
    typedef int (*fn_t)(int, const char *, int, int);
    static _Thread_local fn_t real; REAL(real, "faccessat");
    char buf[PATH_MAX];
    const char *t = bn_resolve(dirfd, path, buf, sizeof buf);
    return real(dirfd, t, mode, flags);
}

int statvfs(const char *path, struct statvfs *st) {
    typedef int (*fn_t)(const char *, struct statvfs *);
    static _Thread_local fn_t real; REAL(real, "statvfs");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), st);
}

int statvfs64(const char *path, struct statvfs64 *st) {
    typedef int (*fn_t)(const char *, struct statvfs64 *);
    static _Thread_local fn_t real; REAL(real, "statvfs64");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), st);
}

// ── directory and file operations ──────────────────────────────────
int chdir(const char *path) {
    typedef int (*fn_t)(const char *);
    static _Thread_local fn_t real; REAL(real, "chdir");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf));
}

char *getcwd(char *buf, size_t size) {
    typedef char *(*fn_t)(char *, size_t);
    static _Thread_local fn_t real; REAL(real, "getcwd");
    char *r = real(buf, size);
    if (!r) return r;
    char mapped[PATH_MAX];
    const char *logical = bn_unmap(r, mapped, sizeof mapped);
    if (logical == r) return r;
    if (logical == bn_invalid_path) {
        if (!buf) free(r);
        errno = ENAMETOOLONG;
        return NULL;
    }
    size_t len = strlen(logical);
    if (buf) {
        if (len >= size) { errno = ERANGE; return NULL; }
        memcpy(buf, logical, len + 1);
        return buf;
    }
    // glibc allocated the result; hand back a guest-sized copy instead.
    char *copy = malloc(len + 1);
    if (!copy) { errno = ENOMEM; free(r); return NULL; }
    memcpy(copy, logical, len + 1);
    free(r);
    return copy;
}

// _FORTIFY_SOURCE rewrites getcwd(buf, sizeof buf) into __getcwd_chk.
char *__getcwd_chk(char *buf, size_t size, size_t buflen) {
    if (size > buflen) __chk_fail();
    return getcwd(buf, size);
}

int chmod(const char *path, mode_t mode) {
#ifdef __x86_64__
    return fchmodat(AT_FDCWD, path, mode, 0);
#else
    typedef int (*fn_t)(const char *, mode_t);
    static _Thread_local fn_t real; REAL(real, "chmod");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), mode);
#endif
}

// coreutils' chmod prefers fchmodat, so this entry point is the one that
// actually matters for dpkg and package maintainer scripts.
int fchmodat(int dirfd, const char *path, mode_t mode, int flags) {
    typedef int (*fn_t)(int, const char *, mode_t, int);
    static _Thread_local fn_t real; REAL(real, "fchmodat");
    char buf[PATH_MAX];
    return real(dirfd, bn_resolve(dirfd, path, buf, sizeof buf), mode, flags);
}

int fchmodat2(int dirfd, const char *path, mode_t mode, int flags) {
    typedef int (*fn_t)(int, const char *, mode_t, int);
    static _Thread_local fn_t real; REAL(real, "fchmodat2");
    if (!real) { errno = ENOSYS; return -1; }
    char buf[PATH_MAX];
    return real(dirfd, bn_resolve(dirfd, path, buf, sizeof buf), mode, flags);
}

int truncate(const char *path, off_t length) {
    typedef int (*fn_t)(const char *, off_t);
    static _Thread_local fn_t real; REAL(real, "truncate");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), length);
}

int truncate64(const char *path, off64_t length) {
    typedef int (*fn_t)(const char *, off64_t);
    static _Thread_local fn_t real; REAL(real, "truncate64");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), length);
}

int mknod(const char *path, mode_t mode, dev_t dev) {
    typedef int (*fn_t)(const char *, mode_t, dev_t);
    static _Thread_local fn_t real; REAL(real, "mknod");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), mode, dev);
}

int mknodat(int dirfd, const char *path, mode_t mode, dev_t dev) {
    typedef int (*fn_t)(int, const char *, mode_t, dev_t);
    static _Thread_local fn_t real; REAL(real, "mknodat");
    char buf[PATH_MAX];
    return real(dirfd, bn_resolve(dirfd, path, buf, sizeof buf), mode, dev);
}

int mkdir(const char *path, mode_t mode) {
#if defined(__x86_64__)
    return mkdirat(AT_FDCWD, path, mode);
#else
    typedef int (*fn_t)(const char *, mode_t);
    static _Thread_local fn_t real; REAL(real, "mkdir");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), mode);
#endif
}

int mkdirat(int dirfd, const char *path, mode_t mode) {
    typedef int (*fn_t)(int, const char *, mode_t);
    static _Thread_local fn_t real; REAL(real, "mkdirat");
    char buf[PATH_MAX];
    const char *t = bn_resolve(dirfd, path, buf, sizeof buf);
    return real(dirfd, t, mode);
}

int rmdir(const char *path) {
    typedef int (*fn_t)(const char *);
    static _Thread_local fn_t real; REAL(real, "rmdir");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf));
}

int unlink(const char *path) {
#if defined(__x86_64__)
    return unlinkat(AT_FDCWD, path, 0);
#else
    typedef int (*fn_t)(const char *);
    static _Thread_local fn_t real; REAL(real, "unlink");
    char buf[PATH_MAX];
    const char *t = bn_resolve(AT_FDCWD, path, buf, sizeof buf);
    int rc = real(t);
    if (rc == 0) bn_shadow_forget_path(AT_FDCWD, t);
    return rc;
#endif
}

#ifdef __x86_64__
int dup2(int oldfd, int newfd) {
    if (oldfd == newfd) {
        return fcntl(oldfd, F_GETFD) < 0 ? -1 : newfd;
    }
    return dup3(oldfd, newfd, 0);
}

pid_t getpgrp(void) {
    return getpgid(0);
}
#endif

int unlinkat(int dirfd, const char *path, int flags) {
    typedef int (*fn_t)(int, const char *, int);
    static _Thread_local fn_t real; REAL(real, "unlinkat");
    char buf[PATH_MAX];
    const char *t = bn_resolve(dirfd, path, buf, sizeof buf);
    int rc = real(dirfd, t, flags);
    if (rc == 0) bn_shadow_forget_path(dirfd, t);
    return rc;
}

int rename(const char *from, const char *to) {
#if defined(__x86_64__)
    return renameat(AT_FDCWD, from, AT_FDCWD, to);
#else
    typedef int (*fn_t)(const char *, const char *);
    static _Thread_local fn_t real; REAL(real, "rename");
    char b1[PATH_MAX], b2[PATH_MAX];
    const char *f = bn_resolve(AT_FDCWD, from, b1, sizeof b1);
    const char *t = bn_resolve(AT_FDCWD, to, b2, sizeof b2);
    return real(f, t);
#endif
}

int renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) {
    typedef int (*fn_t)(int, const char *, int, const char *);
    static _Thread_local fn_t real; REAL(real, "renameat");
    char b1[PATH_MAX], b2[PATH_MAX];
    const char *f = bn_resolve(olddirfd, oldpath, b1, sizeof b1);
    const char *t = bn_resolve(newdirfd, newpath, b2, sizeof b2);
    return real(olddirfd, f, newdirfd, t);
}

int renameat2(int olddirfd, const char *oldpath, int newdirfd, const char *newpath,
              unsigned int flags) {
    typedef int (*fn_t)(int, const char *, int, const char *, unsigned int);
    static _Thread_local fn_t real; REAL(real, "renameat2");
    if (!real) { errno = ENOSYS; return -1; }
    char b1[PATH_MAX], b2[PATH_MAX];
    const char *f = bn_resolve(olddirfd, oldpath, b1, sizeof b1);
    const char *t = bn_resolve(newdirfd, newpath, b2, sizeof b2);
    return real(olddirfd, f, newdirfd, t, flags);
}

// Android refuses hard links in practice — `fs.protected_hardlinks`, a FUSE
// mount for shared storage, or vendor SELinux policy — and this holds even for
// a file the caller owns in its own private directory. dpkg keeps a backup of
// the file it is about to replace by linking it, so a refusal breaks apt
// outright.
//
// Falling back to a copy keeps the guarantee the caller actually relies on (the
// old contents survive) and only loses the inode identity. It is attempted only
// for a regular file, where hard-link and copy semantics agree, and never
// silently: the substitution is reported under BIONILUX_DEBUG.
static int bn_copy_file(int fromfd, const char *from, int tofd, const char *to,
                         const struct stat *st) {
    typedef int (*open_fn)(int, const char *, int, ...);
    typedef int (*unlink_fn)(int, const char *, int);
    static _Thread_local open_fn ro;
    static _Thread_local unlink_fn ru;
    REAL(ro, "openat"); REAL(ru, "unlinkat");
    if (!ro || !ru) { errno = ENOSYS; return -1; }
    int in = ro(fromfd, from, O_RDONLY | O_CLOEXEC);
    if (in < 0) return -1;
    int out = ro(tofd, to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (out < 0) { int saved = errno; close(in); errno = saved; return -1; }
    char buf[65536];
    int rc = 0;
    for (;;) {
        ssize_t got = read(in, buf, sizeof buf);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) { rc = -1; break; }
        if (!got) break;
        ssize_t done = 0;
        while (done < got) {
            ssize_t put = write(out, buf + done, (size_t)(got - done));
            if (put < 0 && errno == EINTR) continue;
            if (put <= 0) { if (!put) errno = EIO; rc = -1; break; }
            done += put;
        }
        if (rc) break;
    }
    if (!rc) rc = fchmod(out, st->st_mode & 07777);
    struct timespec times[] = {st->st_atim, st->st_mtim};
    if (!rc) rc = futimens(out, times);
    int saved = errno;
    close(in);
    if (close(out) < 0 && !rc) { saved = errno; rc = -1; }
    if (rc) ru(tofd, to, 0);
    errno = saved;
    return rc;
}

static int bn_link_or_copy(int fromfd, const char *from, int tofd, const char *to,
                            int flags, int rc, int error) {
    if (rc == 0) return 0;
    if (error != EPERM && error != EACCES && error != EOPNOTSUPP && error != EXDEV) {
        errno = error; return rc;
    }
    typedef int (*stat_fn)(int, const char *, struct stat *, int);
    static _Thread_local stat_fn real;
    REAL(real, "fstatat");
    struct stat st;
    int stat_flags = flags & AT_SYMLINK_FOLLOW ? 0 : AT_SYMLINK_NOFOLLOW;
    // Do not silently turn a hard link to a symlink into a copy of its target.
    if (real && real(fromfd, from, &st, stat_flags) == 0 && S_ISREG(st.st_mode)) {
        int copied = bn_copy_file(fromfd, from, tofd, to, &st);
        if (!copied) {
            (void)bn_shadow_record_link(fromfd, from, tofd, to);
            DBG("link: copied after kernel refusal: %s -> %s\n", from, to);
        }
        return copied;
    }
    errno = error;
    return rc;
}

int link(const char *from, const char *to) {
#ifdef __x86_64__
    return linkat(AT_FDCWD, from, AT_FDCWD, to, 0);
#else
    typedef int (*fn_t)(const char *, const char *);
    static _Thread_local fn_t real; REAL(real, "link");
    char b1[PATH_MAX], b2[PATH_MAX];
    const char *f = bn_resolve(AT_FDCWD, from, b1, sizeof b1);
    const char *t = bn_resolve(AT_FDCWD, to, b2, sizeof b2);
    int rc = real(f, t);
    if (rc == 0 || !bn_rootfs()) return rc;
    return bn_link_or_copy(AT_FDCWD, f, AT_FDCWD, t, 0, rc, errno);
#endif
}

// An absolute symlink target is stored as its physical path, and readlink()
// maps it back, so the guest always sees the logical target it asked for.
// Storing it verbatim would let a link such as /usr/lib/os-release ->
// /etc/os-release escape the guest at open() time.
static const char *bn_map_symlink_target(const char *target, int dirfd,
                                         const char *linkpath, char *buf, size_t size) {
    if (!target) return target;
    if (!bn_rootfs()) return target;
    if (target[0] == '/') {
        if (bn_under(target, bn_rootfs())) return target;
        return bn_map(target, buf, size);
    }
    if (!bn_has_dotdot(target) || !linkpath || !*linkpath) return target;
    char physical[PATH_MAX];
    if (linkpath[0] == '/') {
        if (strlen(linkpath) >= sizeof physical) return bn_unrepresentable(target);
        memcpy(physical, linkpath, strlen(linkpath) + 1);
    } else {
        char base[PATH_MAX];
        if (!bn_dir_base(dirfd, base, sizeof base)) return target;
        int n = snprintf(physical, sizeof physical, "%s/%s", base, linkpath);
        if (n <= 0 || (size_t)n >= sizeof physical) return bn_unrepresentable(target);
    }
    char *slash = strrchr(physical, '/');
    if (!slash) return target;
    *slash = '\0';
    if (!bn_under(physical, bn_rootfs())) return target; // authorized host cwd
    char joined[PATH_MAX], norm[PATH_MAX];
    int n = snprintf(joined, sizeof joined, "%s/%s", physical, target);
    if (n <= 0 || (size_t)n >= sizeof joined) return bn_unrepresentable(target);
    bn_normalize(joined, norm, sizeof norm);
    if (bn_under(norm, bn_rootfs())) return target; // ordinary relative link

    // The kernel cannot clamp a relative target at the guest root. Store a
    // mapped absolute target only when its lexical .. traversal crosses it.
    char logical[PATH_MAX];
    const char *parent = bn_unmap(physical, logical, sizeof logical);
    n = snprintf(joined, sizeof joined, "%s/%s", parent, target);
    if (n <= 0 || (size_t)n >= sizeof joined) return bn_unrepresentable(target);
    bn_normalize(joined, norm, sizeof norm);
    return bn_map(norm, buf, size);
}

int symlink(const char *target, const char *linkpath) {
    typedef int (*fn_t)(const char *, const char *);
    static _Thread_local fn_t real; REAL(real, "symlink");
    char tbuf[PATH_MAX], lbuf[PATH_MAX];
    const char *lp = bn_resolve(AT_FDCWD, linkpath, lbuf, sizeof lbuf);
    const char *tg = bn_map_symlink_target(target, AT_FDCWD, lp, tbuf, sizeof tbuf);
    return real(tg, lp);
}

int symlinkat(const char *target, int dirfd, const char *linkpath) {
    typedef int (*fn_t)(const char *, int, const char *);
    static _Thread_local fn_t real; REAL(real, "symlinkat");
    char tbuf[PATH_MAX], lbuf[PATH_MAX];
    const char *lp = bn_resolve(dirfd, linkpath, lbuf, sizeof lbuf);
    const char *tg = bn_map_symlink_target(target, dirfd, lp, tbuf, sizeof tbuf);
    return real(tg, dirfd, lp);
}

int linkat(int ofd, const char *from, int nfd, const char *to, int flags) {
    typedef int (*fn_t)(int, const char *, int, const char *, int);
    static _Thread_local fn_t real; REAL(real, "linkat");
    char b1[PATH_MAX], b2[PATH_MAX];
    const char *f = bn_resolve(ofd, from, b1, sizeof b1);
    const char *t = bn_resolve(nfd, to, b2, sizeof b2);
    int rc = real(ofd, f, nfd, t, flags);
    if (rc == 0 || !bn_rootfs()) return rc;
    return bn_link_or_copy(ofd, f, nfd, t, flags, rc, errno);
}

int utimensat(int dirfd, const char *path, const struct timespec times[2], int flags) {
    typedef int (*fn_t)(int, const char *, const struct timespec[2], int);
    static _Thread_local fn_t real; REAL(real, "utimensat");
    if (!real) { errno = ENOSYS; return -1; }
    char buf[PATH_MAX];
    const char *t = bn_resolve(dirfd, path, buf, sizeof buf);
    return real(dirfd, t, times, flags);
}

int utimes(const char *path, const struct timeval times[2]) {
    typedef int (*fn_t)(const char *, const struct timeval[2]);
    static _Thread_local fn_t real; REAL(real, "utimes");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), times);
}

int utime(const char *path, const struct utimbuf *times) {
    typedef int (*fn_t)(const char *, const struct utimbuf *);
    static _Thread_local fn_t real; REAL(real, "utime");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), times);
}

// ── readlink / realpath ────────────────────────────────────────────
// The kernel sees the explicitly invoked loader as the executable. Both
// readlink and realpath must expose the original program, including the
// aliases used by libuv and managed language hosts.
static int bn_self_exe(const char *path) {
    if (!path) return 0;
    if (!strcmp(path, "/proc/self/exe") || !strcmp(path, "/proc/thread-self/exe")) return 1;
    char own[64];
    snprintf(own, sizeof own, "/proc/%ld/exe", (long)getpid());
    return !strcmp(path, own);
}

static ssize_t fake_exe(char *buf, size_t size) {
    const char *exe = bn_env("BIONILUX_TARGET_EXE");
    if (!exe) return -1;
    if (size == 0) { errno = EINVAL; return -1; }
    size_t len = strlen(exe);
    size_t n = len < size ? len : size;
    memcpy(buf, exe, n);
    return (ssize_t)n;
}

ssize_t readlinkat(int dirfd, const char *path, char *buf, size_t size) {
    typedef ssize_t (*fn_t)(int, const char *, char *, size_t);
    static _Thread_local fn_t real; REAL(real, "readlinkat");
    if (bn_self_exe(path)) {
        ssize_t r = fake_exe(buf, size);
        if (r >= 0) return r;
    }
    if (size == 0) { errno = EINVAL; return -1; }
    char mapped[PATH_MAX], raw[PATH_MAX + 1];
    const char *t = bn_resolve(dirfd, path, mapped, sizeof mapped);
    ssize_t r = real(dirfd, t, raw, PATH_MAX);
    if (r <= 0) return r;
    raw[r] = '\0';
    char logical[PATH_MAX];
    const char *u = bn_unmap(raw, logical, sizeof logical);
    if (u == bn_invalid_path) { errno = ENAMETOOLONG; return -1; }
    size_t len = strlen(u);
    size_t copy = len < size ? len : size;
    memcpy(buf, u, copy);
    return (ssize_t)copy;
}

ssize_t readlink(const char *path, char *buf, size_t size) {
    return readlinkat(AT_FDCWD, path, buf, size);
}

ssize_t __readlink_chk(const char *path, char *buf, size_t size, size_t buflen) {
    if (size > buflen) __chk_fail();
    return readlink(path, buf, size);
}

ssize_t __readlinkat_chk(int dirfd, const char *path, char *buf, size_t size, size_t buflen) {
    if (size > buflen) __chk_fail();
    return readlinkat(dirfd, path, buf, size);
}

char *realpath(const char *path, char *resolved) {
    typedef char *(*fn_t)(const char *, char *);
    static _Thread_local fn_t real; REAL(real, "realpath");
    if (bn_self_exe(path)) {
        const char *exe = bn_env("BIONILUX_TARGET_EXE");
        if (exe && *exe) path = exe;
    }
    char buf[PATH_MAX];
    char *r = real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), resolved);
    if (!r) return r;
    char logical[PATH_MAX];
    const char *u = bn_unmap(r, logical, sizeof logical);
    if (u == r) return r;
    if (u == bn_invalid_path) {
        if (!resolved) free(r);
        errno = ENAMETOOLONG;
        return NULL;
    }
    size_t len = strlen(u);
    if (resolved) {
        memcpy(resolved, u, len + 1);
        return resolved;
    }
    // glibc allocated the result; hand back a guest-sized copy instead.
    char *copy = malloc(len + 1);
    if (!copy) { free(r); errno = ENOMEM; return NULL; }
    memcpy(copy, u, len + 1);
    free(r);
    return copy;
}

// uname's machine field describes the guest ABI, rather than an Android
// native bridge's underlying kernel. Keep all other kernel fields intact.
int uname(struct utsname *name) {
    typedef int (*fn_t)(struct utsname *);
    static _Thread_local fn_t real; REAL(real, "uname");
    int rc = real(name);
    if (rc == 0 && bn_rootfs()) {
#if defined(__x86_64__)
        snprintf(name->machine, sizeof name->machine, "x86_64");
#elif defined(__aarch64__)
        snprintf(name->machine, sizeof name->machine, "aarch64");
#endif
    }
    return rc;
}

// _FORTIFY_SOURCE rewrites realpath(path, buf) into __realpath_chk. Debian and
// Ubuntu enable fortification by default, so this entry point matters as much
// as realpath itself.
char *__realpath_chk(const char *path, char *resolved, size_t resolvedlen) {
    char *logical = realpath(path, NULL);
    if (!logical) return NULL;
    size_t len = strlen(logical) + 1;
    if (len > resolvedlen) { free(logical); __chk_fail(); }
    memcpy(resolved, logical, len);
    free(logical);
    return resolved;
}

// ── fake root and virtual identity ─────────────────────────────────
// apt and dpkg check the effective uid before doing anything and refuse to
// run otherwise; on Android the app's uid can never be 0. Reporting 0 is what
// makes a Debian user space usable at all.
//
// The identity is *virtual*: setuid()/setgid() cannot actually take effect, so
// they record the requested ids and getuid()/getgid() report them back. apt
// verifies the switch it just made, and a stub that always answers 0 would
// fail that check with "Could not switch group". Ownership changes become
// no-ops, because every file already belongs to the app's own uid.
// The variables themselves are declared next to bn_fake_root().

// Android denies audit sockets to application UIDs. Shadow account tools
// explicitly support a kernel without audit, but abort on EACCES/EPERM. Report
// that unsupported facility only after the real audit call was refused, and
// only for a virtual-root guest. Successful host auditing is left intact.
int audit_open(void) {
    typedef int (*fn_t)(void);
    static _Thread_local fn_t real; REAL(real, "audit_open");
    if (!real) { errno = ENOSYS; return -1; }
    int result = real();
    if (result < 0 && bn_rootfs() && bn_fake_root() &&
        (errno == EACCES || errno == EPERM)) errno = EPROTONOSUPPORT;
    return result;
}

uid_t getuid(void) {
    typedef uid_t (*fn_t)(void);
    static _Thread_local fn_t real; REAL(real, "getuid");
    return bn_fake_root() ? bn_vruid : real();
}

uid_t geteuid(void) {
    typedef uid_t (*fn_t)(void);
    static _Thread_local fn_t real; REAL(real, "geteuid");
    return bn_fake_root() ? bn_veuid : real();
}

gid_t getgid(void) {
    typedef gid_t (*fn_t)(void);
    static _Thread_local fn_t real; REAL(real, "getgid");
    return bn_fake_root() ? bn_vrgid : real();
}

gid_t getegid(void) {
    typedef gid_t (*fn_t)(void);
    static _Thread_local fn_t real; REAL(real, "getegid");
    return bn_fake_root() ? bn_vegid : real();
}

int getresuid(uid_t *r, uid_t *e, uid_t *s) {
    if (!bn_fake_root()) {
        typedef int (*fn_t)(uid_t *, uid_t *, uid_t *);
        static _Thread_local fn_t real; REAL(real, "getresuid");
        return real(r, e, s);
    }
    if (r) *r = bn_vruid;
    if (e) *e = bn_veuid;
    if (s) *s = bn_vsuid;
    return 0;
}

int getresgid(gid_t *r, gid_t *e, gid_t *s) {
    if (!bn_fake_root()) {
        typedef int (*fn_t)(gid_t *, gid_t *, gid_t *);
        static _Thread_local fn_t real; REAL(real, "getresgid");
        return real(r, e, s);
    }
    if (r) *r = bn_vrgid;
    if (e) *e = bn_vegid;
    if (s) *s = bn_vsgid;
    return 0;
}

// -1 in a setres* argument means "leave unchanged", per POSIX.
static void bn_set_uid(uid_t r, uid_t e, uid_t s) {
    if (r != (uid_t)-1) bn_vruid = r;
    if (e != (uid_t)-1) bn_veuid = e;
    if (s != (uid_t)-1) bn_vsuid = s;
}

static void bn_set_gid(gid_t r, gid_t e, gid_t s) {
    if (r != (gid_t)-1) bn_vrgid = r;
    if (e != (gid_t)-1) bn_vegid = e;
    if (s != (gid_t)-1) bn_vsgid = s;
}

int setuid(uid_t uid) {
    if (!bn_fake_root()) { errno = EPERM; return -1; }
    bn_set_uid(uid, uid, uid);
    return 0;
}

int seteuid(uid_t uid) {
    if (!bn_fake_root()) { errno = EPERM; return -1; }
    bn_veuid = uid;
    return 0;
}

int setreuid(uid_t r, uid_t e) {
    if (!bn_fake_root()) { errno = EPERM; return -1; }
    bn_set_uid(r, e, (uid_t)-1);
    return 0;
}

int setresuid(uid_t r, uid_t e, uid_t s) {
    if (!bn_fake_root()) { errno = EPERM; return -1; }
    bn_set_uid(r, e, s);
    return 0;
}

int setgid(gid_t gid) {
    if (!bn_fake_root()) { errno = EPERM; return -1; }
    bn_set_gid(gid, gid, gid);
    return 0;
}

int setegid(gid_t gid) {
    if (!bn_fake_root()) { errno = EPERM; return -1; }
    bn_vegid = gid;
    return 0;
}

int setregid(gid_t r, gid_t e) {
    if (!bn_fake_root()) { errno = EPERM; return -1; }
    bn_set_gid(r, e, (gid_t)-1);
    return 0;
}

int setresgid(gid_t r, gid_t e, gid_t s) {
    if (!bn_fake_root()) { errno = EPERM; return -1; }
    bn_set_gid(r, e, s);
    return 0;
}

#if defined(__x86_64__)
// libtinfo temporarily selects the real IDs when opening the terminfo database.
// The application process has one real identity and cannot change its filesystem
// credentials through these syscalls. Report the current guest identity without
// attempting a filesystem credential transition. Outside the guest use libc.
int setfsuid(uid_t uid) {
    typedef int (*fn_t)(uid_t);
    static _Thread_local fn_t real; REAL(real, "setfsuid");
    if (!real) { errno = ENOSYS; return -1; }
    if (bn_rootfs() && bn_fake_root() && bn_equal_access_credentials())
        return (int)bn_veuid;
    return real(uid);
}

int setfsgid(gid_t gid) {
    typedef int (*fn_t)(gid_t);
    static _Thread_local fn_t real; REAL(real, "setfsgid");
    if (!real) { errno = ENOSYS; return -1; }
    if (bn_rootfs() && bn_fake_root() && bn_equal_access_credentials())
        return (int)bn_vegid;
    return real(gid);
}
#endif

// apt's http method drops privileges before fetching, and reports "Could not
// switch group" when these fail. Supplementary groups cannot be changed, so
// they succeed as no-ops for the same reason the uid is virtual.
int setgroups(size_t size, const gid_t *list) {
    (void)size; (void)list;
    if (bn_fake_root()) return 0;
    errno = EPERM;
    return -1;
}

int initgroups(const char *user, gid_t group) {
    (void)user; (void)group;
    if (bn_fake_root()) return 0;
    errno = EPERM;
    return -1;
}

int chown(const char *path, uid_t uid, gid_t gid) {
    typedef int (*fn_t)(const char *, uid_t, gid_t);
    static _Thread_local fn_t real; REAL(real, "chown");
    char buf[PATH_MAX];
    const char *t = bn_resolve(AT_FDCWD, path, buf, sizeof buf);
    if (bn_fake_root()) { (void)uid; (void)gid; return 0; }
    return real(t, uid, gid);
}

int lchown(const char *path, uid_t uid, gid_t gid) {
    typedef int (*fn_t)(const char *, uid_t, gid_t);
    static _Thread_local fn_t real; REAL(real, "lchown");
    char buf[PATH_MAX];
    const char *t = bn_resolve(AT_FDCWD, path, buf, sizeof buf);
    if (bn_fake_root()) { (void)uid; (void)gid; return 0; }
    return real(t, uid, gid);
}

int fchown(int fd, uid_t uid, gid_t gid) {
    typedef int (*fn_t)(int, uid_t, gid_t);
    static _Thread_local fn_t real; REAL(real, "fchown");
    if (bn_fake_root()) { (void)uid; (void)gid; return 0; }
    return real(fd, uid, gid);
}

int fchownat(int dirfd, const char *path, uid_t uid, gid_t gid, int flags) {
    typedef int (*fn_t)(int, const char *, uid_t, gid_t, int);
    static _Thread_local fn_t real; REAL(real, "fchownat");
    char buf[PATH_MAX];
    const char *t = bn_resolve(dirfd, path, buf, sizeof buf);
    if (bn_fake_root()) { (void)uid; (void)gid; return 0; }
    return real(dirfd, t, uid, gid, flags);
}

// ── mkstemp and friends ────────────────────────────────────────────
// glibc creates the temporary file with an internal openat() that cannot be
// interposed, so an absolute template would be created on the *host*. apt
// builds its package caches this way, which shows up as a rename() failure
// between a host temp file and a guest destination.
//
// These wrappers create the file themselves through the mapped path. The
// caller's template keeps its logical spelling, so later rename() and
// unlink() calls on it map the same way and the guest never sees a physical
// path.
static int bn_mkstemp_at(char *tmpl, int extra_flags, int suffixlen) {
    typedef int (*fn_t)(char *, int, int);
    static _Thread_local fn_t real; REAL(real, "mkostemps");
    if (!real) { errno = ENOSYS; return -1; }
    size_t len = strlen(tmpl);
    if (suffixlen < 0 || len < 6 || (size_t)suffixlen > len - 6) {
        errno = EINVAL; return -1;
    }
    char mapped[PATH_MAX];
    const char *target = bn_resolve(AT_FDCWD, tmpl, mapped, sizeof mapped);
    char *physical = strdup(target);
    if (!physical) return -1;
    int fd = real(physical, suffixlen, extra_flags);
    int saved = errno;
    if (fd >= 0) memcpy(tmpl + len - suffixlen - 6,
                        physical + strlen(physical) - suffixlen - 6, 6);
    free(physical);
    errno = saved;
    return fd;
}

int mkstemp(char *tmpl) { return bn_mkstemp_at(tmpl, 0, 0); }
int mkostemp(char *tmpl, int flags) { return bn_mkstemp_at(tmpl, flags, 0); }
int mkstemps(char *tmpl, int suffixlen) { return bn_mkstemp_at(tmpl, 0, suffixlen); }
int mkostemps(char *tmpl, int suffixlen, int flags) {
    return bn_mkstemp_at(tmpl, flags, suffixlen);
}

// The _FILE_OFFSET_BITS=64 spellings are separate symbols rather than header
// aliases, so a program built against them — git imports mkstemp64() — would
// otherwise reach the host through the variant we had not hooked.
int mkstemp64(char *tmpl) { return bn_mkstemp_at(tmpl, 0, 0); }
int mkostemp64(char *tmpl, int flags) { return bn_mkstemp_at(tmpl, flags, 0); }
int mkstemps64(char *tmpl, int suffixlen) { return bn_mkstemp_at(tmpl, 0, suffixlen); }
int mkostemps64(char *tmpl, int suffixlen, int flags) {
    return bn_mkstemp_at(tmpl, flags, suffixlen);
}

// ── remaining path-taking entry points ─────────────────────────────
// libc has a few more public functions that take a path and resolve it
// internally, so an unmapped argument would reach the host file system with
// the guest's spelling. dpkg alone uses lutimes(), mkfifo(), mkdtemp(),
// scandir() and statfs(), and one unmapped call aborts a package installation:
// without lutimes() the symlink members of a package fail with
// `error setting timestamps of '.../liblzma.so.5.dpkg-new': No such file or
// directory`, because the timestamp call went to the host root.

#include <dirent.h>
#include <sys/statfs.h>

int lutimes(const char *path, const struct timeval times[2]) {
    typedef int (*fn_t)(const char *, const struct timeval[2]);
    static _Thread_local fn_t real; REAL(real, "lutimes");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), times);
}

int mkfifo(const char *path, mode_t mode) {
    typedef int (*fn_t)(const char *, mode_t);
    static _Thread_local fn_t real; REAL(real, "mkfifo");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), mode);
}

int mkfifoat(int dirfd, const char *path, mode_t mode) {
    typedef int (*fn_t)(int, const char *, mode_t);
    static _Thread_local fn_t real; REAL(real, "mkfifoat");
    char buf[PATH_MAX];
    return real(dirfd, bn_resolve(dirfd, path, buf, sizeof buf), mode);
}

// glibc's mkdtemp creates the directory with an internal mkdir(), which our
// hook cannot see, so an absolute template would create it on the host. Create
// it here instead, through the mapped path, and keep the caller's template
// logical so later calls on it map the same way.
char *mkdtemp(char *tmpl) {
    typedef char *(*fn_t)(char *);
    static _Thread_local fn_t real; REAL(real, "mkdtemp");
    if (!real) { errno = ENOSYS; return NULL; }
    size_t len = strlen(tmpl);
    if (len < 6) { errno = EINVAL; return NULL; }
    char mapped[PATH_MAX];
    const char *target = bn_resolve(AT_FDCWD, tmpl, mapped, sizeof mapped);
    char *physical = strdup(target);
    if (!physical) return NULL;
    char *result = real(physical);
    int saved = errno;
    if (result) memcpy(tmpl + len - 6, physical + strlen(physical) - 6, 6);
    free(physical);
    errno = saved;
    return result ? tmpl : NULL;
}

int scandir(const char *path, struct dirent ***namelist,
            int (*filter)(const struct dirent *),
            int (*compar)(const struct dirent **, const struct dirent **)) {
    typedef int (*fn_t)(const char *, struct dirent ***, int (*)(const struct dirent *),
                        int (*)(const struct dirent **, const struct dirent **));
    static _Thread_local fn_t real; REAL(real, "scandir");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), namelist, filter, compar);
}

int statfs(const char *path, struct statfs *st) {
    typedef int (*fn_t)(const char *, struct statfs *);
    static _Thread_local fn_t real; REAL(real, "statfs");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), st);
}

int statfs64(const char *path, struct statfs64 *st) {
    typedef int (*fn_t)(const char *, struct statfs64 *);
    static _Thread_local fn_t real; REAL(real, "statfs64");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), st);
}

int remove(const char *path) {
    typedef int (*fn_t)(const char *);
    static _Thread_local fn_t real; REAL(real, "remove");
    char buf[PATH_MAX];
    const char *t = bn_resolve(AT_FDCWD, path, buf, sizeof buf);
    int rc = real(t);
    if (rc == 0) bn_shadow_forget_path(AT_FDCWD, t);
    return rc;
}

int lchmod(const char *path, mode_t mode) {
    typedef int (*fn_t)(const char *, mode_t);
    static _Thread_local fn_t real; REAL(real, "lchmod");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), mode);
}

int scandirat(int dirfd, const char *path, struct dirent ***namelist,
              int (*filter)(const struct dirent *),
              int (*compar)(const struct dirent **, const struct dirent **)) {
    typedef int (*fn_t)(int, const char *, struct dirent ***,
                        int (*)(const struct dirent *),
                        int (*)(const struct dirent **, const struct dirent **));
    static _Thread_local fn_t real; REAL(real, "scandirat");
    char buf[PATH_MAX];
    return real(dirfd, bn_resolve(dirfd, path, buf, sizeof buf), namelist, filter, compar);
}

int scandir64(const char *path, struct dirent64 ***namelist,
              int (*filter)(const struct dirent64 *),
              int (*compar)(const struct dirent64 **, const struct dirent64 **)) {
    typedef int (*fn_t)(const char *, struct dirent64 ***,
                        int (*)(const struct dirent64 *),
                        int (*)(const struct dirent64 **, const struct dirent64 **));
    static _Thread_local fn_t real; REAL(real, "scandir64");
    char buf[PATH_MAX];
    return real(bn_resolve(AT_FDCWD, path, buf, sizeof buf), namelist, filter, compar);
}

// A file action holds a path that the spawned child will open or chdir to. The
// child is the launcher, which expects a physical path, so the guest path has
// to be mapped here — the action object is opaque and cannot be fixed later.
int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *fa, int fd,
                                     const char *path, int oflag, mode_t mode) {
    typedef int (*fn_t)(posix_spawn_file_actions_t *, int, const char *, int, mode_t);
    static _Thread_local fn_t real; REAL(real, "posix_spawn_file_actions_addopen");
    if (!real) return ENOSYS;
    char buf[PATH_MAX];
    return real(fa, fd, bn_resolve(AT_FDCWD, path, buf, sizeof buf), oflag, mode);
}

int posix_spawn_file_actions_addchdir_np(posix_spawn_file_actions_t *fa,
                                         const char *path) {
    typedef int (*fn_t)(posix_spawn_file_actions_t *, const char *);
    static _Thread_local fn_t real; REAL(real, "posix_spawn_file_actions_addchdir_np");
    if (!real) return ENOSYS;
    char buf[PATH_MAX];
    return real(fa, bn_resolve(AT_FDCWD, path, buf, sizeof buf));
}

// Android's application syscall policy exposes accept4. Zero flags preserve
// accept's descriptor semantics, and using libc retains pthread cancellation.
int accept(int fd, struct sockaddr *address, socklen_t *length) {
    return accept4(fd, address, length, 0);
}

// ── getifaddrs fallback via SIOCGIFCONF ────────────────────────────
// Android's SELinux blocks the netlink RTM_GETLINK query glibc's
// getifaddrs uses, so it returns EACCES. WebRTC/ICE needs the local
// interface list to build candidates; without it, connections to
// BDS hang at "Connecting to multiplayer game". ioctl(SIOCGIFCONF)
// is still permitted and gives us the IPv4 interfaces.
struct bn_ifa {
    struct ifaddrs ifa;
    char name[IFNAMSIZ];
    struct sockaddr_in addr, mask;
};

static int fallback_getifaddrs(struct ifaddrs **ifap) {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;

    struct ifreq reqs[32];
    struct ifconf ic;
    memset(&ic, 0, sizeof ic);
    ic.ifc_len = sizeof reqs;
    ic.ifc_req = reqs;
    if (ioctl(s, SIOCGIFCONF, &ic) < 0) {
        int e = errno; close(s); errno = e; return -1;
    }

    int n = ic.ifc_len / (int)sizeof(struct ifreq);
    struct bn_ifa *arr = calloc(n ? n : 1, sizeof *arr);
    if (!arr) { close(s); errno = ENOMEM; return -1; }

    int k = 0;
    for (int i = 0; i < n; i++) {
        if (reqs[i].ifr_addr.sa_family != AF_INET) continue;
        struct bn_ifa *e = &arr[k];

        memcpy(e->name, reqs[i].ifr_name, IFNAMSIZ - 1);
        memcpy(&e->addr, &reqs[i].ifr_addr, sizeof e->addr);

        struct ifreq q;
        memset(&q, 0, sizeof q);
        memcpy(q.ifr_name, e->name, IFNAMSIZ - 1);
        unsigned flags = 0;
        if (ioctl(s, SIOCGIFFLAGS, &q) == 0)
            flags = (unsigned short)q.ifr_flags;
        if (!(flags & IFF_UP)) continue;

        memset(&q, 0, sizeof q);
        memcpy(q.ifr_name, e->name, IFNAMSIZ - 1);
        if (ioctl(s, SIOCGIFNETMASK, &q) == 0)
            memcpy(&e->mask, &q.ifr_netmask, sizeof e->mask);

        e->ifa.ifa_name    = e->name;
        e->ifa.ifa_flags   = flags;
        e->ifa.ifa_addr    = (struct sockaddr *)&e->addr;
        e->ifa.ifa_netmask = (struct sockaddr *)&e->mask;
        if (k > 0) arr[k - 1].ifa.ifa_next = &e->ifa;
        k++;
    }
    close(s);

    if (k == 0) { free(arr); *ifap = NULL; return 0; }
    *ifap = &arr[0].ifa;
    return 0;
}

int getifaddrs(struct ifaddrs **ifap) {
    typedef int (*fn_t)(struct ifaddrs **);
    static _Thread_local fn_t real;
    REAL(real, "getifaddrs");

    int r = real ? real(ifap) : -1;
    int e = errno;

    if (r != 0) {
        DBG("getifaddrs real failed (errno=%d), using SIOCGIFCONF fallback\n", e);
        r = fallback_getifaddrs(ifap);
        e = errno;
    }

    if (bionilux_debug() && r == 0) {
        for (struct ifaddrs *i = *ifap; i; i = i->ifa_next) {
            char ip[INET6_ADDRSTRLEN] = "-";
            if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET)
                inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof ip);
            DBG("  if=%s fam=%d addr=%s\n", i->ifa_name,
                i->ifa_addr ? i->ifa_addr->sa_family : -1, ip);
        }
    } else if (r != 0) {
        DBG("getifaddrs fallback failed (errno=%d)\n", e);
    }
    errno = e;
    return r;
}

// ── guest name resolution ──────────────────────────────────────────
// glibc reads /etc/resolv.conf and the NSS databases through internal aliases
// that never cross the PLT, so inside a rootfs it silently uses the *host's*
// files (and on Android the host has no /etc/resolv.conf at all). Without a
// nameserver it falls back to its compiled-in default, 127.0.0.1:53, where
// nothing listens, so every lookup fails with EAI_AGAIN while raw UDP to the
// device's real resolvers works fine.
//
// The guest's own configuration *is* reachable through our hooks, so the public
// resolver entry points are answered here from the guest's files. Everything
// else is left to glibc: addresses are handed back as numeric strings and glibc
// still builds the result list, so service names, socket types, protocols and
// ordering keep their normal semantics.

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/stat.h>

#define BN_DNS_MAXSRV 4
#define BN_DNS_MAXV4 8
#define BN_DNS_MAXV6 4
#define BN_DNS_MAXSEARCH 4
// Retry limit for one server. glibc allows 5; here every attempt is paid again
// per server and per search domain, so 2 is the ceiling.
#define BN_DNS_MAXATTEMPTS 2
// Total wall-clock budget for one getaddrinfo() call, search list included.
// Without it the worst case is attempts x servers x timeout, multiplied by the
// search domains — minutes with a resolver that silently drops packets.
#define BN_DNS_BUDGET_DEFAULT_MS 10000
#define BN_DNS_BUDGET_MAX_MS 30000

// The budget in force for this call, from BIONILUX_DNS_BUDGET_MS, clamped.
static int bn_dns_budget_ms(void) {
    const char *v = bn_env("BIONILUX_DNS_BUDGET_MS");
    if (!v) return BN_DNS_BUDGET_DEFAULT_MS;
    char *end = NULL;
    long ms = strtol(v, &end, 10);
    if (end == v || *end || ms <= 0) return BN_DNS_BUDGET_DEFAULT_MS;
    return ms > BN_DNS_BUDGET_MAX_MS ? BN_DNS_BUDGET_MAX_MS : (int)ms;
}

typedef struct {
    int v4_count, v6_count;
    struct in_addr v4[BN_DNS_MAXV4];
    struct in6_addr v6[BN_DNS_MAXV6];
    int rcode;      // DNS rcode, or -1 when no server answered
} bn_answer;

typedef struct {
    int loaded;
    int rootfs_version;      // invalidates the cache when --rootfs changes
    unsigned long mtime;     // of the guest's resolv.conf
    unsigned long mtime_nsec;
    int check_countdown;
    int server_count;
    struct sockaddr_in server[BN_DNS_MAXSRV];
    int timeout_ms;
    int attempts;
    int ndots;
    int search_count;
    char search[BN_DNS_MAXSEARCH][256];
} bn_dns_config;

static _Thread_local bn_dns_config bn_dns;

// Whether guest resolution applies at all. Without --rootfs the process is a
// plain Android one and libc's own behaviour must be left untouched.
static int bn_dns_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *off = bn_env("BIONILUX_DNS");
        cached = (bn_rootfs() != NULL) && !(off && strcmp(off, "0") == 0);
    }
    return cached;
}

// Read a guest file through the mapping, using the real (unhooked) entry points.
static ssize_t bn_read_guest(const char *guest, char *buf, size_t cap) {
    typedef int (*open_fn)(const char *, int, ...);
    typedef ssize_t (*read_fn)(int, void *, size_t);
    static _Thread_local open_fn ro; static _Thread_local read_fn rr;
    REAL(ro, "open"); REAL(rr, "read");
    if (!ro || !rr || cap == 0) return -1;

    char path[PATH_MAX];
    int fd = ro(bn_map(guest, path, sizeof path), O_RDONLY);
    if (fd < 0) return -1;
    ssize_t got = rr(fd, buf, cap - 1);
    int e = errno;
    typedef int (*close_fn)(int);
    static _Thread_local close_fn rc; REAL(rc, "close");
    if (rc) rc(fd);
    errno = e;
    if (got < 0) return -1;
    buf[got] = '\0';
    return got;
}

// st_mtim is glibc's; keep one spelling so the loader does not depend on macros.
static void bn_mtime_of(const char *guest, unsigned long *sec, unsigned long *nsec) {
    typedef int (*stat_fn)(const char *, struct stat *);
    static _Thread_local stat_fn rs; REAL(rs, "stat");
    char path[PATH_MAX];
    struct stat st;
    *sec = 0; *nsec = 0;
    if (!rs) return;
    if (rs(bn_map(guest, path, sizeof path), &st) == 0) {
        *sec = (unsigned long)st.st_mtim.tv_sec;
        *nsec = (unsigned long)st.st_mtim.tv_nsec;
    }
}

static void bn_dns_add_server(bn_dns_config *c, struct in_addr v4) {
    if (c->server_count >= BN_DNS_MAXSRV) return;
    struct sockaddr_in *s = &c->server[c->server_count++];
    memset(s, 0, sizeof *s);
    s->sin_family = AF_INET;
    s->sin_port = htons(53);
    s->sin_addr = v4;
}

// Longest-prefix-free parse of the guest's resolver configuration. Only the
// options that change how a lookup is performed are honoured.
static void bn_dns_parse_config(bn_dns_config *c, char *text) {
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        while (*line == ' ' || *line == '\t' || *line == '\r') line++;
        if (*line == '#' || *line == ';' || !*line) continue;

        char *arg = line;
        while (*arg && *arg != ' ' && *arg != '\t') arg++;
        int more = *arg != '\0';
        if (more) *arg++ = '\0';
        while (*arg == ' ' || *arg == '\t') arg++;

        if (strcmp(line, "nameserver") == 0 && more) {
            struct in_addr v4;
            if (inet_pton(AF_INET, arg, &v4) == 1)
                bn_dns_add_server(c, v4);
            // IPv6 nameservers are ignored: a working IPv4 resolver is
            // universally available on Android and is enough for the lookup.
        } else if (strcmp(line, "options") == 0 && more) {
            char *s2 = NULL;
            for (char *o = strtok_r(arg, " \t", &s2); o; o = strtok_r(NULL, " \t", &s2)) {
                if (!strncmp(o, "timeout:", 8)) {
                    // Per-attempt timeout. The single query budget enforced by
                    // bn_dns_deadline() is what actually bounds a lookup.
                    long v = strtol(o + 8, NULL, 10);
                    if (v > 0) c->timeout_ms = (v > 30 ? 30 : (int)v) * 1000;
                } else if (!strncmp(o, "attempts:", 9)) {
                    // Bounded at BN_DNS_MAXATTEMPTS, not at glibc's 5: every
                    // retry is multiplied by server_count and by the search
                    // list, which is how a single name used to cost minutes.
                    long v = strtol(o + 9, NULL, 10);
                    if (v > 0) c->attempts = v > BN_DNS_MAXATTEMPTS ? BN_DNS_MAXATTEMPTS : (int)v;
                } else if (!strncmp(o, "ndots:", 6)) {
                    long v = strtol(o + 6, NULL, 10);
                    if (v >= 0) c->ndots = v > 15 ? 15 : (int)v;
                }
            }
        } else if ((strcmp(line, "search") == 0 || strcmp(line, "domain") == 0) && more) {
            char *s2 = NULL;
            for (char *d = strtok_r(arg, " \t", &s2); d; d = strtok_r(NULL, " \t", &s2)) {
                if (c->search_count >= BN_DNS_MAXSEARCH) break;
                snprintf(c->search[c->search_count], sizeof c->search[0], "%s", d);
                c->search_count++;
            }
        }
    }
}

static void bn_dns_load(int force) {
    int version = bn_rootfs() ? (int)strlen(bn_rootfs()) : -1;
    unsigned long sec = 0, nsec = 0;
    bn_mtime_of("/etc/resolv.conf", &sec, &nsec);
    if (bn_dns.loaded && bn_dns.rootfs_version == version && !force &&
        sec == bn_dns.mtime && nsec == bn_dns.mtime_nsec)
        return;

    memset(&bn_dns, 0, sizeof bn_dns);
    bn_dns.loaded = 1;
    bn_dns.rootfs_version = version;
    bn_dns.mtime = sec;
    bn_dns.mtime_nsec = nsec;
    bn_dns.timeout_ms = 5000;
    bn_dns.attempts = 2;
    bn_dns.ndots = 1;

    char text[4096];
    if (bn_read_guest("/etc/resolv.conf", text, sizeof text) > 0)
        bn_dns_parse_config(&bn_dns, text);

    // The launcher may know better (it can see Android's per-network resolvers,
    // which are not in any file we can read from inside the guest).
    const char *env = bn_env("BIONILUX_DNS_SERVERS");
    if (env) {
        int had = 0;
        char *s2 = NULL;
        char copy[512];
        snprintf(copy, sizeof copy, "%s", env);
        for (char *t = strtok_r(copy, ", \t", &s2); t; t = strtok_r(NULL, ", \t", &s2)) {
            struct in_addr v4;
            if (inet_pton(AF_INET, t, &v4) == 1) {
                if (!had) { bn_dns.server_count = 0; had = 1; }
                bn_dns_add_server(&bn_dns, v4);
            }
        }
    }

    DBG("dns: servers=%d timeout=%dms attempts=%d search=%d\n", bn_dns.server_count,
        bn_dns.timeout_ms, bn_dns.attempts, bn_dns.search_count);
    for (int i = 0; i < bn_dns.server_count; i++) {
        char ip[INET_ADDRSTRLEN] = "?";
        inet_ntop(AF_INET, &bn_dns.server[i].sin_addr, ip, sizeof ip);
        DBG("dns: server[%d]=%s\n", i, ip);
    }
}

// Check the configuration every 64 lookups, without a stat on every lookup.
// Each thread owns its resolver snapshot, so refresh cannot race another query.
static void bn_dns_refresh(void) {
    if (bn_dns.check_countdown-- > 0) return;
    bn_dns.check_countdown = 64;
    bn_dns_load(0);
}

// ── wire format ────────────────────────────────────────────────────
static int bn_dns_build(unsigned char *buf, size_t cap, const char *name, uint16_t id, int qtype) {
    size_t n = 12;
    const char *p = name;
    if (cap < 17) return -1;

    buf[0] = (unsigned char)(id >> 8);
    buf[1] = (unsigned char)(id & 0xff);
    buf[2] = 0x01;  // recursion desired
    buf[3] = 0x00;
    buf[4] = 0x00; buf[5] = 0x01;
    memset(buf + 6, 0, 6);

    while (*p) {
        const char *dot = strchr(p, '.');
        size_t len = dot ? (size_t)(dot - p) : strlen(p);
        if (len == 0 || len > 63 || len + 6 > cap - n || n + len + 2 > 267) return -1;
        buf[n++] = (unsigned char)len;
        memcpy(buf + n, p, len);
        n += len;
        if (!dot) break;
        p = dot + 1;
    }
    buf[n++] = 0x00;
    buf[n++] = (unsigned char)(qtype >> 8);
    buf[n++] = (unsigned char)(qtype & 0xff);
    buf[n++] = 0x00; buf[n++] = 0x01;   // class IN
    return (int)n;
}

static int bn_dns_skip_name(const unsigned char *b, int len, int *off) {
    int o = *off;
    while (o < len) {
        unsigned char c = b[o];
        if (c == 0x00) { o++; break; }
        if ((c & 0xc0) == 0xc0) { o += 2; break; }
        o += 1 + (int)c;
    }
    if (o > len) return -1;
    *off = o;
    return 0;
}

// Parse a reply into addresses. Returns 0 when the reply is a well-formed
// answer to our query, -1 otherwise (including mismatched ids).
static int bn_dns_parse(const unsigned char *b, int len, uint16_t id, int qtype, bn_answer *out) {
    if (len < 12) return -1;
    if ((((unsigned)b[0] << 8) | b[1]) != id) return -1;
    if (!(b[2] & 0x80)) return -1;              // must be a response

    out->rcode = b[3] & 0x0f;
    unsigned qd = ((unsigned)b[4] << 8) | b[5];
    unsigned an = ((unsigned)b[6] << 8) | b[7];

    int off = 12;
    for (unsigned i = 0; i < qd; i++) {
        if (bn_dns_skip_name(b, len, &off) < 0 || off + 4 > len) return -1;
        off += 4;
    }
    for (unsigned i = 0; i < an; i++) {
        unsigned type, rdlen;
        if (bn_dns_skip_name(b, len, &off) < 0 || off + 10 > len) return -1;
        type = ((unsigned)b[off] << 8) | b[off + 1];
        rdlen = ((unsigned)b[off + 8] << 8) | b[off + 9];
        off += 10;
        if (off + (int)rdlen > len) return -1;
        if (type == 1 && rdlen == 4 && qtype == 1 && out->v4_count < BN_DNS_MAXV4)
            memcpy(&out->v4[out->v4_count++], b + off, 4);
        else if (type == 28 && rdlen == 16 && qtype == 28 && out->v6_count < BN_DNS_MAXV6)
            memcpy(&out->v6[out->v6_count++], b + off, 16);
        off += (int)rdlen;
    }
    return 0;
}

static uint16_t bn_dns_id(void) {
    uint16_t id;
    if (getrandom(&id, sizeof id, GRND_NONBLOCK) == sizeof id) return id;
    static _Thread_local uint16_t next = 0x1234;
    return (uint16_t)(next++ ^ (uint16_t)getpid());
}

// One UDP attempt against one server.
static int bn_dns_udp(const struct sockaddr_in *srv, const unsigned char *q, int qlen,
                      unsigned char *r, int rcap, int timeout_ms) {
    typedef int (*sock_fn)(int, int, int);
    typedef int (*conn_fn)(int, const struct sockaddr *, socklen_t);
    typedef ssize_t (*send_fn)(int, const void *, size_t, int);
    typedef ssize_t (*recv_fn)(int, void *, size_t, int);
    typedef int (*poll_fn)(struct pollfd *, nfds_t, int);
    typedef int (*close_fn)(int);
    static _Thread_local sock_fn rs; static _Thread_local conn_fn rc_; static _Thread_local send_fn rsnd; static _Thread_local recv_fn rrc;
    static _Thread_local poll_fn rpoll; static _Thread_local close_fn rcl; static int warned;
    REAL(rs, "socket"); REAL(rc_, "connect"); REAL(rsnd, "send"); REAL(rrc, "recv");
    REAL(rpoll, "poll"); REAL(rcl, "close");
    if (!rs || !rc_ || !rsnd || !rrc || !rpoll) {
        if (!warned++) DBG("dns: socket entry points unavailable\n");
        return -1;
    }

    int fd = rs(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    int rc = rc_(fd, (const struct sockaddr *)srv, sizeof *srv);
    if (rc == 0) rc = (int)(rsnd(fd, q, (size_t)qlen, 0) == (ssize_t)qlen ? 0 : -1);
    if (rc == 0) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        if (rpoll(&pfd, 1, timeout_ms) <= 0) rc = -1;
    }
    int got = -1;
    if (rc == 0) {
        got = (int)rrc(fd, r, (size_t)rcap, 0);
        if (got < 0) got = -1;
    }
    if (rcl) rcl(fd);
    return got;
}

static int64_t bn_dns_now(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int bn_dns_ready(int fd, short events, int64_t deadline) {
    for (;;) {
        int64_t left = deadline - bn_dns_now();
        if (left <= 0) { errno = ETIMEDOUT; return -1; }
        struct pollfd pfd = {.fd = fd, .events = events};
        int rc = poll(&pfd, 1, left > INT_MAX ? INT_MAX : (int)left);
        if (rc > 0) return 0;
        if (rc == 0) { errno = ETIMEDOUT; return -1; }
        if (errno != EINTR) return -1;
    }
}

static int bn_dns_transfer(int fd, void *buf, size_t size, int writing, int64_t deadline) {
    size_t done = 0;
    while (done < size) {
        if (bn_dns_ready(fd, writing ? POLLOUT : POLLIN, deadline) < 0) return -1;
        ssize_t n = writing ? send(fd, (char *)buf + done, size - done, MSG_NOSIGNAL)
                            : recv(fd, (char *)buf + done, size - done, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

// One deadline covers connect, partial writes, the length prefix and the body.
// A connected DNS peer must not hang a long-lived agent indefinitely.
static int bn_dns_tcp(const struct sockaddr_in *srv, const unsigned char *q, int qlen,
                      unsigned char *r, int rcap, int timeout_ms) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    int64_t deadline = bn_dns_now() + timeout_ms;
    int rc = connect(fd, (const struct sockaddr *)srv, sizeof *srv);
    if (rc < 0 && errno == EINPROGRESS) {
        rc = bn_dns_ready(fd, POLLOUT, deadline);
        if (rc == 0) {
            int error = 0;
            socklen_t len = sizeof error;
            rc = getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len);
            if (rc == 0 && error) { errno = error; rc = -1; }
        }
    }
    unsigned char head[2] = {(unsigned char)(qlen >> 8), (unsigned char)qlen};
    int got = -1;
    if (rc == 0 && bn_dns_transfer(fd, head, 2, 1, deadline) == 0 &&
        bn_dns_transfer(fd, (void *)q, (size_t)qlen, 1, deadline) == 0 &&
        bn_dns_transfer(fd, head, 2, 0, deadline) == 0) {
        int want = ((int)head[0] << 8) | head[1];
        if (want >= 12 && want <= rcap && bn_dns_transfer(fd, r, (size_t)want, 0, deadline) == 0)
            got = want;
    }
    int saved = errno;
    close(fd);
    errno = saved;
    return got;
}

// Returns 0 for a usable answer, -1 when no server produced one, and -2 when
// `deadline` (the shared budget of the whole getaddrinfo call) ran out first.
// Every individual wait is clamped to what is left of that budget, so neither
// resolv.conf's timeout/attempts nor the server count can stretch it.
static int bn_dns_query_one(const char *name, int qtype, bn_answer *out, int64_t deadline) {
    unsigned char q[512], r[4096];
    uint16_t id = bn_dns_id();
    int qlen = bn_dns_build(q, sizeof q, name, id, qtype);
    if (qlen < 0) return -1;

    out->v4_count = out->v6_count = 0;
    out->rcode = -1;

    int64_t left = 0;
    for (int pass = 0; pass < bn_dns.attempts; pass++) {
        for (int i = 0; i < bn_dns.server_count; i++) {
            left = deadline - bn_dns_now();
            if (left <= 0) return -2;
            int timeout = bn_dns.timeout_ms < left ? bn_dns.timeout_ms : (int)left;
            int got = bn_dns_udp(&bn_dns.server[i], q, qlen, r, sizeof r, timeout);
            if (got < 0) continue;
            // Truncation means the answer is incomplete: retry over TCP.
            if (got < 12) continue;
            if (r[2] & 0x02) {
                left = deadline - bn_dns_now();
                if (left <= 0) return -2;
                timeout = bn_dns.timeout_ms < left ? bn_dns.timeout_ms : (int)left;
                got = bn_dns_tcp(&bn_dns.server[i], q, qlen, r, sizeof r, timeout);
                if (got < 0) continue;
            }
            bn_answer parsed = {0};
            if (bn_dns_parse(r, got, id, qtype, &parsed) != 0) continue;
            *out = parsed;
            if (out->rcode != 0) {
                // A definite answer that the name does not exist: stop looking.
                if (out->rcode == 3) return 0;
                continue;
            }
            if (out->v4_count || out->v6_count) return 0;
            return 0;
        }
    }
    return -1;
}

// Apply the search list the way the resolver would: a name with at least
// ndots dots is tried as-is first, otherwise the search domains come first.
//
// Returns 0 for an answer, -1 when the name did not resolve, and -2 when the
// single shared budget `deadline` expired. The search list is where the cost
// used to multiply, so it shares one deadline with the queries themselves: the
// first thing checked before every candidate name is how much budget is left.
static int bn_dns_query(const char *name, int af, bn_answer *out, int64_t deadline) {
    int dots = 0;
    for (const char *p = name; *p; p++)
        if (*p == '.') dots++;

    char buf[512];
    size_t len = strlen(name);
    int absolute = len && name[len - 1] == '.';
    int as_is_first = absolute || dots >= bn_dns.ndots;
    int answered = 0;
    int qtype = af == AF_INET6 ? 28 : 1;
    if (as_is_first) {
        int rc = bn_dns_query_one(name, qtype, out, deadline);
        if (rc == 0) {
            answered = 1;
            if (out->v4_count || out->v6_count || absolute) return 0;
        } else if (rc == -2) {
            return -2;
        }
        if (absolute) return -1;
    }
    for (int i = 0; i < bn_dns.search_count; i++) {
        int n = snprintf(buf, sizeof buf, "%s.%s", name, bn_dns.search[i]);
        if (n < 0 || (size_t)n >= sizeof buf) continue;
        int rc = bn_dns_query_one(buf, qtype, out, deadline);
        if (rc == 0) {
            answered = 1;
            if (out->v4_count || out->v6_count) return 0;
        } else if (rc == -2) {
            return answered ? 0 : -2;
        }
    }
    if (!as_is_first && (bn_dns_now() >= deadline)) return answered ? 0 : -2;
    if (!as_is_first) {
        int rc = bn_dns_query_one(name, qtype, out, deadline);
        if (rc == 0) return 0;
        if (rc == -2) return answered ? 0 : -2;
    }
    return answered ? 0 : -1;
}

// ── the guest's own databases ──────────────────────────────────────
// Without this the guest would inherit the *host's* /etc/hosts, which is how
// `localhost` resolves even when the rootfs has no /etc/hosts at all.
static int bn_hosts_lookup(const char *name, int af, bn_answer *out) {
    char text[8192];
    if (bn_read_guest("/etc/hosts", text, sizeof text) <= 0) return -1;

    out->v4_count = out->v6_count = 0;
    out->rcode = 0;

    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        char *fields[32];
        int nf = 0;
        char *s2 = NULL;
        for (char *f = strtok_r(line, " \t\r", &s2); f && nf < 32; f = strtok_r(NULL, " \t\r", &s2))
            fields[nf++] = f;
        if (nf < 2) continue;

        int match = 0;
        for (int i = 1; i < nf; i++)
            if (strcasecmp(fields[i], name) == 0) match = 1;
        if (!match) continue;

        struct in_addr v4;
        struct in6_addr v6;
        if (inet_pton(AF_INET, fields[0], &v4) == 1) {
            if (af != AF_INET6 && out->v4_count < BN_DNS_MAXV4)
                out->v4[out->v4_count++] = v4;
        } else if (inet_pton(AF_INET6, fields[0], &v6) == 1) {
            if (af != AF_INET && out->v6_count < BN_DNS_MAXV6)
                out->v6[out->v6_count++] = v6;
        }
    }
    return (out->v4_count || out->v6_count) ? 0 : -1;
}

// A name that is already an address needs no lookup, and must not be treated as
// one: passing it to the wire format would waste a round trip and then fail.
static int bn_numeric(const char *node, int af, char *out, size_t cap) {
    struct in_addr v4;
    struct in6_addr v6;
    if (af != AF_INET6 && inet_pton(AF_INET, node, &v4) == 1) {
        snprintf(out, cap, "%s", node);
        return 1;
    }
    if (af != AF_INET && inet_pton(AF_INET6, node, &v6) == 1) {
        snprintf(out, cap, "%s", node);
        return 1;
    }
    return 0;
}

// ── public entry points ────────────────────────────────────────────
typedef int (*gai_fn)(const char *, const char *, const struct addrinfo *, struct addrinfo **);

static gai_fn bn_real_getaddrinfo(void) {
    static _Thread_local gai_fn real;
    REAL(real, "getaddrinfo");
    return real;
}

// Resolve `node` to numeric addresses the guest can agree on.
//
// Returns the number of addresses appended to `nums`; -1 means "this hook does
// not handle it", so the caller falls through to libc's own getaddrinfo; -2
// means the guest's resolver was consulted and produced no usable answer (which
// the callers report as EAI_AGAIN / TRY_AGAIN).
//
// The whole lookup — the search list and both address families for AF_UNSPEC —
// shares one CLOCK_MONOTONIC deadline. That is the only real bound on the cost;
// resolv.conf's timeout/attempts and the server list are multipliers on it.
static int bn_resolve_to_numeric(const char *node, int af, char nums[][INET6_ADDRSTRLEN], int max) {
    if (!bn_dns_enabled()) return -1;
    bn_dns_refresh();

    bn_answer ans;
    int have_hosts = (bn_hosts_lookup(node, af, &ans) == 0);

    if (!have_hosts) {
        // The guest's hosts file was already consulted. glibc's hidden NSS
        // lookups use the *host* configuration and are outside our budget; do
        // not fall back there when the guest has no nameservers.
        if (bn_dns.server_count == 0) return 0;

        int64_t deadline = bn_dns_now() + bn_dns_budget_ms();
        if (af == AF_UNSPEC) {
            bn_answer v4 = {0}, v6 = {0};
            int r4 = bn_dns_query(node, AF_INET, &v4, deadline);
            // No point starting the second family once the budget is spent.
            int r6 = bn_dns_now() < deadline ? bn_dns_query(node, AF_INET6, &v6, deadline) : -2;
            if (r4 != 0 && r6 != 0) return -2;
            ans = v4;
            ans.v6_count = v6.v6_count;
            memcpy(ans.v6, v6.v6, sizeof ans.v6);
        } else if (bn_dns_query(node, af, &ans, deadline) != 0) return -2;
    }

    int n = 0;
    for (int i = 0; i < ans.v4_count && n < max; i++)
        if (inet_ntop(AF_INET, &ans.v4[i], nums[n], INET6_ADDRSTRLEN)) n++;
    for (int i = 0; i < ans.v6_count && n < max; i++)
        if (inet_ntop(AF_INET6, &ans.v6[i], nums[n], INET6_ADDRSTRLEN)) n++;
    return n;
}

int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                struct addrinfo **res) {
    gai_fn real = bn_real_getaddrinfo();
    if (res) *res = NULL;
    if (!real) { errno = ENOSYS; return EAI_SYSTEM; }
    if (!node || !*node || !bn_dns_enabled()) return real(node, service, hints, res);
    if (hints && (hints->ai_flags & AI_NUMERICHOST)) return real(node, service, hints, res);

    int af = hints ? hints->ai_family : AF_UNSPEC;
    char num[INET6_ADDRSTRLEN];
    if (bn_numeric(node, af, num, sizeof num)) return real(node, service, hints, res);

    struct addrinfo numeric_hints = {0};
    if (hints) numeric_hints = *hints;
    numeric_hints.ai_flags |= AI_NUMERICHOST;
    int numeric_rc = real(node, service, &numeric_hints, res);
    if (numeric_rc != EAI_NONAME) return numeric_rc;
    if (af != AF_UNSPEC && af != AF_INET && af != AF_INET6) return EAI_FAMILY;
    char nums[BN_DNS_MAXV4 + BN_DNS_MAXV6][INET6_ADDRSTRLEN];
    int n = bn_resolve_to_numeric(node, af, nums, BN_DNS_MAXV4 + BN_DNS_MAXV6);
    if (n == -1) return real(node, service, hints, res);
    if (n == -2) return EAI_AGAIN;
    if (n == 0) return EAI_NONAME;

    // Hand each address to libc as a numeric node so service names, socket
    // types, protocols and ordering keep their normal meaning.
    struct addrinfo *head = NULL, *tail = NULL;
    for (int i = 0; i < n; i++) {
        struct addrinfo *one = NULL;
        if (real(nums[i], service, hints, &one) != 0 || !one) continue;
        if (hints && (hints->ai_flags & AI_CANONNAME)) {
            for (struct addrinfo *p = one; p; p = p->ai_next) {
                if (p->ai_canonname) {
                    free(p->ai_canonname);
                    p->ai_canonname = strdup(node);
                }
            }
        }
        if (!head) head = one;
        else tail->ai_next = one;
        for (tail = one; tail->ai_next; tail = tail->ai_next) {}
    }
    if (!head) return real(node, service, hints, res);
    DBG("dns: %s -> %d address(es) from guest configuration\n", node, n);
    *res = head;
    return 0;
}

typedef struct hostent *(*ghbn_fn)(const char *);

static struct hostent *bn_gethost_by_name(const char *name, int af, ghbn_fn real) {
    if (!name || !*name || !real || !bn_dns_enabled()) return real ? real(name) : NULL;

    char num[INET6_ADDRSTRLEN];
    if (bn_numeric(name, af, num, sizeof num)) return real(name);

    char nums[BN_DNS_MAXV4 + BN_DNS_MAXV6][INET6_ADDRSTRLEN];
    int n = bn_resolve_to_numeric(name, af, nums, BN_DNS_MAXV4 + BN_DNS_MAXV6);
    if (n == -1) return real(name);
    if (n <= 0) { h_errno = n == -2 ? TRY_AGAIN : HOST_NOT_FOUND; return NULL; }
    return real(nums[0]);
}

struct hostent *gethostbyname(const char *name) {
    static _Thread_local ghbn_fn real;
    REAL(real, "gethostbyname");
    return bn_gethost_by_name(name, AF_INET, real);
}

struct hostent *gethostbyname2(const char *name, int af) {
    typedef struct hostent *(*fn_t)(const char *, int);
    static _Thread_local fn_t real;
    REAL(real, "gethostbyname2");
    if (!real) { h_errno = NO_RECOVERY; return NULL; }
    char nums[BN_DNS_MAXV4 + BN_DNS_MAXV6][INET6_ADDRSTRLEN];
    char num[INET6_ADDRSTRLEN];
    if (!name || !*name || !bn_dns_enabled() || bn_numeric(name, af, num, sizeof num))
        return real(name, af);
    int n = bn_resolve_to_numeric(name, af, nums, BN_DNS_MAXV4 + BN_DNS_MAXV6);
    if (n == -1) return real(name, af);
    if (n <= 0) { h_errno = n == -2 ? TRY_AGAIN : HOST_NOT_FOUND; return NULL; }
    return real(nums[0], af);
}

typedef int (*ghbn_r_fn)(const char *, struct hostent *, char *, size_t, struct hostent **, int *);

static int bn_gethost_by_name_r(ghbn_r_fn real, const char *name, struct hostent *ret, char *buf,
                                size_t buflen, struct hostent **result, int *h_errnop, int af) {
    if (!real) return ENOSYS;
    if (!name || !*name || !bn_dns_enabled()) return real(name, ret, buf, buflen, result, h_errnop);

    char num[INET6_ADDRSTRLEN];
    if (bn_numeric(name, af, num, sizeof num)) return real(name, ret, buf, buflen, result, h_errnop);

    char nums[BN_DNS_MAXV4 + BN_DNS_MAXV6][INET6_ADDRSTRLEN];
    int n = bn_resolve_to_numeric(name, af, nums, BN_DNS_MAXV4 + BN_DNS_MAXV6);
    if (n == -1) return real(name, ret, buf, buflen, result, h_errnop);
    if (n <= 0) {
        *result = NULL; *h_errnop = n == -2 ? TRY_AGAIN : HOST_NOT_FOUND;
        return n == -2 ? EAGAIN : 0;
    }
    return real(nums[0], ret, buf, buflen, result, h_errnop);
}

int gethostbyname_r(const char *name, struct hostent *ret, char *buf, size_t buflen,
                    struct hostent **result, int *h_errnop) {
    static _Thread_local ghbn_r_fn real;
    REAL(real, "gethostbyname_r");
    return bn_gethost_by_name_r(real, name, ret, buf, buflen, result, h_errnop, AF_INET);
}

int gethostbyname2_r(const char *name, int af, struct hostent *ret, char *buf, size_t buflen,
                     struct hostent **result, int *h_errnop) {
    typedef int (*fn_t)(const char *, int, struct hostent *, char *, size_t,
                        struct hostent **, int *);
    static _Thread_local fn_t real;
    REAL(real, "gethostbyname2_r");
    if (!real) { *result = NULL; *h_errnop = NO_RECOVERY; return ENOSYS; }
    char nums[BN_DNS_MAXV4 + BN_DNS_MAXV6][INET6_ADDRSTRLEN];
    char num[INET6_ADDRSTRLEN];
    if (!name || !*name || !bn_dns_enabled() || bn_numeric(name, af, num, sizeof num))
        return real(name, af, ret, buf, buflen, result, h_errnop);
    int n = bn_resolve_to_numeric(name, af, nums, BN_DNS_MAXV4 + BN_DNS_MAXV6);
    if (n == -1) return real(name, af, ret, buf, buflen, result, h_errnop);
    if (n <= 0) {
        *result = NULL; *h_errnop = n == -2 ? TRY_AGAIN : HOST_NOT_FOUND;
        return n == -2 ? EAGAIN : 0;
    }
    return real(nums[0], af, ret, buf, buflen, result, h_errnop);
}

// ── guest process + identity databases ─────────────────────────────
// Two more places where libc uses paths internally, so LD_PRELOAD cannot see
// them, and both are load-bearing for APT/dpkg:
//
//   * system()/popen() run the *host's* /bin/sh. On Android that is a bionic
//     shell, which inherits LD_PRELOAD and dies with
//     `CANNOT LINK EXECUTABLE "sh": library "libc.so.6" not found`, and even
//     when it survives it is the wrong shell with the wrong paths.
//   * the `files` NSS database reads the *host's* /etc/passwd and /etc/group,
//     so the guest cannot see its own users (`No sandbox user '_apt'`, and
//     chown/id/su in package maintainer scripts go wrong).

#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <sys/wait.h>

// Spawn directly, without allocating or resolving symbols in a post-fork child.
static int bn_spawn_shell(const char *cmd, const posix_spawn_file_actions_t *actions,
                           const posix_spawnattr_t *attr, pid_t *pid) {
    const char *launcher = bn_env("BIONILUX_BINARY_PATH");
    const char *rootfs = bn_rootfs();
    spawn_fn spawn = spawn_plain();
    if (!launcher || !rootfs || !spawn) return ENOSYS;
    const char *argv[] = {launcher, "--rootfs", rootfs, "/bin/sh", "-c", cmd, NULL};
    char **env = strip_ld_preload(environ);
    if (!env) return ENOMEM;
    int rc = spawn(pid, launcher, actions, attr, (char *const *)argv, env);
    free(env);
    return rc;
}

static int bn_wait_shell(pid_t pid, int *status) {
    int rc;
    do { rc = waitpid(pid, status, 0); } while (rc < 0 && errno == EINTR);
    return rc;
}

static pthread_mutex_t bn_system_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned bn_system_users;
static struct sigaction bn_old_int, bn_old_quit;

struct bn_system_cleanup {
    pid_t pid;
    sigset_t oldmask;
};

static void bn_system_restore(void *arg) {
    struct bn_system_cleanup *state = arg;
    int saved = errno, cancel_state;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
    if (state->pid > 0) {
        kill(state->pid, SIGKILL);
        int status;
        (void)bn_wait_shell(state->pid, &status);
    }
    pthread_sigmask(SIG_SETMASK, &state->oldmask, NULL);
    pthread_mutex_lock(&bn_system_lock);
    if (--bn_system_users == 0) {
        sigaction(SIGINT, &bn_old_int, NULL);
        sigaction(SIGQUIT, &bn_old_quit, NULL);
    }
    pthread_mutex_unlock(&bn_system_lock);
    errno = saved;
    pthread_setcancelstate(cancel_state, NULL);
}

int system(const char *cmd) {
    static _Thread_local int (*real)(const char *);
    REAL(real, "system");
    if (!bn_rootfs() || !bn_env("BIONILUX_BINARY_PATH"))
        return real ? real(cmd) : -1;
    if (!cmd) return access("/bin/sh", X_OK) == 0;

    struct sigaction ignore = {.sa_handler = SIG_IGN};
    sigemptyset(&ignore.sa_mask);
    pthread_mutex_lock(&bn_system_lock);
    if (bn_system_users++ == 0) {
        sigaction(SIGINT, &ignore, &bn_old_int);
        sigaction(SIGQUIT, &ignore, &bn_old_quit);
    }
    sigset_t defaults;
    sigemptyset(&defaults);
    if (bn_old_int.sa_handler != SIG_IGN) sigaddset(&defaults, SIGINT);
    if (bn_old_quit.sa_handler != SIG_IGN) sigaddset(&defaults, SIGQUIT);
    pthread_mutex_unlock(&bn_system_lock);

    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGCHLD);
    struct bn_system_cleanup state = {.pid = -1};
    pthread_sigmask(SIG_BLOCK, &blocked, &state.oldmask);
    int status = -1, saved;
    pthread_cleanup_push(bn_system_restore, &state);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setsigmask(&attr, &state.oldmask);
    posix_spawnattr_setsigdefault(&attr, &defaults);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    pid_t pid;
    int rc = bn_spawn_shell(cmd, NULL, &attr, &pid);
    posix_spawnattr_destroy(&attr);
    if (rc == 0) {
        state.pid = pid;
        if (bn_wait_shell(pid, &status) < 0) status = -1;
        state.pid = -1;
    } else if (rc == EAGAIN || rc == ENOMEM) {
        errno = rc;
    } else {
        status = 127 << 8;
    }
    saved = errno;
    pthread_cleanup_pop(1);
    errno = saved;
    return status;
}

struct bn_popen {
    FILE *fp;
    pid_t pid;
    int writing;
    struct bn_popen *next;
};
static struct bn_popen *bn_popens;
static pthread_mutex_t bn_popen_lock = PTHREAD_MUTEX_INITIALIZER;

FILE *popen(const char *cmd, const char *mode) {
    static _Thread_local FILE *(*real)(const char *, const char *);
    REAL(real, "popen");
    if (!bn_rootfs() || !bn_env("BIONILUX_BINARY_PATH"))
        return real ? real(cmd, mode) : NULL;
    if (!mode || (mode[0] != 'r' && mode[0] != 'w') ||
        (mode[1] && (mode[1] != 'e' || mode[2]))) {
        errno = EINVAL; return NULL;
    }
    int for_read = mode[0] == 'r';
    struct bn_popen *entry = malloc(sizeof *entry);
    if (!entry) return NULL;
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) { free(entry); return NULL; }
    int parent = fds[for_read ? 0 : 1];
    int child = fds[for_read ? 1 : 0];
    int dest = for_read ? STDOUT_FILENO : STDIN_FILENO;
    FILE *fp = fdopen(parent, for_read ? "r" : "w");
    if (!fp) {
        int saved = errno;
        close(fds[0]); close(fds[1]); free(entry);
        errno = saved; return NULL;
    }
    pthread_mutex_lock(&bn_popen_lock);
    posix_spawn_file_actions_t actions;
    int rc = posix_spawn_file_actions_init(&actions);
    if (rc == 0) {
        rc = posix_spawn_file_actions_adddup2(&actions, child, dest);
        for (int i = 0; i < 2 && !rc; i++)
            if (fds[i] != dest) rc = posix_spawn_file_actions_addclose(&actions, fds[i]);
        // POSIX requires closing streams from earlier popen calls in this child.
        for (struct bn_popen *p = bn_popens; p && !rc; p = p->next)
            if (fileno(p->fp) != dest)
                rc = posix_spawn_file_actions_addclose(&actions, fileno(p->fp));
        if (!rc) rc = bn_spawn_shell(cmd, &actions, NULL, &entry->pid);
        posix_spawn_file_actions_destroy(&actions);
    }
    close(child);
    if (rc == 0) {
        if (mode[1] != 'e') fcntl(parent, F_SETFD, 0);
        entry->fp = fp;
        entry->writing = !for_read;
        entry->next = bn_popens;
        bn_popens = entry;
    }
    pthread_mutex_unlock(&bn_popen_lock);
    if (rc) { fclose(fp); free(entry); errno = rc; return NULL; }
    return fp;
}

int pclose(FILE *fp) {
    static _Thread_local int (*real)(FILE *);
    REAL(real, "pclose");
    pthread_mutex_lock(&bn_popen_lock);
    struct bn_popen *entry = bn_popens;
    while (entry && entry->fp != fp) entry = entry->next;
    pthread_mutex_unlock(&bn_popen_lock);
    if (!entry) return real ? real(fp) : -1;

    // A write-stream flush may block. Keep it registered so concurrent popen
    // children close this writer, but do not hold the global lock while flushing.
    int flushed = entry->writing ? fflush(fp) : 0;
    int saved = errno;
    pthread_mutex_lock(&bn_popen_lock);
    struct bn_popen **link = &bn_popens;
    while (*link && *link != entry) link = &(*link)->next;
    int closed = fclose(fp);
    if (closed != 0) saved = errno;
    if (*link) *link = entry->next;
    pthread_mutex_unlock(&bn_popen_lock);

    int status;
    int rc = bn_wait_shell(entry->pid, &status);
    free(entry);
    if (rc < 0) return -1;
    if (flushed != 0 || closed != 0) { errno = saved; return -1; }
    return status;
}

// Parse the guest's password and group databases. The file formats are the
// usual colon-separated ones; a line that does not look right is skipped
// rather than aborting the lookup.
static int bn_field(char **fields, int count, int index, char **out) {
    if (index < 0 || index >= count) return -1;
    *out = fields[index];
    return 0;
}

static int bn_split(char *line, char **fields, int max) {
    int n = 0;
    char *p = line;
    if (max <= 0) return 0;
    fields[n++] = p;
    for (; *p; p++) {
        if (*p != ':' && *p != '\n') continue;
        int stop = (*p == '\n');
        *p = '\0';
        if (stop) break;
        if (n < max) fields[n++] = p + 1;
    }
    return n;
}

typedef int (*pw_get_fn)(const char *, struct passwd *, char *, size_t, struct passwd **);
typedef int (*pw_uid_fn)(uid_t, struct passwd *, char *, size_t, struct passwd **);
typedef int (*gr_get_fn)(const char *, struct group *, char *, size_t, struct group **);
typedef int (*gr_gid_fn)(gid_t, struct group *, char *, size_t, struct group **);

static int bn_passwd_fill(char **f, int nf, struct passwd *pw, char *buf, size_t buflen,
                          struct passwd **result) {
    char *name, *passwd, *uid, *gid, *gecos, *dir, *shell;
    if (nf < 7) return -1;
    if (bn_field(f, nf, 0, &name) || bn_field(f, nf, 1, &passwd) || bn_field(f, nf, 2, &uid) ||
        bn_field(f, nf, 3, &gid) || bn_field(f, nf, 4, &gecos) || bn_field(f, nf, 5, &dir) ||
        bn_field(f, nf, 6, &shell))
        return -1;

    size_t need = strlen(name) + strlen(passwd) + strlen(gecos) + strlen(dir) + strlen(shell) + 5;
    if (need > buflen) return -2;
    char *w = buf;
    pw->pw_name = w; w = stpcpy(w, name) + 1;
    pw->pw_passwd = w; w = stpcpy(w, passwd) + 1;
    pw->pw_uid = (uid_t)strtoul(uid, NULL, 10);
    pw->pw_gid = (gid_t)strtoul(gid, NULL, 10);
    pw->pw_gecos = w; w = stpcpy(w, gecos) + 1;
    pw->pw_dir = w; w = stpcpy(w, dir) + 1;
    pw->pw_shell = w; stpcpy(w, shell);
    *result = pw;
    return 0;
}

static int bn_passwd_lookup(const char *name, uid_t uid, int by_uid, struct passwd *pw, char *buf,
                            size_t buflen, struct passwd **result) {
    char text[16384];
    *result = NULL;
    if (bn_read_guest("/etc/passwd", text, sizeof text) <= 0) return -1;

    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *fields[8];
        char copy[1024];
        snprintf(copy, sizeof copy, "%s", line);
        int nf = bn_split(copy, fields, 8);
        if (nf < 7) continue;
        int match = by_uid ? ((uid_t)strtoul(fields[2], NULL, 10) == uid)
                           : (strcmp(fields[0], name) == 0);
        if (!match) continue;
        int rc = bn_passwd_fill(fields, nf, pw, buf, buflen, result);
        if (rc == -1) continue;
        if (rc == -2) return -2;   // ERANGE
        return 0;
    }
    return -1;   // not found
}

static int bn_group_lookup(const char *name, gid_t gid, int by_gid, struct group *gr, char *buf,
                           size_t buflen, struct group **result) {
    char text[16384];
    *result = NULL;
    if (bn_read_guest("/etc/group", text, sizeof text) <= 0) return -1;

    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *fields[6];
        char copy[512];
        snprintf(copy, sizeof copy, "%s", line);
        int nf = bn_split(copy, fields, 6);
        if (nf < 4) continue;
        int match = by_gid ? ((gid_t)strtoul(fields[2], NULL, 10) == gid)
                           : (strcmp(fields[0], name) == 0);
        if (!match) continue;

        size_t members = *fields[3] ? 1 : 0;
        for (const char *p = fields[3]; *p; p++)
            if (*p == ',') members++;
        size_t strings = strlen(fields[0]) + strlen(fields[1]) + strlen(fields[3]) + 3;
        size_t padding = (_Alignof(char *) - (uintptr_t)buf % _Alignof(char *)) % _Alignof(char *);
        size_t pointers = (members + 1) * sizeof(char *);
        if (padding > buflen || pointers > buflen - padding ||
            strings > buflen - padding - pointers) return -2;
        gr->gr_mem = (char **)(buf + padding);
        char *w = buf + padding + pointers;
        gr->gr_name = w; w = stpcpy(w, fields[0]) + 1;
        gr->gr_passwd = w; w = stpcpy(w, fields[1]) + 1;
        gr->gr_gid = (gid_t)strtoul(fields[2], NULL, 10);
        strcpy(w, fields[3]);
        size_t count = 0;
        char *save_member = NULL;
        for (char *p = strtok_r(w, ",", &save_member); p;
             p = strtok_r(NULL, ",", &save_member)) gr->gr_mem[count++] = p;
        gr->gr_mem[count] = NULL;
        *result = gr;
        return 0;
    }
    return -1;
}

static int (*bn_real_getpwnam_r(void))(const char *, struct passwd *, char *, size_t,
                                       struct passwd **) {
    static _Thread_local pw_get_fn r;
    REAL(r, "getpwnam_r");
    return r;
}
static int (*bn_real_getpwuid_r(void))(uid_t, struct passwd *, char *, size_t, struct passwd **) {
    static _Thread_local pw_uid_fn r;
    REAL(r, "getpwuid_r");
    return r;
}
static int (*bn_real_getgrnam_r(void))(const char *, struct group *, char *, size_t,
                                       struct group **) {
    static _Thread_local gr_get_fn r;
    REAL(r, "getgrnam_r");
    return r;
}
static int (*bn_real_getgrgid_r(void))(gid_t, struct group *, char *, size_t, struct group **) {
    static _Thread_local gr_gid_fn r;
    REAL(r, "getgrgid_r");
    return r;
}

// glibc marks these parameters nonnull, but the defensive checks below are
// still worth keeping for callers that reach us through PLT interposition.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnonnull-compare"

int getpwnam_r(const char *name, struct passwd *pw, char *buf, size_t buflen,
               struct passwd **result) {
    if (result) *result = NULL;
    if (!name || !(bn_rootfs() != NULL)) {
        pw_get_fn real = bn_real_getpwnam_r();
        return real ? real(name, pw, buf, buflen, result) : -1;
    }
    int rc = bn_passwd_lookup(name, 0, 0, pw, buf, buflen, result);
    if (rc == 0) return 0;
    if (rc == -2) return ERANGE;
    pw_get_fn real = bn_real_getpwnam_r();
    return real ? real(name, pw, buf, buflen, result) : -1;
}

int getpwuid_r(uid_t uid, struct passwd *pw, char *buf, size_t buflen, struct passwd **result) {
    if (result) *result = NULL;
    if (!(bn_rootfs() != NULL)) {
        pw_uid_fn real = bn_real_getpwuid_r();
        return real ? real(uid, pw, buf, buflen, result) : -1;
    }
    int rc = bn_passwd_lookup(NULL, uid, 1, pw, buf, buflen, result);
    if (rc == 0) return 0;
    if (rc == -2) return ERANGE;
    pw_uid_fn real = bn_real_getpwuid_r();
    return real ? real(uid, pw, buf, buflen, result) : -1;
}

int getgrnam_r(const char *name, struct group *gr, char *buf, size_t buflen,
               struct group **result) {
    if (result) *result = NULL;
    if (!name || !(bn_rootfs() != NULL)) {
        gr_get_fn real = bn_real_getgrnam_r();
        return real ? real(name, gr, buf, buflen, result) : -1;
    }
    int rc = bn_group_lookup(name, 0, 0, gr, buf, buflen, result);
    if (rc == 0) return 0;
    if (rc == -2) return ERANGE;
    gr_get_fn real = bn_real_getgrnam_r();
    return real ? real(name, gr, buf, buflen, result) : -1;
}

int getgrgid_r(gid_t gid, struct group *gr, char *buf, size_t buflen, struct group **result) {
    if (result) *result = NULL;
    if (!(bn_rootfs() != NULL)) {
        gr_gid_fn real = bn_real_getgrgid_r();
        return real ? real(gid, gr, buf, buflen, result) : -1;
    }
    int rc = bn_group_lookup(NULL, gid, 1, gr, buf, buflen, result);
    if (rc == 0) return 0;
    if (rc == -2) return ERANGE;
    gr_gid_fn real = bn_real_getgrgid_r();
    return real ? real(gid, gr, buf, buflen, result) : -1;
}

// The non-reentrant forms share one static buffer, exactly as libc does.
static struct passwd bn_pw_static;
static char bn_pw_buf[4096];
static struct group bn_gr_static;
static char bn_gr_buf[4096];

struct passwd *getpwnam(const char *name) {
    static _Thread_local struct passwd *(*real)(const char *);
    REAL(real, "getpwnam");
    if (!(bn_rootfs() != NULL)) return real ? real(name) : NULL;
    struct passwd *out = NULL;
    return getpwnam_r(name, &bn_pw_static, bn_pw_buf, sizeof bn_pw_buf, &out) == 0 ? out
                                                                                  : (real ? real(name) : NULL);
}

struct passwd *getpwuid(uid_t uid) {
    static _Thread_local struct passwd *(*real)(uid_t);
    REAL(real, "getpwuid");
    if (!(bn_rootfs() != NULL)) return real ? real(uid) : NULL;
    struct passwd *out = NULL;
    return getpwuid_r(uid, &bn_pw_static, bn_pw_buf, sizeof bn_pw_buf, &out) == 0 ? out
                                                                                  : (real ? real(uid) : NULL);
}

struct group *getgrnam(const char *name) {
    static _Thread_local struct group *(*real)(const char *);
    REAL(real, "getgrnam");
    if (!(bn_rootfs() != NULL)) return real ? real(name) : NULL;
    struct group *out = NULL;
    return getgrnam_r(name, &bn_gr_static, bn_gr_buf, sizeof bn_gr_buf, &out) == 0 ? out
                                                                                   : (real ? real(name) : NULL);
}

struct group *getgrgid(gid_t gid) {
    static _Thread_local struct group *(*real)(gid_t);
    REAL(real, "getgrgid");
    if (!(bn_rootfs() != NULL)) return real ? real(gid) : NULL;
    struct group *out = NULL;
    return getgrgid_r(gid, &bn_gr_static, bn_gr_buf, sizeof bn_gr_buf, &out) == 0 ? out
                                                                                  : (real ? real(gid) : NULL);
}

#pragma GCC diagnostic pop

// ── SIGSYS guard ───────────────────────────────────────────────────
// The loader entry stub installs a process-wide SIGSYS handler before the
// dynamic loader executes its first instruction, so a syscall that Android's
// seccomp policy answers with SECCOMP_RET_TRAP becomes -ENOSYS instead of a
// fatal signal. Two guest actions defeat that, and both are reachable from
// ordinary programs:
//
//   * putting SIGSYS in the blocked set. A synchronous signal that is blocked
//     kills the thread; the handler is never entered (observed: exit 159).
//   * installing another SIGSYS disposition. The stub's handler is replaced,
//     so nothing fills in -ENOSYS and the process dies again.
//
// The guard keeps the runtime handler installed and makes the guest believe
// its own calls took effect. SIGSYS is silently dropped from every blocked
// set, and sigaction()/signal() calls for SIGSYS are recorded but not
// installed; the recorded action is what the guest sees as its own, so oldact
// stays POSIX-correct. A delivery the runtime does not own -- si_code other
// than SYS_SECCOMP, or a tag from a seccomp filter the guest installed itself
// in si_errno -- is chained to the guest's last handler.
//
// Arming is deliberately conditional. The stub publishes its handler address
// in BIONILUX_SIGSYS_STUB (a fixed-width hexadecimal placeholder the launcher
// can seed, so the stub can overwrite it in place), and the probe below
// compares it with what sigaction(SIGSYS, NULL, &old) reports. When the
// variable is absent or still zero -- a preload run outside the stub, or a
// launcher that does not seed it -- a handler that is already installed before
// this library is initialized is treated as the upstream handler instead. In
// this runtime that can only be the entry stub, because the stub runs before
// the dynamic loader and every other object's constructors run after this one.
// Without either signal, the hooks below forward unchanged, so processes that
// never see the stub keep exactly their previous behavior.

// si_code for a syscall stopped by a seccomp filter that returned
// SECCOMP_RET_TRAP. The kernel defines it as SYS_SECCOMP; libc headers expose
// it as an enumerator, so name it here instead of relying on the header.
#define BN_SIGSYS_CODE_SECCOMP 1
// The stub's published handler address. Written in place by the stub, read
// once while this library initializes.
#define BN_SIGSYS_STUB_MARKER "BIONILUX_SIGSYS_STUB"

struct bn_sigsys_action {
    unsigned seq;
    struct sigaction act;
};

static pthread_mutex_t bn_sigsys_lock = PTHREAD_MUTEX_INITIALIZER;
static struct bn_sigsys_action bn_sigsys_guest = {0, {.sa_handler = SIG_DFL}};
static struct sigaction bn_sigsys_upstream;
static struct sigaction bn_sigsys_installed;
static int bn_sigsys_armed;
static int bn_sigsys_busy;
static int (*bn_sigsys_do_sigaction)(int, const struct sigaction *, struct sigaction *);
static int (*bn_sigsys_do_sigmask)(int, const sigset_t *, sigset_t *);

static int bn_sigsys_on(void) {
    return __atomic_load_n(&bn_sigsys_armed, __ATOMIC_ACQUIRE);
}

// Read the guest-visible SIGSYS action. Writers publish through a sequence
// counter because the signal handler cannot take the writer's lock.
static void bn_sigsys_guest_read(struct sigaction *out) {
    for (int attempt = 0; attempt < 64; attempt++) {
        unsigned seq = __atomic_load_n(&bn_sigsys_guest.seq, __ATOMIC_ACQUIRE);
        if (seq & 1u) continue;
        *out = bn_sigsys_guest.act;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&bn_sigsys_guest.seq, __ATOMIC_RELAXED) == seq) return;
    }
    // A concurrent writer kept the copy torn; reporting the default action is
    // the only safe answer.
    memset(out, 0, sizeof *out);
}

// Caller holds bn_sigsys_lock.
static void bn_sigsys_guest_write(const struct sigaction *act) {
    __atomic_fetch_add(&bn_sigsys_guest.seq, 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    bn_sigsys_guest.act = *act;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_fetch_add(&bn_sigsys_guest.seq, 1, __ATOMIC_RELAXED);
}

// Reproduce the kernel's handling of an uncaught synchronous SIGSYS: the
// disposition is reset to the default and the signal is raised again, which
// terminates the process the way the runtime would have without the guard.
static void bn_sigsys_default(int sig) {
    struct sigaction dfl;
    memset(&dfl, 0, sizeof dfl);
    dfl.sa_handler = SIG_DFL;
    if (bn_sigsys_do_sigaction) bn_sigsys_do_sigaction(sig, &dfl, NULL);
    raise(sig);
}

static int bn_sigsys_ours(const siginfo_t *si) {
    return si && si->si_code == BN_SIGSYS_CODE_SECCOMP && si->si_errno == 0;
}

// Delay the guest's mask for the duration of its handler, the way the kernel
// would have applied act->sa_mask. Signal-mask syscalls are async-signal-safe.
static void bn_sigsys_call_guest(const struct sigaction *guest, int sig,
                                 siginfo_t *si, void *uc) {
    sigset_t saved;
    int masked = bn_sigsys_do_sigmask &&
                 bn_sigsys_do_sigmask(SIG_BLOCK, &guest->sa_mask, &saved) == 0;
    if (guest->sa_flags & SA_SIGINFO) guest->sa_sigaction(sig, si, uc);
    else guest->sa_handler(sig);
    if (masked) bn_sigsys_do_sigmask(SIG_SETMASK, &saved, NULL);
}

static void bn_sigsys_handler(int sig, siginfo_t *si, void *uc) {
    if (bn_sigsys_ours(si)) {
        // The runtime owns this one: hand it to the entry stub's handler,
        // which fills in the syscall result and returns.
        const struct sigaction *up = &bn_sigsys_upstream;
        if (up->sa_handler != SIG_DFL && up->sa_handler != SIG_IGN) {
            if (up->sa_flags & SA_SIGINFO) up->sa_sigaction(sig, si, uc);
            else up->sa_handler(sig);
            return;
        }
    }
    struct sigaction guest;
    bn_sigsys_guest_read(&guest);
    if (guest.sa_handler == SIG_DFL) { bn_sigsys_default(sig); return; }
    if (guest.sa_handler == SIG_IGN) {
        // The kernel forces the default action for a signal it generated
        // itself, and ignores only signals another process sent.
        if (si && si->si_code > 0) { bn_sigsys_default(sig); return; }
        return;
    }
    bn_sigsys_call_guest(&guest, sig, si, uc);
}

static int bn_sigsys_install(void) {
    struct sigaction act;
    memset(&act, 0, sizeof act);
    act.sa_sigaction = bn_sigsys_handler;
    act.sa_flags = SA_SIGINFO;
    sigemptyset(&act.sa_mask);
    bn_sigsys_installed = act;
    if (bn_sigsys_do_sigaction(SIGSYS, &act, NULL) != 0) {
        DBG("SIGSYS: cannot install the guard handler: %s\n", strerror(errno));
        return -1;
    }
    __atomic_store_n(&bn_sigsys_armed, 1, __ATOMIC_RELEASE);
    return 0;
}

// Record the guest's requested action and keep the runtime handler installed.
// Returns 0 and fills oldact with the guest-visible previous action.
static int bn_sigsys_set_action(const struct sigaction *act,
                                struct sigaction *oldact) {
    // Recording an action must not disturb what the guest sees in errno;
    // dlsym(), the mutex and the bookkeeping below can all change it.
    int saved = errno;
    if (!act) { // query only
        if (oldact) bn_sigsys_guest_read(oldact);
        errno = saved;
        return 0;
    }
    if (act->sa_handler != SIG_DFL && act->sa_handler != SIG_IGN &&
        (act->sa_flags & (SA_RESETHAND | SA_NODEFER))) {
        // The kernel would reset the disposition (or leave the signal blocked)
        // after the first delivery; those semantics cannot be emulated while a
        // chain handler stays installed, so refuse instead of silently
        // changing behavior.
        DBG("SIGSYS: refusing SA_RESETHAND/SA_NODEFER for %p\n",
            (void *)act->sa_handler);
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&bn_sigsys_lock);
    struct sigaction previous;
    bn_sigsys_guest_read(&previous);
    // A guest that bypassed these hooks (raw rt_sigaction) may have replaced
    // the runtime handler; put it back before recording the new action.
    struct sigaction current;
    if (bn_sigsys_do_sigaction(SIGSYS, NULL, &current) == 0 &&
        current.sa_sigaction != bn_sigsys_handler)
        bn_sigsys_do_sigaction(SIGSYS, &bn_sigsys_installed, NULL);
    bn_sigsys_guest_write(act);
    pthread_mutex_unlock(&bn_sigsys_lock);
    if (oldact) *oldact = previous;
    errno = saved;
    return 0;
}

// Drop SIGSYS from a set the guest is about to install as its blocked set.
static int bn_sigsys_mask(int how, const sigset_t *set, sigset_t *oldset) {
    if (!set || (how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK))
        return bn_sigsys_do_sigmask(how, set, oldset);
    int saved = errno;
    sigset_t filtered = *set;
    int member = sigismember(set, SIGSYS) == 1;
    if (how == SIG_UNBLOCK) {
        // SIGSYS must end up unblocked even if the caller did not name it.
        if (!member) sigaddset(&filtered, SIGSYS);
    } else if (member) {
        sigdelset(&filtered, SIGSYS);
    }
    int rc = bn_sigsys_do_sigmask(how, &filtered, oldset);
    if (rc == 0) errno = saved;
    return rc;
}

static int bn_sigsys_init(void) {
    if (bn_sigsys_busy || bn_sigsys_on()) return bn_sigsys_on();
    bn_sigsys_busy = 1;
    int armed = 0;
    // Documented escape hatch: BIONILUX_SIGSYS_GUARD=0 keeps the guard out of
    // the process so a single runtime can be compared against the unguarded
    // behavior without rebuilding the library.
    const char *disabled = getenv("BIONILUX_SIGSYS_GUARD");
    if (disabled && !strcmp(disabled, "0")) {
        DBG("SIGSYS: guard disabled by BIONILUX_SIGSYS_GUARD=0\n");
        bn_sigsys_busy = 0;
        return 0;
    }
    REAL(bn_sigsys_do_sigaction, "sigaction");
    REAL(bn_sigsys_do_sigmask, "pthread_sigmask");
    if (!bn_sigsys_do_sigaction || !bn_sigsys_do_sigmask) goto out;

    struct sigaction old;
    memset(&old, 0, sizeof old);
    if (bn_sigsys_do_sigaction(SIGSYS, NULL, &old) != 0) goto out;
    // Nothing armed the signal before this library initialized; there is no
    // runtime handler to preserve and the guard must stay out of the way.
    if (old.sa_handler == SIG_DFL || old.sa_handler == SIG_IGN) goto out;

    // Preferred evidence: the stub's own published handler address.
    const char *marker = getenv(BN_SIGSYS_STUB_MARKER);
    unsigned long published = 0;
    if (marker && *marker) published = strtoul(marker, NULL, 16);
    if (published && (void *)published != (void *)old.sa_sigaction) {
        DBG("SIGSYS: stub marker %p does not match the installed handler %p; "
            "leaving SIGSYS alone\n", (void *)published, (void *)old.sa_sigaction);
        goto out;
    }
    if (!published)
        DBG("SIGSYS: no stub marker; treating the pre-init handler %p as the "
            "entry stub\n", (void *)old.sa_sigaction);
    bn_sigsys_upstream = old;
    if (bn_sigsys_install() == 0) {
        armed = 1;
        DBG("SIGSYS: guard armed, upstream=%p%s\n", (void *)old.sa_sigaction,
            published ? " (marker)" : "");
    }
out:
    bn_sigsys_busy = 0;
    return armed;
}

int sigaction(int sig, const struct sigaction *act, struct sigaction *oldact) {
    typedef int (*fn_t)(int, const struct sigaction *, struct sigaction *);
    static _Thread_local fn_t real; REAL(real, "sigaction");
    if (!real) { errno = ENOSYS; return -1; }
    if (sig != SIGSYS || !bn_sigsys_on()) return real(sig, act, oldact);
    return bn_sigsys_set_action(act, oldact);
}

sighandler_t signal(int sig, sighandler_t handler) {
    typedef sighandler_t (*fn_t)(int, sighandler_t);
    static _Thread_local fn_t real; REAL(real, "signal");
    if (!real) { errno = ENOSYS; return SIG_ERR; }
    if (sig != SIGSYS || !bn_sigsys_on()) return real(sig, handler);
    struct sigaction act;
    memset(&act, 0, sizeof act);
    act.sa_handler = handler;
    act.sa_flags = SA_RESTART;
    sigemptyset(&act.sa_mask);
    struct sigaction old;
    if (bn_sigsys_set_action(&act, &old) != 0) return SIG_ERR;
    return old.sa_handler;
}

int sigprocmask(int how, const sigset_t *set, sigset_t *oldset) {
    typedef int (*fn_t)(int, const sigset_t *, sigset_t *);
    static _Thread_local fn_t real; REAL(real, "sigprocmask");
    if (!real) { errno = ENOSYS; return -1; }
    if (!bn_sigsys_on()) return real(how, set, oldset);
    return bn_sigsys_mask(how, set, oldset);
}

int pthread_sigmask(int how, const sigset_t *set, sigset_t *oldset) {
    typedef int (*fn_t)(int, const sigset_t *, sigset_t *);
    static _Thread_local fn_t real; REAL(real, "pthread_sigmask");
    if (!real) return ENOSYS;
    if (!bn_sigsys_on()) return real(how, set, oldset);
    return bn_sigsys_mask(how, set, oldset);
}

// glibc exports __libc_sigaction as an internal alias; a caller that reaches
// the symbol must get the same guarded behavior.
int __libc_sigaction(int sig, const struct sigaction *act,
                     struct sigaction *oldact) {
    return sigaction(sig, act, oldact);
}

// glibc does not export rt_sigaction()/rt_sigprocmask(); the kernel entry
// points are the syscalls. A guest that links its own provider of those names
// would otherwise reach the kernel without passing this guard, so translate
// the kernel ABI here and forward. The layouts below are the kernel's, not
// glibc's: handler, flags, restorer, one 64-bit mask word.
struct bn_kernel_sigaction {
    union {
        void (*handler)(int);
        void (*action)(int, siginfo_t *, void *);
    } handler;
    unsigned long flags;
    void (*restorer)(void);
    unsigned long mask;
};

#define BN_SIGSYS_BIT (1UL << (SIGSYS - 1))

static int bn_sigsys_raw_syscall(long nr, long a1, long a2, long a3, long a4) {
    return (int)syscall(nr, a1, a2, a3, a4);
}

static void bn_sigsys_from_kernel(const struct bn_kernel_sigaction *k,
                                  struct sigaction *out) {
    memset(out, 0, sizeof *out);
    out->sa_handler = k->handler.handler;
    if (k->flags & SA_SIGINFO) out->sa_sigaction = k->handler.action;
    out->sa_flags = (int)k->flags;
    memcpy(&out->sa_mask, &k->mask, sizeof k->mask);
}

static void bn_sigsys_to_kernel(const struct sigaction *act,
                                struct bn_kernel_sigaction *k) {
    memset(k, 0, sizeof *k);
    k->handler.handler = act->sa_handler;
    if (act->sa_flags & SA_SIGINFO) k->handler.action = act->sa_sigaction;
    k->flags = (unsigned long)act->sa_flags;
    memcpy(&k->mask, &act->sa_mask, sizeof k->mask);
}

int rt_sigaction(int sig, const struct bn_kernel_sigaction *act,
                 struct bn_kernel_sigaction *oldact, size_t sigsetsize) {
    // Anything that is not the guarded signal, or a mask the kernel would
    // reject, is forwarded byte for byte.
    if (!bn_sigsys_on() || sig != SIGSYS || sigsetsize != sizeof(unsigned long))
        return bn_sigsys_raw_syscall(SYS_rt_sigaction, sig, (long)(uintptr_t)act,
                                     (long)(uintptr_t)oldact, (long)sigsetsize);
    int saved = errno;
    struct sigaction local, previous;
    if (act) bn_sigsys_from_kernel(act, &local);
    memset(&previous, 0, sizeof previous);
    if (bn_sigsys_set_action(act ? &local : NULL, &previous) != 0) return -1;
    if (oldact) bn_sigsys_to_kernel(&previous, oldact);
    errno = saved;
    return 0;
}

int rt_sigprocmask(int how, const void *set, void *oldset, size_t sigsetsize) {
    if (!bn_sigsys_on() || !set || sigsetsize != sizeof(unsigned long) ||
        (how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK))
        return bn_sigsys_raw_syscall(SYS_rt_sigprocmask, how,
                                     (long)(uintptr_t)set,
                                     (long)(uintptr_t)oldset, (long)sigsetsize);
    int saved = errno;
    unsigned long filtered;
    memcpy(&filtered, set, sizeof filtered);
    if (how == SIG_UNBLOCK) filtered |= BN_SIGSYS_BIT;
    else filtered &= ~BN_SIGSYS_BIT;
    int rc = bn_sigsys_raw_syscall(SYS_rt_sigprocmask, how,
                                   (long)(uintptr_t)&filtered,
                                   (long)(uintptr_t)oldset, (long)sigsetsize);
    if (rc == 0) errno = saved;
    return rc;
}

#include "compat_syscall.inc.c"
#include "compat_python.inc.c"
#include "compat_glob.inc.c"

// Install the guard during this library's initialization. The priority makes
// it the first initializer in this object, so nothing else here can observe an
// unguarded SIGSYS. The entry stub installed its handler even earlier, which
// is what the probe compares against; the order between preload objects is the
// loader's to choose, but every constructor runs after the stub.
__attribute__((constructor(101))) static void bn_sigsys_init_early(void) {
    (void)bn_sigsys_init();
}

__attribute__((constructor)) static void on_init(void) {
    for (size_t i = 0; i < sizeof bn_context / sizeof bn_context[0]; i++) {
        size_t len = strlen(bn_context[i].key);
        char name[64];
        memcpy(name, bn_context[i].key, len - 1); name[len - 1] = '\0';
        const char *value = getenv(name);
        if (!value) continue;
        size_t size = len + strlen(value) + 1;
        bn_context[i].entry = malloc(size);
        if (bn_context[i].entry) snprintf(bn_context[i].entry, size, "%s%s", bn_context[i].key, value);
    }
    (void)bionilux_debug();
    (void)bn_rootfs();
    (void)bn_fake_root();
    (void)bn_lenient();
    (void)bn_dns_enabled();
    (void)bn_under_host_paths("/");
    bn_restore_exec_environment();
    DBG("Injection successful! rootfs=%s\n",
        bn_rootfs() ? bn_rootfs() : "(none)");
}
