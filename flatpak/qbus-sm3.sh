#!/bin/bash
# Launcher for Qbus System Manager III inside the Flatpak.
# Every start: make sure a project folder has been granted via the desktop portal
# (the sandbox has no static filesystem access). First start: ask for the Qbus
# installer the user downloaded, install runtime dependencies, install Qbus
# silently, register qbuszipshim.dll. --install-qbus installs another version.
set -u

SHARE=/app/share/qbus-sm3
# The user's copy of the Qbus installer, kept so that setup can be repeated
INSTALLER_DIR="$XDG_DATA_HOME/qbus-installer"
SETUP_EXE="$INSTALLER_DIR/QbusSM3Setup.exe"
DOWNLOAD_PAGE=https://www.qbus.be/en/knowledge-center/system-manager-iii
# checksums of known installers (the exe inside the zip): "<version> <sha256>"
KNOWN_INSTALLERS="3.34.02 8905411d13beaf0aebbe9a7347bd75baa7b0e2f74a29fce937de55c59c62322a"
JET_EXE=/app/extra/Jet40SP8_9xNT.exe
# jet40 is NOT installed via winetricks (it refuses 64-bit prefixes); see install_deps
# Do not add msxml3: Microsoft's version can't send HTTP requests on Wine's winhttp
# (see restore_builtin_msxml3), Wine's own can.
WINETRICKS_VERBS="vb6run mfc42 arial times courier tahoma"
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

# Copy and register our COM shim (zip folders, ServerXMLHTTP). Done on every start:
# it updates existing prefixes, and Wine's own prefix updates or re-registering
# msxml3 point the ProgIDs back at Wine's classes.
install_shim() {
    log "registering qbuszipshim.dll"
    install -m644 "$SHARE/qbuszipshim.dll" "$WINEPREFIX/drive_c/windows/syswow64/qbuszipshim.dll" 2>>"$LOG" \
        && wine 'C:\windows\syswow64\regsvr32.exe' /s 'C:\windows\syswow64\qbuszipshim.dll' >>"$LOG" 2>&1
}

# Check a downloaded Qbus installer (zip or exe) and keep a copy in INSTALLER_DIR.
# On failure IMPORT_ERROR says why, and a previously kept installer is left alone.
import_installer() { # import_installer <file>
    local src=$1 tmp exe name version sum known
    IMPORT_ERROR=""
    mkdir -p "$XDG_DATA_HOME"
    tmp=$(mktemp -d "$XDG_DATA_HOME/qbus-installer.XXXXXX") \
        || { IMPORT_ERROR="There is no space or permission to copy the installer."; return 1; }
    case ${src,,} in
        *.zip) # a damaged zip can still yield a partial exe: discard it
            7z e -y -r -o"$tmp" "$src" 'QbusSM3Setup*.exe' >>"$LOG" 2>&1 || rm -f "$tmp"/* ;;
        *) cp "$src" "$tmp/" 2>>"$LOG" ;;
    esac
    exe=$(find "$tmp" -maxdepth 1 -type f -iname '*.exe' | head -n 1)
    # a Windows program whose version info names the product (UTF-16)
    if [ -z "$exe" ] || [ "$(head -c 2 "$exe" | tr -d '\0')" != MZ ] \
        || ! LC_ALL=C grep -qaP 'Q\x00b\x00u\x00s\x00 \x00S\x00y\x00s\x00t\x00e\x00m\x00 \x00M\x00a\x00n\x00a\x00g\x00e\x00r\x00' "$exe"
    then
        rm -rf "$tmp"
        IMPORT_ERROR="This is not a Qbus System Manager III installer, or the download is incomplete."
        return 1
    fi
    name=$(basename "$exe")
    version=$(sed -nE 's/^QbusSM3SetupV([0-9.]*[0-9]).*$/\1/Ip' <<<"$name")
    version=${version:-unknown}
    sum=$(sha256sum "$exe" | cut -d' ' -f1)
    log "installer $name: version $version, sha256 $sum"
    known=$(awk -v v="$version" '$1 == v { print $2 }' <<<"$KNOWN_INSTALLERS")
    if [ -n "$known" ] && [ "$known" != "$sum" ]; then
        rm -rf "$tmp"
        IMPORT_ERROR="The file does not match the known Qbus $version installer. It may be damaged; please download it again."
        return 1
    fi
    [ "$exe" = "$tmp/QbusSM3Setup.exe" ] || mv "$exe" "$tmp/QbusSM3Setup.exe"
    printf '%s\n' "$version" >"$tmp/version"
    rm -rf "$INSTALLER_DIR"
    mv "$tmp" "$INSTALLER_DIR"
}

# Ask for the installer the user downloaded with a browser. Returns 1 if cancelled.
choose_installer() {
    local answer path rc
    while :; do
        answer=$(zenity --question --title="$TITLE" --no-markup --width=480 \
            --ok-label="Choose file..." --cancel-label="Cancel" --extra-button="Open download page" \
            --text="Qbus System Manager III has to be downloaded from the Qbus website with your browser:

$DOWNLOAD_PAGE

Then choose the downloaded file (QbusSM3SetupV....zip) here." 2>/dev/null)
        rc=$?
        if [ "$answer" = "Open download page" ]; then
            xdg-open "$DOWNLOAD_PAGE" >>"$LOG" 2>&1 &
            continue
        fi
        [ $rc -eq 1 ] && return 1   # anything above 1: no dialog, go straight to the file chooser
        path=$(/app/bin/qbus-portal-folder --file "Choose the downloaded Qbus installer" 2>>"$LOG")
        rc=$?
        case $rc in
            0) import_installer "$path" && return 0
               msg error "$IMPORT_ERROR

File: $(basename "$path")" ;;
            1) return 1 ;;
            *) fail "no desktop portal for choosing files was found" ;;
        esac
    done
}

install_qbus() {
    local version
    [ -f "$SETUP_EXE" ] || fail "Qbus installer missing in $INSTALLER_DIR"
    version=$(cat "$INSTALLER_DIR/version" 2>/dev/null || echo unknown)
    progress 70 "Installing Qbus System Manager III $version..."
    log "installing Qbus $version"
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

    progress 92 "Installing the fixes for SD card uploads and online features..."
    install_shim || fail "could not install qbuszipshim.dll"
    if wine 'C:\windows\syswow64\cscript.exe' //nologo 'Z:\app\share\qbus-sm3\zipshim-selftest.vbs' >>"$LOG" 2>&1; then
        log "zip shim self-test: PASS"
    else
        log "zip shim self-test: FAIL"
        progress_end
        msg warning "Qbus is installed, but the zip fix self-test failed.
Uploading/restoring zipped QDBs to the SD card may not work.
Details: $LOG"
    fi
    echo "$version" >"$QBUS_MARK"
}

# Earlier versions installed Microsoft's msxml3 with winetricks. Its ServerXMLHTTP
# needs IConnectionPointContainer from winhttp, which Wine lacks, so every request
# failed and Qbus could not download its icons ("Icons not found"). Put Wine's own
# msxml3 back. The override is removed last: it marks prefixes still to be migrated.
restore_builtin_msxml3() {
    grep -qi '^"\*msxml3"="native' "$WINEPREFIX/user.reg" 2>/dev/null || return 0
    log "restoring Wine's builtin msxml3"
    if install -m644 /app/lib/wine/i386-windows/msxml3.dll \
            "$WINEPREFIX/drive_c/windows/syswow64/msxml3.dll" 2>>"$LOG" \
        && WINEDLLOVERRIDES="$WINEDLLOVERRIDES;*msxml3=b" \
            wine 'C:\windows\syswow64\regsvr32.exe' /s msxml3.dll >>"$LOG" 2>&1 \
        && wine reg delete 'HKCU\Software\Wine\DllOverrides' /v '*msxml3' /f >>"$LOG" 2>&1
    then
        wineserver -w   # flush the registry to user.reg
        log "msxml3 restored"
    else
        log "restoring msxml3 FAILED, will retry on next start"
    fi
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

NEW_QBUS=""
case "${1:-}" in
    --setup) rm -f "$DEPS_MARK" "$QBUS_MARK"; shift ;;
    --install-qbus) NEW_QBUS=1; shift ;;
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

# Get the installer first, so that the rest of the setup runs unattended
if [ -n "$NEW_QBUS" ]; then
    # cancelled: keep using the installed version, if there is one
    choose_installer && rm -f "$QBUS_MARK"
fi
if [ ! -f "$QBUS_MARK" ] && [ ! -f "$SETUP_EXE" ]; then
    if ! choose_installer; then
        msg warning "Qbus is not installed yet.
Start the app again when you have downloaded the installer."
        exit 1
    fi
fi

if [ ! -f "$DEPS_MARK" ] || [ ! -f "$QBUS_MARK" ]; then
    progress_start
    [ -f "$DEPS_MARK" ] || install_deps
    [ -f "$QBUS_MARK" ] || install_qbus
    progress 100 "Starting Qbus..."
    progress_end
    log "setup complete"
fi

restore_builtin_msxml3
install_shim || log "registering qbuszipshim.dll FAILED"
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
