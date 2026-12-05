# env.ps1: dot-source it. The sandbox's tools on this shell's PATH, and where clang-cl and lld-link find Microsoft's
# headers and libraries. Changes this shell only.
$root = if ($env:WOWBG3_WIN_ROOT) { $env:WOWBG3_WIN_ROOT } else { 'C:\WOW-BG3' }
$t = Join-Path $root 'tools'
$env:PATH = "$t\llvm\bin;$t\cmake\bin;$t\ninja;$t\git\cmd;$t\cargo\bin;" + $env:PATH
$env:RUSTUP_HOME = "$t\rustup"; $env:CARGO_HOME = "$t\cargo"
$s = "$t\winsdk"
$env:INCLUDE = "$s\crt\include;$s\sdk\include\ucrt;$s\sdk\include\um;$s\sdk\include\shared"
$env:LIB = "$s\crt\lib\x86_64;$s\sdk\lib\um\x86_64;$s\sdk\lib\ucrt\x86_64"
$env:CC = 'clang-cl'; $env:CXX = 'clang-cl'
# Rust links with the sandbox's lld-link.
$env:CARGO_TARGET_X86_64_PC_WINDOWS_MSVC_LINKER = 'lld-link'
