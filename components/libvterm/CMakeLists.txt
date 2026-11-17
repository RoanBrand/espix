# The ESP-IDF component for the libvterm that tools/fetch-libvterm.py puts in external/libvterm.
# Both of espix's terminals run on it: the desktop's window and the on-screen console.

set(espix_libvterm "${CMAKE_CURRENT_LIST_DIR}/../../external/libvterm")

if(NOT EXISTS "${espix_libvterm}/src/vterm.c")
    message(FATAL_ERROR
        "external/libvterm is not populated. tools/fetch-libvterm.py puts it "
        "there and the top-level CMakeLists.txt runs it before project(); "
        "run that script, or reconfigure from the top level.")
endif()

# Upstream's src/*.c; re-list on a version bump.
set(espix_libvterm_sources
    encoding.c
    keyboard.c
    mouse.c
    parser.c
    pen.c
    screen.c
    state.c
    unicode.c
    vterm.c
)

set(espix_libvterm_abs "")
foreach(src ${espix_libvterm_sources})
    list(APPEND espix_libvterm_abs "${espix_libvterm}/src/${src}")
endforeach()

idf_component_register(
    SRCS ${espix_libvterm_abs}
    INCLUDE_DIRS "${espix_libvterm}/include"
    PRIV_INCLUDE_DIRS "${espix_libvterm}/src"
)

# Upstream's warnings, all benign; README.md lists each.
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-missing-field-initializers
    -Wno-implicit-fallthrough
    -Wno-maybe-uninitialized
    -Wno-empty-body
)

# A base character and one combining mark per cell: 20 bytes instead of 36
# (tools/libvterm-cell-chars.patch). Everything that includes vterm.h must agree.
target_compile_definitions(${COMPONENT_LIB} PUBLIC VTERM_MAX_CHARS_PER_CELL=2)
