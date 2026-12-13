// The Adreno command processor's packets (PM4), as the A6xx family reads them (here the Adreno 7c+ Gen 3 of the
// SM7325, chip id 0x06030500, an A635-family part to Mesa).
//
// Two kinds are written here, the same two freedreno writes on these GPUs:
//   type 4   "write COUNT registers from REG on":  0x4 << 28 | count | parity(count) << 7 | reg << 8 | parity(reg) << 27
//   type 7   "run OPCODE with COUNT words":        0x7 << 28 | count | parity(count) << 15 | opcode << 16 | parity(opcode) << 23
// The parity bits are odd parity of the field they follow. The command processor checks them and stops on a wrong one
// (a hang of the GPU, not an error the program sees), so they are worked out here and checked by the tests against
// numbers taken from Mesa (src/freedreno/common/freedreno_pm4.h, pm4_pkt4_hdr and pm4_pkt7_hdr).
//
// The opcodes are Mesa's src/freedreno/registers/adreno/adreno_pm4.xml, checked one by one against it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <utility>
#include <vector>

namespace hakios::metal::pm4 {

enum Opcode : uint8_t {
    kNop = 0x10,              // CP_NOP: the words that follow are skipped (markers, padding)
    kWaitMemWrites = 0x12,    // CP_WAIT_MEM_WRITES: the memory writes before it have landed
    kWaitForMe = 0x13,        // CP_WAIT_FOR_ME: the micro engine has caught up with the prefetch parser
    kWaitForIdle = 0x26,      // CP_WAIT_FOR_IDLE: everything before it is done
    kMemWrite = 0x3d,         // CP_MEM_WRITE: address (2 words), then the words to write there
    kIndirectBuffer = 0x3f,   // CP_INDIRECT_BUFFER: address (2 words), size in words
    kMemToMem = 0x73,         // CP_MEM_TO_MEM
    kMemcpy = 0x75,           // CP_MEMCPY (A6xx and later): words, source (2 words), destination (2 words)
};

// odd parity of the low 32 bits: 1 when the number of ones is even, so that the field and its bit have an odd count
constexpr uint32_t oddParity(uint32_t v) {
    v ^= v >> 16;
    v ^= v >> 8;
    v ^= v >> 4;
    v &= 0xf;
    return (~0x6996u >> v) & 1u;
}

constexpr uint32_t kType4 = 0x40000000u;
constexpr uint32_t kType7 = 0x70000000u;
constexpr uint32_t kMaxType4Count = 0x7e;     // a type-4 count has 7 bits, and Mesa keeps it below 0x7f
constexpr uint32_t kMaxType7Count = 0x3fff;   // a type-7 count has 14 bits
// (upstream 984e334ee) CP_INDIRECT_BUFFER IB_SIZE is 20 bits of words (0xfffff max)
constexpr uint32_t kMaxIbWords = 0xfffff;

constexpr uint32_t type4(uint32_t reg, uint32_t count) {
    return kType4 | count | oddParity(count) << 7 | (reg & 0x3ffffu) << 8 | oddParity(reg) << 27;
}

constexpr uint32_t type7(uint32_t opcode, uint32_t count) {
    return kType7 | count | oddParity(count) << 15 | (opcode & 0x7fu) << 16 | oddParity(opcode) << 23;
}

// What a header says, and whether its parity holds: for the tests and for reading a stream back (the fake GPU).
struct Header {
    enum Kind { kRegisters, kCommand, kBad } kind = kBad;
    uint32_t reg = 0;         // type 4: the first register
    uint32_t opcode = 0;      // type 7
    uint32_t count = 0;       // the words after the header
};

// (upstream 984e334ee) split WORDS into runs <= max words on packet boundaries: (firstWord, wordCount)
std::vector<std::pair<uint32_t, uint32_t>> ibRuns(const std::vector<uint32_t>& words, uint32_t max = kMaxIbWords);

Header decode(uint32_t word);

// (redfin hm-perf) HM_DRAW_DIRECT: a filter a stream's writes go through as they are made, so that a draw's state is
// deduplicated while it is written instead of written whole into a scratch stream, read back and copied (the
// CommandBuffer's appendDeduped). HOLD is asked for each register of a type-4 write, in order, a header's worth at a
// time (kMaxType4Count, as registers() splits them), and the runs it does not hold are written; PACKET is told of each
// type-7 packet before it is written. The words that reach the stream are the ones appendDeduped would have copied.
struct RegFilter {
    bool (*hold)(void* ctx, uint32_t reg, uint32_t value);   // true: REG holds VALUE already (the write is left out)
    void (*packet)(void* ctx, uint32_t opcode);              // a type-7 packet of OPCODE is about to be written
    void* ctx;
    // (GPU-34) optional live capture of emitted register/packet stream offsets (avoids cullFindDraws re-scan)
    void (*onRegWrite)(void* ctx, uint32_t reg, uint32_t count, size_t firstValWord) = nullptr;
    void (*onPacketAt)(void* ctx, uint32_t opcode, size_t hdrWord) = nullptr;
};

// A stream of packets being written. Addresses are the GPU's (the IOVA of a buffer plus an offset).
class Stream {
public:
    void registers(uint32_t reg, const uint32_t* values, uint32_t count);
    void nop(uint32_t words = 0);
    void waitForIdle();
    void waitMemWrites();
    void waitForMe();
    void memWrite(uint64_t address, const uint32_t* values, uint32_t count);
    void memcpy(uint64_t destination, uint64_t source, uint32_t words);
    void indirect(uint64_t address, uint32_t words);
    // any type-7 packet: OPCODE with WORDS after its header (the compute dispatch's packets, compute.cpp)
    void packet(uint32_t opcode, const uint32_t* words, uint32_t count);

    const std::vector<uint32_t>& words() const { return words_; }
    size_t size() const { return words_.size(); }
    void clear() { words_.clear(); }
    void truncate(size_t n) { if (n < words_.size()) words_.resize(n); }   // (redfin hm-int4) HM_DEADFILL's take-back
    void patch(size_t at, uint32_t word) { if (at < words_.size()) words_[at] = word; }   // (ws-hm-cull) HM_CULL: a draw packet made a CP_NOP
    // (GPU-33) HM_PASS_HOIST: rotate [middle, last) ahead of [first, middle) in place
    void rotate(size_t first, size_t middle, size_t last) {
        if (first < middle && middle < last && last <= words_.size()) {
            std::rotate(words_.begin() + ptrdiff_t(first), words_.begin() + ptrdiff_t(middle), words_.begin() + ptrdiff_t(last));
        }
    }
    // (ws-hm-int13) a command buffer's stream takes the storage of an earlier one's (recycle / adopt: its capacity, so
    // the stream does not grow from nothing by doubling, a copy of every word so far each time, frame after frame)
    static void recycle(Stream&& s);
    void adoptRecycled();
    // (redfin hm-perf) HM_DRAW_DIRECT: the writes that follow go through FILTER (nullptr: none, as before)
    void setFilter(const RegFilter* filter) { filter_ = filter; }

private:
    void command(uint32_t opcode, uint32_t count);
    void rawRegisters(uint32_t reg, const uint32_t* values, uint32_t count);
    void filteredRegisters(uint32_t reg, const uint32_t* values, uint32_t count);
    // (ws-hm-int13) N more words at the end, uninitialised as far as the caller is concerned (it writes them all)
    uint32_t* grow(size_t n) {
        const size_t o = words_.size();
        // (upstream 243acf852) start at 512 words so fresh draw/pass streams skip 8 doubling reallocations
        if (o + n > words_.capacity()) words_.reserve(std::max<size_t>({512, o + n, 2 * words_.capacity()}));
        words_.resize(o + n);
        return words_.data() + o;
    }
    void address(uint64_t a) {
        words_.push_back(uint32_t(a));
        words_.push_back(uint32_t(a >> 32));
    }
    std::vector<uint32_t> words_;
    const RegFilter* filter_ = nullptr;
};

}  // namespace hakios::metal::pm4
