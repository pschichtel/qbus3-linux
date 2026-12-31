#!/bin/bash
# Turn a flatpak-builder OSTree repo into a static site for GitHub Pages:
#   <site>/repo/                      the Flatpak (OSTree) repository
#   <site>/qbus-sm3.flatpakrepo       "add this remote" file
#   <site>/<APP_ID>.flatpakref        "install this app" file (pulls runtimes from Flathub)
#   <site>/index.html                 install instructions
# Usage: make-pages.sh <ostree-repo> <site-dir> <base-url>
# Env:   APP_ID (required), GPG_KEY_ID (optional: sign summary + embed public key)
set -euo pipefail

repo=$1 site=$2 url=${3%/}
: "${APP_ID:?APP_ID must be set}"
gpg_id=${GPG_KEY_ID:-}
title="Qbus System Manager III (Wine)"
# project page: the GitHub repo when built in Actions, else the site itself
homepage="${GITHUB_SERVER_URL:+$GITHUB_SERVER_URL/$GITHUB_REPOSITORY}"
homepage="${homepage:-$url/}"

sign_args=()
gpgkey_line=""
if [ -n "$gpg_id" ]; then
    sign_args=(--gpg-sign="$gpg_id")
    gpgkey_line="GPGKey=$(gpg --export "$gpg_id" | base64 -w0)"
fi

flatpak build-update-repo --generate-static-deltas --prune "${sign_args[@]}" \
    --title="$title" "$repo"

rm -rf "$site"
mkdir -p "$site"
cp -a "$repo" "$site/repo"
touch "$site/.nojekyll"

cat >"$site/qbus-sm3.flatpakrepo" <<EOT
[Flatpak Repo]
Title=$title
Url=$url/repo/
Homepage=$homepage
Comment=Qbus System Manager III packaged with Wine
${gpgkey_line}
EOT

cat >"$site/$APP_ID.flatpakref" <<EOT
[Flatpak Ref]
Name=$APP_ID
Branch=master
Title=$title
Url=$url/repo/
SuggestRemoteName=qbus-sm3
RuntimeRepo=https://dl.flathub.org/repo/flathub.flatpakrepo
IsRuntime=false
${gpgkey_line}
EOT

if [ -n "$gpg_id" ]; then
    add_cmd="flatpak remote-add --user --if-not-exists qbus-sm3 $url/qbus-sm3.flatpakrepo"
else
    add_cmd="flatpak remote-add --user --if-not-exists --no-gpg-verify qbus-sm3 $url/repo/"
fi

# 32-bit runtime libraries for classic Wine: Flatpak only auto-installs extensions from the
# app's own remote, so this one (from Flathub) has to be installed explicitly
manifest="$(dirname "$0")/../../flatpak/$APP_ID.yml"
rt_version=$(sed -n "s/^runtime-version: *'\{0,1\}\([^']*\)'\{0,1\} *$/\1/p" "$manifest")
compat_cmd="flatpak install --user flathub org.freedesktop.Platform.Compat.i386//$rt_version"

cat >"$site/index.html" <<EOT
<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"><title>$title</title>
<style>body{font-family:sans-serif;max-width:46em;margin:2em auto;padding:0 1em;line-height:1.5}
pre{background:#f3f3f3;padding:.8em;overflow-x:auto}</style></head><body>
<h1>$title</h1>
<p>Flatpak repository for Qbus System Manager III running on Wine. The Qbus installer is
not included: download it from the
<a href="https://www.qbus.be/en/knowledge-center/system-manager-iii">Qbus website</a> with your
browser and choose the file when the app starts for the first time.</p>
<h2>Install</h2>
<pre>flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
$add_cmd
flatpak install --user qbus-sm3 $APP_ID
$compat_cmd</pre>
<p>The last line installs the 32-bit runtime libraries Wine needs; Flatpak doesn't install
them automatically for apps from this repository.</p>
<p>Or open <a href="$APP_ID.flatpakref">$APP_ID.flatpakref</a> with your software center.</p>
<p>Source, documentation and issues: <a href="$homepage">$homepage</a></p>
<p>Built $(date -u '+%Y-%m-%d %H:%M UTC')$([ -n "${GITHUB_SHA:-}" ] && echo " from commit ${GITHUB_SHA:0:7}").
$([ -z "$gpg_id" ] && echo "<strong>This repository is not GPG-signed.</strong>")</p>
</body></html>
EOT
echo "site written to $site (signed: ${gpg_id:-no})"
