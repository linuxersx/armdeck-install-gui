// SPDX-License-Identifier: GPL-3.0-or-later
// ArmDeck install-to-internal-storage wizard (LVGL + SDL2).
#define _GNU_SOURCE
#include "wizard.h"

#include <SDL.h>
#include <lvgl.h>
#include <lvgl/font/lv_tiny_ttf.h>
#include <png.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <setjmp.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <cstdarg>
#include <string>
#include <vector>

#ifndef ARMDECK_INSTALL_GUI_VERSION
#define ARMDECK_INSTALL_GUI_VERSION "0.1.0"
#endif
#ifndef TAIJI_INSTALL_GUI_BUILD_FONT
#define TAIJI_INSTALL_GUI_BUILD_FONT ""
#endif

namespace {
struct App {
    SDL_Window *win = nullptr;
    SDL_Renderer *ren = nullptr;
    SDL_Texture *tex = nullptr;
    lv_display_t *disp = nullptr;
    lv_indev_t *pointer = nullptr;
    uint32_t *buf = nullptr;
    int w = 1280, h = 720;
    bool dirty = false;
    bool pointer_down = false, pointer_latched = false;
    int pointer_x = 0, pointer_y = 0;
    bool pointer_valid = false;
    bool quit = false;
    int exit_code = 0;

    char *font_data = nullptr;
    size_t font_size = 0;
    lv_font_t *font_small = nullptr;
    lv_font_t *font_body = nullptr;
    lv_font_t *font_row = nullptr;
    lv_font_t *font_title = nullptr;
    lv_font_t *font_hero = nullptr;

    Wizard *wizard = nullptr;
    SDL_GameController *controllers[8] = {nullptr};
    int controller_count = 0;
    SDL_JoystickID primary_id = -1;
    SDL_Joystick *joysticks[8] = {nullptr};
    int joystick_count = 0;
    PadFamily pad_family = PadFamily::Xbox;
    int stick_x = 0, stick_y = 0;
    uint32_t stick_repeat_ms = 0;

    const char *shot_path = nullptr;
    uint32_t shot_due_ms = 0;
    bool shot_saved = false;
    uint32_t frames = 0;
    uint32_t start_ms = 0;
    uint32_t input_enable_ms = 0;
    struct TestKey { uint32_t due; int key; std::string text; int click_x = -1; int click_y = -1; };
    std::vector<TestKey> test_keys;
};

App g_app;
volatile sig_atomic_t g_signal = 0;

void on_signal(int sig)
{
    g_signal = sig;
    g_app.quit = true;
    g_app.exit_code = 128 + sig;
    InstallerCli::requestShutdown();
}

uint32_t lv_tick_cb(void)
{
    return SDL_GetTicks();
}

char *read_whole_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return nullptr;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return nullptr; }
    long len = ftell(f);
    if (len <= 0 || len > (64L * 1024L * 1024L)) { fclose(f); return nullptr; }
    rewind(f);
    char *data = (char *)malloc((size_t)len);
    if (!data) { fclose(f); return nullptr; }
    size_t got = fread(data, 1, (size_t)len, f);
    fclose(f);
    if (got != (size_t)len) { free(data); return nullptr; }
    if (out_len) *out_len = got;
    return data;
}

bool font_ext_ok(const char *name)
{
    size_t n = strlen(name);
    return (n > 4 && (!strcasecmp(name + n - 4, ".ttf") ||
                     !strcasecmp(name + n - 4, ".otf") ||
                     !strcasecmp(name + n - 4, ".ttc")));
}

void scan_font_dir(const char *dir, int depth, char *best, size_t best_sz)
{
    if (depth > 4) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            scan_font_dir(path, depth + 1, best, best_sz);
        } else if (S_ISREG(st.st_mode) && font_ext_ok(ent->d_name)) {
            int score = 1;
            if (strcasestr(ent->d_name, "TaijiCJK")) score = 100;
            else if (strcasestr(ent->d_name, "NotoSansCJK") ||
                     strcasestr(ent->d_name, "NotoSansSC") ||
                     strcasestr(ent->d_name, "wqy")) score = 80;
            else if (strcasestr(ent->d_name, "DejaVuSans")) score = 40;
            if (score > 0 && (!best[0] || score > 50)) {
                if (score >= 50 || !best[0]) {
                    snprintf(best, best_sz, "%s", path);
                    if (score == 100) { closedir(d); return; }
                }
            }
        }
    }
    closedir(d);
}

void load_font_data()
{
    const char *env = getenv("ARMDECK_INSTALL_GUI_FONT");
    if (!env || !*env) env = getenv("TAIJI_INSTALL_GUI_FONT");
    if (env && *env) {
        g_app.font_data = read_whole_file(env, &g_app.font_size);
    }
    if (!g_app.font_data) {
        const char *paths[] = {
            "/usr/share/armdeck-install-gui/TaijiCJK.ttf",
            TAIJI_INSTALL_GUI_BUILD_FONT,
            "/usr/share/taiji/assets/fonts/TaijiCJK.ttf",
            "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/noto/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/truetype/noto/NotoSansSC-Regular.ttf",
            "/usr/share/fonts/noto/NotoSansCJK-Regular.otf",
            "/usr/share/fonts/truetype/wqy/wqy-microhei.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
            "/usr/share/fonts/TTF/DejaVuSans.ttf",
            nullptr,
        };
        for (int i = 0; paths[i]; i++) {
            if (!*paths[i]) continue;
            if (access(paths[i], R_OK) != 0) continue;
            g_app.font_data = read_whole_file(paths[i], &g_app.font_size);
            if (g_app.font_data) break;
        }
    }
    if (!g_app.font_data) {
        static const char *roots[] = {"/usr/share/fonts", "/usr/local/share/fonts",
                                      "/usr/share/taiji/assets/fonts", nullptr};
        char best[PATH_MAX] = "";
        for (int i = 0; roots[i]; i++) scan_font_dir(roots[i], 0, best, sizeof(best));
        if (best[0]) g_app.font_data = read_whole_file(best, &g_app.font_size);
    }
    if (g_app.font_data)
        fprintf(stderr, "[armdeck-install-gui] font: %zu bytes\n", g_app.font_size);
    else
        fprintf(stderr, "[armdeck-install-gui] warning: no CJK font found\n");
}

lv_font_t *montserrat_for_px(int px)
{
    if (px <= 12) return (lv_font_t *)&lv_font_montserrat_12;
    if (px <= 14) return (lv_font_t *)&lv_font_montserrat_14;
    if (px <= 16) return (lv_font_t *)&lv_font_montserrat_16;
    if (px <= 20) return (lv_font_t *)&lv_font_montserrat_20;
    if (px <= 24) return (lv_font_t *)&lv_font_montserrat_24;
    if (px <= 28) return (lv_font_t *)&lv_font_montserrat_28;
    if (px <= 32) return (lv_font_t *)&lv_font_montserrat_32;
    if (px <= 40) return (lv_font_t *)&lv_font_montserrat_40;
    return (lv_font_t *)&lv_font_montserrat_48;
}

lv_font_t *make_font(int px)
{
    if (px < 10) px = 10;
    if (!g_app.font_data)
        return montserrat_for_px(px);
    lv_font_t *f = lv_tiny_ttf_create_data_ex(g_app.font_data, g_app.font_size, px,
                                              LV_FONT_KERNING_NONE, 512);
    return f ? f : montserrat_for_px(px);
}

void create_fonts(int w, int h)
{
    float sx = (float)w / 800.0f;
    float sy = (float)h / 720.0f;
    float s = sx < sy ? sx : sy;
    if (s < 0.60f) s = 0.60f;
    if (s > 2.4f) s = 2.4f;
    int small = (int)(20.0f * s + 0.5f);
    int body = (int)(24.0f * s + 0.5f);
    int row = (int)(25.0f * s + 0.5f);
    int title = (int)(37.0f * s + 0.5f);
    int hero = (int)(54.0f * s + 0.5f);
    if (small < 14) small = 14;
    if (body < 17) body = 17;
    if (row < 17) row = 17;
    if (title < 24) title = 24;
    if (hero < 34) hero = 34;
    g_app.font_small = make_font(small);
    g_app.font_body = make_font(body);
    g_app.font_row = make_font(row);
    g_app.font_title = make_font(title);
    g_app.font_hero = make_font(hero);
}

bool save_png_rgb(const char *path, const uint32_t *pixels, int w, int h)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "[armdeck-install-gui] screenshot: cannot open %s: %s\n",
                path, strerror(errno));
        return false;
    }
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png ? png_create_info_struct(png) : nullptr;
    if (!png || !info) {
        if (png) png_destroy_write_struct(&png, info ? &info : nullptr);
        fclose(f);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        fclose(f);
        return false;
    }
    png_init_io(png, f);
    png_set_IHDR(png, info, (png_uint_32)w, (png_uint_32)h, 8,
                 PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_set_compression_level(png, 3);
    png_write_info(png, info);
    uint8_t *row = (uint8_t *)malloc((size_t)w * 3u);
    if (!row) {
        png_destroy_write_struct(&png, &info);
        fclose(f);
        return false;
    }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t c = pixels[(size_t)y * (size_t)w + (size_t)x];
            row[x * 3 + 0] = (uint8_t)((c >> 16) & 0xFF);
            row[x * 3 + 1] = (uint8_t)((c >> 8) & 0xFF);
            row[x * 3 + 2] = (uint8_t)(c & 0xFF);
        }
        png_write_row(png, row);
    }
    free(row);
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    fclose(f);
    fprintf(stderr, "[armdeck-install-gui] screenshot: %s (%dx%d)\n", path, w, h);
    return true;
}

void flush_cb(lv_display_t *disp, const lv_area_t *, uint8_t *)
{
    g_app.dirty = true;
    lv_display_flush_ready(disp);
}

void pointer_read_cb(lv_indev_t *, lv_indev_data_t *data)
{
    data->point.x = g_app.pointer_valid ? g_app.pointer_x : 0;
    data->point.y = g_app.pointer_valid ? g_app.pointer_y : 0;
    if (g_app.pointer_latched) {
        g_app.pointer_latched = false;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        data->state = (g_app.pointer_valid && g_app.pointer_down)
                          ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    }
}

void present()
{
    if (!g_app.ren || !g_app.tex) return;
    if (g_app.dirty) {
        SDL_UpdateTexture(g_app.tex, nullptr, g_app.buf, g_app.w * 4);
        g_app.dirty = false;
    }
    SDL_SetRenderTarget(g_app.ren, nullptr);
    SDL_SetRenderDrawColor(g_app.ren, 0x0f, 0x11, 0x17, 0xFF);
    SDL_RenderClear(g_app.ren);
    SDL_RenderCopy(g_app.ren, g_app.tex, nullptr, nullptr);
    SDL_RenderPresent(g_app.ren);
    g_app.frames++;
}

bool setup_display(bool windowed)
{
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "[armdeck-install-gui] SDL_Init: %s\n", SDL_GetError());
        return false;
    }
    Uint32 flags = SDL_WINDOW_SHOWN;
    int want_w = 1280, want_h = 720;
    int env_w = 0, env_h = 0;
    if (const char *sz = getenv("ARMDECK_INSTALL_GUI_SIZE")) {
        if (sscanf(sz, "%dx%d", &env_w, &env_h) != 2) { env_w = env_h = 0; }
    }
    if (windowed) {
        if (env_w >= 640 && env_h >= 400) { want_w = env_w; want_h = env_h; }
    } else {
        flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
        SDL_DisplayMode dm;
        if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) {
            want_w = dm.w;
            want_h = dm.h;
        }
    }
    g_app.win = SDL_CreateWindow("ArmDeck 安装向导", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                 want_w, want_h, flags);
    if (!g_app.win) {
        fprintf(stderr, "[armdeck-install-gui] SDL_CreateWindow: %s\n", SDL_GetError());
        return false;
    }
    g_app.ren = SDL_CreateRenderer(g_app.win, -1,
                                   SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!g_app.ren) g_app.ren = SDL_CreateRenderer(g_app.win, -1, SDL_RENDERER_ACCELERATED);
    if (!g_app.ren) g_app.ren = SDL_CreateRenderer(g_app.win, -1, SDL_RENDERER_SOFTWARE);
    if (!g_app.ren) g_app.ren = SDL_CreateRenderer(g_app.win, -1, 0);
    if (!g_app.ren) {
        fprintf(stderr, "[armdeck-install-gui] SDL_CreateRenderer: %s\n", SDL_GetError());
        return false;
    }
    int ow = 0, oh = 0;
    if (SDL_GetRendererOutputSize(g_app.ren, &ow, &oh) != 0 || ow <= 0 || oh <= 0)
        SDL_GetWindowSize(g_app.win, &ow, &oh);
    if (windowed) {
        g_app.w = (env_w >= 640 && env_h >= 400) ? env_w : (ow > 0 ? ow : 1280);
        g_app.h = (env_w >= 640 && env_h >= 400) ? env_h : (oh > 0 ? oh : 720);
        if (env_w >= 640 && env_h >= 400) SDL_SetWindowSize(g_app.win, g_app.w, g_app.h);
    } else {
        g_app.w = ow > 0 ? ow : want_w;
        g_app.h = oh > 0 ? oh : want_h;
    }
    g_app.tex = SDL_CreateTexture(g_app.ren, SDL_PIXELFORMAT_ARGB8888,
                                  SDL_TEXTUREACCESS_STREAMING, g_app.w, g_app.h);
    if (!g_app.tex) {
        fprintf(stderr, "[armdeck-install-gui] SDL_CreateTexture: %s\n", SDL_GetError());
        return false;
    }
    SDL_SetTextureBlendMode(g_app.tex, SDL_BLENDMODE_NONE);
    size_t bytes = (size_t)g_app.w * (size_t)g_app.h * sizeof(uint32_t);
    g_app.buf = (uint32_t *)calloc(1, bytes);
    if (!g_app.buf) return false;

    lv_init();
    lv_tick_set_cb(lv_tick_cb);
    g_app.disp = lv_display_create(g_app.w, g_app.h);
    lv_display_set_color_format(g_app.disp, LV_COLOR_FORMAT_ARGB8888);
    lv_display_set_buffers(g_app.disp, g_app.buf, nullptr, (uint32_t)bytes,
                           LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(g_app.disp, flush_cb);
    lv_display_set_default(g_app.disp);

    g_app.pointer = lv_indev_create();
    lv_indev_set_type(g_app.pointer, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(g_app.pointer, pointer_read_cb);
    fprintf(stderr, "[armdeck-install-gui] display %dx%d windowed=%d\n",
            g_app.w, g_app.h, windowed ? 1 : 0);
    return true;
}

/* ── gamepad / joystick ──────────────────────────────────────────────────── */
PadFamily family_from_name(const char *name)
{
    if (!name) return PadFamily::Xbox;
    if (strcasestr(name, "playstation") || strcasestr(name, "dualsense") ||
        strcasestr(name, "dualshock") || strcasestr(name, "sony"))
        return PadFamily::PlayStation;
    if (strcasestr(name, "switch") || strcasestr(name, "nintendo") ||
        strcasestr(name, "joy-con") || strcasestr(name, "joycon"))
        return PadFamily::Switch;
    return PadFamily::Xbox;
}

PadFamily family_from_type(SDL_GameControllerType type)
{
    switch (type) {
        case SDL_CONTROLLER_TYPE_PS3:
        case SDL_CONTROLLER_TYPE_PS4:
        case SDL_CONTROLLER_TYPE_PS5:
            return PadFamily::PlayStation;
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO:
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
            return PadFamily::Switch;
        default:
            return PadFamily::Xbox;
    }
}

void apply_switch_pro_mapping(int device_index)
{
#if SDL_VERSION_ATLEAST(2, 0, 12)
    Uint16 vendor = SDL_JoystickGetDeviceVendor(device_index);
    Uint16 product = SDL_JoystickGetDeviceProduct(device_index);
    if (vendor != 0x057e || product != 0x2009) return;
    SDL_JoystickGUID guid = SDL_JoystickGetDeviceGUID(device_index);
    char gs[64] = {0};
    SDL_JoystickGetGUIDString(guid, gs, sizeof(gs));
    char map[768];
    snprintf(map, sizeof(map),
             "%s,Nintendo Switch Pro Controller,"
             "a:b0,b:b1,x:b3,y:b2,back:b8,start:b9,guide:b10,"
             "leftshoulder:b4,rightshoulder:b5,"
             "lefttrigger:b6,righttrigger:b7,"
             "leftstick:b11,rightstick:b12,"
             "leftx:a0,lefty:a1,rightx:a2,righty:a3,"
             "dpup:h0.1,dpleft:h0.8,dpdown:h0.4,dpright:h0.2",
             gs);
    SDL_GameControllerAddMapping(map);
#else
    (void)device_index;
#endif
}

bool controller_is_virtual_switch(SDL_GameController *c)
{
    if (!c) return false;
    const char *name = SDL_GameControllerName(c);
    if (name && (strcasestr(name, "Nintendo Switch Pro") || strcasestr(name, "Switch Pro")))
        return true;
    SDL_Joystick *j = SDL_GameControllerGetJoystick(c);
    return j && SDL_JoystickGetVendor(j) == 0x057e && SDL_JoystickGetProduct(j) == 0x2009;
}

void recompute_pad_family()
{
    PadFamily f = PadFamily::Xbox;
    bool found = false;
    for (int i = 0; i < g_app.controller_count; i++) {
        PadFamily cf = family_from_type(SDL_GameControllerGetType(g_app.controllers[i]));
        if (cf != PadFamily::Xbox) { f = cf; found = true; break; }
    }
    if (!found) {
        for (int i = 0; i < g_app.controller_count; i++) {
            PadFamily cf = family_from_name(SDL_GameControllerName(g_app.controllers[i]));
            if (cf != PadFamily::Xbox) { f = cf; found = true; break; }
        }
    }
    if (!found) {
        for (int i = 0; i < g_app.joystick_count; i++) {
            PadFamily cf = family_from_name(SDL_JoystickName(g_app.joysticks[i]));
            if (cf != PadFamily::Xbox) { f = cf; found = true; break; }
        }
    }
    g_app.pad_family = f;
    if (g_app.wizard) {
        g_app.wizard->setPadFamily(f);
        std::string pad_name;
        for (int i = 0; i < g_app.controller_count; i++) {
            SDL_Joystick *j = SDL_GameControllerGetJoystick(g_app.controllers[i]);
            bool primary = g_app.primary_id < 0 ||
                           (j && SDL_JoystickInstanceID(j) == g_app.primary_id);
            if (!primary) continue;
            const char *n = SDL_GameControllerName(g_app.controllers[i]);
            if (n && *n) pad_name = n;
            if (primary && !pad_name.empty()) break;
        }
        if (pad_name.empty() && g_app.controller_count == 0) {
            for (int i = 0; i < g_app.joystick_count; i++) {
                const char *n = SDL_JoystickName(g_app.joysticks[i]);
                if (n && *n) { pad_name = n; break; }
            }
        }
        g_app.wizard->setControllerInfo(!pad_name.empty(), pad_name);
    }
}

void select_primary_controller()
{
    int primary = -1;
    for (int i = 0; i < g_app.controller_count; i++)
        if (controller_is_virtual_switch(g_app.controllers[i])) { primary = i; break; }
    if (primary < 0 && g_app.controller_count > 0) primary = 0;
    g_app.primary_id = -1;
    if (primary >= 0) {
        SDL_Joystick *j = SDL_GameControllerGetJoystick(g_app.controllers[primary]);
        if (j) g_app.primary_id = SDL_JoystickInstanceID(j);
    }
}

void add_controller(int dev)
{
    if (g_app.controller_count >= 8) return;
    apply_switch_pro_mapping(dev);
    if (!SDL_IsGameController(dev)) return;
    SDL_GameController *c = SDL_GameControllerOpen(dev);
    if (!c) return;
    g_app.controllers[g_app.controller_count++] = c;
    select_primary_controller();
    recompute_pad_family();
}

void remove_controller(SDL_JoystickID id)
{
    for (int i = 0; i < g_app.controller_count; i++) {
        SDL_Joystick *j = SDL_GameControllerGetJoystick(g_app.controllers[i]);
        if (j && SDL_JoystickInstanceID(j) == id) {
            SDL_GameControllerClose(g_app.controllers[i]);
            for (int k = i; k + 1 < g_app.controller_count; k++)
                g_app.controllers[k] = g_app.controllers[k + 1];
            g_app.controller_count--;
            break;
        }
    }
    select_primary_controller();
    recompute_pad_family();
}

void add_joystick(int dev)
{
    if (g_app.joystick_count >= 8) return;
    if (SDL_IsGameController(dev)) return;
    SDL_Joystick *j = SDL_JoystickOpen(dev);
    if (!j) return;
    g_app.joysticks[g_app.joystick_count++] = j;
    recompute_pad_family();
}

void remove_joystick(SDL_JoystickID id)
{
    for (int i = 0; i < g_app.joystick_count; i++) {
        if (SDL_JoystickInstanceID(g_app.joysticks[i]) == id) {
            SDL_JoystickClose(g_app.joysticks[i]);
            for (int k = i; k + 1 < g_app.joystick_count; k++)
                g_app.joysticks[k] = g_app.joysticks[k + 1];
            g_app.joystick_count--;
            break;
        }
    }
    recompute_pad_family();
}

void input_key(Wizard::Key k)
{
    if (!g_app.wizard) return;
    if (SDL_GetTicks() < g_app.input_enable_ms) return;
    g_app.wizard->onKey((int)k);
}

void controller_button(SDL_GameControllerButton b)
{
    bool sw = g_app.pad_family == PadFamily::Switch;
    if (b == SDL_CONTROLLER_BUTTON_DPAD_UP) input_key(Wizard::K_UP);
    else if (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN) input_key(Wizard::K_DOWN);
    else if (b == SDL_CONTROLLER_BUTTON_DPAD_LEFT) input_key(Wizard::K_LEFT);
    else if (b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) input_key(Wizard::K_RIGHT);
    else if (b == (sw ? SDL_CONTROLLER_BUTTON_B : SDL_CONTROLLER_BUTTON_A)) input_key(Wizard::K_OK);
    else if (b == (sw ? SDL_CONTROLLER_BUTTON_A : SDL_CONTROLLER_BUTTON_B)) input_key(Wizard::K_BACK);
    else if (b == SDL_CONTROLLER_BUTTON_START) input_key(Wizard::K_OK);
    else if (b == SDL_CONTROLLER_BUTTON_BACK) input_key(Wizard::K_BACK);
}

bool controller_managed_id(SDL_JoystickID id)
{
    for (int i = 0; i < g_app.controller_count; i++) {
        SDL_Joystick *j = SDL_GameControllerGetJoystick(g_app.controllers[i]);
        if (j && SDL_JoystickInstanceID(j) == id) return true;
    }
    return false;
}

void raw_joystick_button(int b)
{
    bool sw = g_app.pad_family == PadFamily::Switch;
    // Raw fallback: 0/south, 1/east, 2/north, 3/west usually.
    if (b == 0) input_key(sw ? Wizard::K_BACK : Wizard::K_OK);
    else if (b == 1) input_key(sw ? Wizard::K_OK : Wizard::K_BACK);
    else if (b == 11) input_key(Wizard::K_UP);
    else if (b == 12) input_key(Wizard::K_DOWN);
    else if (b == 13) input_key(Wizard::K_LEFT);
    else if (b == 14) input_key(Wizard::K_RIGHT);
}

void poll_stick(uint32_t now)
{
    int dx = 0, dy = 0;
    if (g_app.controller_count > 0) {
        SDL_GameController *c = g_app.controllers[0];
        if (g_app.primary_id >= 0) {
            for (int i = 0; i < g_app.controller_count; i++) {
                SDL_Joystick *j = SDL_GameControllerGetJoystick(g_app.controllers[i]);
                if (j && SDL_JoystickInstanceID(j) == g_app.primary_id) {
                    c = g_app.controllers[i];
                    break;
                }
            }
        }
        int ax = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX);
        int ay = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY);
        if (ax < -16000) dx = -1; else if (ax > 16000) dx = 1;
        if (ay < -16000) dy = -1; else if (ay > 16000) dy = 1;
    } else if (g_app.joystick_count > 0) {
        SDL_Joystick *j = g_app.joysticks[0];
        int ax = SDL_JoystickGetAxis(j, 0);
        int ay = SDL_JoystickGetAxis(j, 1);
        if (ax < -16000) dx = -1; else if (ax > 16000) dx = 1;
        if (ay < -16000) dy = -1; else if (ay > 16000) dy = 1;
    }
    if (dx != g_app.stick_x || dy != g_app.stick_y) {
        g_app.stick_x = dx;
        g_app.stick_y = dy;
        if (dx || dy) {
            if (dy) input_key(dy < 0 ? Wizard::K_UP : Wizard::K_DOWN);
            else input_key(dx < 0 ? Wizard::K_LEFT : Wizard::K_RIGHT);
            g_app.stick_repeat_ms = now + 260;
        }
    } else if ((dx || dy) && (int32_t)(now - g_app.stick_repeat_ms) >= 0) {
        if (dy) input_key(dy < 0 ? Wizard::K_UP : Wizard::K_DOWN);
        else input_key(dx < 0 ? Wizard::K_LEFT : Wizard::K_RIGHT);
        g_app.stick_repeat_ms = now + 130;
    }
}

void handle_keydown(const SDL_KeyboardEvent &ev)
{
    if (SDL_GetTicks() < g_app.input_enable_ms) return;
    SDL_Keycode k = ev.keysym.sym;
    if (g_app.wizard) {
        if (k == SDLK_UP) input_key(Wizard::K_UP);
        else if (k == SDLK_DOWN) input_key(Wizard::K_DOWN);
        else if (k == SDLK_LEFT) input_key(Wizard::K_LEFT);
        else if (k == SDLK_RIGHT) input_key(Wizard::K_RIGHT);
        else if (k == SDLK_RETURN || k == SDLK_KP_ENTER) input_key(Wizard::K_OK);
        else if (k == SDLK_ESCAPE) input_key(Wizard::K_BACK);
        else if (k == SDLK_BACKSPACE) input_key(Wizard::K_BACKSPACE);
        else if (k == SDLK_a && (ev.keysym.mod & KMOD_CTRL)) input_key(Wizard::K_OK);
    }
}

void handle_events()
{
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
            case SDL_QUIT:
                g_app.quit = true;
                break;
            case SDL_MOUSEMOTION:
                if (SDL_GetTicks() < g_app.input_enable_ms) {
                    g_app.pointer_down = false;
                    g_app.pointer_latched = false;
                    break;
                }
                g_app.pointer_x = ev.motion.x;
                g_app.pointer_y = ev.motion.y;
                g_app.pointer_valid = true;
                break;
            case SDL_MOUSEBUTTONDOWN:
                if (SDL_GetTicks() < g_app.input_enable_ms) {
                    g_app.pointer_down = false;
                    g_app.pointer_latched = false;
                    break;
                }
                if (ev.button.button == SDL_BUTTON_LEFT) {
                    g_app.pointer_x = ev.button.x;
                    g_app.pointer_y = ev.button.y;
                    g_app.pointer_valid = true;
                    g_app.pointer_down = true;
                    g_app.pointer_latched = true;
                }
                break;
            case SDL_MOUSEWHEEL:
                if (ev.wheel.y > 0) input_key(Wizard::K_UP);
                else if (ev.wheel.y < 0) input_key(Wizard::K_DOWN);
                break;
            case SDL_MOUSEBUTTONUP:
                if (SDL_GetTicks() < g_app.input_enable_ms) {
                    g_app.pointer_down = false;
                    g_app.pointer_latched = false;
                    break;
                }
                if (ev.button.button == SDL_BUTTON_LEFT) {
                    g_app.pointer_x = ev.button.x;
                    g_app.pointer_y = ev.button.y;
                    g_app.pointer_down = false;
                }
                break;
            case SDL_FINGERDOWN:
            case SDL_FINGERMOTION:
            case SDL_FINGERUP: {
                if (SDL_GetTicks() < g_app.input_enable_ms) {
                    g_app.pointer_down = false;
                    g_app.pointer_latched = false;
                    break;
                }
                int wx = (int)(ev.tfinger.x * (float)g_app.w + 0.5f);
                int wy = (int)(ev.tfinger.y * (float)g_app.h + 0.5f);
                g_app.pointer_x = std::max(0, std::min(g_app.w - 1, wx));
                g_app.pointer_y = std::max(0, std::min(g_app.h - 1, wy));
                g_app.pointer_valid = true;
                if (ev.type == SDL_FINGERDOWN) {
                    g_app.pointer_down = true;
                    g_app.pointer_latched = true;
                } else if (ev.type == SDL_FINGERUP) {
                    g_app.pointer_down = false;
                }
                break;
            }
            case SDL_KEYDOWN:
                if (!ev.key.repeat) handle_keydown(ev.key);
                else if (ev.key.keysym.sym == SDLK_UP || ev.key.keysym.sym == SDLK_DOWN ||
                         ev.key.keysym.sym == SDLK_LEFT || ev.key.keysym.sym == SDLK_RIGHT ||
                         ev.key.keysym.sym == SDLK_BACKSPACE) handle_keydown(ev.key);
                break;
            case SDL_TEXTINPUT:
                if (g_app.wizard && SDL_GetTicks() >= g_app.input_enable_ms)
                    g_app.wizard->textInput(ev.text.text);
                break;
            case SDL_CONTROLLERDEVICEADDED:
                add_controller(ev.cdevice.which);
                break;
            case SDL_CONTROLLERDEVICEREMOVED:
                remove_controller(ev.cdevice.which);
                break;
            case SDL_JOYDEVICEADDED:
                add_joystick(ev.jdevice.which);
                break;
            case SDL_JOYDEVICEREMOVED:
                remove_joystick(ev.jdevice.which);
                break;
            case SDL_CONTROLLERBUTTONDOWN: {
                if (g_app.primary_id >= 0 && ev.cbutton.which != g_app.primary_id) break;
                if (ev.cbutton.button != SDL_CONTROLLER_BUTTON_INVALID)
                    controller_button((SDL_GameControllerButton)ev.cbutton.button);
                break;
            }
            case SDL_JOYBUTTONDOWN:
                if (controller_managed_id(ev.jbutton.which)) break;
                raw_joystick_button(ev.jbutton.button);
                break;
            case SDL_JOYHATMOTION: {
                if (controller_managed_id(ev.jhat.which)) break;
                Uint8 h = ev.jhat.value;
                if (h & SDL_HAT_UP) input_key(Wizard::K_UP);
                else if (h & SDL_HAT_DOWN) input_key(Wizard::K_DOWN);
                else if (h & SDL_HAT_LEFT) input_key(Wizard::K_LEFT);
                else if (h & SDL_HAT_RIGHT) input_key(Wizard::K_RIGHT);
                break;
            }
            default:
                break;
        }
    }
}

void parse_test_keys(const char *spec)
{
    if (!spec || !*spec) return;
    size_t t0 = SDL_GetTicks();
    std::string s(spec);
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t comma = s.find(',', pos);
        std::string item = s.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        if (!item.empty()) {
            size_t colon = item.find(':');
            if (colon != std::string::npos) {
                uint32_t delay = (uint32_t)strtoul(item.substr(0, colon).c_str(), nullptr, 10);
                std::string act = item.substr(colon + 1);
                App::TestKey tk;
                tk.due = t0 + delay;
                tk.key = 0;
                tk.text.clear();
                if (act == "ok") tk.key = Wizard::K_OK;
                else if (act == "back") tk.key = Wizard::K_BACK;
                else if (act == "up") tk.key = Wizard::K_UP;
                else if (act == "down") tk.key = Wizard::K_DOWN;
                else if (act == "left") tk.key = Wizard::K_LEFT;
                else if (act == "right") tk.key = Wizard::K_RIGHT;
                else if (act == "bs") tk.key = Wizard::K_BACKSPACE;
                else if (act.rfind("text=", 0) == 0) tk.text = act.substr(5);
                else if (act.rfind("click=", 0) == 0) {
                    int cx = 0, cy = 0;
                    if (sscanf(act.c_str() + 6, "%dx%d", &cx, &cy) == 2) {
                        tk.click_x = cx; tk.click_y = cy;
                    }
                }
                if (tk.key || !tk.text.empty() || tk.click_x >= 0) g_app.test_keys.push_back(tk);
            }
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    std::sort(g_app.test_keys.begin(), g_app.test_keys.end(),
              [](const App::TestKey &a, const App::TestKey &b) { return a.due < b.due; });
}

void process_test_keys()
{
    if (g_app.test_keys.empty() || !g_app.wizard) return;
    uint32_t now = SDL_GetTicks();
    size_t used = 0;
    for (auto &tk : g_app.test_keys) {
        if ((int32_t)(now - tk.due) < 0) break;
        if (tk.click_x >= 0) {
            SDL_Event me;
            memset(&me, 0, sizeof(me));
            me.type = SDL_MOUSEMOTION;
            me.motion.x = tk.click_x; me.motion.y = tk.click_y;
            SDL_PushEvent(&me);
            memset(&me, 0, sizeof(me));
            me.type = SDL_MOUSEBUTTONDOWN;
            me.button.button = SDL_BUTTON_LEFT;
            me.button.x = tk.click_x; me.button.y = tk.click_y;
            SDL_PushEvent(&me);
            memset(&me, 0, sizeof(me));
            me.type = SDL_MOUSEBUTTONUP;
            me.button.button = SDL_BUTTON_LEFT;
            me.button.x = tk.click_x; me.button.y = tk.click_y;
            SDL_PushEvent(&me);
        } else if (!tk.text.empty()) g_app.wizard->textInput(tk.text.c_str());
        else if (tk.key) g_app.wizard->onKey(tk.key);
        used++;
    }
    if (used) g_app.test_keys.erase(g_app.test_keys.begin(), g_app.test_keys.begin() + (long)used);
}

int acquire_lock()
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    char path[PATH_MAX];
    if (runtime && *runtime)
        snprintf(path, sizeof(path), "%s/armdeck-install-gui.lock", runtime);
    else
        snprintf(path, sizeof(path), "/tmp/armdeck-install-gui.lock");
    int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        fprintf(stderr, "[armdeck-install-gui] another instance is running\n");
        return -2;
    }
    if (ftruncate(fd, 0) == 0) {
        char b[32];
        int n = snprintf(b, sizeof(b), "%ld\n", (long)getpid());
        ssize_t w = write(fd, b, (size_t)n);
        (void)w;
    }
    return fd;
}

void print_help()
{
    printf("用法: armdeck-install-gui [--windowed] [--screenshot PATH]\n"
           "\n"
           "环境变量：\n"
           "  ARMDECK_INSTALL_GUI_WINDOWED=1   以 1280x720 窗口运行\n"
           "  ARMDECK_INSTALL_GUI_SCREENSHOT=  截图保存路径（PNG）\n"
           "  ARMDECK_INSTALL_GUI_FONT=        指定 CJK 字体文件\n"
           "  ARMDECK_INSTALL_BIN=             安装器路径\n"
           "  ARMDECK_INSTALL_NO_SUDO=1        不通过 sudo 调用安装器\n");
}

} // namespace

int main(int argc, char **argv)
{
    bool windowed = false;
    const char *shot = nullptr;
    if (const char *e = getenv("ARMDECK_INSTALL_GUI_WINDOWED")) if (*e && strcmp(e, "0")) windowed = true;
    if (const char *e = getenv("ARMDECK_INSTALL_GUI_SCREENSHOT")) if (*e) shot = e;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { print_help(); return 0; }
        if (!strcmp(argv[i], "--version") || !strcmp(argv[i], "-v")) {
            printf("armdeck-install-gui %s\n", ARMDECK_INSTALL_GUI_VERSION);
            return 0;
        }
        if (!strcmp(argv[i], "--windowed")) windowed = true;
        else if (!strcmp(argv[i], "--screenshot") && i + 1 < argc) shot = argv[++i];
        else if (!strncmp(argv[i], "--screenshot=", 13)) shot = argv[i] + 13;
    }

    int lock_fd = acquire_lock();
    if (lock_fd == -2) return 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);

    if (!setup_display(windowed)) {
        if (lock_fd >= 0) close(lock_fd);
        return 1;
    }
    load_font_data();
    create_fonts(g_app.w, g_app.h);

    g_app.wizard = new Wizard(g_app.w, g_app.h, g_app.font_small, g_app.font_body,
                              g_app.font_row, g_app.font_title, g_app.font_hero);
    g_app.wizard->setQuitCallback([]() { g_app.quit = true; });
    g_app.wizard->build();
    g_app.wizard->setPadFamily(g_app.pad_family);

    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        add_controller(i);
        add_joystick(i);
    }

    g_app.start_ms = SDL_GetTicks();
    g_app.input_enable_ms = g_app.start_ms + 150;
    g_app.shot_path = shot;
    parse_test_keys(getenv("ARMDECK_INSTALL_GUI_TEST_KEYS"));
    uint32_t shot_delay = 900;
    if (const char *d = getenv("ARMDECK_INSTALL_GUI_SCREENSHOT_DELAY_MS")) {
        int v = atoi(d);
        if (v >= 0) shot_delay = (uint32_t)v;
    }
    g_app.shot_due_ms = g_app.start_ms + shot_delay;
    int auto_exit_ms = 0;
    if (const char *q = getenv("ARMDECK_INSTALL_GUI_AUTOEXIT_MS")) auto_exit_ms = atoi(q);

    uint32_t last_frame = 0;
    while (!g_app.quit && !g_signal) {
        uint32_t now = SDL_GetTicks();
        handle_events();
        process_test_keys();
        poll_stick(now);
        if (g_app.wizard) g_app.wizard->tick();

        uint32_t wait = lv_timer_handler();
        if (wait == LV_NO_TIMER_READY || wait > 10) wait = 10;
        if (wait < 2) wait = 2;

        now = SDL_GetTicks();
        if (g_app.dirty || now - last_frame >= 16) {
            present();
            last_frame = now;
        }
        if (g_app.shot_path && !g_app.shot_saved && g_app.frames >= 3 &&
            (int32_t)(now - g_app.shot_due_ms) >= 0) {
            g_app.shot_saved = save_png_rgb(g_app.shot_path, g_app.buf, g_app.w, g_app.h);
        }
        if (auto_exit_ms > 0 && (int32_t)(now - g_app.start_ms) >= auto_exit_ms) {
            if (!g_app.shot_path || g_app.shot_saved) break;
        }
        if (wait > 0) SDL_Delay(wait);
    }

    if (g_app.wizard) { delete g_app.wizard; g_app.wizard = nullptr; }
    if (lock_fd >= 0) close(lock_fd);
    for (int i = 0; i < g_app.controller_count; i++) SDL_GameControllerClose(g_app.controllers[i]);
    for (int i = 0; i < g_app.joystick_count; i++) SDL_JoystickClose(g_app.joysticks[i]);
    if (g_app.ren) SDL_DestroyRenderer(g_app.ren);
    if (g_app.win) SDL_DestroyWindow(g_app.win);
    SDL_Quit();
    return g_app.exit_code;
}
