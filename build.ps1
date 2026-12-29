# Windows build: .\build.ps1 [-Test] [-Msvc] [-Embedding]
# Compiles with zig cc by default, with -Msvc by the Microsoft compiler.
param([switch]$Msvc, [switch]$Test, [switch]$Embedding)
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot
New-Item -ItemType Directory -Force build | Out-Null

if ($Msvc -and -not (Get-Command cl -ErrorAction SilentlyContinue)) {
    # load the Visual Studio environment variables
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $root = & $vswhere -latest -products * -property installationPath `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64
    if (-not $root) { throw "MSVC C++ compiler is not installed" }
    cmd /c "`"$root\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
        $name, $value = $_ -split "=", 2
        if ($null -ne $value) { Set-Item "env:$name" $value }
    }
}

$driverSource = (Get-Item -LiteralPath 'src\main.c').FullName
$lib = Get-ChildItem -LiteralPath src -Recurse -File -Filter '*.c' |
    Where-Object FullName -ne $driverSource | ForEach-Object FullName

if ($Msvc) {
    $clFlags = '/nologo', '/std:c11', '/utf-8', '/W4', '/O2', '/Isrc', '/D_CRT_SECURE_NO_WARNINGS'
    $objects = $lib | ForEach-Object { "build\obj\$([IO.Path]::GetFileNameWithoutExtension($_)).obj" }
    New-Item -ItemType Directory -Force build\obj | Out-Null
    cl @clFlags /MP /c /Fobuild\obj\ $lib
    if ($LASTEXITCODE -ne 0) { throw "failed to build backend objects" }
}

function Build-CProgram($name, $main) {
    if ($Msvc) {
        cl @clFlags /Fobuild\ "/Febuild\$name.exe" $objects $main
    } else {
        zig cc -Isrc -std=c11 -O2 -Wall -Wextra -Wpedantic -Wshadow -D_CRT_SECURE_NO_WARNINGS $lib $main -o "build\$name.exe"
    }
    if ($LASTEXITCODE -ne 0) { throw "failed to build $name" }
}

Build-CProgram "lcb" $driverSource
if ($Embedding) { Build-CProgram "frontend" "examples\embedding\frontend.c" }
if ($Test) {
    # Use native redirection so PowerShell never decodes the object as text.
    & .\build\lcb.exe --target x86_64-windows --object tests\run\float.ir -o build\file.obj
    if ($LASTEXITCODE -ne 0) { throw "object output failed" }
    cmd.exe /d /c 'build\lcb.exe --target x86_64-windows --object tests\run\float.ir > build\stdout.obj'
    if ($LASTEXITCODE -ne 0 -or (Get-FileHash build\file.obj).Hash -ne (Get-FileHash build\stdout.obj).Hash) {
        throw "redirected object differs from file output"
    }

    Build-CProgram "test" "tests\test.c"
    $programs = Get-ChildItem tests\run\*.ir, examples\*.ir | ForEach-Object FullName
    $cases = @(Get-ChildItem tests\valid\*.ir | ForEach-Object FullName) + $programs
    & .\build\test.exe $cases
    if ($LASTEXITCODE -ne 0) { throw "tests failed" }

    Build-CProgram "archive_test" "tests\archive_test.c"
    & .\build\archive_test.exe
    if ($LASTEXITCODE -ne 0) { throw "archive tests failed" }

    Build-CProgram "run_programs" "tests\run.c"
    New-Item -ItemType Directory -Force build\run | Out-Null
    & .\build\run_programs.exe $programs
    if ($LASTEXITCODE -ne 0) { throw "test programs failed" }

    # dllexport and dllimport
    foreach ($target in 'x86_32-windows-gnu', 'x86_64-windows') {
        $triple = if ($target -eq 'x86_64-windows') { 'x86_64-windows-gnu' } else { 'x86-windows-gnu' }
        foreach ($name in "library", "client") {
            & .\build\lcb.exe --target $target "tests\windows\$name.ir" -o "build\$name.s"
            if ($LASTEXITCODE -ne 0) { throw "failed to compile $name.ir" }
        }
        zig cc -target $triple -shared build\library.s -o build\library.dll
        if ($LASTEXITCODE -ne 0) { throw "failed to build the test DLL" }
        zig cc -target $triple build\client.s build\library.lib -o build\client.exe
        if ($LASTEXITCODE -ne 0) { throw "failed to build the DLL test" }
        & .\build\client.exe
        if ($LASTEXITCODE -ne 0) { throw "DLL test failed" }
        Write-Output "$target DLL passed"
    }

    if ($Msvc) {
        # exceptions must pass through generated functions; __try needs cl
        & .\build\lcb.exe tests\windows\unwind.ir -o build\unwind_ir.s
        if ($LASTEXITCODE -ne 0) { throw "failed to emit the unwind test" }
        zig cc -target x86_64-windows-msvc -c build\unwind_ir.s -o build\unwind_ir.obj
        if ($LASTEXITCODE -ne 0) { throw "failed to assemble the unwind test" }
        cl /nologo /O2 /Fobuild\ /Febuild\unwind.exe tests\windows\unwind.c build\unwind_ir.obj
        if ($LASTEXITCODE -ne 0) { throw "failed to build the unwind test" }
        & .\build\unwind.exe
        if ($LASTEXITCODE -ne 0) { throw "unwind test failed" }

        $libraryPaths = $env:LIB -split ';' | Where-Object { $_ }
        $libraryPathsX86 = $libraryPaths | ForEach-Object { $_ -replace '[\\/]x64[\\/]?$', '\x86' }
        function Find-PeTestLibrary($name, $paths = $libraryPaths) {
            $path = $paths |
                ForEach-Object { Join-Path $_ $name } |
                Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
            if (-not $path) { throw "$name is required for the built-in PE linker tests" }
            $path
        }
        $kernel32 = Find-PeTestLibrary 'kernel32.lib'
        & .\build\lcb.exe --target x86_64-windows --link --shared tests\windows\library.ir -o build\builtin.dll
        if ($LASTEXITCODE -ne 0) { throw "the built-in linker failed to create the DLL" }
        & .\build\lcb.exe --target x86_64-windows --archive tests\windows\client.ir -o build\builtin_client.lib
        if ($LASTEXITCODE -ne 0) { throw "failed to create the built-in client archive" }
        & .\build\lcb.exe --target x86_64-windows --link tests\windows\pelink_start.ir `
            -L build -l:builtin_client.lib -l:builtin.dll -L (Split-Path -Parent $kernel32) -lkernel32 -o build\builtin_client.exe
        if ($LASTEXITCODE -ne 0) { throw "the built-in linker failed to link against the DLL" }
        & .\build\builtin_client.exe
        if ($LASTEXITCODE -ne 0) { throw "the built-in DLL client failed" }
        Write-Output "Built-in PE linker DLL and archive passed"

        cl /nologo /c /O2 /Oi- /GS- /Zl /std:c11 /DTEST_PE_LINKER /Fobuild\unwind_pe.obj tests\windows\unwind.c
        if ($LASTEXITCODE -ne 0) { throw "failed to compile the built-in linker unwind test" }
        zig cc -target x86_64-windows-msvc -c tests\windows\unwind_handler.s -o build\unwind_handler.obj
        if ($LASTEXITCODE -ne 0) { throw "failed to compile the unwind import stub" }
        lib.exe /nologo /machine:x64 /def:tests\windows\unwind_handler.def /out:build\unwind_handler.lib
        if ($LASTEXITCODE -ne 0) { throw "failed to build the unwind import library" }
        cl /nologo /c /O2 /Oi- /GS- /Zl /std:c11 /Fobuild\tls_pe.obj tests\windows\tls.c
        if ($LASTEXITCODE -ne 0) { throw "failed to compile the built-in linker TLS test" }

        function Invoke-PeTest($executable, $name, $argument) {
            $parameters = @{ FilePath = $executable; WindowStyle = 'Hidden'; PassThru = $true }
            if ($argument) { $parameters.ArgumentList = $argument }
            $program = Start-Process @parameters
            if (-not $program.WaitForExit(20000)) {
                $program.Kill()
                throw "the built-in linker $name test timed out"
            }
            if ($program.ExitCode -ne 0) { throw "the built-in linker $name test failed with exit $($program.ExitCode)" }
            Write-Output "Built-in PE linker $name passed"
        }

        foreach ($target in 'x86_64-windows', 'x86_32-windows', 'x86_32-windows-gnu') {
            $system = if ($target -like 'x86_32*') { 'SysWOW64' } else { 'System32' }
            $msvcrt = Join-Path $env:SystemRoot "$system\msvcrt.dll"
            foreach ($optimization in '-O0', '-O1') {
                & .\build\lcb.exe --target $target $optimization --link --standalone `
                    tests\windows\memory_imports.ir $msvcrt -o build\memory_imports.exe
                if ($LASTEXITCODE -ne 0) { throw "failed to link $target memory operations" }
                Invoke-PeTest '.\build\memory_imports.exe' "$target CRT memory imports at $optimization"
            }
        }

        $kernel32X86 = Find-PeTestLibrary 'kernel32.lib' $libraryPathsX86
        foreach ($abi in 'gnu', 'msvc') {
            $target = if ($abi -eq 'gnu') { 'x86_32-windows-gnu' } else { 'x86_32-windows' }
            foreach ($mode in 'PROVIDER', 'CLIENT', 'REBASE') {
                zig cc -target "x86-windows-$abi" -O2 -g0 -fno-stack-protector -fno-sanitize=all "-DPE32_$mode" `
                    -c tests\windows\pe32.c -o "build\pe32_$mode.obj"
                if ($LASTEXITCODE -ne 0) { throw "failed to compile the PE32 $abi $mode fixture" }
            }
            & .\build\lcb.exe --target $target --link --shared build\pe32_PROVIDER.obj $kernel32X86 `
                -o build\win32_builtin.dll
            if ($LASTEXITCODE -ne 0) { throw "failed to link the PE32 $abi DLL" }
            foreach ($mode in 'CLIENT', 'REBASE') {
                $program = ".\build\pe32_$mode.exe"
                & .\build\lcb.exe --target $target --link "build\pe32_$mode.obj" `
                    build\win32_builtin.dll $kernel32X86 -o $program
                if ($LASTEXITCODE -ne 0) { throw "failed to link the PE32 $abi $mode fixture" }
                Invoke-PeTest $program "PE32 $abi $mode"
            }
        }
        zig cc -target x86-windows-msvc -O2 -g0 -fno-stack-protector -fno-sanitize=all `
            -c tests\windows\tls.c -o build\pe32_tls_c.obj
        if ($LASTEXITCODE -ne 0) { throw "failed to compile the Win32 TLS fixture" }
        zig cc -target x86-windows-msvc -O2 -g0 -fno-stack-protector -fno-sanitize=all `
            -c tests\windows\pe32_aggregate.c -o build\pe32_aggregate_c.obj
        if ($LASTEXITCODE -ne 0) { throw "failed to compile the Win32 aggregate fixture" }
        zig cc -target x86-windows-gnu -O2 -g0 -fno-stack-protector -fno-sanitize=all `
            -c tests\windows\pe32_gnu.c -o build\pe32_gnu_c.obj
        if ($LASTEXITCODE -ne 0) { throw "failed to compile the GNU Win32 ABI fixture" }
        & .\build\lcb.exe --target x86_32-windows-gnu --archive build\pe32_gnu_c.obj -o build\pe32_gnu.lib
        if ($LASTEXITCODE -ne 0) { throw "failed to archive the GNU Win32 ABI fixture" }
        foreach ($optimization in '-O0', '-O1') {
            & .\build\lcb.exe --target x86_32-windows $optimization --link tests\windows\pe32.ir `
                build\win32_builtin.dll $kernel32X86 -o build\pe32_ir.exe
            if ($LASTEXITCODE -ne 0) { throw "failed to compile and link the Win32 IR fixture" }
            Invoke-PeTest '.\build\pe32_ir.exe' "Win32 IR at $optimization"
            & .\build\lcb.exe --target x86_32-windows $optimization --link tests\windows\tls.ir `
                build\pe32_tls_c.obj $kernel32X86 -o build\pe32_tls.exe
            if ($LASTEXITCODE -ne 0) { throw "failed to link the Win32 TLS fixture" }
            Invoke-PeTest '.\build\pe32_tls.exe' "Win32 TLS at $optimization"
            & .\build\lcb.exe --target x86_32-windows $optimization --link tests\windows\pe32_aggregate.ir `
                build\pe32_aggregate_c.obj $kernel32X86 -o build\pe32_aggregate.exe
            if ($LASTEXITCODE -ne 0) { throw "failed to link the Win32 aggregate fixture" }
            Invoke-PeTest '.\build\pe32_aggregate.exe' "Win32 aggregates at $optimization"
            & .\build\lcb.exe --target x86_32-windows-gnu $optimization --link tests\windows\pe32_gnu.ir `
                -L build -l:pe32_gnu.lib $kernel32X86 -o build\pe32_gnu.exe
            if ($LASTEXITCODE -ne 0) { throw "failed to link the GNU Win32 ABI fixture" }
            Invoke-PeTest '.\build\pe32_gnu.exe' "GNU Win32 calls and aggregates at $optimization"
        }
        & .\build\lcb.exe --target x86_32-windows tests\windows\pe32.ir -o build\pe32_text.s
        if ($LASTEXITCODE -ne 0) { throw "failed to emit Win32 assembly" }
        zig cc -target x86-windows-msvc -c build\pe32_text.s -o build\pe32_text.obj
        if ($LASTEXITCODE -ne 0) { throw "failed to assemble the Win32 IR fixture" }
        & .\build\lcb.exe --target x86_32-windows --link build\pe32_text.obj build\win32_builtin.dll `
            $kernel32X86 -o build\pe32_text.exe
        if ($LASTEXITCODE -ne 0) { throw "failed to link the Win32 assembly fixture" }
        Invoke-PeTest '.\build\pe32_text.exe' 'Win32 assembly'

        function Test-PeProgram($name, $objects, $entry, $argument, $fixture = $name, [switch]$Win32) {
            $executable = ".\build\${name}_pe.exe"
            $entryOption = if ($entry) { @('--entry', $entry) } else { @() }
            $target, $kernel = if ($Win32) { 'x86_32-windows', $kernel32X86 } else { 'x86_64-windows', $kernel32 }
            foreach ($optimization in '-O0', '-O1') {
                & .\build\lcb.exe --target $target $optimization --link @entryOption "tests\windows\$fixture.ir" `
                    @objects $kernel -o $executable
                if ($LASTEXITCODE -ne 0) { throw "the built-in linker failed to link the $name test" }
                Invoke-PeTest $executable "$name at $optimization" $argument
            }
        }
        Test-PeProgram unwind @('build\unwind_pe.obj', 'build\unwind_handler.obj', 'build\unwind_handler.lib')
        Test-PeProgram tls @('build\tls_pe.obj')

        $msvcHost = Split-Path (Split-Path (Get-Command cl -CommandType Application).Source)
        $clX86 = Join-Path $msvcHost 'x86\cl.exe'
        $loaderLibraryPaths = $libraryPathsX86 | ForEach-Object { "/LIBPATH:$_" }
        & $clX86 /nologo /O2 /std:c11 /Fobuild\dll_load_x86.obj /Febuild\dll_load_x86.exe tests\windows\dll_load.c `
            /link @loaderLibraryPaths
        if ($LASTEXITCODE -ne 0) { throw "failed to compile the Win32 DLL loader test" }
        foreach ($crt in @(
            @{ Flag = '/MD'; Name = 'tls_crt_dynamic'; Libraries = @('msvcrt.lib', 'vcruntime.lib', 'ucrt.lib') },
            @{ Flag = '/MT'; Name = 'tls_crt_static'; Libraries = @('libcmt.lib', 'libvcruntime.lib', 'libucrt.lib') }
        )) {
            $crtObject = "build\$($crt.Name).obj"
            cl /nologo /c /O2 $crt.Flag /Zl /std:c11 /DTEST_CRT "/Fo$crtObject" tests\windows\tls.c
            if ($LASTEXITCODE -ne 0) { throw "failed to compile the built-in linker CRT test" }
            $crtLibraries = ($crt.Libraries + 'oldnames.lib') | ForEach-Object { Find-PeTestLibrary $_ }
            Test-PeProgram $crt.Name (@($crtObject) + $crtLibraries) mainCRTStartup verify tls
            $win32Name = "$($crt.Name)_win32"
            $win32Object = "build\$win32Name.obj"
            & $clX86 /nologo /c /O2 $crt.Flag /Zl /std:c11 /DTEST_CRT "/Fo$win32Object" tests\windows\tls.c
            if ($LASTEXITCODE -ne 0) { throw "failed to compile the Win32 CRT test" }
            $win32Libraries = ($crt.Libraries + 'oldnames.lib') | ForEach-Object {
                Find-PeTestLibrary $_ $libraryPathsX86
            }
            Test-PeProgram $win32Name (@($win32Object) + $win32Libraries) _mainCRTStartup verify tls -Win32

            $dllObject = "build\${win32Name}_dll.obj"
            $dllPath = "build\$win32Name.dll"
            & $clX86 /nologo /c /O2 $crt.Flag /Zl /std:c11 /DTEST_CRT /DTEST_CRT_DLL "/Fo$dllObject" tests\windows\tls.c
            if ($LASTEXITCODE -ne 0) { throw "failed to compile the Win32 CRT DLL test" }
            foreach ($optimization in '-O0', '-O1') {
                & .\build\lcb.exe --target x86_32-windows $optimization --link --shared --entry '__DllMainCRTStartup@12' `
                    tests\windows\tls.ir $dllObject @win32Libraries $kernel32X86 -o $dllPath
                if ($LASTEXITCODE -ne 0) { throw "failed to link the Win32 CRT DLL" }
                Invoke-PeTest '.\build\dll_load_x86.exe' "$win32Name DLL at $optimization" $dllPath
            }
        }

        cl /nologo /c /O2 /GS- /Zl /std:c11 /DEARLY_CALLBACK /Fobuild\dll_early.obj tests\windows\dll_callback.c
        if ($LASTEXITCODE -ne 0) { throw "failed to compile the early DLL TLS callback" }
        cl /nologo /c /O2 /GS- /Zl /std:c11 /Fobuild\dll_late.obj tests\windows\dll_callback.c
        if ($LASTEXITCODE -ne 0) { throw "failed to compile the late DLL TLS callback" }
        cl /nologo /O2 /std:c11 /Fobuild\dll_load.obj /Febuild\dll_load.exe tests\windows\dll_load.c
        if ($LASTEXITCODE -ne 0) { throw "failed to compile the DLL loader test" }
        foreach ($optimization in '-O0', '-O1') {
            & .\build\lcb.exe --target x86_64-windows $optimization --link --shared --entry dll_start `
                tests\windows\dll_start.ir build\dll_late.obj build\dll_early.obj $kernel32 -o build\notification.dll
            if ($LASTEXITCODE -ne 0) { throw "the built-in linker failed to link the DLL entry point test" }
            Invoke-PeTest '.\build\dll_load.exe' "DLL notifications at $optimization" 'build\notification.dll'
        }
    }
}
