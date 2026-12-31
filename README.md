# Qbus System Manager III as a Wine Flatpak

`flatpak/` packages Qbus System Manager III as a sandboxed app on top of Flathub's Wine
(`org.winehq.Wine//stable-25.08`, Wine 11.0 in classic 32/64-bit mode, see
[Why classic Wine](#why-classic-wine-not-wow64)). It includes a fix for Wine's missing
zip-folder support, which otherwise breaks "Upload zipped QDB to SD" with **"Zip Failed."**.

The Qbus installer is **not** bundled: you download it from the
[System Manager III page](https://www.qbus.be/en/knowledge-center/system-manager-iii) with your
browser and choose the file on first start. Flatpak can't fetch it, because qbus.be is behind a
Cloudflare browser check. Microsoft's Jet 4.0 SP8 installer is downloaded by Flatpak at install
time and verified by checksum (extra-data).

## Sandboxing
The app has **no filesystem permissions**. On first start your desktop's own folder chooser
(xdg-desktop-portal) asks for **one project folder** for your QDB files. The app gets read/write
access to that folder only, and the grant is remembered. Inside Wine the folder appears as drive
`Q:` and as "Documents", the default location in file dialogs.

* Use a dedicated folder (e.g. `~/Documents/Qbus`), not your whole home or Documents folder.
* Without a portal that can pick folders (FileChooser v3+, e.g. GNOME or KDE) the app refuses to start.
* Network access is allowed, for the CTD on the LAN and for winetricks downloads on first start.

## First start
1. creates its Wine prefix in `~/.var/app/tel.schich.QbusSM3/data/wine` and asks for the project folder
2. asks for the Qbus installer you downloaded (zip or exe), checks it and keeps a copy
3. installs `vb6run mfc42` and the Arial, Times, Courier and Tahoma fonts with
   winetricks (**needs internet**, takes a few minutes), then Jet 4.0 SP8 directly. Winetricks'
   `jet40` refuses 64-bit prefixes, so it isn't used.
4. installs Qbus silently, stopping the useless USB driver installers it bundles
5. registers `qbuszipshim.dll` and runs the zip self-test

A progress window shows each step; messages and errors use native dialogs. Qbus then starts.
Later starts go straight to Qbus.

## Install
You need Flathub configured:
`flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo`

**Option A: build from source**
```sh
sudo pacman -S flatpak-builder        # or your distro's package
cd flatpak
flatpak-builder --user --install-deps-from=flathub --install --force-clean build-dir tel.schich.QbusSM3.yml
```

**Option B: prebuilt bundle** (`qbus-sm3.flatpak`, e.g. from the artifacts of a
[workflow run](https://github.com/pschichtel/qbus3-linux/actions/workflows/flatpak.yml))
```sh
flatpak install --user qbus-sm3.flatpak
```

**Option C: from the GitHub Pages repo** (see [Publishing](#publishing-github-actions--pages))
```sh
flatpak remote-add --user --if-not-exists qbus-sm3 https://pschichtel.github.io/qbus3-linux/qbus-sm3.flatpakrepo
flatpak install --user qbus-sm3 tel.schich.QbusSM3
```
Updates then arrive with `flatpak update`.

**For options B and C, also install the 32-bit runtime** that classic Wine needs. Flatpak only
installs extensions automatically from the app's own remote, and this one comes from Flathub:
```sh
flatpak install --user flathub org.freedesktop.Platform.Compat.i386//25.08
```
Without it, the app shows this command and exits.

## Use
```sh
flatpak run tel.schich.QbusSM3                  # or "Qbus System Manager III" in your app menu
flatpak run tel.schich.QbusSM3 --setup          # redo the first-start setup
flatpak run tel.schich.QbusSM3 --install-qbus   # install another Qbus version
flatpak run tel.schich.QbusSM3 --choose-folder  # pick a different project folder
flatpak run tel.schich.QbusSM3 --winecfg        # Wine settings for the prefix
flatpak run tel.schich.QbusSM3 --shell          # shell inside the sandbox (debugging)
```
* Setup log: `~/.var/app/tel.schich.QbusSM3/data/qbus-sm3-setup.log`
* Qbus's own installer log: `~/.var/app/tel.schich.QbusSM3/data/wine/drive_c/qbus-setup.log`
* Revoke the folder grant in your desktop's app permission settings, or with
  `flatpak permission-reset tel.schich.QbusSM3`.
* Remove: `flatpak uninstall --user --delete-data tel.schich.QbusSM3`

### Coming from the earlier `local.wine.QbusSM3` build
The app ID changed, so Flatpak treats this as a new app. To keep your existing Wine prefix and
Qbus install (and skip the setup), move the data folder over before the first start:
```sh
flatpak uninstall --user local.wine.QbusSM3
mv ~/.var/app/local.wine.QbusSM3 ~/.var/app/tel.schich.QbusSM3
```
The portal folder grant is per app, so you'll be asked for the project folder once more.

### New Qbus version
Download the new zip with your browser, then run:
```sh
flatpak run tel.schich.QbusSM3 --install-qbus
```
This re-runs only the Qbus install. Cancelling keeps the installed version. There is no automatic
check for new Qbus versions, because qbus.be blocks automated access.

The launcher compares installers it knows with a checksum (`KNOWN_INSTALLERS` in
`flatpak/qbus-sm3.sh`). Unknown versions are accepted if they look like a Qbus installer; add new
ones to the list after testing them.

## Publishing (GitHub Actions → Pages)
`.github/workflows/flatpak.yml` builds the Flatpak on every push to `main`, weekly (to pick up
Wine/runtime updates, since the Wine base is copied into the app at build time), and on demand.
It publishes a Flatpak repository to the `gh-pages` branch:

* `repo/`: the Flatpak (OSTree) repository
* `qbus-sm3.flatpakrepo`: add-remote file
* `tel.schich.QbusSM3.flatpakref`: one-click install file (runtimes come from Flathub)
* `index.html`: install instructions

Each run replaces `gh-pages` with a single commit, so git history doesn't grow by ~130 MB per
build. The Qbus and Jet installers are **not** published: users supply the Qbus installer, and
Jet is extra-data, downloaded when someone installs the app. Every run also uploads a `qbus-sm3.flatpak`
bundle as a workflow artifact.

One-time setup:
1. **Signing key** (strongly recommended; without it the repo is published unsigned and users
   need `--no-gpg-verify`). Create a dedicated key without passphrase and store it as a secret:
   ```sh
   gpg --batch --passphrase '' --quick-gen-key "Qbus SM3 Flatpak repo" rsa4096 sign never
   gpg --armor --export-secret-keys "Qbus SM3 Flatpak repo" | gh secret set FLATPAK_GPG_PRIVATE_KEY
   ```
   Keep a backup of the key. If it changes, users have to re-add the remote.
2. **Pages:** after the first successful run, open *Settings → Pages* and choose *Deploy from a
   branch*, `gh-pages`, folder `/ (root)`.

The site then lives at `https://pschichtel.github.io/qbus3-linux/`.

## Why "Zip Failed." happens
Qbus3.exe does **not** use its bundled zip DLL (`vbzip11.dll`) for "Upload zipped QDB to SD".
Instead it uses the Windows shell trick:

```vb
Open zip For Output: Print #f, "PK" & Chr(5) & Chr(6) & String(18, 0): Close   ' empty zip
CreateObject("Shell.Application").NameSpace(zip).CopyHere qdbFile
```

Wine has no zip-folder support: `NameSpace("x.zip")` returns `Nothing`, and `Folder.CopyHere`
is an unimplemented stub even for plain folders
([WineHQ bug 17368](https://bugs.winehq.org/show_bug.cgi?id=17368)). That raises an error, and
the app's error handler shows "Zip Failed.". "Restore Zipped QDB from SD" breaks for the same
reason. It fails on Wine 11.23, 12.0-rc1 and 12.0-rc1 staging alike.

## The fix: `qbuszipshim.dll`
A small COM DLL (source in `src/`, uses [miniz](https://github.com/richgel999/miniz), MIT).
It registers itself as `Shell.Application` and passes every call to Wine's real shell object,
except:

* `NameSpace(<existing .zip>)` returns its own zip folder (`CopyHere`, `Items`, `ParseName`, ...)
* `CopyHere` into normal folders works, including extracting a zip item

It also wraps `MSXML2.ServerXMLHTTP` for Qbus's online features (see [Notes](#notes)).

The Flatpak builds it and registers it on every start. To use it in any other Wine prefix:

```sh
./src/build.sh   # needs mingw-w64-gcc -> qbuszipshim.dll (32-bit) + qbuszipshim-x86_64.dll (64-bit, testing)
cp qbuszipshim.dll "$WINEPREFIX/drive_c/windows/syswow64/"
wine 'C:\windows\syswow64\regsvr32.exe' 'C:\windows\syswow64\qbuszipshim.dll'
wine 'C:\windows\syswow64\cscript.exe' //nologo zipshim-selftest.vbs   # expect: PASS
```
`regsvr32 /u` restores Wine's original classes.

## Why classic Wine, not WoW64
Flathub's newer Wine branches (`wow64-25.08`, `stable-26.08`) run 32-bit programs in Wine's new
WoW64 mode, without 32-bit Linux libraries. There, clicking a switch module crashed Qbus with
a page fault in `msjet40.dll` at an address above 2 GB. `Qbus3.exe` is not large-address-aware,
so on Windows it never gets memory above 2 GB, and Jet 4.0 relies on that. `stable-25.08` is
classic Wine with real 32-bit processes, like the Soda runner Bottles uses. That is why the app
needs the `org.freedesktop.Platform.Compat.i386` runtime extension; Flatpak installs it
automatically.

## Notes
* Don't install Microsoft's `msxml3` (e.g. with winetricks): its `ServerXMLHTTP` fails on Wine's
  `winhttp`, so Qbus can't download its icons and shows "Icons not found". Prefixes from earlier
  versions of this Flatpak are switched back to Wine's own `msxml3` on the next start.
  Wine's version lacks `setOption`, which Qbus calls too (error 445 while "Online search new
  icons..."), so `qbuszipshim.dll` also wraps `MSXML2.ServerXMLHTTP` and accepts that call.
* Qbus3.exe and InfluxDB.exe are VB6, so no .NET or Mono is needed.
* The Qbus installer brings its own VB6 runtime, OCX controls, Jet 3.5 and DAO 3.6. DAO 3.6
  needs Jet 4.0, which the Flatpak installs.
* Qbus also uses `Microsoft.Jet.OLEDB.4.0` through ADO, served by Wine's built-in ADO. If
  database errors show up, MDAC 2.8 would be the next thing to try. Winetricks only installs
  it in 32-bit prefixes.
