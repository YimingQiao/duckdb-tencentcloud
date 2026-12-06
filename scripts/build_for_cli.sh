#!/usr/bin/env bash
# Build against a matching source checkout and the official static archives on Linux and Windows.
set -euo pipefail
tag=${1:?provide the DuckDB release tag}
if [[ ! "$tag" =~ ^v([0-9]+)\.[0-9]+\.[0-9]+$ ]] || (( BASH_REMATCH[1] < 2 )); then
    echo "A DuckDB release tag of v2.0.0 or later is required" >&2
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
    case "$(uname -m)" in
        x86_64) arch=amd64 ;;
        aarch64) arch=arm64 ;;
        *) echo "Unsupported release architecture" >&2; exit 1 ;;
    esac
    dir=$(mktemp -d)
    trap 'rm -rf "$dir"' EXIT
    url="https://github.com/duckdb/duckdb/releases/download/$tag"
    curl -fsSL --retry 3 "$url/duckdb-static-libs-$platform-$arch.tar.gz" | tar xz -C "$dir"
    archive=$(find "$dir" -name "$library" -print -quit)
    [[ -f "$archive" ]]
    if [[ "$platform" == windows ]]; then archive=$(cygpath -m "$archive"); fi
    flags=(-DEXTENSION_STATIC_BUILD=ON -DBUILD_SHELL=OFF -DBUILD_UNITTESTS=OFF "-DPREBUILT_BINARY=$archive")
fi
if [[ "$platform" == windows ]]; then
    vcpkg_root=$(cygpath -m "${VCPKG_INSTALLATION_ROOT:?set VCPKG_INSTALLATION_ROOT to a vcpkg checkout}")
    flags+=("-DCMAKE_TOOLCHAIN_FILE=$vcpkg_root/scripts/buildsystems/vcpkg.cmake"
            "-DVCPKG_MANIFEST_DIR=$(cygpath -m "$PWD")" -DVCPKG_TARGET_TRIPLET=x64-windows-static)
fi
cmake -G Ninja -S duckdb -B build/cli -DCMAKE_BUILD_TYPE=Release \
    -DDUCKDB_EXTENSION_CONFIGS="$PWD/extension_config.cmake" "${flags[@]}" \
    -DOVERRIDE_GIT_DESCRIBE="$tag" -DTENCENTCLOUD_RELEASE_VERSION="${TENCENTCLOUD_RELEASE_VERSION:-}"
cmake --build build/cli --parallel 2 --target tencentcloud_loadable_extension
