#!/bin/sh
# Builds a Rust part with LLVM-MinGW: sh tools/build_rust.sh render|launcher [test]
# render = the window and GPU library of the game, launcher = Launcher.exe. Needs clang and cargo on PATH.
cd "$(dirname "$0")/../$1" && [ -f Cargo.toml ] || exit 1
HERE=$(cygpath -m "$PWD")
LLVM=$(cygpath -m "$(dirname "$(command -v clang)")")
SYSROOT=$(rustc --print sysroot | tr '\\' '/')
SELF=$SYSROOT/lib/rustlib/x86_64-pc-windows-gnu/lib/self-contained
export CARGO_TARGET_X86_64_PC_WINDOWS_GNULLVM_LINKER="$LLVM/x86_64-w64-mingw32-clang.exe"
export CARGO_TARGET_X86_64_PC_WINDOWS_GNULLVM_AR="$LLVM/llvm-ar.exe"
# With a windows-gnu host the build scripts have to be linked by LLVM too: Rust's own GNU ld makes crashing programs
# from the import libraries of LLVM's dlltool. Cargo gives build scripts no RUSTFLAGS, so a small wrapper adds a folder
# with Rust's libgcc (only that: the C runtime has to be LLVM's).
if [ -f "$SELF/libgcc_eh.a" ]; then
  mkdir -p target/host-lib
  cp "$SELF/libgcc.a" "$SELF/libgcc_eh.a" target/host-lib/
  printf '@"%s" %%* "-L%s"\r\n' "$CARGO_TARGET_X86_64_PC_WINDOWS_GNULLVM_LINKER" "$HERE/target/host-lib" > target/host-link.cmd
  export CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER="$HERE/target/host-link.cmd"
fi
# Panic messages name source files: keep the folders of this PC out of the programs. Flags are separated by \x1f.
REMAP=
for pair in "$(cygpath -w "${CARGO_HOME:-$HOME/.cargo}")=cargo" "$(cygpath -w "$SYSROOT")=rust" "$(cygpath -w "$PWD")=$1"; do
  REMAP="$REMAP${REMAP:+$(printf '\037')}--remap-path-prefix=$pair"
done
export CARGO_ENCODED_RUSTFLAGS="$REMAP"
if [ "$2" = test ]; then cargo test --target x86_64-pc-windows-gnullvm; else cargo build --release --target x86_64-pc-windows-gnullvm; fi
