# Optional native integration test. MSYS2 UCRT64 packages gcc, qt5-static, zlib, zstd.
param(
    [string]$Toolchain = "C:\msys64\ucrt64",
    [string]$LCB = "$PSScriptRoot\..\..\build\lcb.exe"
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path $Toolchain).Path
$q = "$root\qt5-static"
$work = "$PSScriptRoot\..\..\build\qt-test"
New-Item -ItemType Directory -Force $work | Out-Null
$oldPath = $env:PATH
try {
    $env:PATH = "$root\bin;$oldPath"
    $cpp = "$root\bin\c++.exe"
    $gcc = (& $cpp '-print-file-name=crtbegin.o' | Split-Path -Parent)
    & $cpp -std=c++17 -O2 -DQT_STATIC -DQT_NO_DEBUG '-Wa,-mbig-obj' -ffunction-sections -fdata-sections `
        "-I$q/include" "-I$q/include/QtCore" "-I$q/include/QtGui" "-I$q/include/QtWidgets" `
        -c "$PSScriptRoot/qt_static.cpp" -o "$work/qt.o"
    if ($LASTEXITCODE) {throw 'Failed to compile the Qt test'}
} finally {
    $env:PATH = $oldPath
}
$names = @(
    'Qt5Widgets','Qt5EventDispatcherSupport','Qt5FontDatabaseSupport','Qt5ThemeSupport','Qt5AccessibilitySupport',
    'Qt5VulkanSupport','Qt5WindowsUIAutomationSupport','Qt5Gui','Qt5Core','qtfreetype','qtlibpng','qtharfbuzz','qtpcre2',
    'z','zstd','uxtheme','dwmapi','winspool','shlwapi','wtsapi32','dwrite','d2d1','d3d11','dxgi','dxguid','comdlg32',
    'oleaut32','imm32','glu32','opengl32','gdi32','mpr','userenv','version','netapi32','ws2_32','advapi32','kernel32',
    'ole32','shell32','uuid','user32','winmm','stdc++','mingw32','gcc','gcc_eh','mingwex','msvcrt','pthread'
)
$archives = foreach ($name in $names) {
    $path = "$q/lib",$gcc,"$root/lib" | ForEach-Object {"$_/lib$name.a"} | Where-Object {Test-Path $_} | Select-Object -First 1
    if (!$path) {throw "Missing lib$name.a"}
    $path
}
& $LCB --target x86_64-windows --link --entry WinMainCRTStartup "$root/lib/crt2.o" "$gcc/crtbegin.o" `
    "$work/qt.o" "$q/share/qt5/plugins/platforms/libqwindows.a" @archives "$gcc/crtend.o" -o "$work/qt.exe"
if ($LASTEXITCODE) {throw 'LCB failed to link static Qt'}
$proc = Start-Process -FilePath "$work/qt.exe" -WorkingDirectory $work -PassThru -WindowStyle Hidden
if (!$proc.WaitForExit(20000)) {
    $proc.Kill()
    throw 'Qt event loop timeout'
}
if ($proc.ExitCode) {throw "Qt test exited with $($proc.ExitCode)"}
Write-Output 'Static Qt on Windows x64 passed'
