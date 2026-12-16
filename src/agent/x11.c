#define _GNU_SOURCE

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xfixes.h>

#include "../clip_io.h"
#include "agent.h"

/*
 * Буфер сеанса X11: выделение CLIPBOARD. О смене владельца сообщает XFixes,
 * содержимое читается через TARGETS и нужный формат (большое - по INCR),
 * своё содержимое отдаётся на SelectionRequest.
 */

enum read_state { READ_IDLE, READ_TARGETS, READ_DATA, READ_INCR };

static Display *dpy;
static Window window;
static int xfixes_event;
static Atom a_clipboard, a_targets, a_timestamp, a_multiple, a_incr, a_utf8, a_text, a_plain_utf8, a_plain,
    a_uri_list, a_gnome, a_property;

static enum read_state state = READ_IDLE;
static Atom read_target;
static int read_uris;          /* читается список файлов */
static int text_after;         /* после списка без файлов - текст */
static Atom text_target;
static char *buffer;
static size_t buffer_len;
static long long deadline;

static int owning;
static Time own_time;
static char *own_text, *own_uris, *own_gnome;
static size_t own_text_len, own_uris_len, own_gnome_len;

static int ignore_errors(Display *display, XErrorEvent *event)
{
    (void)display;
    agent_debug("x11: error %d on request %d", event->error_code, event->request_code);
    return 0;
}

static int io_error(Display *display)
{
    (void)display;
    agent_log("x11: connection to the display closed");
    exit(0);
}

static void reset_read(void)
{
    state = READ_IDLE;
    free(buffer);
    buffer = NULL;
    buffer_len = 0;
}

static int append(const unsigned char *data, size_t len)
{
    size_t limit = read_uris ? AGENT_MAX_URIS : (size_t)CLIP_MAX_TEXT;
    if (buffer_len + len > limit) {
        if (read_uris) return -1;
        len = limit - buffer_len;
    }
    char *grown = realloc(buffer, buffer_len + len + 1);
    if (!grown) return -1;
    buffer = grown;
    memcpy(buffer + buffer_len, data, len);
    buffer_len += len;
    buffer[buffer_len] = 0;
    return 0;
}

static void request(Atom target, Time time)
{
    read_target = target;
    XConvertSelection(dpy, a_clipboard, target, a_property, window, time);
    deadline = agent_now_ms() + AGENT_READ_TIMEOUT_MS;
}

/* Latin-1 (STRING) в UTF-8. */
static char *latin1_to_utf8(const char *data, size_t len, size_t *out_len)
{
    char *out = malloc(len * 2 + 1);
    if (!out) return NULL;
    size_t used = 0;
    for (size_t n = 0; n < len; n++) {
        unsigned char c = (unsigned char)data[n];
        if (c < 0x80) {
            out[used++] = (char)c;
        } else {
            out[used++] = (char)(0xC0 | (c >> 6));
            out[used++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[used] = 0;
    *out_len = used;
    return out;
}

static void finish_read(void)
{
    if (read_uris) {
        if (buffer_len && agent_uris_have_files(buffer, buffer_len)) {
            agent_selection(NULL, 0, buffer, buffer_len);
        } else if (text_after) {
            reset_read();
            read_uris = 0;
            state = READ_DATA;
            request(text_target, CurrentTime);
            return;
        }
    } else if (buffer_len) {
        if (read_target == XA_STRING) {
            size_t len = 0;
            char *utf8 = latin1_to_utf8(buffer, buffer_len, &len);
            if (utf8) agent_selection(utf8, clip_utf8_prefix(utf8, len, CLIP_MAX_TEXT), NULL, 0);
            free(utf8);
        } else {
            agent_selection(buffer, buffer_len, NULL, 0);
        }
    }
    reset_read();
}

static void on_targets(const Atom *atoms, unsigned long count)
{
    int has_uris = 0;
    Atom text = None;
    const Atom preference[] = { a_utf8, a_plain_utf8, XA_STRING, a_plain };
    for (unsigned long n = 0; n < count; n++)
        if (atoms[n] == a_uri_list) has_uris = 1;
    for (size_t p = 0; p < sizeof(preference) / sizeof(preference[0]) && text == None; p++)
        for (unsigned long n = 0; n < count; n++)
            if (atoms[n] == preference[p]) text = preference[p];
    reset_read();
    text_target = text;
    text_after = text != None;
    if (has_uris) {
        read_uris = 1;
        state = READ_DATA;
        request(a_uri_list, CurrentTime);
    } else if (text != None) {
        read_uris = 0;
        state = READ_DATA;
        request(text, CurrentTime);
    }
}

static void on_selection_notify(XSelectionEvent *event)
{
    if (event->requestor != window || event->selection != a_clipboard || state == READ_IDLE) return;
    if (event->property == None) {
        /* Владелец не знает TARGETS: просто текст. */
        if (state == READ_TARGETS) {
            reset_read();
            read_uris = 0;
            text_after = 0;
            state = READ_DATA;
            request(a_utf8, CurrentTime);
        } else if (read_uris && text_after) {
            buffer_len = 0;
            finish_read();
        } else {
            reset_read();
        }
        return;
    }
    Atom type;
    int format;
    unsigned long items, after;
    unsigned char *data = NULL;
    if (XGetWindowProperty(dpy, window, a_property, 0, LONG_MAX / 4, True, AnyPropertyType, &type, &format, &items,
                           &after, &data) != Success) {
        reset_read();
        return;
    }
    if (type == a_incr) {
        /* Удаление свойства (delete=True выше) - знак владельцу начать порции. */
        free(buffer);
        buffer = NULL;
        buffer_len = 0;
        state = READ_INCR;
        deadline = agent_now_ms() + AGENT_READ_TIMEOUT_MS;
    } else if (state == READ_TARGETS) {
        if (format == 32) on_targets((const Atom *)data, items);
        else reset_read();
    } else if (data && format == 8) {
        if (append(data, items)) reset_read();
        else finish_read();
    } else {
        reset_read();
    }
    if (data) XFree(data);
}

static void on_property(XPropertyEvent *event)
{
    if (event->window != window || event->atom != a_property || event->state != PropertyNewValue ||
        state != READ_INCR)
        return;
    Atom type;
    int format;
    unsigned long items, after;
    unsigned char *data = NULL;
    if (XGetWindowProperty(dpy, window, a_property, 0, LONG_MAX / 4, True, AnyPropertyType, &type, &format, &items,
                           &after, &data) != Success) {
        reset_read();
        return;
    }
    deadline = agent_now_ms() + AGENT_READ_TIMEOUT_MS;
    if (!items) {
        finish_read();
    } else if (format != 8 || append(data, items)) {
        reset_read();
    }
    if (data) XFree(data);
}

static size_t max_property_bytes(void)
{
    long units = XExtendedMaxRequestSize(dpy);
    if (!units) units = XMaxRequestSize(dpy);
    return (size_t)units * 4 - 1024;
}

static void on_request(XSelectionRequestEvent *event)
{
    XSelectionEvent reply = { 0 };
    reply.type = SelectionNotify;
    reply.display = event->display;
    reply.requestor = event->requestor;
    reply.selection = event->selection;
    reply.target = event->target;
    reply.time = event->time;
    reply.property = None;
    Atom property = event->property != None ? event->property : event->target;
    if (owning && event->selection == a_clipboard && event->owner == window) {
        const char *data = NULL;
        size_t len = 0;
        Atom type = event->target;
        char *latin = NULL;
        if (event->target == a_targets) {
            Atom list[12];
            int count = 0;
            list[count++] = a_targets;
            list[count++] = a_timestamp;
            if (own_uris) {
                list[count++] = a_uri_list;
                list[count++] = a_gnome;
            }
            if (own_text) {
                list[count++] = a_utf8;
                list[count++] = a_plain_utf8;
                list[count++] = a_plain;
                list[count++] = a_text;
                list[count++] = XA_STRING;
            }
            XChangeProperty(dpy, event->requestor, property, XA_ATOM, 32, PropModeReplace, (unsigned char *)list, count);
            reply.property = property;
        } else if (event->target == a_timestamp) {
            long stamp = (long)own_time;
            XChangeProperty(dpy, event->requestor, property, XA_INTEGER, 32, PropModeReplace, (unsigned char *)&stamp, 1);
            reply.property = property;
        } else if (event->target == a_uri_list && own_uris) {
            data = own_uris;
            len = own_uris_len;
        } else if (event->target == a_gnome && own_gnome) {
            data = own_gnome;
            len = own_gnome_len;
        } else if (own_text && (event->target == a_utf8 || event->target == a_plain_utf8 ||
                                event->target == a_plain || event->target == a_text)) {
            data = own_text;
            len = own_text_len;
            if (event->target == a_text) type = a_utf8;
        } else if (own_text && event->target == XA_STRING) {
            latin = malloc(own_text_len + 1);
            if (latin) {
                const unsigned char *p = (const unsigned char *)own_text;
                for (size_t n = 0; n < own_text_len;) {
                    if (p[n] < 0x80) {
                        latin[len++] = (char)p[n++];
                    } else if ((p[n] & 0xE0) == 0xC0 && n + 1 < own_text_len) {
                        unsigned code = ((p[n] & 0x1F) << 6) | (p[n + 1] & 0x3F);
                        latin[len++] = code <= 0xFF ? (char)code : '?';
                        n += 2;
                    } else {
                        latin[len++] = '?';
                        n++;
                        while (n < own_text_len && (p[n] & 0xC0) == 0x80) n++;
                    }
                }
                data = latin;
            }
        }
        if (data && len <= max_property_bytes()) {
            XChangeProperty(dpy, event->requestor, property, type, 8, PropModeReplace, (const unsigned char *)data,
                            (int)len);
            reply.property = property;
        }
        free(latin);
    }
    XSendEvent(dpy, event->requestor, False, NoEventMask, (XEvent *)&reply);
}

static void own_clear(void)
{
    owning = 0;
    free(own_text);
    free(own_uris);
    free(own_gnome);
    own_text = own_uris = own_gnome = NULL;
    own_text_len = own_uris_len = own_gnome_len = 0;
}

/* Время сервера X для владения выделением (ICCCM: не CurrentTime). */
static Bool is_time_event(Display *display, XEvent *event, XPointer arg)
{
    (void)display;
    return event->type == PropertyNotify && event->xproperty.window == window &&
           event->xproperty.atom == (Atom)(uintptr_t)arg;
}

static Time server_time(void)
{
    Atom stamp = XInternAtom(dpy, "KMSVNC_CLIPBOARD_TIME", False);
    XChangeProperty(dpy, window, stamp, XA_STRING, 8, PropModeAppend, (const unsigned char *)"", 0);
    XEvent event;
    XIfEvent(dpy, &event, is_time_event, (XPointer)(uintptr_t)stamp);
    return event.xproperty.time;
}

static void take_selection(void)
{
    own_time = server_time();
    XSetSelectionOwner(dpy, a_clipboard, window, own_time);
    owning = XGetSelectionOwner(dpy, a_clipboard) == window;
    if (!owning) agent_log("x11: could not take the clipboard");
    reset_read();
    XFlush(dpy);
}

static void x11_set_text(const char *text, size_t len)
{
    own_clear();
    own_text = malloc(len + 1);
    if (!own_text) return;
    memcpy(own_text, text, len);
    own_text[len] = 0;
    own_text_len = len;
    take_selection();
}

static void x11_set_files(const char *uris, size_t uris_len, const char *plain, size_t plain_len)
{
    own_clear();
    own_uris = malloc(uris_len + 1);
    own_text = malloc(plain_len + 1);
    own_gnome = malloc(uris_len + 6);
    if (!own_uris || !own_text || !own_gnome) {
        own_clear();
        return;
    }
    memcpy(own_uris, uris, uris_len);
    own_uris_len = uris_len;
    memcpy(own_text, plain, plain_len);
    own_text_len = plain_len;
    memcpy(own_gnome, "copy\n", 5);
    size_t used = 5;
    for (size_t n = 0; n < uris_len; n++)
        if (uris[n] != '\r') own_gnome[used++] = uris[n];
    while (used > 5 && own_gnome[used - 1] == '\n') used--;
    own_gnome_len = used;
    take_selection();
}

static void on_owner_change(XFixesSelectionNotifyEvent *event)
{
    if (event->selection != a_clipboard) return;
    if (event->owner == window) return;
    if (owning) own_clear();
    if (event->owner == None) return;
    reset_read();
    state = READ_TARGETS;
    request(a_targets, event->selection_timestamp);
}

static int x11_prepare(struct pollfd *fds, int max, int *timeout_ms)
{
    (void)max;
    XFlush(dpy);
    fds[0] = (struct pollfd){ ConnectionNumber(dpy), POLLIN, 0 };
    if (state != READ_IDLE) {
        int left = (int)(deadline - agent_now_ms());
        *timeout_ms = left > 0 ? left : 0;
    }
    /* События, уже прочитанные Xlib в очередь, poll не увидит. */
    if (XPending(dpy)) *timeout_ms = 0;
    return 1;
}

static int x11_dispatch(struct pollfd *fds, int count)
{
    (void)count;
    if (fds[0].revents & (POLLERR | POLLHUP)) return -1;
    while (XPending(dpy)) {
        XEvent event;
        XNextEvent(dpy, &event);
        if (event.type == xfixes_event + XFixesSelectionNotify) {
            on_owner_change((XFixesSelectionNotifyEvent *)&event);
        } else if (event.type == SelectionNotify) {
            on_selection_notify(&event.xselection);
        } else if (event.type == SelectionRequest) {
            on_request(&event.xselectionrequest);
        } else if (event.type == SelectionClear) {
            if (event.xselectionclear.selection == a_clipboard) own_clear();
        } else if (event.type == PropertyNotify) {
            on_property(&event.xproperty);
        }
    }
    if (state != READ_IDLE && agent_now_ms() >= deadline) {
        agent_log("x11: clipboard owner did not answer");
        reset_read();
    }
    return 0;
}

static const struct clip_backend x11_backend = {
    .name = "x11",
    .prepare = x11_prepare,
    .dispatch = x11_dispatch,
    .set_text = x11_set_text,
    .set_files = x11_set_files,
};

const struct clip_backend *clip_x11_open(void)
{
    XSetErrorHandler(ignore_errors);
    XSetIOErrorHandler(io_error);
    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        agent_log("x11: cannot open display %s", getenv("DISPLAY"));
        return NULL;
    }
    int error_base;
    if (!XFixesQueryExtension(dpy, &xfixes_event, &error_base)) {
        agent_log("x11: no XFIXES extension");
        XCloseDisplay(dpy);
        dpy = NULL;
        return NULL;
    }
    a_clipboard = XInternAtom(dpy, "CLIPBOARD", False);
    a_targets = XInternAtom(dpy, "TARGETS", False);
    a_timestamp = XInternAtom(dpy, "TIMESTAMP", False);
    a_multiple = XInternAtom(dpy, "MULTIPLE", False);
    a_incr = XInternAtom(dpy, "INCR", False);
    a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    a_text = XInternAtom(dpy, "TEXT", False);
    a_plain_utf8 = XInternAtom(dpy, MIME_TEXT_UTF8, False);
    a_plain = XInternAtom(dpy, MIME_TEXT, False);
    a_uri_list = XInternAtom(dpy, MIME_URI_LIST, False);
    a_gnome = XInternAtom(dpy, MIME_GNOME_FILES, False);
    a_property = XInternAtom(dpy, "KMSVNC_CLIPBOARD", False);
    window = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 1, 1, 0, 0, 0);
    XSelectInput(dpy, window, PropertyChangeMask);
    XFixesSelectSelectionInput(dpy, window, a_clipboard, XFixesSetSelectionOwnerNotifyMask);
    /* Текущее содержимое: как при смене владельца. */
    Window owner = XGetSelectionOwner(dpy, a_clipboard);
    if (owner != None) {
        state = READ_TARGETS;
        request(a_targets, CurrentTime);
    }
    XFlush(dpy);
    return &x11_backend;
}
