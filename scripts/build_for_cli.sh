#!/usr/bin/env bash
# Build against a matching source checkout and the official static archives on Linux and Windows.
set -euo pipefail
tag=${1:?provide the DuckDB release tag}
if [[ ! "$tag" =~ ^v([0-9]+)\.([0-9]+)\.([0-9]+)$ ]]; then
    echo "Provide a DuckDB release tag" >&2
    exit 1
fi
legacy=false
if (( BASH_REMATCH[1] == 1 && BASH_REMATCH[2] == 5 && BASH_REMATCH[3] >= 5 )); then
    legacy=true
elif (( BASH_REMATCH[1] < 2 )); then
    echo "DuckDB v1.5.5 or later is required" >&2
    exit 1
fi
flags=(-DEXTENSION_STATIC_BUILD=OFF)
case "$(uname -s)" in
    Linux) platform=linux; library=libduckdb_static.a ;;
    MINGW*) platform=windows; library=duckdb_static.lib ;;
    Darwin) platform=macos ;;
    *) echo "Unsupported build host" >&2; exit 1 ;;
esac
if [[ "$platform" != macos ]]; then
    host_arch=$(uname -m)
    if [[ "$platform" == windows && "${VSCMD_ARG_TGT_ARCH:-}" == arm64 ]]; then
        host_arch=aarch64
    fi
    case "$host_arch" in
        x86_64) arch=amd64 ;;
        aarch64|arm64) arch=arm64 ;;
        *) echo "Unsupported release architecture" >&2; exit 1 ;;
    esac
    dir=$(mktemp -d)
    trap 'rm -rf "$dir"' EXIT
    url="https://github.com/duckdb/duckdb/releases/download/$tag"
    if $legacy; then
        if [[ "$platform" == windows ]]; then
            echo "DuckDB 1.5.x does not publish the MSVC static libraries required by this script" >&2
            exit 1
        fi
        curl -fsSL --retry 3 "$url/static-libs-$platform-$arch.zip" -o "$dir/static.zip"
        unzip -q "$dir/static.zip" -d "$dir"
    else
        curl -fsSL --retry 3 "$url/duckdb-static-libs-$platform-$arch.tar.gz" | tar xz -C "$dir"
    fi
    archive=$(find "$dir" -name "$library" -print -quit)
    [[ -f "$archive" ]]
    if [[ "$platform" == windows ]]; then archive=$(cygpath -m "$archive"); fi
    flags=(-DEXTENSION_STATIC_BUILD=ON -DBUILD_SHELL=OFF -DBUILD_UNITTESTS=OFF "-DPREBUILT_BINARY=$archive")
fi
if [[ "$platform" == windows ]]; then
    vcpkg_root=$(cygpath -m "${VCPKG_INSTALLATION_ROOT:?set VCPKG_INSTALLATION_ROOT to a vcpkg checkout}")
    triplet=x64-windows-static
    if [[ "$arch" == arm64 ]]; then triplet=arm64-windows-static; fi
    flags+=("-DCMAKE_TOOLCHAIN_FILE=$vcpkg_root/scripts/buildsystems/vcpkg.cmake"
            "-DVCPKG_MANIFEST_DIR=$(cygpath -m "$PWD")" "-DVCPKG_TARGET_TRIPLET=$triplet")
fi
cmake -G Ninja -S duckdb -B build/cli -DCMAKE_BUILD_TYPE=Release \
    -DDUCKDB_EXTENSION_CONFIGS="$PWD/extension_config.cmake" "${flags[@]}" \
    -DOVERRIDE_GIT_DESCRIBE="$tag" -DTENCENTCLOUD_RELEASE_VERSION="${TENCENTCLOUD_RELEASE_VERSION:-}"
cmake --build build/cli --parallel 2 --target tencentcloud_loadable_extension
