#pragma once

/*
 * Активный графический сеанс места seat0 (logind) и запуск помощника буфера
 * обмена от имени его пользователя.
 */

#include <sys/types.h>

struct clip_session {
    char id[64];
    uid_t uid;
    gid_t gid;
    char user[64];
    char home[512];
    char shell[256];
    char type[16];        /* x11 или wayland */
    char display[64];     /* DISPLAY (X11 или Xwayland) */
    char wayland[64];     /* WAYLAND_DISPLAY */
    char xauthority[512];
};

/* 1 - найден сеанс пользователя (не экран входа) с X11 или Wayland, 0 - нет. */
int clip_session_active(struct clip_session *session);
/* Дополнить сеанс окружением его процессов (DISPLAY, WAYLAND_DISPLAY, XAUTHORITY). */
void clip_session_environment(struct clip_session *session);
/*
 * Запустить помощника от имени пользователя сеанса; *fd - конец пары сокетов
 * kmsvnc. Возвращает pid или -1.
 */
pid_t clip_session_spawn(const struct clip_session *session, const char *path, int debug, int *fd);
