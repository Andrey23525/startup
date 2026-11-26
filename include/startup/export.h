#pragma once

// Symbol visibility for a library that must work as a static archive and as a shared
// object (DLL / .so). The build system defines:
//   STARTUP_SHARED       when the library is built or consumed as a shared library
//   STARTUP_BUILDING     only while compiling the library itself
// Consumers see __declspec(dllimport) on Windows and the default visibility on ELF,
// so no per-target __declspec dance is needed in application code.

#if defined(_WIN32) || defined(__CYGWIN__)
    #if defined(STARTUP_SHARED)
        #if defined(STARTUP_BUILDING)
            #define STARTUP_API __declspec(dllexport)
        #else
            #define STARTUP_API __declspec(dllimport)
        #endif
    #else
        #define STARTUP_API
    #endif
#elif defined(__GNUC__) || defined(__clang__)
    #if defined(STARTUP_SHARED)
        #define STARTUP_API __attribute__((visibility("default")))
    #else
        #define STARTUP_API
    #endif
#else
    #define STARTUP_API
#endif

// Internal test seams (unit-text rendering, Windows argument quoting). They are
// exported only in builds that compile the test suite, so the production ABI stays
// limited to the installed public headers.
#if defined(STARTUP_TESTING)
    #define STARTUP_INTERNAL_API STARTUP_API
#else
    #define STARTUP_INTERNAL_API
#endif
