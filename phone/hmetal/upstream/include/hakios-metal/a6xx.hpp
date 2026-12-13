// The Adreno A6xx registers, packet words and descriptor fields a compute dispatch and one draw write, for the Adreno
// 7c+ Gen 3 (the A635 family, chip id 0x06030500: Mesa's "a6xx gen4", the same generation as the A660).
//
// Every number here is Mesa 25.0.7's (MIT), from the register XML in src/freedreno/registers/adreno/ (a6xx.xml,
// adreno_pm4.xml, adreno_common.xml) through the headers Mesa's build generates from it: a6xx.xml.h,
// adreno_pm4.xml.h, adreno_common.xml.h. The names are Mesa's, on purpose: tools/check-a6xx.py reads this file and
// those headers and checks every constant here by name, so each item below carries the header and line it comes
// from. The few values that are not in the headers (facts about this chip from Mesa's freedreno_devices.py, the
// alignment attributes that only the XML carries, one ir3 convention) are marked `not-in-headers:` with where they
// come from, and the script lists them instead of checking them. A `__SCALE` constant is the right shift Mesa's
// encoder applies before placing a field (the field holds the value in bigger units); the script reads it out of the
// encoder's body.
//
// The packets are built with pm4.hpp (type4 for register writes, type7 for the commands named here). The order in
// which a dispatch writes all this is Mesa's computerator (src/freedreno/computerator/a6xx.cc, its A6XX path) and
// Gallium's a6xx/fd6_compute.cc; the order of a draw is turnip's sysmem render pass (src/freedreno/vulkan) with
// Gallium's a6xx/fd6_gmem.cc as the second witness; those orders live with the code that emits them (compute.cpp,
// render.cpp), not here. The file runs: the chip facts, the enums, the compute registers, the texture and sampler
// descriptors, the compute values, the batch-start table, then the render path's registers and values.
#pragma once

#include <cstdint>

#include "hakios-metal/a6xx_enums.hpp"
#include "hakios-metal/a6xx_compute.hpp"
#include "hakios-metal/a6xx_render_regs.hpp"
#include "hakios-metal/a6xx_render_helpers.hpp"
