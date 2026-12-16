#pragma once

/*
 * Связь kmsvnc с помощником буфера обмена (kmsvnc-clipboard).
 *
 * kmsvnc работает от root и не подключён к графическому сеансу, поэтому буфер
 * обмена сеанса читает и пишет помощник: kmsvnc запускает его от имени
 * пользователя активного сеанса, связь - пара сокетов (у помощника fd
 * CLIP_AGENT_FD). Файлы помощник читает и пишет с правами этого пользователя.
 *
 * Кадр: u32 длина (big-endian, всё после неё), u8 тип, данные.
 *   CLIP_FRAME_JSON - объект JSON (поле "t" - вид сообщения);
 *   CLIP_FRAME_DATA - u32 номер передачи, затем байты файла;
 *   CLIP_FRAME_TEXT - текст буфера UTF-8.
 */

#include <json-c/json.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#define CLIP_FRAME_JSON 1
#define CLIP_FRAME_DATA 2
#define CLIP_FRAME_TEXT 3

#define CLIP_AGENT_FD 3
/* Наибольший кадр: порция файла или текст с запасом. */
#define CLIP_MAX_FRAME (2 * 1024 * 1024)
/* Порция файла в одном кадре. */
#define CLIP_CHUNK (64 * 1024)
/* Текст буфера в одну сторону: столько принимает libvncserver от клиента. */
#define CLIP_MAX_TEXT (1024 * 1024 - 16)

struct clip_frame {
    uint8_t type;
    uint32_t xfer;   /* CLIP_FRAME_DATA */
    char *data;      /* с нулём в конце; освобождает вызывающий */
    size_t len;
};

/* 1 - кадр прочитан, 0 - конец потока, -1 - ошибка или повреждённый кадр. */
int clip_read_frame(int fd, struct clip_frame *frame);
/* Кадр целиком под lock (может быть NULL). 0 - записан. */
int clip_write_frame(int fd, pthread_mutex_t *lock, uint8_t type, uint32_t xfer, const void *data, size_t len);
/* Объект освобождается в любом случае. */
int clip_write_json(int fd, pthread_mutex_t *lock, struct json_object *object);

int clip_read_exact(int fd, void *buf, size_t len);
int clip_write_all(int fd, const void *buf, size_t len);

/* Помощники JSON: поле или значение по умолчанию. */
struct json_object *clip_json_message(const char *type);
const char *clip_json_string(struct json_object *object, const char *key);
int64_t clip_json_int(struct json_object *object, const char *key, int64_t fallback);
int clip_json_bool(struct json_object *object, const char *key);

/* Длина начала UTF-8 не длиннее limit байт, не разрывая символ. */
size_t clip_utf8_prefix(const char *text, size_t len, size_t limit);
/* Корректен ли текст как UTF-8. */
int clip_utf8_valid(const char *text, size_t len);
