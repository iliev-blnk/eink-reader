# Simulatorul de pe PC: compilează nucleul portabil și desenează ecrane și pagini de carte în PNG.
cmake_minimum_required(VERSION 3.16)
project(eink_sim C)
set(CMAKE_C_STANDARD 11)
add_compile_options(-Wall -Wextra -Werror)
find_package(ZLIB REQUIRED)
set(FW ${CMAKE_CURRENT_SOURCE_DIR}/../firmware)
set(CORE ${FW}/components/core)
set(UI ${FW}/components/ui)
set(SIM_SOURCES
    sim.c
    sim_ui.c
    png.c
    inflate_zlib.c
    ${CORE}/crc32.c
    ${CORE}/font.c
    ${CORE}/gfx.c
    ${CORE}/ibv.c
    ${CORE}/layout.c
    ${CORE}/fontsel.c
    ${CORE}/pageidx.c
    ${CORE}/fonts/font_ui16.c
    ${CORE}/fonts/font_ui12.c
    ${UI}/ui.c
    ${UI}/perflog.c
    ${UI}/settings.c
    ${UI}/sidecar.c
    ${UI}/app_library.c
    ${UI}/app_reader.c
    ${UI}/app_usb.c
    ${FW}/main/screen_bringup.c)
add_executable(sim ${SIM_SOURCES})
target_include_directories(sim PRIVATE ${CORE}/include ${UI}/include ${UI} ${FW}/main)
target_link_libraries(sim PRIVATE ZLIB::ZLIB)

# Același simulator, cu căderea de curent simulată (crash.c, testul `cadere`).
add_executable(sim-crash ${SIM_SOURCES} crash.c)
target_include_directories(sim-crash PRIVATE ${CORE}/include ${UI}/include ${UI} ${FW}/main)
target_link_libraries(sim-crash PRIVATE ZLIB::ZLIB)
target_link_options(sim-crash PRIVATE
    -Wl,--wrap=fopen,--wrap=fwrite,--wrap=fclose,--wrap=remove,--wrap=rename)
