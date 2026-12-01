cmake_minimum_required(VERSION 3.7)
project(dos-app)

set(CMAKE_GENERATOR Ninja)
set(CMAKE_EXPORT_COMPILE_COMMANDS TRUE)
add_compile_options(-Wall -std=gnu99 -O2 -march=i386 -mtune=i486 -fomit-frame-pointer -save-temps)

file(GLOB sources CONFIGURE_DEPENDS "src/*.c" "src/*.cpp" "src/*.h" "src/**/*.c" "src/**/*.cpp" "src/**/*.h" )

add_executable(main ${sources})

add_custom_target(assets
    COMMAND ${CMAKE_COMMAND} -E copy_directory
    ${CMAKE_CURRENT_SOURCE_DIR}/assets
    ${CMAKE_BINARY_DIR}/assets
    COMMAND ${CMAKE_COMMAND} -E copy
    ${CMAKE_CURRENT_SOURCE_DIR}/extras/SNDTEST.BAT
    ${CMAKE_BINARY_DIR}/SNDTEST.BAT
)
add_dependencies(main assets)

target_link_libraries(main ${CMAKE_SOURCE_DIR}/libs/libmikmod.a)

# Distribution zip
# `cmake --build build --target dist` writes build/<DIST_NAME>.zip containing
# main.exe, every .BAT in extras/, the assets folder, CWSDPMI.EXE with
# its doc (the CWSDPMI licence requires shipping them together), LICENSE as
# LICENSE.TXT, and COPYING.LIB (libmikmod is statically linked, LGPL).
set(DIST_NAME "DCDIST" CACHE STRING "Base name of the distribution zip")

function(add_dist_zip target exe_name zip_name)
    set(stage ${CMAKE_BINARY_DIR}/dist_stage)
    set(zip   ${CMAKE_BINARY_DIR}/${zip_name}.zip)
    file(GLOB bat_files CONFIGURE_DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/extras/*.bat
        ${CMAKE_CURRENT_SOURCE_DIR}/extras/*.BAT)
    list(REMOVE_DUPLICATES bat_files)
    set(cwsdpmi
        ${CMAKE_CURRENT_SOURCE_DIR}/extras/cwsdpmi/CWSDPMI.EXE
        ${CMAKE_CURRENT_SOURCE_DIR}/extras/cwsdpmi/CWSDPMI.DOC)

    add_custom_target(${target}
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${stage}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${stage}
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_BINARY_DIR}/${exe_name} ${stage}/
        COMMAND ${CMAKE_COMMAND} -E copy ${bat_files} ${cwsdpmi} ${stage}/
        COMMAND ${CMAKE_COMMAND} -E copy
            ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE ${stage}/LICENSE.TXT
        COMMAND ${CMAKE_COMMAND} -E copy
            ${CMAKE_CURRENT_SOURCE_DIR}/COPYING.LIB ${stage}/COPYING.LIB
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${CMAKE_CURRENT_SOURCE_DIR}/assets ${stage}/assets
        COMMAND ${CMAKE_COMMAND} -E rm -f ${zip}
        COMMAND ${CMAKE_COMMAND} -E chdir ${stage}
            ${CMAKE_COMMAND} -E tar cf ${zip} --format=zip .
        COMMENT "Packaging ${zip_name}.zip"
        VERBATIM)
    add_dependencies(${target} main assets)
endfunction()

add_dist_zip(dist main.exe ${DIST_NAME})