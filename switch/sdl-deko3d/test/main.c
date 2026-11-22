/* SDL3's GPU 2D renderer on the deko3d SDL_GPU driver (switch/sdl-deko3d): rectangles, lines, an RGBA
   texture, a YUV (IYUV) texture and debug text, for argv[1] seconds (default 60) or until +. Logs (and the fps
   once a second) go to nxlink's -s, else sdmc:/switch/gt3r/sdl_deko3d_test.log. */
#include <switch.h>
#include <SDL3/SDL.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

static FILE *g_log;

static void out(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log ? g_log : stdout, fmt, ap);
    va_end(ap);
    fflush(g_log ? g_log : stdout);
}

static void sdl_log(void *userdata, int category, SDL_LogPriority priority, const char *message)
{
    (void)userdata;
    out("SDL[%d/%d]: %s\n", category, (int)priority, message);
}

int main(int argc, char **argv)
{
    const double run_seconds = argc > 1 && argv[1] ? atof(argv[1]) : 60.0;
    /* argv[2]: which burst kinds (bit k = kinds[k], hex, default all); argv[3]: render targets (1/0, default 1);
       argv[4]: how many burst frames to spread the uploads over (default 1). */
    const unsigned long burst_mask = argc > 2 && argv[2] ? strtoul(argv[2], NULL, 16) : 0xFFFFFul;
    const int burst_targets = argc > 3 && argv[3] ? atoi(argv[3]) : 1;
    const int burst_frames = argc > 4 && argv[4] ? SDL_max(1, atoi(argv[4])) : 1;
    const bool sockets = R_SUCCEEDED(socketInitializeDefault());
    if (!(sockets && nxlinkStdio() >= 0)) {
        g_log = fopen("sdmc:/switch/gt3r/sdl_deko3d_test.log", "w");
    }
    SDL_SetLogOutputFunction(sdl_log, NULL);
    SDL_SetLogPriorities(SDL_LOG_PRIORITY_INFO);
    out("start\n");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        out("SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window *window = SDL_CreateWindow("sdl deko3d test", 1280, 720, 0);
    if (!window) {
        out("window: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GPUDevice *device = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_PRIVATE, true, NULL);
    if (!device) {
        out("SDL_CreateGPUDevice: %s\n", SDL_GetError());
        return 1;
    }
    out("GPU driver: %s\n", SDL_GetGPUDeviceDriver(device));
    SDL_Renderer *renderer = SDL_CreateGPURenderer(device, window);
    if (!renderer) {
        out("SDL_CreateGPURenderer: %s\n", SDL_GetError());
        return 1;
    }
    out("renderer: %s\n", SDL_GetRendererName(renderer));
    out("step: vsync\n");
    SDL_SetRenderVSync(renderer, 1);
    out("step: rgba texture\n");

    /* An RGBA texture: a gradient with a checker and a transparent border. */
    const int tw = 256, th = 256;
    Uint32 *pixels = (Uint32 *)SDL_malloc(tw * th * 4);
    for (int y = 0; y < th; y++) {
        for (int x = 0; x < tw; x++) {
            Uint8 r = (Uint8)x, g = (Uint8)y, b = ((x / 32 + y / 32) & 1) ? 255 : 64;
            Uint8 a = (x < 16 || y < 16 || x >= tw - 16 || y >= th - 16) ? 0 : 255;
            pixels[y * tw + x] = (Uint32)r | ((Uint32)g << 8) | ((Uint32)b << 16) | ((Uint32)a << 24);
        }
    }
    SDL_Texture *tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, tw, th);
    if (!tex || !SDL_UpdateTexture(tex, NULL, pixels, tw * 4)) {
        out("texture: %s\n", SDL_GetError());
    }
    SDL_free(pixels);
    out("step: yuv texture\n");

    /* A YUV (IYUV) texture like the game's movies: a luma ramp, four chroma quadrants. */
    const int yw = 320, yh = 180;
    SDL_Texture *yuv = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_IYUV, SDL_TEXTUREACCESS_STREAMING, yw, yh);
    Uint8 *yp = (Uint8 *)SDL_malloc(yw * yh), *up = (Uint8 *)SDL_malloc(yw * yh / 4), *vp = (Uint8 *)SDL_malloc(yw * yh / 4);
    for (int y = 0; y < yh; y++)
        for (int x = 0; x < yw; x++)
            yp[y * yw + x] = (Uint8)(16 + 219 * x / yw);
    for (int y = 0; y < yh / 2; y++)
        for (int x = 0; x < yw / 2; x++) {
            up[y * (yw / 2) + x] = (Uint8)(y < yh / 4 ? 64 : 192);
            vp[y * (yw / 2) + x] = (Uint8)(x < yw / 4 ? 64 : 192);
        }
    if (!yuv || !SDL_UpdateYUVTexture(yuv, NULL, yp, yw, up, yw / 2, vp, yw / 2)) {
        out("yuv texture: %s\n", SDL_GetError());
    }
    SDL_free(yp);
    SDL_free(up);
    SDL_free(vp);

    out("step: loop\n");
    /* Like GT3's menu labels: after 5 s, many small textures of odd widths created and uploaded in one frame. */
    enum { kLabels = 28 };
    SDL_Texture *labels[kLabels] = { 0 };
    bool labels_made = false;
    Uint64 start = SDL_GetTicksNS(), second = start;
    int frames = 0, total = 0;
    char fps_text[64] = "";
    bool running = true;
    while (running && appletMainLoop()) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT) running = false;
            if (e.type == SDL_EVENT_GAMEPAD_ADDED) SDL_OpenGamepad(e.gdevice.which);
            if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.button == SDL_GAMEPAD_BUTTON_START) running = false;
        }
        const Uint64 now = SDL_GetTicksNS();
        const double t = (double)(now - start) / 1e9;
        if (t >= run_seconds) break;

        if (!labels_made && t >= 5.0) {
            static const int widths[] = { 265, 350, 316, 292, 278, 273, 284, 309 };
            for (int i = 0; i < kLabels; i++) {
                const int w = i < 20 ? 64 : widths[i - 20], h = i < 20 ? 42 : 44;
                Uint32 *px = (Uint32 *)SDL_malloc((size_t)w * h * 4);
                for (int k = 0; k < w * h; k++) px[k] = 0xff000000u | (Uint32)((i * 37 + k) & 0xffffff);
                labels[i] = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, w, h);
                if (!labels[i] || !SDL_UpdateTexture(labels[i], NULL, px, w * 4)) out("label %d: %s\n", i, SDL_GetError());
                SDL_free(px);
            }
            labels_made = true;
            out("step: labels made\n");
        }
        /* After 7 s: GT3's Arcade-menu burst (measured): ~850 textures of these sizes in one frame, and 5 render
           targets drawn into. */
        static SDL_Texture *menu[900];
        static int menu_count = 0;
        static SDL_Texture *targets[5];
        static int burst_frame = 0;
        if (burst_frame < burst_frames && t >= 7.0) {
            static const struct { int n, w, h; } kinds[] = {
                { 246, 51, 27 }, { 222, 320, 100 }, { 52, 512, 448 }, { 35, 55, 42 }, { 35, 300, 100 }, { 20, 64, 42 },
                { 16, 200, 200 }, { 13, 320, 101 }, { 10, 256, 32 }, { 9, 120, 50 }, { 8, 640, 448 }, { 7, 40, 40 },
                { 8, 265, 44 }, { 8, 350, 44 }, { 8, 309, 44 }, { 8, 292, 44 }, { 8, 278, 44 }, { 8, 273, 44 }, { 8, 284, 44 }, { 8, 316, 44 } };
            for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
                if (!(burst_mask & (1ul << k))) continue;
                const int per_frame = (kinds[k].n + burst_frames - 1) / burst_frames;
                Uint32 *px = (Uint32 *)SDL_malloc((size_t)kinds[k].w * kinds[k].h * 4);
                for (int q = 0; q < kinds[k].w * kinds[k].h; q++) px[q] = 0xff000000u | (Uint32)(q * 2654435761u);
                for (int i = 0; i < per_frame && menu_count < 900; i++) {
                    SDL_Texture *mt = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, kinds[k].w, kinds[k].h);
                    if (!mt || !SDL_UpdateTexture(mt, NULL, px, kinds[k].w * 4)) { out("menu texture: %s\n", SDL_GetError()); break; }
                    menu[menu_count++] = mt;
                }
                SDL_free(px);
            }
            for (int i = 0; burst_frame == 0 && burst_targets && i < 5; i++) targets[i] = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_TARGET, 640, 448);
            burst_frame++;
            out("step: menu burst %d textures\n", menu_count);
        }
        for (int i = 0; menu_count && targets[0] && i < 5; i++) {
            SDL_SetRenderTarget(renderer, targets[i]);
            SDL_SetRenderDrawColor(renderer, (Uint8)(40 * i), 80, 120, 255);
            SDL_RenderClear(renderer);
            SDL_FRect mr = { 10.0f, 10.0f, 200.0f, 100.0f };
            SDL_RenderTexture(renderer, menu[(i * 97 + total) % menu_count], NULL, &mr);
            SDL_SetRenderTarget(renderer, NULL);
        }
        SDL_SetRenderDrawColor(renderer, 16, 24, 48, 255);
        SDL_RenderClear(renderer);
        for (int i = 0; menu_count && targets[0] && i < 5; i++) {
            SDL_FRect tr = { 900.0f, 20.0f + 70.0f * (float)i, 100.0f, 70.0f };
            SDL_RenderTexture(renderer, targets[i], NULL, &tr);
        }
        for (int i = 0; menu_count && i < 60; i++) {
            SDL_FRect mr = { 1020.0f + (float)(i % 6) * 40.0f, 20.0f + (float)(i / 6) * 30.0f, 38.0f, 28.0f };
            SDL_RenderTexture(renderer, menu[(i * 13 + total) % menu_count], NULL, &mr);
        }
        /* After 10 s: a big frame (2000 draws alternating two textures, so none merge): commands over 64 KB. */
        if (t >= 10.0) {
            for (int i = 0; i < 2000; i++) {
                SDL_FRect r = { (float)(i % 50) * 25.0f, 200.0f + (float)(i / 50) * 8.0f, 20.0f, 6.0f };
                SDL_RenderTexture(renderer, (i & 1) ? tex : yuv, NULL, &r);
            }
            static bool said = false;
            if (!said) { said = true; out("step: big frames\n"); }
        }
        for (int i = 0; labels_made && i < kLabels; i++) {
            float w, h;
            SDL_GetTextureSize(labels[i], &w, &h);
            SDL_FRect r = { 20.0f + (float)(i % 7) * 180.0f, 540.0f + (float)(i / 7) * 34.0f, w * 0.5f, h * 0.5f };
            SDL_RenderTexture(renderer, labels[i], NULL, &r);
        }
        if (total == 0) out("step: drawing\n");
        for (int i = 0; i < 8; i++) {
            SDL_FRect r = { 80.0f + 140.0f * i, 60.0f + 40.0f * (float)sin(t * 2.0 + i), 100.0f, 100.0f };
            SDL_SetRenderDrawColor(renderer, (Uint8)(i * 32), (Uint8)(255 - i * 32), 128, 255);
            SDL_RenderFillRect(renderer, &r);
        }
        SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);
        for (int i = 0; i < 16; i++) {
            float a = (float)(t + i * 0.39);
            SDL_RenderLine(renderer, 640.0f, 440.0f, 640.0f + 200.0f * cosf(a), 440.0f + 200.0f * sinf(a));
        }
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
        SDL_FRect dst = { 80.0f, 260.0f, 256.0f, 256.0f };
        SDL_RenderTextureRotated(renderer, tex, NULL, &dst, t * 45.0, NULL, SDL_FLIP_NONE);
        /* Like GT3's menu elements (menu_renderer.cpp): textured quads through SDL_RenderGeometry with indices
           0 1 2 0 2 3; plain, mirrored left-right, mirrored up-down, and clipped to their left half. */
        {
            static const int qi[6] = { 0, 1, 2, 0, 2, 3 };
            for (int k = 0; k < 4; k++) {
                const float l = 380.0f + 120.0f * (float)k, r = l + 100.0f, tp = 270.0f, bt = 370.0f;
                float xs[4] = { l, r, r, l }, ys[4] = { tp, tp, bt, bt };
                if (k == 1) { xs[0] = xs[3] = r; xs[1] = xs[2] = l; }
                if (k == 2) { ys[0] = ys[1] = bt; ys[2] = ys[3] = tp; }
                SDL_Vertex v[4];
                static const float us[4] = { 0, 1, 1, 0 }, vs[4] = { 0, 0, 1, 1 };
                for (int i = 0; i < 4; i++) {
                    v[i].position.x = xs[i];
                    v[i].position.y = ys[i];
                    v[i].color.r = v[i].color.g = v[i].color.b = v[i].color.a = 1.0f;
                    v[i].tex_coord.x = us[i];
                    v[i].tex_coord.y = vs[i];
                }
                if (k == 3) {
                    SDL_Rect clip = { (int)l, (int)tp, 50, 100 };
                    SDL_SetRenderClipRect(renderer, &clip);
                }
                SDL_RenderGeometry(renderer, tex, v, 4, qi, 6);
                if (k == 3) SDL_SetRenderClipRect(renderer, NULL);
            }
        }
        /* Small textures (GT3's menu arrows are 27 x 6): the left half red, the right half green, scaled up. Copies 6..8
           rows high and wider than 16 pixels lost their right part on hardware (the driver now copies them a row at a
           time). */
        {
            static const int sizes[][2] = { { 32, 1 }, { 32, 2 }, { 32, 3 }, { 32, 4 }, { 32, 5 }, { 32, 6 }, { 32, 7 },
                                            { 32, 8 }, { 32, 9 }, { 32, 10 }, { 32, 11 }, { 32, 12 }, { 32, 13 }, { 32, 14 },
                                            { 32, 15 }, { 32, 16 }, { 27, 6 } };
            enum { kSmall = sizeof(sizes) / sizeof(sizes[0]) };
            static SDL_Texture *small[kSmall];
            /* Made in the frame of the Arcade-menu burst when there is one (GT3 loads its arrows among ~850 menu
               textures: the driver sends the command list in parts then). */
            const bool make_small = burst_mask ? burst_frame > 0 : true;
            for (int k = 0; make_small && k < kSmall; k++) {
                const int w = sizes[k][0], h = sizes[k][1];
                if (!small[k]) {
                    Uint32 *px = (Uint32 *)SDL_malloc((size_t)w * h * 4);
                    for (int y = 0; y < h; y++)
                        for (int x = 0; x < w; x++) px[y * w + x] = x < (w + 1) / 2 ? 0xff0000ffu : 0xff00ff00u;
                    small[k] = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, w, h);
                    SDL_SetTextureScaleMode(small[k], SDL_SCALEMODE_NEAREST);
                    if (!small[k] || !SDL_UpdateTexture(small[k], NULL, px, w * 4)) out("small %dx%d: %s\n", w, h, SDL_GetError());
                    SDL_free(px);
                }
                SDL_FRect sr = { 360.0f + 26.0f * (float)k, 390.0f, 24.0f, 24.0f };
                SDL_RenderTexture(renderer, small[k], NULL, &sr);
            }
            /* The same sizes drawn into render targets (red left, green right) instead of uploaded: tells an upload
               problem from a sampling one. */
            static SDL_Texture *drawn[kSmall];
            for (int k = 0; burst_targets && k < kSmall; k++) {
                const int w = sizes[k][0], h = sizes[k][1];
                if (!drawn[k]) {
                    drawn[k] = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_TARGET, w, h);
                    SDL_SetTextureScaleMode(drawn[k], SDL_SCALEMODE_NEAREST);
                }
                SDL_SetRenderTarget(renderer, drawn[k]);
                SDL_FRect lh = { 0.0f, 0.0f, (float)((w + 1) / 2), (float)h }, rh = { (float)((w + 1) / 2), 0.0f, (float)(w - (w + 1) / 2), (float)h };
                SDL_SetRenderDrawColor(renderer, 255, 0, 0, 255);
                SDL_RenderFillRect(renderer, &lh);
                SDL_SetRenderDrawColor(renderer, 0, 255, 0, 255);
                SDL_RenderFillRect(renderer, &rh);
                SDL_SetRenderTarget(renderer, NULL);
                SDL_FRect sr = { 360.0f + 26.0f * (float)k, 420.0f, 24.0f, 24.0f };
                SDL_RenderTexture(renderer, drawn[k], NULL, &sr);
            }
        }
        /* A 32 x 8 image whose texels hold their own position (R = 8 x, G = 32 y), shown 8 x 4 times as large: tells
           where a wrongly read texel comes from. Made with the small ones. */
        {
            static SDL_Texture *coords;
            if (!coords && (burst_mask ? burst_frame > 0 : true)) {
                Uint32 px[32 * 8];
                for (int y = 0; y < 8; y++)
                    for (int x = 0; x < 32; x++) px[y * 32 + x] = 0xff800000u | (Uint32)(x * 8) | ((Uint32)(y * 32) << 8);
                coords = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, 32, 8);
                SDL_SetTextureScaleMode(coords, SDL_SCALEMODE_NEAREST);
                SDL_UpdateTexture(coords, NULL, px, 32 * 4);
            }
            if (coords) {
                SDL_FRect cr = { 360.0f, 460.0f, 256.0f, 64.0f };
                SDL_RenderTexture(renderer, coords, NULL, &cr);
            }
        }
        SDL_FRect ydst = { 880.0f, 300.0f, 320.0f, 180.0f };
        SDL_RenderTexture(renderer, yuv, NULL, &ydst);
        SDL_SetRenderDrawColor(renderer, 255, 255, 0, 255);
        SDL_RenderDebugText(renderer, 40.0f, 680.0f, "deko3d SDL_GPU driver: rects, lines, RGBA texture, IYUV texture, text");
        SDL_RenderDebugText(renderer, 40.0f, 696.0f, fps_text);
        if (total == 0) out("step: first present\n");
        SDL_RenderPresent(renderer);
        if (total == 0) out("step: first present done\n");

        frames++;
        total++;
        if (now - second >= 1000000000ull) {
            SDL_snprintf(fps_text, sizeof(fps_text), "%.1f fps (%d frames)", frames * 1e9 / (double)(now - second), total);
            out("%s\n", fps_text);
            frames = 0;
            second = now;
        }
    }
    out("exit after %d frames\n", total);
    SDL_DestroyTexture(yuv);
    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyGPUDevice(device);
    SDL_DestroyWindow(window);
    SDL_Quit();
    if (g_log) fclose(g_log);
    if (sockets) socketExit();
    return 0;
}
