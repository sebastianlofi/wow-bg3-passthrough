# cross-env.sh: sourced by the Windows builds. They are cross-builds: clang-cl and lld-link (the LLVM release
# build-env.sh pins, on PATH) with Microsoft's C runtime and Windows SDK headers and libraries as xwin lays them out
# (release/win/fetch-tools.ps1 fetches them on a Windows PC; `xwin splat` does the same on Linux and macOS).
#   WOWBG3_WINSDK   that folder (crt/, sdk/)
# Sets WIN_CFLAGS and WIN_LDFLAGS (arrays) for a 64-bit Windows target.
: "${WOWBG3_WINSDK:?WOWBG3_WINSDK is not set (the xwin folder with crt/ and sdk/)}"
[[ -d "$WOWBG3_WINSDK/crt/include" && -d "$WOWBG3_WINSDK/sdk/include/um" ]] || { echo "no crt/ and sdk/ in $WOWBG3_WINSDK" >&2; return 1; }
command -v clang-cl >/dev/null && command -v lld-link >/dev/null || { echo "clang-cl and lld-link are not on PATH" >&2; return 1; }
s="$WOWBG3_WINSDK"
WIN_CFLAGS=(--target=x86_64-pc-windows-msvc /nologo /c /O2 /MD /EHsc /W3 /Brepro -fuse-ld=lld
    /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX /DWIN32_LEAN_AND_MEAN
    -imsvc "$s/crt/include" -imsvc "$s/sdk/include/ucrt" -imsvc "$s/sdk/include/um" -imsvc "$s/sdk/include/shared")
WIN_LDFLAGS=(/nologo /Brepro "/libpath:$s/crt/lib/x86_64" "/libpath:$s/sdk/lib/um/x86_64" "/libpath:$s/sdk/lib/ucrt/x86_64")
