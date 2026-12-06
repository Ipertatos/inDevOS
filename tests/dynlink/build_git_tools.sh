#!/usr/bin/env bash
# Copy the host distro's unmodified glibc git, curl, openssl, make and getent
# (Debian/Ubuntu x86-64) plus every shared library they need (ldd closure,
# symlinks resolved to the soname) for the inDevOS install ISO.
#
#   tests/dynlink/build_git_tools.sh
#
# Output (not committed): tests/dynlink/build/git_tools/
#   bin/<name>          -> /usr/bin/<name>
#   lib/<soname>        -> /lib/x86_64-linux-gnu/<soname>
#   gitcore/<helper>    -> /usr/lib/git-core/<helper>
#   templates/          -> /usr/share/git-core/templates/
#   ssl/openssl.cnf     -> /usr/lib/ssl/openssl.cnf
# FAT32 has no hard or symbolic links, so the git-core helpers that are
# links to git on the host become small /bin/sh wrappers.  The CA bundle is
# installed by make_install_iso.sh (/etc/ssl/certs/ca-certificates.crt).
# The loader and libc.so.6 come from build_dynlink.sh (build/glibc/).
set -euo pipefail
cd "$(dirname "$0")/../.."
OUT=tests/dynlink/build/git_tools
TOOLS=${GIT_TOOLS_BINS:-"git curl openssl make getent"}
GC=/usr/lib/git-core
rm -rf "$OUT"; mkdir -p "$OUT/bin" "$OUT/lib" "$OUT/gitcore" "$OUT/ssl"
elfs=()
for a in $TOOLS; do
    p=$(type -P "$a" 2>/dev/null || true)
    case $p in /*) ;; *) echo "  skip $a (not a host binary)"; continue ;; esac
    file -L "$p" | grep -q 'ELF 64-bit.*dynamically linked' || { echo "  skip $a (not dynamic ELF)"; continue; }
    cp -L "$p" "$OUT/bin/$a"; elfs+=("$p")
done
[[ -f $OUT/bin/git ]] || { echo "build_git_tools: host git not found (apt install git)" >&2; exit 1; }
# Real helper binaries (HTTP transport); git-remote-https is a link to it.
for h in git-remote-http git-http-fetch; do
    [[ -f $GC/$h ]] && { cp -L "$GC/$h" "$OUT/gitcore/$h"; elfs+=("$GC/$h"); }
done
for p in "${elfs[@]}"; do ldd "$p" | awk '/=> \//{print $3}'; done | sort -u | while read -r l; do
    b=$(basename "$l")
    case $b in libc.so.6) continue ;; esac
    cp -L "$l" "$OUT/lib/$b"
done
printf '#!/bin/sh\nexec /usr/lib/git-core/git-remote-http "$@"\n' > "$OUT/gitcore/git-remote-https"
for c in upload-pack receive-pack upload-archive; do
    printf '#!/bin/sh\nexec /usr/bin/git %s "$@"\n' "$c" > "$OUT/gitcore/git-$c"
done
chmod +x "$OUT"/gitcore/*
if [[ -d /usr/share/git-core/templates ]]; then
    cp -rL /usr/share/git-core/templates "$OUT/templates"
else
    mkdir -p "$OUT/templates/info" "$OUT/templates/hooks"
    printf '# git ls-files --others --exclude-from=.git/info/exclude\n' > "$OUT/templates/info/exclude"
fi
[[ -f /usr/lib/ssl/openssl.cnf ]] && cp -L /usr/lib/ssl/openssl.cnf "$OUT/ssl/openssl.cnf"
echo "  git tools: $(ls "$OUT/bin" | tr '\n' ' ')"
echo "  git-core: $(ls "$OUT/gitcore" | tr '\n' ' ')"
echo "  libs ($(ls "$OUT/lib" | wc -l)): $(ls "$OUT/lib" | tr '\n' ' ')"
du -sh "$OUT" | awk '{print "  size " $1}'
