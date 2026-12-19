#pragma once

#include <rfb/rfb.h>

/*
 * TLS на порту VNC. Сервер сам принимает подключения: клиент, начавший с TLS (ClientHello), проходит
 * рукопожатие TLS 1.3 с сертификатом клиента, который должен совпасть с одним из доверенных
 * (--tls-trust), и получает экран без пароля VNC. Клиент без TLS получает обычный вход по паролю,
 * если пароль задан и не указан --tls-only.
 */

/* Загрузить ключ сервера и доверенные сертификаты. 0 - успех. */
int tls_init(const char *key_file, const char *trust_file, int tls_only);
/* Слушать порт и передавать подключения серверу (после rfbRunEventLoop). 0 - успех. */
int tls_start(rfbScreenInfoPtr server, const struct in_addr *bind4, const char *bind6, int disable_ipv6, int port);
/* Перестать принимать подключения (идущие соединения закроет сервер). */
void tls_stop(void);
