// (tests) sysctlbyname: fake_native_adreno.cpp answers kern.sweet_surf_coh (fakena::setKernelCoherent), else ENOENT
#pragma once
#include <cstddef>
int sysctlbyname(const char* name, void* oldp, size_t* oldlenp, void* newp, size_t newlen);
