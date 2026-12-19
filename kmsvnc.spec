# kmsvnc для МОС: VNC-сервер, читающий кадр напрямую из DRM/KMS.
# Работает в X11, Wayland (KWin, GNOME) и на экране входа без портала.
# Сборка: build.sh (окружение МОС 12, пакет для МОС 12 и 13).
# Пакет содержит только программу: службу, пароль и порт настраивает
# мастер dno-tool, так же как для x11vnc.

%global commit      190db24b727e556e234497c1ce38b88cd6668544
%global shortcommit 190db24
%global snapdate    20240625
# libvncserver встраивается статически: системная в МОС 12 (0.9.13) и МОС 13
# (0.9.15) различается раскладкой структур под одним soname.
%global lvs_version 0.9.15

Name:           kmsvnc
Version:        0.0.6
Release:        17.%{snapdate}git%{shortcommit}.dno%{?dist}
Summary:        VNC-сервер экрана через DRM/KMS (X11, Wayland, консоль)
Group:          Networking/Remote access
License:        GPLv3 and GPLv2+
URL:            https://github.com/xp9k/kmsvnc
Source0:        %{name}-%{commit}.tar.gz
Source1:        libvncserver-%{lvs_version}.tar.gz
# Исправление libvncserver (не PatchN: autosetup применил бы его к kmsvnc).
Source2:        libvncserver-detach-client-thread.patch

BuildRequires:  cmake
BuildRequires:  gcc
BuildRequires:  make
BuildRequires:  patch
BuildRequires:  pkgconfig(libdrm)
BuildRequires:  pkgconfig(zlib)
BuildRequires:  pkgconfig(libjpeg)
BuildRequires:  pkgconfig(libpng)
BuildRequires:  pkgconfig(xkbcommon)
BuildRequires:  pkgconfig(libva)
BuildRequires:  pkgconfig(libva-drm)
BuildRequires:  pkgconfig(egl)
BuildRequires:  pkgconfig(glesv2)
BuildRequires:  pkgconfig(gbm)
BuildRequires:  pkgconfig(json-c)
# TLS на порту VNC (сертификаты вместо пароля для ядра dno-tool).
BuildRequires:  pkgconfig(gnutls)
# Помощник буфера обмена: X11 (XFixes) и Wayland (wlr-data-control).
BuildRequires:  pkgconfig(x11)
BuildRequires:  pkgconfig(xfixes)
BuildRequires:  pkgconfig(wayland-client)
BuildRequires:  pkgconfig(wayland-scanner)

%description
kmsvnc читает изображение экрана напрямую из буфера кадра DRM/KMS и
передаёт его по протоколу VNC, ввод эмулирует через uinput. Не зависит
от графического окружения: работает в сеансах X11 и Wayland, на экране
входа и в текстовой консоли, без запроса разрешения у пользователя.

Сборка dno-tool: добавлена поддержка буферов ABGR/XBGR (KWin 6 на Intel).
NVIDIA, Intel, AMD: импорт текущего буфера экрана через EGL DMA-BUF,
чтение через GLES (VAAPI - запасной путь для Intel и AMD).
Миниатюры dno-tool и окно VNC на больших экранах: кадр, уменьшенный по
запросу клиента в целое число раз.
Захват по запросам клиентов, изменения отмечаются плитками 64×64.
libvncserver %{lvs_version} встроена статически (одинаково на МОС 12 и 13).
Буфер обмена с сеансом пользователя (X11 и Wayland): текст и файлы с папками,
через помощника kmsvnc-clipboard, запущенного от имени пользователя.
TLS 1.3 на том же порту VNC: клиент с доверенным сертификатом получает экран
без пароля, остальные - вход по паролю VNC (или отказ с --tls-only).
Служба в пакет не входит, её создаёт мастер настройки dno-tool.

%prep
%autosetup -n %{name}-%{commit} -p1 -a 1
patch -d libvncserver-LibVNCServer-%{lvs_version} -p1 < %{SOURCE2}

%build
# Только серверная часть: без TLS/SASL/websockets и примеров. VNC Auth
# реализован внутри libvncserver, внешняя криптография не нужна.
cmake -S libvncserver-LibVNCServer-%{lvs_version} -B _lvs_build \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_FLAGS="%{optflags}" \
    -DCMAKE_INSTALL_PREFIX="$PWD/_lvs" \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DBUILD_SHARED_LIBS=OFF \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DWITH_OPENSSL=OFF -DWITH_GNUTLS=OFF -DWITH_GCRYPT=OFF -DWITH_SASL=OFF \
    -DWITH_WEBSOCKETS=OFF -DWITH_SYSTEMD=OFF -DWITH_LZO=OFF \
    -DWITH_TIGHTVNC_FILETRANSFER=OFF -DWITH_SDL=OFF -DWITH_GTK=OFF -DWITH_QT=OFF \
    -DWITH_LIBSSHTUNNEL=OFF -DWITH_FFMPEG=OFF -DWITH_XCB=OFF \
    -DWITH_EXAMPLES=OFF -DWITH_TESTS=OFF
cmake --build _lvs_build %{?_smp_mflags}
cmake --install _lvs_build
cmake -S . -B _build \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=%{_prefix} \
    -DCMAKE_C_FLAGS="%{optflags}" \
    -DCMAKE_INSTALL_LIBEXECDIR=%{_libexecdir} \
    -DKMSVNC_LIBVNCSERVER_PREFIX="$PWD/_lvs"
cmake --build _build %{?_smp_mflags}

%install
DESTDIR=%{buildroot} cmake --install _build
cp libvncserver-LibVNCServer-%{lvs_version}/COPYING COPYING.libvncserver

%files
%license LICENSE COPYING.libvncserver
%doc README.md
%{_bindir}/kmsvnc
%{_libexecdir}/kmsvnc-clipboard

%changelog
* Sat Dec 19 2026 dno-tool - 0.0.6-17.20240625git190db24.dno
- TLS 1.3 на порту VNC (--tls-key, --tls-trust, --tls-only): kmsvnc сам принимает подключения,
  клиент, начавший с TLS, проходит рукопожатие в своём потоке (не дольше 10 с) и допускается,
  только если его сертификат побайтно совпадает с доверенным (срок и цепочка не проверяются: часы
  хостов бывают сброшены), затем получает экран без пароля VNC. Клиент без TLS получает прежний
  вход по паролю; без пароля или с --tls-only ему отказывается. Без ключей TLS поведение прежнее.

* Wed Dec 16 2026 dno-tool - 0.0.6-16.20240625git190db24.dno
- Буфер обмена с графическим сеансом пользователя за экраном (X11 и Wayland KWin): текст в обе
  стороны (Extended Clipboard, UTF-8) и файлы с папками (расширение 0x444E4F46 для окна VNC
  dno-tool). Wayland - протокол ext-data-control-v1 (KWin 6) или wlr-data-control.
  Сеанс берётся из logind (seat0), с буфером работает помощник kmsvnc-clipboard от
  имени пользователя; при смене сеанса он перезапускается. Ключ --disable-clipboard выключает
  обмен.

* Mon Nov 23 2026 dno-tool - 0.0.6-15.20240625git190db24.dno
- После выхода пользователя kmsvnc показывал его рабочий стол (миниатюры, окно VNC), пока экран
  не просыпался от ввода: экран без буфера (выключен, смена сеанса) оставлял последний кадр
  бессрочно. Теперь, если буфера не было дольше 2 с с последнего снимка (на миг он может пропасть при
  смене режима), отдаётся чёрный кадр. Время считается от последнего снимка с буфером: без клиентов
  экран не снимается, и первая миниатюра после простоя иначе показывала бы старый кадр.
- Буфер, который нельзя прочитать (экран входа в другом режиме, смена выходов), раньше тоже
  оставлял последний кадр бессрочно. Теперь после двух неудачных снимков подряд и 3 с без
  хорошего снимка kmsvnc завершается, служба запускает его заново с новой геометрией (EGL, VAAPI, mmap).
- Путь mmap (виртуальные машины: virtio_gpu, vmwgfx, vboxvideo, bochs и др.) читал буфер, отображённый
  при запуске, и не замечал нового буфера после выхода пользователя; теперь переотображает его при
  смене буфера на экране.

* Mon Nov 09 2026 dno-tool - 0.0.6-14.20240625git190db24.dno
- Изменения кадра отмечаются плитками 64×64 вместо одного общего
  прямоугольника (на 4K часы в одном углу и курсор в другом отправляли весь
  экран); копируются только изменённые плитки.
- Экран снимается, только пока клиент ждёт кадр, и сразу по запросу или
  вводу, не чаще --fps; после секунды без изменений и ввода - раз в 100 мс.
  Один монитор читается сразу в буфер сервера.
- Расширение миниатюр: снимок по запросу (версия 2) и «живой» клиент
  0x444E4F4C - уменьшенный кадр с полной частотой для окна VNC (версия 3).
- Изменение только в первых двух пикселях кадра больше не теряется.
- С --debug раз в 10 с пишется статистика захвата.

* Mon Nov 09 2026 dno-tool - 0.0.6-10.20240625git190db24.dno
- Intel и AMD: захват через EGL DMA-BUF с текущим буфером экрана на каждом
  кадре. Прежний захват VAAPI импортировал один буфер при запуске, и после
  page flip Xorg или входа пользователя отдавал застывшую картинку: ввод
  работал, но изменения экрана не приходили.
- Запасной захват VAAPI пересоздаёт поверхность при смене буфера экрана.
- EGL принимает буферы с несколькими плоскостями (Intel CCS), GBM открывается
  на render node с правом записи (iris на fd карты только для чтения падал),
  без конфигураций pbuffer берётся любая конфигурация GLES2 (Mesa GBM).
- Пробуждение экрана (-w) нажатием Shift: прежнее перемещение мыши в угол
  экрана открывало обзор окон KWin при каждом запуске службы.
- Причина отказа захвата EGL пишется в журнал.
- Сведения о захвате сразу попадают в журнал (построчный stdout).

* Sat Nov 07 2026 dno-tool - 0.0.6-9.20240625git190db24.dno
- libvncserver 0.9.15 встроена статически: системная библиотека МОС 12 и 13
  различается раскладкой структур под одним soname, 0.9.13 теряет буферы
  Zlib/Tight при каждом отключении клиента.
- Если подключены только клиенты миниатюр, экран снимается раз в секунду.
- Освобождение записи расширения миниатюр при отключении клиента.
- Патч libvncserver: поток клиента отсоединяется после отключения (стек и
  TLS каждого отключившегося клиента оставались до остановки сервера).

* Sat Nov 07 2026 dno-tool - 0.0.6-7.20240625git190db24.dno
- Расширение миниатюр dno-tool: клиент запрашивает размер, сервер
  отдаёт ему кадр, уменьшенный в целое число раз. Остальные клиенты
  получают полный кадр.

* Sat Nov 07 2026 dno-tool - 0.0.6-6.20240625git190db24.dno
- Определение схемы мониторов перенесено в C, внешний скрипт удалён.

* Fri Nov 06 2026 dno-tool - 0.0.6-5.20240625git190db24.dno
- Единый кадр всех мониторов NVIDIA с реальной геометрией KWin.
- Полный рабочий стол и стандартная схема мониторов ExtendedDesktopSize.

* Fri Nov 06 2026 dno-tool - 0.0.6-4.20240625git190db24.dno
- Абсолютная мышь без REL_X/REL_Y: Xorg/libinput принимает координаты.
- Пробуждение экрана через абсолютные события.
- Горизонтальная прокрутка, Shift для символов, повторы клавиш.
- Поиск клавиш во всех раскладках, отпускание ввода при отключении.
- Захват NVIDIA через EGL DMA-BUF с учётом актуального framebuffer.
- Полные исходники в src/, сборка без загрузки исходников из GitHub.

* Thu Nov 05 2026 dno-tool - 0.0.6-3.20240625git190db24.dno
- Сборка в окружении МОС 12: один пакет для МОС 12 и МОС 13.
- Служба и настройки убраны из пакета, их создаёт мастер dno-tool.

* Thu Nov 05 2026 dno-tool - 0.0.6-2.20240625git190db24.dno
- Служба: бессрочные повторы запуска, по умолчанию -w (экран будится при
  запуске, иначе при погашенном экране kmsvnc не стартует).

* Thu Nov 05 2026 dno-tool - 0.0.6-1.20240625git190db24.dno
- Снимок 190db24, поддержка форматов ABGR/XBGR, служба systemd.
