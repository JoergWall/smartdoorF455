#!/usr/bin/env bash
# Installs smartdoorF455 system-wide, independent of any home directory.
# Run it from the project directory after building; see "./install.sh --help".
# The script never deletes anything.
set -euo pipefail

SRC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
NAME=smartdoorF455
SERVICE="$NAME.service"
SERVICE_USER=smartdoor
SERVICE_GROUPS=(gpio dialout video)

PREFIX=/usr/local
CONFIG_DIR=/etc/$NAME
STATE_DIR=/var/lib/$NAME
UNIT_DIR=$PREFIX/lib/systemd/system
OLD_UNIT=/etc/systemd/system/$SERVICE # takes precedence over UNIT_DIR while it exists

BUILD_DIR="$SRC_DIR/build-release"
CONFIG_SOURCE=""
SNAPSHOT_SOURCE=""
DESTDIR=""
ACTIVATE=false

usage() {
    cat <<USAGE
Usage: sudo ./install.sh [options]

Installs:
  $PREFIX/bin/$NAME                             program
  $PREFIX/lib/$NAME/librsid.so                  RealSense ID library (private copy)
  $PREFIX/share/$NAME/                          GIFs, fonts, example configuration
  $UNIT_DIR/$SERVICE     systemd unit
  $CONFIG_DIR/config.toml                       configuration (never overwritten)
  $STATE_DIR/snapshots                      snapshots

Without --activate only files are installed; a running service is not touched.

Options:
  --config FILE      use FILE as the initial configuration
  --snapshots DIR    copy existing snapshots from DIR
  --activate         switch the systemd service to the installed version and restart it;
                     if it does not start, the previous unit is restored
  --build-dir DIR    build directory (default: build-release)
  --destdir DIR      install into DIR for inspection only (no root, no user, no service)
  -h, --help         show this help
USAGE
}

die() { echo "Error: $*" >&2; exit 1; }
say() { echo "==> $*"; }

while [ $# -gt 0 ]; do
    case "$1" in
        --config|--snapshots|--build-dir|--destdir)
            if [ $# -lt 2 ] || [ -z "$2" ]; then
                die "$1 requires a value"
            fi
            case "$1" in
                --config) CONFIG_SOURCE="$2" ;;
                --snapshots) SNAPSHOT_SOURCE="$2" ;;
                --build-dir) BUILD_DIR="$2" ;;
                --destdir) DESTDIR="$2" ;;
            esac
            shift ;;
        --activate) ACTIVATE=true ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; die "unknown option: $1" ;;
    esac
    shift
done

if [ -n "$DESTDIR" ]; then
    if $ACTIVATE; then
        die "--destdir cannot be combined with --activate"
    fi
    mkdir -p "$DESTDIR"
    DESTDIR="$(cd "$DESTDIR" && pwd)"
elif [ "$(id -u)" -ne 0 ]; then
    die "please run with sudo (or use --destdir DIR to try it out without root)"
fi

# Ownership needs root and the service user; skipped for --destdir.
own() {
    if [ -z "$DESTDIR" ]; then
        chown "$@"
    fi
}

check_sources() {
    if [ ! -f "$BUILD_DIR/cmake_install.cmake" ]; then
        die "no build found in $BUILD_DIR. Build first (without sudo):
  cmake --preset release -DSMARTDOOR_RUNTIME_OUTPUT_DIRECTORY=\"$SRC_DIR/build-release/bin\"
  cmake --build build-release -j2"
    fi
    if [ -n "$CONFIG_SOURCE" ] && [ ! -f "$CONFIG_SOURCE" ]; then
        die "configuration not found: $CONFIG_SOURCE"
    fi
    if [ -n "$SNAPSHOT_SOURCE" ] && [ ! -d "$SNAPSHOT_SOURCE" ]; then
        die "snapshot directory not found: $SNAPSHOT_SOURCE"
    fi
}

create_user() {
    if [ -n "$DESTDIR" ]; then
        return
    fi
    local group
    for group in "${SERVICE_GROUPS[@]}"; do
        if ! getent group "$group" >/dev/null; then
            die "group '$group' does not exist (needed for GPIO, camera serial port and video)"
        fi
    done
    if ! id -u "$SERVICE_USER" >/dev/null 2>&1; then
        say "Creating system user '$SERVICE_USER' (no login)"
        useradd --system --user-group --no-create-home --home-dir "$STATE_DIR" --shell /usr/sbin/nologin "$SERVICE_USER"
    fi
}

install_program() {
    say "Installing program, library, GIFs, fonts and systemd unit to $DESTDIR$PREFIX"
    DESTDIR="$DESTDIR" cmake --install "$BUILD_DIR" --prefix "$PREFIX" --component "$NAME" --strip
    # CMake writes its file list into the build directory; keep it writable for the owner of the build.
    local manifest="$BUILD_DIR/install_manifest_$NAME.txt"
    if [ -e "$manifest" ]; then
        own --reference="$BUILD_DIR/CMakeCache.txt" "$manifest"
    fi
}

install_config() {
    local target="$DESTDIR$CONFIG_DIR/config.toml"
    install -d -m 0750 "$DESTDIR$CONFIG_DIR"
    if [ -e "$target" ]; then
        say "Keeping existing configuration $target"
    else
        say "Installing ${CONFIG_SOURCE:-the example configuration (please edit it)} as $target"
        # 0640: contains the bot token and MQTT password.
        install -m 0640 "${CONFIG_SOURCE:-$SRC_DIR/bin/config.toml.example}" "$target"
    fi
    own "root:$SERVICE_USER" "$CONFIG_DIR" "$CONFIG_DIR/config.toml"
    if grep -qE '^[^#]*"(/home|~)/' "$target"; then
        echo "Warning: $target contains paths inside a home directory; the service cannot read them." >&2
    fi
}

install_snapshots() {
    local target="$DESTDIR$STATE_DIR/snapshots"
    install -d -m 0750 "$DESTDIR$STATE_DIR" "$target"
    if [ -n "$SNAPSHOT_SOURCE" ]; then
        say "Copying snapshots from $SNAPSHOT_SOURCE (the originals stay there)"
        find "$SNAPSHOT_SOURCE" -maxdepth 1 -type f -name 'snapshot_*.jpg' -exec cp -pu -t "$target" {} +
    fi
    own -R "$SERVICE_USER:$SERVICE_USER" "$STATE_DIR"
}

activate() {
    local backup=""
    say "Switching $SERVICE to $UNIT_DIR"
    if [ -e "$OLD_UNIT" ]; then
        backup="$OLD_UNIT.before-install-$(date +%Y%m%d_%H%M%S)"
        systemctl disable "$SERVICE" # removes the boot symlink only; the service keeps running
        mv -- "$OLD_UNIT" "$backup"
    fi
    systemctl daemon-reload
    if systemctl enable "$SERVICE" && systemctl restart "$SERVICE" && sleep 5 && systemctl is-active --quiet "$SERVICE"; then
        say "$SERVICE is running from $PREFIX/bin/$NAME"
        if [ -n "$backup" ]; then
            say "Previous unit saved as $backup"
        fi
        return
    fi
    echo "Error: $SERVICE did not start; see: journalctl -u $SERVICE -n 50" >&2
    if [ -n "$backup" ]; then
        echo "Restoring the previous unit" >&2
        systemctl disable "$SERVICE" || true
        mv -- "$backup" "$OLD_UNIT"
        systemctl daemon-reload
        systemctl enable "$SERVICE"
        systemctl restart "$SERVICE"
    fi
    exit 1
}

check_sources
create_user
install_program
install_config
install_snapshots

if $ACTIVATE; then
    activate
elif [ -z "$DESTDIR" ]; then
    say "Files installed. A running service was not changed."
    say "Check $CONFIG_DIR/config.toml, then switch over: sudo ./install.sh --build-dir \"$BUILD_DIR\" --activate"
fi
