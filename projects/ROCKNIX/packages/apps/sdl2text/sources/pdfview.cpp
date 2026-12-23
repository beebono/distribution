// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2026-present ROCKNIX (https://github.com/ROCKNIX)

#include "viewer.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <spawn.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

// -------------------- Poppler helpers --------------------
// Arguments are passed directly rather than through a shell, so any filename works.
static bool run_capture(const std::vector<std::string>& args, std::string& out) {
    out.clear();
    int fds[2];
    if(pipe2(fds, O_CLOEXEC) != 0) return false;

    std::vector<char*> argv;
    for(const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    pid_t pid;
    int err = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(fds[1]);
    if(err != 0) { close(fds[0]); return false; }

    char buf[65536];
    ssize_t n;
    while((n = read(fds[0], buf, sizeof(buf))) != 0) {
        if(n > 0) out.append(buf, n);
        else if(errno != EINTR) break;
    }
    close(fds[0]);

    int status = 0;
    while(waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
    return n == 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int get_page_count(const std::string& pdf) {
    std::string out;
    if(!run_capture({"pdfinfo", pdf}, out)) return 0;
    size_t pos = out.rfind("\nPages:");
    int pages = 0;
    if(pos == std::string::npos || sscanf(out.c_str() + pos, " Pages: %d", &pages) != 1) return 0;
    return pages;
}

// Render one page with its longest side at longSide pixels.
static SDL_Texture* render_page(SDL_Renderer* ren, const std::string& pdf, int page, int longSide) {
    std::string num = std::to_string(page), ppm;
    if(!run_capture({"pdftoppm", "-f", num, "-l", num, "-scale-to", std::to_string(longSide), pdf}, ppm))
        return nullptr;

    int w = 0, h = 0, header = 0;
    if(sscanf(ppm.c_str(), "P6 %d %d 255%n", &w, &h, &header) != 2 || header == 0 || w < 1 || h < 1) return nullptr;
    ++header;   // single whitespace byte before the pixels
    if(ppm.size() < header + (size_t)w * h * 3) return nullptr;

    SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormatFrom(&ppm[header], w, h, 24, w * 3, SDL_PIXELFORMAT_RGB24);
    if(!surf) return nullptr;
    SDL_Texture* tex = SDL_CreateTextureFromSurface(ren, surf);
    SDL_FreeSurface(surf);
    if(tex) SDL_SetTextureScaleMode(tex, SDL_ScaleModeLinear);
    return tex;
}

// -------------------- Saved pages --------------------
struct PdfConfig { int page = 1; uintmax_t fileSize = 0; int pageCount = 0; };

static std::filesystem::path get_pdf_config_file() { return get_config_dir() / "pdf.conf"; }

static std::map<std::string, PdfConfig> load_pdf_config() {
    std::map<std::string, PdfConfig> cfg;
    std::ifstream f(get_pdf_config_file());
    std::string line;
    while(std::getline(f, line)) {
        size_t sep = line.rfind('=');
        if(sep == std::string::npos) continue;
        PdfConfig c;
        unsigned long long size = 0;
        if(sscanf(line.c_str() + sep + 1, "%d|%llu|%d", &c.page, &size, &c.pageCount) != 3) continue;
        c.fileSize = size;
        cfg[line.substr(0, sep)] = c;
    }
    return cfg;
}

static void save_pdf_config(const std::map<std::string, PdfConfig>& cfg) {
    std::ofstream f(get_pdf_config_file());
    for(const auto& [k, c] : cfg)
        f << k << "=" << c.page << "|" << c.fileSize << "|" << c.pageCount << "\n";
}

// -------------------- Viewer --------------------
bool is_pdf(const std::filesystem::path& path) {
    return strcasecmp(path.extension().c_str(), ".pdf") == 0;
}

int run_pdf_viewer(const Viewer& v, const std::string& pdf) {
    const float ZOOM_LEVELS[] = {1.0f, 1.25f, 1.5f, 1.75f, 2.0f, 2.5f, 3.0f};
    const int ZOOM_COUNT = std::size(ZOOM_LEVELS);
    const int SKIP_PAGES = 5, AXIS_DEADZONE = 8000;
    const Uint32 SKIP_DELAY = 400, SKIP_INTERVAL = 350, COUNTER_TIME = 1500, SHARPEN_DELAY = 250;

    int pageCount = get_page_count(pdf);
    if(pageCount < 1) { std::cerr << "Failed to read PDF\n"; return 1; }

    std::error_code ec;
    uintmax_t fileSize = std::filesystem::file_size(pdf, ec);
    auto cfg = load_pdf_config();
    int page = 1;
    auto saved = cfg.find(pdf);
    if(saved != cfg.end() && saved->second.fileSize == fileSize && saved->second.pageCount == pageCount)
        page = std::clamp(saved->second.page, 1, pageCount);

    TTF_SetFontSize(v.font, std::clamp(v.h / 24, 16, 64));

    SDL_RendererInfo info;
    int maxSide = 4096;
    if(SDL_GetRendererInfo(v.ren, &info) == 0 && info.max_texture_width > 0)
        maxSide = std::min({maxSide, info.max_texture_width, info.max_texture_height});

    SDL_Texture* tex = nullptr;
    int texW = 0, texH = 0, renderedSide = 0, zoomIndex = 0;
    float panX = 0, panY = 0;
    Uint32 counterUntil = 0, zoomedAt = 0;

    auto renderAt = [&](int side) {
        renderedSide = std::min(side, maxSide);
        SDL_Texture* next = render_page(v.ren, pdf, page, renderedSide);
        if(!next) { std::cerr << "Failed to render page " << page << "\n"; return; }
        if(tex) SDL_DestroyTexture(tex);
        tex = next;
        SDL_QueryTexture(tex, nullptr, nullptr, &texW, &texH);
    };

    auto loadPage = [&]() {
        if(tex) SDL_DestroyTexture(tex);
        tex = nullptr;
        renderAt(std::max(v.w, v.h));
        // Start at the top left of the page; the draw step clamps this to the page edge
        panX = 1e6f;
        panY = 1e6f;
        counterUntil = SDL_GetTicks() + COUNTER_TIME;
    };

    auto setZoom = [&](int index) {
        index = std::clamp(index, 0, ZOOM_COUNT - 1);
        float ratio = ZOOM_LEVELS[index] / ZOOM_LEVELS[zoomIndex];
        panX *= ratio;
        panY *= ratio;
        zoomIndex = index;
        zoomedAt = SDL_GetTicks();
    };

    // L1/R1 pick a target page while held; it is only rendered on release
    int turnDir = 0, targetPage = page;
    Uint32 nextSkip = 0;
    bool running = true, showHelp = false;

    loadPage();
    if(!tex) return 1;

    Uint32 lastTick = SDL_GetTicks();
    while(running && !g_quitSignal) {
        SDL_Event e;
        while(SDL_PollEvent(&e)) {
            if(e.type == SDL_QUIT) running = false;

            if(e.type == SDL_CONTROLLERDEVICEADDED && !v.pad) v.pad = SDL_GameControllerOpen(e.cdevice.which);
            if(e.type == SDL_CONTROLLERDEVICEREMOVED && v.pad &&
               e.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(v.pad))) {
                SDL_GameControllerClose(v.pad);
                v.pad = nullptr;
                turnDir = 0;
            }

            if(e.type == SDL_CONTROLLERBUTTONDOWN) {
                int button = e.cbutton.button;
                if(button == SDL_CONTROLLER_BUTTON_BACK) { showHelp = !showHelp; turnDir = 0; }
                else if(button == SDL_CONTROLLER_BUTTON_A || button == SDL_CONTROLLER_BUTTON_B) running = false;
                else if(!showHelp) switch(button) {
                    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
                    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
                        turnDir = button == SDL_CONTROLLER_BUTTON_LEFTSHOULDER ? -1 : 1;
                        targetPage = std::clamp(page + turnDir, 1, pageCount);
                        nextSkip = SDL_GetTicks() + SKIP_DELAY;
                        break;
                    case SDL_CONTROLLER_BUTTON_X: setZoom(zoomIndex - 1); break;
                    case SDL_CONTROLLER_BUTTON_Y: setZoom(zoomIndex + 1); break;
                    case SDL_CONTROLLER_BUTTON_START: setZoom(0); break;
                }
            }

            if(e.type == SDL_CONTROLLERBUTTONUP && turnDir != 0 &&
               e.cbutton.button == (turnDir < 0 ? SDL_CONTROLLER_BUTTON_LEFTSHOULDER : SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) {
                turnDir = 0;
                if(targetPage != page) { page = targetPage; loadPage(); }
            }

            if(e.type == SDL_FINGERMOTION && !showHelp) {
                panX += e.tfinger.dx * v.w;
                panY += e.tfinger.dy * v.h;
            }
        }

        Uint32 now = SDL_GetTicks();
        // Capped so a slow page render doesn't turn into one huge pan step
        float dt = std::min(now - lastTick, 50u) / 1000.0f;
        lastTick = now;

        if(turnDir != 0 && SDL_TICKS_PASSED(now, nextSkip)) {
            targetPage = std::clamp(targetPage + turnDir * SKIP_PAGES, 1, pageCount);
            nextSkip = now + SKIP_INTERVAL;
        }

        if(v.pad && !showHelp) {
            auto held = [&](SDL_GameControllerButton b) { return (float)SDL_GameControllerGetButton(v.pad, b); };
            auto axis = [&](SDL_GameControllerAxis a) {
                int raw = SDL_GameControllerGetAxis(v.pad, a);
                return std::abs(raw) > AXIS_DEADZONE ? raw / 32767.0f : 0.0f;
            };
            float x = held(SDL_CONTROLLER_BUTTON_DPAD_RIGHT) - held(SDL_CONTROLLER_BUTTON_DPAD_LEFT)
                    + axis(SDL_CONTROLLER_AXIS_LEFTX) + axis(SDL_CONTROLLER_AXIS_RIGHTX);
            float y = held(SDL_CONTROLLER_BUTTON_DPAD_DOWN) - held(SDL_CONTROLLER_BUTTON_DPAD_UP)
                    + axis(SDL_CONTROLLER_AXIS_LEFTY) + axis(SDL_CONTROLLER_AXIS_RIGHTY);
            panX -= std::clamp(x, -1.0f, 1.0f) * v.h * dt;
            panY -= std::clamp(y, -1.0f, 1.0f) * v.h * dt;
        }

        SDL_SetRenderDrawColor(v.ren, 0, 0, 0, 255);
        SDL_RenderClear(v.ren);

        if(tex) {
            float scale = std::min((float)v.w / texW, (float)v.h / texH) * ZOOM_LEVELS[zoomIndex];
            float drawW = texW * scale, drawH = texH * scale;

            // Re-render at the zoomed size once the zoom level settles
            int wantedSide = std::min((int)std::max(drawW, drawH), maxSide);
            if(wantedSide > renderedSide && now - zoomedAt >= SHARPEN_DELAY) renderAt(wantedSide);

            float maxPanX = std::max(0.0f, (drawW - v.w) / 2), maxPanY = std::max(0.0f, (drawH - v.h) / 2);
            panX = std::clamp(panX, -maxPanX, maxPanX);
            panY = std::clamp(panY, -maxPanY, maxPanY);
            SDL_FRect dst = {(v.w - drawW) / 2 + panX, (v.h - drawH) / 2 + panY, drawW, drawH};
            SDL_RenderCopyF(v.ren, tex, nullptr, &dst);
        }

        if(showHelp) {
            draw_help(v.ren, v.font, v.w, v.h, {
                {"SELECT", "Toggle Help Screen"},
                {"STICK / DPAD", "Pan when zoomed"},
                {"L1 / R1", "Previous / Next Page"},
                {"L1 / R1 HOLD", "Skip 5 Pages"},
                {"X / Y", "Zoom Out / In"},
                {"START", "Reset Zoom"},
                {"TOUCHSCREEN", "Pan when zoomed"},
                {"A / B", "Exit"}
            });
        } else if(turnDir != 0 || !tex || !SDL_TICKS_PASSED(now, counterUntil)) {
            std::string text = std::to_string(turnDir != 0 ? targetPage : page) + "/" + std::to_string(pageCount);
            draw_counter(v.ren, v.font, v.w, v.h, tex ? text : "Failed to render page " + text);
        }

        SDL_RenderPresent(v.ren);
        SDL_Delay(16);
    }

    cfg[pdf] = {page, fileSize, pageCount};
    save_pdf_config(cfg);
    if(tex) SDL_DestroyTexture(tex);
    return 0;
}
