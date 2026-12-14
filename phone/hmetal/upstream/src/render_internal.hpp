// Internal helpers shared between render_encode.cpp and render.cpp (GPU-38).
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <utility>

#include "hakios-metal/render.hpp"

namespace hakios::metal::render {

inline std::string n(uint64_t v) { return std::to_string(v); }

inline bool refuse(std::string* why, const std::string& text) {
    if (why != nullptr) *why = text;
    return false;
}

inline uint32_t alignUp(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

struct Attachment {
    const Texture* texture;
    uint32_t level;
    LoadAction load;
    StoreAction store;
    const double* clearColor;
    uint32_t slice = 0;
};

Attachment attachmentOf(const RenderPass& p, uint32_t i);
std::pair<uint32_t, uint32_t> windowOf(const RenderPass& pass);
void tableStart(uint8_t* tableCpu);
bool sysmemFetchFlush(bool sysmemFetch, const RenderPass& pass);
bool zeroUnboundOn();
void fetchGranuleOut(int32_t* gx, int32_t* gy);
void reloadFetchEnv();

}  // namespace hakios::metal::rende
