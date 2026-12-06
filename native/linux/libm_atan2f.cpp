// TASK-074 L4 (docs/history/linux/L4-COMPAT.md): the game's own atan2f, so the VU EATANxy/EATANxz results (donor vu_ops.hpp and
// vu_micro.cpp call std::atan2 on floats) are the same on every Linux system.
//
// glibc 2.43 replaced its atan2f with CORE-MATH's correctly rounded one; older glibc (Ubuntu 24.04: 2.39) returns a
// result one unit in the last place away for about 19% of random inputs (scripts/linux/compat/atan2f_probe.c). The
// game executable defines atan2f itself, so its calls bind here at link time and never reach the system libm: every
// system gives the results of the Tumbleweed builds, which equal glibc 2.43's.
//
// third_party/core_math_atan2f.c is CORE-MATH's src/binary32/atan2/atan2f.c, unchanged (MIT; NOTICE.md), downloaded
// 2026-11-29 from gitlab.inria.fr/core-math/core-math (SHA-256 13f6f7bef048a0db290f8b199fe3c8806e3707dded55b89adba7b771a3e80bf7).
// It is compiled here as C++ (the Linux build has no C compiler step; clang gives union type punning its C meaning), with
// C linkage. It needs exact IEEE arithmetic: this file is compiled with -ffp-contract=off (cmake/LinuxHost.cmake). errno is not
// set on underflow (CORE_MATH_SUPPORT_ERRNO stays undefined); the game never reads errno after atan2f.
extern "C" {
#include "third_party/core_math_atan2f.c"

float atan2f(float y, float x) { return cr_atan2f(y, x); }
}
