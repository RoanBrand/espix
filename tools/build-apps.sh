#!/usr/bin/env bash
#
# Build every project under apps/ and stage the result into fsroot/bin/, so the
# rootfs image `make flash-fs` writes actually contains the apps.
#
# An app is a POSIX program: a plain CMake project built with tools/espix-cc
# (cmake/espix-uapp.cmake), into apps/<name>/build-<target>/. One that is an IDF
# project instead (neopixel, on IDF's drivers) is built by idf.py, and one with a
# build.sh of its own (htop, over autotools) by that, given the target and where
# to stage. The firmware build calls this script so a fresh clone ends up with a
# populated /bin.
#
#   ./tools/build-apps.sh              # all apps
#   ./tools/build-apps.sh hello        # just one
#
# An app with a `manual` file is left out of "all": it is built only when named,
# into apps/<name>/build-<target>/<name>.staged, and never staged into the rootfs.
#
# An app whose build makes more programs than the one of its own name (tailscale, with
# its daemon) has them in a `programs` file, one per line; they are staged beside it.
#
# Skip it entirely with `idf.py -DESPIX_BUILD_APPS=OFF build`, which is worth
# doing when iterating on the firmware alone: even an up-to-date app costs a few
# seconds of idf.py startup, and the Arduino one pulls a large dependency the
# first time.
#
# An app that needs data it does not ship declares it in `apps/<name>/appdata.conf`,
# and this stages it beside the binary's etc/ -- not into /bin, because it is
# configuration the launcher reads rather than a program. It lives with the app
# so that a release, which stages apps/ into a clean directory and never the
# developer's fsroot, cannot ship a binary without the manifest that explains
# its data.
#

set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
apps_dir="$root/apps"
# Normally the dev tree. A release sets ESPIX_APPS_STAGE to a clean directory so
# that only apps/ -- never whatever else is in the local fsroot -- is packaged.
stage_dir="${ESPIX_APPS_STAGE:-$root/fsroot/bin}"
# One compiler per CPU: a bare `make -j` starts one per source file, which runs out of RAM.
jobs="${ESPIX_BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"

# tools/idf.sh finds the SDK, puts the toolchain on PATH and sets the variables
# idf.py needs, so nothing has to be sourced first. It used to be duplicated
# here, badly: this script only knew how to use an environment somebody had
# already activated, and said so with an error rather than doing anything about
# it.
idf=("$root/tools/idf.sh")

# The target comes from the environment when the firmware build calls this
# (tools/idf.sh exports IDF_TARGET), and from .espix/active when run by hand.
target="${IDF_TARGET:-${ESPIX_TARGET:-}}"
if [ -z "$target" ]; then
    target=$(head -n1 "$root/.espix/active" 2>/dev/null || true)
fi
target="${target:-esp32s3}"

mkdir -p "$stage_dir"

# Where the manifests go: the etc/ beside this stage root, so one rule covers
# the development fsroot/bin and a release's clean factory root alike.
manifest_dir="$(dirname "$stage_dir")/etc/apps"

# An app's desktop entry (apps/<name>/<name>.desktop) goes to usr/share/applications beside
# this stage root, where the start menu reads it, and to the user's Desktop as well when the app
# has a `desktop-icon` file. Copied every time, as the manifest is. A daemon's unit
# (apps/<name>/*.service) goes to etc/systemd/system, for `systemctl enable` to start.
entry_dir="$(dirname "$stage_dir")/usr/share/applications"
icon_dir="$(dirname "$stage_dir")/home/esp/Desktop"
unit_dir="$(dirname "$stage_dir")/etc/systemd/system"
stage_entry() {
    rm -f "$entry_dir/$name.desktop" "$icon_dir/$name.desktop"
    local unit
    for unit in "$app"/*.service; do
        [ -f "$unit" ] || continue
        rm -f "$unit_dir/${unit##*/}"
        [ -f "$app/manual" ] && continue
        mkdir -p "$unit_dir"
        cp "$unit" "$unit_dir/"
    done
    [ -f "$app/$name.desktop" ] || return 0
    mkdir -p "$entry_dir"
    cp "$app/$name.desktop" "$entry_dir/"
    if [ -f "$app/desktop-icon" ]; then
        mkdir -p "$icon_dir"
        cp "$app/$name.desktop" "$icon_dir/"
    fi
}

# Idempotent, and deliberately not part of the "is it newer" decision below: a
# manifest edited without touching a source line is a cheap copy here, and a
# rootfs whose etc/apps was deleted still gets one back.
stage_manifest() {
    if [ -f "$app/appdata.conf" ]; then
        mkdir -p "$manifest_dir"
        cp "$app/appdata.conf" "$manifest_dir/$name.conf"
    else
        rm -f "$manifest_dir/$name.conf"
    fi
}

# An IDF project (neopixel): idf.py, against the kernel's ABI constants.
build_idf_app() {
    local elf="$app/build/$name.app.elf"
    # Per-app build environment, for anything that cannot be expressed in
    # sdkconfig.defaults -- see apps/neopixel/build.env.
    if [ -f "$app/build.env" ]; then
        # shellcheck disable=SC1090
        set -a; . "$app/build.env"; set +a
    fi
    # The app must be configured with the kernel's ABI constants, not its own
    # project defaults; see tools/app-abi.defaults.
    local fw_hz
    fw_hz=$(grep -m1 '^CONFIG_FREERTOS_HZ=' "$root/sdkconfig.defaults" 2>/dev/null | cut -d= -f2)
    (
        cd "$app"
        # Applied after the app's own defaults, so the kernel's constants win.
        export ESPIX_APP_DEFAULTS="$app/sdkconfig.defaults;$root/tools/app-abi.defaults"
        # Another target's build dir and sdkconfig load on neither: start from nothing.
        if [ "$force" = 1 ]; then
            rm -rf build sdkconfig
        fi
        # `idf.py elf` needs the Makefiles generator, which set-target creates.
        local have="" app_hz="" app_libc=""
        if [ -f "sdkconfig" ]; then
            have=$(grep '^CONFIG_IDF_TARGET=' sdkconfig 2>/dev/null | head -1 | cut -d'"' -f2)
            app_hz=$(grep -m1 '^CONFIG_FREERTOS_HZ=' sdkconfig 2>/dev/null | cut -d= -f2)
            app_libc=$(grep -c '^CONFIG_LIBC_PICOLIBC=y' sdkconfig 2>/dev/null || true)
        fi
        if [ "$have" != "$target" ] || [ "$app_libc" != 1 ] \
           || { [ -n "$fw_hz" ] && [ "$app_hz" != "$fw_hz" ]; }; then
            rm -rf build sdkconfig
            "${idf[@]}" -G 'Unix Makefiles' set-target "$target" > build.log 2>&1 \
                || { echo "build-apps: $name: set-target failed; see $app/build.log" >&2; exit 1; }
        fi
        rm -f "$elf"
        "${idf[@]}" elf >> build.log 2>&1 \
            || { echo "build-apps: $name: build failed; see $app/build.log" >&2; exit 1; }
    )
    [ -f "$elf" ] || { echo "build-apps: $name: expected $elf, which the build did not produce" >&2; exit 1; }
    cp "$elf" "$staged"
}

# Every program of $app, its own first.
programs_of() {
    echo "$name"
    [ ! -f "$app/programs" ] || cat "$app/programs"
}

# Where a program of $app goes: beside $staged, and named as it is.
staged_as() {
    echo "${staged%/*}/$1${staged##*/"$name"}"
}

# Staged ELFs are not target-neutral: an S31 image cannot load an S3 binary.
# Each app's stamp names the target that staged *it*, checked per app below.

# Named apps, or everything that looks like a project.
if [ $# -gt 0 ]; then
    names=("$@")
else
    names=()
    for d in "$apps_dir"/*/; do
        # An app marked `manual` is built only when named, and never staged into the rootfs.
        [ -f "${d}manual" ] && continue
        { [ -f "${d}CMakeLists.txt" ] || [ -x "${d}build.sh" ]; } && names+=("$(basename "$d")")
    done
fi

for name in "${names[@]}"; do
    app="$apps_dir/$name"
    if [ ! -f "$app/CMakeLists.txt" ] && [ ! -x "$app/build.sh" ]; then
        echo "build-apps: $name: not an app project" >&2
        exit 1
    fi

    # An app may name the targets it supports, one per line; neopixel needs an
    # Arduino variant the S31 does not have, so it is S3-only. Skipping it, and
    # clearing a binary staged for another target, keeps an image from carrying
    # an app the board cannot load.
    if [ -f "$app/targets" ] && ! grep -qx "$target" "$app/targets"; then
        for p in $(programs_of); do
            rm -f "$stage_dir/$p" "$stage_dir/.espix-target-$p"
        done
        stage_manifest
        stage_entry
        echo "build-apps: $name: not for $target (apps/$name/targets)"
        continue
    fi

    staged="$stage_dir/$name"
    stamp="$stage_dir/.espix-target-$name"
    if [ -f "$app/manual" ]; then
        mkdir -p "$app/build-$target"
        staged="$app/build-$target/$name.staged"
        stamp="$app/build-$target/.espix-target"
    fi
    idf_app=0
    [ -f "$app/CMakeLists.txt" ] && grep -q 'project.cmake' "$app/CMakeLists.txt" && idf_app=1

    # The target that staged *this* app. One shared stamp used to let an app
    # built for a new target mark every foreign binary current.
    force=1
    [ -f "$stamp" ] && [ "$(head -n1 "$stamp" 2>/dev/null || true)" = "$target" ] && force=0
    for p in $(programs_of); do
        [ -f "$(staged_as "$p")" ] || force=1
    done

    # Skip when the staged binary is newer than every source that feeds it: the
    # app's own, and the runtime it links (libespix, its libc). -newer is portable
    # in a way that `find -newermt` and stat(1) are not.
    if [ "$force" = 0 ] && [ -f "$staged" ]; then
        newer=$(find "$app" -type f -not -path "$app/build/*" -not -path "$app/build-*" -not -name "*.log" \
                    -not -path "*/managed_components/*" -not -path "*/third_party/*" \
                    -newer "$staged" -print -quit 2>/dev/null || true)
        if [ -z "$newer" ]; then
            newer=$(find "$root/user/libespix" "$root/user/include" "$root/user/crt0.S" "$root/user/crt1.c" "$root/user/uapp.ld" \
                        "$root/components/espix_proc/include/espix_syscall.h" "$root/tools/espix-cc" \
                        "$root/cmake/espix-uapp.cmake" "$root/cmake/espix-app.cmake" \
                        "$root/cmake/espix-lvgl.cmake" "$root/user/lvgl" \
                        "$root/build-libc-$target/split/libc.so" "$root/build-libc-$target/split/abi-note.o" \
                        -type f -newer "$staged" -print -quit 2>/dev/null || true)
        fi
        if [ -z "$newer" ]; then
            stage_manifest
            stage_entry
            echo "build-apps: $name is up to date"
            continue
        fi
    fi

    echo "build-apps: building $name"
    # No build system sees the compiler's own headers: a new espix-cc or libc means compiling everything again.
    bu="$app/build-$target"
    built="$bu/.espix-built"
    if [ "$idf_app" = 0 ] && [ -d "$bu" ] && { [ ! -f "$built" ] ||
           [ -n "$(find "$root/tools/espix-cc" "$root/cmake/espix-uapp.cmake" \
                "$root/build-libc-$target/include/picolibc.h" -newer "$built" -print -quit 2>/dev/null)" ]; }; then
        rm -rf "$bu"
    fi
    if [ -x "$app/build.sh" ]; then
        mkdir -p "$bu"
        "$app/build.sh" "$target" "$staged" > "$app/build.log" 2>&1 \
            || { echo "build-apps: $name: build failed; see $app/build.log" >&2; exit 1; }
        touch "$built"
    elif [ "$idf_app" = 0 ]; then
        for p in $(programs_of); do
            rm -f "$bu/$p"      # relinked: CMake cannot see libespix or libc change under espix-cc
        done
        { cmake -S "$app" -B "$bu" -DCMAKE_TOOLCHAIN_FILE="$root/cmake/espix-uapp.cmake" \
              -DESPIX_TARGET="$target" > "$app/build.log" 2>&1 \
          && cmake --build "$bu" -j "$jobs" >> "$app/build.log" 2>&1; } \
            || { echo "build-apps: $name: build failed; see $app/build.log" >&2; exit 1; }
        for p in $(programs_of); do
            [ -f "$bu/$p" ] || { echo "build-apps: $name: expected $bu/$p, which the build did not produce" >&2; exit 1; }
            # Staged without debug info; the build keeps it for addr2line.
            "$root/tools/espix-cc" --target="$target" --strip "$bu/$p" "$(staged_as "$p")"
        done
        touch "$built"
    else
        build_idf_app
    fi
    # Without an MMU an app resolves at load, so a name nothing answers is found here rather than on the board.
    for p in $(programs_of); do
        file="$(staged_as "$p")"
        if [ "$target" = esp32s3 ] && ! python3 "$root/tools/check-abi.py" --app "$file" --target "$target"; then
            rm -f "$file"
            exit 1
        fi
        [ -f "$app/manual" ] || printf '%s\n' "$target" > "$stage_dir/.espix-target-$p"
        echo "build-apps: staged $p ($(wc -c < "$file" | tr -d ' ') bytes)"
    done
    printf '%s\n' "$target" > "$stamp"
    stage_manifest
    stage_entry
done

# An app that left apps/, or is `manual` now, leaves the rootfs too, or the test run installs it.
for stamp in "$stage_dir"/.espix-target-*; do
    [ -f "$stamp" ] || continue
    gone=${stamp##*/.espix-target-}
    owner=$(grep -lsx "$gone" "$apps_dir"/*/programs | head -n1 || true)
    owner=${owner%/programs}
    owner=${owner:-$apps_dir/$gone}
    if [ ! -d "$owner" ] || [ -f "$owner/manual" ]; then
        rm -f "$stage_dir/$gone" "$stamp" "$entry_dir/$gone.desktop"
        echo "build-apps: $gone: not an app of the rootfs, unstaged"
    fi
done

# Every app shares one /lib/libc.so (tools/build-libc.sh), this target's, beside /bin as the
# manifests are: a release's root without it runs no app.
lib_dir="$(dirname "$stage_dir")/lib"
if [ -f "$root/build-libc-$target/split/libc.so.staged" ]; then
    mkdir -p "$lib_dir"
    cp "$root/build-libc-$target/split/libc.so.staged" "$lib_dir/libc.so"
    printf '%s\n' "$target" > "$lib_dir/.espix-target-libc.so"
fi

# The shared libraries beside it, only when an app staged for this target links one
# (cmake/espix-lvgl.cmake, cmake/espix-sdl2.cmake).
readelf=$("$root/tools/espix-cc" --target="$target" --tool=readelf)
for so in "$root/build-lvgl-$target/liblvgl.so.staged" "$root/build-sdl2-$target/libSDL2.so.staged" \
          "$root/build-sdl2mixer-$target/libSDL2_mixer.so.staged" \
          "$root/build-sdl2net-$target/libSDL2_net.so.staged"; do
    [ -f "$so" ] || continue
    soname=$("$readelf" -d "$so" | sed -n 's/.*(SONAME).*\[\(.*\)\].*/\1/p')
    [ -n "$soname" ] || continue
    needed=no
    for stamp in "$stage_dir"/.espix-target-*; do
        [ -f "$stamp" ] && [ "$(head -n1 "$stamp")" = "$target" ] || continue
        app_file="$stage_dir/${stamp##*/.espix-target-}"
        if [ -f "$app_file" ] && "$readelf" -d "$app_file" 2>/dev/null | grep -q "NEEDED.*\[$soname\]"; then
            needed=yes
        fi
    done
    if [ "$needed" = yes ]; then
        mkdir -p "$lib_dir"
        cp "$so" "$lib_dir/$soname"
        printf '%s\n' "$target" > "$lib_dir/.espix-target-$soname"
    elif [ -f "$lib_dir/.espix-target-$soname" ] && [ "$(head -n1 "$lib_dir/.espix-target-$soname")" = "$target" ]; then
        rm -f "$lib_dir/$soname" "$lib_dir/.espix-target-$soname"
    fi
done
