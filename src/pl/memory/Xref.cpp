#include "pl/memory/Xref.hpp"

#include <algorithm>
#include <elf.h>
#include <link.h>
#include <span>
#include <unordered_set>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

#include "pl/Gloss.h"
#include "pl/Logger.hpp"

namespace pl::memory {
namespace {

struct Section {
  uintptr_t base = 0;
  size_t size = 0;
  bool contains(uintptr_t a) const { return a >= base && a < base + size; }
};

std::once_flag glossOnce;
void ensureGloss() { std::call_once(glossOnce, [] { GlossInit(true); }); }

bool getSection(std::string_view lib, const char *name, Section &out) {
  ensureGloss();
  const std::string l(lib);
  size_t sz = 0;
  uintptr_t base = GlossGetLibSection(l.c_str(), name, &sz);
  if (!base || !sz) return false;
  out = {base, sz};
  return true;
}

std::mutex gCacheMutex;
std::unordered_map<std::string, std::vector<uintptr_t>> gXrefCache;

#if defined(__aarch64__)

inline uint32_t insnAt(uintptr_t a) {
  return *reinterpret_cast<const uint32_t *>(a);
}

inline int64_t sext(uint64_t v, int bits) {
  const uint64_t m = 1ull << (bits - 1);
  return static_cast<int64_t>((v ^ m) - m);
}

// ---- decoders ----
bool decodeAdrp(uint32_t i, uintptr_t pc, int &rd, uintptr_t &page) {
  if ((i & 0x9F000000u) != 0x90000000u) return false;
  rd = i & 31;
  const uint64_t immlo = (i >> 29) & 3;
  const uint64_t immhi = (i >> 5) & 0x7FFFF;
  const int64_t imm = sext((immhi << 2) | immlo, 21);
  page = (pc & ~0xFFFull) + (static_cast<uint64_t>(imm) << 12);
  return true;
}

bool decodeAdr(uint32_t i, uintptr_t pc, uintptr_t &target) {
  if ((i & 0x9F000000u) != 0x10000000u) return false;
  const uint64_t immlo = (i >> 29) & 3;
  const uint64_t immhi = (i >> 5) & 0x7FFFF;
  const int64_t imm = sext((immhi << 2) | immlo, 21);
  target = pc + static_cast<uint64_t>(imm);
  return true;
}

// ADD Xd, Xn, #imm{, lsl #12} (64-bit)
bool decodeAddImm(uint32_t i, int &rd, int &rn, uint64_t &imm) {
  if ((i & 0xFF800000u) != 0x91000000u) return false;
  rd = i & 31;
  rn = (i >> 5) & 31;
  imm = (i >> 10) & 0xFFF;
  if ((i >> 22) & 1) imm <<= 12;
  return true;
}

bool decodeBl(uint32_t i, uintptr_t pc, uintptr_t &target) {
  if ((i & 0xFC000000u) != 0x94000000u) return false;
  const int64_t imm = sext(i & 0x03FFFFFFu, 26);
  target = pc + static_cast<uint64_t>(imm * 4);
  return true;
}

constexpr uint32_t kPaciasp = 0xD503233Fu;
constexpr uint32_t kRet = 0xD65F03C0u;

bool isBti(uint32_t i) {
  return i == 0xD503241Fu || i == 0xD503245Fu || i == 0xD503249Fu ||
         i == 0xD50324DFu;
}

// Instructions that only appear at function entry (stack alloc).
bool isPrologueInsn(uint32_t i) {
  // STP Xt,Xt2,[sp,#-imm]!   (also SIMD d regs)
  if (((i & 0xFFC00000u) == 0xA9800000u || (i & 0xFFC00000u) == 0x6D800000u) &&
      ((i >> 5) & 31) == 31 && (i & (1u << 21)))
    return true;
  // STR Xt,[sp,#-imm]!
  if ((i & 0xFFE00C00u) == 0xF8000C00u && ((i >> 5) & 31) == 31 &&
      (i & (1u << 20)))
    return true;
  // SUB sp, sp, #imm
  if ((i & 0xFF8003FFu) == 0xD10003FFu) return true;
  return false;
}

struct EhQuery {
  uintptr_t pc;
  uintptr_t hdr;
};

int ehPhdrCb(dl_phdr_info *info, size_t, void *data) {
  auto *q = static_cast<EhQuery *>(data);
  bool inside = false;
  uintptr_t hdr = 0;
  for (int i = 0; i < info->dlpi_phnum; ++i) {
    const auto &p = info->dlpi_phdr[i];
    const uintptr_t s = info->dlpi_addr + p.p_vaddr;
    if (p.p_type == PT_LOAD && q->pc >= s && q->pc < s + p.p_memsz)
      inside = true;
    else if (p.p_type == PT_GNU_EH_FRAME)
      hdr = s;
  }
  if (inside) q->hdr = hdr;
  return inside ? 1 : 0;
}

// Exact function start from .eh_frame_hdr binary search table.
uintptr_t ehFuncStart(uintptr_t pc) {
  EhQuery q{pc, 0};
  dl_iterate_phdr(ehPhdrCb, &q);
  if (!q.hdr) return 0;
  const auto *h = reinterpret_cast<const uint8_t *>(q.hdr);
  // version 1, eh_frame_ptr pcrel|sdata4, count udata4, table datarel|sdata4
  if (h[0] != 1 || h[1] != 0x1B || h[2] != 0x03 || h[3] != 0x3B) return 0;
  const uint32_t cnt = *reinterpret_cast<const uint32_t *>(h + 8);
  if (!cnt) return 0;
  const auto *t = reinterpret_cast<const int32_t *>(h + 12);
  auto startOf = [&](uint32_t i) {
    return q.hdr + static_cast<uintptr_t>(static_cast<int64_t>(t[i * 2]));
  };
  uint32_t lo = 0, hi = cnt;
  while (lo < hi) {
    const uint32_t mid = (lo + hi) / 2;
    if (startOf(mid) <= pc) lo = mid + 1;
    else hi = mid;
  }
  if (!lo) return 0;
  const uintptr_t start = startOf(lo - 1);
  if (pc - start > 0x100000) return 0; // sanity: pc in a gap
  return start;
}

uintptr_t heuristicFuncStart(const Section &text, uintptr_t from,
                             size_t maxWalk) {
  const uintptr_t lo =
      from > text.base + maxWalk ? from - maxWalk : text.base;
  for (uintptr_t a = from & ~3ull; a >= lo && a >= text.base; a -= 4) {
    if (!isPrologueInsn(insnAt(a))) {
      if (a == text.base) break;
      continue;
    }
    uintptr_t p = a;
    while (p - 4 >= text.base) {
      const uint32_t prev = insnAt(p - 4);
      if (isPrologueInsn(prev) || prev == kPaciasp || isBti(prev)) {
        p -= 4;
      } else {
        break;
      }
    }
    return p;
  }
  return 0;
}

uintptr_t findFuncStart(const Section &text, uintptr_t from, size_t maxWalk) {
  if (const uintptr_t s = ehFuncStart(from); s && text.contains(s)) return s;
  return heuristicFuncStart(text, from, maxWalk);
}

using StrSets = std::vector<std::vector<uintptr_t>>;

std::vector<Section> collectGots(std::string_view moduleName) {
  std::vector<Section> out;
  Section s;
  if (getSection(moduleName, ".got", s)) out.push_back(s);
  if (getSection(moduleName, ".data.rel.ro", s)) out.push_back(s);
  return out;
}

// One pass over .text. sets[i] = addresses of string i.
// Returns xref sites per string. Handles:
//   ADR, ADRP+ADD, ADRP+LDR (GOT slot holding string ptr), LDR literal.
std::vector<std::vector<uintptr_t>>
scanMulti(const Section &text, const std::vector<Section> &gots,
          const StrSets &sets) {
  std::vector<std::vector<uintptr_t>> out(sets.size());
  std::unordered_multimap<uintptr_t, size_t> addrMap;
  std::unordered_set<uintptr_t> pages;
  for (size_t i = 0; i < sets.size(); ++i) {
    for (auto a : sets[i]) {
      addrMap.emplace(a, i);
      pages.insert(a & ~0xFFFull);
    }
  }
  if (addrMap.empty()) return out;

  auto hit = [&](uintptr_t a, uintptr_t pc) {
    auto r = addrMap.equal_range(a);
    for (auto it = r.first; it != r.second; ++it) {
      auto &v = out[it->second];
      if (v.empty() || v.back() != pc) v.push_back(pc);
    }
  };
  auto inGot = [&](uintptr_t a) {
    for (const auto &g : gots)
      if (g.contains(a)) return true;
    return false;
  };
  auto gotPage = [&](uintptr_t page) {
    for (const auto &g : gots)
      if (page + 0x1000 > g.base && page < g.base + g.size) return true;
    return false;
  };

  const uintptr_t end = text.base + text.size - 4;
  for (uintptr_t pc = text.base; pc <= end; pc += 4) {
    const uint32_t i = insnAt(pc);

    uintptr_t adrTarget = 0;
    if (decodeAdr(i, pc, adrTarget)) {
      hit(adrTarget, pc);
      continue;
    }

    // LDR Xt, literal  (64-bit)
    if ((i & 0xFF000000u) == 0x58000000u) {
      const int64_t imm = sext((i >> 5) & 0x7FFFF, 19);
      const uintptr_t lit = pc + static_cast<uint64_t>(imm * 4);
      if (text.contains(lit) && (lit & 7) == 0 && lit + 8 <= text.base + text.size)
        hit(*reinterpret_cast<const uintptr_t *>(lit), pc);
      continue;
    }

    int rd = 0;
    uintptr_t page = 0;
    if (!decodeAdrp(i, pc, rd, page)) continue;

    const bool strPage = pages.count(page) != 0;
    const bool gPage = gotPage(page);
    if (!strPage && !gPage) continue;

    for (int k = 1; k <= 6 && pc + k * 4 <= end; ++k) {
      const uint32_t n = insnAt(pc + k * 4);
      int rd2 = 0, rn = 0;
      uint64_t imm = 0;
      if (strPage && decodeAddImm(n, rd2, rn, imm) && rn == rd) {
        hit(page + imm, pc);
        break;
      }
      // LDR Xt, [Xn, #imm]  (64-bit, unsigned offset)
      if (gPage && (n & 0xFFC00000u) == 0xF9400000u &&
          static_cast<int>((n >> 5) & 31) == rd) {
        const uintptr_t slot = page + (((n >> 10) & 0xFFF) << 3);
        if (inGot(slot) && slot + 8 <= slot + 8) {
          hit(*reinterpret_cast<const uintptr_t *>(slot), pc);
          break;
        }
      }
    }
  }
  return out;
}

[[maybe_unused]] std::vector<uintptr_t> scanStringXrefsOld(const Section &text,
                                       const std::vector<uintptr_t> &strs) {
  std::vector<uintptr_t> out;
  if (strs.empty()) return out;
  const uintptr_t end = text.base + text.size - 4;
  for (uintptr_t pc = text.base; pc <= end; pc += 4) {
    const uint32_t i = insnAt(pc);

    uintptr_t adrTarget = 0;
    if (decodeAdr(i, pc, adrTarget)) {
      if (std::find(strs.begin(), strs.end(), adrTarget) != strs.end())
        out.push_back(pc);
      continue;
    }

    int rd = 0;
    uintptr_t page = 0;
    if (!decodeAdrp(i, pc, rd, page)) continue;

    // fast filter: any string in this page?
    bool pageHit = false;
    for (auto s : strs) {
      if (s >= page && s < page + 0x1000) {
        pageHit = true;
        break;
      }
    }
    if (!pageHit) continue;

    // ADD may be scheduled a few insns later.
    for (int k = 1; k <= 6 && pc + k * 4 <= end; ++k) {
      int rd2 = 0, rn = 0;
      uint64_t imm = 0;
      if (!decodeAddImm(insnAt(pc + k * 4), rd2, rn, imm)) continue;
      if (rn != rd) continue;
      const uintptr_t addr = page + imm;
      if (std::find(strs.begin(), strs.end(), addr) != strs.end()) {
        out.push_back(pc);
        break;
      }
    }
  }
  return out;
}

std::vector<uintptr_t> findStringAddrs(const Section &ro, std::string_view str,
                                       bool exact) {
  std::vector<uintptr_t> out;
  std::string needle(str);
  needle.push_back('\0');
  const auto *base = reinterpret_cast<const uint8_t *>(ro.base);
  size_t off = 0;
  while (off + needle.size() <= ro.size) {
    const void *m =
        memmem(base + off, ro.size - off, needle.data(), needle.size());
    if (!m) break;
    const auto addr = reinterpret_cast<uintptr_t>(m);
    const size_t pos = addr - ro.base;
    if (!exact || pos == 0 || base[pos - 1] == 0) out.push_back(addr);
    off = pos + 1;
  }
  return out;
}

uintptr_t nthBlAfter(uintptr_t from, int n, size_t maxBytes,
                     const Section &text) {
  int seen = 0;
  for (uintptr_t a = from; a < from + maxBytes && text.contains(a); a += 4) {
    uintptr_t t = 0;
    if (decodeBl(insnAt(a), a, t) && ++seen == n) return t;
  }
  return 0;
}

std::vector<uintptr_t> findCallSites(const Section &text, uintptr_t func) {
  std::vector<uintptr_t> out;
  const uintptr_t end = text.base + text.size - 4;
  for (uintptr_t a = text.base; a <= end; a += 4) {
    uintptr_t t = 0;
    if (decodeBl(insnAt(a), a, t) && t == func) out.push_back(a);
  }
  return out;
}

#endif // __aarch64__

} // namespace

std::vector<uintptr_t> findXrefs(std::string_view str,
                                 std::string_view moduleName,
                                 bool exactString) {
#if defined(__aarch64__)
  if (str.empty() || moduleName.empty()) return {};

  std::string key;
  key.append(moduleName).append("::").append(exactString ? "E:" : "S:")
      .append(str);
  {
    std::lock_guard lock(gCacheMutex);
    auto it = gXrefCache.find(key);
    if (it != gXrefCache.end()) return it->second;
  }

  Section ro, text;
  if (!getSection(moduleName, ".rodata", ro) ||
      !getSection(moduleName, ".text", text)) {
    preloaderLogger.warn("resolveXref: sections not found in {}", moduleName);
    return {};
  }

  const auto strs = findStringAddrs(ro, str, exactString);
  if (strs.empty()) {
    preloaderLogger.warn("resolveXref: string not found: {}", str);
    return {};
  }

  auto xrefs = scanMulti(text, collectGots(moduleName), StrSets{strs})[0];
  std::lock_guard lock(gCacheMutex);
  gXrefCache[key] = xrefs;
  return xrefs;
#else
  preloaderLogger.error("resolveXref: arm64 only");
  return {};
#endif
}

void prewarmXrefs(std::span<const std::string_view> strs,
                  std::string_view moduleName, bool exactString) {
#if defined(__aarch64__)
  if (strs.empty() || moduleName.empty()) return;
  Section ro, text;
  if (!getSection(moduleName, ".rodata", ro) ||
      !getSection(moduleName, ".text", text))
    return;

  std::vector<std::string> keys;
  StrSets sets;
  for (const auto s : strs) {
    if (s.empty()) continue;
    std::string key;
    key.append(moduleName).append("::").append(exactString ? "E:" : "S:")
        .append(s);
    {
      std::lock_guard lock(gCacheMutex);
      if (gXrefCache.count(key)) continue;
    }
    auto addrs = findStringAddrs(ro, s, exactString);
    if (addrs.empty()) {
      preloaderLogger.warn("prewarmXrefs: string not found: {}", s);
      continue;
    }
    keys.push_back(std::move(key));
    sets.push_back(std::move(addrs));
  }
  if (sets.empty()) return;

  auto res = scanMulti(text, collectGots(moduleName), sets);
  std::lock_guard lock(gCacheMutex);
  for (size_t i = 0; i < keys.size(); ++i)
    gXrefCache[keys[i]] = std::move(res[i]);
#else
  (void)strs; (void)moduleName; (void)exactString;
#endif
}

uintptr_t resolveXref(std::string_view str, std::string_view moduleName,
                      const XrefOpts &o) {
#if defined(__aarch64__)
  const auto xrefs = findXrefs(str, moduleName, o.exactString);
  if (o.xrefIndex < 0 || static_cast<size_t>(o.xrefIndex) >= xrefs.size()) {
    preloaderLogger.warn("resolveXref: xref index {} out of range ({} found)",
                         o.xrefIndex, xrefs.size());
    return 0;
  }

  Section text;
  if (!getSection(moduleName, ".text", text)) return 0;

  uintptr_t addr = xrefs[o.xrefIndex] +
                   static_cast<uintptr_t>(static_cast<int64_t>(o.insnOffset) * 4);
  if (!text.contains(addr)) return 0;

  if (o.callHops > 0) {
    return nthBlAfter(addr, o.callHops, o.maxForward, text);
  }

  if (o.callHops < 0) {
    uintptr_t func = findFuncStart(text, addr, o.maxWalkBack);
    for (int level = 0; level < -o.callHops; ++level) {
      if (!func) return 0;
      const auto sites = findCallSites(text, func);
      if (o.callerIndex < 0 ||
          static_cast<size_t>(o.callerIndex) >= sites.size())
        return 0;
      func = findFuncStart(text, sites[o.callerIndex], o.maxWalkBack);
    }
    return func;
  }

  if (o.toFuncStart) return findFuncStart(text, addr, o.maxWalkBack);
  return addr;
#else
  (void)str; (void)moduleName; (void)o;
  return 0;
#endif
}

uintptr_t resolveXref(std::string_view str, int hopLevel,
                      std::string_view moduleName) {
  XrefOpts o;
  o.insnOffset = hopLevel;
  o.toFuncStart = false;
  return resolveXref(str, moduleName, o);
}

} // namespace pl::memory

