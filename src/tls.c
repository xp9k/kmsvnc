/*
 * TLS на порту VNC (см. tls.h).
 *
 * libvncserver умеет TLS только для websockets, и рукопожатие у неё идёт в единственном потоке приёма:
 * клиент, замолчавший посреди рукопожатия, останавливал бы приём всех остальных. Поэтому порт слушает
 * kmsvnc: на каждое подключение - свой поток, который ждёт первый байт клиента (TLS начинает клиент,
 * RFB - сервер), проводит рукопожатие с ограничением времени и только затем отдаёт соединение
 * libvncserver. Защищённое соединение отдаётся через пару сокетов: два потока переносят данные между
 * сеансом TLS и libvncserver, по одному на направление.
 *
 * Сертификаты не проверяются по цепочке и сроку: клиент допускается, только если его сертификат побайтно
 * совпадает с доверенным (у хостов со сброшенными часами проверка срока отвергла бы ядро).
 */

#define _GNU_SOURCE
#include "tls.h"
#include "kmsvnc.h"

#include <arpa/inet.h>
#include <errno.h>
#include <gnutls/gnutls.h>
#include <gnutls/x509.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

extern struct kmsvnc_data *kmsvnc;

/* Сколько ждать первый байт клиента: TLS-клиент шлёт ClientHello сразу, клиент RFB ждёт приветствия. */
#define SNIFF_MS 250
/* Рукопожатие TLS целиком. */
#define HANDSHAKE_MS 10000
/* Одновременно принимаемых подключений (до передачи серверу). */
#define MAX_PENDING 16
#define MAX_TRUSTED 32
#define RELAY_BUF 65536

static gnutls_certificate_credentials_t creds;
static gnutls_priority_t priority;
static gnutls_datum_t trusted[MAX_TRUSTED];
static int trusted_count;
static int plain_allowed;
static int only_tls;
static rfbScreenInfoPtr screen;
static int listeners[2] = {-1, -1};
static pthread_t accept_thread;
static int accept_running;
static volatile int stopping;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int pending;

static void tls_log(const char *what, int ret)
{
    fprintf(stderr, "tls: %s: %s\n", what, gnutls_strerror(ret));
}

static int load_trusted(const char *path)
{
    gnutls_datum_t data = {NULL, 0};
    gnutls_x509_crt_t *list = NULL;
    unsigned int count = 0;
    int ret = gnutls_load_file(path, &data);
    if (ret < 0) {
        fprintf(stderr, "tls: trusted certificates %s: %s\n", path, gnutls_strerror(ret));
        return -1;
    }
    ret = gnutls_x509_crt_list_import2(&list, &count, &data, GNUTLS_X509_FMT_PEM, 0);
    gnutls_free(data.data);
    if (ret < 0 || count == 0) {
        fprintf(stderr, "tls: no certificates in %s\n", path);
        return -1;
    }
    for (unsigned int i = 0; i < count; i++) {
        if (trusted_count < MAX_TRUSTED
            && gnutls_x509_crt_export2(list[i], GNUTLS_X509_FMT_DER, &trusted[trusted_count]) >= 0)
            trusted_count++;
        gnutls_x509_crt_deinit(list[i]);
    }
    gnutls_free(list);
    return trusted_count ? 0 : -1;
}

int tls_init(const char *key_file, const char *trust_file, int tls_only)
{
    int ret;
    if (!key_file || !*key_file || !trust_file || !*trust_file) {
        fprintf(stderr, "tls: --tls-key and --tls-trust are both required\n");
        return -1;
    }
    if ((ret = gnutls_global_init()) < 0) {
        tls_log("init", ret);
        return -1;
    }
    if ((ret = gnutls_certificate_allocate_credentials(&creds)) < 0) {
        tls_log("credentials", ret);
        return -1;
    }
    /* Один файл PEM: закрытый ключ и сертификат сервера. */
    if ((ret = gnutls_certificate_set_x509_key_file(creds, key_file, key_file, GNUTLS_X509_FMT_PEM)) < 0) {
        fprintf(stderr, "tls: server key %s: %s\n", key_file, gnutls_strerror(ret));
        return -1;
    }
    if ((ret = gnutls_priority_init(&priority, "NORMAL:-VERS-ALL:+VERS-TLS1.3", NULL)) < 0) {
        tls_log("priority (TLS 1.3)", ret);
        return -1;
    }
    if (load_trusted(trust_file))
        return -1;
    only_tls = tls_only;
    printf("tls: TLS 1.3 on the VNC port, %d trusted client certificate(s)%s\n", trusted_count,
           tls_only ? ", connections without TLS are refused" : "");
    return 0;
}

static void peer_name(int fd, char *out, size_t size)
{
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);
    out[0] = '\0';
    if (getpeername(fd, (struct sockaddr *)&addr, &len) == 0)
        getnameinfo((struct sockaddr *)&addr, len, out, size, NULL, 0, NI_NUMERICHOST);
}

/* Отдать соединение libvncserver. trusted - клиент прошёл TLS с доверенным сертификатом: без пароля. */
static int give_to_server(int fd, const char *host, int trusted_client)
{
    rfbClientPtr cl = NULL;
    pthread_mutex_lock(&lock);
    if (!stopping && !kmsvnc->shutdown)
        cl = rfbNewClient(screen, fd);
    else
        close(fd);
    if (cl) {
        /* Флаг обратного подключения libvncserver: вход без проверки пароля (auth.c). Читается только в
           потоке клиента, который ещё не запущен. */
        if (trusted_client)
            cl->reverseConnection = TRUE;
        if (host && *host) {
            free(cl->host);
            cl->host = strdup(host);
        }
        if (!cl->onHold)
            rfbStartOnHoldClient(cl);
    }
    pthread_mutex_unlock(&lock);
    return cl ? 0 : -1;
}

struct relay {
    gnutls_session_t session;
    int net;
    int local;
    int refs;
    pthread_mutex_t mutex;
};

static void relay_release(struct relay *r)
{
    pthread_mutex_lock(&r->mutex);
    int last = --r->refs == 0;
    pthread_mutex_unlock(&r->mutex);
    if (!last)
        return;
    gnutls_deinit(r->session);
    close(r->net);
    close(r->local);
    pthread_mutex_destroy(&r->mutex);
    free(r);
}

static int write_all(int fd, const char *buf, size_t len)
{
    while (len) {
        ssize_t n = write(fd, buf, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Клиент -> libvncserver. */
static void *relay_in(void *arg)
{
    struct relay *r = arg;
    char *buf = malloc(RELAY_BUF);
    while (buf) {
        ssize_t n = gnutls_record_recv(r->session, buf, RELAY_BUF);
        if (n == GNUTLS_E_AGAIN || n == GNUTLS_E_INTERRUPTED)
            continue;
        if (n <= 0 || write_all(r->local, buf, (size_t)n))
            break;
    }
    free(buf);
    /* Закрыть обе стороны: второй поток выйдет из чтения, libvncserver увидит отключение. */
    shutdown(r->local, SHUT_RDWR);
    shutdown(r->net, SHUT_RDWR);
    relay_release(r);
    return NULL;
}

/* libvncserver -> клиент. */
static void *relay_out(void *arg)
{
    struct relay *r = arg;
    char *buf = malloc(RELAY_BUF);
    while (buf) {
        ssize_t n = read(r->local, buf, RELAY_BUF);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        ssize_t off = 0;
        while (off < n) {
            ssize_t sent = gnutls_record_send(r->session, buf + off, (size_t)(n - off));
            if (sent == GNUTLS_E_AGAIN || sent == GNUTLS_E_INTERRUPTED)
                continue;
            if (sent <= 0) {
                off = -1;
                break;
            }
            off += sent;
        }
        if (off < 0)
            break;
    }
    free(buf);
    shutdown(r->net, SHUT_RDWR);
    shutdown(r->local, SHUT_RDWR);
    relay_release(r);
    return NULL;
}

static void set_timeouts(int fd, int ms)
{
    struct timeval tv = {ms / 1000, (ms % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int peer_trusted(gnutls_session_t session)
{
    unsigned int count = 0;
    const gnutls_datum_t *peers = gnutls_certificate_get_peers(session, &count);
    if (!peers || !count)
        return 0;
    for (int i = 0; i < trusted_count; i++)
        if (trusted[i].size == peers[0].size && !memcmp(trusted[i].data, peers[0].data, peers[0].size))
            return 1;
    return 0;
}

static void serve_tls(int fd, const char *host)
{
    gnutls_session_t session;
    int ret, pair[2];
    if (gnutls_init(&session, GNUTLS_SERVER) < 0) {
        close(fd);
        return;
    }
    gnutls_priority_set(session, priority);
    gnutls_credentials_set(session, GNUTLS_CRD_CERTIFICATE, creds);
    gnutls_certificate_server_set_request(session, GNUTLS_CERT_REQUIRE);
    gnutls_transport_set_int(session, fd);
    gnutls_handshake_set_timeout(session, HANDSHAKE_MS);
    set_timeouts(fd, HANDSHAKE_MS);
    do {
        ret = gnutls_handshake(session);
    } while (ret < 0 && !gnutls_error_is_fatal(ret) && ret != GNUTLS_E_AGAIN);
    if (ret < 0) {
        fprintf(stderr, "tls: %s: handshake: %s\n", host, gnutls_strerror(ret));
        gnutls_deinit(session);
        close(fd);
        return;
    }
    if (!peer_trusted(session)) {
        fprintf(stderr, "tls: %s: client certificate is not trusted\n", host);
        gnutls_bye(session, GNUTLS_SHUT_WR);
        gnutls_deinit(session);
        close(fd);
        return;
    }
    /* Дальше соединение может молчать сколько угодно (просмотр без изменений экрана). */
    set_timeouts(fd, 0);
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) {
        gnutls_deinit(session);
        close(fd);
        return;
    }
    struct relay *r = calloc(1, sizeof(*r));
    if (!r) {
        gnutls_deinit(session);
        close(fd);
        close(pair[0]);
        close(pair[1]);
        return;
    }
    r->session = session;
    r->net = fd;
    r->local = pair[1];
    r->refs = 2;
    pthread_mutex_init(&r->mutex, NULL);
    if (give_to_server(pair[0], host, 1)) {
        r->refs = 1;
        relay_release(r);
        return;
    }
    printf("tls: %s: trusted client connected\n", host);
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int started = 0;
    if (!pthread_create(&thread, &attr, relay_in, r))
        started++;
    if (started && !pthread_create(&thread, &attr, relay_out, r))
        started++;
    pthread_attr_destroy(&attr);
    if (started < 2) {
        /* Запущенный поток увидит закрытие и отпустит свою ссылку. */
        shutdown(r->local, SHUT_RDWR);
        shutdown(r->net, SHUT_RDWR);
        for (int i = started; i < 2; i++)
            relay_release(r);
    }
}

static void keepalive(int fd)
{
    int one = 1, idle = 30, interval = 10, count = 3;
    unsigned int user_timeout = 30000;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
    /* Отправка без подтверждения дольше 30 с (ядро dno-tool пропало из сети) закрывает соединение. */
    setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout, sizeof(user_timeout));
}

static void *serve_connection(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char host[NI_MAXHOST];
    unsigned char first = 0;
    peer_name(fd, host, sizeof(host));
    keepalive(fd);
    struct pollfd p = {fd, POLLIN, 0};
    int ready = poll(&p, 1, SNIFF_MS);
    int tls = ready > 0 && recv(fd, &first, 1, MSG_PEEK) == 1 && first == 0x16;
    if (tls) {
        serve_tls(fd, host);
    } else if (ready > 0 && (p.revents & (POLLERR | POLLHUP)) && !(p.revents & POLLIN)) {
        close(fd);
    } else if (!plain_allowed) {
        fprintf(stderr, "tls: %s: connection without TLS refused\n", host);
        close(fd);
    } else {
        give_to_server(fd, host, 0);
    }
    pthread_mutex_lock(&lock);
    pending--;
    pthread_mutex_unlock(&lock);
    return NULL;
}

static int listen_on(int family, const void *addr, int port)
{
    int one = 1;
    int fd = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    int ok;
    if (family == AF_INET) {
        struct sockaddr_in sa = {0};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);
        sa.sin_addr = *(const struct in_addr *)addr;
        ok = bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0;
    } else {
        struct sockaddr_in6 sa = {0};
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
        sa.sin6_family = AF_INET6;
        sa.sin6_port = htons(port);
        sa.sin6_addr = *(const struct in6_addr *)addr;
        ok = bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0;
    }
    if (!ok || listen(fd, 32)) {
        fprintf(stderr, "tls: listen on port %d (%s): %s\n", port, family == AF_INET ? "IPv4" : "IPv6", strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static void *accept_loop(void *arg)
{
    (void)arg;
    while (!stopping && !kmsvnc->shutdown) {
        struct pollfd p[2];
        int n = 0;
        for (int i = 0; i < 2; i++)
            if (listeners[i] >= 0)
                p[n++] = (struct pollfd){listeners[i], POLLIN, 0};
        if (poll(p, n, 500) <= 0)
            continue;
        for (int i = 0; i < n; i++) {
            if (!(p[i].revents & POLLIN))
                continue;
            int fd = accept4(p[i].fd, NULL, NULL, SOCK_CLOEXEC);
            if (fd < 0)
                continue;
            pthread_mutex_lock(&lock);
            int busy = pending >= MAX_PENDING;
            if (!busy)
                pending++;
            pthread_mutex_unlock(&lock);
            pthread_t thread;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (busy || pthread_create(&thread, &attr, serve_connection, (void *)(intptr_t)fd)) {
                close(fd);
                if (!busy) {
                    pthread_mutex_lock(&lock);
                    pending--;
                    pthread_mutex_unlock(&lock);
                }
            }
            pthread_attr_destroy(&attr);
        }
    }
    return NULL;
}

int tls_start(rfbScreenInfoPtr server, const struct in_addr *bind4, const char *bind6, int disable_ipv6, int port)
{
    screen = server;
    /* Вход без TLS - только по паролю: без пароля libvncserver пустил бы любого. */
    plain_allowed = !only_tls && server->authPasswdData != NULL;
    listeners[0] = listen_on(AF_INET, bind4, port);
    if (!disable_ipv6) {
        struct in6_addr any6 = IN6ADDR_ANY_INIT;
        if (bind6 && *bind6 && inet_pton(AF_INET6, bind6, &any6) != 1) {
            fprintf(stderr, "tls: invalid IPv6 address %s\n", bind6);
            any6 = in6addr_any;
        }
        listeners[1] = listen_on(AF_INET6, &any6, port);
    }
    if (listeners[0] < 0 && listeners[1] < 0)
        return -1;
    if (pthread_create(&accept_thread, NULL, accept_loop, NULL))
        return -1;
    accept_running = 1;
    printf("tls: listening for VNC connections on TCP port %d%s\n", port,
           plain_allowed ? " (TLS or VNC password)" : " (TLS only)");
    return 0;
}

void tls_stop(void)
{
    stopping = 1;
    if (accept_running) {
        pthread_join(accept_thread, NULL);
        accept_running = 0;
    }
    for (int i = 0; i < 2; i++) {
        if (listeners[i] >= 0)
            close(listeners[i]);
        listeners[i] = -1;
    }
}
