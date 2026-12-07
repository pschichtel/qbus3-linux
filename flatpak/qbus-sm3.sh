#!/bin/bash
# Launcher for Qbus System Manager III inside the Flatpak.
# Every start: make sure a project folder has been granted via the desktop portal
# (the sandbox has no static filesystem access). First start (or new Qbus
# version): install runtime dependencies, install Qbus silently, register
# qbuszipshim.dll.
set -u

QBUS_VERSION="@QBUS_VERSION@"
SHARE=/app/share/qbus-sm3
SETUP_EXE=/app/extra/QbusSM3Setup.exe
JET_EXE=/app/extra/Jet40SP8_9xNT.exe
# jet40 is NOT installed via winetricks (it refuses 64-bit prefixes); see install_deps
WINETRICKS_VERBS="vb6run msxml3 mfc42 arial times courier tahoma"
QBUS_DIR='C:\Program Files (x86)\Qbus'

export WINEPREFIX="${WINEPREFIX:-$XDG_DATA_HOME/wine}"
export WINEDEBUG="${WINEDEBUG:--all}"
export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-winemenubuilder.exe=d}"
LOG="$XDG_DATA_HOME/qbus-sm3-setup.log"
DEPS_MARK="$WINEPREFIX/.qbus-sm3-deps"
QBUS_MARK="$WINEPREFIX/.qbus-sm3-version"
FOLDER_CONF="$XDG_CONFIG_HOME/qbus-sm3/project-folder"
NO_MONO_GECKO="mscoree=d;mshtml=d;winemenubuilder.exe=d"

# Wine needs a prefix before it can even show a message box
ensure_prefix() {
    [ -d "$WINEPREFIX/drive_c" ] && return 0
    mkdir -p "$(dirname "$LOG")"
    # no Mono/Gecko prompts: Qbus is VB6, it needs neither
    WINEDLLOVERRIDES="$NO_MONO_GECKO" wineboot -i >>"$LOG" 2>&1
}

msg() { # msg <icon: 64 info, 48 warning, 16 error> <text>
    ensure_prefix
    wine wscript //nologo 'Z:\app\share\qbus-sm3\msgbox.vbs' "$1" "$2" >/dev/null 2>&1
}

log() { echo "[$(date '+%F %T')] $*" >>"$LOG"; }

fail() {
    log "FAILED: $*"
    msg 16 "Qbus setup failed: $*

Details: $LOG
Run 'flatpak run @APP_ID@ --setup' to try again."
    exit 1
}

# Stop the bundled FTDI/SiLabs USB driver installers (useless under Wine, may hang)
# and a Qbus instance that setup might launch at the end, while setup runs.
setup_watchdog() {
    while kill -0 "$1" 2>/dev/null; do
        pkill -f -i 'CDM2[0-9]*.*\.exe|CP210xVCPInstaller|DPInst' 2>/dev/null
        sleep 1
    done
}

install_deps() {
    log "creating prefix $WINEPREFIX"
    ensure_prefix || fail "could not create the Wine prefix"
    log "winetricks $WINETRICKS_VERBS"
    winetricks -q --unattended $WINETRICKS_VERBS >>"$LOG" 2>&1 \
        || fail "winetricks could not install: $WINETRICKS_VERBS (needs internet on first start)"
    log "installing Jet 4.0 SP8"
    [ -f "$JET_EXE" ] || fail "Jet 4.0 installer missing in /app/extra (reinstall the Flatpak)"
    wine "$JET_EXE" /q >>"$LOG" 2>&1
    log "Jet installer exit code $?"
    wineserver -w
    [ -f "$WINEPREFIX/drive_c/windows/syswow64/msjet40.dll" ] \
        || fail "Jet 4.0 did not install (msjet40.dll missing)"
    touch "$DEPS_MARK"
}

install_qbus() {
    [ -f "$SETUP_EXE" ] || fail "Qbus installer missing in /app/extra (reinstall the Flatpak)"
    log "installing Qbus $QBUS_VERSION"
    wine "$SETUP_EXE" /VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP- \
        /LOG='C:\qbus-setup.log' >>"$LOG" 2>&1 &
    local pid=$!
    setup_watchdog "$pid" &
    wait "$pid"
    local rc=$?
    sleep 2
    pkill -f -i 'qbus3\.exe' 2>/dev/null
    wineserver -w
    [ $rc -eq 0 ] || fail "Qbus installer exited with code $rc"

    log "registering qbuszipshim.dll"
    install -m644 "$SHARE/qbuszipshim.dll" "$WINEPREFIX/drive_c/windows/syswow64/qbuszipshim.dll" \
        || fail "could not copy qbuszipshim.dll"
    wine 'C:\windows\syswow64\regsvr32.exe' /s 'C:\windows\syswow64\qbuszipshim.dll' >>"$LOG" 2>&1 \
        || fail "could not register qbuszipshim.dll"
    if wine 'C:\windows\syswow64\cscript.exe' //nologo 'Z:\app\share\qbus-sm3\zipshim-selftest.vbs' >>"$LOG" 2>&1; then
        log "zip shim self-test: PASS"
    else
        log "zip shim self-test: FAIL"
        msg 48 "Qbus is installed, but the zip fix self-test failed.
Uploading/restoring zipped QDBs to the SD card may not work.
Details: $LOG"
    fi
    echo "$QBUS_VERSION" >"$QBUS_MARK"
}

# Ask the user for the project folder via the FileChooser portal. The portal
# grants read/write access to that folder only and remembers the grant.
choose_folder() {
    local path rc
    path=$(/app/bin/qbus-portal-folder "Choose the folder for your Qbus projects (QDB files)" 2>>"$LOG")
    rc=$?
    case $rc in
        0)
            if [ ! -d "$path" ] || [ ! -w "$path" ]; then
                log "portal returned an unusable folder: $path"
                msg 16 "The chosen folder cannot be written to:
$path

Start Qbus again to choose another folder."
                exit 1
            fi
            mkdir -p "$(dirname "$FOLDER_CONF")"
            printf '%s\n' "$path" >"$FOLDER_CONF"
            log "project folder: $path"
            ;;
        1)
            msg 48 "Qbus needs a project folder for your QDB files.
Start Qbus again to choose one."
            exit 1
            ;;
        2)
            msg 16 "No desktop portal for choosing folders was found.

This app has no other access to your files, so it needs
xdg-desktop-portal with a file chooser (GNOME, KDE, ...).
Details: $LOG"
            exit 1
            ;;
        *)
            msg 16 "Choosing the project folder failed.
Details: $LOG"
            exit 1
            ;;
    esac
}

ensure_folder() {
    local p
    p=$(cat "$FOLDER_CONF" 2>/dev/null)
    if [ -n "$p" ] && [ -d "$p" ] && [ -w "$p" ]; then return 0; fi
    [ -n "$p" ] && log "stored project folder no longer accessible: $p"
    choose_folder
}

# Show the granted folder as drive Q: and as the Wine user's Documents folder
# (the default location in file dialogs).
link_project_folder() {
    local qhome docs
    qhome=$(cat "$FOLDER_CONF")
    ln -sfn "$qhome" "$WINEPREFIX/dosdevices/q:"
    docs="$WINEPREFIX/drive_c/users/$USER/Documents"
    if [ -d "$docs" ] && [ ! -L "$docs" ]; then
        rmdir "$docs" 2>/dev/null || mv "$docs" "$docs.wine-original"
    fi
    [ -L "$docs" ] && [ "$(readlink "$docs")" = "$qhome" ] || ln -sfn "$qhome" "$docs"
}

case "${1:-}" in
    --setup) rm -f "$DEPS_MARK" "$QBUS_MARK"; shift ;;
    --choose-folder) rm -f "$FOLDER_CONF"; shift ;;
    --winecfg) exec winecfg ;;
    --shell) exec bash ;;
esac

mkdir -p "$(dirname "$LOG")"
ensure_prefix
ensure_folder

if [ ! -f "$DEPS_MARK" ] || [ "$(cat "$QBUS_MARK" 2>/dev/null)" != "$QBUS_VERSION" ]; then
    msg 64 "Qbus System Manager III $QBUS_VERSION will now be set up.

This needs an internet connection and takes a few minutes.
Qbus starts automatically when setup is done."
    [ -f "$DEPS_MARK" ] || install_deps
    install_qbus
    log "setup complete"
fi

link_project_folder

# open .qdb files passed on the command line
args=()
for a in "$@"; do
    if [ -e "$a" ]; then args+=("$(winepath -w "$a")"); else args+=("$a"); fi
done

cd "$WINEPREFIX/drive_c/Program Files (x86)/Qbus" 2>/dev/null || true
exec wine "$QBUS_DIR\\Qbus3.exe" "${args[@]}"
