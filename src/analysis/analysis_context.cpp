#include "analysis_context.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <exception>
#include <numeric>
#include <system_error>
#include <thread>
#include <unordered_set>

#include "analysis_context_impl.hpp"
#include "apk_loader.hpp"
#include "build_state.hpp"
#include "call_graph_builder.hpp"
#include "cfg_builder.hpp"
#include "class_hierarchy_builder.hpp"
#include "joining_threads.hpp"
#include "raw/file_io.hpp"
#include "raw/parser.hpp"
#include "raw/zip.hpp"
#include "xrefs_builder.hpp"

namespace dex {

using detail::AnalysisContextImpl;

AnalysisContext::AnalysisContext(std::shared_ptr<AnalysisContextImpl> impl) : impl_(std::move(impl))
{
}

// The analysis layer never eagerly decodes the string pool; string_of()
// decodes and caches each string on first use.
constexpr raw::parser::ParseOptions kLazyParse{.decode_strings = false};

// Parse a DEX out of an already-owned buffer, moving it into a new slot on
// success.  @p context prefixes any parse-error message (path / entry name).
static std::expected<void, Error> add_slot(AnalysisContextImpl &impl, raw::SharedBytes buffer,
                                           const std::string &context)
{
    auto dex_result = raw::parser::parse_buffer(buffer.bytes(), kLazyParse);
    if (!dex_result.has_value()) {
        return std::unexpected(Error{ErrorCode::InvalidDex, context + dex_result.error().message});
    }
    impl.dex_files_vec.push_back(std::move(dex_result.value()));
    impl.slots.push_back(std::make_unique<AnalysisContextImpl::DexSlot>(std::move(buffer)));
    return {};
}

// Load a standalone .dex from disk, mapped where the system can do it.
static std::expected<void, Error> load_dex_file(AnalysisContextImpl &impl, const std::string &path)
{
    auto file = raw::SharedBytes::open_file(path);
    if (!file.has_value())
        return std::unexpected(std::move(file.error()));
    return add_slot(impl, std::move(*file), path + ": ");
}

/** Multidex slot number of a ZIP entry name, or nullopt if the entry is not a
 *  top-level classes*.dex: "classes.dex" -> 1, "classesN.dex" -> N (N >= 2). */
static std::optional<uint32_t> multidex_index(std::string_view name)
{
    if (name == "classes.dex")
        return 1;
    if (!name.starts_with("classes") || !name.ends_with(".dex"))
        return std::nullopt;
    std::string_view digits = name.substr(7, name.size() - 7 - 4);
    uint32_t n = 0;
    auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), n);
    if (ec != std::errc{} || ptr != digits.data() + digits.size() || n < 2)
        return std::nullopt;
    return n;
}

std::expected<AnalysisContext, Error> AnalysisContext::from_dex(const std::string &path)
{
    auto impl = std::make_shared<AnalysisContextImpl>();
    if (auto r = load_dex_file(*impl, path); !r.has_value())
        return std::unexpected(r.error());
    return AnalysisContext(std::move(impl));
}

std::expected<AnalysisContext, Error>
AnalysisContext::from_dex_files(const std::vector<std::string> &paths)
{
    auto impl = std::make_shared<AnalysisContextImpl>();
    for (const auto &path : paths) {
        if (auto r = load_dex_file(*impl, path); !r.has_value())
            return std::unexpected(r.error());
    }
    return AnalysisContext(std::move(impl));
}

// One DEX entry of an APK, decompressed and parsed, ready to become a slot.
struct LoadedDex
{
    raw::SharedBytes bytes;
    raw::DexFile dex;
};

// The archive the DEX files come from.
struct ApkSource
{
    std::span<const uint8_t> bytes;
    /// Set when a stored entry may be used where it is (see detail::ApkLoader).
    const raw::SharedBytes *mapped = nullptr;
    const std::string &label;
};

// The bytes of one entry: where they are in the archive, or extracted.
static std::expected<raw::SharedBytes, raw::zip::ZipError> entry_bytes(const ApkSource &apk,
                                                                       const raw::zip::Entry &entry)
{
    if (apk.mapped != nullptr && entry.method == 0) {
        return raw::zip::view_stored_entry(apk.bytes, entry)
            .transform([&](std::span<const uint8_t> data) { return apk.mapped->subrange(data); });
    }
    return raw::zip::read_entry(apk.bytes, entry).transform([](std::vector<uint8_t> data) {
        return raw::SharedBytes(std::move(data));
    });
}

// Extract and parse one DEX entry.  Touches nothing but its arguments, so it
// is safe to run on several threads at once.
static std::expected<LoadedDex, Error> load_apk_entry(const ApkSource &apk,
                                                      const raw::zip::Entry &entry)
{
    auto buf = entry_bytes(apk, entry);
    if (!buf.has_value()) {
        return std::unexpected(Error{ErrorCode::InvalidApk,
                                     apk.label + ": " + entry.name + ": " + buf.error().message});
    }
    auto dex = raw::parser::parse_buffer(buf->bytes(), kLazyParse);
    if (!dex.has_value()) {
        return std::unexpected(Error{ErrorCode::InvalidDex,
                                     apk.label + ": " + entry.name + ": " + dex.error().message});
    }
    return LoadedDex{std::move(*buf), std::move(*dex)};
}

static void add_loaded_slot(AnalysisContextImpl &impl, LoadedDex loaded)
{
    impl.dex_files_vec.push_back(std::move(loaded.dex));
    impl.slots.push_back(std::make_unique<AnalysisContextImpl::DexSlot>(std::move(loaded.bytes)));
}

// How many threads should load @p entries.  Decompression is almost all of
// the load time, and measurements showed extra threads only pay off from 3
// deflated entries up: below that, starting a thread and touching its fresh
// output pages costs more than it saves.
static std::size_t apk_load_threads(unsigned requested,
                                    std::span<const raw::zip::Entry *const> entries)
{
    constexpr std::size_t kMinDeflatedForParallel = 3;
    auto deflated = static_cast<std::size_t>(std::count_if(
        entries.begin(), entries.end(), [](const raw::zip::Entry *e) { return e->method == 8; }));
    if (requested == 1 || deflated < kMinDeflatedForParallel)
        return 1;
    std::size_t threads =
        requested != 0 ? requested : std::max(1u, std::thread::hardware_concurrency());
    return std::min(threads, entries.size());
}

struct EntryResult
{
    /// Unset when the entry was skipped because an earlier entry failed.
    std::optional<std::expected<LoadedDex, Error>> dex;
    std::exception_ptr exception;
};

// Load every entry on @p threads threads (the calling thread included).
// results[i] belongs to entries[i].  Once entry i fails, entries after i are
// skipped — the serial loop would never reach them — but every entry before
// i is still loaded, so the caller can report the same first failure the
// serial loop would.
static std::vector<EntryResult>
load_apk_entries_parallel(const ApkSource &apk, std::span<const raw::zip::Entry *const> entries,
                          std::size_t threads)
{
    const std::size_t n = entries.size();
    std::vector<EntryResult> results(n);

    // Hand out the biggest entries first, so a large DEX picked up last does
    // not leave the other threads idle while it finishes.
    std::vector<std::size_t> order(n);
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return entries[a]->uncompressed_size > entries[b]->uncompressed_size;
    });

    std::atomic<std::size_t> next{0};
    std::atomic<std::size_t> first_failed{n}; // n = nothing failed yet
    auto record_failure = [&](std::size_t i) {
        std::size_t current = first_failed.load();
        while (i < current && !first_failed.compare_exchange_weak(current, i)) {
        }
    };
    auto work = [&] {
        for (std::size_t k = next.fetch_add(1); k < n; k = next.fetch_add(1)) {
            std::size_t i = order[k];
            if (i > first_failed.load())
                continue;
            // An exception escaping a thread calls std::terminate and kills
            // the whole process; keep it and rethrow it on the calling thread.
            try {
                results[i].dex = load_apk_entry(apk, *entries[i]);
                if (!results[i].dex->has_value())
                    record_failure(i);
            }
            catch (...) {
                results[i].exception = std::current_exception();
                record_failure(i);
            }
        }
    };

    {
        detail::JoiningThreads pool;
        try {
            pool.reserve(threads - 1);
            for (std::size_t t = 1; t < threads; ++t)
                pool.start(work);
        }
        catch (const std::exception &) {
            // Could not start every thread (resource limits): the threads
            // that did start, plus this one, still drain the whole queue.
        }
        work();
    } // the pool joins here
    return results;
}

static std::expected<std::shared_ptr<AnalysisContextImpl>, Error>
load_apk(const ApkSource &apk, const ApkLoadOptions &options)
{
    auto all_entries = raw::zip::entries(apk.bytes);
    if (!all_entries.has_value()) {
        return std::unexpected(
            Error{ErrorCode::InvalidApk, apk.label + ": " + all_entries.error().message});
    }

    // A name repeated in the central directory loads only its first entry,
    // matching what read_entry(name) and apk::Apk::read return for it.
    std::vector<std::pair<uint32_t, const raw::zip::Entry *>> dex_entries;
    std::unordered_set<std::string_view> seen;
    for (const auto &entry : *all_entries) {
        if (auto idx = multidex_index(entry.name);
            idx.has_value() && seen.insert(entry.name).second)
            dex_entries.emplace_back(*idx, &entry);
    }
    if (dex_entries.empty()) {
        return std::unexpected(
            Error{ErrorCode::InvalidApk, apk.label + ": APK contains no classes.dex"});
    }
    // Ties on the index ("classes2.dex" vs "classes02.dex") are broken by name.
    std::sort(dex_entries.begin(), dex_entries.end(), [](const auto &a, const auto &b) {
        return a.first != b.first ? a.first < b.first : a.second->name < b.second->name;
    });
    std::vector<const raw::zip::Entry *> ordered;
    ordered.reserve(dex_entries.size());
    for (const auto &[idx, entry] : dex_entries)
        ordered.push_back(entry);

    auto impl = std::make_shared<AnalysisContextImpl>();
    impl->threads = options.threads;
    std::size_t threads = apk_load_threads(options.threads, ordered);
    if (threads == 1) {
        for (const auto *entry : ordered) {
            auto loaded = load_apk_entry(apk, *entry);
            if (!loaded.has_value())
                return std::unexpected(loaded.error());
            add_loaded_slot(*impl, std::move(*loaded));
        }
        return impl;
    }

    auto results = load_apk_entries_parallel(apk, ordered, threads);
    // Walk in multidex order and stop at the first failure.  Entries are only
    // ever skipped after a failure, so every result read here is set.
    for (auto &result : results) {
        if (result.exception)
            std::rethrow_exception(result.exception);
        if (!result.dex->has_value())
            return std::unexpected(result.dex->error());
        add_loaded_slot(*impl, std::move(**result.dex));
    }
    return impl;
}

std::expected<AnalysisContext, Error> detail::ApkLoader::load(const raw::SharedBytes &apk,
                                                              const std::string &label,
                                                              const ApkLoadOptions &options)
{
    return load_apk({apk.bytes(), apk.is_mapped() ? &apk : nullptr, label}, options)
        .transform([](std::shared_ptr<AnalysisContextImpl> impl) {
            return AnalysisContext(std::move(impl)); // the constructor is private
        });
}

std::expected<AnalysisContext, Error> AnalysisContext::from_apk(const std::string &path,
                                                                const ApkLoadOptions &options)
{
    auto file = raw::SharedBytes::open_file(path);
    if (!file.has_value())
        return std::unexpected(std::move(file.error()));
    return detail::ApkLoader::load(*file, path, options);
}

std::expected<AnalysisContext, Error>
AnalysisContext::from_apk_buffer(std::span<const uint8_t> apk_bytes, const std::string &label,
                                 const ApkLoadOptions &options)
{
    return load_apk({apk_bytes, nullptr, label}, options)
        .transform([](std::shared_ptr<AnalysisContextImpl> impl) {
            return AnalysisContext(std::move(impl));
        });
}

std::vector<Class> AnalysisContext::classes() const
{
    std::vector<Class> result;
    for (std::size_t i = 0; i < impl_->dex_files_vec.size(); ++i) {
        const auto &dex = impl_->dex_files_vec[i];
        for (uint32_t j = 0; j < static_cast<uint32_t>(dex.class_defs().size()); ++j) {
            result.push_back(Class(impl_, i, j)); // the constructor is private
        }
    }
    return result;
}

std::vector<std::string_view> AnalysisContext::strings() const
{
    std::vector<std::string_view> result;
    for (std::size_t i = 0; i < impl_->dex_files_vec.size(); ++i) {
        uint32_t count = static_cast<uint32_t>(impl_->dex_files_vec[i].string_ids().size());
        result.reserve(result.size() + count);
        for (uint32_t s = 0; s < count; ++s)
            result.push_back(impl_->string_of(i, s));
    }
    return result;
}

std::optional<Class> AnalysisContext::find_class(std::string_view descriptor) const
{
    auto idx = impl_->find_class_index(descriptor);
    if (!idx.has_value())
        return std::nullopt;
    return Class(impl_, idx->first, idx->second);
}

namespace detail {

void AnalysisContextImpl::build_class_index() const
{
    // DEX files in load order, class_defs in file order, and emplace keeps
    // the first entry for a key: the first definition of a class wins (see
    // is_winning_definition).
    for (std::size_t i = 0; i < dex_files_vec.size(); ++i) {
        const auto &dex = dex_files_vec[i];
        for (uint32_t j = 0; j < static_cast<uint32_t>(dex.class_defs().size()); ++j) {
            const auto &cdef = dex.class_defs()[j];
            class_index.emplace(std::string(type_descriptor_of(i, cdef.class_idx)),
                                std::make_pair(i, j));
        }
    }
}

bool AnalysisContextImpl::is_winning_definition(std::size_t dex_idx, uint32_t class_def_idx) const
{
    const auto class_defs = dex_files_vec[dex_idx].class_defs();
    if (class_def_idx >= class_defs.size())
        return false;
    auto winner =
        find_class_index(type_descriptor_of(dex_idx, class_defs[class_def_idx].class_idx));
    return winner.has_value() && winner->first == dex_idx && winner->second == class_def_idx;
}

std::span<const uint8_t> AnalysisContextImpl::buffer_of(std::size_t dex_idx) const
{
    return slots[dex_idx]->buffer.bytes();
}

std::size_t AnalysisContextImpl::thread_budget() const
{
    // hardware_concurrency() reads system files on every call; ask once.
    static const unsigned hardware_threads = std::max(1u, std::thread::hardware_concurrency());
    return threads != 0 ? threads : hardware_threads;
}

void AnalysisContextImpl::for_each_dex_parallel(const std::function<void(std::size_t)> &fn) const
{
    const std::size_t dex_count = dex_files_vec.size();
    // Biggest DEX files first, so a large one picked up last does not keep the
    // other threads idle while it finishes.
    std::vector<std::size_t> order(dex_count);
    for (std::size_t i = 0; i < dex_count; ++i)
        order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return buffer_of(a).size() > buffer_of(b).size();
    });
    // Threads only pay off when the DEX files besides the biggest hold real
    // work: for a few small ones, starting a thread costs more than the whole
    // job (measured for the call graph: ~10 µs serial vs ~80 µs threaded).  So
    // the automatic setting stays on this thread for them; an explicit count
    // is obeyed, which also lets the tests run this path on small fixtures.
    constexpr std::size_t kMinParallelBytes = std::size_t{1} << 20;
    std::size_t besides_biggest = 0;
    for (std::size_t k = 1; k < dex_count; ++k)
        besides_biggest += buffer_of(order[k]).size();
    const bool worth_it = threads != 0 || besides_biggest >= kMinParallelBytes;
    const std::size_t thread_count = worth_it ? std::min(thread_budget(), dex_count) : 1;
    for_each_parallel(order, thread_count, fn);
}

std::string_view AnalysisContextImpl::string_of(std::size_t dex_idx, uint32_t string_idx) const
{
    // Out-of-range indices reach here from bytecode (const-string), from
    // lazily-decoded class_data, and from malformed id tables; an empty string
    // is the analysis layer's uniform "malformed pool index" sentinel.
    auto string_ids = dex_files_vec[dex_idx].string_ids();
    if (string_idx >= string_ids.size())
        return {};

    auto &slot = *slots[dex_idx];
    std::lock_guard<std::mutex> lock(slot.strings_mutex);

    auto it = slot.string_cache.find(string_idx);
    if (it != slot.string_cache.end())
        return it->second;

    // Decode this one string from its data offset.  A malformed entry caches
    // as empty rather than aborting the whole analysis.
    uint32_t data_off = string_ids[string_idx];
    std::string value;
    if (auto r = raw::parser::parse_string(slot.buffer.bytes(), data_off); r.has_value())
        value = std::move(r->first);

    auto [ins, _] = slot.string_cache.emplace(string_idx, std::move(value));
    return ins->second;
}

std::string_view AnalysisContextImpl::type_descriptor_of(std::size_t dex_idx,
                                                         uint32_t type_idx) const
{
    auto type_ids = dex_files_vec[dex_idx].type_ids();
    if (type_idx >= type_ids.size())
        return {};
    return string_of(dex_idx, type_ids[type_idx]);
}

const raw::MethodIdItem *AnalysisContextImpl::method_item(std::size_t dex_idx,
                                                          uint32_t method_index) const
{
    auto items = dex_files_vec[dex_idx].method_ids();
    return method_index < items.size() ? &items[method_index] : nullptr;
}

const raw::FieldIdItem *AnalysisContextImpl::field_item(std::size_t dex_idx,
                                                        uint32_t field_index) const
{
    auto items = dex_files_vec[dex_idx].field_ids();
    return field_index < items.size() ? &items[field_index] : nullptr;
}

const raw::ProtoIdItem *AnalysisContextImpl::proto_item(std::size_t dex_idx,
                                                        uint32_t proto_index) const
{
    auto items = dex_files_vec[dex_idx].proto_ids();
    return proto_index < items.size() ? &items[proto_index] : nullptr;
}

const raw::ClassDataItem *AnalysisContextImpl::get_class_data(std::size_t dex_idx,
                                                              uint32_t class_data_off) const
{
    if (class_data_off == 0)
        return nullptr;

    auto &slot = *slots[dex_idx];
    std::lock_guard<std::mutex> lock(slot.class_data_mutex);

    auto it = slot.class_data_cache.find(class_data_off);
    if (it != slot.class_data_cache.end())
        return &it->second;

    auto result = raw::parser::parse_class_data(slot.buffer.bytes(), class_data_off);
    if (!result.has_value())
        return nullptr;

    auto [ins_it, ok] = slot.class_data_cache.emplace(class_data_off, std::move(result.value()));
    return &ins_it->second;
}

const raw::CodeItem *AnalysisContextImpl::get_code_item(std::size_t dex_idx,
                                                        uint32_t code_off) const
{
    if (code_off == 0)
        return nullptr;

    auto &slot = *slots[dex_idx];
    std::lock_guard<std::mutex> lock(slot.code_item_mutex);

    auto it = slot.code_item_cache.find(code_off);
    if (it != slot.code_item_cache.end())
        return &it->second;

    auto result = raw::parser::parse_code_item(slot.buffer.bytes(), code_off);
    if (!result.has_value())
        return nullptr;

    auto [ins_it, ok] = slot.code_item_cache.emplace(code_off, std::move(result.value()));
    return &ins_it->second;
}

const raw::CodeItem *
AnalysisContextImpl::peek_code_item(std::size_t dex_idx, uint32_t code_off,
                                    std::optional<raw::CodeItem> &scratch) const
{
    if (code_off == 0)
        return nullptr;

    auto &slot = *slots[dex_idx];
    {
        std::lock_guard<std::mutex> lock(slot.code_item_mutex);
        auto it = slot.code_item_cache.find(code_off);
        if (it != slot.code_item_cache.end())
            return &it->second;
    }

    auto result = raw::parser::parse_code_item(slot.buffer.bytes(), code_off);
    if (!result.has_value())
        return nullptr;
    scratch = std::move(*result);
    return &*scratch;
}

// Both functions below look in the cache first.  On a miss they do the work
// without holding the lock, so threads that read different methods of one DEX
// file do not wait for each other.  When two threads build the same entry, the
// first one stored is kept and both return it.  The code item is only borrowed:
// caching it too would keep every method's code units a second time.
std::span<const Instruction> AnalysisContextImpl::get_instructions(std::size_t dex_idx,
                                                                   uint32_t code_off) const
{
    if (code_off == 0)
        return {};

    auto &slot = *slots[dex_idx];
    {
        std::lock_guard<std::mutex> lock(slot.instructions_mutex);
        auto it = slot.instructions_cache.find(code_off);
        if (it != slot.instructions_cache.end())
            return it->second;
    }

    std::optional<raw::CodeItem> scratch;
    const auto *ci = peek_code_item(dex_idx, code_off, scratch);
    if (!ci)
        return {};
    std::vector<Instruction> decoded = decode_instructions(ci->insns);

    std::lock_guard<std::mutex> lock(slot.instructions_mutex);
    return slot.instructions_cache.try_emplace(code_off, std::move(decoded)).first->second;
}

const Cfg &AnalysisContextImpl::get_cfg(std::size_t dex_idx, uint32_t code_off) const
{
    static const Cfg kEmpty{};
    if (code_off == 0)
        return kEmpty;

    auto &slot = *slots[dex_idx];
    {
        std::lock_guard<std::mutex> lock(slot.cfg_mutex);
        auto it = slot.cfg_cache.find(code_off);
        if (it != slot.cfg_cache.end())
            return it->second;
    }

    std::optional<raw::CodeItem> scratch;
    const auto *ci = peek_code_item(dex_idx, code_off, scratch);
    if (!ci)
        return kEmpty;
    // The catch types are views into the string cache, which lives as long as
    // this context and so as long as the cached Cfg.
    auto type_name = [this, dex_idx](uint32_t type_idx) {
        return type_descriptor_of(dex_idx, type_idx);
    };
    Cfg built = detail::build_cfg(*ci, get_instructions(dex_idx, code_off), type_name);

    std::lock_guard<std::mutex> lock(slot.cfg_mutex);
    return slot.cfg_cache.try_emplace(code_off, std::move(built)).first->second;
}

std::optional<std::pair<std::size_t, uint32_t>>
AnalysisContextImpl::find_class_index(std::string_view descriptor) const
{
    std::call_once(class_index_flag, [this] { build_class_index(); });

    auto it = class_index.find(descriptor);
    if (it == class_index.end())
        return std::nullopt;
    return it->second;
}

const CallGraph &AnalysisContextImpl::get_call_graph() const
{
    std::call_once(call_graph_flag, [this] {
        call_graph_cache.emplace(build_call_graph(*this));
        call_graph_built.store(true, std::memory_order_release);
    });
    return *call_graph_cache;
}

const ClassHierarchy &AnalysisContextImpl::get_class_hierarchy() const
{
    std::call_once(class_hierarchy_flag, [this] {
        class_hierarchy_cache.emplace(build_class_hierarchy(*this));
        class_hierarchy_built.store(true, std::memory_order_release);
    });
    return *class_hierarchy_cache;
}

const Xrefs &AnalysisContextImpl::get_xrefs() const
{
    std::call_once(xrefs_flag, [this] {
        xrefs_cache.emplace(build_xrefs(*this));
        xrefs_built.store(true, std::memory_order_release);
    });
    return *xrefs_cache;
}

const std::string &AnalysisContextImpl::proto_descriptor_of(std::size_t dex_idx,
                                                            uint32_t proto_idx) const
{
    static const std::string kEmpty;
    auto proto_ids = dex_files_vec[dex_idx].proto_ids();
    if (proto_idx >= proto_ids.size())
        return kEmpty;

    uint64_t key = (static_cast<uint64_t>(dex_idx) << 32) | proto_idx;
    {
        std::lock_guard<std::mutex> lock(proto_cache_mutex);
        if (auto it = proto_descriptor_cache.find(key); it != proto_descriptor_cache.end())
            return it->second;
    }

    std::string out = build_proto_descriptor(dex_idx, proto_idx);

    // emplace is a no-op if another thread raced us to the same key; either
    // way the returned reference is node-stable for the impl's lifetime.
    std::lock_guard<std::mutex> lock(proto_cache_mutex);
    return proto_descriptor_cache.emplace(key, std::move(out)).first->second;
}

std::string AnalysisContextImpl::build_proto_descriptor(std::size_t dex_idx,
                                                        uint32_t proto_idx) const
{
    const auto *proto = proto_item(dex_idx, proto_idx);
    if (!proto)
        return {};

    std::string out;
    out.push_back('(');

    if (proto->parameters_off != 0) {
        auto type_list = raw::parser::parse_type_list(buffer_of(dex_idx), proto->parameters_off);
        if (type_list.has_value()) {
            for (auto type_idx : type_list->type_ids)
                out.append(type_descriptor_of(dex_idx, type_idx));
        }
        else {
            // Surface the failure in the descriptor so a half-parsed proto
            // can't silently match an unrelated parameterless method.
            out.append("<unparseable>");
        }
    }

    out.push_back(')');
    out.append(type_descriptor_of(dex_idx, proto->return_type_idx));
    return out;
}

MethodId AnalysisContextImpl::method_id_of(std::size_t dex_idx, uint32_t method_index) const
{
    auto method_ids = dex_files_vec[dex_idx].method_ids();
    if (method_index >= method_ids.size())
        return MethodId{};
    const auto &mid = method_ids[method_index];
    return MethodId{
        std::string(type_descriptor_of(dex_idx, mid.class_idx)),
        std::string(string_of(dex_idx, mid.name_idx)),
        proto_descriptor_of(dex_idx, mid.proto_idx),
    };
}

FieldId AnalysisContextImpl::field_id_of(std::size_t dex_idx, uint32_t field_index) const
{
    auto field_ids = dex_files_vec[dex_idx].field_ids();
    if (field_index >= field_ids.size())
        return FieldId{};
    const auto &fid = field_ids[field_index];
    return FieldId{
        std::string(type_descriptor_of(dex_idx, fid.class_idx)),
        std::string(string_of(dex_idx, fid.name_idx)),
        std::string(type_descriptor_of(dex_idx, fid.type_idx)),
    };
}

AnnotationValue::MethodHandleValue
AnalysisContextImpl::method_handle_of(std::size_t dex_idx, uint32_t handle_index) const
{
    const auto handles = dex_files_vec[dex_idx].method_handles();
    constexpr auto kLastKind = static_cast<uint16_t>(MethodHandleKind::InvokeInterface);
    if (handle_index >= handles.size() || handles[handle_index].method_handle_type > kLastKind)
        return {MethodHandleKind::InvokeStatic, MethodId{}};
    const raw::MethodHandleItem &h = handles[handle_index];
    const auto kind = static_cast<MethodHandleKind>(h.method_handle_type);
    if (kind <= MethodHandleKind::InstanceGet)
        return {kind, field_id_of(dex_idx, h.field_or_method_id)};
    return {kind, method_id_of(dex_idx, h.field_or_method_id)};
}

bool BuildState::has_call_graph(const AnalysisContext &ctx)
{
    return ctx.impl_->call_graph_built.load(std::memory_order_acquire);
}

bool BuildState::has_class_hierarchy(const AnalysisContext &ctx)
{
    return ctx.impl_->class_hierarchy_built.load(std::memory_order_acquire);
}

bool BuildState::has_xrefs(const AnalysisContext &ctx)
{
    return ctx.impl_->xrefs_built.load(std::memory_order_acquire);
}

} // namespace detail

const CallGraph &AnalysisContext::call_graph() const { return impl_->get_call_graph(); }

const ClassHierarchy &AnalysisContext::class_hierarchy() const
{
    return impl_->get_class_hierarchy();
}

const Xrefs &AnalysisContext::xrefs() const { return impl_->get_xrefs(); }

} // namespace dex
