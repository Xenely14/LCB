# Windows x64, MSVC, the Windows SDK and the LCB driver in build/.
$ErrorActionPreference = 'Stop'
Set-Location (Join-Path $PSScriptRoot '../..')
$build = 'build/live'
$package = 'glfw-3.4.bin.WIN64'
$archive = "$build/$package.zip"
$glfw = "$build/$package"
$sha = '54efa829400f2a0537f742b2b3bdd74e437bb4f2f048e4b7d3c5557d11a611e6'
New-Item -ItemType Directory -Force $build | Out-Null
if (-not (Test-Path build/lcb.exe)) { throw 'Build LCB first with .\build.ps1 -Msvc' }
if (-not (Test-Path $archive)) {
    Invoke-WebRequest -UseBasicParsing "https://github.com/glfw/glfw/releases/download/3.4/$package.zip" -OutFile $archive
}
if ((Get-FileHash $archive).Hash -ne $sha) { throw 'GLFW archive checksum mismatch' }
if (-not (Test-Path "$glfw/lib-vc2022/glfw3_mt.lib")) {
    Expand-Archive -LiteralPath $archive -DestinationPath $build -Force
}

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products '*' -property installationPath -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64
if (-not $vs) { throw 'Install the Visual Studio x64 C++ build tools and Windows SDK.' }
cmd.exe /d /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
    $name, $value = $_ -split '=', 2
    if ($null -ne $value) { Set-Item "env:$name" $value }
}
$paths = foreach ($dir in $env:LIB.Split(';')) {
    if ($dir) { '-L', $dir }
}
$libs = @("$glfw/lib-vc2022/glfw3_mt.lib", '-llibcmt', '-llibvcruntime', '-llibucrt',
          '-loldnames', '-lopengl32', '-luser32', '-lgdi32', '-lshell32', '-lkernel32')
$flags = '/nologo', '/std:c11', '/W4', '/O2', '/MT', '/Zl', '/c', '/D_CRT_SECURE_NO_WARNINGS', "/I$glfw/include"
cl @flags examples/live/window.c "/Fo$build/window.obj"
if ($LASTEXITCODE) { throw 'OpenGL host compilation failed' }
foreach ($name in 'maze','vortex','sand') {
    $ir = if ($name -eq 'maze') { 'flood.ir' } else { 'step.ir' }
    cl @flags "examples/$name/scene.c" "/Fo$build/$name.obj"
    if ($LASTEXITCODE) { throw "Scene compilation failed for $name" }
    & .\build\lcb.exe --target x86_64-windows -O1 --link --entry mainCRTStartup "$build/window.obj" `
        "$build/$name.obj" "examples/$name/$ir" @paths @libs -o "$build/$name.exe"
    if ($LASTEXITCODE) { throw "LCB link failed for $name" }
    editbin /NOLOGO /SUBSYSTEM:WINDOWS "$build/$name.exe"
    if ($LASTEXITCODE) { throw "Could not set the GUI subsystem for $name" }
    Get-Item "$build/$name.exe" | Select-Object Name, Length
}
Copy-Item "$glfw/LICENSE.md" "$build/GLFW-LICENSE.md" -Force
