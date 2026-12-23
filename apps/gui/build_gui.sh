#!/usr/bin/env bash
# Build the /dev/wm desktop apps (static musl): imgview.
#   apps/gui/build_gui.sh  -> apps/gui/build/imgview.exe + sample pictures
# make_install_iso.sh installs them when present.
set -euo pipefail
cd "$(dirname "$0")/../.."
CC=${MUSL_GCC:-$(command -v musl-gcc || echo "$HOME/.local/musl/bin/musl-gcc")}
B=apps/gui/build
mkdir -p $B/pictures
# The kernel's 8x16 font is the only copy: extract the table.
{ echo '#include <stdint.h>'
  echo '#define FONT_BIT(b) (0x80 >> (b))'
  echo -n 'static '; sed -n '/^const uint8_t font_16x8\[128\]\[16\] = {/,/^};/p' src/utils.c; } > $B/font8x16.h
grep -q '^};' $B/font8x16.h || { echo "font table not found in src/utils.c" >&2; exit 1; }
"$CC" -static -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare \
    -Iuserlib/libwm -Ithird_party/stb -I$B apps/gui/imgview.c userlib/libwm/wm.c -lm -o $B/imgview.exe
strip $B/imgview.exe
python3 apps/gui/make_pictures.py $B/pictures
echo "built $B/imgview.exe ($(stat -c %s $B/imgview.exe) bytes)"
