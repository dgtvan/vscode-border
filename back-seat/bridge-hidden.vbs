' Starts the back-seat bridge with no console window.
'
' The Run-key autostart entry points at this script rather than at node
' directly, because a Run-key command runs with a visible console window and a
' long-running bridge should not leave one on screen at every logon. WScript's
' Run with intWindowStyle 0 and bWaitOnReturn False starts node detached and
' invisible, with no admin rights, no scheduled task and no service -- the same
' philosophy as the app's own autostart (see docs/AUTOSTART.md).
Dim shell, here, cmd
Set shell = CreateObject("WScript.Shell")
here = CreateObject("Scripting.FileSystemObject").GetParentFolderName(WScript.ScriptFullName)
cmd = "cmd /c node """ & here & "\bridge\src\index.js"" >> """ & here & "\state\bridge.log"" 2>&1"
shell.Run cmd, 0, False
