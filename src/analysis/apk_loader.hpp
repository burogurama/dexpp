#pragma once

/** Internal header: loading the DEX files of an APK whose bytes the library
 *  holds itself.  Not part of the public API and not included by dex.hpp. */

#include <expected>
#include <string>

#include "analysis_context.hpp"
#include "raw/shared_bytes.hpp"

namespace dex::detail {

/** What AnalysisContext::from_apk() and apk::Apk::analysis() load through. */
struct ApkLoader
{
    /** As AnalysisContext::from_apk_buffer().  When @p apk is a mapped file, a
     *  DEX entry stored without compression is used where it is instead of
     *  being copied, and the context keeps the mapping alive.  Bytes in memory
     *  are not shared this way: a context would then hold a whole archive for
     *  the sake of its DEX files. */
    static std::expected<AnalysisContext, Error>
    load(const raw::SharedBytes &apk, const std::string &label, const ApkLoadOptions &options);
};

} // namespace dex::detail
