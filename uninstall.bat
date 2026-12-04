@echo off
rem Removes the WASD Launcher of this folder: closes it, deletes its registry entries, the shortcuts it made,
rem its notifications in Windows, the data folder, WASDLauncher.exe and this file.
setlocal
set "WASD_DIR=%~dp0"
set "WASD_SELF=%~f0"
echo This removes WASD Launcher from "%WASD_DIR%".
echo The data folder with your bookmarks, game saves and logins will be deleted for good.
set "GO="
set /p "GO=Continue? [y/N] "
if /i not "%GO%"=="y" exit /b
powershell -NoProfile -Command "$s = Get-Content -LiteralPath $env:WASD_SELF -Raw; Invoke-Expression $s.Substring($s.LastIndexOf('#PowerShell#') + 12)"
if exist "%WASD_DIR%WASDLauncher.exe" echo WASDLauncher.exe is still in use, nothing more was deleted. & pause & exit /b 1
echo Done.
(goto) 2>nul & del "%WASD_SELF%"
exit /b
#PowerShell#
$ErrorActionPreference = 'SilentlyContinue'
$dir = $env:WASD_DIR; $exe = Join-Path $dir 'WASDLauncher.exe'; $data = Join-Path $dir 'data'
$id = 'WASDFly.WASDLauncher'; $link = 'wasd'; $run = 'WASDLauncher'

# the running launcher of this folder
$mine = @(Get-Process WASDLauncher | Where-Object { $_.Path -eq $exe })
foreach ($p in $mine) { [void]$p.CloseMainWindow() }
foreach ($p in $mine) { if (-not $p.WaitForExit(4000)) { $p.Kill(); [void]$p.WaitForExit(4000) } }
if ($mine.Count) { Start-Sleep 2 }

# shortcuts of the bookmarks
$shell = New-Object -ComObject WScript.Shell
$known = $null
try { $known = ConvertFrom-Json ([IO.File]::ReadAllText((Join-Path $data 'shortcuts.json'))) } catch {}
foreach ($item in $known) {
    $path = "$($item.path)"
    if ($path -like '*.lnk' -and (Test-Path -LiteralPath $path) -and $shell.CreateShortcut($path).TargetPath -eq $exe) { Remove-Item -LiteralPath $path -Force }
}

# wasd: links and the start with Windows, when they point to this copy
$own = { param($text) "$text".ToLower().Contains($exe.ToLower()) }
if (& $own (Get-ItemProperty "HKCU:\Software\Classes\$link\shell\open\command").'(default)') { Remove-Item "HKCU:\Software\Classes\$link" -Recurse -Force }
$key = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
if (& $own (Get-ItemProperty $key).$run) { Remove-ItemProperty $key -Name $run }

# notifications: the launcher's own entry and one per site
$null = [Windows.UI.Notifications.ToastNotificationManager, Windows.UI.Notifications, ContentType = WindowsRuntime]
foreach ($app in @(Get-ChildItem 'HKCU:\Software\Classes\AppUserModelId' | Where-Object { $_.PSChildName -eq $id -or $_.PSChildName -like "$id.*" })) {
    try { [Windows.UI.Notifications.ToastNotificationManager]::History.Clear($app.PSChildName) } catch {}
    Remove-Item -LiteralPath $app.PSPath -Recurse -Force
    Remove-Item "HKCU:\Software\Microsoft\Windows\CurrentVersion\Notifications\Settings\$($app.PSChildName)" -Recurse -Force
}

Remove-Item -LiteralPath $exe -Force
if (Test-Path -LiteralPath $exe) { return }
foreach ($try in 1..5) { Remove-Item -LiteralPath $data -Recurse -Force; if (-not (Test-Path -LiteralPath $data)) { break }; Start-Sleep 1 }
