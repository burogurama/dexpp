// SharedBytes: a file's bytes, mapped or in memory, kept alive by every copy
// and every subrange.  The sanitizer builds fail here on a use after free.

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "raw/file_io.hpp"
#include "raw/shared_bytes.hpp"

using dex::raw::SharedBytes;

namespace {

#if defined(__unix__) || defined(__APPLE__)
constexpr bool kSystemMapsFiles = true;
#else
constexpr bool kSystemMapsFiles = false;
#endif

std::vector<uint8_t> to_vector(std::span<const uint8_t> bytes)
{
    return {bytes.begin(), bytes.end()};
}

} // namespace

TEST(SharedBytes, OpenFileHasTheBytesOfTheFile)
{
    const std::string path = "tests/data/classes.dex";
    auto file = SharedBytes::open_file(path);
    ASSERT_TRUE(file.has_value()) << file.error().message;
    EXPECT_EQ(file->is_mapped(), kSystemMapsFiles);
    EXPECT_EQ(to_vector(file->bytes()), dex::raw::read_whole_file(path).value());
}

TEST(SharedBytes, OpenFileReportsTheErrorsOfReadWholeFile)
{
    for (const std::string path : {"tests/data", "tests/data/no_such_file.bin"}) {
        auto file = SharedBytes::open_file(path);
        ASSERT_FALSE(file.has_value()) << path;
        auto expected = dex::raw::read_whole_file(path);
        EXPECT_EQ(file.error().code, expected.error().code) << path;
        EXPECT_EQ(file.error().message, expected.error().message);
    }
}

TEST(SharedBytes, AnEmptyFileHasNoBytes)
{
    const auto path = std::filesystem::temp_directory_path() / "dexpp_shared_bytes_empty.bin";
    std::ofstream(path, std::ios::binary).flush();
    auto file = SharedBytes::open_file(path.string());
    std::filesystem::remove(path);
    ASSERT_TRUE(file.has_value()) << file.error().message;
    EXPECT_TRUE(file->bytes().empty());
}

TEST(SharedBytes, ASubrangeKeepsTheMemoryAlive)
{
    SharedBytes part;
    {
        SharedBytes all(std::vector<uint8_t>{1, 2, 3, 4, 5});
        part = all.subrange(all.bytes().subspan(1, 3));
        EXPECT_EQ(part.bytes().data(), all.bytes().data() + 1) << "the bytes were copied";
        EXPECT_FALSE(part.is_mapped());
    }
    EXPECT_EQ(to_vector(part.bytes()), (std::vector<uint8_t>{2, 3, 4}));
}

// Deleting a mapped file is safe: its bytes stay until the last copy is gone.
// (Windows has no mapping here, and the file is closed once it is read.)
TEST(SharedBytes, ASubrangeOutlivesTheFile)
{
    const auto path = std::filesystem::temp_directory_path() / "dexpp_shared_bytes.bin";
    const std::vector<uint8_t> content(100'000, 0x5a);
    std::ofstream(path, std::ios::binary)
        .write(reinterpret_cast<const char *>(content.data()),
               static_cast<std::streamsize>(content.size()));
    SharedBytes part;
    {
        auto all = SharedBytes::open_file(path.string());
        ASSERT_TRUE(all.has_value()) << all.error().message;
        part = all->subrange(all->bytes().last(70'000));
        EXPECT_EQ(part.is_mapped(), kSystemMapsFiles);
    }
    std::filesystem::remove(path);
    EXPECT_EQ(to_vector(part.bytes()), std::vector<uint8_t>(70'000, 0x5a));
}
