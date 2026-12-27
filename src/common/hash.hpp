#pragma once

#include <cstddef>

namespace dex::detail {

// A note on the hash functions of maps keyed by strings (MethodIdHash, SvHash,
// ...): they are not noexcept, on purpose.  libstdc++ keeps a key's hash code
// in the map only when the hash function may throw.  For a noexcept one it hashes
// every key again each time the map grows, and a lookup compares whole keys that
// different codes would have ruled out.  That made the cross-references about a
// quarter slower to build.

/** Mix @p value into @p seed, to hash a value made of several parts (the
 *  boost-style combiner).  Internal: included only by .cpp files. */
inline void hash_combine(std::size_t &seed, std::size_t value) noexcept
{
    seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
}

} // namespace dex::detail
