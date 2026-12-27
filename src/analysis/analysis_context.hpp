#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "call_graph.hpp"
#include "class.hpp"
#include "class_hierarchy.hpp"
#include "common/error.hpp"
#include "xrefs.hpp"

namespace dex {

namespace detail {
struct AnalysisContextImpl;
struct ApkLoader;
struct BuildState;
} // namespace detail

/** How an APK's DEX files are loaded by AnalysisContext::from_apk / from_apk_buffer
 *  and by apk::Apk::analysis. */
struct ApkLoadOptions
{
    /** Threads used to decompress and parse the DEX entries, and later to
     *  build the context's call graph and cross-references.  0 = automatic:
     *  one per hardware thread, never more than one per DEX file.  1 = do
     *  everything on the calling thread.  Loading only starts extra threads
     *  when at least 3 DEX entries are deflate-compressed; with fewer,
     *  starting them costs more than it saves.  With 0, the call graph and
     *  the cross-references also stay on the calling thread for a small
     *  program; a count above 1 is used whatever the program's size.  Set
     *  this to 1 when the caller already analyses several APKs in parallel,
     *  so the machine is not oversubscribed, or when the program must not
     *  start threads at all. */
    unsigned threads = 0;

    /** Two option sets are equal when every member is equal. */
    bool operator==(const ApkLoadOptions &) const = default;
};

/** The entry point for analysis.
 *
 *  AnalysisContext owns one or more parsed DEX files and exposes a high-level API
 *  for querying classes, methods, and fields.  It is the root object that all
 *  Class / Method / Field / ClassRef handles point back to.
 *
 *  Internally the context uses a shared_ptr to a private Impl, making copy cheap
 *  (shared ownership) and the object safe to return from factory functions by value.
 *  Handles obtained from this context keep their own shared_ptr to the Impl, so
 *  they remain valid even after every AnalysisContext wrapper has been destroyed.
 *
 *  On Linux and macOS a file given by path is mapped, not read into memory.  A DEX
 *  file, or an APK that stores one without compression, must then not be changed or
 *  cut short while the context or a handle is alive.  Deleting the file, or renaming
 *  another one over it, is safe. */
class AnalysisContext
{
  public:
    /** Parse a single DEX file from disk.
     *  @return AnalysisContext on success.  On failure, an Error with code
     *          FileNotFound if the path does not exist, CannotRead if it
     *          cannot be read (a directory, no permission), or InvalidDex if
     *          the file is not a DEX file it can parse. */
    static std::expected<AnalysisContext, Error> from_dex(const std::string &path);

    /** Parse multiple DEX files (e.g. multi-dex splits) in one context.
     *  Returns on the first failure, with the same error codes as from_dex(). */
    static std::expected<AnalysisContext, Error>
    from_dex_files(const std::vector<std::string> &paths);

    /** Open an APK (ZIP) and load every classes*.dex inside it, in multidex
     *  order (classes.dex, classes2.dex, classes3.dex, ...).  If a name
     *  appears more than once in the archive, only its first entry is loaded.
     *  @return AnalysisContext on success.  On failure, an Error with code
     *          FileNotFound if the path does not exist, CannotRead if it
     *          cannot be read, InvalidApk if it is not a ZIP, an entry is
     *          damaged or there is no classes.dex, and InvalidDex if an
     *          embedded DEX is malformed.  With several bad entries, the error
     *          is the one for the first in multidex order, whatever
     *          @p options.threads is. */
    static std::expected<AnalysisContext, Error> from_apk(const std::string &path,
                                                          const ApkLoadOptions &options = {});

    /** Build a context from an in-memory APK (ZIP) image.  Used by the apk
     *  layer (dex::apk::Apk) so an already-loaded archive is not re-read from
     *  disk.  @p label only prefixes error messages.  The error codes are
     *  those of from_apk(), without the file ones. */
    static std::expected<AnalysisContext, Error>
    from_apk_buffer(std::span<const uint8_t> apk_bytes, const std::string &label = "<apk>",
                    const ApkLoadOptions &options = {});

    /** All classes across every loaded DEX file, in file / definition order.
     *  A class defined in more than one DEX file is listed once per
     *  definition; find_class() says which definition the analysis uses. */
    [[nodiscard]] std::vector<Class> classes() const;

    /** Every string in every loaded DEX's string pool, in (dex, string-index)
     *  order — including strings no bytecode loads (type/member names, debug
     *  data, etc.).  This is the complete pool; `Xrefs::referenced_strings()`
     *  is the subset reachable from const-string instructions.
     *
     *  Decodes and caches the whole pool on demand (an explicitly expensive
     *  call); the returned views are backed by per-DEX caches and stay valid
     *  for the lifetime of the AnalysisContext.  A string present in more than
     *  one DEX appears once per DEX. */
    [[nodiscard]] std::vector<std::string_view> strings() const;

    /** Locate a class by its 'L...;' descriptor; std::nullopt if not present.
     *
     *  When several loaded DEX files define the class, the first definition
     *  wins: the one in the earliest DEX file, in load order (multidex order
     *  for an APK: classes.dex, classes2.dex, ...).  Android does the same:
     *  an app's class loader searches its DEX files in that order and stops
     *  at the first one that defines the class, so a later definition is
     *  never loaded.  The call graph, the class hierarchy and the
     *  cross-references use this same definition and ignore the others. */
    [[nodiscard]] std::optional<Class> find_class(std::string_view descriptor) const;

    /** Whole-program call graph for every defined method across all loaded
     *  DEX files.  Built lazily on first access and cached; repeated calls
     *  return the same reference.  With several DEX files, part of the build
     *  runs on one thread per DEX file (see ApkLoadOptions::threads; contexts
     *  loaded from DEX files use the automatic setting).  The result does not
     *  depend on the number of threads. */
    [[nodiscard]] const CallGraph &call_graph() const;

    /** Whole-program class hierarchy: inheritance and interface-implementation
     *  relationships across all loaded DEX files, plus descriptor-only nodes
     *  for every external supertype referenced.  Built lazily and cached. */
    [[nodiscard]] const ClassHierarchy &class_hierarchy() const;

    /** Whole-program cross-reference index: call sites by target method,
     *  field reads/writes, const-string loads, and type references.  Built
     *  lazily on first access and cached; repeated calls return the same
     *  reference. */
    [[nodiscard]] const Xrefs &xrefs() const;

  private:
    friend struct detail::ApkLoader;
    friend struct detail::BuildState;

    explicit AnalysisContext(std::shared_ptr<detail::AnalysisContextImpl> impl);

    std::shared_ptr<detail::AnalysisContextImpl> impl_;
};

} // namespace dex
