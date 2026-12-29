# The game: the decompiled units, the port's services, the renderer and the program around them.
set(ww_mtx "${WW_SOURCE}/extern/aurora/lib/dolphin/mtx")
add_library(ww_mtx OBJECT "${ww_mtx}/mtx.c" "${ww_mtx}/mtx44.c" "${ww_mtx}/mtxvec.c" "${ww_mtx}/quat.c" "${ww_mtx}/vec.c")
target_link_libraries(ww_mtx PRIVATE ww_game_flags)

add_library(ww_system OBJECT main.cpp system/card.cpp system/dvd.cpp system/log.cpp system/os_misc.cpp
    system/os_threads.cpp system/pad_video.cpp system/profile.cpp system/counters.cpp system/samples.cpp system/sound.cpp system/gyro_aim_ctru.cpp system/terminal.cpp system/touch_art.S system/training.cpp system/chip.S)
set_source_files_properties(system/chip.S PROPERTIES
    COMPILE_OPTIONS "-I${CMAKE_CURRENT_SOURCE_DIR}/sound" OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/sound/game.cdc")
target_include_directories(ww_system PRIVATE "${DEVKITPRO}/libctru/include" "${WW_SOURCE}/port/include"
    "${WW_SOURCE}/render/include" "${WW_SOURCE}/extern/aurora/include" "${WW_SOURCE}/sdk/include" "${WW_GAME}/include")
target_compile_definitions(ww_system PRIVATE TARGET_PC=1 WW_3DS=1 WW_DISC_ID="${WW_REGION}" WW_VERSION=${WW_VERSION})
if(EXISTS "${DEVKITPRO}/portlibs/3ds/lib/libz.a" AND EXISTS "${DEVKITPRO}/portlibs/3ds/include/zlib.h")
    set(ww_survey_zlib "${DEVKITPRO}/portlibs/3ds/lib/libz.a")
    set_source_files_properties(main.cpp PROPERTIES COMPILE_DEFINITIONS WW_SURVEY_ZLIB=1
        INCLUDE_DIRECTORIES "${DEVKITPRO}/portlibs/3ds/include")
endif()
target_compile_options(ww_system PRIVATE ${WW_COMMON_OPTIONS} -O2 -g -Wall -Wextra -Wno-missing-field-initializers
    -Wno-unused-parameter -fno-strict-aliasing $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti>)

function(ww_game_program target)
    add_executable(${target} $<TARGET_OBJECTS:ww_system> $<TARGET_OBJECTS:ww_port> $<TARGET_OBJECTS:ww_mtx> ${WW_GAME_OBJECTS})
    set_target_properties(${target} PROPERTIES SUFFIX .elf LINKER_LANGUAGE CXX)
    target_link_libraries(${target} PRIVATE ww_render ww_program ${ww_survey_zlib} ctru m)
    target_link_options(${target} PRIVATE "-Wl,-Map,${CMAKE_BINARY_DIR}/${target}.map")
    # Rule number one: a program with a single GX function in it is no build.
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND Python3::Interpreter -I "${WW_SOURCE}/../Tools/checks/check_no_gx.py" --elf "$<TARGET_FILE:${target}>" "${CMAKE_NM}" VERBATIM)
endfunction()

# The test build: the same program under forge.test's title, with its small part inside when it is there.
ww_game_program(ww_test)
if(TARGET ww_forge)
    target_sources(ww_test PRIVATE $<TARGET_OBJECTS:ww_forge> system/lcd_checks.cpp
        system/chip_check.cpp system/chipside.cpp)
    target_include_directories(ww_test PRIVATE "${DEVKITPRO}/libctru/include" "${WW_SOURCE}/port/include"
        "${WW_SOURCE}/extern/aurora/include" "${WW_SOURCE}/sdk/include" "${WW_GAME}/include")
    target_compile_definitions(ww_test PRIVATE TARGET_PC=1 WW_3DS=1 WW_VERSION=${WW_VERSION})
    target_compile_options(ww_test PRIVATE ${WW_COMMON_OPTIONS} -O2 -Wall -Wextra -fno-exceptions -fno-rtti)
endif()
ww_package(ww_test TITLE "Wind Waker test" LONG "The Wind Waker 3DS: test build" PRODUCT CTR-P-WWTS ID 0xF7E52)

ww_game_program(windwaker)
ww_package(windwaker TITLE "Wind Waker 3D" LONG "The Legend of Zelda: The Wind Waker 3D" PRODUCT CTR-P-WWKR ID 0xD0530)

set_source_files_properties(system/touch_art.S PROPERTIES
    COMPILE_OPTIONS "-I${WW_SOURCE}/../Assets/3ds" OBJECT_DEPENDS "${WW_SOURCE}/../Assets/3ds/touch.dat")

# Optional personal build. Do not package a user's Wii U assets in public releases.
set(WW_PRIVATE_GAMEPAD "" CACHE PATH "Local output directory from Tools/3ds/pack_gamepad.py")
if(WW_PRIVATE_GAMEPAD)
    if(NOT EXISTS "${WW_PRIVATE_GAMEPAD}/gamepad.dat" OR NOT EXISTS "${WW_PRIVATE_GAMEPAD}/gamepad_atlas.hpp")
        message(FATAL_ERROR "Missing private GamePad atlas. Clear WW_PRIVATE_GAMEPAD to use the GameCube build.")
    endif()
    message(STATUS "Private local build with user-provided GamePad art")
    set_source_files_properties(system/terminal.cpp PROPERTIES COMPILE_DEFINITIONS WW_GAMEPAD_HD=1
        INCLUDE_DIRECTORIES "${WW_PRIVATE_GAMEPAD}")
    set_source_files_properties(system/touch_art.S PROPERTIES COMPILE_DEFINITIONS WW_GAMEPAD_HD=1
        COMPILE_OPTIONS "-I${WW_PRIVATE_GAMEPAD}" OBJECT_DEPENDS "${WW_PRIVATE_GAMEPAD}/gamepad.dat")
    if(EXISTS "${WW_PRIVATE_GAMEPAD}/hd_light.dat") # Tools/3ds/pack_hd_light.py
        set_property(SOURCE system/touch_art.S main.cpp APPEND PROPERTY COMPILE_DEFINITIONS WW_HD_LIGHT=1)
        set_property(SOURCE system/touch_art.S APPEND PROPERTY OBJECT_DEPENDS "${WW_PRIVATE_GAMEPAD}/hd_light.dat")
        if(EXISTS "${WW_PRIVATE_GAMEPAD}/hd_tints.dat") # Tools/3ds/pack_hd_tints.py
            set_property(SOURCE system/touch_art.S main.cpp APPEND PROPERTY COMPILE_DEFINITIONS WW_HD_TINTS=1)
            set_property(SOURCE system/touch_art.S APPEND PROPERTY OBJECT_DEPENDS "${WW_PRIVATE_GAMEPAD}/hd_tints.dat")
        endif()
    endif()
    if(EXISTS "${WW_PRIVATE_GAMEPAD}/opening.dat")
        file(SIZE "${WW_PRIVATE_GAMEPAD}/opening.dat" page_bytes)
        if(NOT page_bytes EQUAL 77312)
            message(FATAL_ERROR "Rebuild the private opening page with pack_opening.py")
        endif()
        set_property(SOURCE system/touch_art.S system/terminal.cpp APPEND PROPERTY COMPILE_DEFINITIONS WW_OPENING_PAGE=1)
        set_property(SOURCE system/touch_art.S APPEND PROPERTY OBJECT_DEPENDS "${WW_PRIVATE_GAMEPAD}/opening.dat")
    endif()
endif()
