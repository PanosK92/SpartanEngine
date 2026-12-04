Set fso = CreateObject("Scripting.FileSystemObject")
Set shell = CreateObject("WScript.Shell")
script_dir = fso.GetParentFolderName(WScript.ScriptFullName)
shell.CurrentDirectory = script_dir
shell.Run "node """ & script_dir & "\server.mjs"" --port=47777 --http --no-stdio --http-port=8765", 0, False
