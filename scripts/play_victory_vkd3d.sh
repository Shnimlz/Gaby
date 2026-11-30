#!/usr/bin/env bash
set -euo pipefail

VDIR="/home/shnimlz/Github/refs/VIctory-Belobug-AMD/target/x86_64-pc-windows-msvc/release"
VKD3D_SRC="/usr/share/steam/compatibilitytools.d/proton-cachyos-slr/files/lib/wine/vkd3d-proton/x86_64-windows"

if [[ ! -f "$VDIR/victory.exe" ]]; then
    echo "ERROR: $VDIR/victory.exe not found." >&2
    exit 1
fi

# Ensure vkd3d-proton DLLs are next to victory.exe
for dll in d3d12.dll d3d12core.dll; do
    if [[ ! -f "$VDIR/$dll" ]]; then
        cp -f "$VKD3D_SRC/$dll" "$VDIR/$dll"
    fi
done

mkdir -p /mnt/hdd1tb/victory-work/cache /mnt/hdd1tb/victory-work/data

# Always isolated from host network (unshare -r -n)
exec unshare -r -n env \
    WINEDEBUG=-all \
    WINEDLLOVERRIDES="d3d12,d3d12core=n" \
    VKD3D_CONFIG=no_upload_hvv \
    VICTORY_GAME_DIR='Z:\mnt\hdd1tb\GTA6.Xbox.v1.0.2.1-CYBERLEEK' \
    VICTORY_CACHE_DIR='Z:\mnt\hdd1tb\victory-work\cache' \
    VICTORY_DATA_DIR='Z:\mnt\hdd1tb\victory-work\data' \
    VICTORY_D3D12_DRED=off \
    wine "$VDIR/victory.exe" run \
    'Z:\mnt\hdd1tb\GTA6.Xbox.v1.0.2.1-CYBERLEEK\game_scarlett_master.exe' \
    --execute "$@"
