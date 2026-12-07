# Qbus System Manager III in Bottles

## Why "Zip Failed." happens
Qbus3.exe does **not** use its bundled zip DLL (`vbzip11.dll`) for "Upload zipped QDB to SD".
Instead it uses the Windows shell trick:

```vb
Open zip For Output: Print #f, "PK" & Chr(5) & Chr(6) & String(18, 0): Close   ' empty zip
CreateObject("Shell.Application").NameSpace(zip).CopyHere qdbFile
```

Wine has no zip-folder support: `NameSpace("x.zip")` returns `Nothing`, and
`Folder.CopyHere` is an unimplemented stub even for plain folders
([WineHQ bug 17368](https://bugs.winehq.org/show_bug.cgi?id=17368)). That raises an
error, and the app's error handler shows "Zip Failed.". "Restore Zipped QDB from SD"
breaks for the same reason.

Verified failing on Wine 11.23, 12.0-rc1 and 12.0-rc1 staging. No runner or
winetricks verb fixes it.

## The fix: `qbuszipshim.dll`
A small COM DLL (source in `src/`, uses [miniz](https://github.com/richgel999/miniz), MIT).
It registers itself as `Shell.Application` and passes every call to Wine's real
shell object, except:

* `NameSpace(<existing .zip>)` returns its own zip folder (`CopyHere`, `Items`, `ParseName`, ...)
* `CopyHere` into normal folders works, including extracting a zip item

`regsvr32 /u` restores Wine's original `Shell.Application`.

## Building the DLL
The DLL is not checked in. Build it with `mingw-w64-gcc` (i686 + x86_64 cross compilers):

```sh
./src/build.sh     # -> qbuszipshim.dll (32-bit, for Qbus) + qbuszipshim-x86_64.dll (64-bit, testing)
```

## Setup
1. **Create the bottle:** Bottles → ☰ → *Import* → *Configuration* → pick `bottle.yml`.
   This creates a 64-bit bottle and installs `vbrun6 jet40 msxml3 mfc42` and the
   Arial, Times, Courier and Tahoma fonts.
2. **Install Qbus:** *Run Executable* → `QbusSM3SetupV3.34.02.exe`. The FTDI/SiLabs USB driver
   steps don't matter if you connect over the network.
3. **Install the shim:** copy `qbuszipshim.dll` into the bottle's
   `drive_c/windows/syswow64/` folder (*Browse Files* in Bottles).
4. **Register it with the 32-bit regsvr32.** Run this in the bottle's *Command Line* tool:
   ```
   C:\windows\syswow64\regsvr32.exe C:\windows\syswow64\qbuszipshim.dll
   ```
5. **Self-test before using the CTD.** Copy `zipshim-selftest.vbs` into the bottle and run:
   ```
   C:\windows\syswow64\cscript.exe //nologo C:\zipshim-selftest.vbs
   ```
   It should print `PASS: zip + restore work`.

To remove it: `C:\windows\syswow64\regsvr32.exe /u C:\windows\syswow64\qbuszipshim.dll`

## Notes
* **Dependencies:** dropped `mono`, `dotnet40` and `dotnet48`, because none of the Qbus
  binaries are .NET (Qbus3.exe and InfluxDB.exe are VB6). Adding them back does no harm,
  but `mono` conflicts with real .NET.
* **Bundled runtime:** the Qbus installer brings its own VB6 runtime, OCX controls,
  Jet 3.5 and DAO 3.6. DAO 3.6 needs Jet 4.0, so keep `jet40`.
* **ADO:** the app also uses `Microsoft.Jet.OLEDB.4.0` through ADO. If ADO/database errors
  show up, `mdac28` would be the next step, but Bottles offers it only for 32-bit (win32)
  bottles.
