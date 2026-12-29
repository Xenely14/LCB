$ErrorActionPreference = 'Stop'
if ([System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture -ne 'Arm64') {
    throw 'The Windows ARM64 tests require an ARM64 operating system.'
}

$directory = 'build/pe-arm64'
New-Item -ItemType Directory -Force $directory | Out-Null
$backend = './build/lcb.exe'
$sdk = Join-Path $env:WindowsSdkDir "Lib/$($env:WindowsSDKLibVersion.TrimEnd('\'))"
$systemLibraries = Join-Path $sdk 'um/arm64'
$runtimeLibraries = Join-Path $env:VCToolsInstallDir 'lib/arm64'
$ucrtLibraries = Join-Path $sdk 'ucrt/arm64'

function Invoke-Backend {
    & $backend --target aarch64-windows @args
    if ($LASTEXITCODE -ne 0) { throw 'LCB compilation or linking failed.' }
}

function Assert-Exit42($path) {
    & $path
    if ($LASTEXITCODE -ne 42) { throw "Expected exit code 42 from $path, received $LASTEXITCODE." }
}

& cl.exe /nologo /std:c11 /O2 /W4 /WX "/Fo$directory/client.obj" "/Fe$directory/client.exe" tests/windows/pe_arm64.c
if ($LASTEXITCODE -ne 0) { throw 'The native Windows client failed to build.' }

foreach ($option in @('-O0', '-O1')) {
    Invoke-Backend --link $option tests/windows/pelink_exit.ir -L $systemLibraries -lkernel32 -o "$directory/exit.exe"
    Assert-Exit42 "$directory/exit.exe"

    Invoke-Backend --archive $option tests/windows/pelink_exit.ir -o "$directory/start.lib"
    Invoke-Backend --link "$directory/start.lib" -L $systemLibraries -lkernel32 -o "$directory/archive.exe"
    Assert-Exit42 "$directory/archive.exe"

    Invoke-Backend --link $option tests/run/atomics.ir tests/windows/pelink_start.ir `
        -L $systemLibraries -lkernel32 -o "$directory/atomics.exe"
    & "$directory/atomics.exe"
    if ($LASTEXITCODE -ne 0) { throw "Windows ARM64 atomics failed at $option with exit $LASTEXITCODE." }
    Write-Output "Windows ARM64 atomic operations passed at $option."

    Invoke-Backend --link --shared $option tests/windows/pe_arm64.ir -L $systemLibraries -lkernel32 `
        -L $runtimeLibraries -lvcruntime -o "$directory/arm64.dll"
    & "$directory/client.exe" (Resolve-Path "$directory/arm64.dll").Path
    if ($LASTEXITCODE -ne 0) { throw "The ARM64 DLL or exception test failed at $option with exit $LASTEXITCODE." }

    Invoke-Backend --link --shared $option tests/windows/library.ir -o "$directory/exports.dll"
    Invoke-Backend --link $option tests/windows/client.ir tests/windows/pelink_start.ir "$directory/exports.dll" `
        -L $systemLibraries -lkernel32 -o "$directory/imports.exe"
    & "$directory/imports.exe"
    if ($LASTEXITCODE -ne 0) { throw "The ARM64 DLL imports failed at $option with exit $LASTEXITCODE." }
    Write-Output "Windows ARM64 executable, archive, DLL and unwind passed at $option."
}

foreach ($crt in @(
    @{ Option = '/MD'; Name = 'dynamic'; Libraries = @('-lmsvcrt', '-lvcruntime', '-lucrt') },
    @{ Option = '/MT'; Name = 'static'; Libraries = @('-llibcmt', '-llibvcruntime', '-llibUCRT') }
)) {
    & cl.exe /nologo /std:c11 /O2 /c /Zl $crt.Option /DTEST_CRT "/Fo$directory/crt.obj" tests/windows/tls.c
    if ($LASTEXITCODE -ne 0) { throw 'The Windows CRT fixture failed to compile.' }
    foreach ($option in @('-O0', '-O1')) {
        $libraries = $crt.Libraries
        $executable = "$directory/crt-$($crt.Name).exe"
        Invoke-Backend --link $option --entry mainCRTStartup "$directory/crt.obj" tests/windows/tls.ir `
            -L $runtimeLibraries -L $ucrtLibraries -L $systemLibraries @libraries -loldnames -lkernel32 -o $executable
        $output = & $executable verify
        if ($LASTEXITCODE -ne 0 -or $output -ne 'CRT and TLS status 0') {
            throw "The $($crt.Name) Windows ARM64 CRT fixture failed at $option."
        }
        Write-Output "Windows ARM64 $($crt.Name) CRT and threaded TLS passed at $option."
    }
}
