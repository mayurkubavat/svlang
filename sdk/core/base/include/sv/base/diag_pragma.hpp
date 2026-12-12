// =============================================================================
// sv/base/diag_pragma.hpp — Portable Scoped Compiler Diagnostic Controls
// =============================================================================
//
// Provides narrow, explicitly scoped push/pop/ignore macros so low-level ABI,
// bit-manipulation, or platform code can suppress a single verified warning
// without weakening project-wide `-Werror` or `.clang-tidy` policy.
// =============================================================================

#pragma once

#if defined(__clang__)
#define SV_DIAG_DO_PRAGMA_(x) _Pragma(#x)
#define SV_DIAG_PUSH() SV_DIAG_DO_PRAGMA_(clang diagnostic push)
#define SV_DIAG_POP() SV_DIAG_DO_PRAGMA_(clang diagnostic pop)
#define SV_DIAG_IGNORE_CLANG(flag) SV_DIAG_DO_PRAGMA_(clang diagnostic ignored flag)
#define SV_DIAG_IGNORE_GCC(flag)
#define SV_DIAG_IGNORE_MSVC(code)
#elif defined(__GNUC__)
#define SV_DIAG_DO_PRAGMA_(x) _Pragma(#x)
#define SV_DIAG_PUSH() SV_DIAG_DO_PRAGMA_(GCC diagnostic push)
#define SV_DIAG_POP() SV_DIAG_DO_PRAGMA_(GCC diagnostic pop)
#define SV_DIAG_IGNORE_CLANG(flag)
#define SV_DIAG_IGNORE_GCC(flag) SV_DIAG_DO_PRAGMA_(GCC diagnostic ignored flag)
#define SV_DIAG_IGNORE_MSVC(code)
#elif defined(_MSC_VER)
#define SV_DIAG_PUSH() __pragma(warning(push))
#define SV_DIAG_POP() __pragma(warning(pop))
#define SV_DIAG_IGNORE_CLANG(flag)
#define SV_DIAG_IGNORE_GCC(flag)
#define SV_DIAG_IGNORE_MSVC(code) __pragma(warning(disable : code))
#else
#define SV_DIAG_PUSH()
#define SV_DIAG_POP()
#define SV_DIAG_IGNORE_CLANG(flag)
#define SV_DIAG_IGNORE_GCC(flag)
#define SV_DIAG_IGNORE_MSVC(code)
#endif
