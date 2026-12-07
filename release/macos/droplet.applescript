-- "Build SM64 Disc.app": drop the ROM on the app; it runs build-disc.sh in Terminal.
on open droppedItems
	set romPath to POSIX path of (item 1 of droppedItems)
	set scriptPath to POSIX path of (path to resource "build-disc.sh")
	tell application "Terminal"
		activate
		do script "bash " & quoted form of scriptPath & " " & quoted form of romPath
	end tell
end open

on run
	display dialog "Drag your Super Mario 64 (USA) ROM onto this app to build the Saturn disc image." & return & return & "Docker Desktop must be installed and running." buttons {"OK"} default button 1 with title "SM64 Saturn"
end run
