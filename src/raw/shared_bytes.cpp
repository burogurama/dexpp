#include "raw/shared_bytes.hpp"

#include <utility>

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#define DEXPP_HAS_MMAP 1
#endif

#include "raw/file_io.hpp"

namespace dex::raw {

SharedBytes::SharedBytes(std::vector<uint8_t> memory)
{
    auto owner = std::make_shared<const std::vector<uint8_t>>(std::move(memory));
    bytes_ = *owner;
    owner_ = std::move(owner);
}

std::expected<SharedBytes, Error> SharedBytes::open_file(const std::string &path)
{
    if (auto mapped = map_file(path))
        return std::move(*mapped);
    // Reading the file also says what is wrong with a path that is not a
    // readable file.
    return read_whole_file(path).transform(
        [](std::vector<uint8_t> memory) { return SharedBytes(std::move(memory)); });
}

SharedBytes SharedBytes::subrange(std::span<const uint8_t> part) const
{
    SharedBytes out = *this;
    out.bytes_ = part;
    return out;
}

std::optional<SharedBytes> SharedBytes::map_file(const std::string &path)
{
#ifdef DEXPP_HAS_MMAP
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return std::nullopt;

    struct stat st;
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size == 0) {
        ::close(fd);
        return std::nullopt;
    }

    const auto size = static_cast<std::size_t>(st.st_size);
    void *addr = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd); // the mapping keeps its own reference
    if (addr == MAP_FAILED)
        return std::nullopt;

    SharedBytes out;
    out.owner_ = std::shared_ptr<const void>(
        addr, [size](const void *mapping) { ::munmap(const_cast<void *>(mapping), size); });
    out.bytes_ = {static_cast<const uint8_t *>(addr), size};
    out.is_mapped_ = true;
    return out;
#else
    (void)path;
    return std::nullopt;
#endif
}

} // namespace dex::raw
