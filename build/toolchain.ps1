# Usage: powershell -File build\toolchain.ps1   Fetches the pinned LLVM, CMake and Ninja into tools\, where the presets look.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$root = Split-Path -Parent $PSScriptRoot
$tools = Join-Path $root 'tools'
$fetch = Join-Path $tools 'fetch'
New-Item -ItemType Directory -Force $fetch | Out-Null

$pins = @(
    @{ Name = 'cmake'; Check = 'cmake\cmake-4.5.1-windows-x86_64\bin\cmake.exe'
       Url = 'https://github.com/Kitware/CMake/releases/download/v4.5.1/cmake-4.5.1-windows-x86_64.zip'
       Sha = 'bfe6eadb245dc8213e0d3feea316b520cb2aae92f5667ffd76059ba6b05c430c' },
    @{ Name = 'llvm'; Check = 'llvm\bin\clang.exe'
       Url = 'https://github.com/llvm/llvm-project/releases/download/llvmorg-23.1.6/clang%2Bllvm-23.1.6-x86_64-pc-windows-msvc.tar.xz'
       Sha = '16af05919cf36958dfb4ddaa4fc4d9d4ff577f5daeb76bc112ea49cd8ced82b2' },
    @{ Name = 'ninja'; Check = 'ninja\ninja.exe'
       Url = 'https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-win.zip'
       Sha = '07fc8261b42b20e71d1720b39068c2e14ffcee6396b76fb7a795fb460b78dc65' }
)

foreach ($p in $pins) {
    if (Test-Path (Join-Path $tools $p.Check)) { continue }
    $file = Join-Path $fetch ([uri]::UnescapeDataString(($p.Url -split '/')[-1]))
    Invoke-WebRequest -Uri $p.Url -OutFile $file
    if ((Get-FileHash -Algorithm SHA256 $file).Hash -ne $p.Sha) { throw "checksum mismatch: $file" }
    $dest = Join-Path $tools $p.Name
    New-Item -ItemType Directory -Force $dest | Out-Null
    if ($p.Name -eq 'llvm') {
        # CMake unpacks .xz, which the tar of Windows Server 2022 cannot. The archive holds one top folder, whose contents
        # go straight into tools\llvm.
        $unpacked = Join-Path $fetch 'llvm'
        New-Item -ItemType Directory -Force $unpacked | Out-Null
        $cmake = Join-Path $tools 'cmake\cmake-4.5.1-windows-x86_64\bin\cmake.exe'
        & $cmake -E chdir $unpacked $cmake -E tar xf $file
        if ($LASTEXITCODE -ne 0) { throw "unpacking failed: $file" }
        Get-ChildItem -LiteralPath $unpacked | Get-ChildItem | Move-Item -Destination $dest
    } else {
        Expand-Archive -Path $file -DestinationPath $dest -Force
    }
    Remove-Item $file
}
Remove-Item -Recurse -Force $fetch
'toolchain ready'
