#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "clip_io.h"
#include "clip_session.h"

#define MAX_ENVIRON (256 * 1024)
#define MAX_GROUPS 256

/* Значение KEY=VALUE из файла состояния logind. */
static int state_value(const char *path, const char *key, char *value, size_t capacity)
{
    FILE *file = fopen(path, "re");
    if (!file) return 0;
    char line[1024];
    size_t length = strlen(key);
    int found = 0;
    while (fgets(line, sizeof(line), file)) {
        if (strncmp(line, key, length) || line[length] != '=') continue;
        char *start = line + length + 1;
        start[strcspn(start, "\n")] = 0;
        if (strlen(start) < capacity) {
            strcpy(value, start);
            found = 1;
        }
        break;
    }
    fclose(file);
    return found;
}

/* Значение безопасно для окружения и путей: без управляющих символов. */
static int plain_value(const char *value)
{
    if (!value || !*value) return 0;
    for (const unsigned char *p = (const unsigned char *)value; *p; p++)
        if (*p < 0x20 || *p == 0x7F) return 0;
    return 1;
}

static int safe_name(const char *value)
{
    if (!value || !*value) return 0;
    for (const unsigned char *p = (const unsigned char *)value; *p; p++)
        if (!isalnum(*p) && !strchr("_.:-", *p)) return 0;
    return 1;
}

int clip_session_active(struct clip_session *session)
{
    memset(session, 0, sizeof(*session));
    char id[64], path[160], value[64];
    /* Файлы состояния logind (их же читает sd-login). */
    if (!state_value("/run/systemd/seats/seat0", "ACTIVE", id, sizeof(id)) || !safe_name(id)) return 0;
    snprintf(path, sizeof(path), "/run/systemd/sessions/%s", id);
    if (!state_value(path, "CLASS", value, sizeof(value)) || strcmp(value, "user")) return 0;
    if (state_value(path, "REMOTE", value, sizeof(value)) && !strcmp(value, "1")) return 0;
    if (!state_value(path, "TYPE", session->type, sizeof(session->type))) return 0;
    if (strcmp(session->type, "x11") && strcmp(session->type, "wayland")) return 0;
    if (!state_value(path, "UID", value, sizeof(value))) return 0;
    char *end = NULL;
    unsigned long uid = strtoul(value, &end, 10);
    if (!end || *end || uid == 0) return 0;
    struct passwd entry, *account = NULL;
    char buffer[4096];
    if (getpwuid_r((uid_t)uid, &entry, buffer, sizeof(buffer), &account) || !account) return 0;
    if (!safe_name(account->pw_name) || strlen(account->pw_name) >= sizeof(session->user)) return 0;
    if (!plain_value(account->pw_dir) || strlen(account->pw_dir) >= sizeof(session->home)) return 0;
    strcpy(session->id, id);
    session->uid = account->pw_uid;
    session->gid = account->pw_gid;
    strcpy(session->user, account->pw_name);
    strcpy(session->home, account->pw_dir);
    if (plain_value(account->pw_shell) && strlen(account->pw_shell) < sizeof(session->shell))
        strcpy(session->shell, account->pw_shell);
    if (state_value(path, "DISPLAY", value, sizeof(value)) && safe_name(value))
        strcpy(session->display, value);
    return 1;
}

/* Переменная окружения из блока /proc/PID/environ. */
static const char *environ_value(const char *block, size_t size, const char *key)
{
    size_t length = strlen(key);
    for (size_t offset = 0; offset < size;) {
        const char *entry = block + offset;
        size_t entry_length = strnlen(entry, size - offset);
        if (entry_length > length && !strncmp(entry, key, length) && entry[length] == '=') return entry + length + 1;
        offset += entry_length + 1;
    }
    return NULL;
}

static int read_small_file(const char *path, char *buffer, size_t capacity, size_t *size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    size_t used = 0;
    while (used < capacity) {
        ssize_t got = read(fd, buffer + used, capacity - used);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        used += (size_t)got;
    }
    close(fd);
    *size = used;
    return 1;
}

static int wayland_socket(uid_t uid, char *name, size_t capacity)
{
    char directory[64], path[256];
    snprintf(directory, sizeof(directory), "/run/user/%u", (unsigned)uid);
    DIR *dir = opendir(directory);
    if (!dir) return 0;
    int found = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (strncmp(entry->d_name, "wayland-", 8) || !safe_name(entry->d_name) || strstr(entry->d_name, ".lock")) continue;
        if (strlen(entry->d_name) >= capacity) continue;
        snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
        struct stat info;
        if (stat(path, &info) || !S_ISSOCK(info.st_mode)) continue;
        if (!found || strcmp(entry->d_name, name) < 0) {
            strcpy(name, entry->d_name);
            found = 1;
        }
    }
    closedir(dir);
    return found;
}

/*
 * Окружение берётся у процессов пользователя сеанса: XAUTHORITY у SDDM и
 * других диспетчеров входа лежит не в домашнем каталоге. Лучше всего подходит
 * процесс того же сеанса (XDG_SESSION_ID) и компоненты рабочего стола.
 */
void clip_session_environment(struct clip_session *session)
{
    static const char *desktop[] = { "kwin_wayland", "kwin_x11", "plasmashell", "ksmserver", "startplasma-x11",
                                     "startplasma-way", "gnome-shell", "Xwayland", "xfce4-session", NULL };
    char *block = malloc(MAX_ENVIRON);
    if (!block) return;
    int best = -1;
    DIR *proc = opendir("/proc");
    struct dirent *entry;
    while (proc && (entry = readdir(proc))) {
        if (!isdigit((unsigned char)entry->d_name[0])) continue;
        char path[64];
        struct stat info;
        snprintf(path, sizeof(path), "/proc/%s", entry->d_name);
        if (stat(path, &info) || info.st_uid != session->uid) continue;
        size_t size = 0;
        snprintf(path, sizeof(path), "/proc/%s/environ", entry->d_name);
        if (!read_small_file(path, block, MAX_ENVIRON - 1, &size) || !size) continue;
        const char *display = environ_value(block, size, "DISPLAY");
        const char *wayland = environ_value(block, size, "WAYLAND_DISPLAY");
        if (!safe_name(display) && !safe_name(wayland)) continue;
        int score = 1;
        const char *id = environ_value(block, size, "XDG_SESSION_ID");
        if (id && !strcmp(id, session->id)) score += 4;
        char comm[64] = "";
        size_t comm_size = 0;
        snprintf(path, sizeof(path), "/proc/%s/comm", entry->d_name);
        if (read_small_file(path, comm, sizeof(comm) - 1, &comm_size)) {
            comm[comm_size] = 0;
            comm[strcspn(comm, "\n")] = 0;
            for (int n = 0; desktop[n]; n++)
                if (!strcmp(comm, desktop[n])) score += 2;
        }
        if (!strcmp(session->type, "wayland") && safe_name(wayland)) score += 1;
        if (score <= best) continue;
        best = score;
        session->display[0] = session->wayland[0] = session->xauthority[0] = 0;
        if (safe_name(display) && strlen(display) < sizeof(session->display)) strcpy(session->display, display);
        if (safe_name(wayland) && strlen(wayland) < sizeof(session->wayland)) strcpy(session->wayland, wayland);
        const char *authority = environ_value(block, size, "XAUTHORITY");
        if (plain_value(authority) && strlen(authority) < sizeof(session->xauthority))
            strcpy(session->xauthority, authority);
    }
    if (proc) closedir(proc);
    free(block);
    if (!strcmp(session->type, "wayland") && !session->wayland[0])
        wayland_socket(session->uid, session->wayland, sizeof(session->wayland));
    if (!strcmp(session->type, "x11") && !session->display[0]) strcpy(session->display, ":0");
    if (session->display[0] && !session->xauthority[0])
        snprintf(session->xauthority, sizeof(session->xauthority), "%s/.Xauthority", session->home);
}

pid_t clip_session_spawn(const struct clip_session *session, const char *path, int debug, int *fd)
{
    /* Всё, что нужно дочернему процессу, готовится до fork: после него в потоках kmsvnc можно
       вызывать только безопасные для асинхронных сигналов функции. */
    gid_t groups[MAX_GROUPS];
    int group_count = MAX_GROUPS;
    if (getgrouplist(session->user, session->gid, groups, &group_count) < 0) {
        group_count = 1;
        groups[0] = session->gid;
    }
    char env_data[16][600];
    char *envp[17];
    int count = 0;
#define PUT_ENV(...) do { snprintf(env_data[count], sizeof(env_data[count]), __VA_ARGS__); envp[count] = env_data[count]; count++; } while (0)
    PUT_ENV("HOME=%s", session->home);
    PUT_ENV("USER=%s", session->user);
    PUT_ENV("LOGNAME=%s", session->user);
    PUT_ENV("SHELL=%s", session->shell[0] ? session->shell : "/bin/sh");
    PUT_ENV("PATH=/usr/local/bin:/usr/bin:/bin");
    PUT_ENV("XDG_RUNTIME_DIR=/run/user/%u", (unsigned)session->uid);
    PUT_ENV("DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/%u/bus", (unsigned)session->uid);
    PUT_ENV("XDG_SESSION_ID=%s", session->id);
    PUT_ENV("XDG_SESSION_TYPE=%s", session->type);
    if (session->wayland[0]) PUT_ENV("WAYLAND_DISPLAY=%s", session->wayland);
    if (session->display[0]) PUT_ENV("DISPLAY=%s", session->display);
    if (session->xauthority[0]) PUT_ENV("XAUTHORITY=%s", session->xauthority);
    if (debug) PUT_ENV("KMSVNC_CLIPBOARD_DEBUG=1");
#undef PUT_ENV
    envp[count] = NULL;
    char *argv[] = { "kmsvnc-clipboard", NULL };
    const char *home = session->home;
    uid_t uid = session->uid;
    gid_t gid = session->gid;

    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) return -1;
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pid_t pid = fork();
    if (pid == 0) {
        /* Ребёнок: один поток, только системные вызовы. */
        for (int sig = 1; sig < NSIG; sig++) {
            if (sig != SIGKILL && sig != SIGSTOP) signal(sig, SIG_DFL);
        }
        if (pair[1] == CLIP_AGENT_FD) {
            fcntl(CLIP_AGENT_FD, F_SETFD, 0);
        } else if (dup2(pair[1], CLIP_AGENT_FD) < 0) {
            _exit(126);
        }
#ifdef SYS_close_range
        if (syscall(SYS_close_range, CLIP_AGENT_FD + 1, ~0U, 0) < 0)
#endif
        {
            for (int n = CLIP_AGENT_FD + 1; n < 4096; n++) close(n);
        }
        setsid();
        if (syscall(SYS_setgroups, (size_t)group_count, groups) || syscall(SYS_setresgid, gid, gid, gid) ||
            syscall(SYS_setresuid, uid, uid, uid))
            _exit(126);
        /* После смены пользователя: смена учётных данных сбрасывает этот флаг. */
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (chdir(home)) {
            if (chdir("/")) _exit(126);
        }
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        execve(path, argv, envp);
        _exit(127);
    }
    int saved = errno;
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    close(pair[1]);
    if (pid < 0) {
        close(pair[0]);
        errno = saved;
        return -1;
    }
    *fd = pair[0];
    return pid;
}
