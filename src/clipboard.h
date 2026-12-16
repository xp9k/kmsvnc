#pragma once

#include <rfb/rfb.h>

/*
 * Буфер обмена: текст в обе стороны и файлы для окна VNC dno-tool.
 *
 * Текст идёт стандартно: Extended Clipboard libvncserver (UTF-8) и классический
 * ServerCutText/ClientCutText для клиентов без него. Буфер сеанса читает и
 * пишет помощник kmsvnc-clipboard (clip_io.h), kmsvnc запускает его от имени
 * пользователя активного сеанса, когда подключается клиент с буфером обмена.
 *
 * Файлы - расширение dno-tool (версия 1):
 *   1. Клиент добавляет KMSVNC_FILES_ENCODING в SetEncodings.
 *   2. Сервер отвечает сообщением KMSVNC_FILES_MESSAGE с JSON
 *      {"t":"hello","v":1,"session":bool,"user":"..."}; session - буфер сеанса
 *      доступен (помощник запущен). Повторяется при смене сеанса.
 *   3. Сообщение в обе стороны: u8 тип (0xC5), u8 вид, u16 0, u32 длина, данные.
 *      Вид 1 - объект JSON, вид 2 - u32 номер передачи и порция файла.
 *   4. Файлы с хоста: сервер присылает {"t":"offer","id","files","dirs","bytes","name"}
 *      при копировании файлов на хосте (files 0 - в буфере больше нет файлов),
 *      клиент просит {"t":"fetch","x","id"}, сервер отвечает {"t":"start","x",
 *      "files","dirs","bytes"}, затем на каждый элемент {"t":"entry","x","path",
 *      "dir","size","mode","mtime"} и порции файла, в конце {"t":"done","x"}.
 *   5. Файлы на хост: клиент шлёт {"t":"push","x","files","dirs","bytes"}, элементы
 *      и порции так же, затем {"t":"done","x"}; сервер подтверждает записанное
 *      {"t":"ack","x","bytes"} (клиент держит не больше окна неподтверждённых
 *      байт) и в конце {"t":"pushed","x"}: файлы лежат на хосте и уже в буфере
 *      сеанса.
 *   6. {"t":"cancel","x"} от клиента прерывает передачу, {"t":"error","x","code",
 *      "path","detail"} от сервера сообщает об ошибке.
 * Номера передач x выбирает клиент. Пути - относительные, через «/».
 */

#define KMSVNC_FILES_ENCODING 0x444E4F46 /* "DNOF" */
#define KMSVNC_FILES_MESSAGE 0xC5
#define KMSVNC_FILES_VERSION 1

/* Расширение и обработчики текста (до rfbInitServer). */
void clipboard_init(rfbScreenInfoPtr server);
/* Поток, который следит за сеансом и запускает помощника (после rfbInitServer). */
void clipboard_start(void);
void clipboard_stop(void);
