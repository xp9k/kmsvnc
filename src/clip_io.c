#define _GNU_SOURCE

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "clip_io.h"

int clip_read_exact(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len) {
        ssize_t got = read(fd, p, len);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return got == 0 ? 0 : -1;
        p += got;
        len -= (size_t)got;
    }
    return 1;
}

int clip_write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len) {
        /* send, а не write: оборванная связь даёт EPIPE, а не SIGPIPE всему процессу. */
        ssize_t done = send(fd, p, len, MSG_NOSIGNAL);
        if (done < 0 && errno == EINTR) continue;
        if (done < 0 && errno == ENOTSOCK) done = write(fd, p, len);
        if (done <= 0) return -1;
        p += done;
        len -= (size_t)done;
    }
    return 0;
}

static uint32_t be32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void put32(unsigned char *p, uint32_t value)
{
    p[0] = value >> 24;
    p[1] = value >> 16;
    p[2] = value >> 8;
    p[3] = value;
}

int clip_read_frame(int fd, struct clip_frame *frame)
{
    unsigned char head[5];
    memset(frame, 0, sizeof(*frame));
    int got = clip_read_exact(fd, head, sizeof(head));
    if (got <= 0) return got;
    uint32_t length = be32(head);
    if (length < 1 || length > CLIP_MAX_FRAME) return -1;
    frame->type = head[4];
    size_t rest = length - 1;
    if (frame->type == CLIP_FRAME_DATA) {
        unsigned char xfer[4];
        if (rest < 4 || clip_read_exact(fd, xfer, 4) <= 0) return -1;
        frame->xfer = be32(xfer);
        rest -= 4;
    }
    frame->data = malloc(rest + 1);
    if (!frame->data) return -1;
    if (rest && clip_read_exact(fd, frame->data, rest) <= 0) {
        free(frame->data);
        frame->data = NULL;
        return -1;
    }
    frame->data[rest] = 0;
    frame->len = rest;
    return 1;
}

int clip_write_frame(int fd, pthread_mutex_t *lock, uint8_t type, uint32_t xfer, const void *data, size_t len)
{
    if (fd < 0) return -1;
    size_t extra = type == CLIP_FRAME_DATA ? 4 : 0;
    if (len + extra + 1 > CLIP_MAX_FRAME) return -1;
    unsigned char head[9];
    put32(head, (uint32_t)(len + extra + 1));
    head[4] = type;
    if (extra) put32(head + 5, xfer);
    if (lock) pthread_mutex_lock(lock);
    int result = clip_write_all(fd, head, 5 + extra);
    if (!result && len) result = clip_write_all(fd, data, len);
    if (lock) pthread_mutex_unlock(lock);
    return result;
}

int clip_write_json(int fd, pthread_mutex_t *lock, struct json_object *object)
{
    if (!object) return -1;
    const char *text = json_object_to_json_string_ext(object, JSON_C_TO_STRING_PLAIN);
    int result = text ? clip_write_frame(fd, lock, CLIP_FRAME_JSON, 0, text, strlen(text)) : -1;
    json_object_put(object);
    return result;
}

struct json_object *clip_json_message(const char *type)
{
    struct json_object *object = json_object_new_object();
    if (object) json_object_object_add(object, "t", json_object_new_string(type));
    return object;
}

const char *clip_json_string(struct json_object *object, const char *key)
{
    struct json_object *field;
    if (!object || !json_object_object_get_ex(object, key, &field) || !json_object_is_type(field, json_type_string))
        return NULL;
    const char *value = json_object_get_string(field);
    /* Строка JSON может нести нулевой символ (экранированный): такую не принимаем. */
    if (!value || strlen(value) != (size_t)json_object_get_string_len(field)) return NULL;
    return value;
}

int64_t clip_json_int(struct json_object *object, const char *key, int64_t fallback)
{
    struct json_object *field;
    if (!object || !json_object_object_get_ex(object, key, &field) || !json_object_is_type(field, json_type_int))
        return fallback;
    return json_object_get_int64(field);
}

int clip_json_bool(struct json_object *object, const char *key)
{
    struct json_object *field;
    if (!object || !json_object_object_get_ex(object, key, &field)) return 0;
    return json_object_get_boolean(field) ? 1 : 0;
}

static size_t utf8_sequence(const unsigned char *p, size_t left)
{
    unsigned char c = p[0];
    size_t need;
    uint32_t min;
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) { need = 2; min = 0x80; }
    else if ((c & 0xF0) == 0xE0) { need = 3; min = 0x800; }
    else if ((c & 0xF8) == 0xF0) { need = 4; min = 0x10000; }
    else return 0;
    if (left < need) return 0;
    uint32_t code = c & (0x7F >> need);
    for (size_t i = 1; i < need; i++) {
        if ((p[i] & 0xC0) != 0x80) return 0;
        code = (code << 6) | (p[i] & 0x3F);
    }
    if (code < min || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) return 0;
    return need;
}

int clip_utf8_valid(const char *text, size_t len)
{
    const unsigned char *p = (const unsigned char *)text;
    while (len) {
        size_t step = utf8_sequence(p, len);
        if (!step) return 0;
        p += step;
        len -= step;
    }
    return 1;
}

size_t clip_utf8_prefix(const char *text, size_t len, size_t limit)
{
    if (len <= limit) return len;
    size_t cut = limit;
    /* Назад до начала символа: байты продолжения 10xxxxxx. */
    while (cut > 0 && ((unsigned char)text[cut] & 0xC0) == 0x80) cut--;
    return cut;
}
