cmake_minimum_required(VERSION 3.20)
project(LegionDX12Probe LANGUAGES CXX)
add_library(LegionDX12Probe SHARED probe.cpp)
target_compile_features(LegionDX12Probe PRIVATE cxx_std_17)
target_include_directories(LegionDX12Probe PRIVATE deps/reshade/include)
target_compile_definitions(LegionDX12Probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
set_target_properties(LegionDX12Probe PROPERTIES OUTPUT_NAME "00-WDLegion-DX12-Probe" SUFFIX ".addon64")

# Independent opt-in target; preserve the existing Legion default build.
add_library(BlackFlagResyncedProbe SHARED EXCLUDE_FROM_ALL probe.cpp)
target_compile_features(BlackFlagResyncedProbe PRIVATE cxx_std_17)
target_include_directories(BlackFlagResyncedProbe PRIVATE deps/reshade/include)
target_compile_definitions(BlackFlagResyncedProbe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS BLACKFLAG_RESYNCED_PROBE=1)
set_target_properties(BlackFlagResyncedProbe PROPERTIES OUTPUT_NAME "00-ACBlackFlagResynced-DX12-Probe" SUFFIX ".addon64")
