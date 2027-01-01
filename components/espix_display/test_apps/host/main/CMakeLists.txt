# The sources under test are compiled directly, not through the espix_display component, which needs the
# chip. tests/app/draw.c is `testapp draw`: here it has surfaces of plain memory, and no hardware.
idf_component_register(
    SRCS
        "test_main.c"
        "test_pack.c"
        "../../../flate.c"
        "../../../rfb_pack.c"
        "../../../draw.c"
        "../../../draw_soft.c"
        "../../../../../tests/app/draw.c"
    INCLUDE_DIRS
        "."
        "../../../include"
        "../../../priv_include"
        "../../../../espix_kernel/include"
    REQUIRES heap
)
target_compile_options(${COMPONENT_LIB} PRIVATE -fsanitize=address,undefined)
# zlib is this computer's: what unpacks here is what a viewer has.
target_link_libraries(${COMPONENT_LIB} PRIVATE z)
target_link_options(${COMPONENT_LIB} INTERFACE -fsanitize=address,undefined)
