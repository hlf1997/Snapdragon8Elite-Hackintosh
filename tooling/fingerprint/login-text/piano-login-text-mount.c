/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* piano-login-text-mount.c — Mount read-only bindfs union overlays for
 * loginwindow.bundle and loginwindow.app Resources so localized login/lock
 * captions can be customized without modifying the sealed system snapshot.
 * Requires com.apple.private.bindfs-allow.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define KILL_SWITCH "/private/var/db/piano-userland/login-text/off"
#define ALLOWED_FILE "loginwindow.loctable"

struct Overlay {
    const char *leaf;
    const char *src;
    const char *dst;
};

static const struct Overlay kOverlays[] = {
    {
        "plugin",
        "/private/var/piano/login-text/plugin",
        "/System/Library/CoreServices/SecurityAgentPlugins/loginwindow.bundle/Contents/Resources",
    },
    {
        "app",
        "/private/var/piano/login-text/app",
        "/System/Library/CoreServices/loginwindow.app/Contents/Resources",
    },
};

static bool stat_root_dir_safe(const struct stat *st) {
    return S_ISDIR(st->st_mode) && st->st_uid == 0 && (st->st_mode & 0022) == 0;
}

static bool stat_root_file_safe(const struct stat *st) {
    return S_ISREG(st->st_mode) && st->st_uid == 0 && (st->st_mode & 0022) == 0 &&
           st->st_nlink == 1 && st->st_size > 0;
}

/* Walk an absolute path component-by-component with O_NOFOLLOW so symlinks and
 * non-root/group-writable directories anywhere in the chain are rejected.
 * Returns an open O_DIRECTORY fd for the final component, or -1 on error
 * (setting errno; ENOENT if a component does not exist). */
static int open_safe_dir_chain(const char *const *components, size_t count) {
    int cur = open("/", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (cur < 0) return -1;
    struct stat st;
    if (fstat(cur, &st) != 0 || !stat_root_dir_safe(&st)) {
        close(cur);
        errno = EACCES;
        return -1;
    }
    for (size_t i = 0; i < count; ++i) {
        int next = openat(cur, components[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(cur);
        if (next < 0) return -1;
        if (fstat(next, &st) != 0 || !stat_root_dir_safe(&st)) {
            close(next);
            errno = EACCES;
            return -1;
        }
        cur = next;
    }
    return cur;
}

static bool validate_source_dir(const struct Overlay *o) {
    const char *chain[] = { "private", "var", "piano", "login-text", o->leaf };
    int dirfd = open_safe_dir_chain(chain, sizeof(chain) / sizeof(chain[0]));
    if (dirfd < 0) {
        if (errno == ENOENT) {
            fprintf(stderr, "piano-login-text-mount: missing %s (skipping)\n", o->src);
        } else {
            fprintf(stderr, "piano-login-text-mount: unsafe source dir chain %s: %s\n",
                    o->src, strerror(errno));
        }
        return false;
    }

    int dupfd = dup(dirfd);
    if (dupfd < 0) {
        close(dirfd);
        return false;
    }
    DIR *dir = fdopendir(dupfd);
    if (!dir) {
        close(dupfd);
        close(dirfd);
        return false;
    }

    bool saw_allowed = false;
    bool ok = true;
    errno = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (strcmp(ent->d_name, ALLOWED_FILE) == 0) {
            saw_allowed = true;
            continue;
        }
        fprintf(stderr, "piano-login-text-mount: refusing unexpected entry %s/%s\n",
                o->src, ent->d_name);
        ok = false;
        break;
    }
    if (ok && errno != 0) ok = false;
    closedir(dir);

    if (ok && !saw_allowed) {
        fprintf(stderr, "piano-login-text-mount: missing %s/%s (skipping)\n",
                o->src, ALLOWED_FILE);
        ok = false;
    }
    if (ok) {
        int ffd = openat(dirfd, ALLOWED_FILE, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st;
        if (ffd < 0 || fstat(ffd, &st) != 0 || !stat_root_file_safe(&st)) {
            fprintf(stderr, "piano-login-text-mount: unsafe %s/%s\n", o->src, ALLOWED_FILE);
            ok = false;
        }
        if (ffd >= 0) close(ffd);
    }
    close(dirfd);
    return ok;
}

static int mount_one(const struct Overlay *o) {
    if (!validate_source_dir(o)) return 0;

    struct stat dst_st;
    if (lstat(o->dst, &dst_st) != 0 || !stat_root_dir_safe(&dst_st)) {
        fprintf(stderr, "piano-login-text-mount: unsafe mount target %s\n", o->dst);
        return 1;
    }

    struct statfs fs;
    if (statfs(o->dst, &fs) == 0 &&
        strcmp(fs.f_mntonname, o->dst) == 0 &&
        strcmp(fs.f_fstypename, "bindfs") == 0) {
        printf("piano-login-text-mount: already mounted %s\n", o->dst);
        return 0;
    }
    if (mount("bindfs", o->dst, MNT_RDONLY | MNT_UNION, (void *)o->src) != 0) {
        fprintf(stderr, "piano-login-text-mount: mount bindfs %s -> %s failed: %s (errno=%d)\n",
                o->src, o->dst, strerror(errno), errno);
        return 1;
    }
    printf("piano-login-text-mount: mounted %s -> %s\n", o->src, o->dst);
    return 0;
}

int main(void) {
    struct stat st;
    if (geteuid() != 0) {
        fprintf(stderr, "piano-login-text-mount: root required\n");
        return 1;
    }
    if (lstat(KILL_SWITCH, &st) == 0) {
        puts("piano-login-text-mount: disabled by kill switch");
        return 0;
    }
    int rc = 0;
    for (size_t i = 0; i < sizeof(kOverlays) / sizeof(kOverlays[0]); ++i) {
        rc |= mount_one(&kOverlays[i]);
    }
    return rc;
}
