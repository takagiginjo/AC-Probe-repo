
cmake_minimum_required(VERSION 3.20)
project(acprobe LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# One source, one add-on per game. The leading 00- makes ReShade load the
# add-on before any other.
function(add_probe target output game)
    add_library(${target} SHARED src/probe.cpp)

    target_include_directories(${target} PRIVATE deps/reshade/include)

    if(game STREQUAL "FF7 Rebirth")
        target_link_libraries(${target} PRIVATE d3d12 dxgi d3dcompiler)
    else()
        target_link_libraries(${target} PRIVATE d3d11 dxgi d3dcompiler)
    endif()

    target_compile_definitions(${target} PRIVATE
        UNICODE
        _UNICODE
        _CRT_SECURE_NO_WARNINGS
        "ACMB_GAME=\"${game}\""
    )

    target_compile_options(${target} PRIVATE /W3 /utf-8)

    set_target_properties(${target} PROPERTIES
        OUTPUT_NAME ${output}
        SUFFIX ".addon64"
    )
endfunction()

add_probe(probe_unity "00-ACUnity-Probe" "Unity")
add_probe(probe_syndicate "00-ACSyndicate-Probe" "Syndicate")
add_probe(probe_ac3 "00-AC3Remastered-Probe" "AC3 Remastered")
add_probe(probe_ff7r "00-FF7Remake-Probe" "FF7 Remake")
add_probe(probe_ff7rebirth "00-FF7Rebirth-Probe" "FF7 Rebirth")


add_probe(probe_legion "00-WDLegion-Probe" "Watch Dogs Legion")
target_compile_definitions(probe_legion PRIVATE LEGION_PROBE=1)
