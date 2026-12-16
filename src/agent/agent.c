#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "../clip_io.h"
#include "agent.h"

/* Элементов в одной передаче и глубина вложенности. */
#define MAX_ENTRIES 200000
#define MAX_DEPTH 64
#define MAX_REL_PATH 3800
/* Подтверждение записанного не реже этого. */
#define ACK_BYTES (256 * 1024)
/* Запас свободного места на хосте сверх размера передачи. */
#define SPACE_RESERVE (64ULL * 1024 * 1024)
/* Сколько каталогов принятых передач хранить (вставка может ещё идти). */
#define KEEP_TRANSFERS 2
/* Первое содержимое буфера после запуска - то, что уже было: клиентам не отправляется. */
#define QUIET_START_MS 1500

static int link_fd = CLIP_AGENT_FD;
static pthread_mutex_t link_lock = PTHREAD_MUTEX_INITIALIZER;
static const struct clip_backend *backend;
static long long quiet_until;
static int debug_enabled;
static char base_dir[PATH_MAX];

/* Последнее содержимое буфера в любую сторону: повтор (менеджер буфера сеанса,
   своё же) клиентам не отправляется. */
static char *last_text;
static size_t last_text_len;
static char *last_uris;
static size_t last_uris_len;
static int offer_has_files;

/* Файлы в буфере сеанса. */
static pthread_mutex_t offer_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t offer_id;
static char **offer_paths;
static int offer_count;

void agent_log(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fprintf(stderr, "kmsvnc-clipboard: ");
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
}

void agent_debug(const char *format, ...)
{
    if (!debug_enabled) return;
    va_list args;
    va_start(args, format);
    fprintf(stderr, "kmsvnc-clipboard: ");
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
}

long long agent_now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

int agent_write_fd(int fd, const char *data, size_t len, int timeout_ms)
{
    long long deadline = agent_now_ms() + timeout_ms;
    int flags = fcntl(fd, F_GETFL);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    while (len) {
        ssize_t done = write(fd, data, len);
        if (done > 0) {
            data += done;
            len -= (size_t)done;
            continue;
        }
        if (done < 0 && errno == EINTR) continue;
        if (done < 0 && errno != EAGAIN) return -1;
        int left = (int)(deadline - agent_now_ms());
        if (left <= 0) return -1;
        struct pollfd pfd = { fd, POLLOUT, 0 };
        if (poll(&pfd, 1, left) <= 0) return -1;
    }
    return 0;
}

static int send_json(struct json_object *object)
{
    return clip_write_json(link_fd, &link_lock, object);
}

static struct json_object *message_x(const char *type, uint32_t x)
{
    struct json_object *object = clip_json_message(type);
    json_object_object_add(object, "x", json_object_new_int64(x));
    return object;
}

static void send_error(uint32_t x, const char *code, const char *path, int err)
{
    struct json_object *object = message_x("error", x);
    json_object_object_add(object, "code", json_object_new_string(code));
    if (path) json_object_object_add(object, "path", json_object_new_string(path));
    if (err) json_object_object_add(object, "detail", json_object_new_string(strerror(err)));
    agent_log("transfer %u: %s %s %s", (unsigned)x, code, path ? path : "", err ? strerror(err) : "");
    send_json(object);
}

/* ---- Список файлов text/uri-list ---- */

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Путь из file:// (хост пустой или localhost); NULL - не локальный файл. */
static char *uri_path(const char *uri, size_t len)
{
    if (len < 8 || strncmp(uri, "file://", 7)) return NULL;
    const char *p = uri + 7, *end = uri + len;
    const char *slash = memchr(p, '/', (size_t)(end - p));
    if (!slash) return NULL;
    size_t host = (size_t)(slash - p);
    if (host && !(host == 9 && !strncmp(p, "localhost", 9))) return NULL;
    char *path = malloc((size_t)(end - slash) + 1);
    if (!path) return NULL;
    size_t used = 0;
    for (const char *q = slash; q < end; q++) {
        if (*q == '%' && end - q >= 3 && hex_value(q[1]) >= 0 && hex_value(q[2]) >= 0) {
            path[used++] = (char)(hex_value(q[1]) * 16 + hex_value(q[2]));
            q += 2;
        } else {
            path[used++] = *q;
        }
    }
    path[used] = 0;
    if (strlen(path) != used || used >= PATH_MAX) {
        free(path);
        return NULL;
    }
    return path;
}

/* Пути локальных файлов из text/uri-list; возвращает их число. */
static int parse_uris(const char *uris, size_t len, char ***paths_out)
{
    char **paths = NULL;
    int count = 0;
    for (size_t pos = 0; pos < len;) {
        size_t end = pos;
        while (end < len && uris[end] != '\n' && uris[end] != '\r') end++;
        if (end > pos && uris[pos] != '#') {
            char *path = uri_path(uris + pos, end - pos);
            if (path) {
                char **grown = realloc(paths, sizeof(char *) * (size_t)(count + 1));
                if (!grown) {
                    free(path);
                    break;
                }
                paths = grown;
                paths[count++] = path;
            }
        }
        pos = end;
        while (pos < len && (uris[pos] == '\n' || uris[pos] == '\r')) pos++;
    }
    *paths_out = paths;
    return count;
}

int agent_uris_have_files(const char *uris, size_t len)
{
    char **paths;
    int count = parse_uris(uris, len, &paths);
    for (int n = 0; n < count; n++) free(paths[n]);
    free(paths);
    return count > 0;
}

static void free_paths(char **paths, int count)
{
    for (int n = 0; n < count; n++) free(paths[n]);
    free(paths);
}

static char **copy_paths(char **paths, int count)
{
    char **copy = calloc((size_t)count + 1, sizeof(char *));
    if (!copy) return NULL;
    for (int n = 0; n < count; n++) {
        copy[n] = strdup(paths[n]);
        if (!copy[n]) {
            free_paths(copy, n);
            return NULL;
        }
    }
    return copy;
}

/* ---- Обход файлов ---- */

struct walk_entry {
    char *abs;
    char *rel;
    int dir;
    uint64_t size;
    uint32_t mode;
    int64_t mtime;
};

struct walk_list {
    struct walk_entry *items;
    size_t count, capacity;
    uint64_t bytes;
    uint64_t files, dirs;
    const char *error;      /* код ошибки */
    char error_path[PATH_MAX];
    int error_errno;
    volatile int *cancel;
};

static void walk_free(struct walk_list *list)
{
    for (size_t n = 0; n < list->count; n++) {
        free(list->items[n].abs);
        free(list->items[n].rel);
    }
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int walk_fail(struct walk_list *list, const char *code, const char *path, int err)
{
    list->error = code;
    snprintf(list->error_path, sizeof(list->error_path), "%s", path ? path : "");
    list->error_errno = err;
    return -1;
}

static int walk_add(struct walk_list *list, const char *abs, const char *rel, const struct stat *info)
{
    if (list->count >= MAX_ENTRIES) return walk_fail(list, "too_many", abs, 0);
    if (strlen(rel) > MAX_REL_PATH) return walk_fail(list, "long_path", abs, 0);
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2 : 64;
        struct walk_entry *grown = realloc(list->items, capacity * sizeof(*grown));
        if (!grown) return walk_fail(list, "memory", abs, ENOMEM);
        list->items = grown;
        list->capacity = capacity;
    }
    struct walk_entry *entry = &list->items[list->count];
    entry->abs = strdup(abs);
    entry->rel = strdup(rel);
    if (!entry->abs || !entry->rel) {
        free(entry->abs);
        free(entry->rel);
        return walk_fail(list, "memory", abs, ENOMEM);
    }
    entry->dir = S_ISDIR(info->st_mode);
    entry->size = entry->dir ? 0 : (uint64_t)info->st_size;
    entry->mode = info->st_mode & 07777;
    entry->mtime = info->st_mtim.tv_sec;
    list->count++;
    if (entry->dir) {
        list->dirs++;
    } else {
        list->files++;
        list->bytes += entry->size;
    }
    return 0;
}

static int walk_dir(struct walk_list *list, const char *abs, const char *rel, int depth)
{
    if (list->cancel && *list->cancel) return walk_fail(list, "cancelled", NULL, 0);
    if (depth > MAX_DEPTH) return walk_fail(list, "too_deep", abs, 0);
    DIR *dir = opendir(abs);
    if (!dir) return walk_fail(list, "read", abs, errno);
    struct dirent *item;
    int result = 0;
    while (!result && (item = readdir(dir))) {
        if (!strcmp(item->d_name, ".") || !strcmp(item->d_name, "..")) continue;
        char child_abs[PATH_MAX], child_rel[PATH_MAX];
        if (snprintf(child_abs, sizeof(child_abs), "%s/%s", abs, item->d_name) >= (int)sizeof(child_abs) ||
            snprintf(child_rel, sizeof(child_rel), "%s/%s", rel, item->d_name) >= (int)sizeof(child_rel)) {
            result = walk_fail(list, "long_path", abs, 0);
            break;
        }
        struct stat info;
        if (lstat(child_abs, &info)) {
            result = walk_fail(list, "read", child_abs, errno);
            break;
        }
        if (S_ISLNK(info.st_mode)) {
            /* Ссылка внутри каталога: файл копируется, каталог - нет (петли). */
            if (stat(child_abs, &info) || !S_ISREG(info.st_mode)) continue;
        }
        if (S_ISREG(info.st_mode)) {
            result = walk_add(list, child_abs, child_rel, &info);
        } else if (S_ISDIR(info.st_mode)) {
            result = walk_add(list, child_abs, child_rel, &info);
            if (!result) result = walk_dir(list, child_abs, child_rel, depth + 1);
        }
    }
    closedir(dir);
    return result;
}

/* Имя верхнего уровня: последний компонент пути. */
static const char *base_name(const char *path, char *buffer, size_t capacity)
{
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') len--;
    size_t start = len;
    while (start > 0 && path[start - 1] != '/') start--;
    size_t size = len - start;
    if (!size || size >= capacity) return NULL;
    memcpy(buffer, path + start, size);
    buffer[size] = 0;
    return buffer;
}

static int walk_paths(char **paths, int count, struct walk_list *list)
{
    for (int n = 0; n < count; n++) {
        char name[NAME_MAX + 1];
        if (!base_name(paths[n], name, sizeof(name)) || !strcmp(name, "/")) continue;
        struct stat info;
        if (stat(paths[n], &info)) return walk_fail(list, "read", paths[n], errno);
        if (S_ISREG(info.st_mode)) {
            if (walk_add(list, paths[n], name, &info)) return -1;
        } else if (S_ISDIR(info.st_mode)) {
            if (walk_add(list, paths[n], name, &info) || walk_dir(list, paths[n], name, 1)) return -1;
        }
    }
    return 0;
}

/* ---- Файлы с хоста ---- */

struct offer_job {
    uint32_t id;
    char **paths;
    int count;
};

static void *offer_thread(void *arg)
{
    struct offer_job *job = arg;
    struct walk_list list = { 0 };
    walk_paths(job->paths, job->count, &list);
    pthread_mutex_lock(&offer_lock);
    int current = job->id == offer_id;
    pthread_mutex_unlock(&offer_lock);
    if (current) {
        char name[NAME_MAX + 1] = "";
        if (job->count) base_name(job->paths[0], name, sizeof(name));
        struct json_object *object = clip_json_message("offer");
        json_object_object_add(object, "id", json_object_new_int64(job->id));
        json_object_object_add(object, "files", json_object_new_int64((int64_t)list.files));
        json_object_object_add(object, "dirs", json_object_new_int64((int64_t)list.dirs));
        json_object_object_add(object, "bytes", json_object_new_int64((int64_t)list.bytes));
        json_object_object_add(object, "items", json_object_new_int64(job->count));
        json_object_object_add(object, "name", json_object_new_string(name));
        if (list.error) json_object_object_add(object, "error", json_object_new_string(list.error));
        agent_debug("offer %u: %llu files, %llu dirs, %llu bytes", (unsigned)job->id,
                    (unsigned long long)list.files, (unsigned long long)list.dirs, (unsigned long long)list.bytes);
        send_json(object);
    }
    walk_free(&list);
    free_paths(job->paths, job->count);
    free(job);
    return NULL;
}

static void start_detached(void *(*routine)(void *), void *arg)
{
    pthread_t thread;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    /* Поток не создался: работа выполняется сразу (редкий случай). */
    if (pthread_create(&thread, &attributes, routine, arg)) routine(arg);
    pthread_attr_destroy(&attributes);
}

struct fetch_job {
    uint32_t x;
    char **paths;
    int count;
    volatile int cancel;
};

static pthread_mutex_t fetch_lock = PTHREAD_MUTEX_INITIALIZER;
static struct fetch_job *fetch_current;

static void *fetch_thread(void *arg)
{
    struct fetch_job *job = arg;
    struct walk_list list = { 0 };
    list.cancel = &job->cancel;
    char *buffer = malloc(CLIP_CHUNK);
    if (!buffer) {
        send_error(job->x, "memory", NULL, ENOMEM);
        goto out;
    }
    if (walk_paths(job->paths, job->count, &list)) {
        if (!job->cancel) send_error(job->x, list.error, list.error_path, list.error_errno);
        goto out;
    }
    struct json_object *start = message_x("start", job->x);
    json_object_object_add(start, "files", json_object_new_int64((int64_t)list.files));
    json_object_object_add(start, "dirs", json_object_new_int64((int64_t)list.dirs));
    json_object_object_add(start, "bytes", json_object_new_int64((int64_t)list.bytes));
    if (send_json(start)) goto out;
    for (size_t n = 0; n < list.count && !job->cancel; n++) {
        struct walk_entry *entry = &list.items[n];
        int fd = -1;
        if (!entry->dir) {
            fd = open(entry->abs, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
            struct stat info;
            if (fd < 0 || fstat(fd, &info) || !S_ISREG(info.st_mode)) {
                int err = fd < 0 ? errno : EINVAL;
                if (fd >= 0) close(fd);
                send_error(job->x, "read", entry->abs, err);
                goto out;
            }
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
        }
        struct json_object *object = message_x("entry", job->x);
        json_object_object_add(object, "path", json_object_new_string(entry->rel));
        json_object_object_add(object, "dir", json_object_new_boolean(entry->dir));
        json_object_object_add(object, "size", json_object_new_int64((int64_t)entry->size));
        json_object_object_add(object, "mode", json_object_new_int64(entry->mode));
        json_object_object_add(object, "mtime", json_object_new_int64(entry->mtime));
        if (send_json(object)) {
            if (fd >= 0) close(fd);
            goto out;
        }
        uint64_t left = entry->size;
        while (fd >= 0 && left && !job->cancel) {
            size_t want = left < CLIP_CHUNK ? (size_t)left : CLIP_CHUNK;
            ssize_t got = read(fd, buffer, want);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) {
                /* Файл стал короче, чем при обходе: размер в entry уже отправлен. */
                close(fd);
                send_error(job->x, got < 0 ? "read" : "changed", entry->abs, got < 0 ? errno : 0);
                goto out;
            }
            if (clip_write_frame(link_fd, &link_lock, CLIP_FRAME_DATA, job->x, buffer, (size_t)got)) {
                close(fd);
                goto out;
            }
            left -= (uint64_t)got;
        }
        if (fd >= 0) close(fd);
    }
    if (!job->cancel) send_json(message_x("done", job->x));
out:
    free(buffer);
    walk_free(&list);
    pthread_mutex_lock(&fetch_lock);
    if (fetch_current == job) fetch_current = NULL;
    pthread_mutex_unlock(&fetch_lock);
    free_paths(job->paths, job->count);
    free(job);
    return NULL;
}

static void handle_fetch(uint32_t x, int64_t id)
{
    pthread_mutex_lock(&offer_lock);
    char **paths = id == offer_id && offer_count ? copy_paths(offer_paths, offer_count) : NULL;
    int count = paths ? offer_count : 0;
    pthread_mutex_unlock(&offer_lock);
    if (!paths) {
        send_error(x, "changed", NULL, 0);
        return;
    }
    pthread_mutex_lock(&fetch_lock);
    if (fetch_current) {
        pthread_mutex_unlock(&fetch_lock);
        free_paths(paths, count);
        send_error(x, "busy", NULL, 0);
        return;
    }
    struct fetch_job *job = calloc(1, sizeof(*job));
    if (!job) {
        pthread_mutex_unlock(&fetch_lock);
        free_paths(paths, count);
        send_error(x, "memory", NULL, ENOMEM);
        return;
    }
    job->x = x;
    job->paths = paths;
    job->count = count;
    fetch_current = job;
    pthread_mutex_unlock(&fetch_lock);
    start_detached(fetch_thread, job);
}

/* ---- Файлы на хост ---- */

struct push_job {
    uint32_t x;
    char dir[PATH_MAX];
    int dirfd;
    char **tops;
    int top_count;
    int fd;
    char rel[PATH_MAX];
    uint64_t remaining;
    int64_t mtime;
    uint64_t written, acked;
};

static struct push_job *push;

static int remove_entry(const char *path, const struct stat *info, int flag, struct FTW *ftw)
{
    (void)info;
    (void)ftw;
    if (flag == FTW_DP || flag == FTW_D) rmdir(path);
    else unlink(path);
    return 0;
}

static void remove_tree(const char *path)
{
    nftw(path, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
}

static int make_base_dir(void)
{
    const char *cache = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    char parent[PATH_MAX];
    if (cache && cache[0] == '/') snprintf(parent, sizeof(parent), "%s", cache);
    else if (home && home[0] == '/') snprintf(parent, sizeof(parent), "%s/.cache", home);
    else return -1;
    mkdir(parent, 0700);
    if (snprintf(base_dir, sizeof(base_dir), "%s/kmsvnc-clipboard", parent) >= (int)sizeof(base_dir)) return -1;
    if (mkdir(base_dir, 0700) && errno != EEXIST) return -1;
    struct stat info;
    if (lstat(base_dir, &info) || !S_ISDIR(info.st_mode)) return -1;
    return 0;
}

/* Удалить каталоги передач, кроме keep новейших. */
static void prune_transfers(int keep)
{
    DIR *dir = opendir(base_dir);
    if (!dir) return;
    struct item { char name[NAME_MAX + 1]; time_t mtime; } items[64];
    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) && count < 64) {
        if (entry->d_name[0] == '.') continue;
        char path[PATH_MAX];
        struct stat info;
        snprintf(path, sizeof(path), "%s/%s", base_dir, entry->d_name);
        if (lstat(path, &info) || !S_ISDIR(info.st_mode)) continue;
        snprintf(items[count].name, sizeof(items[count].name), "%s", entry->d_name);
        items[count].mtime = info.st_mtime;
        count++;
    }
    closedir(dir);
    for (int n = 0; n < count; n++) {
        int newer = 0;
        for (int m = 0; m < count; m++)
            if (items[m].mtime > items[n].mtime || (items[m].mtime == items[n].mtime && strcmp(items[m].name, items[n].name) > 0)) newer++;
        if (newer >= keep) {
            char path[PATH_MAX];
            snprintf(path, sizeof(path), "%s/%s", base_dir, items[n].name);
            remove_tree(path);
        }
    }
}

static void push_free(int remove)
{
    if (!push) return;
    if (push->fd >= 0) close(push->fd);
    if (push->dirfd >= 0) close(push->dirfd);
    if (remove) remove_tree(push->dir);
    for (int n = 0; n < push->top_count; n++) free(push->tops[n]);
    free(push->tops);
    free(push);
    push = NULL;
}

static void push_fail(const char *code, const char *path, int err)
{
    if (!push) return;
    send_error(push->x, code, path, err);
    push_free(1);
}

/* Относительный путь клиента: без абсолютных путей, «..», пустых частей. */
static int valid_relative(const char *path)
{
    size_t len = strlen(path);
    if (!len || len > MAX_REL_PATH || path[0] == '/') return 0;
    int depth = 0;
    for (const char *part = path; *part;) {
        const char *end = strchr(part, '/');
        size_t size = end ? (size_t)(end - part) : strlen(part);
        if (!size || size > NAME_MAX || (size == 1 && part[0] == '.') || (size == 2 && !strncmp(part, "..", 2))) return 0;
        if (++depth > MAX_DEPTH) return 0;
        if (!end) break;
        part = end + 1;
        if (!*part) return 0;
    }
    return 1;
}

static void handle_push(uint32_t x, struct json_object *object)
{
    if (push) {
        send_error(x, "busy", NULL, 0);
        return;
    }
    int64_t bytes = clip_json_int(object, "bytes", 0);
    struct statvfs space;
    if (!statvfs(base_dir, &space) && bytes > 0 &&
        (uint64_t)bytes + SPACE_RESERVE > (uint64_t)space.f_bavail * space.f_frsize) {
        send_error(x, "space", base_dir, ENOSPC);
        return;
    }
    push = calloc(1, sizeof(*push));
    if (!push) {
        send_error(x, "memory", NULL, ENOMEM);
        return;
    }
    push->x = x;
    push->fd = -1;
    push->dirfd = -1;
    snprintf(push->dir, sizeof(push->dir), "%s/XXXXXX", base_dir);
    if (!mkdtemp(push->dir)) {
        int err = errno;
        free(push);
        push = NULL;
        send_error(x, "write", base_dir, err);
        return;
    }
    push->dirfd = open(push->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (push->dirfd < 0) push_fail("write", push->dir, errno);
}

/* Создать каталоги до последнего компонента rel. */
static int make_parents(const char *rel)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s", rel);
    for (char *slash = strchr(path, '/'); slash; slash = strchr(slash + 1, '/')) {
        *slash = 0;
        if (mkdirat(push->dirfd, path, 0755) && errno != EEXIST) return -1;
        *slash = '/';
    }
    return 0;
}

static void finish_file(void)
{
    if (push->fd < 0) return;
    struct timespec times[2] = { { 0, UTIME_OMIT }, { push->mtime, 0 } };
    if (push->mtime > 0) futimens(push->fd, times);
    if (close(push->fd)) {
        push->fd = -1;
        push_fail("write", push->rel, errno);
        return;
    }
    push->fd = -1;
}

static void send_ack(void)
{
    struct json_object *object = message_x("ack", push->x);
    json_object_object_add(object, "bytes", json_object_new_int64((int64_t)push->written));
    push->acked = push->written;
    send_json(object);
}

static void handle_entry(struct json_object *object)
{
    if (push->fd >= 0) {
        push_fail("protocol", push->rel, 0);
        return;
    }
    const char *path = clip_json_string(object, "path");
    if (!path || !valid_relative(path)) {
        push_fail("protocol", path, 0);
        return;
    }
    int dir = clip_json_bool(object, "dir");
    int64_t size = clip_json_int(object, "size", 0);
    int64_t mode = clip_json_int(object, "mode", dir ? 0755 : 0644) & 0777;
    if (size < 0) {
        push_fail("protocol", path, 0);
        return;
    }
    /* Верхний уровень - то, что окажется в буфере. */
    char top[NAME_MAX + 1];
    size_t top_len = strcspn(path, "/");
    memcpy(top, path, top_len);
    top[top_len] = 0;
    int known = 0;
    for (int n = 0; n < push->top_count && !known; n++) known = !strcmp(push->tops[n], top);
    if (!known) {
        char **grown = realloc(push->tops, sizeof(char *) * (size_t)(push->top_count + 1));
        if (!grown || !(grown[push->top_count] = strdup(top))) {
            if (grown) push->tops = grown;
            push_fail("memory", NULL, ENOMEM);
            return;
        }
        push->tops = grown;
        push->top_count++;
    }
    if (make_parents(path)) {
        push_fail("write", path, errno);
        return;
    }
    snprintf(push->rel, sizeof(push->rel), "%s", path);
    if (dir) {
        if (mkdirat(push->dirfd, path, (mode_t)(mode | 0700)) && errno != EEXIST) push_fail("write", path, errno);
        return;
    }
    push->fd = openat(push->dirfd, path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, (mode_t)(mode | 0600));
    if (push->fd < 0) {
        push_fail("write", path, errno);
        return;
    }
    push->remaining = (uint64_t)size;
    push->mtime = clip_json_int(object, "mtime", 0);
    if (!size) {
        finish_file();
        if (push) send_ack();
    }
}

static void handle_data(uint32_t x, const char *data, size_t len)
{
    if (!push || push->x != x) return;
    if (push->fd < 0 || len > push->remaining) {
        push_fail("protocol", push->rel, 0);
        return;
    }
    if (clip_write_all(push->fd, data, len)) {
        push_fail("write", push->rel, errno);
        return;
    }
    push->remaining -= len;
    push->written += len;
    if (!push->remaining) finish_file();
    if (push && (!push->remaining || push->written - push->acked >= ACK_BYTES)) send_ack();
}

/* Процентное кодирование пути для file://. */
static int append_uri(char **out, size_t *len, size_t *capacity, const char *path)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t need = *len + 8 + strlen(path) * 3 + 3;
    if (need > *capacity) {
        size_t capacity_new = need * 2;
        char *grown = realloc(*out, capacity_new);
        if (!grown) return -1;
        *out = grown;
        *capacity = capacity_new;
    }
    *len += (size_t)sprintf(*out + *len, "file://");
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("/-._~", *p)) {
            (*out)[(*len)++] = (char)*p;
        } else {
            (*out)[(*len)++] = '%';
            (*out)[(*len)++] = hex[*p >> 4];
            (*out)[(*len)++] = hex[*p & 15];
        }
    }
    (*out)[(*len)++] = '\r';
    (*out)[(*len)++] = '\n';
    (*out)[*len] = 0;
    return 0;
}

static void handle_done(void)
{
    if (push->fd >= 0 || !push->top_count) {
        push_fail("protocol", push->rel, 0);
        return;
    }
    char *uris = NULL, *plain = NULL;
    size_t uris_len = 0, uris_capacity = 0, plain_len = 0, plain_capacity = 0;
    for (int n = 0; n < push->top_count; n++) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", push->dir, push->tops[n]);
        size_t need = plain_len + strlen(path) + 2;
        if (need > plain_capacity) {
            char *grown = realloc(plain, need * 2);
            if (!grown) break;
            plain = grown;
            plain_capacity = need * 2;
        }
        plain_len += (size_t)sprintf(plain + plain_len, "%s%s", n ? "\n" : "", path);
        if (append_uri(&uris, &uris_len, &uris_capacity, path)) break;
    }
    if (!uris || !plain) {
        free(uris);
        free(plain);
        push_fail("memory", NULL, ENOMEM);
        return;
    }
    backend->set_files(uris, uris_len, plain, plain_len);
    /* Своё содержимое: менеджер буфера сеанса, повторивший его, - не новое копирование. */
    free(last_uris);
    last_uris = uris;
    last_uris_len = uris_len;
    free(last_text);
    last_text = NULL;
    last_text_len = 0;
    free(plain);
    agent_debug("push %u: %d items in %s", (unsigned)push->x, push->top_count, push->dir);
    send_json(message_x("pushed", push->x));
    push_free(0);
    prune_transfers(KEEP_TRANSFERS);
}

/* ---- Буфер сеанса ---- */

static int same(const char *a, size_t a_len, const char *b, size_t b_len)
{
    return a && a_len == b_len && !memcmp(a, b, a_len);
}

static char *copy_bytes(const char *data, size_t len)
{
    char *copy = malloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, data, len);
    copy[len] = 0;
    return copy;
}

void agent_selection(const char *text, size_t text_len, const char *uris, size_t uris_len)
{
    int quiet = agent_now_ms() < quiet_until;
    if (uris && uris_len) {
        if (same(last_uris, last_uris_len, uris, uris_len)) return;
        free(last_uris);
        last_uris = copy_bytes(uris, uris_len);
        last_uris_len = last_uris ? uris_len : 0;
        free(last_text);
        last_text = NULL;
        last_text_len = 0;
        char **paths;
        int count = parse_uris(uris, uris_len, &paths);
        if (!count) return;
        struct offer_job *job = calloc(1, sizeof(*job));
        pthread_mutex_lock(&offer_lock);
        offer_id++;
        free_paths(offer_paths, offer_count);
        offer_paths = paths;
        offer_count = count;
        if (job) {
            job->id = offer_id;
            job->paths = copy_paths(paths, count);
            job->count = job->paths ? count : 0;
        }
        pthread_mutex_unlock(&offer_lock);
        offer_has_files = 1;
        if (job && job->paths && !quiet) {
            start_detached(offer_thread, job);
        } else if (job) {
            free_paths(job->paths, job->count);
            free(job);
        }
        return;
    }
    if (!text || !text_len) return;
    if (same(last_text, last_text_len, text, text_len)) return;
    free(last_text);
    last_text = copy_bytes(text, text_len);
    last_text_len = last_text ? text_len : 0;
    free(last_uris);
    last_uris = NULL;
    last_uris_len = 0;
    if (offer_has_files) {
        /* Файлов в буфере больше нет: окно забывает прежнее предложение. */
        offer_has_files = 0;
        pthread_mutex_lock(&offer_lock);
        uint32_t id = ++offer_id;
        free_paths(offer_paths, offer_count);
        offer_paths = NULL;
        offer_count = 0;
        pthread_mutex_unlock(&offer_lock);
        if (!quiet) {
            struct json_object *object = clip_json_message("offer");
            json_object_object_add(object, "id", json_object_new_int64(id));
            json_object_object_add(object, "files", json_object_new_int64(0));
            send_json(object);
        }
    }
    if (quiet || !clip_utf8_valid(text, text_len)) return;
    size_t len = clip_utf8_prefix(text, text_len, CLIP_MAX_TEXT);
    agent_debug("host text, %zu bytes", len);
    clip_write_frame(link_fd, &link_lock, CLIP_FRAME_TEXT, 0, text, len);
}

/* Текст клиента в буфер сеанса. */
static void client_text(const char *text, size_t len)
{
    if (!len || !clip_utf8_valid(text, len)) return;
    free(last_text);
    last_text = copy_bytes(text, len);
    last_text_len = last_text ? len : 0;
    free(last_uris);
    last_uris = NULL;
    last_uris_len = 0;
    agent_debug("client text, %zu bytes", len);
    backend->set_text(text, len);
}

/* ---- Связь с kmsvnc ---- */

static int handle_link(void)
{
    struct clip_frame frame;
    int result = clip_read_frame(link_fd, &frame);
    if (result <= 0) return result;
    if (frame.type == CLIP_FRAME_TEXT) {
        client_text(frame.data, frame.len);
    } else if (frame.type == CLIP_FRAME_DATA) {
        handle_data(frame.xfer, frame.data, frame.len);
    } else if (frame.type == CLIP_FRAME_JSON) {
        struct json_object *object = json_tokener_parse(frame.data);
        const char *type = object ? clip_json_string(object, "t") : NULL;
        int64_t x64 = clip_json_int(object, "x", 0);
        uint32_t x = x64 > 0 && x64 <= UINT32_MAX ? (uint32_t)x64 : 0;
        if (type && x) {
            if (!strcmp(type, "fetch")) {
                handle_fetch(x, clip_json_int(object, "id", -1));
            } else if (!strcmp(type, "push")) {
                handle_push(x, object);
            } else if (!strcmp(type, "entry") && push && push->x == x) {
                handle_entry(object);
            } else if (!strcmp(type, "done") && push && push->x == x) {
                handle_done();
            } else if (!strcmp(type, "cancel")) {
                if (push && push->x == x) push_free(1);
                pthread_mutex_lock(&fetch_lock);
                if (fetch_current && fetch_current->x == x) fetch_current->cancel = 1;
                pthread_mutex_unlock(&fetch_lock);
            }
        }
        if (object) json_object_put(object);
    }
    free(frame.data);
    return 1;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stderr, NULL, _IOLBF, 0);
    debug_enabled = getenv("KMSVNC_CLIPBOARD_DEBUG") != NULL;
    struct stat info;
    if (fstat(link_fd, &info) || !S_ISSOCK(info.st_mode)) {
        agent_log("run by kmsvnc only (fd %d is not a socket)", link_fd);
        return 2;
    }
    if (make_base_dir()) {
        agent_log("no cache directory for received files");
        return 1;
    }
    /* Каталоги прежних запусков: вставлять из них уже нечего. */
    prune_transfers(0);
    const char *wayland = getenv("WAYLAND_DISPLAY");
    if (wayland && *wayland) backend = clip_wayland_open();
    if (!backend && getenv("DISPLAY")) backend = clip_x11_open();
    if (!backend) {
        agent_log("no access to the session clipboard");
        return 1;
    }
    quiet_until = agent_now_ms() + QUIET_START_MS;
    struct json_object *hello = clip_json_message("hello");
    json_object_object_add(hello, "backend", json_object_new_string(backend->name));
    const char *user = getenv("USER");
    json_object_object_add(hello, "user", json_object_new_string(user ? user : ""));
    if (send_json(hello)) return 1;
    agent_log("clipboard of %s via %s", user ? user : "?", backend->name);
    for (;;) {
        struct pollfd fds[16];
        int timeout = -1;
        fds[0].fd = link_fd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        int count = 1 + backend->prepare(fds + 1, 15, &timeout);
        int ready = poll(fds, (nfds_t)count, timeout);
        if (ready < 0 && errno != EINTR) break;
        if (ready < 0) {
            for (int n = 0; n < count; n++) fds[n].revents = 0;
        }
        if (backend->dispatch(fds + 1, count - 1) < 0) {
            agent_log("session connection lost");
            break;
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (handle_link() <= 0) break;
        }
    }
    pthread_mutex_lock(&fetch_lock);
    if (fetch_current) fetch_current->cancel = 1;
    pthread_mutex_unlock(&fetch_lock);
    push_free(1);
    return 0;
}
