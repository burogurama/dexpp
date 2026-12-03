// Tests for Apk::manifest_error() and Apk::resources_error(): an APK without
// a manifest or a resource table is told apart from an APK whose manifest or
// table is there but cannot be used.  The damaged archives are built in
// memory.

#include <gtest/gtest.h>

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../raw/zip_builder.hpp"
#include "dex.hpp"

using namespace dex;
using namespace dex::apk;

namespace {

constexpr const char *kManifest = "AndroidManifest.xml";
constexpr const char *kResources = "resources.arsc";

/** Bytes that are neither binary XML nor a resource table. */
std::vector<uint8_t> text_bytes()
{
    const std::string_view text = "this is plain text, not a compiled Android file";
    return std::vector<uint8_t>(text.begin(), text.end());
}

/** One entry of a real fixture APK. */
std::vector<uint8_t> entry_of(const std::string &apk_path, const std::string &name)
{
    std::expected<Apk, Error> apk = Apk::open(apk_path);
    EXPECT_TRUE(apk.has_value()) << apk_path;
    std::optional<std::vector<uint8_t>> bytes = apk->read(name);
    EXPECT_TRUE(bytes.has_value()) << name;
    return bytes.value_or(std::vector<uint8_t>{});
}

/** An entry that says it is deflated but whose data is not a DEFLATE
 *  stream, so it cannot be extracted. */
ZipEntrySpec damaged_entry(std::string name)
{
    return {std::move(name), 8, std::vector<uint8_t>(32, 0xFF), 100};
}

/** An entry with a compression method the reader does not have (12 is
 *  bzip2). */
ZipEntrySpec unsupported_entry(std::string name)
{
    return {std::move(name), 12, text_bytes(), 100};
}

Apk open_zip(const std::vector<ZipEntrySpec> &entries, const std::string &label = "test.apk")
{
    std::expected<Apk, Error> apk = Apk::from_buffer(build_zip(entries), label);
    EXPECT_TRUE(apk.has_value()) << (apk.has_value() ? "" : apk.error().message);
    return std::move(*apk);
}

} // namespace

// ===== manifest ==============================================================

TEST(ApkManifestError, NoManifestIsNotAnError)
{
    Apk apk = open_zip({stored_entry("classes.dex", text_bytes())});
    EXPECT_EQ(apk.manifest(), nullptr);
    EXPECT_FALSE(apk.manifest_error().has_value());

    // The same for an archive from a file, which holds only DEX files.
    std::expected<Apk, Error> multidex = Apk::open("tests/data/multidex.apk");
    ASSERT_TRUE(multidex.has_value());
    EXPECT_EQ(multidex->manifest(), nullptr);
    EXPECT_FALSE(multidex->manifest_error().has_value());
}

TEST(ApkManifestError, PlaceholderManifestOfAFixtureIsInvalidXml)
{
    // app.apk and nodex.apk hold a few bytes of text under the manifest's
    // name.  That is a manifest entry that cannot be decoded, not a missing
    // one.  The message starts with the path given to open().
    for (const char *path : {"tests/data/app.apk", "tests/data/nodex.apk"}) {
        std::expected<Apk, Error> apk = Apk::open(path);
        ASSERT_TRUE(apk.has_value()) << path;
        EXPECT_EQ(apk->manifest(), nullptr) << path;
        std::optional<Error> error = apk->manifest_error();
        ASSERT_TRUE(error.has_value()) << path;
        EXPECT_EQ(error->code, ErrorCode::InvalidXml) << path;
        EXPECT_TRUE(error->message.starts_with(std::string(path) + ": AndroidManifest.xml: "))
            << error->message;
    }
}

TEST(ApkManifestError, GoodManifestHasNoError)
{
    std::expected<Apk, Error> apk = Apk::open("tests/data/sample.apk");
    ASSERT_TRUE(apk.has_value());
    // The error can be asked first: it decodes the manifest.
    EXPECT_FALSE(apk->manifest_error().has_value());
    ASSERT_NE(apk->manifest(), nullptr);
    EXPECT_EQ(apk->manifest()->package(), "com.example.dexpp");
}

TEST(ApkManifestError, DamagedEntryIsInvalidApk)
{
    Apk apk = open_zip({damaged_entry(kManifest)});
    EXPECT_EQ(apk.manifest(), nullptr);
    std::optional<Error> error = apk.manifest_error();
    ASSERT_TRUE(error.has_value());
    EXPECT_EQ(error->code, ErrorCode::InvalidApk);
    EXPECT_TRUE(error->message.starts_with("test.apk: AndroidManifest.xml: ")) << error->message;
    EXPECT_TRUE(error->problems.empty());
}

TEST(ApkManifestError, UnsupportedCompressionIsInvalidApk)
{
    Apk apk = open_zip({unsupported_entry(kManifest)});
    EXPECT_EQ(apk.manifest(), nullptr);
    std::optional<Error> error = apk.manifest_error();
    ASSERT_TRUE(error.has_value());
    EXPECT_EQ(error->code, ErrorCode::InvalidApk);
    EXPECT_EQ(error->message, "test.apk: AndroidManifest.xml: unsupported compression method 12");
}

TEST(ApkManifestError, NotBinaryXmlIsInvalidXml)
{
    Apk apk = open_zip({stored_entry(kManifest, text_bytes())});
    EXPECT_EQ(apk.manifest(), nullptr);
    std::optional<Error> error = apk.manifest_error();
    ASSERT_TRUE(error.has_value());
    EXPECT_EQ(error->code, ErrorCode::InvalidXml);
    EXPECT_TRUE(error->message.starts_with("test.apk: AndroidManifest.xml: ")) << error->message;

    // An empty entry is not a document either.
    Apk empty = open_zip({stored_entry(kManifest, {})});
    EXPECT_EQ(empty.manifest(), nullptr);
    ASSERT_TRUE(empty.manifest_error().has_value());
    EXPECT_EQ(empty.manifest_error()->code, ErrorCode::InvalidXml);
}

TEST(ApkManifestError, MessageStartsWithTheLabelOrThePath)
{
    // from_buffer() without a label uses "<apk>".
    std::expected<Apk, Error> unnamed =
        Apk::from_buffer(build_zip({stored_entry(kManifest, text_bytes())}));
    ASSERT_TRUE(unnamed.has_value());
    ASSERT_TRUE(unnamed->manifest_error().has_value());
    EXPECT_TRUE(unnamed->manifest_error()->message.starts_with("<apk>: AndroidManifest.xml: "))
        << unnamed->manifest_error()->message;

    Apk labelled = open_zip({stored_entry(kManifest, text_bytes())}, "upload-7.apk");
    ASSERT_TRUE(labelled.manifest_error().has_value());
    EXPECT_TRUE(labelled.manifest_error()->message.starts_with("upload-7.apk: "))
        << labelled.manifest_error()->message;
}

TEST(ApkManifestError, TheFirstEntryOfThatNameCounts)
{
    std::vector<uint8_t> good = entry_of("tests/data/sample.apk", kManifest);

    // A good manifest first: the damaged one after it is never looked at.
    Apk good_first = open_zip({stored_entry(kManifest, good), damaged_entry(kManifest)});
    ASSERT_NE(good_first.manifest(), nullptr);
    EXPECT_EQ(good_first.manifest()->package(), "com.example.dexpp");
    EXPECT_FALSE(good_first.manifest_error().has_value());

    // A damaged one first: the good one after it does not help.
    Apk bad_first = open_zip({damaged_entry(kManifest), stored_entry(kManifest, good)});
    EXPECT_EQ(bad_first.manifest(), nullptr);
    ASSERT_TRUE(bad_first.manifest_error().has_value());
    EXPECT_EQ(bad_first.manifest_error()->code, ErrorCode::InvalidApk);
}

TEST(ApkManifestError, TheAnswerIsKept)
{
    Apk apk = open_zip({stored_entry(kManifest, text_bytes())});
    std::optional<Error> first = apk.manifest_error();
    std::optional<Error> second = apk.manifest_error();
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(first->code, second->code);
    EXPECT_EQ(first->message, second->message);
    EXPECT_EQ(apk.manifest(), nullptr);

    // A copy of the Apk shares the decoded state.
    Apk copy = apk;
    ASSERT_TRUE(copy.manifest_error().has_value());
    EXPECT_EQ(copy.manifest_error()->message, first->message);
}

TEST(ApkManifestError, OnlyANameInAFolderIsNoManifest)
{
    // The manifest is the top-level entry; the same file name in a folder is
    // another entry.
    Apk apk = open_zip({stored_entry("assets/AndroidManifest.xml", text_bytes())});
    EXPECT_EQ(apk.manifest(), nullptr);
    EXPECT_FALSE(apk.manifest_error().has_value());
}

// ===== resources =============================================================

TEST(ApkResourcesError, NoTableIsNotAnError)
{
    Apk apk = open_zip({stored_entry("classes.dex", text_bytes())});
    EXPECT_EQ(apk.resources(), nullptr);
    EXPECT_FALSE(apk.resources_error().has_value());
    EXPECT_FALSE(apk.resolve_string(0x7f010000).has_value());

    std::expected<Apk, Error> app = Apk::open("tests/data/app.apk");
    ASSERT_TRUE(app.has_value());
    EXPECT_EQ(app->resources(), nullptr);
    EXPECT_FALSE(app->resources_error().has_value());
}

TEST(ApkResourcesError, GoodTableHasNoError)
{
    std::expected<Apk, Error> apk = Apk::open("tests/data/sample.apk");
    ASSERT_TRUE(apk.has_value());
    EXPECT_FALSE(apk->resources_error().has_value());
    EXPECT_NE(apk->resources(), nullptr);
}

TEST(ApkResourcesError, DamagedEntryIsInvalidApk)
{
    Apk apk = open_zip({damaged_entry(kResources)});
    EXPECT_EQ(apk.resources(), nullptr);
    std::optional<Error> error = apk.resources_error();
    ASSERT_TRUE(error.has_value());
    EXPECT_EQ(error->code, ErrorCode::InvalidApk);
    EXPECT_TRUE(error->message.starts_with("test.apk: resources.arsc: ")) << error->message;
    EXPECT_TRUE(error->problems.empty());
}

TEST(ApkResourcesError, UnsupportedCompressionIsInvalidApk)
{
    Apk apk = open_zip({unsupported_entry(kResources)});
    EXPECT_EQ(apk.resources(), nullptr);
    std::optional<Error> error = apk.resources_error();
    ASSERT_TRUE(error.has_value());
    EXPECT_EQ(error->code, ErrorCode::InvalidApk);
    EXPECT_EQ(error->message, "test.apk: resources.arsc: unsupported compression method 12");
}

TEST(ApkResourcesError, NotATableIsInvalidResources)
{
    Apk apk = open_zip({stored_entry(kResources, text_bytes())});
    EXPECT_EQ(apk.resources(), nullptr);
    std::optional<Error> error = apk.resources_error();
    ASSERT_TRUE(error.has_value());
    EXPECT_EQ(error->code, ErrorCode::InvalidResources);
    EXPECT_TRUE(error->message.starts_with("test.apk: resources.arsc: ")) << error->message;

    // Binary XML is a compiled Android file, but not a resource table.
    Apk xml = open_zip({stored_entry(kResources, entry_of("tests/data/sample.apk", kManifest))});
    EXPECT_EQ(xml.resources(), nullptr);
    ASSERT_TRUE(xml.resources_error().has_value());
    EXPECT_EQ(xml.resources_error()->code, ErrorCode::InvalidResources);
}

TEST(ApkResourcesError, TheFirstEntryOfThatNameCounts)
{
    std::vector<uint8_t> good = entry_of("tests/data/sample.apk", kResources);

    Apk good_first = open_zip({stored_entry(kResources, good), damaged_entry(kResources)});
    EXPECT_NE(good_first.resources(), nullptr);
    EXPECT_FALSE(good_first.resources_error().has_value());

    Apk bad_first = open_zip({damaged_entry(kResources), stored_entry(kResources, good)});
    EXPECT_EQ(bad_first.resources(), nullptr);
    ASSERT_TRUE(bad_first.resources_error().has_value());
    EXPECT_EQ(bad_first.resources_error()->code, ErrorCode::InvalidApk);
}

TEST(ApkResourcesError, ResolveStringGivesNoValueForATableThatCannotBeDecoded)
{
    Apk apk = open_zip({stored_entry(kResources, text_bytes())});
    EXPECT_FALSE(apk.resolve_string(0x7f010000).has_value());
    // The error is how a caller tells this from an id that is not a string.
    EXPECT_TRUE(apk.resources_error().has_value());
}

// ===== the two together ======================================================

TEST(ApkErrors, ManifestIsStillReadWhenTheTableCannotBeDecoded)
{
    // refs.apk's manifest gives android:debuggable as a reference.  Without a
    // usable table the manifest still decodes, and the value is unknown.
    Apk apk = open_zip({stored_entry(kManifest, entry_of("tests/data/refs.apk", kManifest)),
                        stored_entry(kResources, text_bytes())});
    const Manifest *manifest = apk.manifest();
    ASSERT_NE(manifest, nullptr);
    EXPECT_FALSE(apk.manifest_error().has_value());
    EXPECT_EQ(manifest->package(), "com.dexpp.refs");
    EXPECT_FALSE(manifest->debuggable().has_value());
    EXPECT_TRUE(manifest->debuggable_reference().has_value());
    EXPECT_TRUE(manifest->debuggable_unknown());

    EXPECT_EQ(apk.resources(), nullptr);
    ASSERT_TRUE(apk.resources_error().has_value());
    EXPECT_EQ(apk.resources_error()->code, ErrorCode::InvalidResources);
}

TEST(ApkErrors, EachErrorIsItsOwn)
{
    // A manifest that cannot be decoded next to a good table, and the
    // reverse: one error says nothing about the other entry.
    Apk bad_manifest =
        open_zip({stored_entry(kManifest, text_bytes()),
                  stored_entry(kResources, entry_of("tests/data/sample.apk", kResources))});
    EXPECT_TRUE(bad_manifest.manifest_error().has_value());
    EXPECT_FALSE(bad_manifest.resources_error().has_value());
    EXPECT_NE(bad_manifest.resources(), nullptr);

    Apk bad_table = open_zip({stored_entry(kManifest, entry_of("tests/data/sample.apk", kManifest)),
                              stored_entry(kResources, text_bytes())});
    EXPECT_FALSE(bad_table.manifest_error().has_value());
    EXPECT_NE(bad_table.manifest(), nullptr);
    EXPECT_TRUE(bad_table.resources_error().has_value());
}

TEST(ApkErrors, TheAnalysisDoesNotNeedTheManifest)
{
    // A damaged manifest and a damaged table do not stop the code analysis.
    Apk apk =
        open_zip({stored_entry("classes.dex", entry_of("tests/data/sample.apk", "classes.dex")),
                  damaged_entry(kManifest), damaged_entry(kResources)});
    EXPECT_TRUE(apk.manifest_error().has_value());
    EXPECT_TRUE(apk.resources_error().has_value());
    std::expected<AnalysisContext, Error> ctx = apk.analysis();
    ASSERT_TRUE(ctx.has_value()) << ctx.error().message;
    EXPECT_FALSE(ctx->classes().empty());
}
