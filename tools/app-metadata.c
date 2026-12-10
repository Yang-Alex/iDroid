/* Preserve app-private modes and user.* xattrs beside a tar content transfer.
 *
 * Run from an Android app's data directory, with that app stopped:
 *   app-metadata dump files shared_prefs > metadata.bin
 *   app-metadata apply < metadata.bin
 *   app-metadata dump-links files shared_prefs > links.bin
 *   app-metadata apply-links < links.bin
 *
 * The content copy must already exist before apply. Linux uid/gid and Android
 * security labels deliberately do not travel. Never use this on a running app.
 * Build: aarch64-linux-android33-clang -std=c11 -O2 -Wall -Wextra -Werror ...
 */
#define _GNU_SOURCE
#define _XOPEN_SOURCE 700
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <unistd.h>

#define MAX_ATTRS 1024u
#define MAX_ATTR_NAME 255u
#define MAX_ATTR_VALUE 65536u
#define MAX_ATTR_BYTES (8u * 1024u * 1024u)

static const unsigned char magic[8] = {'I','D','R','M','E','T','A','1'};
/* Separate format: magic, then LE u32 pathlen, u32 targetlen, path, target.
 * A zero/zero record terminates it. Targets are opaque and never followed. */
static const unsigned char link_magic[8] = {'I','D','R','L','I','N','K','1'};
static uint64_t node_count, attr_count, attr_bytes;
static int root_fd = -1;

static void fail(const char *what, const char *path) {
    if (path) fprintf(stderr, "app-metadata: %s: %s\n", what, path);
    else fprintf(stderr, "app-metadata: %s\n", what);
    exit(1);
}

static void sysfail(const char *what, const char *path) {
    int e = errno;
    fprintf(stderr, "app-metadata: %s: %s: %s\n", what,
            path ? path : "stream", strerror(e));
    exit(1);
}

static void *alloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) sysfail("allocate", NULL);
    return p;
}

static void read_exact(void *p, size_t n) {
    if (n && fread(p, 1, n, stdin) != n)
        fail(ferror(stdin) ? "cannot read metadata" : "truncated metadata", NULL);
}

static void write_exact(const void *p, size_t n) {
    if (n && fwrite(p, 1, n, stdout) != n) sysfail("write metadata", NULL);
}

static void put32(uint32_t x) {
    unsigned char b[4];
    for (unsigned i = 0; i < 4; ++i) b[i] = (unsigned char)(x >> (8 * i));
    write_exact(b, sizeof b);
}

static void put64(uint64_t x) {
    unsigned char b[8];
    for (unsigned i = 0; i < 8; ++i) b[i] = (unsigned char)(x >> (8 * i));
    write_exact(b, sizeof b);
}

static uint32_t get32(void) {
    unsigned char b[4]; uint32_t x = 0;
    read_exact(b, sizeof b);
    for (unsigned i = 0; i < 4; ++i) x |= (uint32_t)b[i] << (8 * i);
    return x;
}

static uint64_t get64(void) {
    unsigned char b[8]; uint64_t x = 0;
    read_exact(b, sizeof b);
    for (unsigned i = 0; i < 8; ++i) x |= (uint64_t)b[i] << (8 * i);
    return x;
}

/* Canonical relative paths only; no implicit traversal or unrelated app roots. */
static bool safe_path(const char *path, size_t n) {
    if (!n || n >= PATH_MAX || path[0] == '/' || memchr(path, 0, n)) return false;
    const char *slash = memchr(path, '/', n);
    size_t first = slash ? (size_t)(slash - path) : n;
    static const char *roots[] = {"files", "shared_prefs", "databases", "no_backup"};
    bool allowed = false;
    for (size_t i = 0; i < sizeof roots / sizeof roots[0]; ++i)
        if (strlen(roots[i]) == first && !memcmp(path, roots[i], first)) allowed = true;
    if (!allowed) return false;
    for (size_t start = 0; start < n;) {
        size_t end = start;
        while (end < n && path[end] != '/') ++end;
        size_t len = end - start;
        if (!len || len > NAME_MAX || (len == 1 && path[start] == '.') ||
            (len == 2 && path[start] == '.' && path[start + 1] == '.')) return false;
        if (end < n && end + 1 == n) return false;
        start = end + 1;
    }
    return true;
}

static bool safe_attr(const char *name, size_t n) {
    return n > 5 && n <= MAX_ATTR_NAME && !memcmp(name, "user.", 5) && !memchr(name, 0, n);
}

/* Pin every parent directory, refusing symlink components. The final component
 * may itself be a symlink and is handled without following it. */
static int parent_fd(const char *path, char leaf[NAME_MAX + 1]) {
    char copy[PATH_MAX];
    memcpy(copy, path, strlen(path) + 1);
    int fd = dup(root_fd);
    if (fd < 0) sysfail("duplicate app root", path);
    char *part = copy, *slash;
    while ((slash = strchr(part, '/')) != NULL) {
        *slash = 0;
        int next = openat(fd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) sysfail("open safe parent", path);
        close(fd);
        fd = next;
        part = slash + 1;
    }
    memcpy(leaf, part, strlen(part) + 1);
    return fd;
}

struct attr {
    char *name;
    unsigned char *value;
    uint32_t size;
};

static void free_attrs(struct attr *attrs, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        free(attrs[i].name);
        free(attrs[i].value);
    }
    free(attrs);
}

/* l* operations let the dump include a symlink's own metadata, never its target. */
static struct attr *load_user_attrs(const char *path, uint32_t *count) {
    ssize_t len = llistxattr(path, NULL, 0);
    if (len < 0) sysfail("list source xattrs", path);
    if ((uint64_t)len > MAX_ATTR_BYTES) fail("oversized source xattr list", path);
    char *list = alloc((size_t)len);
    if (len && llistxattr(path, list, (size_t)len) != len) sysfail("read source xattr list", path);
    struct attr *attrs = calloc(MAX_ATTRS, sizeof *attrs);
    if (!attrs) sysfail("allocate xattrs", path);
    *count = 0;
    uint64_t bytes = 0;
    for (size_t at = 0; at < (size_t)len;) {
        char *name = list + at;
        size_t n = strnlen(name, (size_t)len - at);
        if (n == (size_t)len - at) fail("malformed source xattr list", path);
        at += n + 1;
        if (n < 5 || memcmp(name, "user.", 5)) continue;
        if (!safe_attr(name, n) || *count == MAX_ATTRS) fail("invalid source user xattr", path);
        ssize_t size = lgetxattr(path, name, NULL, 0);
        if (size < 0) sysfail("size source xattr", path);
        if ((uint64_t)size > MAX_ATTR_VALUE || (bytes += n + (uint64_t)size) > MAX_ATTR_BYTES)
            fail("oversized source user xattrs", path);
        struct attr *a = &attrs[(*count)++];
        a->name = strdup(name);
        if (!a->name) sysfail("copy xattr name", path);
        a->size = (uint32_t)size;
        a->value = alloc((size_t)size);
        if (lgetxattr(path, name, a->value, (size_t)size) != size) sysfail("read source xattr", path);
    }
    free(list);
    return attrs;
}

static int dump_node(const char *path, const struct stat *st, int kind, struct FTW *walk) {
    (void)walk;
    if (kind == FTW_NS || kind == FTW_DNR) fail("cannot inspect source node", path);
    size_t n = strlen(path);
    if (!safe_path(path, n)) fail("unsafe source path", path);
    if (st->st_size < 0) fail("negative source size", path);
    /* nftw does not follow links; pinning the parents additionally rejects an
     * explicitly requested path whose ancestors contain a symlink. */
    char leaf[NAME_MAX + 1], anchored[PATH_MAX + 64];
    int fd = parent_fd(path, leaf);
    int used = snprintf(anchored, sizeof anchored, "/proc/self/fd/%d/%s", fd, leaf);
    if (used < 0 || (size_t)used >= sizeof anchored) fail("source path too long", path);
    uint32_t count;
    struct attr *attrs = load_user_attrs(anchored, &count);
    put32((uint32_t)n); put32((uint32_t)st->st_mode); put64((uint64_t)st->st_size); put32(count);
    write_exact(path, n);
    for (uint32_t i = 0; i < count; ++i) {
        size_t name_len = strlen(attrs[i].name);
        put32((uint32_t)name_len); put32(attrs[i].size);
        write_exact(attrs[i].name, name_len); write_exact(attrs[i].value, attrs[i].size);
        attr_bytes += attrs[i].size;
    }
    ++node_count; attr_count += count;
    free_attrs(attrs, count);
    close(fd);
    return 0;
}

static bool has_attr(const struct attr *attrs, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; ++i) if (!strcmp(attrs[i].name, name)) return true;
    return false;
}

static void apply_record(const char *path, uint32_t mode, uint64_t size,
                         const struct attr *attrs, uint32_t count) {
    char leaf[NAME_MAX + 1], anchored[PATH_MAX + 64];
    int parent = parent_fd(path, leaf);
    /* O_PATH pins even an unreadable node without blocking on a FIFO. */
    int fd = openat(parent, leaf, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) sysfail("open destination node", path);
    struct stat st;
    if (fstat(fd, &st)) sysfail("stat destination node", path);
    if ((st.st_mode & S_IFMT) != (mode & S_IFMT)) fail("destination type differs", path);
    if ((S_ISREG(mode) || S_ISLNK(mode)) && (st.st_size < 0 || (uint64_t)st.st_size != size))
        fail("destination size differs", path);
    bool link = S_ISLNK(mode);
    /* For a non-link, /proc/self/fd/N resolves the pinned inode. For a link,
     * l*xattr on the anchored parent/leaf operates on the link itself. */
    int used = link ? snprintf(anchored, sizeof anchored, "/proc/self/fd/%d/%s", parent, leaf)
                    : snprintf(anchored, sizeof anchored, "/proc/self/fd/%d", fd);
    if (used < 0 || (size_t)used >= sizeof anchored) fail("destination path too long", path);
    ssize_t list_len = link ? llistxattr(anchored, NULL, 0) : listxattr(anchored, NULL, 0);
    if (list_len < 0) sysfail("list destination xattrs", path);
    if ((uint64_t)list_len > MAX_ATTR_BYTES) fail("oversized destination xattr list", path);
    char *list = alloc((size_t)list_len);
    ssize_t got = link ? llistxattr(anchored, list, (size_t)list_len)
                       : listxattr(anchored, list, (size_t)list_len);
    if (got != list_len) sysfail("read destination xattr list", path);
    mode_t old_mode = st.st_mode & 07777;
    bool writable = !link && !(st.st_mode & S_IWUSR);
    if (writable && chmod(anchored, old_mode | S_IWUSR)) sysfail("temporarily enable owner write", path);
    int error = 0;
    for (size_t at = 0; at < (size_t)list_len;) {
        char *name = list + at;
        size_t n = strnlen(name, (size_t)list_len - at);
        if (n == (size_t)list_len - at) { error = EINVAL; break; }
        at += n + 1;
        if (safe_attr(name, n) && !has_attr(attrs, count, name)) {
            int r = link ? lremovexattr(anchored, name) : removexattr(anchored, name);
            if (r && errno != ENODATA) { error = errno; break; }
        }
    }
    for (uint32_t i = 0; !error && i < count; ++i) {
        int r = link ? lsetxattr(anchored, attrs[i].name, attrs[i].value, attrs[i].size, 0)
                     : setxattr(anchored, attrs[i].name, attrs[i].value, attrs[i].size, 0);
        if (r) error = errno;
    }
    free(list);
    /* On an xattr error restore the original destination mode before reporting.
     * On success restore the source's recorded mode, including read-only files. */
    if (!link && chmod(anchored, error ? old_mode : (mode_t)(mode & 07777))) {
        if (!error) error = errno;
        else fprintf(stderr, "app-metadata: cannot restore mode after xattr error: %s\n", path);
    }
    close(fd); close(parent);
    if (error) { errno = error; sysfail("apply destination metadata", path); }
    ++node_count; attr_count += count;
    for (uint32_t i = 0; i < count; ++i) attr_bytes += attrs[i].size;
}

static void apply_stream(void) {
    unsigned char header[sizeof magic];
    read_exact(header, sizeof header);
    if (memcmp(header, magic, sizeof magic)) fail("invalid metadata magic", NULL);
    for (;;) {
        uint32_t path_len = get32(), mode = get32();
        uint64_t size = get64();
        uint32_t count = get32();
        if (!path_len) {
            if (mode || size || count) fail("invalid metadata terminator", NULL);
            if (fgetc(stdin) != EOF || ferror(stdin)) fail("trailing metadata bytes", NULL);
            break;
        }
        if (path_len >= PATH_MAX || count > MAX_ATTRS) fail("oversized metadata record", NULL);
        char *path = alloc((size_t)path_len + 1);
        read_exact(path, path_len); path[path_len] = 0;
        if (!safe_path(path, path_len)) fail("unsafe metadata path", path);
        mode_t type = (mode_t)(mode & S_IFMT);
        if ((mode & ~(uint32_t)(S_IFMT | 07777)) ||
            (type != S_IFREG && type != S_IFDIR && type != S_IFLNK &&
             type != S_IFIFO && type != S_IFSOCK && type != S_IFCHR && type != S_IFBLK))
            fail("invalid metadata mode", path);
        struct attr *attrs = calloc(count ? count : 1, sizeof *attrs);
        if (!attrs) sysfail("allocate metadata record", path);
        uint64_t bytes = 0;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t n = get32(), value_len = get32();
            if (n > MAX_ATTR_NAME || value_len > MAX_ATTR_VALUE ||
                (bytes += (uint64_t)n + value_len) > MAX_ATTR_BYTES)
                fail("oversized metadata xattr", path);
            attrs[i].name = alloc((size_t)n + 1);
            attrs[i].value = alloc(value_len);
            attrs[i].size = value_len;
            read_exact(attrs[i].name, n); attrs[i].name[n] = 0;
            read_exact(attrs[i].value, value_len);
            if (!safe_attr(attrs[i].name, n) || has_attr(attrs, i, attrs[i].name))
                fail("unsafe or duplicate metadata xattr", path);
        }
        apply_record(path, mode, size, attrs, count);
        free_attrs(attrs, count); free(path);
    }
}

static int dump_link_node(const char *path, const struct stat *st, int kind, struct FTW *walk) {
    (void)walk;
    if (kind == FTW_NS || kind == FTW_DNR) fail("cannot inspect source node", path);
    if (!S_ISLNK(st->st_mode)) return 0;
    size_t n = strlen(path);
    if (!safe_path(path, n)) fail("unsafe source link path", path);
    char leaf[NAME_MAX + 1], target[PATH_MAX];
    int parent = parent_fd(path, leaf);
    ssize_t len = readlinkat(parent, leaf, target, sizeof target);
    if (len < 0) sysfail("read source link", path);
    if (!len || (size_t)len >= sizeof target || memchr(target, 0, (size_t)len))
        fail("invalid or oversized source link target", path);
    close(parent);
    put32((uint32_t)n); put32((uint32_t)len);
    write_exact(path, n); write_exact(target, (size_t)len);
    ++node_count; attr_bytes += (uint64_t)len;
    return 0;
}

static void apply_link(const char *path, const char *target, size_t target_len) {
    char leaf[NAME_MAX + 1], temporary[96];
    int parent = parent_fd(path, leaf);
    struct stat existing;
    bool replace = fstatat(parent, leaf, &existing, AT_SYMLINK_NOFOLLOW) == 0;
    if (!replace && errno != ENOENT) sysfail("stat destination link", path);
    if (replace && !S_ISLNK(existing.st_mode)) fail("refuse to replace a non-symlink", path);
    if (replace) {
        char previous[PATH_MAX];
        ssize_t len = readlinkat(parent, leaf, previous, sizeof previous);
        if (len < 0) sysfail("read destination link", path);
        if ((size_t)len == target_len && !memcmp(previous, target, target_len)) {
            close(parent); ++node_count; attr_bytes += target_len;
            return;
        }
    }
    struct stat directory;
    if (fstat(parent, &directory)) sysfail("stat destination link parent", path);
    mode_t parent_mode = directory.st_mode & 07777;
    bool writable = !(directory.st_mode & S_IWUSR);
    if (writable && fchmod(parent, parent_mode | S_IWUSR))
        sysfail("temporarily enable link-parent write", path);
    int error = 0;
    if (!replace) {
        /* symlinkat is an exclusive create: a new non-link is never overwritten. */
        if (symlinkat(target, parent, leaf)) error = errno;
    } else {
        bool made = false;
        for (unsigned attempt = 0; attempt < 100; ++attempt) {
            int n = snprintf(temporary, sizeof temporary, ".idroid-link-%ld-%" PRIu64 "-%u",
                             (long)getpid(), node_count, attempt);
            if (n < 0 || (size_t)n >= sizeof temporary) { error = ENAMETOOLONG; break; }
            if (!symlinkat(target, parent, temporary)) { made = true; break; }
            if (errno != EEXIST) { error = errno; break; }
        }
        if (!made && !error) error = EEXIST;
        if (made) {
            /* The apps must be stopped. Recheck immediately before the atomic
             * replacement, and never traverse either the old or new target. */
            if (fstatat(parent, leaf, &existing, AT_SYMLINK_NOFOLLOW)) {
                if (errno != ENOENT) error = errno;
            } else if (!S_ISLNK(existing.st_mode)) error = EEXIST;
            if (!error && renameat(parent, temporary, parent, leaf)) error = errno;
            if (error && unlinkat(parent, temporary, 0))
                fprintf(stderr, "app-metadata: cannot clean temporary link: %s\n", path);
        }
    }
    if (writable && fchmod(parent, parent_mode)) {
        if (!error) error = errno;
        else fprintf(stderr, "app-metadata: cannot restore link-parent mode: %s\n", path);
    }
    close(parent);
    if (error) { errno = error; sysfail("apply destination link", path); }
    ++node_count; attr_bytes += target_len;
}

static void apply_links(void) {
    unsigned char header[sizeof link_magic];
    read_exact(header, sizeof header);
    if (memcmp(header, link_magic, sizeof link_magic)) fail("invalid links magic", NULL);
    for (;;) {
        uint32_t path_len = get32(), target_len = get32();
        if (!path_len) {
            if (target_len) fail("invalid links terminator", NULL);
            if (fgetc(stdin) != EOF || ferror(stdin)) fail("trailing links bytes", NULL);
            break;
        }
        if (path_len >= PATH_MAX || !target_len || target_len >= PATH_MAX)
            fail("oversized or empty links record", NULL);
        char *path = alloc((size_t)path_len + 1), *target = alloc((size_t)target_len + 1);
        read_exact(path, path_len); path[path_len] = 0;
        read_exact(target, target_len); target[target_len] = 0;
        if (!safe_path(path, path_len)) fail("unsafe links path", path);
        if (memchr(target, 0, target_len)) fail("embedded NUL in link target", path);
        apply_link(path, target, target_len);
        free(target); free(path);
    }
}

int main(int argc, char **argv) {
    bool dump = argc >= 2 && !strcmp(argv[1], "dump");
    bool links_dump = argc >= 2 && !strcmp(argv[1], "dump-links");
    bool apply = argc >= 2 && !strcmp(argv[1], "apply");
    bool links_apply = argc >= 2 && !strcmp(argv[1], "apply-links");
    if ((dump || links_dump) ? argc < 3 : (!(apply || links_apply) || argc != 2)) {
        fprintf(stderr, "Usage: app-metadata dump files [shared_prefs databases no_backup ...]\n"
                        "       app-metadata apply < metadata.bin\n"
                        "       app-metadata dump-links files [shared_prefs databases no_backup ...]\n"
                        "       app-metadata apply-links < links.bin\n");
        return 2;
    }
    root_fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd < 0) sysfail("open app data directory", NULL);
    if (dump || links_dump) {
        /* Validate every root before emitting anything. Accept a conventional
         * trailing slash on CLI arguments, but emit canonical paths. */
        for (int i = 2; i < argc; ++i) {
            size_t n = strlen(argv[i]);
            while (n && argv[i][n - 1] == '/') argv[i][--n] = 0;
            if (!safe_path(argv[i], n)) fail("unsafe dump root", argv[i]);
        }
        write_exact(links_dump ? link_magic : magic, sizeof magic);
        for (int i = 2; i < argc; ++i)
            if (nftw(argv[i], links_dump ? dump_link_node : dump_node, 32, FTW_PHYS))
                sysfail("walk source tree", argv[i]);
        put32(0); put32(0);
        if (!links_dump) { put64(0); put32(0); }
        if (fflush(stdout)) sysfail("flush metadata", NULL);
    } else if (links_apply) apply_links();
    else apply_stream();
    close(root_fd);
    if (links_dump || links_apply)
        fprintf(stderr, "app-metadata: %s: %" PRIu64 " links, %" PRIu64 " target bytes\n",
                argv[1], node_count, attr_bytes);
    else
        fprintf(stderr, "app-metadata: %s: %" PRIu64 " nodes, %" PRIu64
                        " user xattrs, %" PRIu64 " xattr bytes\n",
                argv[1], node_count, attr_count, attr_bytes);
    return 0;
}
