#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
work="$root/build"
downloads="$work/downloads"
toolchain="$work/toolchain"
llvm="$toolchain/usr/lib/llvm-14"
submodule="$root/third_party/kallgraph"
jobs=${JOBS:-6}

if [[ $(uname -s) != Linux || $(uname -m) != x86_64 ]]; then
    echo 'The pinned toolchain requires x86-64 Linux.' >&2
    exit 1
fi
if ! commit=$(git -C "$submodule" rev-parse HEAD) || [[ $commit != 058f9b5cbdd3b9a7ddfb292cf50f48422a68c88c ]]; then
    echo 'Initialize the pinned dependency with git submodule update --init.' >&2
    exit 1
fi
mkdir -p "$downloads"
manifest=$(sha256sum "$root/scripts/toolchain.sha256" | cut -d' ' -f1)
if [[ ! -f "$toolchain/$manifest" ]]; then
    staging=$(mktemp -d "$work/toolchain.XXXXXXXX")
    trap 'rm -rf -- "$staging"' EXIT
    while read -r checksum file; do
        case "$file" in
            libxml2_*) pool=main/libx/libxml2 ;;
            libicu74_*) pool=main/i/icu ;;
            *) pool=universe/l/llvm-toolchain-14 ;;
        esac
        if ! (cd "$downloads" && printf '%s  %s\n' "$checksum" "$file" | sha256sum --check --status >/dev/null 2>&1); then
            echo "Downloading $file"
            curl -fsSL --connect-timeout 15 --max-time 180 --retry 3 --retry-all-errors \
                "https://archive.ubuntu.com/ubuntu/pool/$pool/$file" -o "$downloads/$file.part"
            (cd "$downloads" && printf '%s  %s.part\n' "$checksum" "$file" | sha256sum --check --status)
            mv -- "$downloads/$file.part" "$downloads/$file"
        fi
        dpkg-deb --extract "$downloads/$file" "$staging"
    done < "$root/scripts/toolchain.sha256"
    touch "$staging/$manifest"
    rm -rf -- "$toolchain"
    mv -- "$staging" "$toolchain"
    trap - EXIT
fi

export LD_LIBRARY_PATH="$toolchain/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export LLVM_DIR="$llvm/lib/cmake/llvm"
common=(-DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5
        "-DCMAKE_C_COMPILER=$llvm/bin/clang" "-DCMAKE_CXX_COMPILER=$llvm/bin/clang++")

if [[ ${1:-} != --tool-only ]]; then
    compat="$root/patches/0001-local-toolchain.patch"
    witness="$root/patches/0002-witness-paths.patch"

    export_source() {
        local destination=$1 stamp
        shift
        stamp=$(cat "$@" | sha256sum | cut -d' ' -f1)
        if [[ -f "$destination/.$commit-$stamp" ]]; then
            return
        fi
        rm -rf -- "$destination"
        mkdir -p "$destination"
        git -C "$submodule" archive "$commit" | tar -xf - -C "$destination"
        # git apply resolves patch paths relative to its repository root when it finds one.
        for patch in "$@"; do
            GIT_CEILING_DIRECTORIES="$work" git -C "$destination" apply "$patch"
        done
        touch "$destination/.$commit-$stamp"
    }

    standard="$work/kallgraph-standard-source"
    instrumented="$work/kallgraph-witness-source"
    export_source "$standard" "$compat"
    export_source "$instrumented" "$compat" "$witness"
    cmake -S "$standard/SVF-2.5" -B "$standard/SVF-2.5/Release-build" "${common[@]}"
    cmake --build "$standard/SVF-2.5/Release-build" --target Svf --parallel "$jobs"
    for mode in standard witness; do
        cmake -S "$work/kallgraph-$mode-source" -B "$work/kallgraph-$mode" "${common[@]}" "-DSVF_DIR=$standard/SVF-2.5"
        cmake --build "$work/kallgraph-$mode" --target KallGraph --parallel "$jobs"
    done
fi

cmake -S "$root" -B "$work/tool" "${common[@]}" -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    "-DLLVM_DIR=$LLVM_DIR" "-DClang_DIR=$llvm/lib/cmake/clang"
cmake --build "$work/tool" --parallel "$jobs"
