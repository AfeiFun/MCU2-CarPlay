#!/bin/sh
# CarPlay Native Menu Icon Bind-Mount Helper
# Persists static manifest/icon under /home/thirdparty/carplay/webapp/tesla.carplay/
# Stages combined web-apps into /run/thirdparty/carplay/web-apps/ (tmpfs) and bind-mounts.
# Zero writes to read-only SquashFS rootfs; cold reboot reverts cleanly to stock.

set -eu

PERSIST_APP="/home/thirdparty/carplay/webapp/tesla.carplay"
STAGE_ROOT="/run/thirdparty/carplay"
STAGE_DIR="$STAGE_ROOT/web-apps"
TARGET="/usr/tesla/UI/assets/web-apps"

is_mounted() {
    grep -q " $TARGET " /proc/mounts 2>/dev/null
}

restart_qtcar_safely() {
    echo "[carplay-webapp] Restarting /service/qtcar..."
    sv restart /service/qtcar
    sleep 10
    NEW_PID=$(pidof QtCar 2>/dev/null || true)
    if [ -z "$NEW_PID" ]; then
        echo "[carplay-webapp] ERROR: QtCar did not come up; rolling back mount!" >&2
        if is_mounted; then umount "$TARGET" || true; fi
        sv restart /service/qtcar || true
        exit 1
    fi
    echo "[carplay-webapp] QtCar healthy (PID=$NEW_PID)"
}

do_mount() {
    NO_RESTART=0
    if [ "${1:-}" = "--no-restart" ]; then NO_RESTART=1; fi

    if [ ! -f "$PERSIST_APP/webapp.json" ] || [ ! -f "$PERSIST_APP/config" ]; then
        echo "[carplay-webapp] ERROR: Missing assets in $PERSIST_APP" >&2
        exit 1
    fi

    if is_mounted; then
        echo "[carplay-webapp] Updating tesla.carplay in-place on existing bind-mount at $TARGET (preserving siblings)..."
        rm -rf "$TARGET/tesla.carplay.new"
        cp -a "$PERSIST_APP" "$TARGET/tesla.carplay.new"
        chmod -R a+rX "$TARGET/tesla.carplay.new"
        rm -rf "$TARGET/tesla.carplay"
        mv "$TARGET/tesla.carplay.new" "$TARGET/tesla.carplay"
    else
        rm -rf "$STAGE_DIR"
        mkdir -p "$STAGE_DIR"
        cp -a "$TARGET/." "$STAGE_DIR/"
        cp -a "$PERSIST_APP" "$STAGE_DIR/tesla.carplay"
        chmod -R a+rX "$STAGE_DIR"

        mount --bind "$STAGE_DIR" "$TARGET"
        echo "[carplay-webapp] Bind-mounted $STAGE_DIR -> $TARGET"
    fi

    if [ "$NO_RESTART" -eq 0 ]; then
        restart_qtcar_safely
    fi
}

do_umount() {
    if is_mounted; then
        umount "$TARGET"
        echo "[carplay-webapp] Unmounted $TARGET"
    fi
    rm -rf "$STAGE_DIR"
    restart_qtcar_safely
}

do_status() {
    if is_mounted; then
        echo "MOUNTED: yes"
        grep " $TARGET " /proc/mounts
    else
        echo "MOUNTED: no"
    fi
    ls -la "$TARGET/tesla.carplay" 2>/dev/null || true
    ls -la /opt/games/run/i2v/*carplay* 2>/dev/null || true
}

case "${1:-status}" in
    mount)  do_mount "${2:-}" ;;
    umount) do_umount ;;
    status) do_status ;;
    *)
        echo "Usage: $0 {mount [--no-restart]|umount|status}" >&2
        exit 2
        ;;
esac
