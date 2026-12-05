#!/usr/bin/env bash
# build-benilla.sh: benilla (the WoW client) for Windows, cross-built with Rust's x86_64-pc-windows-msvc target, lld-link
# and clang-cl (release/win/cross-env.sh's compiler, runtime and SDK) on Linux or macOS.
#   BENILLA_SRC          benilla at the pinned commit with patches/benilla applied (release/build-env.sh says how)
#   CARGO_HOME, RUSTUP_HOME   the Rust toolchain (with the x86_64-pc-windows-msvc target added)
#   WOWBG3_WINSDK        the xwin folder (crt/, sdk/); on a case-sensitive file system run sdk-case-links.py on it first
#   WOWBG3_BUILD         output: $WOWBG3_BUILD/benilla-win/benilla.exe
# The SDK path must hold no space: the cc crate splits its flags at spaces.
set -euo pipefail
: "${BENILLA_SRC:?}" "${CARGO_HOME:?}" "${RUSTUP_HOME:?}" "${WOWBG3_WINSDK:?}" "${WOWBG3_BUILD:?}"
s="$WOWBG3_WINSDK"
[[ "$s" != *" "* ]] || { echo "WOWBG3_WINSDK holds a space: give it through a link without one" >&2; exit 1; }
command -v clang-cl >/dev/null && command -v lld-link >/dev/null && command -v llvm-lib >/dev/null \
    || { echo "clang-cl, lld-link and llvm-lib must be on PATH" >&2; exit 1; }
export PATH="$CARGO_HOME/bin:$PATH"
export CARGO_TARGET_X86_64_PC_WINDOWS_MSVC_LINKER=lld-link
export CC_x86_64_pc_windows_msvc=clang-cl CXX_x86_64_pc_windows_msvc=clang-cl AR_x86_64_pc_windows_msvc=llvm-lib
f="--target=x86_64-pc-windows-msvc -imsvc $s/crt/include -imsvc $s/sdk/include/ucrt -imsvc $s/sdk/include/um -imsvc $s/sdk/include/shared"
export CFLAGS_x86_64_pc_windows_msvc="$f" CXXFLAGS_x86_64_pc_windows_msvc="$f"
export CARGO_ENCODED_RUSTFLAGS="$(printf '%s\x1f%s\x1f%s' "-Lnative=$s/crt/lib/x86_64" "-Lnative=$s/sdk/lib/um/x86_64" "-Lnative=$s/sdk/lib/ucrt/x86_64")"
export CARGO_TARGET_DIR="$WOWBG3_BUILD/benilla-win-target"
cd "$BENILLA_SRC"
cargo build --release --no-default-features --target x86_64-pc-windows-msvc -j "${WOWBG3_JOBS:-4}"
mkdir -p "$WOWBG3_BUILD/benilla-win"
rel="$CARGO_TARGET_DIR/x86_64-pc-windows-msvc/release"
[ -f "$rel/benilla.exe" ] || { echo "no benilla.exe built" >&2; exit 1; }
find "$rel" -maxdepth 1 -name '*.exe' -exec cp {} "$WOWBG3_BUILD/benilla-win/" \;
ls -la "$WOWBG3_BUILD/benilla-win/"
