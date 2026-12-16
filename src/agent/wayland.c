#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>

#include "../clip_io.h"
#include "agent.h"
#include "ext-data-control-v1-client-protocol.h"
#include "wlr-data-control-unstable-v1-client-protocol.h"

/*
 * Буфер сеанса Wayland через протокол data-control: клиент без окна и фокуса видит и
 * занимает буфер. Два варианта с одинаковыми запросами и событиями (те же номера и
 * аргументы): ext-data-control-v1 (стандартный, KWin 6) и zwlr-data-control (wlroots,
 * KWin 5); объекты - общие wl_proxy, интерфейсы выбранного варианта - в dc.
 * Привязка версии 1: без основного выделения (primary selection), его предложения
 * пришлось бы отдельно освобождать.
 */

struct data_control {
    const struct wl_interface *manager, *device, *source, *offer;
};

static const struct data_control ext_control = {
    &ext_data_control_manager_v1_interface, &ext_data_control_device_v1_interface,
    &ext_data_control_source_v1_interface, &ext_data_control_offer_v1_interface,
};
static const struct data_control wlr_control = {
    &zwlr_data_control_manager_v1_interface, &zwlr_data_control_device_v1_interface,
    &zwlr_data_control_source_v1_interface, &zwlr_data_control_offer_v1_interface,
};

/* Номера запросов (одинаковы в обоих вариантах). */
enum {
    MANAGER_CREATE_DATA_SOURCE = 0,
    MANAGER_GET_DATA_DEVICE = 1,
    DEVICE_SET_SELECTION = 0,
    SOURCE_OFFER = 0,
    OFFER_RECEIVE = 0,
    OBJECT_DESTROY = 1, /* у устройства, источника и предложения */
};

/* События в порядке протокола. */
struct offer_events {
    void (*offer)(void *data, struct wl_proxy *offer, const char *mime);
};
struct device_events {
    void (*data_offer)(void *data, struct wl_proxy *device, struct wl_proxy *id);
    void (*selection)(void *data, struct wl_proxy *device, struct wl_proxy *id);
    void (*finished)(void *data, struct wl_proxy *device);
    void (*primary_selection)(void *data, struct wl_proxy *device, struct wl_proxy *id);
};
struct source_events {
    void (*send)(void *data, struct wl_proxy *source, const char *mime, int32_t fd);
    void (*cancelled)(void *data, struct wl_proxy *source);
};

static void object_destroy(struct wl_proxy *object)
{
    wl_proxy_marshal(object, OBJECT_DESTROY);
    wl_proxy_destroy(object);
}

#define MAX_MIMES 64

struct offer {
    struct wl_proxy *object;
    char *mimes[MAX_MIMES];
    int count;
};

/* Своё содержимое буфера (данные источника). */
struct own_data {
    char *text;
    size_t text_len;
    char *uris;
    size_t uris_len;
    char *gnome;
    size_t gnome_len;
};

enum read_kind { READ_URIS, READ_TEXT };

struct reading {
    int fd;
    enum read_kind kind;
    char *buffer;
    size_t len, capacity, limit;
    long long deadline;
    struct offer *offer;
};

static struct wl_display *display;
static struct wl_registry *registry;
static struct wl_seat *seat;
static const struct data_control *dc;
static struct wl_proxy *manager;
static struct wl_proxy *device;
static struct wl_proxy *own_source;
static uint32_t ext_name, wlr_name;
static struct offer *current;
static struct reading reading = { .fd = -1 };
static int prepared;
static int failed;

static const char *text_mimes[] = { MIME_TEXT_UTF8, "UTF8_STRING", MIME_TEXT, "STRING", "TEXT", NULL };

static void offer_free(struct offer *offer)
{
    if (!offer) return;
    if (reading.offer == offer) {
        close(reading.fd);
        free(reading.buffer);
        reading = (struct reading){ .fd = -1 };
    }
    for (int n = 0; n < offer->count; n++) free(offer->mimes[n]);
    object_destroy(offer->object);
    free(offer);
}

static int offer_has(const struct offer *offer, const char *mime)
{
    for (int n = 0; n < offer->count; n++)
        if (!strcmp(offer->mimes[n], mime)) return 1;
    return 0;
}

static const char *offer_text_mime(const struct offer *offer)
{
    for (int n = 0; text_mimes[n]; n++)
        if (offer_has(offer, text_mimes[n])) return text_mimes[n];
    return NULL;
}

static void offer_mime(void *data, struct wl_proxy *object, const char *mime)
{
    (void)object;
    struct offer *offer = data;
    if (offer->count < MAX_MIMES) {
        offer->mimes[offer->count] = strdup(mime);
        if (offer->mimes[offer->count]) offer->count++;
    }
}

static const struct offer_events offer_listener = {
    .offer = offer_mime,
};

static void start_read(struct offer *offer, enum read_kind kind, const char *mime)
{
    int pipes[2];
    if (pipe2(pipes, O_CLOEXEC | O_NONBLOCK)) return;
    wl_proxy_marshal(offer->object, OFFER_RECEIVE, mime, pipes[1]);
    close(pipes[1]);
    wl_display_flush(display);
    reading = (struct reading){
        .fd = pipes[0],
        .kind = kind,
        .limit = kind == READ_URIS ? AGENT_MAX_URIS : CLIP_MAX_TEXT,
        .deadline = agent_now_ms() + AGENT_READ_TIMEOUT_MS,
        .offer = offer,
    };
    agent_debug("wayland: reading %s", mime);
}

static void stop_read(void)
{
    if (reading.fd >= 0) close(reading.fd);
    free(reading.buffer);
    reading = (struct reading){ .fd = -1 };
}

/* Чтение закончено: список файлов или текст, иначе текст после списка. */
static void finish_read(void)
{
    struct reading done = reading;
    reading = (struct reading){ .fd = -1 };
    close(done.fd);
    if (done.kind == READ_URIS && done.len && agent_uris_have_files(done.buffer, done.len)) {
        agent_selection(NULL, 0, done.buffer, done.len);
    } else if (done.kind == READ_URIS) {
        const char *mime = done.offer == current ? offer_text_mime(done.offer) : NULL;
        if (mime) start_read(done.offer, READ_TEXT, mime);
    } else if (done.len) {
        agent_selection(done.buffer, done.len, NULL, 0);
    }
    free(done.buffer);
}

static void device_data_offer(void *data, struct wl_proxy *object, struct wl_proxy *id)
{
    (void)data;
    (void)object;
    struct offer *offer = calloc(1, sizeof(*offer));
    if (!offer) {
        object_destroy(id);
        return;
    }
    offer->object = id;
    wl_proxy_add_listener(id, (void (**)(void))&offer_listener, offer);
}

static void device_selection(void *data, struct wl_proxy *object, struct wl_proxy *id)
{
    (void)data;
    (void)object;
    stop_read();
    if (current) offer_free(current);
    current = id ? wl_proxy_get_user_data(id) : NULL;
    if (!current) return;
    /* Свой источник ещё действует: это его же предложение. Чужое копирование
       сначала отменяет наш источник (cancelled), затем меняет буфер. */
    if (own_source) return;
    if (offer_has(current, MIME_URI_LIST)) {
        start_read(current, READ_URIS, MIME_URI_LIST);
    } else {
        const char *mime = offer_text_mime(current);
        if (mime) start_read(current, READ_TEXT, mime);
    }
}

static void device_finished(void *data, struct wl_proxy *object)
{
    (void)data;
    (void)object;
    failed = 1;
}

static void device_primary_selection(void *data, struct wl_proxy *object, struct wl_proxy *id)
{
    (void)data;
    (void)object;
    /* Версия 1 этого события не присылает. */
    if (id) offer_free(wl_proxy_get_user_data(id));
}

static const struct device_events device_listener = {
    .data_offer = device_data_offer,
    .selection = device_selection,
    .finished = device_finished,
    .primary_selection = device_primary_selection,
};

static void own_free(struct own_data *own)
{
    if (!own) return;
    free(own->text);
    free(own->uris);
    free(own->gnome);
    free(own);
}

static void source_send(void *data, struct wl_proxy *source, const char *mime, int32_t fd)
{
    (void)source;
    struct own_data *own = data;
    const char *payload = NULL;
    size_t len = 0;
    if (!strcmp(mime, MIME_URI_LIST)) {
        payload = own->uris;
        len = own->uris_len;
    } else if (!strcmp(mime, MIME_GNOME_FILES)) {
        payload = own->gnome;
        len = own->gnome_len;
    } else {
        payload = own->text;
        len = own->text_len;
    }
    if (payload && agent_write_fd(fd, payload, len, AGENT_SEND_TIMEOUT_MS))
        agent_log("wayland: paste of %s was not read in time", mime);
    close(fd);
}

static void source_cancelled(void *data, struct wl_proxy *source)
{
    if (source == own_source) own_source = NULL;
    object_destroy(source);
    own_free(data);
}

static const struct source_events source_listener = {
    .send = source_send,
    .cancelled = source_cancelled,
};

static void take_selection(struct own_data *own, const char *const *mimes)
{
    struct wl_proxy *source = wl_proxy_marshal_constructor(manager, MANAGER_CREATE_DATA_SOURCE, dc->source, NULL);
    if (!source) {
        own_free(own);
        return;
    }
    wl_proxy_add_listener(source, (void (**)(void))&source_listener, own);
    for (int n = 0; mimes[n]; n++) wl_proxy_marshal(source, SOURCE_OFFER, mimes[n]);
    /* Прежний источник отменит сам композитор (cancelled). */
    own_source = source;
    stop_read();
    wl_proxy_marshal(device, DEVICE_SET_SELECTION, source);
    wl_display_flush(display);
}

static void wl_set_text(const char *text, size_t len)
{
    static const char *mimes[] = { MIME_TEXT_UTF8, MIME_TEXT, "UTF8_STRING", "STRING", "TEXT", NULL };
    struct own_data *own = calloc(1, sizeof(*own));
    if (!own || !(own->text = malloc(len))) {
        own_free(own);
        return;
    }
    memcpy(own->text, text, len);
    own->text_len = len;
    take_selection(own, mimes);
}

static void wl_set_files(const char *uris, size_t uris_len, const char *plain, size_t plain_len)
{
    static const char *mimes[] = { MIME_URI_LIST, MIME_GNOME_FILES, MIME_TEXT_UTF8, MIME_TEXT, "UTF8_STRING", NULL };
    struct own_data *own = calloc(1, sizeof(*own));
    if (!own) return;
    own->uris = malloc(uris_len);
    own->text = malloc(plain_len);
    /* GNOME: «copy» и URI через перевод строки. */
    own->gnome = malloc(uris_len + 6);
    if (!own->uris || !own->text || !own->gnome) {
        own_free(own);
        return;
    }
    memcpy(own->uris, uris, uris_len);
    own->uris_len = uris_len;
    memcpy(own->text, plain, plain_len);
    own->text_len = plain_len;
    memcpy(own->gnome, "copy\n", 5);
    size_t used = 5;
    for (size_t n = 0; n < uris_len; n++) {
        if (uris[n] == '\r') continue;
        own->gnome[used++] = uris[n];
    }
    while (used > 5 && own->gnome[used - 1] == '\n') used--;
    own->gnome_len = used;
    take_selection(own, mimes);
}

static void registry_global(void *data, struct wl_registry *object, uint32_t name, const char *interface,
                            uint32_t version)
{
    (void)data;
    (void)version;
    if (!strcmp(interface, wl_seat_interface.name) && !seat) {
        seat = wl_registry_bind(object, name, &wl_seat_interface, 1);
    } else if (!strcmp(interface, ext_data_control_manager_v1_interface.name)) {
        ext_name = name;
    } else if (!strcmp(interface, zwlr_data_control_manager_v1_interface.name)) {
        wlr_name = name;
    }
}

static void registry_global_remove(void *data, struct wl_registry *object, uint32_t name)
{
    (void)data;
    (void)object;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static int wl_prepare(struct pollfd *fds, int max, int *timeout_ms)
{
    while (wl_display_prepare_read(display) != 0) {
        if (wl_display_dispatch_pending(display) < 0) {
            failed = 1;
            break;
        }
    }
    prepared = !failed;
    if (wl_display_flush(display) < 0 && errno != EAGAIN) failed = 1;
    int count = 0;
    fds[count++] = (struct pollfd){ wl_display_get_fd(display), POLLIN, 0 };
    if (reading.fd >= 0 && count < max) {
        fds[count++] = (struct pollfd){ reading.fd, POLLIN, 0 };
        int left = (int)(reading.deadline - agent_now_ms());
        *timeout_ms = left > 0 ? left : 0;
    }
    return count;
}

static int wl_dispatch(struct pollfd *fds, int count)
{
    if (prepared) {
        prepared = 0;
        if (fds[0].revents & POLLIN) {
            if (wl_display_read_events(display) < 0) return -1;
        } else {
            wl_display_cancel_read(display);
        }
    }
    if (fds[0].revents & (POLLERR | POLLHUP)) return -1;
    if (wl_display_dispatch_pending(display) < 0 || failed) return -1;
    if (reading.fd >= 0 && count > 1 && fds[1].fd == reading.fd && (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
        for (;;) {
            if (reading.len == reading.capacity) {
                size_t capacity = reading.capacity ? reading.capacity * 2 : 4096;
                char *grown = realloc(reading.buffer, capacity + 1);
                if (!grown) {
                    stop_read();
                    break;
                }
                reading.buffer = grown;
                reading.capacity = capacity;
            }
            ssize_t got = read(reading.fd, reading.buffer + reading.len, reading.capacity - reading.len);
            if (got > 0) {
                reading.len += (size_t)got;
                if (reading.len > reading.limit) {
                    /* Текст длиннее предела укорачивается, список файлов - отбрасывается. */
                    if (reading.kind == READ_TEXT) {
                        reading.len = clip_utf8_prefix(reading.buffer, reading.len, reading.limit);
                        finish_read();
                    } else {
                        stop_read();
                    }
                    break;
                }
                continue;
            }
            if (got < 0 && errno == EINTR) continue;
            if (got < 0 && errno == EAGAIN) break;
            finish_read();
            break;
        }
    }
    if (reading.fd >= 0 && agent_now_ms() >= reading.deadline) {
        agent_log("wayland: clipboard owner did not answer");
        stop_read();
    }
    return 0;
}

static const struct clip_backend wayland_backend = {
    .name = "wayland",
    .prepare = wl_prepare,
    .dispatch = wl_dispatch,
    .set_text = wl_set_text,
    .set_files = wl_set_files,
};

const struct clip_backend *clip_wayland_open(void)
{
    display = wl_display_connect(NULL);
    if (!display) {
        agent_log("wayland: cannot connect to %s", getenv("WAYLAND_DISPLAY"));
        return NULL;
    }
    registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    /* Стандартный вариант предпочтительнее: KWin 6 даёт только его. */
    dc = ext_name ? &ext_control : wlr_name ? &wlr_control : NULL;
    if (!seat || !dc) {
        agent_log("wayland: compositor has no %s",
                  dc ? "seat" : "ext_data_control_manager_v1 or zwlr_data_control_manager_v1");
        wl_display_disconnect(display);
        display = NULL;
        seat = NULL;
        dc = NULL;
        ext_name = wlr_name = 0;
        return NULL;
    }
    manager = wl_registry_bind(registry, ext_name ? ext_name : wlr_name, dc->manager, 1);
    device = manager ? wl_proxy_marshal_constructor(manager, MANAGER_GET_DATA_DEVICE, dc->device, NULL, seat) : NULL;
    if (!device) {
        agent_log("wayland: cannot bind %s", dc->manager->name);
        wl_display_disconnect(display);
        display = NULL;
        return NULL;
    }
    wl_proxy_add_listener(device, (void (**)(void))&device_listener, NULL);
    agent_log("wayland: clipboard via %s", dc->manager->name);
    /* Текущее содержимое приходит сразу (событие selection). */
    wl_display_roundtrip(display);
    return &wayland_backend;
}
