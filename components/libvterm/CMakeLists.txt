# The ESP-IDF component for the libvterm that tools/fetch-libvterm.py puts in external/libvterm.
# The desktop's terminal is its one user: without the desktop, only its headers.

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
if(CONFIG_ESPIX_DESKTOP)
    foreach(src ${espix_libvterm_sources})
        list(APPEND espix_libvterm_abs "${espix_libvterm}/src/${src}")
    endforeach()
endif()

idf_component_register(
    SRCS ${espix_libvterm_abs}
    INCLUDE_DIRS "${espix_libvterm}/include"
    PRIV_INCLUDE_DIRS "${espix_libvterm}/src"
)

# Upstream's warnings, all benign; README.md lists each.
if(espix_libvterm_abs)
    target_compile_options(${COMPONENT_LIB} PRIVATE
        -Wno-missing-field-initializers
        -Wno-implicit-fallthrough
        -Wno-maybe-uninitialized
        -Wno-empty-body
    )
endif()

# A base character and one combining mark per cell: 20 bytes instead of 36
# (tools/libvterm-cell-chars.patch). Everything that includes vterm.h must agree.
if(espix_libvterm_abs)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC VTERM_MAX_CHARS_PER_CELL=2)
else()
    target_compile_definitions(${COMPONENT_LIB} INTERFACE VTERM_MAX_CHARS_PER_CELL=2)
endif()
