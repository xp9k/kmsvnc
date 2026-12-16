#!/bin/bash
# Проверка буфера обмена kmsvnc в контейнере (Ubuntu 24.04: xvfb xclip sway wl-clipboard).
#   run_clip_tests.sh <каталог сборки> [x11|wayland ...]
# Каталог сборки - kmsvnc и kmsvnc-clipboard (CMake src/), рядом собирается tests/clip_server.c.
set -euo pipefail
BUILD=$1
shift
BACKENDS=${*:-x11 wayland}
HERE=$(cd "$(dirname "$0")" && pwd)
CLIP_CFLAGS=${CLIP_CFLAGS:-}
LVS=${KMSVNC_LIBVNCSERVER_PREFIX:?каталог установки libvncserver}

cc -O1 -g -Wall -Wno-unused-parameter -Wno-format-truncation $CLIP_CFLAGS -o "$BUILD/clip_server" "$HERE/clip_server.c" \
    "$HERE/../src/clipboard.c" "$HERE/../src/clip_io.c" "$HERE/../src/clip_session.c" "$HERE/../src/thumbnail.c" \
    -iquote "$HERE/../src" -I"$LVS/include" $(pkg-config --cflags libdrm libva json-c xkbcommon) \
    "$LVS/lib/libvncserver.a" $(pkg-config --libs json-c zlib libjpeg libpng) -lpthread

# Пользователь сеанса - uid 1000 (в образе Ubuntu это ubuntu).
getent passwd 1000 >/dev/null || useradd -m -u 1000 student
TEST_USER=$(getent passwd 1000 | cut -d: -f1)
export TEST_USER
install -d -o "$TEST_USER" -m 700 /run/user/1000
mkdir -p /usr/local/libexec
install -m 755 "$BUILD/kmsvnc-clipboard" /usr/local/libexec/kmsvnc-clipboard
export KMSVNC_CLIPBOARD_AGENT=/usr/local/libexec/kmsvnc-clipboard

status=0
for backend in $BACKENDS; do
    echo "=== $backend"
    mkdir -p /run/systemd/seats /run/systemd/sessions
    printf 'ACTIVE=c1\nACTIVE_UID=1000\n' > /run/systemd/seats/seat0
    extra=""
    [ "$backend" = x11 ] && extra="DISPLAY=:99"
    printf 'UID=1000\nUSER=%s\nACTIVE=1\nTYPE=%s\nCLASS=user\nREMOTE=0\n%s\n' "$TEST_USER" "$backend" "$extra" > /run/systemd/sessions/c1
    pids=()
    if [ "$backend" = x11 ]; then
        runuser -u "$TEST_USER" -- Xvfb :99 -nolisten tcp >/dev/null 2>&1 &
        pids+=($!)
        sleep 1
        runuser -u "$TEST_USER" -- env DISPLAY=:99 XDG_SESSION_ID=c1 sleep 1000 &
        pids+=($!)
    else
        printf 'output HEADLESS-1 resolution 640x480\n' > /tmp/sway.conf
        runuser -u "$TEST_USER" -- env XDG_RUNTIME_DIR=/run/user/1000 WLR_BACKENDS=headless WLR_RENDERER=pixman \
            WLR_LIBINPUT_NO_DEVICES=1 sway -c /tmp/sway.conf >/tmp/sway.log 2>&1 &
        pids+=($!)
        for _ in $(seq 50); do ls /run/user/1000 | grep -q '^wayland-[0-9]*$' && break; sleep 0.2; done
        export TEST_WAYLAND_DISPLAY=$(ls /run/user/1000 | grep '^wayland-[0-9]*$' | head -1)
        runuser -u "$TEST_USER" -- env WAYLAND_DISPLAY=$TEST_WAYLAND_DISPLAY XDG_SESSION_ID=c1 sleep 1000 &
        pids+=($!)
    fi
    CLIP_DEBUG=1 "$BUILD/clip_server" 5999 > /tmp/server-$backend.log 2>&1 &
    server=$!
    sleep 0.5
    if ! python3 "$HERE/clip_test.py" 5999 "$backend"; then
        status=1
        echo "--- server log"; tail -40 /tmp/server-$backend.log
        if [ "$backend" = wayland ]; then echo "--- sway log"; tail -20 /tmp/sway.log; fi
    fi
    kill $server 2>/dev/null; wait $server 2>/dev/null || true
    pkill -u "$TEST_USER" 2>/dev/null || true
    for pid in "${pids[@]}"; do kill $pid 2>/dev/null || true; done
    sleep 0.5
    echo "--- server log (tail)"; tail -12 /tmp/server-$backend.log
done
exit $status
