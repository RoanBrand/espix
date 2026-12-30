#!/usr/bin/env bash
#
# Find an ESP-IDF and run idf.py from it.
#
#   tools/idf.sh build
#   tools/idf.sh -p /dev/ttyUSB0 flash
#   eval "$(tools/idf.sh --env)"     # IDF_PATH / ESPIX_PYTHON, for a caller
#
# Why this exists at all: `idf.py` is often a *shell function* rather than a
# program -- esp-idf's own activate scripts define it that way -- and a function
# is invisible to any child process, which includes every make recipe. Finding
# the SDK ourselves and calling its idf.py through its own interpreter works
# whether or not anything has been sourced.
#
# Targets bash 3.2: macOS ships it and will not ship newer (GPLv3), so no
# associative arrays and no mapfile. See tests/README.md.

set -u

# The project root, so a caller finds .espix/ no matter where it runs from.
espix_root_dir=$(cd "$(dirname "$0")/.." && pwd)

# The target this tree is configured for. .espix/active is written by
# tools/espix; ESPIX_TARGET overrides it for a one-off build.
espix_active_target() {
    if [ -n "${ESPIX_TARGET:-}" ]; then
        printf '%s' "$ESPIX_TARGET"
        return 0
    fi
    local t=""
    if [ -f "$espix_root_dir/.espix/active" ]; then
        t=$(tr -d ' \t\r\n' < "$espix_root_dir/.espix/active")
    fi
    printf '%s' "${t:-esp32s3}"
}

# The board a target is built for, boards/<board>.conf, or nothing for the
# target's own defaults. tools/espix writes it to .espix/board-<target>;
# ESPIX_BOARD overrides it, and ESPIX_BOARD=default asks for the defaults.
espix_board() {
    local b="${ESPIX_BOARD:-}"
    if [ -z "$b" ] && [ -f "$espix_root_dir/.espix/board-$1" ]; then
        b=$(head -n1 "$espix_root_dir/.espix/board-$1")
    fi
    [ -n "$b" ] && [ "$b" != default ] && [ -f "$espix_root_dir/boards/$b.conf" ] && printf '%s' "$b"
    return 0
}

# What build-<name>/ and sdkconfig.<name> are called: the board, or the target,
# and the profile. So no build reconfigures another.
espix_build_name() {
    local b
    b=$(espix_board "$1")
    printf '%s%s' "${b:-$1}" "$(espix_profile_suffix)"
}

# A profile is a tracked defaults overlay, profiles/<name>.conf, that gets its
# own sdkconfig and build directory so a profiling build coexists with the
# normal one instead of reconfiguring it. ESPIX_PROFILE names it; unset is the
# normal build. Defined once so --env and the build path cannot disagree about
# where the artifacts are.
espix_profile_suffix() {
    if [ -n "${ESPIX_PROFILE:-}" ]; then
        printf -- '-%s' "$ESPIX_PROFILE"
    fi
}

# A target IDF refuses without --preview. Keep in sync with IDF's PREVIEW_TARGETS
# (tools/idf_py_actions/constants.py).
espix_target_is_preview() {
    case "$1" in
        esp32h21|esp32h4|linux) return 0 ;;
        *) return 1 ;;
    esac
}

espix_idf_want_major=6
espix_idf_want_minor=1
espix_idf_want_patch=1

warn() { printf 'idf.sh: %s\n' "$*" >&2; }
die()  { printf 'idf.sh: %s\n' "$*" >&2; exit 1; }

# Does this look like an ESP-IDF checkout?
idf_valid() {
    [ -n "${1:-}" ] && [ -f "$1/tools/idf.py" ]
}

# The version an IDF checkout calls itself, e.g. "v6.1.1" or "v6.2-beta1".
idf_version() {
    local dir="$1" v=""
    if [ -f "$dir/version.txt" ]; then
        v=$(tr -d ' \t\r\n' < "$dir/version.txt")
    fi
    if [ -z "$v" ]; then
        v=$(git -C "$dir" describe --tags 2>/dev/null | head -1)
    fi
    # A shallow branch clone has neither; version.cmake is in every tree.
    if [ -z "$v" ] && [ -f "$dir/tools/cmake/version.cmake" ]; then
        v=$(awk '/IDF_VERSION_(MAJOR|MINOR|PATCH) / {gsub(/[^0-9]/, "", $2); n[$1]=$2}
                 END {if (n["set(IDF_VERSION_MAJOR"] != "") {
                          v = "v" n["set(IDF_VERSION_MAJOR"] "." n["set(IDF_VERSION_MINOR"]
                          if (n["set(IDF_VERSION_PATCH"] != "0") v = v "." n["set(IDF_VERSION_PATCH"]
                          print v}}' "$dir/tools/cmake/version.cmake")
    fi
    printf '%s' "$v"
}

# 6.1.1 or a later 6.1.x, and nothing else.
idf_version_ok() {
    local mm="v$espix_idf_want_major.$espix_idf_want_minor" patch
    case "$1" in
        "$mm".[0-9]*) ;;
        *) return 1 ;;
    esac
    patch=${1#"$mm".}
    patch=${patch%%[!0-9]*}
    [ "$patch" -ge "$espix_idf_want_patch" ]
}

# A pre-release: -beta, -rc, -dev. Usable, but only when nothing else is.
# vX.Y-N-g<hash> is N commits past a stable tag, i.e. a release branch: stable.
idf_is_prerelease() {
    [[ "$1" =~ ^v[0-9]+\.[0-9]+(\.[0-9]+)?-[0-9]+-g[0-9a-f]+$ ]] && return 1
    case "$1" in *-*) return 0 ;; *) return 1 ;; esac
}

# How strongly to prefer a candidate at the same version.
#
# A `release-<version>` checkout is the one this project builds against, and an
# installer's copy of the same release reports the same version, so version
# alone cannot choose between them.
#
#   2  a release-<version> directory, i.e. the branch install
#   1  any other checkout that is on a git branch (not detached)
#   0  a detached checkout, i.e. a tag
idf_pref() {
    local d="$1" base
    base=$(basename "$(dirname "$d")")
    case "$base" in
        release-*) printf '2'; return 0 ;;
    esac
    if git -C "$d" symbolic-ref -q HEAD >/dev/null 2>&1; then
        printf '1'; return 0
    fi
    printf '0'
}

# Print "version<TAB>preference<TAB>path" for every usable install found, stable
# first. The preference breaks ties between equal versions; sort -Vr orders by
# version first, then by preference (2 before 0 in reverse).
idf_candidates() {
    local stable="" pre="" d v p
    for d in "$HOME"/.espressif/*/esp-idf "$HOME"/esp/*/esp-idf \
             "$HOME"/esp/esp-idf "$HOME"/esp-idf* /opt/esp-idf; do
        idf_valid "$d" || continue
        v=$(idf_version "$d")
        [ -n "$v" ] || continue
        idf_version_ok "$v" || continue
        p=$(idf_pref "$d")
        if idf_is_prerelease "$v"; then
            pre="$pre$v	$p	$d
"
        else
            stable="$stable$v	$p	$d
"
        fi
    done
    # Highest version within each group; stable outranks any pre-release.
    printf '%s' "$stable" | grep -v '^$' | sort -Vr
    printf '%s' "$pre"    | grep -v '^$' | sort -Vr
}

espix_find_idf() {
    if idf_valid "${IDF_PATH:-}"; then
        printf '%s' "$IDF_PATH"
        return 0
    fi
    if [ -n "${IDF_PATH:-}" ]; then
        die "IDF_PATH is set to '$IDF_PATH', which has no tools/idf.py"
    fi

    local line ver dir
    line=$(idf_candidates | head -1)
    if [ -z "$line" ]; then
        printf 'idf.sh: no ESP-IDF v%s.%s.%s or later %s.%s.x found.\n' \
               "$espix_idf_want_major" "$espix_idf_want_minor" "$espix_idf_want_patch" \
               "$espix_idf_want_major" "$espix_idf_want_minor" >&2
        printf 'idf.sh: looked in ~/.espressif/*/esp-idf, ~/esp/*/esp-idf, ~/esp-idf*, /opt/esp-idf\n' >&2
        printf 'idf.sh: set IDF_PATH=... to point at one.\n' >&2
        exit 1
    fi

    ver=${line%%	*}
    dir=${line##*	}   # path is the last field; the middle one is the preference
    if idf_is_prerelease "$ver"; then
        warn "using $ver -- a pre-release, because no stable v$espix_idf_want_major.$espix_idf_want_minor is installed"
    fi
    printf '%s' "$dir"
}

# The interpreter that carries idf.py's own packages, esptool and pyserial: the
# EIM venv (~/.espressif/tools/python/<tag>/venv), else install.sh's
# (<IDF_TOOLS_PATH>/python_env/idf<major>.<minor>_py*_env). python3 is the last
# resort, and fails at idf.py's first import.
espix_find_python() {
    local idf="$1" ver p newest=""
    if [ -n "${IDF_PYTHON_ENV_PATH:-}" ] && [ -x "$IDF_PYTHON_ENV_PATH/bin/python" ]; then
        printf '%s' "$IDF_PYTHON_ENV_PATH/bin/python"
        return 0
    fi
    ver=$(idf_version "$idf")
    p="$HOME/.espressif/tools/python/$ver/venv/bin/python"
    if [ -x "$p" ]; then
        printf '%s' "$p"
        return 0
    fi
    for p in "${IDF_TOOLS_PATH:-$HOME/.espressif}"/python_env/idf$espix_idf_want_major.${espix_idf_want_minor}_py*_env/bin/python; do
        [ -x "$p" ] && newest="$p"
    done
    if [ -n "$newest" ]; then
        printf '%s' "$newest"
        return 0
    fi
    warn "no ESP-IDF Python environment found; falling back to python3"
    command -v python3 2>/dev/null || printf 'python3'
}

espix_idf_path=$(espix_find_idf) || exit 1
espix_python=$(espix_find_python "$espix_idf_path")

if [ "${1:-}" = "--env" ]; then
    espix_env_target=$(espix_active_target)
    espix_env_name=$(espix_build_name "$espix_env_target")
    printf 'IDF_PATH=%s\n' "$espix_idf_path"
    printf 'ESPIX_PYTHON=%s\n' "$espix_python"
    printf 'IDF_VERSION=%s\n' "$(idf_version "$espix_idf_path")"
    printf 'ESPIX_TARGET=%s\n' "$espix_env_target"
    printf 'ESPIX_BOARD=%s\n' "$(espix_board "$espix_env_target")"
    printf 'ESPIX_PROFILE=%s\n' "${ESPIX_PROFILE:-}"
    # Exported, so a caller's child processes (build-apps.sh during a release,
    # for one) build for the same target rather than falling back to active.
    printf 'export IDF_TARGET=%s\n' "$espix_env_target"
    printf 'ESPIX_BUILD=%s\n' "$espix_root_dir/build-$espix_env_name"
    printf 'ESPIX_SDKCONFIG=%s\n' "$espix_root_dir/sdkconfig.$espix_env_name"
    printf 'ESPIX_LOADER_BUILD=%s\n' "$espix_root_dir/loader/build-$espix_env_target"
    exit 0
fi

export IDF_PATH="$espix_idf_path"

# Put the toolchain on PATH and set the variables idf.py expects.
#
# The EIM installer ships a per-version activate script with an `-e` mode that
# prints its environment as KEY=value lines -- a documented interface for
# exactly this, and far better than the alternatives. Sourcing it does not work:
# a sourced script sees the *caller's* positional parameters, so our "build"
# lands in its $1, it decides it was executed rather than sourced, and calls
# exit -- which kills this script silently, mid-run, with no output.
#
# Deriving it by hand does not work either, which was the previous attempt:
# idf.py needs IDF_PYTHON_ENV_PATH, IDF_TOOLS_PATH *and* ESP_IDF_VERSION, and
# missing any one produces a different confusing failure -- a venv that does not
# exist, a missing constraints file, and a TypeError inside the component
# manager respectively. Let the installer say what it needs.
espix_activate="${IDF_TOOLS_PATH:-$HOME/.espressif/tools}/activate_idf_$(idf_version "$espix_idf_path").sh"

if [ -x "$espix_activate" ]; then
    espix_env=$("$espix_activate" -e 2>/dev/null)
    if [ -n "$espix_env" ]; then
        # SYSTEM_PATH is the caller's PATH, which the script splits out; putting
        # the tools first and the system after is what activation does.
        espix_sys_path=$(printf '%s\n' "$espix_env" | sed -n 's/^SYSTEM_PATH=//p')
        while IFS= read -r pair; do
            case "$pair" in
                ''|SYSTEM_PATH=*) continue ;;
                PATH=*) export PATH="${pair#PATH=}:${espix_sys_path:-$PATH}" ;;
                *=*) export "$pair" ;;
            esac
        done <<EOF
$espix_env
EOF
    fi
elif [ -f "$espix_idf_path/export.sh" ]; then
    # Classic install.sh layout. Sourcing is the only interface it offers, so
    # the positional parameters are cleared first to keep it from taking our
    # arguments as its own -- and put back after, or idf.py gets no action.
    espix_saved_args=("$@")
    set --
    set +u
    # shellcheck disable=SC1091
    . "$espix_idf_path/export.sh" >/dev/null 2>&1 || true
    set -- ${espix_saved_args[@]+"${espix_saved_args[@]}"}
    set -u
    # export.sh names the venv it activated; prefer it to the guess above.
    espix_python=$(espix_find_python "$espix_idf_path")
fi

export IDF_PATH="$espix_idf_path"

if ! command -v xtensa-esp32s3-elf-gcc >/dev/null 2>&1 && \
   ! command -v riscv32-esp-elf-gcc >/dev/null 2>&1; then
    warn "no cross-compiler on PATH after activation; the build will fail at the compiler check"
fi

# ---------------------------------------------------------------------------
# Target and build layout.
#
# One tree holds several targets side by side: each gets its own sdkconfig and
# build directory, so switching is not a full rebuild and two configurations
# coexist. .espix/active names the target (tools/espix writes it); IDF_TARGET is
# exported so every project in the tree -- firmware, loader, apps -- agrees.
# ---------------------------------------------------------------------------
espix_target=$(espix_active_target)
export IDF_TARGET="$espix_target"

espix_args=()
if espix_target_is_preview "$espix_target"; then
    espix_args+=(--preview)
fi

# Which project is this? The firmware is the root project; the loader is its own
# under loader/; anything else (an app, the test app) manages its own build
# directory and sdkconfig, and only needs the target.
#
# The project directory is the -C/--project-dir argument when there is one, and
# the working directory otherwise -- build-apps.sh cds into the app and calls
# idf.sh with no -C at all, so looking only at the arguments sent every app
# build into the firmware's build directory and sdkconfig.
espix_project_dir="$PWD"
espix_has_build=0
espix_has_sdkconfig=0
espix_expect=""
for espix_a in "$@"; do
    if [ "$espix_expect" = project ]; then
        espix_project_dir="$espix_a"
        espix_expect=""
        continue
    fi
    if [ "$espix_expect" = define ]; then
        case "$espix_a" in SDKCONFIG=*) espix_has_sdkconfig=1 ;; esac
        espix_expect=""
        continue
    fi
    case "$espix_a" in
        -C|--project-dir) espix_expect=project ;;
        -Cloader|--project-dir=loader) espix_project_dir="$espix_root_dir/loader" ;;
        --project-dir=*) espix_project_dir="${espix_a#--project-dir=}" ;;
        -C*) espix_project_dir="${espix_a#-C}" ;;
        -B|--build-dir) espix_has_build=1 ;;
        -B*) espix_has_build=1 ;;
        -D|--define) espix_expect=define ;;
        -DSDKCONFIG=*|SDKCONFIG=*) espix_has_sdkconfig=1 ;;
    esac
done

# A generated sdkconfig is authoritative over the defaults: a value already
# written there wins, so editing sdkconfig.defaults -- or a board, or a
# profile -- changes nothing until the sdkconfig is regenerated. Remember
# what the defaults said when this one was made and delete it when they
# change, so a build is always the config the files describe.
#
# Both bugs this exists for looked like something else. A stale
# CONFIG_FREERTOS_THREAD_LOCAL_STORAGE_POINTERS in the S3's sdkconfig was a
# fault in espix_proc_paths(), on the hottest path in the system; a stale
# CONFIG_ESPIX_PROC_STACK_SIZE was every S3 app started with an 8 KB stack.
# In neither case is the file that must change the file that is wrong.
#
#   espix_refresh_sdkconfig <sdkconfig> <project dir> <name> <defaults, by ;>
espix_refresh_sdkconfig() {
    local stamp="$espix_root_dir/.espix/defaults-$3" hash="" old_ifs="$IFS" entry dep
    IFS=';'
    for entry in $4; do
        for dep in "$2/$entry" "$2/$entry.$espix_target"; do
            [ -f "$dep" ] && hash="$hash$(cksum < "$dep")"
        done
    done
    IFS="$old_ifs"

    if [ -f "$1" ] && [ "$hash" != "$(cat "$stamp" 2>/dev/null || true)" ]; then
        # Kept, not just deleted: a value nobody wrote down is a value nobody
        # can put back, and the copy is what to diff when a build that worked
        # stops compiling after a defaults change.
        mv -f "$1" "$1.prev"
        printf 'espix: the defaults changed; regenerating %s\n' "$3" >&2
    fi
    mkdir -p "$espix_root_dir/.espix"
    printf '%s' "$hash" > "$stamp"
}

espix_project_real=$(cd "$espix_project_dir" 2>/dev/null && pwd) \
    || espix_project_real="$espix_project_dir"
case "$espix_project_real" in
    "$espix_root_dir")        espix_project=main ;;
    "$espix_root_dir/loader") espix_project=loader ;;
    *)                        espix_project=other ;;
esac

if [ "$espix_project" = main ]; then
    espix_build_dir="$espix_root_dir/build-$(espix_build_name "$espix_target")"
    espix_sdkconfig="$espix_root_dir/sdkconfig.$(espix_build_name "$espix_target")"

    # A link here outlives its target and breaks every recipe that reads it.
    for espix_p in "$espix_build_dir" "$espix_sdkconfig"; do
        if [ -L "$espix_p" ]; then
            die "$espix_p is a symlink; this tree generates it itself. Remove it: rm '$espix_p'"
        fi
    done
    # What a bare idf.py makes; nothing here reads them.
    for espix_p in build sdkconfig; do
        if [ -e "$espix_root_dir/$espix_p" ]; then
            warn "./$espix_p is unused (this tree builds into $(basename "$espix_build_dir")); safe to delete"
        fi
    done

    # Defaults land in order: the project's, the target's own (IDF appends
    # sdkconfig.defaults.<target> for every entry named here), then the board's,
    # then the profile's. A board and a profile only matter when sdkconfig is
    # generated, which tools/espix arranges by deleting it; an existing
    # sdkconfig is authoritative.
    espix_defaults="sdkconfig.defaults"

    espix_board_name=$(espix_board "$espix_target")
    if [ -n "$espix_board_name" ]; then
        espix_defaults="$espix_defaults;boards/$espix_board_name.conf"
    fi

    if [ -n "${ESPIX_PROFILE:-}" ]; then
        [ -f "$espix_root_dir/profiles/$ESPIX_PROFILE.conf" ] \
            || die "no such profile: profiles/$ESPIX_PROFILE.conf"
        espix_defaults="$espix_defaults;profiles/$ESPIX_PROFILE.conf"
    fi

    espix_refresh_sdkconfig "$espix_sdkconfig" "$espix_root_dir" "$(basename "$espix_sdkconfig")" "$espix_defaults"

    # Left unset when it names only sdkconfig.defaults, so a plain build keeps
    # exactly the defaults resolution it had before profiles existed.
    if [ "$espix_defaults" != "sdkconfig.defaults" ]; then
        export SDKCONFIG_DEFAULTS="$espix_defaults"
    fi
elif [ "$espix_project" = loader ]; then
    espix_build_dir="$espix_root_dir/loader/build-$espix_target"
    espix_sdkconfig="$espix_root_dir/loader/sdkconfig.$espix_target"
    espix_refresh_sdkconfig "$espix_sdkconfig" "$espix_root_dir/loader" "loader-sdkconfig.$espix_target" sdkconfig.defaults
else
    # An app or the test app: it has its own defaults. Do not leak the
    # firmware's board selection into a different project's defaults search;
    # build-apps.sh names an app's own list in ESPIX_APP_DEFAULTS.
    if [ -n "${ESPIX_APP_DEFAULTS:-}" ]; then
        export SDKCONFIG_DEFAULTS="$ESPIX_APP_DEFAULTS"
    else
        unset SDKCONFIG_DEFAULTS
    fi
fi

if [ "$espix_project" = main ] || [ "$espix_project" = loader ]; then
    [ "$espix_has_build" = 0 ] && espix_args+=(-B "$espix_build_dir")
    [ "$espix_has_sdkconfig" = 0 ] && espix_args+=(-D "SDKCONFIG=$espix_sdkconfig")
fi

# ${espix_args[@]+"..."} rather than "${espix_args[@]}": bash 3.2 treats an
# empty array as unbound under `set -u`.
exec "$espix_python" "$espix_idf_path/tools/idf.py" \
    ${espix_args[@]+"${espix_args[@]}"} "$@"
