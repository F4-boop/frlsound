cmake_minimum_required(VERSION 3.18)
project(frlsound C CXX)
set(CMAKE_CXX_STANDARD 17)
set(DOBBY_GENERATE_SHARED OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/dobby)

set(IMGUI third_party/imgui)
add_library(frlsound SHARED
    frlsound.cpp
    third_party/stb_vorbis.c
    ${IMGUI}/imgui.cpp ${IMGUI}/imgui_draw.cpp ${IMGUI}/imgui_tables.cpp ${IMGUI}/imgui_widgets.cpp
    ${IMGUI}/backends/imgui_impl_opengl3.cpp)
target_include_directories(frlsound PRIVATE third_party third_party/dobby/include ${IMGUI} ${IMGUI}/backends)
target_compile_definitions(frlsound PRIVATE IMGUI_IMPL_OPENGL_ES3 IMGUI_DISABLE_DEMO_WINDOWS)
target_link_libraries(frlsound dobby log dl EGL GLESv3)
