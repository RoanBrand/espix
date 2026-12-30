# LVGL on espix: surfaces as displays, input as events, and espix's fonts.
# Requirements stay unconditional: IDF reads them before a new option has a value. Off, only
# the sources go, and LVGL, built but called by nothing, is dropped at the link.
set(srcs "")
if(CONFIG_ESPIX_LVGL)
    file(GLOB font_srcs "${CMAKE_CURRENT_SOURCE_DIR}/fonts/*.c")
    set(srcs "lvgl_port.c" "draw_ppa.c" ${font_srcs})
endif()

idf_component_register(
    SRCS
        ${srcs}
    INCLUDE_DIRS
        "include"
        "fonts"
    REQUIRES
        espix_display
        lvgl
    PRIV_REQUIRES
        espix_kernel
        esp_timer
        heap
)

# LVGL's default font is espix's UI font: everything that includes lvgl.h sees it through this header.
idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
target_include_directories(${lvgl_lib} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(${lvgl_lib} PUBLIC ${COMPONENT_LIB})
# Its FreeRTOS layer includes IDF's atomic.h, whose unused static helpers warn.
target_compile_options(${lvgl_lib} PRIVATE -Wno-unused-function)
# The desktop's drawing: -O2, as an app's LVGL is, not the firmware's debug -Og.
target_compile_options(${lvgl_lib} PRIVATE -O2)
