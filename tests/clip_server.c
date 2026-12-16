/*
 * Сервер для проверки буфера обмена без DRM: кадр 64x48, те же clipboard.c,
 * clip_session.c и thumbnail.c, что у kmsvnc. Запуск: clip_server <порт>.
 */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "kmsvnc.h"
#include "clipboard.h"
#include "thumbnail.h"

struct kmsvnc_data *kmsvnc = NULL;

long long kmsvnc_now_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000000000LL + now.tv_nsec;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    kmsvnc = calloc(1, sizeof(*kmsvnc));
    kmsvnc->debug_enabled = getenv("CLIP_DEBUG") != NULL;
    rfbScreenInfoPtr server = rfbGetScreen(0, NULL, 64, 48, 8, 3, 4);
    server->frameBuffer = calloc(64 * 48, 4);
    server->port = argc > 1 ? atoi(argv[1]) : 5999;
    server->ipv6port = 0;
    server->alwaysShared = TRUE;
    kmsvnc->server = server;
    thumbnail_register();
    clipboard_init(server);
    rfbInitServer(server);
    clipboard_start();
    rfbRunEventLoop(server, -1, TRUE);
    while (rfbIsActive(server)) sleep(1);
    clipboard_stop();
    return 0;
}
