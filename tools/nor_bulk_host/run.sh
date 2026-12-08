#!/usr/bin/env bash
set -euo pipefail
idf="${1:?Pass the ESP-IDF source directory}"
project="$(cd "$(dirname "$0")/../.." && pwd)"
build="${2:-$project/build}"
out="$build/nor-bulk/host"
mkdir -p "$out"
common=(-g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
        -I"$project/tools/nor_bulk_host" -I"$project/main/storage"
        -I"$idf/components/fatfs/src" -I"$idf/components/fatfs/diskio"
        -I"$idf/components/wear_levelling/private_include" -I"$idf/components/wear_levelling")
gcc -std=c11 "${common[@]}" -c "$build/fatfs_nor_bulk.c" -o "$out/ff.o"
gcc -std=c11 "${common[@]}" -c "$idf/components/fatfs/src/ffunicode.c" -o "$out/unicode.o"
gcc -std=c11 "${common[@]}" -c "$idf/components/fatfs/port/linux/ffsystem.c" -o "$out/system.o"
g++ -std=c++17 "${common[@]}" "$project/tools/nor_bulk_host/test.cpp" \
    "$build/WL_Flash_bulk.cpp" "$idf/components/wear_levelling/crc32.cpp" \
    "$out/ff.o" "$out/unicode.o" "$out/system.o" -o "$out/test"
"$out/test"
