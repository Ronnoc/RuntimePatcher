// SPDX-License-Identifier: MIT
#pragma once

// Check the translation unit's default ISA. Functions with runtime CPU dispatch
// may still use higher instruction sets behind their own feature checks.
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__)) && !defined(_M_ARM64EC)
#if defined(__SSE3__) || defined(__SSSE3__) || defined(__SSE4_1__) || defined(__SSE4_2__) || \
    defined(__POPCNT__) || defined(__AVX__) || defined(__AVX2__) || defined(__AVX512F__) || \
    defined(__BMI__) || defined(__BMI2__) || defined(__FMA__) || defined(__F16C__) || defined(__AES__)
#error "RuntimePatcher: use a generic Windows x64 target for distribution (see README: PC recompilation runtimes)."
#endif
#endif
