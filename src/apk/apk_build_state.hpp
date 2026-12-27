#pragma once

/** Internal header: whether a part of an Apk that is decoded on first use has
 *  been decoded.  Not part of the public API and not included by dex.hpp. */

namespace dex::apk {

class Apk;

namespace detail {

/** The same as dex::detail::BuildState, for the parts of an Apk.  "Decoded"
 *  also means "looked for": it is true for an APK without that entry too. */
struct ApkBuildState
{
    static bool has_manifest(const Apk &apk);
    static bool has_resources(const Apk &apk);
};

} // namespace detail
} // namespace dex::apk
