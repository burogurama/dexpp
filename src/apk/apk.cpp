#include "apk/apk.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string_view>

#include "analysis/apk_loader.hpp"
#include "apk/apk_build_state.hpp"
#include "apk/axml.hpp"
#include "raw/shared_bytes.hpp"
#include "raw/zip.hpp"

namespace dex::apk {

namespace detail {

struct ApkImpl
{
    raw::SharedBytes archive;
    /** Prefixes error messages: the path given to open(), or the label given
     *  to from_buffer(). */
    std::string label;

    // Each *_built flag is set last, when the result is complete.
    mutable std::once_flag manifest_flag;
    mutable std::atomic<bool> manifest_built{false};
    mutable std::optional<Manifest> manifest_cache;
    /** Set, by the same call_once, when the archive has a manifest entry that
     *  cannot be used.  Empty when the manifest decoded and when the archive
     *  has no such entry. */
    mutable std::optional<Error> manifest_error;

    /** One analysis per distinct ApkLoadOptions, in the order of first use.
     *  A program normally uses one setting, so a linear search is enough. */
    struct CachedAnalysis
    {
        ApkLoadOptions options;
        std::expected<AnalysisContext, Error> result;
    };
    mutable std::mutex analysis_mutex;
    mutable std::vector<CachedAnalysis> analysis_cache;

    mutable std::once_flag resources_flag;
    mutable std::atomic<bool> resources_built{false};
    mutable std::optional<ResourceTable> resources_cache;
    /** As manifest_error, for resources.arsc. */
    mutable std::optional<Error> resources_error;

    mutable std::once_flag signing_flag;
    mutable SigningInfo signing_cache;

    std::span<const uint8_t> span() const { return archive.bytes(); }
};

} // namespace detail

using detail::ApkImpl;

Apk::Apk(std::shared_ptr<ApkImpl> impl) : impl_(std::move(impl)) {}

namespace {

/** The one place where archive bytes become an ApkImpl, for open() and both
 *  from_buffer() overloads, so bytes from memory get exactly the checks that
 *  bytes from a file get. */
std::expected<std::shared_ptr<ApkImpl>, Error> make_impl(raw::SharedBytes archive,
                                                         std::string label)
{
    auto impl = std::make_shared<ApkImpl>();
    impl->archive = std::move(archive);
    impl->label = std::move(label);

    // Validate it is actually a ZIP now, so opening fails fast on bad bytes
    // rather than at first entry access.
    auto names = raw::zip::entry_names(impl->span());
    if (!names.has_value()) {
        return std::unexpected(
            Error{ErrorCode::InvalidApk, impl->label + ": " + names.error().message});
    }
    return impl;
}

/** The bytes of the first archive entry named @p name, the one
 *  raw::zip::read_entry(name) takes.  nullopt when the archive has no such
 *  entry, which is not an error.  An entry that is there but cannot be
 *  extracted (damaged, or a compression method the reader does not have) is
 *  an InvalidApk error. */
std::expected<std::optional<std::vector<uint8_t>>, Error> read_first_entry(const ApkImpl &impl,
                                                                           std::string_view name)
{
    auto all = raw::zip::entries(impl.span());
    if (!all.has_value()) {
        // make_impl() checked the archive, so this cannot happen.  Report it
        // anyway rather than say the entry is missing.
        return std::unexpected(
            Error{ErrorCode::InvalidApk, impl.label + ": " + all.error().message});
    }
    auto it = std::find_if(all->begin(), all->end(),
                           [&](const raw::zip::Entry &entry) { return entry.name == name; });
    if (it == all->end())
        return std::nullopt;
    auto data = raw::zip::read_entry(impl.span(), *it);
    if (!data.has_value()) {
        return std::unexpected(Error{ErrorCode::InvalidApk, impl.label + ": " + std::string(name) +
                                                                ": " + data.error().message});
    }
    return std::move(*data);
}

/** Fill the manifest or the reason why it cannot be used. */
void decode_manifest(const Apk &apk, const ApkImpl &impl)
{
    constexpr std::string_view kName = "AndroidManifest.xml";
    auto data = read_first_entry(impl, kName);
    if (!data.has_value()) {
        impl.manifest_error = std::move(data.error());
        return;
    }
    if (!data->has_value())
        return; // no manifest: nothing to return, and no error
    auto doc = axml::parse(std::span<const uint8_t>(**data));
    if (!doc.has_value()) {
        impl.manifest_error = Error{ErrorCode::InvalidXml, impl.label + ": " + std::string(kName) +
                                                               ": " + doc.error().message};
        return;
    }
    // Boolean and integer attributes may be resource references; the
    // resource table resolves them (resources() has its own once_flag).
    // A table that cannot be decoded resolves nothing: the manifest is
    // still returned, and resources_error() tells about the table.
    impl.manifest_cache.emplace(std::move(*doc), apk.resources());
}

/** Fill the resource table or the reason why it cannot be used. */
void decode_resources(const ApkImpl &impl)
{
    constexpr std::string_view kName = "resources.arsc";
    auto data = read_first_entry(impl, kName);
    if (!data.has_value()) {
        impl.resources_error = std::move(data.error());
        return;
    }
    if (!data->has_value())
        return; // no resource table: nothing to return, and no error
    auto table = ResourceTable::parse(std::span<const uint8_t>(**data));
    if (!table.has_value()) {
        impl.resources_error =
            Error{ErrorCode::InvalidResources,
                  impl.label + ": " + std::string(kName) + ": " + table.error().message};
        return;
    }
    impl.resources_cache.emplace(std::move(*table));
}

} // namespace

std::expected<Apk, Error> Apk::open(const std::string &path)
{
    auto archive = raw::SharedBytes::open_file(path);
    if (!archive)
        return std::unexpected(std::move(archive.error()));
    return make_impl(std::move(*archive), path).transform([](std::shared_ptr<ApkImpl> impl) {
        return Apk(std::move(impl));
    });
}

std::expected<Apk, Error> Apk::from_buffer(std::vector<uint8_t> bytes, const std::string &label)
{
    return make_impl(raw::SharedBytes(std::move(bytes)), label)
        .transform([](std::shared_ptr<ApkImpl> impl) { return Apk(std::move(impl)); });
}

std::expected<Apk, Error> Apk::from_buffer(std::span<const uint8_t> bytes, const std::string &label)
{
    return from_buffer(std::vector<uint8_t>(bytes.begin(), bytes.end()), label);
}

std::vector<std::string> Apk::entries() const
{
    auto names = raw::zip::entry_names(impl_->span());
    return names.has_value() ? std::move(*names) : std::vector<std::string>{};
}

std::optional<std::vector<uint8_t>> Apk::read(std::string_view name) const
{
    auto data = raw::zip::read_entry(impl_->span(), name);
    if (!data.has_value())
        return std::nullopt;
    return std::move(*data);
}

const Manifest *Apk::manifest() const
{
    std::call_once(impl_->manifest_flag, [this] {
        decode_manifest(*this, *impl_);
        impl_->manifest_built.store(true, std::memory_order_release);
    });
    return impl_->manifest_cache.has_value() ? &*impl_->manifest_cache : nullptr;
}

std::optional<Error> Apk::manifest_error() const
{
    manifest(); // decodes the manifest once, and sets the error with it
    return impl_->manifest_error;
}

std::expected<AnalysisContext, Error> Apk::analysis(const ApkLoadOptions &options) const
{
    // The lock is held while the context is built, so two threads asking for
    // the same options build it once, as std::call_once did.  If the build
    // throws (out of memory), nothing is cached and a later call tries again.
    std::lock_guard<std::mutex> lock(impl_->analysis_mutex);
    for (const ApkImpl::CachedAnalysis &cached : impl_->analysis_cache)
        if (cached.options == options)
            return cached.result;
    std::expected<AnalysisContext, Error> result =
        dex::detail::ApkLoader::load(impl_->archive, impl_->label, options);
    impl_->analysis_cache.push_back({options, result});
    return result;
}

const ResourceTable *Apk::resources() const
{
    std::call_once(impl_->resources_flag, [this] {
        decode_resources(*impl_);
        impl_->resources_built.store(true, std::memory_order_release);
    });
    return impl_->resources_cache.has_value() ? &*impl_->resources_cache : nullptr;
}

std::optional<Error> Apk::resources_error() const
{
    resources(); // decodes the table once, and sets the error with it
    return impl_->resources_error;
}

std::optional<std::string_view> Apk::resolve_string(uint32_t reference_id) const
{
    const ResourceTable *table = resources();
    if (!table)
        return std::nullopt;
    return table->resolve_string(reference_id);
}

const SigningInfo &Apk::signing() const
{
    std::call_once(impl_->signing_flag,
                   [this] { impl_->signing_cache = parse_signing_info(impl_->span()); });
    return impl_->signing_cache;
}

bool detail::ApkBuildState::has_manifest(const Apk &apk)
{
    return apk.impl_->manifest_built.load(std::memory_order_acquire);
}

bool detail::ApkBuildState::has_resources(const Apk &apk)
{
    return apk.impl_->resources_built.load(std::memory_order_acquire);
}

} // namespace dex::apk
