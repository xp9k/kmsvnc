#define _GNU_SOURCE

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "kmsvnc.h"
#include "clip_io.h"
#include "clip_session.h"
#include "clipboard.h"
#include "thumbnail.h"

extern struct kmsvnc_data *kmsvnc;

#ifndef KMSVNC_CLIPBOARD_AGENT_PATH
#define KMSVNC_CLIPBOARD_AGENT_PATH "/usr/libexec/kmsvnc-clipboard"
#endif

#define FILES_OP_JSON 1
#define FILES_OP_DATA 2
#define FILES_MAX_JSON (64 * 1024)
#define FILES_MAX_MESSAGE (256 * 1024 + 4)
/* Текст клиента, пришедший до запуска помощника, ещё действует столько. */
#define PENDING_TEXT_MS 10000
/* Помощник, проживший меньше этого, запускается снова не сразу. */
#define AGENT_SHORT_LIFE_MS 10000
#define AGENT_RETRY_MS 15000
#define AGENT_STOP_WAIT_MS 2000

/* ---- Клиенты расширения файлов ---- */

struct files_client {
    rfbClientPtr cl;
    ClientGoneHookPtr previous_gone_hook;
    uint32_t push_x, push_g;    /* передача на хост: номер клиента и общий номер */
    uint32_t fetch_x, fetch_g;  /* передача с хоста */
    struct files_client *next;
};

static int files_encodings[] = { KMSVNC_FILES_ENCODING, 0 };
static rfbProtocolExtension files_extension;
static pthread_mutex_t files_lock = PTHREAD_MUTEX_INITIALIZER;
static struct files_client *files_registry = NULL;
static uint32_t files_next_global = 1;

/* ---- Помощник ---- */

static pthread_mutex_t agent_lock = PTHREAD_MUTEX_INITIALIZER;
/* Запись в сокет помощника; номер fd меняется только под этой блокировкой. */
static pthread_mutex_t agent_write_lock = PTHREAD_MUTEX_INITIALIZER;
static int agent_fd = -1;
static pid_t agent_pid = -1;
static int agent_ready = 0;
static int agent_dead = 0;
static int agent_reader_started = 0;
static pthread_t agent_reader;
static long long agent_started_at = 0;
static char agent_user[64];
static char agent_session[64];

static pthread_mutex_t pending_lock = PTHREAD_MUTEX_INITIALIZER;
static char *pending_text = NULL;
static size_t pending_len = 0;
static long long pending_at = 0;

static pthread_t manager_thread;
static int manager_started = 0;
static volatile int manager_stop = 0;
static pthread_mutex_t manager_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t manager_cond;

static long long now_ms(void)
{
    return kmsvnc_now_ns() / KMSVNC_NS_IN_MS;
}

static uint32_t be32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* ---- Запись клиенту ---- */

/* Сообщение расширения целиком под sendMutex (кадры отправляет поток libvncserver). */
static int files_send(rfbClientPtr cl, uint8_t op, const void *head, size_t head_len, const void *body, size_t body_len)
{
    uint32_t length = (uint32_t)(head_len + body_len);
    unsigned char header[8] = { KMSVNC_FILES_MESSAGE, op, 0, 0, length >> 24, length >> 16, length >> 8, length };
    LOCK(cl->sendMutex);
    int ok = rfbWriteExact(cl, (const char *)header, 8) >= 0 &&
             (!head_len || rfbWriteExact(cl, (const char *)head, (int)head_len) >= 0) &&
             (!body_len || rfbWriteExact(cl, (const char *)body, (int)body_len) >= 0);
    UNLOCK(cl->sendMutex);
    if (!ok) {
        rfbLogPerror("clipboard: write");
        rfbCloseClient(cl);
        return -1;
    }
    return 0;
}

static int files_send_json(rfbClientPtr cl, struct json_object *object)
{
    if (!object) return -1;
    const char *text = json_object_to_json_string_ext(object, JSON_C_TO_STRING_PLAIN);
    int result = text ? files_send(cl, FILES_OP_JSON, text, strlen(text), NULL, 0) : -1;
    json_object_put(object);
    return result;
}

static struct json_object *files_error(uint32_t x, const char *code)
{
    struct json_object *object = clip_json_message("error");
    json_object_object_add(object, "x", json_object_new_int64(x));
    json_object_object_add(object, "code", json_object_new_string(code));
    return object;
}

/*
 * Живой клиент с удержанной ссылкой: libvncserver не освободит его, пока
 * итератор не отпущен. Указатель из реестра сам по себе может быть уже
 * освобождён (клиент отключился между поиском и записью).
 */
static rfbClientPtr client_hold(rfbClientPtr target, rfbClientIteratorPtr *iterator)
{
    *iterator = rfbGetClientIterator(kmsvnc->server);
    rfbClientPtr cl;
    while ((cl = rfbClientIteratorNext(*iterator)) && cl != target) {}
    return cl;
}

static void send_to_client(rfbClientPtr target, struct json_object *object)
{
    rfbClientIteratorPtr iterator;
    rfbClientPtr cl = client_hold(target, &iterator);
    if (cl) files_send_json(cl, object);
    else json_object_put(object);
    rfbReleaseClientIterator(iterator);
}

static struct files_client *files_find(rfbClientPtr cl)
{
    struct files_client *state = files_registry;
    while (state && state->cl != cl) state = state->next;
    return state;
}

/* Сообщение всем клиентам расширения; object освобождается. */
static void files_broadcast(struct json_object *object)
{
    rfbClientIteratorPtr iterator = rfbGetClientIterator(kmsvnc->server);
    rfbClientPtr cl;
    while ((cl = rfbClientIteratorNext(iterator))) {
        pthread_mutex_lock(&files_lock);
        int enabled = files_find(cl) != NULL;
        pthread_mutex_unlock(&files_lock);
        if (enabled && cl->state == RFB_NORMAL) files_send_json(cl, json_object_get(object));
    }
    rfbReleaseClientIterator(iterator);
    json_object_put(object);
}

static struct json_object *hello_message(void)
{
    struct json_object *object = clip_json_message("hello");
    pthread_mutex_lock(&agent_lock);
    int ready = agent_ready;
    char user[sizeof(agent_user)];
    strcpy(user, agent_user);
    pthread_mutex_unlock(&agent_lock);
    json_object_object_add(object, "v", json_object_new_int(KMSVNC_FILES_VERSION));
    json_object_object_add(object, "session", json_object_new_boolean(ready));
    json_object_object_add(object, "user", json_object_new_string(ready ? user : ""));
    return object;
}

/* ---- Отправка помощнику ---- */

static int agent_send(uint8_t type, uint32_t xfer, const void *data, size_t len)
{
    pthread_mutex_lock(&agent_write_lock);
    pthread_mutex_lock(&agent_lock);
    int fd = agent_ready ? agent_fd : -1;
    pthread_mutex_unlock(&agent_lock);
    int result = fd >= 0 ? clip_write_frame(fd, NULL, type, xfer, data, len) : -1;
    pthread_mutex_unlock(&agent_write_lock);
    return result;
}

static int agent_send_json(struct json_object *object)
{
    if (!object) return -1;
    const char *text = json_object_to_json_string_ext(object, JSON_C_TO_STRING_PLAIN);
    int result = text ? agent_send(CLIP_FRAME_JSON, 0, text, strlen(text)) : -1;
    json_object_put(object);
    return result;
}

static void agent_cancel(uint32_t g)
{
    if (!g) return;
    struct json_object *object = clip_json_message("cancel");
    json_object_object_add(object, "x", json_object_new_int64(g));
    agent_send_json(object);
}

/* ---- Текст ---- */

/* Текст клиента в буфер сеанса; до запуска помощника - отложенный. */
static void host_text(const char *text, size_t len)
{
    len = clip_utf8_prefix(text, len, CLIP_MAX_TEXT);
    if (!len) return;
    if (!agent_send(CLIP_FRAME_TEXT, 0, text, len)) return;
    char *copy = malloc(len);
    if (!copy) return;
    memcpy(copy, text, len);
    pthread_mutex_lock(&pending_lock);
    free(pending_text);
    pending_text = copy;
    pending_len = len;
    pending_at = now_ms();
    pthread_mutex_unlock(&pending_lock);
}

/* Текст клиента: без завершающих нулей, переводы строк LF. */
static void client_text_utf8(const char *str, size_t len)
{
    while (len && str[len - 1] == 0) len--;
    char *text = malloc(len + 1);
    if (!text) return;
    size_t used = 0;
    for (size_t n = 0; n < len; n++) {
        if (str[n] == '\r' && n + 1 < len && str[n + 1] == '\n') continue;
        if (str[n] == 0) break;
        text[used++] = str[n];
    }
    if (clip_utf8_valid(text, used)) host_text(text, used);
    free(text);
}

static void clipboard_cut_text_utf8(char *str, int len, rfbClientPtr cl)
{
    (void)cl;
    if (len > 0) client_text_utf8(str, (size_t)len);
}

/* Классический ClientCutText: Latin-1, но многие клиенты шлют UTF-8. */
static void clipboard_cut_text(char *str, int len, rfbClientPtr cl)
{
    (void)cl;
    if (len <= 0) return;
    if (clip_utf8_valid(str, (size_t)len)) {
        client_text_utf8(str, (size_t)len);
        return;
    }
    char *text = malloc((size_t)len * 2 + 1);
    if (!text) return;
    size_t used = 0;
    for (int n = 0; n < len; n++) {
        unsigned char c = (unsigned char)str[n];
        if (c < 0x80) {
            text[used++] = (char)c;
        } else {
            text[used++] = (char)(0xC0 | (c >> 6));
            text[used++] = (char)(0x80 | (c & 0x3F));
        }
    }
    client_text_utf8(text, used);
    free(text);
}

/*
 * Текст буфера сеанса клиентам: Extended Clipboard (CRLF, как требует
 * расширение) и классический ServerCutText в Latin-1 тем, кто его не знает.
 * Пассивные клиенты миниатюр текст не получают.
 */
static void broadcast_text(const char *text, size_t len)
{
    char *crlf = malloc(len * 2 + 1);
    char *latin = malloc(len + 1);
    if (!crlf || !latin) {
        free(crlf);
        free(latin);
        return;
    }
    size_t crlf_len = 0, latin_len = 0;
    for (size_t n = 0; n < len; n++) {
        if (text[n] == '\n' && (n == 0 || text[n - 1] != '\r')) crlf[crlf_len++] = '\r';
        crlf[crlf_len++] = text[n];
    }
    for (size_t n = 0; n < len;) {
        unsigned char c = (unsigned char)text[n];
        if (c < 0x80) {
            latin[latin_len++] = (char)c;
            n++;
        } else if ((c & 0xE0) == 0xC0 && n + 1 < len) {
            unsigned code = ((c & 0x1F) << 6) | ((unsigned char)text[n + 1] & 0x3F);
            latin[latin_len++] = code <= 0xFF ? (char)code : '?';
            n += 2;
        } else {
            latin[latin_len++] = '?';
            n++;
            while (n < len && ((unsigned char)text[n] & 0xC0) == 0x80) n++;
        }
    }
    rfbSendServerCutTextUTF8(kmsvnc->server, crlf, (int)crlf_len, NULL, 0);
    rfbClientIteratorPtr iterator = rfbGetClientIterator(kmsvnc->server);
    rfbClientPtr cl;
    while ((cl = rfbClientIteratorNext(iterator))) {
        if (cl->state != RFB_NORMAL || cl->enableExtendedClipboard || thumbnail_client_passive(cl)) continue;
        rfbServerCutTextMsg message;
        memset(&message, 0, sizeof(message));
        message.type = rfbServerCutText;
        message.length = Swap32IfLE((uint32_t)latin_len);
        LOCK(cl->sendMutex);
        int ok = rfbWriteExact(cl, (const char *)&message, sz_rfbServerCutTextMsg) >= 0 &&
                 (!latin_len || rfbWriteExact(cl, latin, (int)latin_len) >= 0);
        UNLOCK(cl->sendMutex);
        if (!ok) rfbCloseClient(cl);
    }
    rfbReleaseClientIterator(iterator);
    free(crlf);
    free(latin);
}

/* ---- Сообщения клиента ---- */

static int read_client(rfbClientPtr cl, void *buf, size_t len)
{
    int got = rfbReadExact(cl, (char *)buf, (int)len);
    if (got <= 0) {
        if (got < 0) rfbLogPerror("clipboard: read");
        rfbCloseClient(cl);
        return 0;
    }
    return 1;
}

/* Переслать сообщение клиента помощнику с общим номером g вместо номера клиента. */
static int forward_json(struct json_object *object, uint32_t g)
{
    json_object_object_add(object, "x", json_object_new_int64(g));
    return agent_send_json(json_object_get(object));
}

static void files_client_json(rfbClientPtr cl, const char *body, size_t len)
{
    (void)len;
    struct json_object *object = json_tokener_parse(body);
    if (!object || !json_object_is_type(object, json_type_object)) {
        if (object) json_object_put(object);
        return;
    }
    const char *type = clip_json_string(object, "t");
    int64_t x64 = clip_json_int(object, "x", 0);
    uint32_t x = x64 > 0 && x64 <= UINT32_MAX ? (uint32_t)x64 : 0;
    if (!type || !x) {
        json_object_put(object);
        return;
    }
    struct json_object *reply = NULL;
    pthread_mutex_lock(&files_lock);
    struct files_client *state = files_find(cl);
    if (!state) {
        pthread_mutex_unlock(&files_lock);
        json_object_put(object);
        return;
    }
    if (!strcmp(type, "fetch") || !strcmp(type, "push")) {
        int push = type[0] == 'p';
        uint32_t *active = push ? &state->push_g : &state->fetch_g;
        if (*active) {
            reply = files_error(x, "busy");
        } else {
            uint32_t g = files_next_global++;
            if (!files_next_global) files_next_global = 1;
            *active = g;
            if (push) state->push_x = x;
            else state->fetch_x = x;
            pthread_mutex_unlock(&files_lock);
            if (forward_json(object, g)) {
                pthread_mutex_lock(&files_lock);
                state = files_find(cl);
                if (state && (push ? state->push_g : state->fetch_g) == g) {
                    if (push) state->push_g = state->push_x = 0;
                    else state->fetch_g = state->fetch_x = 0;
                }
                pthread_mutex_unlock(&files_lock);
                reply = files_error(x, "session");
            }
            json_object_put(object);
            if (reply) files_send_json(cl, reply);
            return;
        }
    } else if (!strcmp(type, "entry") || !strcmp(type, "done")) {
        uint32_t g = state->push_x == x ? state->push_g : 0;
        pthread_mutex_unlock(&files_lock);
        if (g) forward_json(object, g);
        json_object_put(object);
        return;
    } else if (!strcmp(type, "cancel")) {
        uint32_t g = 0;
        if (state->push_x == x && state->push_g) {
            g = state->push_g;
            state->push_g = state->push_x = 0;
        } else if (state->fetch_x == x && state->fetch_g) {
            g = state->fetch_g;
            state->fetch_g = state->fetch_x = 0;
        }
        pthread_mutex_unlock(&files_lock);
        agent_cancel(g);
        json_object_put(object);
        return;
    }
    pthread_mutex_unlock(&files_lock);
    json_object_put(object);
    if (reply) files_send_json(cl, reply);
}

static rfbBool files_message(rfbClientPtr cl, void *data, const rfbClientToServerMsg *message)
{
    (void)data;
    if (message->type != KMSVNC_FILES_MESSAGE) return FALSE;
    unsigned char head[7];
    if (!read_client(cl, head, sizeof(head))) return TRUE;
    uint8_t op = head[0];
    uint32_t length = be32(head + 3);
    if (length > FILES_MAX_MESSAGE || (op == FILES_OP_JSON && length > FILES_MAX_JSON)) {
        rfbLog("clipboard: message of %u bytes is too long\n", (unsigned)length);
        rfbCloseClient(cl);
        return TRUE;
    }
    char *body = malloc((size_t)length + 1);
    if (!body) {
        rfbCloseClient(cl);
        return TRUE;
    }
    if (length && !read_client(cl, body, length)) {
        free(body);
        return TRUE;
    }
    body[length] = 0;
    if (op == FILES_OP_JSON) {
        files_client_json(cl, body, length);
    } else if (op == FILES_OP_DATA && length >= 4) {
        uint32_t x = be32((unsigned char *)body);
        pthread_mutex_lock(&files_lock);
        struct files_client *state = files_find(cl);
        uint32_t g = state && x && state->push_x == x ? state->push_g : 0;
        pthread_mutex_unlock(&files_lock);
        if (g && agent_send(CLIP_FRAME_DATA, g, body + 4, length - 4)) {
            /* Помощник пропал посреди передачи: клиент узнает об этом из agent_gone. */
        }
    }
    free(body);
    return TRUE;
}

/* Как у миниатюр: запись расширения клиента libvncserver не освобождает. */
static void files_client_gone(rfbClientPtr cl)
{
    rfbExtensionData **link = &cl->extensions;
    while (*link && (*link)->extension != &files_extension) link = &(*link)->next;
    if (*link) {
        rfbExtensionData *entry = *link;
        *link = entry->next;
        free(entry);
    }
    ClientGoneHookPtr hook = NULL;
    uint32_t push_g = 0, fetch_g = 0;
    pthread_mutex_lock(&files_lock);
    struct files_client **state_link = &files_registry;
    while (*state_link && (*state_link)->cl != cl) state_link = &(*state_link)->next;
    struct files_client *state = *state_link;
    if (state) {
        *state_link = state->next;
        hook = state->previous_gone_hook;
        push_g = state->push_g;
        fetch_g = state->fetch_g;
    }
    pthread_mutex_unlock(&files_lock);
    free(state);
    agent_cancel(push_g);
    agent_cancel(fetch_g);
    if (hook) hook(cl);
}

static rfbBool files_enable(rfbClientPtr cl, void **data, int encoding)
{
    (void)data;
    if (encoding != KMSVNC_FILES_ENCODING || kmsvnc->disable_clipboard) return FALSE;
    int first = 0, known = 0;
    pthread_mutex_lock(&files_lock);
    if (files_find(cl)) {
        known = 1;
    } else {
        struct files_client *state = calloc(1, sizeof(*state));
        if (state) {
            state->cl = cl;
            state->previous_gone_hook = cl->clientGoneHook;
            cl->clientGoneHook = files_client_gone;
            state->next = files_registry;
            files_registry = state;
            first = 1;
        }
    }
    pthread_mutex_unlock(&files_lock);
    if (!first) return known;
    files_send_json(cl, hello_message());
    pthread_mutex_lock(&manager_lock);
    pthread_cond_signal(&manager_cond);
    pthread_mutex_unlock(&manager_lock);
    return TRUE;
}

static rfbProtocolExtension files_extension = {
    .newClient = NULL,
    .init = NULL,
    .pseudoEncodings = files_encodings,
    .enablePseudoEncoding = files_enable,
    .handleMessage = files_message,
    .close = NULL,
    .usage = NULL,
    .processArgument = NULL,
    .next = NULL,
};

/* ---- Сообщения помощника ---- */

/* Номер передачи клиента по общему номеру; терминальное сообщение снимает передачу. */
static rfbClientPtr route(uint32_t g, uint32_t *x, int finish)
{
    rfbClientPtr target = NULL;
    pthread_mutex_lock(&files_lock);
    for (struct files_client *state = files_registry; state && !target; state = state->next) {
        if (state->push_g == g) {
            target = state->cl;
            *x = state->push_x;
            if (finish) state->push_g = state->push_x = 0;
        } else if (state->fetch_g == g) {
            target = state->cl;
            *x = state->fetch_x;
            if (finish) state->fetch_g = state->fetch_x = 0;
        }
    }
    pthread_mutex_unlock(&files_lock);
    return target;
}

static void agent_json(const char *body)
{
    struct json_object *object = json_tokener_parse(body);
    if (!object || !json_object_is_type(object, json_type_object)) {
        if (object) json_object_put(object);
        return;
    }
    const char *type = clip_json_string(object, "t");
    if (!type) {
        json_object_put(object);
        return;
    }
    if (!strcmp(type, "hello")) {
        const char *user = clip_json_string(object, "user");
        const char *backend = clip_json_string(object, "backend");
        pthread_mutex_lock(&agent_lock);
        agent_ready = 1;
        pthread_mutex_unlock(&agent_lock);
        printf("clipboard: helper ready for %s (%s)\n", user ? user : "?", backend ? backend : "?");
        files_broadcast(hello_message());
        /* Текст клиента, пришедший, пока помощник запускался. */
        pthread_mutex_lock(&pending_lock);
        char *text = pending_text;
        size_t len = pending_len;
        int fresh = text && now_ms() - pending_at < PENDING_TEXT_MS;
        pending_text = NULL;
        pthread_mutex_unlock(&pending_lock);
        if (fresh) agent_send(CLIP_FRAME_TEXT, 0, text, len);
        free(text);
    } else if (!strcmp(type, "offer")) {
        files_broadcast(json_object_get(object));
    } else {
        int64_t g = clip_json_int(object, "x", 0);
        int finish = !strcmp(type, "done") || !strcmp(type, "error") || !strcmp(type, "pushed");
        uint32_t x = 0;
        rfbClientPtr target = g > 0 && g <= UINT32_MAX ? route((uint32_t)g, &x, finish) : NULL;
        if (target) {
            json_object_object_add(object, "x", json_object_new_int64(x));
            send_to_client(target, json_object_get(object));
        }
    }
    json_object_put(object);
}

static void agent_data(uint32_t g, const char *data, size_t len)
{
    uint32_t x = 0;
    rfbClientPtr target = route(g, &x, 0);
    if (!target) return;
    unsigned char head[4] = { x >> 24, x >> 16, x >> 8, x };
    rfbClientIteratorPtr iterator;
    rfbClientPtr cl = client_hold(target, &iterator);
    if (cl) files_send(cl, FILES_OP_DATA, head, 4, data, len);
    rfbReleaseClientIterator(iterator);
}

/* Помощник завершился: передачи - с ошибкой, клиентам - что буфера сеанса нет. */
static void agent_gone(void)
{
    pthread_mutex_lock(&agent_lock);
    agent_ready = 0;
    agent_dead = 1;
    pthread_mutex_unlock(&agent_lock);
    struct lost { rfbClientPtr cl; uint32_t x; } lost[64];
    int count = 0;
    pthread_mutex_lock(&files_lock);
    for (struct files_client *state = files_registry; state; state = state->next) {
        if (state->push_g && count < 64) lost[count++] = (struct lost){ state->cl, state->push_x };
        if (state->fetch_g && count < 64) lost[count++] = (struct lost){ state->cl, state->fetch_x };
        state->push_g = state->push_x = state->fetch_g = state->fetch_x = 0;
    }
    pthread_mutex_unlock(&files_lock);
    for (int n = 0; n < count; n++) send_to_client(lost[n].cl, files_error(lost[n].x, "session"));
    files_broadcast(hello_message());
    pthread_mutex_lock(&manager_lock);
    pthread_cond_signal(&manager_cond);
    pthread_mutex_unlock(&manager_lock);
}

static void *agent_read_loop(void *arg)
{
    int fd = (int)(intptr_t)arg;
    struct clip_frame frame;
    int result;
    while ((result = clip_read_frame(fd, &frame)) == 1) {
        if (frame.type == CLIP_FRAME_TEXT) {
            if (clip_utf8_valid(frame.data, frame.len)) broadcast_text(frame.data, frame.len);
        } else if (frame.type == CLIP_FRAME_DATA) {
            agent_data(frame.xfer, frame.data, frame.len);
        } else if (frame.type == CLIP_FRAME_JSON) {
            agent_json(frame.data);
        }
        free(frame.data);
    }
    if (result < 0) fprintf(stderr, "clipboard: broken frame from helper\n");
    agent_gone();
    return NULL;
}

/* ---- Запуск и остановка помощника (поток manager) ---- */

static const char *agent_path(void)
{
    const char *path = getenv("KMSVNC_CLIPBOARD_AGENT");
    return path && *path ? path : KMSVNC_CLIPBOARD_AGENT_PATH;
}

static void agent_start(struct clip_session *session)
{
    clip_session_environment(session);
    int fd = -1;
    pid_t pid = clip_session_spawn(session, agent_path(), kmsvnc->debug_enabled, &fd);
    if (pid < 0) {
        fprintf(stderr, "clipboard: cannot start %s: %s\n", agent_path(), strerror(errno));
        return;
    }
    printf("clipboard: helper %d for session %s of %s (%s, DISPLAY=%s, WAYLAND_DISPLAY=%s)\n", (int)pid, session->id,
           session->user, session->type, session->display[0] ? session->display : "-",
           session->wayland[0] ? session->wayland : "-");
    pthread_mutex_lock(&agent_write_lock);
    pthread_mutex_lock(&agent_lock);
    agent_fd = fd;
    agent_pid = pid;
    agent_ready = 0;
    agent_dead = 0;
    agent_started_at = now_ms();
    strcpy(agent_user, session->user);
    strcpy(agent_session, session->id);
    pthread_mutex_unlock(&agent_lock);
    pthread_mutex_unlock(&agent_write_lock);
    if (pthread_create(&agent_reader, NULL, agent_read_loop, (void *)(intptr_t)fd)) {
        agent_reader_started = 0;
        shutdown(fd, SHUT_RDWR);
        kill(pid, SIGTERM);
        agent_dead = 1;
        return;
    }
    agent_reader_started = 1;
}

/* Остановить и дождаться помощника; возвращает, сколько он прожил (мс). */
static long long agent_stop(void)
{
    pthread_mutex_lock(&agent_lock);
    int fd = agent_fd;
    pid_t pid = agent_pid;
    long long lived = now_ms() - agent_started_at;
    pthread_mutex_unlock(&agent_lock);
    if (fd < 0) return 0;
    shutdown(fd, SHUT_RDWR);
    if (pid > 0) kill(pid, SIGTERM);
    if (agent_reader_started) {
        pthread_join(agent_reader, NULL);
        agent_reader_started = 0;
    }
    if (pid > 0) {
        long long deadline = now_ms() + AGENT_STOP_WAIT_MS;
        int status;
        while (waitpid(pid, &status, WNOHANG) == 0) {
            if (now_ms() >= deadline) {
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                break;
            }
            usleep(20000);
        }
    }
    pthread_mutex_lock(&agent_write_lock);
    pthread_mutex_lock(&agent_lock);
    close(agent_fd);
    agent_fd = -1;
    agent_pid = -1;
    agent_ready = 0;
    agent_dead = 0;
    agent_user[0] = agent_session[0] = 0;
    pthread_mutex_unlock(&agent_lock);
    pthread_mutex_unlock(&agent_write_lock);
    return lived;
}

/*
 * Нужен ли буфер сеанса: подключён клиент с Extended Clipboard или с
 * расширением файлов (окно VNC, noVNC). Клиенты миниатюр буфер не объявляют.
 */
static int clipboard_wanted(void)
{
    int wanted = 0;
    rfbClientIteratorPtr iterator = rfbGetClientIterator(kmsvnc->server);
    rfbClientPtr cl;
    while (!wanted && (cl = rfbClientIteratorNext(iterator))) {
        if (cl->state != RFB_NORMAL) continue;
        pthread_mutex_lock(&files_lock);
        wanted = cl->enableExtendedClipboard || files_find(cl);
        pthread_mutex_unlock(&files_lock);
    }
    rfbReleaseClientIterator(iterator);
    return wanted;
}

/*
 * Раз в секунду: сеанс сменился - помощник останавливается, нужен буфер и
 * есть сеанс пользователя - запускается. Однажды запущенный помощник живёт,
 * пока жив сеанс: иначе файлы, переданные на хост, пропадали бы из буфера
 * вместе с отключением окна.
 */
static void *clipboard_manager(void *unused)
{
    (void)unused;
    long long retry_at = 0;
    int missing_reported = 0;
    while (!manager_stop) {
        struct timespec until;
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_sec += 1;
        pthread_mutex_lock(&manager_lock);
        if (!manager_stop) pthread_cond_timedwait(&manager_cond, &manager_lock, &until);
        pthread_mutex_unlock(&manager_lock);
        if (manager_stop) break;

        pthread_mutex_lock(&agent_lock);
        int running = agent_fd >= 0;
        int dead = agent_dead;
        char session_id[sizeof(agent_session)];
        strcpy(session_id, agent_session);
        pthread_mutex_unlock(&agent_lock);
        if (running && dead) {
            long long lived = agent_stop();
            fprintf(stderr, "clipboard: helper exited after %lld ms\n", lived);
            retry_at = now_ms() + (lived < AGENT_SHORT_LIFE_MS ? AGENT_RETRY_MS : 1000);
            running = 0;
        }
        struct clip_session session;
        int have = clip_session_active(&session);
        if (running && (!have || strcmp(session.id, session_id))) {
            printf("clipboard: session %s ended or changed, stopping helper\n", session_id);
            agent_stop();
            running = 0;
            retry_at = 0;
            files_broadcast(hello_message());
        }
        if (running || !have || now_ms() < retry_at || !clipboard_wanted()) continue;
        if (access(agent_path(), X_OK)) {
            if (!missing_reported) fprintf(stderr, "clipboard: helper %s is missing, clipboard disabled\n", agent_path());
            missing_reported = 1;
            retry_at = now_ms() + 60000;
            continue;
        }
        agent_start(&session);
        if (agent_fd < 0) retry_at = now_ms() + AGENT_RETRY_MS;
    }
    agent_stop();
    return NULL;
}

/* ---- Включение ---- */

void clipboard_init(rfbScreenInfoPtr server)
{
    if (kmsvnc->disable_clipboard) return;
    pthread_condattr_t attributes;
    pthread_condattr_init(&attributes);
    pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    pthread_cond_init(&manager_cond, &attributes);
    pthread_condattr_destroy(&attributes);
    server->setXCutText = clipboard_cut_text;
    server->setXCutTextUTF8 = clipboard_cut_text_utf8;
    rfbRegisterProtocolExtension(&files_extension);
}

void clipboard_start(void)
{
    if (kmsvnc->disable_clipboard || manager_started) return;
    manager_started = !pthread_create(&manager_thread, NULL, clipboard_manager, NULL);
}

void clipboard_stop(void)
{
    if (!manager_started) return;
    pthread_mutex_lock(&manager_lock);
    manager_stop = 1;
    pthread_cond_signal(&manager_cond);
    pthread_mutex_unlock(&manager_lock);
    pthread_join(manager_thread, NULL);
    manager_started = 0;
}
