#!/usr/bin/env bash
# Installs the exact CLANG64 package versions listed in msys2-packages.txt.
set -euo pipefail
export PATH="/usr/bin:$PATH"
urls=()
while read -r name version _; do
    [[ $name == mingw-w64-clang-x86_64-* ]] &&
        urls+=("https://repo.msys2.org/mingw/clang64/$name-${version%$'\r'}-any.pkg.tar.zst")
done < "$(dirname -- "$0")/msys2-packages.txt"
pacman -U --noconfirm --needed "${urls[@]}"
