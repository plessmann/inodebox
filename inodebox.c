/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Lars Plessmann
 *
 * inodebox - moves directories with many files (vendor, node_modules, releases) into a
 * btrfs image file. On the host, the box uses only a handful of inodes.
 *
 * /etc/fstab is the only configuration: all lines written here carry the option "x-inodebox=...".
 * Needed at run time: btrfs-progs, rsync, mount, coreutils, findutils
 *
 * Memory is deliberately not freed: the program is short-lived and needs only a few kilobytes,
 * the operating system cleans up at exit. Errors end the program through die(), and cleanup()
 * (run by atexit()) removes the helper mount or a half-created box.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libintl.h>
#include <limits.h>
#include <locale.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wchar.h>

#ifndef LOCALEDIR
#define LOCALEDIR "/usr/local/share/locale"
#endif
#define VERSION "0.1.0" /* keep in sync with debian/changelog */

#define _(text)  gettext(text)
#define N_(text) text

#define BASE_DIR  "/var/lib/inodebox"
#define IMAGE     BASE_DIR "/box.img"
#define MOUNT_DIR BASE_DIR "/mnt"
#define DATA_DIR  MOUNT_DIR "/data"  /* contents of the moved directories */
#define STATE_DIR MOUNT_DIR "/state" /* markers for interrupted runs */
#define UNDER_DIR "/run/inodebox-under"
#define LOCK_FILE "/run/inodebox.lock"
#define FSTAB     "/etc/fstab"
#define RSYNC     "rsync", "-aHAX", "--numeric-ids"

#define MIB ((uint64_t)1024 * 1024)
#define DEFAULT_SIZE (2048 * MIB) /* for init without a size, and the smallest suggestion */
#define MIN_SIZE (256 * MIB) /* below this, btrfs itself leaves hardly any usable space */

typedef struct {
    const char *syntax;
    const char *text;
} HelpRow;

/* The help texts are only marked for translation here, print_help() translates them */
static const HelpRow HELP_COMMANDS[] = {
    {N_("scan [PATH] [NAME...]"), N_("find directories that use many inodes")},
    {N_("suggest DIR..."), N_("measure directories and suggest a box size")},
    {N_("init [SIZE] [--sparse]"), N_("create the box (default size: 2G)")},
    {N_("init auto DIR..."), N_("create the box in the suggested size")},
    {N_("add DIR..."), N_("move directories into the box, paths stay the same")},
    {N_("remove DIR..."), N_("move directories back to the host")},
    {N_("grow +SIZE"), N_("enlarge the box while it is mounted")},
    {N_("status"), N_("show the box, its directories and the inodes saved")},
    {NULL, NULL},
};
static const HelpRow HELP_OPTIONS[] = {
    {"--sparse", N_("do not reserve the space in advance (init only);\n"
                    "writes to the box fail if the host runs full")},
    {"-h, --help", N_("show this help")},
    {"-v, --version", N_("show the version")},
    {NULL, NULL},
};
static const HelpRow HELP_EXAMPLES[] = {
    {"inodebox scan /var/www", N_("search below one path only")},
    {"inodebox scan / vendor cache", N_("search for other directory names")},
    {"inodebox init", N_("create a box with 2G")},
    {"inodebox add /var/www/*/vendor", N_("move several directories at once")},
    {"inodebox grow +2G", N_("add 2G to the box")},
    {NULL, NULL},
};

typedef struct {
    char **item;
    size_t count;
} List;

static volatile sig_atomic_t interrupted;
static bool under_mounted;  /* helper mount at UNDER_DIR is active */
static bool init_unfinished; /* init has started, but the box is not mounted yet */

/* ------------------------------------------------------------ basics */

__attribute__((format(printf, 1, 2), noreturn))
static void die(const char *format, ...)
{
    va_list args;
    fflush(stdout);
    fputs(_("Error: "), stderr);
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    exit(1);
}

__attribute__((format(printf, 1, 2)))
static void say(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
    fflush(stdout);
}

static void *check_alloc(void *pointer)
{
    if (pointer == NULL)
        die(_("Out of memory."));
    return pointer;
}

__attribute__((format(printf, 1, 2)))
static char *fmt(const char *format, ...)
{
    char *text = NULL;
    va_list args;
    va_start(args, format);
    if (vasprintf(&text, format, args) < 0)
        text = NULL;
    va_end(args);
    return check_alloc(text);
}

static void list_add(List *list, char *item)
{
    list->item = check_alloc(reallocarray(list->item, list->count + 1, sizeof(char *)));
    list->item[list->count++] = item;
}

static bool list_has(const List *list, const char *item)
{
    for (size_t i = 0; i < list->count; i++)
        if (strcmp(list->item[i], item) == 0)
            return true;
    return false;
}

static void on_signal(int number)
{
    (void)number;
    interrupted = 1;
}

/* ------------------------------------------------------------ running programs */

/*
 * Runs a program without a shell and returns its exit code. Error messages go straight to the
 * terminal, or nowhere if quiet is set. The output is stored null-terminated in *out if out is set.
 */
static int run_argv(char *const argv[], char **out, size_t *out_len, bool quiet)
{
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0)
        die(_("Cannot start %s: %s"), argv[0], strerror(errno));
    pid_t pid = fork();
    if (pid < 0)
        die(_("Cannot start %s: %s"), argv[0], strerror(errno));
    if (pid == 0) {
        int null = open("/dev/null", O_RDWR);
        signal(SIGPIPE, SIG_DFL);
        if (null >= 0 && dup2(null, STDIN_FILENO) >= 0 && dup2(fds[1], STDOUT_FILENO) >= 0
            && (!quiet || dup2(null, STDERR_FILENO) >= 0))
            execvp(argv[0], argv);
        dprintf(STDERR_FILENO, "%s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(fds[1]);

    size_t length = 0, capacity = 4096;
    char *buffer = check_alloc(malloc(capacity));
    for (;;) {
        ssize_t got = read(fds[0], buffer + length, capacity - length - 1);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            break;
        length += (size_t)got;
        if (capacity - length < 2)
            buffer = check_alloc(realloc(buffer, capacity *= 2));
    }
    buffer[length] = '\0';
    close(fds[0]);

    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            die(_("Waiting for %s failed: %s"), argv[0], strerror(errno));
    if (out != NULL)
        *out = buffer;
    else
        free(buffer);
    if (out_len != NULL)
        *out_len = length;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static char *run_checked(char *const argv[])
{
    char *out;
    int code = run_argv(argv, &out, NULL, false);
    if (interrupted)
        die(_("Interrupted. Run the same command again to continue."));
    if (code != 0) {
        char *line = fmt("%s", argv[0]);
        for (size_t i = 1; argv[i] != NULL; i++)
            line = fmt("%s %s", line, argv[i]);
        die(_("\"%s\" failed (code %d)."), line, code);
    }
    return out;
}

/* run(...) exits on errors and returns the output, run_code(...) returns the exit code. */
#define ARGV(...)     ((char *[]){__VA_ARGS__, NULL})
#define run(...)      run_checked(ARGV(__VA_ARGS__))
#define run_code(...) run_argv(ARGV(__VA_ARGS__), NULL, NULL, false)

/* ------------------------------------------------------------ sizes and paths */

static uint64_t parse_size(const char *text)
{
    size_t digits = strspn(text, "0123456789");
    if (digits >= 1 && digits <= 6 && text[digits] != '\0' && text[digits + 1] == '\0') {
        uint64_t number = strtoull(text, NULL, 10);
        switch (text[digits]) {
        case 'm': case 'M': return number * MIB;
        case 'g': case 'G': return number * MIB * 1024;
        case 't': case 'T': return number * MIB * 1024 * 1024;
        }
    }
    die(_("Invalid size \"%s\". Examples: 500M, 20G, 1T"), text);
}

/* Size in the notation that init and grow accept, e.g. 512M or 2G */
static char *size_arg(uint64_t size)
{
    uint64_t mib = (size + MIB - 1) / MIB;
    return mib % 1024 == 0 ? fmt("%juG", (uintmax_t)(mib / 1024)) : fmt("%juM", (uintmax_t)mib);
}

static char *human(uint64_t size)
{
    double value = (double)size;
    size_t unit = 0;
    while (value >= 1024 && unit < 4) {
        value /= 1024;
        unit++;
    }
    char *text = fmt("%.1f", value);
    size_t length = strlen(text);
    if (strcmp(text + length - 2, ".0") == 0)
        text[length - 2] = '\0';
    return fmt("%s%c", text, "BKMGT"[unit]);
}

static struct statvfs fs_info(const char *path)
{
    struct statvfs info;
    if (statvfs(path, &info) != 0)
        die("%s: %s", path, strerror(errno));
    return info;
}

static uint64_t free_space(const char *path)
{
    struct statvfs info = fs_info(path);
    return (uint64_t)info.f_bavail * info.f_frsize;
}

/* Use at most 95 % of the free space */
static bool fits(uint64_t size, uint64_t free)
{
    return size <= free / 100 * 95;
}

static char *inode_summary(const char *path)
{
    struct statvfs info = fs_info(path);
    return fmt(_("%ju of %ju used, %ju free"), (uintmax_t)(info.f_files - info.f_ffree),
               (uintmax_t)info.f_files, (uintmax_t)info.f_favail);
}

static uint64_t count_inodes(char *path)
{
    return strtoull(run("du", "--inodes", "-sx", "--", path), NULL, 10);
}

static uint64_t count_bytes(char *path)
{
    return strtoull(run("du", "-sx", "-B1", "--", path), NULL, 10);
}

static bool exists(const char *path)
{
    struct stat info;
    return lstat(path, &info) == 0;
}

static bool is_dir(const char *path)
{
    struct stat info;
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

static dev_t device_of(const char *path)
{
    struct stat info;
    if (stat(path, &info) != 0)
        die("%s: %s", path, strerror(errno));
    return info.st_dev;
}

static bool is_empty_dir(const char *path)
{
    DIR *dir = opendir(path);
    if (dir == NULL)
        die("%s: %s", path, strerror(errno));
    bool empty = true;
    struct dirent *entry;
    errno = 0;
    while (empty && (entry = readdir(dir)) != NULL)
        empty = strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0;
    if (errno != 0)
        die("%s: %s", path, strerror(errno));
    closedir(dir);
    return empty;
}

/* Is path inside parent, or the same directory? Both without a trailing slash. */
static bool is_inside(const char *path, const char *parent)
{
    size_t length = strcmp(parent, "/") == 0 ? 0 : strlen(parent);
    return strncmp(path, parent, length) == 0 && (path[length] == '/' || path[length] == '\0');
}

static char *parent_dir(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash == path ? fmt("/") : fmt("%.*s", (int)(slash - path), path);
}

static const char *base_name(const char *path)
{
    return strrchr(path, '/') + 1;
}

static char *checked_dir(const char *arg)
{
    char *path = realpath(arg, NULL);
    if (path == NULL || !is_dir(path))
        die(_("Directory not found: %s"), arg);
    return path;
}

static void make_dir(const char *path)
{
    if (mkdir(path, 0700) != 0 && errno != EEXIST)
        die(_("Cannot create %s: %s. Are at least 10 inodes still free?"), path, strerror(errno));
}

static void touch(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0 || close(fd) != 0)
        die(_("Cannot create %s: %s"), path, strerror(errno));
}

static void remove_file(const char *path)
{
    if (unlink(path) != 0 && errno != ENOENT)
        die(_("Cannot delete %s: %s"), path, strerror(errno));
}

/* ------------------------------------------------------------ SHA-1, only used for unique directory names */

static uint32_t rotate(uint32_t value, int bits)
{
    return value << bits | value >> (32 - bits);
}

/* Returns the first 32 bits of the SHA-1 digest. */
static uint32_t sha1_prefix(const char *text)
{
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    size_t length = strlen(text), total = (length + 8) / 64 * 64 + 64;
    unsigned char *data = check_alloc(calloc(total, 1));
    memcpy(data, text, length);
    data[length] = 0x80;
    for (int i = 0; i < 8; i++)
        data[total - 1 - i] = (unsigned char)((uint64_t)length * 8 >> (8 * i));

    for (size_t offset = 0; offset < total; offset += 64) {
        uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            const unsigned char *p = data + offset + 4 * i;
            w[i] = i < 16 ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]
                          : rotate(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        for (int i = 0; i < 80; i++) {
            uint32_t f = i < 20 ? ((b & c) | (~b & d)) + 0x5A827999
                       : i < 40 ? (b ^ c ^ d) + 0x6ED9EBA1
                       : i < 60 ? ((b & c) | (b & d) | (c & d)) + 0x8F1BBCDC
                                : (b ^ c ^ d) + 0xCA62C1D6;
            uint32_t next = rotate(a, 5) + f + e + w[i];
            e = d, d = c, c = rotate(b, 30), b = a, a = next;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    free(data);
    return h[0];
}

/* Unique, readable name inside the box, e.g. "srv_www_shop_vendor-1a2b3c4d" */
static char *slug(const char *path)
{
    char *name = check_alloc(calloc(strlen(path) + 1, 1));
    size_t length = 0;
    for (const char *p = path + 1; *p != '\0'; p++) {
        bool plain = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9')
                     || *p == '.' || *p == '-';
        if (plain)
            name[length++] = *p;
        else if (length == 0 || name[length - 1] != '_')
            name[length++] = '_';
    }
    name[length] = '\0';
    return fmt("%s-%08x", length > 80 ? name + length - 80 : name, sha1_prefix(path));
}

/* ------------------------------------------------------------ mounts and fstab */

static char *read_file(const char *path)
{
    FILE *file = fopen(path, "re");
    if (file == NULL)
        die("%s: %s", path, strerror(errno));
    char *text = NULL;
    size_t capacity = 0;
    /* The delimiter '\0' does not occur in text files, so this reads everything */
    if (getdelim(&text, &capacity, '\0', file) < 0) {
        if (ferror(file))
            die(_("Cannot read %s."), path);
        text = fmt("%s", "");
    }
    fclose(file);
    return text;
}

static char *fstab_encode(const char *path)
{
    char *text = check_alloc(calloc(strlen(path) * 4 + 1, 1)), *end = text;
    for (; *path != '\0'; path++) {
        if (strchr("\\ \t\n#", *path) != NULL)
            end += sprintf(end, "\\%03o", (unsigned)*path);
        else
            *end++ = *path;
    }
    return text;
}

static char *fstab_decode(const char *path)
{
    char *text = check_alloc(calloc(strlen(path) + 1, 1)), *end = text;
    while (*path != '\0') {
        if (path[0] == '\\' && strspn(path + 1, "01234567") >= 3) {
            *end++ = (char)((path[1] - '0') << 6 | (path[2] - '0') << 3 | (path[3] - '0'));
            path += 4;
        } else {
            *end++ = *path++;
        }
    }
    return text;
}

/* All current mount points */
static List mountpoints(void)
{
    List result = {0};
    char *rest = read_file("/proc/self/mountinfo"), *line;
    while ((line = strsep(&rest, "\n")) != NULL) {
        char *field = NULL;
        for (int i = 0; i < 5 && line != NULL; i++)
            field = strsep(&line, " ");
        if (line != NULL)
            list_add(&result, fstab_decode(field));
    }
    return result;
}

static bool is_mounted(const char *path)
{
    List mounts = mountpoints();
    return list_has(&mounts, path);
}

/* Mount point of an fstab line written by inodebox, otherwise NULL */
static char *own_mountpoint(const char *line, const char *tag)
{
    char *copy = fmt("%s", line), *state = NULL, *field[4];
    for (int i = 0; i < 4; i++) {
        field[i] = strtok_r(i == 0 ? copy : NULL, " \t\r", &state);
        if (field[i] == NULL || field[0][0] == '#')
            return NULL;
    }
    return strstr(field[3], tag) != NULL ? fstab_decode(field[1]) : NULL;
}

/* Directories in the box according to fstab */
static List boxed_dirs(void)
{
    List result = {0};
    char *rest = read_file(FSTAB), *line;
    while ((line = strsep(&rest, "\n")) != NULL) {
        char *path = own_mountpoint(line, "x-inodebox=dir");
        if (path != NULL)
            list_add(&result, path);
    }
    return result;
}

static bool write_synced(const char *path, const char *text)
{
    FILE *file = fopen(path, "we");
    if (file == NULL)
        return false;
    bool ok = fputs(text, file) >= 0 && fflush(file) == 0 && fsync(fileno(file)) == 0;
    int saved = errno;
    if (fclose(file) != 0)
        return false;
    errno = saved;
    return ok;
}

/* Atomically replaces the line for the mount point target. new_line = NULL removes it. */
static void fstab_set(const char *target, const char *new_line)
{
    char *path = realpath(FSTAB, NULL);
    if (path == NULL)
        die("%s: %s", FSTAB, strerror(errno));
    char *old = read_file(path);
    size_t length = strlen(old);
    while (length > 0 && old[length - 1] == '\n')
        length--;

    char *rest = fmt("%.*s", (int)length, old), *line;
    char *text = check_alloc(calloc(strlen(old) + (new_line ? strlen(new_line) : 0) + 3, 1)), *end = text;
    while ((line = strsep(&rest, "\n")) != NULL) {
        char *mountpoint = own_mountpoint(line, "x-inodebox=");
        if (mountpoint == NULL || strcmp(mountpoint, target) != 0)
            end += sprintf(end, "%s\n", line);
    }
    if (new_line != NULL)
        sprintf(end, "%s\n", new_line);

    char *backup = fmt("%s.inodebox-bak", path), *fresh = fmt("%s.inodebox-new", path);
    if (!write_synced(backup, old) || !write_synced(fresh, text)
        || chmod(fresh, 0644) != 0 || rename(fresh, path) != 0)
        die(_("Cannot write %s: %s (check free inodes and space on /)."), path, strerror(errno));
    if (is_dir("/run/systemd/system") && run_code("systemctl", "daemon-reload") != 0)
        fputs(_("Note: \"systemctl daemon-reload\" failed.\n"), stderr);
}

static bool box_in_fstab(void)
{
    char *rest = read_file(FSTAB), *line;
    while ((line = strsep(&rest, "\n")) != NULL)
        if (own_mountpoint(line, "x-inodebox=image") != NULL)
            return true;
    return false;
}

static void require_box(void)
{
    if (is_mounted(MOUNT_DIR))
        return;
    /* Only root may look at the image file, others have to rely on fstab */
    if (geteuid() == 0 ? exists(IMAGE) : box_in_fstab())
        die(_("The box is not mounted. Please run: mount %s"), MOUNT_DIR);
    die(_("There is no box yet. Find a suitable size with: inodebox suggest DIR"));
}

/* ------------------------------------------------------------ copying and the helper mount */

/*
 * Copies source to target and verifies by checksum that both sides are identical.
 * If something changes in the meantime, it tries up to three times.
 */
static void copy_verified(const char *source, const char *target)
{
    char *from = fmt("%s/", source), *to = fmt("%s/", target);
    for (int i = 0; i < 3; i++) {
        run(RSYNC, "--delete", "--", from, to);
        char *diff = run(RSYNC, "--delete", "--checksum", "--dry-run", "--itemize-changes", "--", from, to);
        if (diff[strspn(diff, " \n")] == '\0')
            return;
    }
    die(_("%s keeps changing. Please stop deployments or builds and try again."), source);
}

static void close_underlying(void)
{
    if (is_mounted(UNDER_DIR))
        run_code("umount", UNDER_DIR);
    rmdir(UNDER_DIR); /* fails harmlessly if still mounted */
    under_mounted = false;
}

/*
 * Makes the host directory visible that is hidden below the mount point directory.
 * To do so, the parent directory is mounted a second time without its submounts.
 */
static char *open_underlying(const char *directory)
{
    if (is_mounted(UNDER_DIR))
        run("umount", UNDER_DIR);
    make_dir(UNDER_DIR);
    under_mounted = true;
    run("mount", "--bind", "--", parent_dir(directory), UNDER_DIR);
    run("mount", "--make-private", UNDER_DIR);
    char *under = fmt("%s/%s", UNDER_DIR, base_name(directory));
    /* Safeguard: the contents of the box must never show up here, they would be deleted. */
    if (!is_dir(under) || device_of(under) == device_of(MOUNT_DIR))
        die(_("Cannot access the host directory below %s."), directory);
    return under;
}

static void empty_dir(char *path)
{
    run("find", path, "-xdev", "-mindepth", "1", "-delete");
}

static void assert_movable(const char *directory)
{
    static const char *const trees[] = {"/boot", "/dev", "/etc", "/proc", "/run", "/sys", "/usr", BASE_DIR, NULL};
    static const char *const exact[] = {"/", "/home", "/lib", "/lib64", "/bin", "/sbin", "/mnt", "/media", "/opt",
                                        "/root", "/srv", "/tmp", "/var", "/var/lib", "/var/www", NULL};
    for (size_t i = 0; trees[i] != NULL; i++)
        if (is_inside(directory, trees[i]))
            die(_("%s is a system directory and cannot be moved."), directory);
    for (size_t i = 0; exact[i] != NULL; i++)
        if (strcmp(directory, exact[i]) == 0)
            die(_("%s is too general. Please give a specific project directory."), directory);
    List mounts = mountpoints();
    for (size_t i = 0; i < mounts.count; i++)
        if (is_inside(mounts.item[i], directory))
            die(_("%s is or contains a mount point (%s)."), directory, mounts.item[i]);
    if (device_of(directory) == device_of(MOUNT_DIR))
        die(_("%s is already in the box."), directory);
}

/* ------------------------------------------------------------ suggesting a size */

/*
 * Measures the directories and returns the space they need in the box. Compression is ignored,
 * and 2 KiB of metadata per inode are added (btrfs stores metadata twice).
 */
static uint64_t measure(const List *dirs)
{
    List boxed = boxed_dirs();
    uint64_t need = 0;
    for (size_t i = 0; i < dirs->count; i++) {
        char *path = dirs->item[i];
        bool covered = false; /* given twice, or part of another given directory */
        for (size_t j = 0; j < dirs->count; j++) {
            bool same = strcmp(path, dirs->item[j]) == 0;
            covered |= same ? j < i : is_inside(path, dirs->item[j]);
        }
        if (covered)
            continue;
        if (list_has(&boxed, path)) {
            say(_("%s is already in the box and is not counted."), path);
            continue;
        }
        uint64_t size = count_bytes(path), count = count_inodes(path);
        need += size + count * 2048;
        say(_("%10ju inodes  %8s  %s"), (uintmax_t)count, human(size), path);
    }
    return need;
}

static uint64_t next_power_of_two(uint64_t size)
{
    uint64_t result = DEFAULT_SIZE;
    while (result < size)
        result *= 2;
    return result;
}

/* Suggestion: three times the need, rounded up to the next power of two */
static uint64_t suggest_size(uint64_t need)
{
    uint64_t wish = next_power_of_two(need * 3), size = wish;
    uint64_t free = free_space(is_dir(BASE_DIR) ? BASE_DIR : "/var/lib");
    while (!fits(size, free) && size / 2 >= MIN_SIZE && size / 2 >= need + need / 2)
        size /= 2;
    if (!fits(size, free))
        die(_("At least %s would be needed, but the host has only %s free."), size_arg(size), human(free));
    if (size < wish)
        say(_("%s would be recommended, but the host does not have enough space. The suggestion therefore has less headroom."), size_arg(wish));
    return size;
}

static uint64_t image_size(void)
{
    struct stat info;
    if (stat(IMAGE, &info) != 0)
        die("%s: %s", IMAGE, strerror(errno));
    return (uint64_t)info.st_size;
}

/* ------------------------------------------------------------ commands */

typedef struct {
    uint64_t count;
    char *path;
} Hit;

static int compare_hits(const void *a, const void *b)
{
    uint64_t left = ((const Hit *)a)->count, right = ((const Hit *)b)->count;
    return (left < right) - (left > right);
}

static void cmd_scan(const List *args)
{
    static char *const defaults[] = {"vendor", "node_modules", "releases", "builds"};
    char *path = checked_dir(args->count > 0 ? args->item[0] : "/");
    char *const *names = args->count > 1 ? args->item + 1 : defaults;
    size_t name_count = args->count > 1 ? args->count - 1 : 4;
    say(_("Inodes on the file system of %s: %s"), path, inode_summary(path));

    List find = {0};
    char *head[] = {"find", path, "-xdev", "-type", "d", "("}, *tail[] = {")", "-prune", "-print0", NULL};
    for (size_t i = 0; i < 6; i++)
        list_add(&find, head[i]);
    for (size_t i = 0; i < name_count; i++) {
        if (i > 0)
            list_add(&find, "-o");
        list_add(&find, "-name");
        list_add(&find, names[i]);
    }
    for (size_t i = 0; i < 4; i++)
        list_add(&find, tail[i]);

    /* find still gives useful results if some directories are unreadable, so errors are ignored */
    char *out;
    size_t length, hit_count = 0;
    run_argv(find.item, &out, &length, false);

    Hit *hits = NULL;
    uint64_t sum = 0;
    dev_t device = device_of(path);
    for (char *found = out; found < out + length && !interrupted; found += strlen(found) + 1) {
        struct stat info;
        if (stat(found, &info) != 0 || info.st_dev != device)
            continue;
        char *count;
        run_argv(ARGV("du", "--inodes", "-sx", "--", found), &count, NULL, false);
        hits = check_alloc(reallocarray(hits, hit_count + 1, sizeof(Hit)));
        hits[hit_count++] = (Hit){strtoull(count, NULL, 10), found};
        sum += hits[hit_count - 1].count;
    }
    if (interrupted)
        die(_("Interrupted."));
    if (hit_count > 0)
        qsort(hits, hit_count, sizeof(Hit), compare_hits);
    for (size_t i = 0; i < hit_count && i < 40; i++)
        say("%10ju  %s", (uintmax_t)hits[i].count, hits[i].path);
    say(_("%10ju  total of %zu directories"), (uintmax_t)sum, hit_count);
}

static void cmd_suggest(const List *dirs)
{
    uint64_t need = measure(dirs);
    if (!exists(IMAGE)) {
        char *size = size_arg(suggest_size(need));
        say(_("Suggestion: %s (current need up to %s, times 3, rounded up to a power of two, at least 2G)"), size, human(need));
        say(_("Create it with: inodebox init %s"), size);
        return;
    }
    require_box();
    uint64_t free = free_space(MOUNT_DIR);
    if (need + need / 5 <= free) {
        say(_("Fits into the existing box: up to %s needed, %s free."), human(need), human(free));
        return;
    }
    uint64_t current = image_size(), host = free_space(BASE_DIR);
    uint64_t plus = next_power_of_two(current + need * 3 - free) - current;
    say(_("The box is too small for this: up to %s needed, %s free."), human(need), human(free));
    if (fits(plus, host))
        say(_("Enlarge it with: inodebox grow +%s"), size_arg(plus));
    else
        say(_("+%s would be needed, but the host has only %s free."), size_arg(plus), human(host));
}

static void resize_image(uint64_t size, bool sparse)
{
    char *bytes = fmt("%ju", (uintmax_t)size);
    if (sparse)
        run("truncate", "-s", bytes, IMAGE);
    else
        run("fallocate", "-l", bytes, IMAGE);
}

static void cmd_init(const List *all_args)
{
    List args = {0}, dirs = {0};
    bool sparse = false;
    for (size_t i = 0; i < all_args->count; i++) {
        if (strcmp(all_args->item[i], "--sparse") == 0)
            sparse = true;
        else
            list_add(&args, all_args->item[i]);
    }
    if (exists(IMAGE))
        die(_("%s already exists. To enlarge it: inodebox grow +10G"), IMAGE);

    uint64_t size;
    if (args.count > 0 && strcmp(args.item[0], "auto") == 0) {
        for (size_t i = 1; i < args.count; i++)
            list_add(&dirs, checked_dir(args.item[i]));
        if (dirs.count == 0)
            die(_("Please give the directories, e.g.: inodebox init auto /var/www/shop/vendor"));
        size = suggest_size(measure(&dirs));
    } else if (args.count == 1) {
        size = parse_size(args.item[0]);
    } else if (args.count == 0) {
        size = DEFAULT_SIZE;
    } else {
        die(_("Please give only one size, e.g.: inodebox init 20G"));
    }
    if (size < MIN_SIZE)
        die(_("The box must be at least %s."), size_arg(MIN_SIZE));

    make_dir(BASE_DIR);
    make_dir(MOUNT_DIR);
    if (chmod(BASE_DIR, 0700) != 0)
        die("%s: %s", BASE_DIR, strerror(errno));
    if (!sparse && !fits(size, free_space(BASE_DIR)))
        die(_("Not enough space: only %s free."), human(free_space(BASE_DIR)));

    init_unfinished = true;
    resize_image(size, sparse);
    if (chmod(IMAGE, 0600) != 0)
        die("%s: %s", IMAGE, strerror(errno));
    run("mkfs.btrfs", "-q", "-K", "-L", "inodebox", IMAGE);
    /*
     * nodiscard keeps reserved space reserved, discard=async returns it with --sparse.
     * nofail: the server boots without the box, too. Services still wait for the mount.
     */
    fstab_set(MOUNT_DIR, fmt("%s %s btrfs loop,noatime,compress=zstd:1,%s,nofail,"
                             "x-systemd.before=local-fs.target,x-inodebox=image 0 0",
                             IMAGE, MOUNT_DIR, sparse ? "discard=async" : "nodiscard"));
    run("mount", MOUNT_DIR);
    init_unfinished = false;
    make_dir(DATA_DIR);
    make_dir(STATE_DIR);
    say(_("Box created: %s (%s)"), IMAGE, human(size));
}

/*
 * Last part of add: the box is mounted over the original. Changes made to the original since the
 * copy are always taken over, because after an interruption it may have been in use for days.
 */
static void finish_add(char *directory, char *marker)
{
    char *under = open_underlying(directory);
    run(RSYNC, "--update", "--", fmt("%s/", under), fmt("%s/", directory));
    empty_dir(under);
    close_underlying();
    remove_file(marker);
}

static void cmd_add(char *directory)
{
    char *name = slug(directory);
    char *data = fmt("%s/%s", DATA_DIR, name);
    char *marker = fmt("%s/add-%s", STATE_DIR, name);

    List boxed = boxed_dirs();
    if (list_has(&boxed, directory)) {
        bool unfinished = exists(marker);
        /* Interrupted before the mount: the copy is complete, so it is safe to go on from there */
        if (!is_mounted(directory) && (!unfinished || run_code("mount", "--", directory) != 0))
            die(_("%s is configured but not mounted. Please run: mount %s"), directory, directory);
        if (!unfinished) {
            say(_("%s is already in the box."), directory);
            return;
        }
        say(_("%s: cleaning up after an interrupted run ..."), directory);
        finish_add(directory, marker);
        return;
    }

    assert_movable(directory);
    uint64_t count = count_inodes(directory), size = count_bytes(directory), free = free_space(MOUNT_DIR);
    if (size > free)
        die(_("%s needs up to %s, but the box has only %s free. See: inodebox suggest %s"),
            directory, human(size), human(free), directory);

    say(_("%s: copying and verifying %ju inodes, %s ..."), directory, (uintmax_t)count, human(size));
    make_dir(data);
    copy_verified(directory, data);

    /* The order matters: the marker allows deleting the original only after a verified copy. */
    remove_file(fmt("%s/remove-%s", STATE_DIR, name)); /* left over from an interrupted run */
    touch(marker);
    run("sync", "-f", MOUNT_DIR);
    fstab_set(directory, fmt("%s %s none bind,nofail,x-systemd.before=local-fs.target,"
                             "x-systemd.requires-mounts-for=%s,x-inodebox=dir 0 0",
                             fstab_encode(data), fstab_encode(directory), MOUNT_DIR));
    if (run_code("mount", "--", directory) != 0) {
        fstab_set(directory, NULL);
        die(_("%s could not be mounted. The original is unchanged."), directory);
    }

    finish_add(directory, marker);
    say(_("%s: done, %ju inodes freed on the host."), directory, (uintmax_t)(count - 1));
}

/* Last part of remove: the directory is complete on the host and no longer in fstab. */
static void finish_remove(char *directory, char *data, char *marker)
{
    if (is_dir(data)) { /* false if only the marker is left */
        run(RSYNC, "--update", "--", fmt("%s/", data), fmt("%s/", directory));
        run("sync", "-f", directory);
        run("rm", "-rf", "--one-file-system", "--", data);
    }
    remove_file(marker);
    say(_("%s: back on the host."), directory);
}

static void cmd_remove(char *directory)
{
    char *name = slug(directory);
    char *data = fmt("%s/%s", DATA_DIR, name);
    char *marker = fmt("%s/remove-%s", STATE_DIR, name);

    List boxed = boxed_dirs();
    if (!list_has(&boxed, directory)) {
        if (!exists(marker) || is_mounted(directory))
            die(_("%s is not in the box."), directory);
        say(_("%s: cleaning up after an interrupted run ..."), directory);
        finish_remove(directory, data, marker);
        return;
    }
    if (!is_mounted(directory))
        die(_("%s is not mounted. Please run: mount %s"), directory, directory);
    if (exists(fmt("%s/add-%s", STATE_DIR, name)))
        die(_("Please finish the interrupted run first: inodebox add %s"), directory);
    if (!is_dir(data))
        die(_("%s is missing, the box does not match fstab."), data);
    uint64_t count = count_inodes(directory);

    say(_("%s: moving %ju inodes back ..."), directory, (uintmax_t)count);
    char *under = open_underlying(directory);
    if (!exists(marker)) {
        if (!is_empty_dir(under))
            die(_("There are hidden files on the host below %s. Please save them first, see README."), directory);
        struct statvfs host = fs_info(under);
        if (host.f_files > 0 && count > host.f_favail)
            die(_("The host does not have %ju free inodes."), (uintmax_t)count);
    }
    touch(marker);
    copy_verified(directory, under);
    close_underlying();
    if (run_code("umount", "--", directory) != 0)
        die(_("%s is still in use. Show processes with: fuser -vm %s. Then run remove again, the directory keeps working until then."), directory, directory);
    fstab_set(directory, NULL);
    finish_remove(directory, data, marker);
}

static void cmd_grow(const List *args)
{
    if (args->count != 1 || args->item[0][0] != '+')
        die(_("Please give the size to add, e.g.: inodebox grow +10G"));
    uint64_t plus = parse_size(args->item[0] + 1), size = image_size() + plus;
    char *options = run("findmnt", "-no", "OPTIONS", "--fstab", "--mountpoint", MOUNT_DIR);
    bool sparse = strstr(options, "nodiscard") == NULL;
    if (!sparse && !fits(plus, free_space(BASE_DIR)))
        die(_("Not enough space: only %s free."), human(free_space(BASE_DIR)));
    resize_image(size, sparse);
    char *device = run("findmnt", "-no", "SOURCE", "--mountpoint", MOUNT_DIR);
    device[strcspn(device, "\n")] = '\0';
    run("losetup", "-c", device);
    run("btrfs", "filesystem", "resize", "max", MOUNT_DIR);
    say(_("New box size: %s"), human(size));
}

/*
 * Works without root, too: then hidden files on the host are not checked, and directories
 * that the user may not read are missing from the numbers.
 */
static void cmd_status(void)
{
    bool root = geteuid() == 0, complete = true;
    List boxed = boxed_dirs(), lines = {0};
    struct statvfs box;
    bool box_known = statvfs(MOUNT_DIR, &box) == 0; /* only root may look into BASE_DIR */
    /* Without the box, its image file and two directories would not use inodes on the host */
    int64_t saved = -3;
    for (size_t i = 0; i < boxed.count; i++) {
        char *directory = boxed.item[i], *output;
        if (!is_mounted(directory)) {
            list_add(&lines, fmt(_("  MISSING     %s (not mounted, please run: mount %s)"), directory, directory));
            continue;
        }
        const char *note = "";
        uint64_t on_host = 1; /* the mount point itself, plus hidden files */
        if (root) {
            char *under = open_underlying(directory);
            if (!is_empty_dir(under))
                note = _("  (warning: hidden files on the host)");
            on_host = count_inodes(under);
            close_underlying();
        }
        if (!box_known)
            box_known = statvfs(directory, &box) == 0;
        if (run_argv(ARGV("du", "--inodes", "-sx", "--", directory), &output, NULL, !root) != 0) {
            note = _("  (incomplete: some directories are not readable)");
            complete = false;
        }
        uint64_t in_box = strtoull(output, NULL, 10); /* 0 if the directory cannot be reached */
        if (in_box > 0)
            saved += (int64_t)in_box - (int64_t)on_host;
        list_add(&lines, fmt("%10s  %s%s", in_box > 0 ? fmt("%ju", (uintmax_t)in_box) : "?", directory, note));
    }
    if (interrupted)
        die(_("Interrupted."));

    if (box_known) {
        uint64_t total = (uint64_t)box.f_blocks * box.f_frsize, free = (uint64_t)box.f_bavail * box.f_frsize;
        say(_("Box:         %s used of %s, %s free"), human(total - free), human(total), human(free));
    } else {
        say(_("Box:         usage is only visible with sudo"));
    }
    say(_("Host inodes: %s"), inode_summary(BASE_DIR));
    say(complete ? _("Saved:       %ju inodes") : _("Saved:       at least %ju inodes"),
        (uintmax_t)(saved > 0 ? saved : 0));
    for (size_t i = 0; i < lines.count; i++)
        say("%s", lines.item[i]);
    if (!root && lines.count > 0)
        say(_("Hidden files on the host are only checked with sudo."));
}

/* ------------------------------------------------------------ help */

/* Number of terminal columns, so that umlauts and accents do not break the alignment */
static int display_width(const char *text)
{
    wchar_t wide[256];
    size_t length = mbstowcs(wide, text, 256);
    int width = length < 256 ? wcswidth(wide, length) : -1;
    return width >= 0 ? width : (int)strlen(text);
}

static void print_section(const char *title, const HelpRow *rows, bool bold)
{
    int column = 0;
    for (const HelpRow *row = rows; row->syntax != NULL; row++) {
        int width = display_width(_(row->syntax));
        column = width > column ? width : column;
    }
    printf("\n%s%s%s\n", bold ? "\033[1m" : "", title, bold ? "\033[0m" : "");
    for (const HelpRow *row = rows; row->syntax != NULL; row++) {
        const char *syntax = _(row->syntax);
        char *text = fmt("%s", _(row->text)), *line = strsep(&text, "\n");
        printf("  %s%*s  %s\n", syntax, column - display_width(syntax), "", line);
        while ((line = strsep(&text, "\n")) != NULL)
            printf("  %*s  %s\n", column, "", line);
    }
}

static void print_help(void)
{
    const char *term = getenv("TERM"), *no_color = getenv("NO_COLOR");
    bool bold = isatty(STDOUT_FILENO) && term != NULL && strcmp(term, "dumb") != 0
                && (no_color == NULL || no_color[0] == '\0');
    printf("%sinodebox %s%s - %s\n", bold ? "\033[1m" : "", VERSION, bold ? "\033[0m" : "",
           _("move directories with many files into one image file"));
    printf("\n%s%s%s\n  inodebox %s\n", bold ? "\033[1m" : "", _("Usage:"), bold ? "\033[0m" : "",
           _("COMMAND [ARGUMENTS]"));
    print_section(_("Commands:"), HELP_COMMANDS, bold);
    print_section(_("Options:"), HELP_OPTIONS, bold);
    print_section(_("Examples:"), HELP_EXAMPLES, bold);
    printf("\n%s\n", _("Sizes: M, G or T, for example 512M or 20G. All commands except scan and status need root."));
}

/* ------------------------------------------------------------ main */

static void cleanup(void)
{
    if (under_mounted)
        close_underlying();
    if (init_unfinished) {
        init_unfinished = false; /* in case fstab_set() itself exits */
        if (is_mounted(MOUNT_DIR))
            run_code("umount", MOUNT_DIR);
        unlink(IMAGE);
        fstab_set(MOUNT_DIR, NULL);
    }
}

static void require_program(const char *program, const char *package)
{
    char *rest = fmt("%s", getenv("PATH")), *dir;
    while ((dir = strsep(&rest, ":")) != NULL)
        if (access(fmt("%s/%s", dir, program), X_OK) == 0)
            return;
    die(_("%s is missing. Please run: apt install %s"), program, package);
}

static bool is_help_option(const char *text)
{
    return strcmp(text, "-h") == 0 || strcmp(text, "--help") == 0;
}

int main(int argc, char **argv)
{
    static const char *const commands[] = {"scan", "suggest", "init", "add", "remove", "grow", "status", NULL};
    /* Only the language, numbers stay independent of the locale */
    setlocale(LC_CTYPE, "");
    setlocale(LC_MESSAGES, "");
    bindtextdomain("inodebox", LOCALEDIR);
    textdomain("inodebox");

    const char *command = argc > 1 ? argv[1] : "help";
    if (strcmp(command, "-v") == 0 || strcmp(command, "--version") == 0) {
        puts("inodebox " VERSION);
        return 0;
    }
    bool known = false;
    for (size_t i = 0; commands[i] != NULL; i++)
        known |= strcmp(command, commands[i]) == 0;
    bool help = strcmp(command, "help") == 0 || is_help_option(command);
    if (help || (known && argc > 2 && is_help_option(argv[2]))) {
        print_help();
        return 0;
    }
    if (!known)
        die(_("Unknown command: %s. Show the help with: inodebox --help"), command);
    List args = {0};
    for (int i = 2; i < argc; i++)
        list_add(&args, argv[i]);

    /* On Debian, "su" without "-" leaves the sbin directories out of the search path */
    const char *path = getenv("PATH");
    setenv("PATH", fmt("%s:/usr/sbin:/sbin", path != NULL ? path : "/usr/bin:/bin"), 1);
    struct sigaction action = {.sa_handler = on_signal};
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    umask(077);

    if (strcmp(command, "scan") == 0) {
        cmd_scan(&args);
        return 0;
    }
    if (strcmp(command, "status") == 0 && geteuid() != 0) {
        require_box();
        cmd_status();
        return 0;
    }
    if (geteuid() != 0)
        die(_("Please run as root (sudo)."));
    require_program("mkfs.btrfs", "btrfs-progs");
    require_program("rsync", "rsync");

    /* Without O_CLOEXEC: helpers such as rsync keep the lock if this process is killed */
    int lock = open(LOCK_FILE, O_WRONLY | O_CREAT, 0600);
    if (lock < 0)
        die("%s: %s", LOCK_FILE, strerror(errno));
    if (flock(lock, LOCK_EX | LOCK_NB) != 0)
        die(_("inodebox is already running."));
    atexit(cleanup);

    bool suggest = strcmp(command, "suggest") == 0, add = strcmp(command, "add") == 0;
    if (strcmp(command, "init") == 0) {
        cmd_init(&args);
        return 0;
    }
    if (!suggest)
        require_box();
    if (strcmp(command, "grow") == 0) {
        cmd_grow(&args);
    } else if (strcmp(command, "status") == 0) {
        cmd_status();
    } else {
        List dirs = {0};
        for (size_t i = 0; i < args.count; i++)
            list_add(&dirs, checked_dir(args.item[i]));
        if (dirs.count == 0)
            die(_("Please give at least one directory: inodebox %s DIR"), command);
        if (chdir("/") != 0) /* otherwise, running from inside the directory would block unmounting */
            die("/: %s", strerror(errno));
        if (suggest)
            cmd_suggest(&dirs);
        for (size_t i = 0; !suggest && i < dirs.count; i++)
            (add ? cmd_add : cmd_remove)(dirs.item[i]);
    }
    return 0;
}
