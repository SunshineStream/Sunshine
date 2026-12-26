/**
 * @file src/compat/moonlight.h
 * @brief Import Moonlight's internal C declarations with C++ atomic support and preserve CRT errno values.
 */
#pragma once

// standard includes
// Load the CRT definitions before saving them, even when this is the first include.
#include <cerrno>
// C++23's compatibility header defines atomic types using C++ templates. Load it before the C linkage block.
#include <stdatomic.h>

// PlatformSockets.h maps these names to Winsock values for Moonlight's C code.
// Let that code see its mappings, but do not leak them into Boost or the C++ library.
#ifdef _WIN32
  #pragma push_macro("EAGAIN")
  #pragma push_macro("EINTR")
  #pragma push_macro("EWOULDBLOCK")
  #pragma push_macro("EINPROGRESS")
  #pragma push_macro("ETIMEDOUT")
  #pragma push_macro("ECONNREFUSED")
  #pragma push_macro("EMSGSIZE")
#endif

// lib includes
extern "C" {
#include <moonlight-common-c/src/Limelight-internal.h>
}

#ifdef _WIN32
  #pragma pop_macro("EMSGSIZE")
  #pragma pop_macro("ECONNREFUSED")
  #pragma pop_macro("ETIMEDOUT")
  #pragma pop_macro("EINPROGRESS")
  #pragma pop_macro("EWOULDBLOCK")
  #pragma pop_macro("EINTR")
  #pragma pop_macro("EAGAIN")
#endif
