#pragma once

/** Internal header: whether a result that is built on first use exists
 *  already.  Not part of the public API and not included by dex.hpp. */

namespace dex {

class AnalysisContext;

namespace detail {

/** True once the result is built, so that asking for it returns at once.  The
 *  Python module lets other Python threads run while a result is being built,
 *  and must know when nothing is left to build (see dexpp_gil.hpp). */
struct BuildState
{
    static bool has_call_graph(const AnalysisContext &ctx);
    static bool has_class_hierarchy(const AnalysisContext &ctx);
    static bool has_xrefs(const AnalysisContext &ctx);
};

} // namespace detail
} // namespace dex
