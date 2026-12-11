// Non-MSVC stand-in for <intrin.h>. The dsp56300 patches (0017) include it for _ReturnAddress()
// in their diagnostics; GCC/Clang have no such header outside Windows.
#pragma once
#if defined(_MSC_VER)
#include_next <intrin.h>
#else
#ifndef _ReturnAddress
#define _ReturnAddress() __builtin_return_address(0)
#endif
#endif
