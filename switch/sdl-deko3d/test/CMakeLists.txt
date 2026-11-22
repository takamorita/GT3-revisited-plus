# SDL3 2D rendering through the deko3d SDL_GPU driver (switch/sdl-deko3d), as a Switch .nro:
#   cmake -S switch/sdl-deko3d/test -B <build> -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/Switch.cmake -DSDL3_PREFIX=<apply.sh's prefix>
#   cmake --build <build>      -> <build>/sdl_deko3d_test.nro
cmake_minimum_required(VERSION 3.16)
project(sdl_deko3d_test C CXX)
set(SDL3_PREFIX "" CACHE PATH "The prefix apply.sh installed SDL3 into")
if(NOT SDL3_PREFIX)
  message(FATAL_ERROR "set SDL3_PREFIX to the prefix apply.sh installed SDL3 into")
endif()
add_executable(sdl_deko3d_test main.c)
# deko3d and Mesa are C++: link with the C++ driver (libstdc++)
set_target_properties(sdl_deko3d_test PROPERTIES LINKER_LANGUAGE CXX)
target_include_directories(sdl_deko3d_test PRIVATE "${SDL3_PREFIX}/include")
target_link_libraries(sdl_deko3d_test PRIVATE -Wl,--start-group "${SDL3_PREFIX}/lib/libSDL3.a" deko3d EGL GLESv2 glapi
                      drm_nouveau nx m -Wl,--end-group)
nx_generate_nacp(sdl_deko3d_test.nacp NAME "SDL deko3d test" AUTHOR "GT3 Revisited contributors" VERSION "0.1")
nx_create_nro(sdl_deko3d_test NACP sdl_deko3d_test.nacp)
