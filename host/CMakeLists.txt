cmake_minimum_required(VERSION 3.25)
project(lk_vst3_loadtest LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(LK_VST3SDK_DIR "C:/Users/seth/lk-creator-cache/vst3sdk" CACHE PATH "Pinned Steinberg VST3 SDK")

set(SMTG_ENABLE_VSTGUI_SUPPORT OFF CACHE BOOL "" FORCE)
set(SMTG_ENABLE_VST3_PLUGIN_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SMTG_ENABLE_VST3_HOSTING_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SMTG_CREATE_PLUGIN_LINK OFF CACHE BOOL "" FORCE)

add_subdirectory("${LK_VST3SDK_DIR}" "${CMAKE_BINARY_DIR}/vst3sdk")

add_executable(lk_vst3_loadtest loadtest.cpp)
target_link_libraries(lk_vst3_loadtest PRIVATE sdk_hosting sdk_common base pluginterfaces)
target_compile_features(lk_vst3_loadtest PRIVATE cxx_std_17)
if(MSVC)
  target_compile_options(lk_vst3_loadtest PRIVATE /W3 /EHsc)
endif()
