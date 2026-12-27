#pragma once

/** Letting other Python threads run during slow C++ work, shared by the two
 *  binding files. */

#include <pybind11/pybind11.h>

#include <utility>

namespace dexpp_py {

/** Run fn() without the GIL, Python's global lock, so that other Python threads
 *  run meanwhile.  fn must not touch a Python object.
 *
 *  Only for work that takes milliseconds: loading a file, building a
 *  whole-program index.  A short call must keep the lock.  Once it is given
 *  away, another busy thread may keep it for 5 ms (sys.setswitchinterval), so
 *  a loop over short calls would become thousands of times slower.  That is
 *  also why a result built on first use gives the lock away only while it is
 *  being built (see dex::detail::BuildState).
 *
 *  Do not use it for a Model: Python code may change a Model, and without the
 *  lock another thread could do so in the middle of the call. */
template <typename Fn> decltype(auto) without_gil(Fn &&fn)
{
    pybind11::gil_scoped_release release;
    return std::forward<Fn>(fn)();
}

} // namespace dexpp_py
