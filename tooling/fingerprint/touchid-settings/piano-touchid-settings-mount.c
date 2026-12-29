/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* piano-touchid-settings-mount.c — Mount read-only bindfs union overlays for
 * Touch ID & Password.appex so Xiaomi Pad 8 Pro fingerprint settings integrate
 * natively into System Settings' "Touch ID & Password" pane without modifying
 * the sealed system volume. Requires com.apple.private.bindfs-allow.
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

#define KILL_SWITCH "/private/var/db/piano-userland/touchid-settings/off"
#define SRC_CONTENTS "/private/var/piano/fingerprint/touchid-settings/Contents"
#define SRC_MACOS "/private/var/piano/fingerprint/touchid-settings/Contents/MacOS"
#define DST_CONTENTS "/System/Library/ExtensionKit/Extensions/Touch ID & Password.appex/Contents"
#define DST_MACOS "/System/Library/ExtensionKit/Extensions/Touch ID & Password.appex/Contents/MacOS"

static bool stat_root_dir_safe(const struct stat *st) {
    return S_ISDIR(st->st_mode) && st->st_uid == 0 && (st->st_mode & 0022) == 0;
}

static bool stat_root_file_safe(const struct stat *st) {
    return S_ISREG(st->st_mode) && st->st_uid == 0 && (st->st_mode & 0022) == 0 &&
           st->st_nlink == 1 && st->st_size > 0;
}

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

static bool check_regular_file(int dirfd, const char *name) {
    int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    bool ok = (fstat(fd, &st) == 0 && stat_root_file_safe(&st));
    close(fd);
    return ok;
}

static bool validate_overlay_tree(void) {
    const char *contents_chain[] = { "private", "var", "piano", "fingerprint", "touchid-settings", "Contents" };
    int cfd = open_safe_dir_chain(contents_chain, 6);
    if (cfd < 0) {
        fprintf(stderr, "piano-touchid-settings-mount: unsafe or missing %s: %s\n", SRC_CONTENTS, strerror(errno));
        return false;
    }
    int mfd = openat(cfd, "MacOS", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (mfd < 0 || fstat(mfd, &st) != 0 || !stat_root_dir_safe(&st)) {
        fprintf(stderr, "piano-touchid-settings-mount: unsafe or missing %s\n", SRC_MACOS);
        if (mfd >= 0) close(mfd);
        close(cfd);
        return false;
    }

    bool ok = check_regular_file(cfd, "Info.plist") &&
              check_regular_file(mfd, "Touch ID & Password") &&
              check_regular_file(mfd, "libPianoTouchIDSettings.dylib");
    if (!ok) {
        fprintf(stderr, "piano-touchid-settings-mount: required overlay files missing or unsafe\n");
    }

    /* Whitelist entries in Contents/ and Contents/MacOS/. */
    if (ok) {
        int dup_c = dup(cfd);
        DIR *dir = dup_c >= 0 ? fdopendir(dup_c) : NULL;
        if (!dir) {
            if (dup_c >= 0) close(dup_c);
            ok = false;
        } else {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..") ||
                    !strcmp(ent->d_name, "Info.plist") || !strcmp(ent->d_name, "MacOS")) continue;
                fprintf(stderr, "piano-touchid-settings-mount: unexpected entry in Contents/: %s\n", ent->d_name);
                ok = false;
                break;
            }
            closedir(dir);
        }
    }
    if (ok) {
        int dup_m = dup(mfd);
        DIR *dir = dup_m >= 0 ? fdopendir(dup_m) : NULL;
        if (!dir) {
            if (dup_m >= 0) close(dup_m);
            ok = false;
        } else {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..") ||
                    !strcmp(ent->d_name, "Touch ID & Password") ||
                    !strcmp(ent->d_name, "libPianoTouchIDSettings.dylib")) continue;
                fprintf(stderr, "piano-touchid-settings-mount: unexpected entry in MacOS/: %s\n", ent->d_name);
                ok = false;
                break;
            }
            closedir(dir);
        }
    }

    close(mfd);
    close(cfd);
    return ok;
}

static int mount_overlay(const char *src, const char *dst) {
    struct stat dst_st;
    if (lstat(dst, &dst_st) != 0 || !stat_root_dir_safe(&dst_st)) {
        fprintf(stderr, "piano-touchid-settings-mount: unsafe mount target %s\n", dst);
        return 1;
    }
    struct statfs fs;
    if (statfs(dst, &fs) == 0 &&
        strcmp(fs.f_mntonname, dst) == 0 &&
        strcmp(fs.f_fstypename, "bindfs") == 0) {
        printf("piano-touchid-settings-mount: already mounted %s\n", dst);
        return 0;
    }
    if (mount("bindfs", dst, MNT_RDONLY | MNT_UNION, (void *)src) != 0) {
        fprintf(stderr, "piano-touchid-settings-mount: mount bindfs %s -> %s failed: %s (errno=%d)\n",
                src, dst, strerror(errno), errno);
        return 1;
    }
    printf("piano-touchid-settings-mount: mounted %s -> %s\n", src, dst);
    return 0;
}

int main(void) {
    struct stat st;
    if (geteuid() != 0) {
        fprintf(stderr, "piano-touchid-settings-mount: root required\n");
        return 1;
    }
    if (lstat(KILL_SWITCH, &st) == 0) {
        puts("piano-touchid-settings-mount: disabled by kill switch");
        return 0;
    }
    if (!validate_overlay_tree()) return 1;
    /* Single union bindfs mount on Contents/ overrides Info.plist and MacOS/
     * while Resources/ and version.plist shine through from the sealed snapshot. */
    return mount_overlay(SRC_CONTENTS, DST_CONTENTS);
}
