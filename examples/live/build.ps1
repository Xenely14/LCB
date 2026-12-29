# Windows x64. All program modules are IR. The Windows SDK and MSVC supply libraries.
param(
    [ValidateSet('maze','sand','vortex','raytrace','mandelbrot')]
    [string[]]$Examples = @('maze','sand','vortex','raytrace','mandelbrot'),
    [string]$SourceDirectory
)

$ErrorActionPreference = 'Stop'
Set-Location (Join-Path $PSScriptRoot '../..')
$build = 'build/live'
New-Item -ItemType Directory -Force $build | Out-Null
if (-not (Test-Path build/lcb.exe)) { throw 'Build LCB first with .\build.ps1 -Msvc' }
$interactive = 'maze','sand','vortex'
if ($Examples | Where-Object { $_ -in $interactive }) {
    $package = 'glfw-3.4.bin.WIN64'
    $archive = "$build/$package.zip"
    $glfw = "$build/$package"
    $sha = '54efa829400f2a0537f742b2b3bdd74e437bb4f2f048e4b7d3c5557d11a611e6'
    if (-not (Test-Path $archive)) {
        Invoke-WebRequest -UseBasicParsing "https://github.com/glfw/glfw/releases/download/3.4/$package.zip" -OutFile $archive
    }
    if ((Get-FileHash $archive).Hash -ne $sha) { throw 'GLFW archive checksum mismatch' }
    if (-not (Test-Path "$glfw/lib-vc2022/glfw3_mt.lib")) {
        Expand-Archive -LiteralPath $archive -DestinationPath $build -Force
    }
    Copy-Item "$glfw/LICENSE.md" "$build/GLFW-LICENSE.md" -Force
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
$runtime = '-llibcmt','-llibvcruntime','-llibucrt','-loldnames','-lkernel32'
foreach ($name in $Examples) {
    $parts = @("examples/$name/main.ir")
    $libs = $runtime
    if ($name -in $interactive) {
        $kernel = if ($name -eq 'maze') { 'flood' } else { 'step' }
        $parts += "examples/$name/$kernel.ir", 'examples/live/window.ir'
        if ($name -ne 'sand') { $parts += 'examples/live/random.ir' }
        $libs = @("$glfw/lib-vc2022/glfw3_mt.lib") + $runtime + @('-lopengl32','-luser32','-lgdi32','-lshell32')
    } else {
        $parts += "examples/$name/render.ir", 'examples/live/png.ir'
    }
    if ($SourceDirectory) { $parts = @((Join-Path $SourceDirectory "$name.ir")) }
    $exe = "$build/$name.exe"
    & .\build\lcb.exe --target x86_64-windows -O1 --link --entry mainCRTStartup @parts @paths @libs -o $exe
    if ($LASTEXITCODE) { throw "LCB link failed for $name" }
    if ($name -in $interactive) {
        editbin /NOLOGO /SUBSYSTEM:WINDOWS $exe
        if ($LASTEXITCODE) { throw "Could not set the GUI subsystem for $name" }
    }
    Get-Item $exe | Select-Object Name, Length
}
