// TASK-074 L4 (docs/history/linux/L4-COMPAT.md): does this system's atan2f give the same results as another's?
//
// The VU EATANxy/EATANxz instructions (donor vu_ops.hpp, vu_micro.cpp) call the C library's atan2f, so the game's
// results follow the libm it runs on. This program evaluates atan2f on a fixed, reproducible set of inputs and prints
// one SHA-256-like digest (FNV-1a 64 over the result bits) plus the count; equal output on two systems means the same
// results on every input of the set. With an argument "list" it prints every input whose result differs from the
// reference file given as the second argument (raw result bits, one uint32 per input, written by "dump").
//
//   atan2f_probe              digest of 2^27 inputs (random bit patterns of finite floats, plus a grid near VU ranges)
//   atan2f_probe dump <file>  write the raw results
//   atan2f_probe list <file>  print the inputs whose results differ from <file>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint32_t next_u32(void) {  // splitmix64, high half
    uint64_t z = (rng_state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return (uint32_t)((z ^ (z >> 31)) >> 32);
}
static float bits_to_float(uint32_t bits) { float f; memcpy(&f, &bits, 4); return f; }
static uint32_t float_to_bits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }

// Input i: the first half random finite bit patterns, the second half values of game-like size (|v| in [1e-3, 1e4]).
static void input(uint64_t i, uint64_t count, float *y, float *x) {
    if (i < count / 2) {
        do { *y = bits_to_float(next_u32()); } while (!isfinite(*y));
        do { *x = bits_to_float(next_u32()); } while (!isfinite(*x));
    } else {
        *y = (float)((int32_t)next_u32()) / 2147483648.0f * 10000.0f;
        *x = (float)((int32_t)next_u32()) / 2147483648.0f * 10000.0f;
    }
}

int main(int argc, char **argv) {
    const uint64_t count = 1ull << 27;
    const char *mode = argc > 1 ? argv[1] : "digest";
    FILE *file = NULL;
    if (strcmp(mode, "dump") == 0 || strcmp(mode, "list") == 0) {
        if (argc < 3) { fprintf(stderr, "usage: %s dump|list <file>\n", argv[0]); return 2; }
        file = fopen(argv[2], strcmp(mode, "dump") == 0 ? "wb" : "rb");
        if (!file) { perror(argv[2]); return 2; }
    }
    uint64_t digest = 0xCBF29CE484222325ull, differ = 0;
    for (uint64_t i = 0; i < count; ++i) {
        float y, x;
        input(i, count, &y, &x);
        volatile float vy = y, vx = x;  // keep the call: no constant folding by the compiler
        uint32_t r = float_to_bits(atan2f(vy, vx));
        digest = (digest ^ r) * 0x100000001B3ull;
        if (file && mode[0] == 'd') {
            fwrite(&r, 4, 1, file);
        } else if (file) {
            uint32_t ref;
            if (fread(&ref, 4, 1, file) != 1) { fprintf(stderr, "reference file too short\n"); return 2; }
            if (ref != r) {
                if (++differ <= 20) {
                    printf("atan2f(%a, %a): here %08x (%a), reference %08x (%a)\n", y, x, r, bits_to_float(r), ref,
                           bits_to_float(ref));
                }
            }
        }
    }
    if (file) fclose(file);
    printf("inputs %llu digest %016llx", (unsigned long long)count, (unsigned long long)digest);
    if (mode[0] == 'l') printf(" differing %llu", (unsigned long long)differ);
    printf("\n");
    return 0;
}
