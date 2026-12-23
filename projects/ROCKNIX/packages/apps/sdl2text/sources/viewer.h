// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2026-present ROCKNIX (https://github.com/ROCKNIX)

#pragma once

#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <csignal>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

struct Viewer {
    SDL_Renderer* ren;
    TTF_Font* font;
    SDL_GameController*& pad;
    int w, h;
};

using HelpRows = std::vector<std::pair<std::string, std::string>>;

extern volatile sig_atomic_t g_quitSignal;

std::filesystem::path get_config_dir();
void draw_counter(SDL_Renderer* ren, TTF_Font* font, int winW, int winH, const std::string& text);
void draw_help(SDL_Renderer* ren, TTF_Font* font, int winW, int winH, const HelpRows& rows);

bool is_pdf(const std::filesystem::path& path);
int run_pdf_viewer(const Viewer& v, const std::string& pdf);
