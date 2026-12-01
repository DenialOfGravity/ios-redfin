// stagedis (GPU-04): disassemble HakiosMetal .stage cache entries (compiler.cpp stageCacheBlob: magic, Stage, words) and
// print each stage's inputs, outputs, register footprint and wave size. The entries come from the phone's
// /var/local/hmetal/cache (derived from Apple's shaders: keep them and their listings out of git). Build in WSL against
// the local hmesa build (localbuild `build hmesa`):
//   M=~/redfin-build/work/hmesa/mesa; S=$M/src-host/mesa-25.0.7
//   g++ -std=c++17 -O1 -I phone/hmetal/upstream/include -I $S/src/compiler/isaspec -I $M/build-host/src/freedreno/isa \
//       -I $S/src -I $S/include -I $M/build-host/src -o stagedis tools/agent/prof/stagedis.cpp \
//       $M/build-host/src/freedreno/isa/libir3decode.a $M/build-host/src/compiler/isaspec/libisaspec.a \
//       $(find $M/build-host/src/util -name libmesa_util.a) -lpthread
//   ./stagedis FILE.stage ...
#include <cstdio>
#include <cstring>
#include <vector>
#include <fstream>
#include <iterator>
#include "hakios-metal/render.hpp"
#include "isaspec.h"
extern "C" {
void ir3_isa_disasm(void* bin, int sz, FILE* out, const struct isa_decode_options* options);
}
using namespace hakios::metal;
int main(int argc, char** argv) {
    for (int a = 1; a < argc; a++) {
        std::ifstream f(argv[a], std::ios::binary);
        std::vector<char> b((std::istreambuf_iterator<char>(f)), {});
        size_t o = 4;
        Stage st;
        if (b.size() < o + sizeof st + 4) { printf("%s: short\n", argv[a]); continue; }
        memcpy(&st, b.data() + o, sizeof st);
        o += sizeof st;
        uint32_t n;
        memcpy(&n, b.data() + o, 4);
        o += 4;
        std::vector<uint32_t> w(n);
        memcpy(w.data(), b.data() + o, n * 4);
        printf("== %s: %u words, maxReg %d maxHalfReg %d double %d, inputs:", argv[a], n, st.k.maxReg, st.k.maxHalfReg, int(st.k.doubleThreadsize));
        for (const auto& in : st.inputs) {
            if (in.slot == 0 && in.compmask == 0) continue;
            printf(" [slot %u reg 0x%x cm 0x%x inloc %u bary %u sysval %u flat %u]", in.slot, in.regid, in.compmask, in.inloc,
                   in.bary, in.sysval, in.flat);
        }
        printf("\n   outputs:");
        for (const auto& o : st.outputs) {
            if (o.slot == 0 && o.regid == 0) continue;
            printf(" [slot %u reg r%u.%c half %u]", o.slot, o.regid >> 2, "xyzw"[o.regid & 3], o.half);
        }
        printf("\n");
        struct isa_decode_options opt = {};
        opt.gpu_id = 620;
        opt.show_errors = true;
        opt.max_errors = 5;
        ir3_isa_disasm(w.data(), int(n * 4), stdout, &opt);
    }
}
