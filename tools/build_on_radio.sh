#!/usr/bin/env bash
# Build mrrc-watch on radio.vlsc.net (the 8-core Mac mini) instead of this SBC.
#
#   ./tools/build_on_radio.sh          # sync + build + fetch artefacts
#   ./tools/build_on_radio.sh flash    # ... and flash the panel
#
# radio.vlsc.net is LideMac-mini.local — the same host as 192.168.1.228.  It has
# ESP-IDF 5.4 in ~/esp-idf (the version this project is built with) and 6.1 in
# ~/esp-idf-6.1.  Those two are NOT interchangeable for this project: the
# panel/touch/codec components here are resolved against 5.4.
#
# Notes that cost time to find:
#   * the remote path must stay RELATIVE — an unquoted ~ is expanded locally and
#     becomes /home/... which macOS refuses to create (autofs owns /home)
#   * sdkconfig is generated and excluded from rsync; after a defaults reset,
#     the local one is copied over SSH so credentials stay out of Git while the
#     remote build still uses the same provisioning
#   * the component manager needs the LAN proxy (proxy.env) or it crawls
set -euo pipefail

REMOTE_HOST=${REMOTE_HOST:-radio.vlsc.net}
REMOTE_USER=${REMOTE_USER:-cheenle}
REMOTE=dev/mrrc-watch
IDF=${IDF:-esp-idf}            # on the remote: ~/$IDF

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# No device attached must not abort the build: with `set -e` a failing
# command substitution here used to exit before compiling anything.
PORT=${MRRC_PORT:-$(ls /dev/ttyACM* 2>/dev/null | head -1 || true)}

PROXY_ENV=""
if [ -f "$HERE/proxy.env" ]; then
    set -a; . "$HERE/proxy.env"; set +a
    PROXY_ENV="http_proxy=${MRRC_HTTP_PROXY:-} https_proxy=${MRRC_HTTP_PROXY:-} no_proxy='${MRRC_NO_PROXY:-}'"
    [ -n "${MRRC_HTTP_PROXY:-}" ] && echo "== proxy: $MRRC_HTTP_PROXY =="
fi

echo "== sync source -> $REMOTE_USER@$REMOTE_HOST:$REMOTE =="
ssh "$REMOTE_USER@$REMOTE_HOST" "mkdir -p $REMOTE"
rsync -a --delete \
      --exclude build --exclude managed_components \
      --exclude sdkconfig --exclude sdkconfig.old --exclude .git \
      "$HERE/" "$REMOTE_USER@$REMOTE_HOST:$REMOTE/"

echo "== prepare remote config on $REMOTE_HOST ($IDF) =="
# Two layers, both explicit:
#   sdkconfig.defaults        tracked, no secrets (Wi-Fi/server/cert empty)
#   sdkconfig.defaults.local  untracked, a developer's own bench credentials
# Copying a whole local sdkconfig instead (what this used to do) silently froze
# every build at whatever that file happened to contain — that is how a stale
# sdkconfig kept CONFIG_ESP_TLS_INSECURE off while the tracked defaults asked
# for it.
LOCAL_DEFAULTS=";sdkconfig.defaults.local"
if [ ! -f "$HERE/sdkconfig.defaults.local" ]; then
    LOCAL_DEFAULTS=""
else
    echo "   using sdkconfig.defaults.local (bench credentials, untracked)"
fi
ssh "$REMOTE_USER@$REMOTE_HOST" "cd $REMOTE && zsh -c '
    source ~/$IDF/export.sh >/dev/null 2>&1
    export SDKCONFIG_DEFAULTS=\"sdkconfig.defaults$LOCAL_DEFAULTS\"
    if [ ! -f sdkconfig ] || [ sdkconfig -ot sdkconfig.defaults ] || [ sdkconfig -ot sdkconfig.defaults.local ]; then
        rm -f sdkconfig sdkconfig.old
        idf.py set-target esp32s3 >/dev/null
    fi'"

echo "== build on $REMOTE_HOST ($IDF) =="
ssh "$REMOTE_USER@$REMOTE_HOST" "cd $REMOTE && $PROXY_ENV zsh -c '
    source ~/$IDF/export.sh >/dev/null 2>&1
    export SDKCONFIG_DEFAULTS=\"sdkconfig.defaults$LOCAL_DEFAULTS\"
    idf.py build'" 2>&1 | tail -25

echo "== fetch artefacts =="
mkdir -p "$HERE/build-radio"
rsync -a \
    "$REMOTE_USER@$REMOTE_HOST:$REMOTE/build/mrrc_watch.bin" \
    "$REMOTE_USER@$REMOTE_HOST:$REMOTE/build/bootloader/bootloader.bin" \
    "$REMOTE_USER@$REMOTE_HOST:$REMOTE/build/partition_table/partition-table.bin" \
    "$HERE/build-radio/"
ls -l "$HERE/build-radio/"

if [ "${1:-}" = flash ]; then
    echo "== flash $PORT =="
    for pid in $(pgrep -f 'console[.]py' || true); do kill "$pid" 2>/dev/null || true; done
    sleep 1
    cd "$HERE/build-radio"
    # dout / 16 MB: the factory bootloader header is e9 03 02 4f; flashing qio
    # makes this board boot-loop with "ets_loader.c 78".
    ~/esp/bin/esptool.py -p "$PORT" -b 921600 --after watchdog-reset write_flash \
        --flash_mode dout --flash_size 16MB --flash_freq 80m \
        0x0 bootloader.bin 0x8000 partition-table.bin 0x10000 mrrc_watch.bin
fi

echo "== done =="
