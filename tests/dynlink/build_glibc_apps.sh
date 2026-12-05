#!/usr/bin/env bash
# Copy unmodified glibc programs from the host distro (Debian/Ubuntu x86-64)
# plus every shared library they need (ldd closure, symlinks resolved to the
# soname) for inDevOS's glibc compatibility tests.
#
#   tests/dynlink/build_glibc_apps.sh
#
# Output (not committed): tests/dynlink/build/glibc_apps/
#   bin/<name>    -> /usr/bin/<name>        (ostest dyn.glibc_apps)
#   lib/<soname>  -> /lib/x86_64-linux-gnu/<soname>
# The loader and libc.so.6 come from build_dynlink.sh (build/glibc/).
set -euo pipefail
cd "$(dirname "$0")/../.."
OUT=tests/dynlink/build/glibc_apps
APPS=${GLIBC_APPS:-"ls cat echo true false head tail wc sort uniq tr cut grep sed find bash uname date env stat readlink mkdir rm cp mv md5sum basename dirname id printf seq expr touch ln du df sleep tee xargs"}
rm -rf "$OUT"; mkdir -p "$OUT/bin" "$OUT/lib"
for a in $APPS; do
    p=$(type -P "$a" 2>/dev/null || true)
    case $p in /*) ;; *) echo "  skip $a (not a host binary)"; continue ;; esac
    file -L "$p" | grep -q 'ELF 64-bit.*dynamically linked' || { echo "  skip $a (not dynamic ELF)"; continue; }
    cp -L "$p" "$OUT/bin/$a"
    ldd "$p" | awk '/=> \//{print $3}' | while read -r l; do
        b=$(basename "$l")
        case $b in libc.so.6) continue ;; esac
        [[ -f $OUT/lib/$b ]] || cp -L "$l" "$OUT/lib/$b"
    done
done
echo "  glibc apps: $(ls "$OUT/bin" | wc -w) programs, libs: $(ls "$OUT/lib" | tr '\n' ' ')"
du -sh "$OUT" | awk '{print "  size " $1}'
