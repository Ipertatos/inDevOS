#!/usr/bin/env bash
# Build os_install.iso: Limine-bootable hybrid ISO with a FAT32 root partition.
#
# The kernel mounts device 0 as FAT32 (see fat32_mount / find_first_fat32_partition_lba).
# This image reuses the os.iso Limine layout and appends a type-0x0C FAT32 partition
# the kernel will mount as /, packed the same way apps/build_apps.sh fills sata_disk.img
# (mtools, no sudo). Debug/test apps are not copied.
#
# One command from Windows (the machine that uses build_windows.ps1):
#     .\make_install_iso.ps1
# From WSL or Linux, in the repo root:
#     bash ./make_install_iso.sh
# Makefile:  make install-iso
set -euo pipefail
# FAT stores local time; the kernel reads the RTC as UTC and stamps new files
# in UTC, so write the rootfs entries in UTC too (else they look 2 h ahead
# to make).
export TZ=UTC

cd "$(dirname "$0")"

OUT="os_install.iso"
ROOTFS="iso_rootfs.img"
STAGING="iso_install"
# Live root size. 80 MiB left only ~4.6 MiB free; 160 MiB leaves ~85 MiB
# for files created on the live system (the ISO grows by the same 80 MiB).
ROOTFS_MB=160
# The glibc git/curl/openssl/make set (tests/dynlink/build_git_tools.sh, about
# 25 MiB) gets 32 MiB more so the free-space minimum below still holds.
[[ "${GIT_TOOLS:-1}" != 0 && -d tests/dynlink/build/git_tools/bin ]] && ROOTFS_MB=192

# Real userspace tools (apps/*.c). Not demos or tests
# (udp_test, tcp_test, sdl_user_demo, example_widgets_demo, ...).
UTILS=(
    ls sh cat clear cp date echo grep head help
    mkdir mv neofetch pwd rm stopwatch touch wc
)

die() { echo "make_install_iso: $*" >&2; exit 1; }

command -v mformat >/dev/null || die "mformat (mtools) is required to pack the FAT32 rootfs"
command -v mcopy >/dev/null || die "mcopy (mtools) is required"
command -v mmd >/dev/null || die "mmd (mtools) is required"
command -v xorriso >/dev/null || die "xorriso is required (same tool that builds os.iso)"

[[ -f kernel_final.bin ]] || die "kernel_final.bin not found. Build the kernel first (build_windows.ps1 or make kernel_final.bin)."
[[ -f limine.cfg ]] || die "limine.cfg not found"
for f in limine-bios.sys limine-bios-cd.bin limine-uefi-cd.bin BOOTX64.EFI; do
    [[ -f "limine/$f" ]] || die "missing limine/$f"
done
[[ -f doom/doom.exe ]] || die "doom/doom.exe not found"
[[ -f doom1.wad ]] || die "doom1.wad not found"

for u in "${UTILS[@]}"; do
    [[ -f "apps/${u}.exe" ]] || die "missing apps/${u}.exe (build userspace with apps/build_apps.sh)"
done

LIMINE_BIN=""
if [[ -x limine/limine ]]; then
    LIMINE_BIN="limine/limine"
elif [[ -f limine/limine.exe ]]; then
    LIMINE_BIN="limine/limine.exe"
else
    die "limine host tool not found (limine/limine or limine/limine.exe)"
fi

echo ">>> FAT32 rootfs (${ROOTFS_MB} MiB, label INDEVOS)"
rm -f "$ROOTFS"
dd if=/dev/zero of="$ROOTFS" bs=1M count="$ROOTFS_MB" status=none
# Superfloppy FAT32. The kernel reads the boot sector at the partition LBA,
# so this image is valid both raw and as an appended 0x0C partition.
mformat -i "$ROOTFS" -F -v INDEVOS ::

mmd -i "$ROOTFS" ::/bin
mmd -i "$ROOTFS" ::/install

echo ">>> installing userspace utils into /bin"
for u in "${UTILS[@]}"; do
    mcopy -o -i "$ROOTFS" "apps/${u}.exe" "::/bin/${u}.exe"
    echo "    /bin/${u}.exe"
done

# Linux-ABI test programs (static musl), built by tests/musl/build_musl_tests.sh.
# Optional: skipped when they have not been built.
MUSL_TESTS=(hello_musl musltest)
# fbdev smoke test (tests/fbdev/fbgrad.c), same install rule.
[[ -f tests/fbdev/build/fbgrad.exe ]] && mcopy -o -i "$ROOTFS" tests/fbdev/build/fbgrad.exe ::/bin/fbgrad.exe && echo "    /bin/fbgrad.exe (static musl, fbdev test)"
# evdev checker (tests/evdev/evdump.c), same install rule.
[[ -f tests/evdev/build/evdump.exe ]] && mcopy -o -i "$ROOTFS" tests/evdev/build/evdump.exe ::/bin/evdump.exe && echo "    /bin/evdump.exe (static musl, evdev test)"
# uinput fake drivers (tests/uinput/fakemouse.c, fakekbd.c), same install rule.
for t in fakemouse fakekbd faketablet; do
    [[ -f tests/uinput/build/${t}.exe ]] && mcopy -o -i "$ROOTFS" tests/uinput/build/${t}.exe ::/bin/${t}.exe && echo "    /bin/${t}.exe (static musl, uinput test)"
done
# /dev/wm demo client (tests/wm/wmdemo.c + userlib/libwm), built by tests/wm/build_wm.sh.
[[ -f tests/wm/build/wmdemo.exe ]] && mcopy -o -i "$ROOTFS" tests/wm/build/wmdemo.exe ::/bin/wmdemo.exe && echo "    /bin/wmdemo.exe (static musl, /dev/wm demo)"
# Desktop picture viewer + sample pictures (apps/gui), built by apps/gui/build_gui.sh.
if [[ -f apps/gui/build/imgview.exe ]]; then
    mcopy -o -i "$ROOTFS" apps/gui/build/imgview.exe ::/bin/imgview.exe
    mmd -D s -i "$ROOTFS" ::/home ::/home/user ::/home/user/Pictures ::/usr ::/usr/share ::/usr/share/pictures 2>/dev/null </dev/null || true
    for f in apps/gui/build/pictures/*; do
        [[ -f $f ]] && mcopy -o -i "$ROOTFS" "$f" ::/home/user/Pictures/ </dev/null && mcopy -o -i "$ROOTFS" "$f" ::/usr/share/pictures/ </dev/null
    done
    echo "    /bin/imgview.exe (static musl, /dev/wm picture viewer) + sample pictures"
fi
# A first C program for "tcc -o hello hello.c" on the welcome screen.
mmd -D s -i "$ROOTFS" ::/home ::/home/user 2>/dev/null </dev/null || true
mcopy -o -i "$ROOTFS" examples/hello.c ::/home/user/hello.c </dev/null
# AUTOSTART_DESKTOP=1: boot straight into the desktop (needs the kernel.c hook
# desktop_autostart_poll).  Off by default: the test gates type at the shell.
if [[ "${AUTOSTART_DESKTOP:-0}" == 1 ]]; then
    mmd -D s -i "$ROOTFS" ::/etc ::/etc/indevos 2>/dev/null </dev/null || true
    printf 'start the desktop at boot\n' | mcopy -o -i "$ROOTFS" - ::/etc/indevos/autostart-desktop
    echo "    /etc/indevos/autostart-desktop"
fi
# SDL2 (static, inDevOS /dev/wm video driver) demo and Chocolate Doom, built by tests/sdl2/build_sdl2.sh.
[[ -f tests/sdl2/build/sdl2demo.exe ]] && mcopy -o -i "$ROOTFS" tests/sdl2/build/sdl2demo.exe ::/bin/sdl2demo.exe && echo "    /bin/sdl2demo.exe (static musl, SDL2 demo/selftest)"
[[ -f tests/sdl2/build/chocolate-doom.exe ]] && mcopy -o -i "$ROOTFS" tests/sdl2/build/chocolate-doom.exe ::/bin/chocolate-doom.exe && echo "    /bin/chocolate-doom.exe (static musl, SDL2; -iwad /doom1.wad)"
# OS test suite (tests/ostest/ostest.c), built by tests/ostest/build_ostest.sh.
[[ -f tests/ostest/build/ostest.exe ]] && mcopy -o -i "$ROOTFS" tests/ostest/build/ostest.exe ::/bin/ostest.exe && echo "    /bin/ostest.exe (static musl, OS test suite)"
for t in "${MUSL_TESTS[@]}"; do
    if [[ -f "tests/musl/build/${t}.exe" ]]; then
        mcopy -o -i "$ROOTFS" "tests/musl/build/${t}.exe" "::/bin/${t}.exe"
        echo "    /bin/${t}.exe (static musl, Linux ABI)"
    fi
done

# Static BusyBox (musl). Prefer tests/busybox/build/busybox.exe.
if [[ -f tests/busybox/build/busybox.exe ]]; then
    mcopy -o -i "$ROOTFS" tests/busybox/build/busybox.exe ::/bin/busybox.exe
    echo "    /bin/busybox.exe (static musl BusyBox)"
fi

# Dynamic linking (PT_INTERP): musl's libc.so doubles as its dynamic loader,
# /lib/ld-musl-x86_64.so.1, so dynamically linked musl programs run.  Plus the
# dyn test programs ostest runs.  Built by tests/dynlink/build_dynlink.sh;
# optional, skipped when not built.
DYN=tests/dynlink/build
if [[ -f $DYN/ld-musl-x86_64.so.1 ]]; then
    mmd -D s -i "$ROOTFS" ::/lib 2>/dev/null </dev/null || true
    mcopy -o -i "$ROOTFS" "$DYN/ld-musl-x86_64.so.1" ::/lib/ld-musl-x86_64.so.1
    echo "    /lib/ld-musl-x86_64.so.1 (musl libc.so + dynamic loader)"
    [[ -f $DYN/libdltest.so ]] && mcopy -o -i "$ROOTFS" "$DYN/libdltest.so" ::/lib/libdltest.so && echo "    /lib/libdltest.so (dyn test library)"
    for t in hello_dyn hello_dyn_nopie dlopen_test needed_test; do
        [[ -f $DYN/$t.exe ]] && mcopy -o -i "$ROOTFS" "$DYN/$t.exe" "::/bin/$t.exe" && echo "    /bin/$t.exe (dynamic musl test)"
    done
fi
# Optional glibc runtime (host's ld-linux-x86-64.so.2 + libc.so.6, copied by
# build_dynlink.sh) and glibc test programs.
if [[ -f $DYN/glibc/ld-linux-x86-64.so.2 && -f $DYN/glibc/libc.so.6 ]]; then
    mmd -D s -i "$ROOTFS" ::/lib ::/lib64 ::/lib/x86_64-linux-gnu 2>/dev/null </dev/null || true
    mcopy -o -i "$ROOTFS" "$DYN/glibc/ld-linux-x86-64.so.2" ::/lib64/ld-linux-x86-64.so.2
    mcopy -o -i "$ROOTFS" "$DYN/glibc/libc.so.6" ::/lib/x86_64-linux-gnu/libc.so.6
    [[ -f $DYN/glibc/libdltest_glibc.so ]] && mcopy -o -i "$ROOTFS" "$DYN/glibc/libdltest_glibc.so" ::/lib/x86_64-linux-gnu/libdltest_glibc.so
    echo "    /lib64/ld-linux-x86-64.so.2 + /lib/x86_64-linux-gnu/libc.so.6 (glibc runtime)"
    for f in "$DYN"/glibc/*.exe; do
        [[ -f $f ]] && mcopy -o -i "$ROOTFS" "$f" "::/bin/$(basename "$f")" && echo "    /bin/$(basename "$f") (dynamic glibc test)"
    done
fi

# Unmodified Ubuntu/Debian glibc programs + their shared libraries
# (tests/dynlink/build_glibc_apps.sh) as /usr/bin/<name> and
# /lib/x86_64-linux-gnu/<soname>.  PATH stays /bin:/ so busybox applets keep
# winning: PATH is /bin:/usr/bin:/ (use /usr/bin/ls for the GNU version).  GLIBC_APPS=0 skips them.
GA=$DYN/glibc_apps
if [[ "${GLIBC_APPS:-1}" != 0 && -d $GA/bin && -f $DYN/glibc/libc.so.6 ]]; then
    mmd -D s -i "$ROOTFS" ::/usr ::/usr/bin ::/lib ::/lib/x86_64-linux-gnu 2>/dev/null </dev/null || true
    nga=0
    for f in "$GA"/lib/*; do [[ -f $f ]] && mcopy -o -i "$ROOTFS" "$f" "::/lib/x86_64-linux-gnu/$(basename "$f")" </dev/null && nga=$((nga + 1)); done
    for f in "$GA"/bin/*; do [[ -f $f ]] && mcopy -o -i "$ROOTFS" "$f" "::/usr/bin/$(basename "$f")" </dev/null && nga=$((nga + 1)); done
    echo "    /usr/bin + /lib/x86_64-linux-gnu: $nga glibc program/library files ($(du -sh "$GA" | cut -f1))"
fi
# Unmodified glibc git (+ git-core helpers and templates), curl, openssl,
# make and getent with their libraries (tests/dynlink/build_git_tools.sh):
# /usr/bin/<name>, /usr/lib/git-core, /usr/share/git-core/templates,
# /usr/lib/ssl/openssl.cnf.  GIT_TOOLS=0 skips them.
GT=$DYN/git_tools
if [[ "${GIT_TOOLS:-1}" != 0 && -d $GT/bin && -f $DYN/glibc/libc.so.6 ]]; then
    # No glibc "less" on the image: git log/diff print straight to the terminal.
    mmd -D s -i "$ROOTFS" ::/etc 2>/dev/null </dev/null || true
    printf '[core]\n\tpager = cat\n' | mcopy -o -i "$ROOTFS" - ::/etc/gitconfig
    mmd -D s -i "$ROOTFS" ::/usr ::/usr/bin ::/usr/lib ::/usr/lib/git-core ::/usr/lib/ssl ::/usr/share ::/usr/share/git-core ::/lib ::/lib/x86_64-linux-gnu 2>/dev/null </dev/null || true
    ngt=0
    for f in "$GT"/lib/*; do [[ -f $f ]] && mcopy -o -i "$ROOTFS" "$f" "::/lib/x86_64-linux-gnu/$(basename "$f")" </dev/null && ngt=$((ngt + 1)); done
    for f in "$GT"/bin/*; do [[ -f $f ]] && mcopy -o -i "$ROOTFS" "$f" "::/usr/bin/$(basename "$f")" </dev/null && ngt=$((ngt + 1)); done
    for f in "$GT"/gitcore/*; do [[ -f $f ]] && mcopy -o -i "$ROOTFS" "$f" "::/usr/lib/git-core/$(basename "$f")" </dev/null && ngt=$((ngt + 1)); done
    [[ -d $GT/templates ]] && mcopy -s -o -i "$ROOTFS" "$GT/templates" ::/usr/share/git-core/ </dev/null
    [[ -f $GT/ssl/openssl.cnf ]] && mcopy -o -i "$ROOTFS" "$GT/ssl/openssl.cnf" ::/usr/lib/ssl/openssl.cnf </dev/null
    [[ -f /etc/ssl/certs/ca-certificates.crt ]] && mcopy -o -i "$ROOTFS" /etc/ssl/certs/ca-certificates.crt ::/usr/lib/ssl/cert.pem </dev/null
    echo "    /usr/bin/git curl openssl make + /usr/lib/git-core: $ngt glibc files ($(du -sh "$GT" | cut -f1))"
fi
# Minimal user/group databases for glibc's NSS (id, ls -l, whoami); kept if present.
ETCTMP=$(mktemp -d)
printf 'root:x:0:0:root:/root:/bin/sh\nuser:x:1000:1000:user:/home/user:/bin/sh\nnobody:x:65534:65534:nobody:/nonexistent:/bin/false\n' > "$ETCTMP/passwd"
printf 'root:x:0:\nuser:x:1000:\nnogroup:x:65534:\n' > "$ETCTMP/group"
printf 'passwd: files\ngroup: files\nshadow: files\nhosts: files dns\nnetworks: files\nprotocols: files\nservices: files\n' > "$ETCTMP/nsswitch.conf"
mmd -D s -i "$ROOTFS" ::/etc 2>/dev/null </dev/null || true
for f in passwd group nsswitch.conf; do
    mdir -i "$ROOTFS" "::/etc/$f" >/dev/null 2>&1 </dev/null || { mcopy -i "$ROOTFS" "$ETCTMP/$f" "::/etc/$f" </dev/null && echo "    /etc/$f"; }
done
rm -rf "$ETCTMP"

# Networking config + CA bundle (HTTPS cert validation) + optional static curl.
NETTMP=$(mktemp -d)
printf "nameserver 10.0.2.3\n" > "$NETTMP/resolv.conf"
printf "127.0.0.1 localhost\n" > "$NETTMP/hosts"
mmd -D s -i "$ROOTFS" ::/etc ::/etc/ssl ::/etc/ssl/certs 2>/dev/null || true
mcopy -o -i "$ROOTFS" "$NETTMP/resolv.conf" ::/etc/resolv.conf
mcopy -o -i "$ROOTFS" "$NETTMP/hosts" ::/etc/hosts
# Desktop file associations (src/launch.c has the same built-in default).
mmd -D s -i "$ROOTFS" ::/etc/indevos 2>/dev/null || true
mcopy -o -i "$ROOTFS" config/open-with ::/etc/indevos/open-with
if [[ -f /etc/ssl/certs/ca-certificates.crt ]]; then
    mcopy -o -i "$ROOTFS" /etc/ssl/certs/ca-certificates.crt ::/etc/ssl/certs/ca-certificates.crt
    echo "    /etc/ssl/certs/ca-certificates.crt (CA bundle)"
fi
# Static musl curl (e.g. stunnel/static-curl curl-linux-x86_64-musl) at tests/curl/curl
if [[ -f tests/curl/curl ]]; then
    mcopy -o -i "$ROOTFS" tests/curl/curl ::/bin/curl.exe
    echo "    /bin/curl.exe (static musl curl, HTTPS)"
fi
# OpenSSL-based programs (Links) look for the CA bundle at /etc/ssl/cert.pem.
if [[ -f /etc/ssl/certs/ca-certificates.crt ]]; then
    mcopy -o -i "$ROOTFS" /etc/ssl/certs/ca-certificates.crt ::/etc/ssl/cert.pem
    echo "    /etc/ssl/cert.pem (CA bundle for OpenSSL/Links)"
fi
# Links 2.29 text browser (static musl + OpenSSL 3) at tests/links/links,
# plus a start page and a desktop shortcut.  $HOME/.links is pre-created.
if [[ -f tests/links/links ]]; then
    mcopy -o -i "$ROOTFS" tests/links/links ::/bin/links
    echo "    /bin/links (static musl Links 2.29, HTTP/HTTPS)"
    mmd -D s -i "$ROOTFS" ::/home ::/home/user ::/home/user/.links ::/home/user/Desktop ::/etc/links 2>/dev/null || true
    [[ -f tests/links/start.html ]] && mcopy -o -i "$ROOTFS" tests/links/start.html ::/etc/links/start.html
    [[ -f tests/links/Links.desktop ]] && mcopy -o -i "$ROOTFS" tests/links/Links.desktop ::/home/user/Desktop/Links.desktop
fi
rm -rf "$NETTMP"

# Static TinyCC + musl sysroot (headers, crt, libc.a) for on-OS C compile.
TCC_STAGE=""
if [[ -f tests/tcc/stage.path ]]; then
    TCC_STAGE=$(cat tests/tcc/stage.path)
elif [[ -L tests/tcc/stage ]]; then
    TCC_STAGE=$(readlink -f tests/tcc/stage)
elif [[ -x tests/tcc/stage/bin/tcc.exe ]]; then
    TCC_STAGE=tests/tcc/stage
fi
# TinyCC is configured with sysincludepaths /usr/include:/usr/lib/tcc/include,
# libpaths /usr/lib:/usr/lib/tcc and crtprefix /usr/lib (tests/tcc/build_tcc.sh),
# so the installed tree needs exactly these. Refuse a half-populated stage.
TCC_RUNTIME=(
    usr/include/stdio.h usr/include/stdlib.h usr/include/string.h
    usr/include/inttypes.h usr/include/stdio_ext.h usr/include/sys/types.h
    usr/include/bits/alltypes.h usr/lib/tcc/include/stddef.h
    usr/lib/tcc/include/stdarg.h usr/lib/tcc/libtcc1.a
    usr/lib/crt1.o usr/lib/crti.o usr/lib/crtn.o usr/lib/libc.a
)
if [[ -n "$TCC_STAGE" && -x "$TCC_STAGE/bin/tcc.exe" ]]; then
    for f in "${TCC_RUNTIME[@]}"; do
        [[ -f "$TCC_STAGE/$f" ]] || die "TCC stage $TCC_STAGE lacks $f (rerun tests/tcc/build_tcc.sh)"
    done
    mmd -D s -i "$ROOTFS" ::/usr 2>/dev/null </dev/null || true
    mmd -D s -i "$ROOTFS" ::/usr/lib 2>/dev/null </dev/null || true
    mmd -D s -i "$ROOTFS" ::/usr/lib/tcc 2>/dev/null </dev/null || true
    mmd -D s -i "$ROOTFS" ::/usr/include 2>/dev/null </dev/null || true
    mmd -i "$ROOTFS" ::/tmp 2>/dev/null </dev/null || true
    mmd -D s -i "$ROOTFS" ::/home 2>/dev/null </dev/null || true
    mmd -D s -i "$ROOTFS" ::/home/user 2>/dev/null </dev/null || true
    mcopy -o -i "$ROOTFS" "$TCC_STAGE/bin/tcc.exe" ::/bin/tcc.exe
    # cc/gcc/c99 for ./configure && make: copies of tcc (FAT has no symlinks;
    # tcc ignores argv[0]).  `cc` resolves to /bin/cc.exe like every program.
    for cc_name in cc gcc c99; do
        mcopy -o -i "$ROOTFS" "$TCC_STAGE/bin/tcc.exe" ::/bin/$cc_name.exe
    done
    echo "    /bin/{cc,gcc,c99}.exe (= tcc.exe)"
    mcopy -o -s -i "$ROOTFS" "$TCC_STAGE/usr" ::/
    # Compiler test programs (a.c, work.c, mk/ ...): wanted by
    # tests/tcc/verify_tcc.sh, clutter in a user's home.  TCC_TEST_FILES=1 ships them.
    if [[ "${TCC_TEST_FILES:-0}" == 1 ]] && ls "$TCC_STAGE"/home/user/*.c >/dev/null 2>&1; then
        mcopy -o -i "$ROOTFS" "$TCC_STAGE"/home/user/*.c ::/home/user/
    fi
    # Self-hosting extras: static musl GNU make and a tiny make demo.
    # tests/make/build_make.sh output wins over the copy in the TCC stage.
    if [[ -f tests/make/build/bin/make ]]; then
        mcopy -o -i "$ROOTFS" tests/make/build/bin/make ::/bin/make.exe
        echo "    /bin/make.exe (static musl GNU make, tests/make/build_make.sh)"
    elif [[ -f "$TCC_STAGE/bin/make.exe" ]]; then
        mcopy -o -i "$ROOTFS" "$TCC_STAGE/bin/make.exe" ::/bin/make.exe
        echo "    /bin/make.exe (static musl GNU make)"
    fi
    if [[ "${TCC_TEST_FILES:-0}" == 1 && -d "$TCC_STAGE/home/user/mk" ]]; then
        mcopy -o -s -i "$ROOTFS" "$TCC_STAGE/home/user/mk" ::/home/user/
    fi
    # TinyCC's own source (tests/tcc/build_tcc_src.sh) so tcc can rebuild
    # itself on inDevOS: cd /usr/src/tcc && tcc -DONE_SOURCE=1 -o /tmp/tcc2 tcc.c
    if [[ -f tests/tcc/src/tcc.c ]]; then
        mmd -D s -i "$ROOTFS" ::/usr/src 2>/dev/null </dev/null || true
        mmd -D s -i "$ROOTFS" ::/usr/src/tcc 2>/dev/null </dev/null || true
        mcopy -o -i "$ROOTFS" tests/tcc/src/* ::/usr/src/tcc/
        mdir -i "$ROOTFS" ::/usr/src/tcc/tccdefs_.h >/dev/null 2>&1 || die "rootfs is missing /usr/src/tcc/tccdefs_.h after copying the TinyCC source"
        echo "    /usr/src/tcc (TinyCC source, $(ls tests/tcc/src | wc -l) files, tcc.selfhost)"
    fi
    echo "    /bin/tcc.exe + /usr/{include,lib} from $TCC_STAGE ($(find "$TCC_STAGE/usr" -type f | wc -l) files)"
    # mtools writes long names (stdio_ext.h, bits/alltypes.h, ...) as VFAT LFN
    # entries; check a few made it with their real names.
    for f in usr/include/stdio_ext.h usr/include/bits/alltypes.h usr/lib/tcc/libtcc1.a usr/lib/crt1.o; do
        mdir -i "$ROOTFS" "::/$f" >/dev/null 2>&1 || die "rootfs is missing /$f after copying the TCC stage"
    done
else
    echo "    WARNING: no TinyCC stage (tests/tcc/stage.path or tests/tcc/stage); /bin/tcc.exe and its headers are NOT in the image"
fi


# NetSurf 3.11 graphical browser (static musl, framebuffer frontend drawing
# through /dev/wm) at tests/netsurf/: /bin/netsurf, resources in
# /usr/share/netsurf, Choices + start page in /etc/netsurf (the binary also
# searches /cdrom/... for the live CD), desktop shortcut NetSurf.desktop.
if [[ -f tests/netsurf/netsurf ]]; then
    mcopy -o -i "$ROOTFS" tests/netsurf/netsurf ::/bin/netsurf
    mmd -D s -i "$ROOTFS" ::/usr ::/usr/share ::/usr/share/netsurf ::/etc/netsurf ::/home ::/home/user ::/home/user/Desktop 2>/dev/null </dev/null || true
    for f in tests/netsurf/res/*; do mcopy -o -s -i "$ROOTFS" "$f" ::/usr/share/netsurf/; done
    mcopy -o -i "$ROOTFS" tests/netsurf/Choices ::/etc/netsurf/Choices
    mcopy -o -i "$ROOTFS" tests/netsurf/start.html ::/etc/netsurf/start.html
    mcopy -o -i "$ROOTFS" tests/netsurf/NetSurf.desktop ::/home/user/Desktop/NetSurf.desktop
    for f in usr/share/netsurf/en/Messages usr/share/netsurf/default.css usr/share/netsurf/pointers etc/netsurf/Choices; do
        mdir -i "$ROOTFS" "::/$f" >/dev/null 2>&1 || die "rootfs is missing /$f after copying NetSurf"
    done
    echo "    /bin/netsurf (static musl NetSurf 3.11, /dev/wm) + /usr/share/netsurf + /etc/netsurf"
else
    echo "    (tests/netsurf/netsurf not built, skipping NetSurf; see tests/netsurf/build/README.md)"
fi
# /bin/dhcp: brings networking up from ash (kernel syscall 1000 -> Zeus dhcp/ddhcp)
if [[ -f tests/netsurf/dhcp ]]; then
    mcopy -o -i "$ROOTFS" tests/netsurf/dhcp ::/bin/dhcp
    echo "    /bin/dhcp"
else
    echo "    (tests/netsurf/dhcp not built, skipping /bin/dhcp; see tests/netsurf/build/README.md)"
fi

# GNU binutils 2.43.1 (static musl): as, ld, ar, ranlib, nm, objdump, objcopy,
# readelf, size, strings, strip.  Built by tests/binutils/build_binutils.sh into
# tests/binutils/build/bin.  ld's default search path includes /usr/lib, where
# the TinyCC stage puts musl's crt1.o/crti.o/crtn.o and libc.a.
BINUTILS=(as ld ar ranlib nm objdump objcopy readelf size strings strip)
if [[ -x tests/binutils/build/bin/ld ]]; then
    for t in "${BINUTILS[@]}"; do
        [[ -f tests/binutils/build/bin/$t ]] || die "tests/binutils/build/bin/$t missing (rerun tests/binutils/build_binutils.sh)"
        mcopy -o -i "$ROOTFS" "tests/binutils/build/bin/$t" "::/bin/$t"
    done
    echo "    /bin/{${BINUTILS[*]}} (static musl GNU binutils)"
else
    echo "    (tests/binutils/build/bin not built, skipping binutils; see tests/binutils/build_binutils.sh)"
fi

echo ">>> installing Doom (one binary, one WAD)"
mcopy -o -i "$ROOTFS" doom/doom.exe ::/bin/doom.exe
mcopy -o -i "$ROOTFS" doom1.wad ::/doom1.wad

echo ">>> installing Limine payload for the in-OS installer (/install)"
mcopy -o -i "$ROOTFS" kernel_final.bin ::/install/boot.bin
mcopy -o -i "$ROOTFS" limine.cfg ::/install/limine.cfg
mcopy -o -i "$ROOTFS" limine/limine-bios.sys ::/install/limine-bios.sys
# UEFI loader: the installer copies it to /EFI/BOOT/BOOTX64.EFI on the target.
mcopy -o -i "$ROOTFS" limine/BOOTX64.EFI ::/install/BOOTX64.EFI

readme="$(mktemp)"
cat > "$readme" << 'ENDREADME'
inDevOS install root
====================
FAT32 volume the kernel mounts as /.
Programs: /bin/<name>.exe   (ls, sh, cat, and the other shell tools)
Linux:    /bin/hello_musl.exe, /bin/musltest.exe, /bin/busybox.exe, /bin/tcc.exe
Toolchain: /bin/tcc.exe (also cc, gcc, c99), /bin/make.exe, binutils /bin/as, /bin/ld, /bin/ar, ... (musl in /usr/lib)
Doom:     /bin/doom.exe
WAD:      /doom1.wad
Installer payload: /install/ (kernel, limine.cfg, limine-bios.sys, BOOTX64.EFI).
The in-OS install command copies this whole root, then places the
kernel and Limine under /boot so the target disk boots on its own.
ENDREADME
mcopy -o -i "$ROOTFS" "$readme" ::/README.txt

# Persistent boot log: two preallocated 1 MiB files in the root. The kernel
# overwrites their clusters in place while booting (no FAT/dir updates), so
# after a hard power-off /BOOTLOG.TXT shows how far the boot got and
# /BOOTLOG.OLD holds the boot before it.
blog="$(mktemp)"
python3 - "$blog" << 'ENDBLOG'
import sys
hdr = b"inDevOS boot log - no boot recorded yet\n"
open(sys.argv[1], "wb").write(hdr + b" " * (1024 * 1024 - len(hdr) - 1) + b"\n")
ENDBLOG
mcopy -o -i "$ROOTFS" "$blog" ::/BOOTLOG.TXT
mcopy -o -i "$ROOTFS" "$blog" ::/BOOTLOG.OLD
rm -f "$blog"
rm -f "$readme"

# Size check: the live system writes to this FAT32 root, keep room free.
ROOT_FREE=$(mdir -i "$ROOTFS" :: </dev/null 2>/dev/null | grep 'bytes free' | sed 's/bytes free//; s/[^0-9]//g')
MIN_FREE_MB=${MIN_FREE_MB:-48}
echo "    rootfs free: $((${ROOT_FREE:-0} / 1048576)) MiB (minimum ${MIN_FREE_MB} MiB)"
[[ -n $ROOT_FREE && $ROOT_FREE -ge $((MIN_FREE_MB * 1048576)) ]] || die "rootfs has less than ${MIN_FREE_MB} MiB free (${ROOT_FREE:-?} bytes): raise the live root size or set GLIBC_APPS=0"
echo ">>> staging Limine ISO tree (same layout as os.iso)"
rm -rf "$STAGING"
mkdir -p "$STAGING/boot/limine" "$STAGING/EFI/BOOT"
cp kernel_final.bin "$STAGING/boot/boot.bin"
cp limine.cfg \
   limine/limine-bios.sys \
   limine/limine-bios-cd.bin \
   limine/limine-uefi-cd.bin \
   "$STAGING/boot/limine/"
cp limine/BOOTX64.EFI "$STAGING/EFI/BOOT/"
if [[ -f limine/BOOTIA32.EFI ]]; then
    cp limine/BOOTIA32.EFI "$STAGING/EFI/BOOT/"
fi

echo ">>> xorriso (Limine El Torito + appended FAT32 partition)"
rm -f "$OUT"
xorriso -as mkisofs \
    -b boot/limine/limine-bios-cd.bin \
    -no-emul-boot -boot-load-size 4 -boot-info-table \
    --efi-boot boot/limine/limine-uefi-cd.bin \
    -efi-boot-part --efi-boot-image --protective-msdos-label \
    -append_partition 2 0x0c "$ROOTFS" \
    "$STAGING" -o "$OUT"

echo ">>> limine bios-install"
"$LIMINE_BIN" bios-install "$OUT"

rm -rf "$STAGING"

python3 - << 'ENDCHECK'
import struct, sys
path = "os_install.iso"
data = open(path, "rb").read(512)
if data[510:512] != b"\x55\xaa":
    sys.exit("MBR signature missing on os_install.iso")
found = False
for i in range(4):
    e = data[446 + i * 16:446 + (i + 1) * 16]
    typ = e[4]
    lba, nsec = struct.unpack_from("<II", e, 8)
    print(f"    MBR part {i}: type=0x{typ:02x} lba={lba} sectors={nsec}")
    if typ in (0x0B, 0x0C) and lba and nsec:
        found = True
if not found:
    sys.exit("no FAT32 (0x0B/0x0C) partition in the ISO MBR; the kernel would not mount this rootfs")
ENDCHECK

bytes=$(stat -c %s "$OUT" 2>/dev/null || wc -c < "$OUT")
echo ">>> $OUT ($bytes bytes)"
echo ">>> rootfs listing:"
mdir -i "$ROOTFS" -/ :: | sed 's/^/    /'
