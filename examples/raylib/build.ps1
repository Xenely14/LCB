[CmdletBinding()]
param(
    [string]$Backend = (Join-Path $PSScriptRoot '../../build/lcb.exe'),
    [string]$BuildDirectory = (Join-Path $PSScriptRoot 'build'),
    [string]$SourceDirectory
)

$ErrorActionPreference = 'Stop'
$Backend = (Resolve-Path -LiteralPath $Backend).Path
New-Item -ItemType Directory -Force $BuildDirectory | Out-Null
$BuildDirectory = (Resolve-Path -LiteralPath $BuildDirectory).Path
$vendor = Join-Path $BuildDirectory 'vendor'
$package = 'raylib-6.2_win64_msvc16'
$archive = Join-Path $vendor "$package.zip"
$libraryPaths = Join-Path $vendor "$package/lib"
New-Item -ItemType Directory -Force $vendor | Out-Null
if (-not (Test-Path -LiteralPath $archive)) {
    Invoke-WebRequest "https://github.com/raysan5/raylib/releases/download/6.2/$package.zip" -OutFile $archive
}
$sha = '8467b5dd6db4d7ab942f3148a3d30d93be6ed9b2fab88069d177e59604268ebd'
if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $sha) {
    throw 'The downloaded raylib archive does not match the published digest.'
}
if (-not (Test-Path -LiteralPath (Join-Path $libraryPaths 'raylib.lib'))) {
    Expand-Archive -LiteralPath $archive -DestinationPath $vendor -Force
}

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$vs = & $vswhere -latest -products '*' -property installationPath -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64
if (-not $vs) { throw 'MSVC x64 build tools are required.' }
$vc = Get-ChildItem (Join-Path $vs 'VC/Tools/MSVC') -Directory |
    Sort-Object { [Version]$_.Name } -Descending | Select-Object -First 1
$sdkRoot = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits/10/Lib'
$sdk = Get-ChildItem $sdkRoot -Directory | Where-Object {
    (Test-Path (Join-Path $_.FullName 'um/x64/opengl32.lib')) -and
    (Test-Path (Join-Path $_.FullName 'ucrt/x64/ucrt.lib'))
} | Sort-Object { [Version]$_.Name } -Descending | Select-Object -First 1
if (-not $sdk) { throw 'Windows SDK libraries for x64 are required.' }

$editbin = Join-Path $vc.FullName 'bin/Hostx64/x64/editbin.exe'
$linkFlags = @('-L', (Join-Path $vc.FullName 'lib/x64'), '-L', (Join-Path $sdk.FullName 'ucrt/x64'),
               '-L', (Join-Path $sdk.FullName 'um/x64'), '-lmsvcrt', '-lvcruntime', '-lucrt', '-loldnames', '-lkernel32')
$graphics = @('-luser32', '-lgdi32', '-lwinmm', '-lshell32', '-lopengl32', '-lole32', '-ladvapi32', '-luuid')
$staticLibrary = Join-Path $libraryPaths 'raylib.lib'
$dll = Join-Path $BuildDirectory 'raylib.dll'
Copy-Item -LiteralPath (Join-Path $libraryPaths 'raylib.dll') -Destination $dll

if (-not $SourceDirectory) {
    $scene = Join-Path $BuildDirectory 'cube.obj'
    & $Backend --target x86_64-windows --object -O1 (Join-Path $PSScriptRoot 'cube.ir') -o $scene
    if ($LASTEXITCODE) { throw 'The backend could not compile the cube IR.' }
}

foreach ($build in @(
    @{ Name = 'Static'; IR = 'static.ir'; Link = @($staticLibrary) + $graphics },
    @{ Name = 'Dynamic'; IR = 'dynamic.ir'; Link = @((Join-Path $libraryPaths 'raylibdll.lib')) }
)) {
    $name = "cube-$($build.Name.ToLowerInvariant())"
    $exe = Join-Path $BuildDirectory "$name.exe"
    if ($SourceDirectory) {
        $parts = @((Join-Path $SourceDirectory "$name.ir"))
    } else {
        $parts = $scene, (Join-Path $PSScriptRoot $build.IR)
    }
    $dependency = $build.Link
    & $Backend --target x86_64-windows --link -O1 --entry mainCRTStartup `
        @parts @dependency @linkFlags -o $exe
    if ($LASTEXITCODE) { throw "The backend could not link the $($build.Name) executable." }
    & $editbin /NOLOGO /SUBSYSTEM:WINDOWS $exe
    if ($LASTEXITCODE) { throw "Could not set the Windows GUI subsystem for $exe." }
    Get-Item -LiteralPath $exe
}
