#pragma once

/*
 * Помощник буфера обмена kmsvnc (kmsvnc-clipboard): работает от имени
 * пользователя графического сеанса, связь с kmsvnc - fd CLIP_AGENT_FD (clip_io.h).
 * Буфер сеанса - через протокол wlr-data-control (Wayland, KWin) или X11.
 */

#include <poll.h>
#include <stddef.h>

struct clip_backend {
    const char *name;
    /* Заполнить fds (не больше max) перед poll; *timeout_ms - ближайший срок (-1 - нет). */
    int (*prepare)(struct pollfd *fds, int max, int *timeout_ms);
    /* После poll с теми же fds. -1 - связь с сеансом потеряна. */
    int (*dispatch)(struct pollfd *fds, int count);
    /* Занять буфер: текст или файлы (uris - text/uri-list, plain - пути строками). */
    void (*set_text)(const char *text, size_t len);
    void (*set_files)(const char *uris, size_t uris_len, const char *plain, size_t plain_len);
};

/* NULL - способ недоступен (причина в журнале). */
const struct clip_backend *clip_wayland_open(void);
const struct clip_backend *clip_x11_open(void);

/* Содержимое чужого буфера: текст или список файлов (uris, если в нём есть файлы). */
void agent_selection(const char *text, size_t text_len, const char *uris, size_t uris_len);
/* Есть ли в text/uri-list локальные файлы. */
int agent_uris_have_files(const char *uris, size_t len);
void agent_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
void agent_debug(const char *format, ...) __attribute__((format(printf, 1, 2)));
long long agent_now_ms(void);
/* Записать всё в fd не дольше timeout_ms (канал вставляющей программы). */
int agent_write_fd(int fd, const char *data, size_t len, int timeout_ms);

/* Форматы буфера. */
#define MIME_URI_LIST "text/uri-list"
#define MIME_GNOME_FILES "x-special/gnome-copied-files"
#define MIME_TEXT_UTF8 "text/plain;charset=utf-8"
#define MIME_TEXT "text/plain"

/* Пределы чтения чужого буфера. */
#define AGENT_MAX_URIS (16 * 1024 * 1024)
#define AGENT_READ_TIMEOUT_MS 3000
#define AGENT_SEND_TIMEOUT_MS 5000
