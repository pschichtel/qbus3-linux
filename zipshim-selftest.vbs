' Self-test for qbuszipshim. Run inside the Wine prefix with the 32-bit script host:
'   C:\windows\syswow64\cscript.exe //nologo C:\path\to\zipshim-selftest.vbs
' Mirrors exactly what Qbus3.exe does for "Upload zipped QDB to SD" and
' "Restore Zipped QDB from SD".
' Also checks the MSXML2.ServerXMLHTTP wrapper (no network needed).
On Error Resume Next
WScript.CreateObject("MSXML2.ServerXMLHTTP").setOption 2, 13056
If Err.Number <> 0 Then
  WScript.Echo "FAIL: ServerXMLHTTP.setOption raised error " & Err.Number & " (" & Err.Description & ")"
  WScript.Quit 1
End If
On Error GoTo 0
Set fso = CreateObject("Scripting.FileSystemObject")
Set sh = CreateObject("Shell.Application")
base = fso.BuildPath(fso.GetSpecialFolder(2), "qbuszipshim-test")
If fso.FolderExists(base) Then fso.DeleteFolder base, True
fso.CreateFolder base
fso.CreateFolder base & "\restore"
src = base & "\test_CTD.qdb" : zip = base & "\test.zip"
Set f = fso.CreateTextFile(src, True)
For i = 1 To 5000 : f.Write "row " & i & vbCrLf : Next
f.Close
Set f = fso.CreateTextFile(zip, True)
f.Write "PK" & Chr(5) & Chr(6) & String(18, Chr(0))
f.Close
On Error Resume Next
sh.NameSpace(zip).CopyHere src
If Err.Number <> 0 Then
  WScript.Echo "FAIL: zip CopyHere raised error " & Err.Number & " (" & Err.Description & ") - shim not active in this (32/64-bit) view?"
  WScript.Quit 1
End If
On Error GoTo 0
WScript.Echo "zip written: " & fso.GetFile(zip).Size & " bytes"
For Each it In sh.NameSpace(zip).Items
  If UCase(Right(it, 4)) = ".QDB" Then sh.NameSpace(base & "\restore").CopyHere it
Next
out = base & "\restore\test_CTD.qdb"
If fso.FileExists(out) Then
  If fso.GetFile(out).Size = fso.GetFile(src).Size Then
    WScript.Echo "PASS: zip + restore work (" & base & ")"
    WScript.Quit 0
  End If
End If
WScript.Echo "FAIL: restore did not produce an identical file"
WScript.Quit 1
