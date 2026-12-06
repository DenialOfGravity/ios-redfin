// ir3sweep (GPU-09): zero-phone host-side AIR -> NIR -> ir3 shader cost sweep for Adreno 620 (0x06020000).
// Compiles every vertex/fragment/kernel function of one or more .metallib files through hakios-metal's exact
// compiler (phone/hmetal/upstream/src/compiler.cpp + host hmesa) in forked children and prints per-shader
// compile time, ir3 instruction/ALU counts, full/half register footprints, constlen, max waves, spills/fills,
// and private memory. Defaults to Adreno 620; use ir3sweep.sh to build and run, ir3sweep-diff.py to compare.
//
// Usage:
//   ir3sweep [--chip ID] [-f SUBSTR] [-c INDEX=VALUE]... [--tsv] [-l] LIBRARY.metallib...
//
// SPDX-License-Identifier: MIT

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/compiler.hpp"
#include "hakios-metal/metallib.hpp"

using namespace hakios::metal;

namespace {

struct Metrics {
    bool ok = false;
    double compileMs = 0.0;
    uint32_t instrs = 0, alu = 0, maxWaves = 0, spills = 0, fills = 0;
    int32_t fullRegs = 0, halfRegs = 0;
    uint32_t constlen = 0, pvtmem = 0, words = 0;
    std::string why;
};

FunctionConstants gConstants;
bool gListing = false;

Metrics compileApart(bool isKernel, const uint8_t* bc, uint64_t len) {
    Metrics m;
    int fds[2];
    if (pipe(fds) != 0) {
        m.why = "pipe failed";
        return m;
    }
    std::fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        if (!gListing) dup2(fds[1], 2);
        auto t0 = std::chrono::steady_clock::now();
        std::string w;
        char hdr[256];
        if (isKernel) {
            auto ck = compileAir(bc, len, &w, gConstants);
            auto t1 = std::chrono::steady_clock::now();
            double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            if (ck) {
                const Kernel& k = ck->kernel;
                int n = std::snprintf(hdr, sizeof hdr, "OK %.3f %u %u %u %u %u %d %d %u %u %zu\n",
                                      ms, ck->ir3.instrs, ck->ir3.alu, ck->ir3.maxWaves,
                                      ck->ir3.spills, ck->ir3.fills,
                                      k.maxReg + 1, k.maxHalfReg + 1, k.constlen, k.pvtmemSize,
                                      ck->words.size());
                (void)!write(fds[1], hdr, size_t(n));
            } else {
                std::string msg = "NO " + std::to_string(ms) + " " + w + "\n";
                (void)!write(fds[1], msg.data(), msg.size());
            }
        } else {
            auto cs = compileStage(bc, len, &w, gConstants);
            auto t1 = std::chrono::steady_clock::now();
            double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            if (cs) {
                const Kernel& k = cs->stage.k;
                int n = std::snprintf(hdr, sizeof hdr, "OK %.3f %u %u %u %u %u %d %d %u %u %zu\n",
                                      ms, cs->ir3.instrs, cs->ir3.alu, cs->ir3.maxWaves,
                                      cs->ir3.spills, cs->ir3.fills,
                                      k.maxReg + 1, k.maxHalfReg + 1, k.constlen, k.pvtmemSize,
                                      cs->words.size());
                (void)!write(fds[1], hdr, size_t(n));
            } else {
                std::string msg = "NO " + std::to_string(ms) + " " + w + "\n";
                (void)!write(fds[1], msg.data(), msg.size());
            }
        }
        _exit(0);
    }
    close(fds[1]);
    std::string out;
    char buf[4096];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof buf)) > 0) out.append(buf, size_t(n));
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);

    size_t pos = 0;
    std::string resultLine;
    while (pos < out.size()) {
        size_t e = out.find('\n', pos);
        std::string line = out.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        if (line.rfind("OK ", 0) == 0 || line.rfind("NO ", 0) == 0) resultLine = line;
        if (e == std::string::npos) break;
        pos = e + 1;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0 && resultLine.rfind("OK ", 0) == 0) {
        size_t words = 0;
        if (std::sscanf(resultLine.c_str() + 3, "%lf %u %u %u %u %u %d %d %u %u %zu",
                        &m.compileMs, &m.instrs, &m.alu, &m.maxWaves, &m.spills, &m.fills,
                        &m.fullRegs, &m.halfRegs, &m.constlen, &m.pvtmem, &words) == 11) {
            m.ok = true;
            m.words = uint32_t(words);
            return m;
        }
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0 && resultLine.rfind("NO ", 0) == 0) {
        size_t sp = resultLine.find(' ', 3);
        if (sp != std::string::npos) {
            m.compileMs = std::strtod(resultLine.c_str() + 3, nullptr);
            m.why = resultLine.substr(sp + 1);
        } else {
            m.why = resultLine.substr(3);
        }
        return m;
    }
    m.why = "aborted(sig=" + std::to_string(WIFSIGNALED(status) ? WTERMSIG(status) : -1) + ")";
    return m;
}

}  // namespace

int main(int argc, char** argv) {
    uint32_t chipId = 0x06020000;  // Adreno 620 (redfin) default
    bool tsv = false;
    std::string filter;
    std::vector<std::string> files;

    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--chip") == 0 && i + 1 < argc) {
            chipId = uint32_t(std::strtoul(argv[++i], nullptr, 0));
        } else if (std::strcmp(argv[i], "--tsv") == 0) {
            tsv = true;
        } else if (std::strcmp(argv[i], "-l") == 0) {
            gListing = true;
        } else if (std::strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
            filter = argv[++i];
        } else if (std::strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            const char* eq = std::strchr(argv[++i], '=');
            if (!eq) {
                std::fprintf(stderr, "ir3sweep: -c INDEX=VALUE expected\n");
                return 2;
            }
            uint32_t idx = uint32_t(std::strtoul(argv[i], nullptr, 0));
            uint64_t val = std::strtoull(eq + 1, nullptr, 0);
            gConstants.push_back({idx, val});
        } else if (argv[i][0] == '-') {
            std::fprintf(stderr, "usage: ir3sweep [--chip ID] [-f SUBSTR] [-c IDX=VAL]... [--tsv] [-l] LIB.metallib...\n");
            return 2;
        } else {
            files.push_back(argv[i]);
        }
    }
    if (files.empty()) {
        std::fprintf(stderr, "usage: ir3sweep [--chip ID] [-f SUBSTR] [-c IDX=VAL]... [--tsv] [-l] LIB.metallib...\n");
        return 2;
    }

    const a6xx::ChipInfo* chip = a6xx::chipFor(chipId);
    if (!chip) {
        std::fprintf(stderr, "ir3sweep: unknown chip 0x%08x\n", chipId);
        return 2;
    }
    a6xx::selectChip(*chip);

    if (tsv) {
        std::printf("stage\tname\tstatus\tms\tinstrs\talu\tfull_regs\thalf_regs\tconstlen\tmax_waves\tspills\tfills\tpvtmem\twords\twhy\n");
    } else {
        std::printf("# ir3sweep chip=0x%08x\n", chipId);
        std::printf("%-4s %-46s %-4s %6s %6s %5s %4s %4s %4s %4s %5s %6s\n",
                    "stg", "name", "stat", "ms", "instrs", "alu", "freg", "hreg", "cnst", "wave", "spill", "pvtmem");
    }

    uint32_t totalSeen = 0, totalOk = 0, totalSpill = 0;
    uint64_t sumInstrs = 0;
    double sumMs = 0.0;
    const char* stageName[3] = {"vs", "fs", "cs"};

    for (const std::string& path : files) {
        std::ifstream f(path, std::ios::binary);
        if (!f) {
            std::fprintf(stderr, "ir3sweep: cannot open %s\n", path.c_str());
            return 1;
        }
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), {});
        MetalLibrary lib;
        if (!lib.parse(data.data(), data.size())) {
            std::fprintf(stderr, "ir3sweep: %s: %s\n", path.c_str(), lib.why().c_str());
            return 1;
        }
        for (const MetalFunction& fn : lib.functions()) {
            if (fn.type > MetalFunction::kKernel) continue;
            if (!filter.empty() && fn.name.find(filter) == std::string::npos) continue;
            const uint8_t* bc = nullptr;
            uint64_t len = 0;
            if (!lib.bitcode(fn, &bc, &len)) continue;

            totalSeen++;
            Metrics m = compileApart(fn.type == MetalFunction::kKernel, bc, len);
            if (m.ok) {
                totalOk++;
                sumInstrs += m.instrs;
                sumMs += m.compileMs;
                if (m.spills > 0 || m.pvtmem > 0) totalSpill++;
            }
            if (tsv) {
                std::printf("%s\t%s\t%s\t%.3f\t%u\t%u\t%d\t%d\t%u\t%u\t%u\t%u\t%u\t%u\t%s\n",
                            stageName[fn.type], fn.name.c_str(), m.ok ? "ok" : "fail",
                            m.compileMs, m.instrs, m.alu, m.fullRegs, m.halfRegs,
                            m.constlen, m.maxWaves, m.spills, m.fills, m.pvtmem, m.words,
                            m.ok ? "" : m.why.c_str());
            } else if (m.ok) {
                std::printf("%-4s %-46.46s ok   %6.2f %6u %5u %4d %4d %4u %4u %5u %6u\n",
                            stageName[fn.type], fn.name.c_str(), m.compileMs, m.instrs, m.alu,
                            m.fullRegs, m.halfRegs, m.constlen, m.maxWaves, m.spills, m.pvtmem);
            } else {
                std::printf("%-4s %-46.46s FAIL %6.2f  %s\n",
                            stageName[fn.type], fn.name.c_str(), m.compileMs, m.why.c_str());
            }
        }
    }
    if (!tsv) {
        std::printf("# summary: %u/%u compiled, %llu total ir3 instrs, %u spilling, %.1f ms compile total\n",
                    totalOk, totalSeen, (unsigned long long)sumInstrs, totalSpill, sumMs);
    }
    return 0;
}
