#!/bin/bash
# Launcher for Qbus System Manager III inside the Flatpak.
# Every start: make sure a project folder has been granted via the desktop portal
# (the sandbox has no static filesystem access). First start (or new Qbus
# version): install runtime dependencies, install Qbus silently, register
# qbuszipshim.dll.
set -u

# written by apply_extra at install time, from the installer's file name
QBUS_VERSION=$(cat /app/extra/qbus-version 2>/dev/null || echo unknown)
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

TITLE="Qbus System Manager III"

msg() { # msg info|warning|error <text>
    local rc
    echo "[$1] $2" >>"$LOG" 2>/dev/null
    zenity "--$1" --title="$TITLE" --no-markup --width=440 --text="$2" >/dev/null 2>&1
    rc=$?
    # 0 = OK, 1 = closed; anything else means the dialog itself failed (e.g. its
    # icon could not be loaded): fall back to the plain, icon-less text window
    if [ $rc -gt 1 ]; then
        printf '%s\n' "$2" | zenity --text-info --title="$TITLE" --width=480 --height=240 >/dev/null 2>&1
    fi
}

# Native progress window (zenity) fed through a file descriptor. Writes are best
# effort: if the user closes the window, setup simply continues without it.
PROGRESS_FD=""
trap '' PIPE
progress_start() {
    exec {PROGRESS_FD}> >(zenity --progress --title="$TITLE" --text="Preparing setup..." \
        --percentage=0 --auto-close --no-cancel --width=460 >/dev/null 2>&1)
}
progress() { # progress <percent> <text>
    [ -n "$PROGRESS_FD" ] || return 0
    printf '%s\n# %s\n' "$1" "$2" 1>&"$PROGRESS_FD" 2>/dev/null || true
}
progress_end() {
    [ -n "$PROGRESS_FD" ] || return 0
    printf '100\n' 1>&"$PROGRESS_FD" 2>/dev/null || true
    exec {PROGRESS_FD}>&-
    PROGRESS_FD=""
}

log() { echo "[$(date '+%F %T')] $*" >>"$LOG"; }

fail() {
    log "FAILED: $*"
    progress_end
    msg error "Qbus setup failed: $*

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

verb_label() {
    case $1 in
        vb6run) echo "Visual Basic 6 runtime" ;;
        msxml3) echo "MSXML 3" ;;
        mfc42) echo "MFC 4.2 runtime" ;;
        arial|times|courier|tahoma) echo "font: ${1^}" ;;
        *) echo "$1" ;;
    esac
}

install_deps() {
    local verbs i=0 n pct
    progress 2 "Creating the Wine environment..."
    log "creating prefix $WINEPREFIX"
    ensure_prefix || fail "could not create the Wine prefix"
    read -r -a verbs <<<"$WINETRICKS_VERBS"
    n=${#verbs[@]}
    for v in "${verbs[@]}"; do
        i=$((i + 1))
        pct=$((5 + 55 * (i - 1) / n))
        progress "$pct" "Downloading and installing $(verb_label "$v") ($i of $n)..."
        log "winetricks $v"
        winetricks -q --unattended "$v" >>"$LOG" 2>&1 \
            || fail "winetricks could not install $v (needs internet on first start)"
    done
    progress 62 "Installing the Jet 4.0 database engine..."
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
    progress 70 "Installing Qbus System Manager III $QBUS_VERSION..."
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

    progress 92 "Installing the zip fix for SD card uploads..."
    log "registering qbuszipshim.dll"
    install -m644 "$SHARE/qbuszipshim.dll" "$WINEPREFIX/drive_c/windows/syswow64/qbuszipshim.dll" \
        || fail "could not copy qbuszipshim.dll"
    wine 'C:\windows\syswow64\regsvr32.exe' /s 'C:\windows\syswow64\qbuszipshim.dll' >>"$LOG" 2>&1 \
        || fail "could not register qbuszipshim.dll"
    if wine 'C:\windows\syswow64\cscript.exe' //nologo 'Z:\app\share\qbus-sm3\zipshim-selftest.vbs' >>"$LOG" 2>&1; then
        log "zip shim self-test: PASS"
    else
        log "zip shim self-test: FAIL"
        progress_end
        msg warning "Qbus is installed, but the zip fix self-test failed.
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
                msg error "The chosen folder cannot be written to:
$path

Start Qbus again to choose another folder."
                exit 1
            fi
            mkdir -p "$(dirname "$FOLDER_CONF")"
            printf '%s\n' "$path" >"$FOLDER_CONF"
            log "project folder: $path"
            ;;
        1)
            msg warning "Qbus needs a project folder for your QDB files.
Start Qbus again to choose one."
            exit 1
            ;;
        2)
            msg error "No desktop portal for choosing folders was found.

This app has no other access to your files, so it needs
xdg-desktop-portal with a file chooser (GNOME, KDE, ...).
Details: $LOG"
            exit 1
            ;;
        *)
            msg error "Choosing the project folder failed.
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

# Classic Wine needs the 32-bit runtime (org.freedesktop.Platform.Compat.i386).
# Flatpak only auto-installs extensions from the app's own remote, so with our
# repo or a bundle it may be missing.
if [ ! -e /lib/ld-linux.so.2 ]; then
    rt=$(sed -n 's/^runtime=.*\///p' /.flatpak-info 2>/dev/null)
    msg error "The 32-bit runtime libraries that Wine needs are not installed.
Install them with:

flatpak install --user flathub org.freedesktop.Platform.Compat.i386//${rt:-25.08}

then start Qbus again."
    exit 1
fi

ensure_prefix
ensure_folder

if [ ! -f "$DEPS_MARK" ] || [ "$(cat "$QBUS_MARK" 2>/dev/null)" != "$QBUS_VERSION" ]; then
    progress_start
    [ -f "$DEPS_MARK" ] || install_deps
    install_qbus
    progress 100 "Starting Qbus..."
    progress_end
    log "setup complete"
fi

link_project_folder

# open .qdb files passed on the command line
args=()
for a in "$@"; do
    if [ -e "$a" ]; then args+=("$(winepath -w "$a")"); else args+=("$a"); fi
done

cd "$WINEPREFIX/drive_c/Program Files (x86)/Qbus" 2>/dev/null || true

# tag Qbus's windows with our desktop file ID so task bars show the right icon
# (see wm-hint.c: PID matching can't work for Wine windows inside a Flatpak)
/app/bin/qbus-wm-hint qbus3.exe "@APP_ID@" 2>/dev/null &
hint_pid=$!
wine "$QBUS_DIR\\Qbus3.exe" "${args[@]}"
rc=$?
kill "$hint_pid" 2>/dev/null
exit $rc
