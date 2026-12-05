# fetch-tools.ps1: the Windows build sandbox. Every tool is downloaded from its publisher, checked against the
# sha256 kept here and unpacked under one folder; nothing is installed, no PATH or registry change. Removing the
# folder removes all of it. Root: $env:WOWBG3_WIN_ROOT (default C:\WOW-BG3). Run again at any time: what is there
# and checks out is kept. Then: . release\win\env.ps1 puts the tools on this shell's PATH only.
param([switch]$AcceptMicrosoftLicence)
$ErrorActionPreference = 'Stop'; $ProgressPreference = 'SilentlyContinue'
$root = if ($env:WOWBG3_WIN_ROOT) { $env:WOWBG3_WIN_ROOT } else { 'C:\WOW-BG3' }
$dl = Join-Path $root 'dl'; $tools = Join-Path $root 'tools'
New-Item -ItemType Directory -Force $dl, $tools | Out-Null

function Get-Pinned($name, $url, $sha) {
    $f = Join-Path $dl $name
    if (-not (Test-Path $f) -or (Get-FileHash $f -Algorithm SHA256).Hash -ne $sha.ToUpper()) {
        Write-Host "fetch $name"
        curl.exe -sSfL --retry 4 -o "$f.part" $url; if ($LASTEXITCODE) { throw "download failed: $url" }
        Move-Item -Force "$f.part" $f
    }
    if ((Get-FileHash $f -Algorithm SHA256).Hash -ne $sha.ToUpper()) { throw "sha256 of $name is not the pinned one" }
    return $f
}
function Expand-To($archive, $dir, [switch]$Strip) {
    if (Test-Path (Join-Path $dir '.done')) { return }
    if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
    New-Item -ItemType Directory -Force $dir | Out-Null
    if ($Strip) { tar.exe -xf $archive -C $dir --strip-components=1 } else { tar.exe -xf $archive -C $dir }
    if ($LASTEXITCODE) { throw "unpack failed: $archive" }
    New-Item -ItemType File (Join-Path $dir '.done') | Out-Null
    Write-Host "unpacked $(Split-Path $dir -Leaf)"
}

Expand-To (Get-Pinned 'MinGit-2.56.1-64-bit.zip' 'https://github.com/git-for-windows/git/releases/download/v2.56.1.windows.1/MinGit-2.56.1-64-bit.zip' '4a92850b6e917da4fd010669b614b55dccf5b0ec333a534cc4be4700dfefdafd') (Join-Path $tools 'git')
Expand-To (Get-Pinned 'cmake-4.5.0-windows-x86_64.zip' 'https://github.com/Kitware/CMake/releases/download/v4.5.0/cmake-4.5.0-windows-x86_64.zip' '301b1728317ccd84e984b02e366a8293735bc5ac618757d3d8f58b578f062411') (Join-Path $tools 'cmake') -Strip
Expand-To (Get-Pinned 'ninja-win-1.13.2.zip' 'https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-win.zip' '07fc8261b42b20e71d1720b39068c2e14ffcee6396b76fb7a795fb460b78dc65') (Join-Path $tools 'ninja')
Expand-To (Get-Pinned 'xwin-0.10.0-x86_64-pc-windows-msvc.tar.gz' 'https://github.com/Jake-Shadle/xwin/releases/download/0.10.0/xwin-0.10.0-x86_64-pc-windows-msvc.tar.gz' '96e83665ef5c1406aabd0be603a8d08e67e604f36fda630b6807ee948a614e26') (Join-Path $tools 'xwin') -Strip
Expand-To (Get-Pinned 'clang+llvm-23.1.6-x86_64-pc-windows-msvc.tar.xz' 'https://github.com/llvm/llvm-project/releases/download/llvmorg-23.1.6/clang%2Bllvm-23.1.6-x86_64-pc-windows-msvc.tar.xz' '16af05919cf36958dfb4ddaa4fc4d9d4ff577f5daeb76bc112ea49cd8ced82b2') (Join-Path $tools 'llvm') -Strip

# Microsoft's C runtime and Windows SDK headers and libraries, for clang-cl and lld-link (no Visual Studio install):
# xwin fetches them from Microsoft's own servers. They come under Microsoft's licence, which has to be accepted.
$sdk = Join-Path $tools 'winsdk'
if (-not (Test-Path (Join-Path $sdk '.done'))) {
    if (-not $AcceptMicrosoftLicence) { throw 'the Windows SDK needs -AcceptMicrosoftLicence (https://go.microsoft.com/fwlink/?LinkId=2086102)' }
    & (Join-Path $tools 'xwin\xwin.exe') --accept-license --cache-dir (Join-Path $dl 'xwin-cache') --arch x86_64 splat --output $sdk
    if ($LASTEXITCODE) { throw 'xwin failed' }
    New-Item -ItemType File (Join-Path $sdk '.done') | Out-Null
}
# Rust for benilla and the fight bridge, the version release/build-env.sh pins, in the sandbox's own homes. Its
# linker is the sandbox's lld-link with Microsoft's libraries from above (env.ps1), no Visual Studio.
$rust = '1.98.1'
$env:RUSTUP_HOME = Join-Path $tools 'rustup'; $env:CARGO_HOME = Join-Path $tools 'cargo'
if (-not (Test-Path (Join-Path $env:CARGO_HOME "bin\cargo.exe"))) {
    $init = Get-Pinned 'rustup-init-1.29.3.exe' 'https://static.rust-lang.org/rustup/archive/1.29.3/x86_64-pc-windows-msvc/rustup-init.exe' '38027d51d69a5d05493627a0634dbea52d6cd793c8f072d2373d3f4163eec7db'
    & $init -y --no-modify-path --profile minimal --default-toolchain $rust --default-host x86_64-pc-windows-msvc
    if ($LASTEXITCODE) { throw 'rustup failed' }
}
Write-Host 'tools ready'
