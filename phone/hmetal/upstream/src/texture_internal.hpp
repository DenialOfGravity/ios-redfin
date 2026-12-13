// Internal helpers shared between texture.cpp and texture_codecs.cpp (GPU-38).
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <memory>
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>

#include "hakios-metal/texture.hpp"

namespace hakios::metal {

inline std::string n(uint64_t v) { return std::to_string(v); }

inline bool refuse(std::string* why, const std::string& text) {
    if (why != nullptr) *why = text;
    return false;
}

extern std::atomic<uint64_t> gDecodeUseSeq;
extern std::mutex gIdLock;
extern std::unordered_map<uint64_t, std::weak_ptr<Texture>> gTextures;
uint64_t decodedCopyCacheBudgetBytes();
int xrMode();
std::shared_ptr<Texture> takeYcCopyFromPool(const Gpu& gpu, PixelFormat fmt, uint32_t w, uint32_t h);
uint64_t purgeYcCopyPool(uint64_t maxBytes);
void forgetYcCopyPool(const Gpu* gpu);

}  // namespace hakios::metal
