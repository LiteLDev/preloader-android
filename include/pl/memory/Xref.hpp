#pragma once

/**
 * @file Xref.hpp
 * @brief String xref resolver (arm64).
 */

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "pl/Export.hpp"

namespace pl::memory {

struct XrefOpts {
  // Which xref of the string (ascending address order).
  int xrefIndex = 0;
  // Raw +/- instructions from xref site (applied first).
  int insnOffset = 0;
  // Walk back to enclosing function prologue.
  bool toFuncStart = true;
  // >0: result = target of Nth BL after xref site (1-based).
  // <0: climb |N| caller levels (result = caller function start).
  int callHops = 0;
  // Which caller to pick at each climb level.
  int callerIndex = 0;
  // String must start at string boundary (prev byte == 0).
  bool exactString = true;
  size_t maxWalkBack = 0x2000; // bytes
  size_t maxForward = 0x800;   // bytes
};

/**
 * @brief All code addresses (ADRP/ADR site) referencing the string.
 */
PL_EXPORT std::vector<uintptr_t> findXrefs(std::string_view str,
                                           std::string_view moduleName,
                                           bool exactString = true);

/**
 * @brief Full resolver.
 */
PL_EXPORT uintptr_t resolveXref(std::string_view str,
                                std::string_view moduleName,
                                const XrefOpts &opts = {});

/**
 * @brief Simple form: raw instruction hop from first xref.
 *        hop may be negative. No function-start walk.
 */
PL_EXPORT uintptr_t resolveXref(std::string_view str, int hopLevel,
                                std::string_view moduleName);

/**
 * @brief One .text scan for many strings. Fills cache, so later
 *        resolveXref/findXrefs calls for these strings are instant.
 */
PL_EXPORT void prewarmXrefs(std::span<const std::string_view> strs,
                            std::string_view moduleName,
                            bool exactString = true);

} // namespace pl::memory
