#!/usr/bin/env bash
set -euo pipefail

server_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
build_root="$server_root/build/linux"
output="$server_root/bin"
archive="$server_root/upstream/apx-cod4x-build-source.zip"
jobs=$(getconf _NPROCESSORS_ONLN)
if (( jobs > 8 )); then jobs=8; fi
test_transport=false
prepare_only=false

usage() {
    printf '%s\n' "Usage: $0 [--jobs N] [--build-dir DIR] [--output-dir DIR] [--prepare-only] [--test]"
}

while (($#)); do
    case "$1" in
        --jobs|--build-dir|--output-dir)
            if (($# < 2)) || [[ $2 == --* || -z $2 ]]; then usage >&2; exit 2; fi
            case "$1" in
                --jobs) jobs=$2 ;;
                --build-dir) build_root=$2 ;;
                --output-dir) output=$2 ;;
            esac
            shift ;;
        --prepare-only) prepare_only=true ;;
        --test) test_transport=true ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; exit 2 ;;
    esac
    shift
done

if [[ $(uname -s) != Linux || ! $(uname -m) =~ ^(x86_64|i[3-6]86)$ ]]; then
    printf '%s\n' 'Build on x86 Linux with i386 support.' >&2
    exit 1
fi
if [[ ! $jobs =~ ^[1-9][0-9]?$ ]]; then usage >&2; exit 2; fi

mkdir -p -- "$build_root"
build_root=$(cd -- "$build_root" && pwd -P)
exec 9>"$build_root/build.lock"
flock 9

expected=40ef74fb829cabf0184e964b14f4cf1e34c43a5e0efad62008c7f664f269b2ab
printf '%s  %s\n' "$expected" "$archive" | sha256sum --check --status
source_id=$(sha256sum -- "$archive" "$server_root/build-server.sh" "$server_root"/patches/*.patch "$server_root"/native/*.h |
    cut -d ' ' -f 1 | sha256sum | cut -c 1-16)
source="$build_root/source-$source_id"

if [[ ! -f $source/.prepared ]]; then
    stage=$(mktemp -d "$build_root/preparing.XXXXXXXX")
    python3 - "$archive" "$stage" <<'PY'
from pathlib import Path
import sys
from zipfile import ZipFile

destination = Path(sys.argv[2])
with ZipFile(sys.argv[1]) as archive:
    archive.extractall(destination)
pool = destination / "src/db_load.cpp"
source = pool.read_bytes()
newline = b"\r\n" if b"\r\n" in source else b"\n"
old = b"g_poolSize[ASSET_TYPE_TECHNIQUE_SET] = 1024;"
anchor = b"  g_poolSizeModified[ASSET_TYPE_WEAPON] = true;"
if source.count(old) != 1 or source.count(anchor) != 1:
    raise SystemExit("Unexpected asset-pool source")
pool.write_bytes(source.replace(old, old.replace(b"1024", b"2048")).replace(
    anchor, anchor + newline + b"  g_poolSizeModified[ASSET_TYPE_TECHNIQUE_SET] = true;"))

# Keep this locally built executable under the operator's release process.
common = destination / "src/common.c"
source = common.read_bytes()
updater = b"Sec_Update( qfalse );"
if source.count(updater) != 1:
    raise SystemExit("Unexpected stock updater entry point")
common.write_bytes(source.replace(updater, b"/* Uptown Linux builds are updated by the operator. */"))

# The 32-bit libc stat/readdir interfaces otherwise skip files with large inode numbers.
unix = destination / "src/unix/sys_unix.c"
source = unix.read_bytes()
newline = b"\r\n" if b"\r\n" in source else b"\n"
unix.write_bytes(b"#define _FILE_OFFSET_BITS 64" + newline + source)
PY
    for name in pg chat inspect admin; do
        GIT_CEILING_DIRECTORIES="$build_root" git -C "$stage" apply "$server_root/patches/native-$name.patch"
    done
    mkdir -p -- "$stage/bin" "$stage/lib" "$stage/obj"
    touch -- "$stage/.prepared"
    mv -T -- "$stage" "$source"
fi

for item in "$server_root"/native/*; do
    name=${item##*/}
    if ! cmp -s -- "$item" "$source/src/$name"; then
        cp -- "$item" "$source/src/$name"
    fi
done

if "$prepare_only"; then
    printf 'Prepared Linux source: %s\n' "$source"
    exit 0
fi

export LC_ALL=C
for tool in gcc g++ nasm make; do
    if ! command -v "$tool" >/dev/null; then
        printf 'Missing build tool: %s\n' "$tool" >&2
        exit 1
    fi
done
if ! printf 'int main() { return 0; }\n' | g++ -m32 -x c++ - -o "$build_root/toolchain-check"; then
    printf '%s\n' 'Install the 32-bit GCC/G++ development libraries (g++-multilib on Debian).' >&2
    exit 1
fi

make_args=(-C "$source" -j "$jobs" OS=Linux BUILD_NUMBER=0 BUILD_BRANCH=uptown_deathrun
    BUILD_REVISION=ddd65fce1a1093017bad2dbb6840d75d11c0d56f)
make "${make_args[@]}" mbedtls tomcrypt
make "${make_args[@]}" bin/uptown_cod4x_dedrun TARGETNAME=uptown_cod4x_dedrun \
    'LINUX_LFLAGS=-m32 -g -no-pie -static-libgcc -rdynamic -Wl,-rpath=./'

mkdir -p -- "$output"
if "$test_transport"; then
    gcc -m32 -O1 -std=gnu11 -Wall -Wextra -Werror -pthread -I "$server_root/native" \
        "$server_root/native/uptown_pg_transport.c" "$server_root/tests/transport_harness.c" \
        -o "$build_root/transport-harness"
    python3 "$server_root/tests/test_connector.py" --harness "$build_root/transport-harness"
fi
staged_binary=$(mktemp "$output/.uptown_cod4x_dedrun.XXXXXXXX")
trap 'rm -f -- "$staged_binary"' EXIT
install -m 0755 -- "$source/bin/uptown_cod4x_dedrun" "$staged_binary"
mv -fT -- "$staged_binary" "$output/uptown_cod4x_dedrun"
printf 'Built Linux server: %s/uptown_cod4x_dedrun\n' "$output"
