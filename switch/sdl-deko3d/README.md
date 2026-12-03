# sdl-deko3d: SDL_GPU on the Nintendo Switch's GPU (deko3d)

SDL 3 has a slot for a console's own GPU driver (`SDL_GPU_PRIVATE`, `PrivateGPUDriver`) and for the shaders its
2D renderer uses on it (`SDL_render_private_shaders.h`). This folder fills it with
[deko3d](https://github.com/devkitPro/deko3d), the Switch's native GPU API in libnx, so a program that uses SDL_GPU
draws its 3D and SDL's 2D renderer (`SDL_CreateGPURenderer`) through deko3d. GT3 Revisited's Switch build uses it.

**This is an altered version of SDL.** SDL is released under the zlib license, whose second condition asks that
altered source versions be plainly marked as such: `SDL_gpu_deko3d.c` and the generated shader headers are not part
of upstream SDL, and `apply.sh` changes SDL's `CMakeLists.txt` to build them. The files here are under SDL's zlib
license (see the head of `SDL_gpu_deko3d.c`).

| File | |
|---|---|
| `SDL_gpu_deko3d.c` | the driver (graphics only: no compute, storage resources, 3D textures or indirect draws; MSAA 2x/4x/8x) |
| `shaders/` | GLSL versions of SDL's seven 2D renderer shaders (SDR: RGB, RGBA, palette, YUV, NV12/NV21) |
| `blit/` | the driver's blit shaders |
| `apply.sh` | adds the driver to an SDL 3.4.12 source tree, builds it and installs it into a prefix of its own |
| `sdl-patches/` | the two SDL patches the GT3 Revisited build uses (see below) |
| `test/` | a 2D test program (rectangles, lines, rotated RGBA and IYUV textures, debug text) as an NRO |

## SDL source

SDL 3.4.12 (GT3 Revisited's version) with a homebrew Switch backend; GT3 Revisited is built with
[neomody77/sdl3-switch](https://github.com/neomody77/sdl3-switch)'s patch and the two patches in `sdl-patches/`
(`sdl-switch-audio-queue.patch`: keep both AUDOUT buffers queued, after tomplayer07/GT3-revisited-switch;
`sdl-switch-touch.patch`: the touch screen as SDL touch events):

```bash
git clone https://github.com/neomody77/sdl3-switch.git
git -C sdl3-switch checkout 182e511214d7600e4bdab8606d7caf0ef744afd6
git clone --depth 1 --branch release-3.4.12 https://github.com/libsdl-org/SDL.git SDL-3.4.12
cd SDL-3.4.12
git apply -p3 ../sdl3-switch/sdl3-switch.patch
git apply <GT3 Revisited>/switch/sdl-deko3d/sdl-patches/sdl-switch-audio-queue.patch
git apply <GT3 Revisited>/switch/sdl-deko3d/sdl-patches/sdl-switch-touch.patch
```

The releases are built with devkitA64 r30 (GCC 16.1.0, newlib 4.6.0), libnx 4.12.0, deko3d 0.5.0 with the fix below,
`switch-mesa` 20.1.0-5, `switch-libdrm_nouveau` 1.0.1-2 and `switch-zlib` 1.3.1-1.

## Build SDL with the driver

With devkitPro's devkitA64, libnx, `switch-dev` and deko3d (with `uam`) installed and `DEVKITPRO` set:

```bash
switch/sdl-deko3d/apply.sh <path to SDL-3.4.12> <install prefix>     # e.g. $HOME/sdl3-switch-deko3d
```

It copies the driver into the tree, compiles the shaders to DKSH with `uam`, makes SDL's `CMakeLists.txt` build the
driver on Switch (applying it again changes nothing), builds SDL in `<SDL>/build-deko3d` and installs it into the
prefix. devkitPro's `portlibs/switch` is not touched, so other programs keep their SDL.

### deko3d's blend fix

devkitPro's deko3d (v0.5.0, and master as of 373bfd4) programs a blend state's alpha destination factor with the
colour's (`dkCmdBufBindBlendStates`, devkitPro/deko3d#27). Blends with a separate alpha destination factor then go
wrong: the menus' car pictures (0.7.0's coverage in alpha) wash out white. `deko3d-patches/` holds the one-line fix;
it applies to v0.5.0 and master. Build deko3d from source with it and install its `lib/libdeko3d.a` (and
`libdeko3dd.a`) over libnx's, then relink:

```bash
git clone https://github.com/devkitPro/deko3d && cd deko3d && git checkout v0.5.0
git apply <this folder>/deko3d-patches/*.patch
make        # needs dekodef and dekomme from https://github.com/fincs/dekotools (bison, flex)
```

## Build GT3 Revisited for the Switch

Point CMake at the SDL in the prefix with `SDL3_DIR`:

```bash
cmake -S . -B build-switch -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/Switch.cmake -DCMAKE_BUILD_TYPE=Release \
      -DSDL3_DIR=<install prefix>/lib/cmake/SDL3
cmake --build build-switch --target gt3r      # -> build-switch/gt3r.nro
```

`GT3R_SWITCH_AUTHOR` and `GT3R_SWITCH_ICON` set the Homebrew Menu's author line and icon. Put `gt3r.nro` and the disc image (`gt3.iso` or `gt3.chd`, made from your own disc) in
`sdmc:/switch/gt3r/`; saves, the config and `gt3r.log` go there too.

## Using the driver in another program

- Ask for it with `SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_PRIVATE, ...)` or
  `SDL_PROP_GPU_DEVICE_CREATE_SHADERS_PRIVATE_BOOLEAN`; a program that does not keeps SDL's OpenGL ES renderer.
- Link `deko3d` as well (`SDL3 deko3d EGL GLESv2 glapi drm_nouveau nx m`), with the C++ linker (deko3d and Mesa
  are C++).
- Shaders are DKSH modules compiled with `uam`. Per stage, uniform buffer slot N is GLSL `binding = N` and sampler
  slot N is `binding = N`. SDL_GPU's Vulkan GLSL compiles once `set = N` is removed and `gl_VertexIndex` /
  `gl_InstanceIndex` become `gl_VertexID` / `gl_InstanceID` (GT3 Revisited's `cmake/switch/deko_shaders.py`).

## Design notes

- Memory: a few large blocks per use (images, buffers, CPU-written upload memory, uniforms and commands, CPU-read
  download memory, shader code), sub-allocated.
- Textures and samplers: one image and one sampler descriptor set per device (8192 and 512); a draw binds handles.
- Uniforms: each push is copied into the command buffer's transient memory.
- Lifetime: a released object, and a transfer buffer's previous contents, is kept until every command buffer in
  flight at release time has completed (serials and fences). A transfer buffer is in use until the command buffer
  that read it has completed, not when it is submitted.
- Coordinates: SDL_GPU (+Y up) and deko3d with `DkDeviceFlags_OriginUpperLeft` agree; the viewport is not flipped
  (a negative viewport height makes deko3d's scissor empty).

Found on hardware:

- `dkCmdBufClear` does not move the write position back: a command buffer reused without giving its memory back
  grew by 64 KB a use (a five-minute race leaked 1820 blocks). Reuse adds its first memory back.
- At most 16 command buffers in flight (`DK3D_MAX_IN_FLIGHT`); with 8, a race with tyre smoke drawn in the view and
  the mirror waited up to 10 ms for the GPU.
- deko3d 0.5.0 sizes an image 6-8 rows high with a tile height shrunk to fit but views mip 0 with the unshrunk
  16-row tile, so the second GOB column was written into the next allocation. The driver gives the shrunk tile size
  explicitly (`DkImageFlags_CustomTileSize`). `test/main.c` with the arguments `30 FFFFF 1` reproduces it.
- uam computed GT3 Revisited's colour grade (`gt3_grade` in `model.frag`) wrongly for some inputs (cyan specks);
  GT3 Revisited writes it with integers for uam (`GT3R_UAM`).

Direct presents: SDL's 2D renderer draws into a screen-sized texture that it blits to the swapchain at the
present. Once the driver has seen that blit, a frame whose first use of the texture clears or discards it draws into
the swapchain image itself, and the blit is skipped; a frame that needs the earlier content first gets it copied back.

Environment variables: `DK3D_STATS=1` logs the frame time and the GPU's busy time every 300 frames, the time of each
render pass and each memory block allocated (`DK3D_STATS_FRAMES=<n>`: every n frames); `DK3D_DIRECT=0` keeps the
present blit; `DK3D_VSYNC=0` does not wait for the display.

Measured (Trial Mountain, 6 cars, the same GT3 Revisited source, MSAA 2x): deko3d 16.67 ms a frame (60 fps),
3D drawing 4.2-4.7 ms of CPU, GPU busy 8.1-8.8 ms; OpenGL ES (Mesa) 28-28.6 ms a frame (35 fps), 3D drawing
14.6-16.2 ms of CPU. The draws (about 720, 33,700 triangles) are the same; the difference is the OpenGL driver's
CPU time.

## Test program

```bash
cmake -S switch/sdl-deko3d/test -B build-sdl-deko3d-test -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/Switch.cmake \
      -DSDL3_PREFIX=<install prefix>
cmake --build build-sdl-deko3d-test     # -> sdl_deko3d_test.nro
```
