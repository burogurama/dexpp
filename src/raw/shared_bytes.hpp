#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/error.hpp"

namespace dex::raw {

/** Read-only bytes together with what keeps them alive: a block of memory or a
 *  file mapping.  Copies share the same bytes.  The last copy frees the memory
 *  or removes the mapping.
 *
 *  A mapped file costs address space, not memory: the system loads only the
 *  pages an analysis reads, and can drop them again.  In return the file must
 *  not be changed or cut short while a copy is alive.  Reading past the new end
 *  of a mapped file stops the process with SIGBUS.  Deleting the file, or
 *  renaming another one over it, is safe. */
class SharedBytes
{
  public:
    SharedBytes() = default;
    explicit SharedBytes(std::vector<uint8_t> memory);

    /** The file at @p path: mapped where possible, else read into memory.  The
     *  errors are those of read_whole_file(). */
    static std::expected<SharedBytes, Error> open_file(const std::string &path);

    std::span<const uint8_t> bytes() const { return bytes_; }

    /** True when the bytes are a file mapping. */
    bool is_mapped() const { return is_mapped_; }

    /** The same mapping or memory block, showing only @p part, which must lie
     *  inside bytes(). */
    SharedBytes subrange(std::span<const uint8_t> part) const;

  private:
    /** The mapped file, or nullopt when it cannot be mapped: it does not
     *  exist, it is not a regular file, it is empty, or the system has no
     *  mmap (Windows). */
    static std::optional<SharedBytes> map_file(const std::string &path);

    std::shared_ptr<const void> owner_;
    std::span<const uint8_t> bytes_;
    bool is_mapped_ = false;
};

} // namespace dex::raw
