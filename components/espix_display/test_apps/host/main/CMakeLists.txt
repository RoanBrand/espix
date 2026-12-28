# The sources under test are compiled directly, not through the espix_display component, which needs the
# chip. tests/app/draw.c is `testapp draw`: here it has surfaces of plain memory, and no hardware.
idf_component_register(
    SRCS
        "test_main.c"
        "../../../draw.c"
        "../../../draw_soft.c"
        "../../../../../tests/app/draw.c"
    INCLUDE_DIRS
        "."
        "../../../include"
)
target_compile_options(${COMPONENT_LIB} PRIVATE -fsanitize=address,undefined)
target_link_options(${COMPONENT_LIB} INTERFACE -fsanitize=address,undefined)
