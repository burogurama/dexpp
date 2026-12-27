// Concurrent-access stress test.  The AnalysisContext implementation is built
// around lazy, mutex-guarded per-DEX caches (strings, class data, code items,
// instructions, CFGs), a std::call_once per-DEX table (the class_def lookup
// behind member annotations and static values) and std::call_once
// whole-program singletons (class index, call graph, class hierarchy, xrefs).
// Nothing in the API states that concurrent *reads* of one context are safe,
// and no test pinned it — so this exercises exactly that: many threads racing
// to trigger the first-access lazy initialisation of the same context, then
// reading through the handles.
//
// The assertions (every thread agrees on what it observed) catch torn reads;
// the real oracle is ThreadSanitizer, under which a missing or wrong lock
// surfaces as a reported data race.  Build with -DDEXPP_SANITIZE=thread.

#include <gtest/gtest.h>

#include <cstddef>
#include <latch>
#include <optional>
#include <thread>
#include <vector>

#include "analysis/joining_threads.hpp"
#include "dex.hpp"

using namespace dex;

namespace {

// One thread's view of the context, computed by walking every lazy surface.
struct Observed
{
    std::size_t classes = 0;
    std::size_t strings = 0;
    std::size_t cg_nodes = 0;
    std::size_t xref_strings = 0;
    std::size_t instructions = 0;
    std::size_t cfg_blocks = 0;
    std::size_t annotations = 0;
    std::size_t initial_values = 0;
    bool hierarchy_nonempty = false;

    bool operator==(const Observed &) const = default;
};

Observed walk(const AnalysisContext &ctx)
{
    Observed o;
    // Whole-program singletons (call_once): all racing threads hit these
    // uninitialised on the first iteration.
    o.strings = ctx.strings().size();
    o.cg_nodes = ctx.call_graph().nodes().size();
    o.xref_strings = ctx.xrefs().referenced_strings().size();
    o.hierarchy_nonempty = !ctx.class_hierarchy().empty();

    // Per-DEX lazy caches, reached through handles: instruction and CFG caches
    // (same map, different keys, concurrently) plus find_class's class index.
    // Member annotations and static values go through the per-DEX class_def
    // table, which the first of the racing threads to get here builds.
    for (const auto &c : ctx.classes()) {
        ++o.classes;
        (void)ctx.find_class(c.descriptor());
        for (const auto &f : c.fields()) {
            o.annotations += f.annotations().size();
            if (f.initial_value().has_value())
                ++o.initial_values;
        }
        for (const auto &m : c.methods()) {
            o.annotations += m.annotations().size();
            o.instructions += m.instructions().size();
            o.cfg_blocks += m.cfg().blocks().size();
            (void)m.calls();
        }
    }
    return o;
}

} // namespace

TEST(ThreadedStress, ConcurrentLazyInitAndReads)
{
    constexpr int kThreads = 8;
    constexpr int kIterations = 40;

    for (int iter = 0; iter < kIterations; ++iter) {
        // A fresh context each iteration so the first-access races (lazy cache
        // fills, call_once) actually run every time, not just once overall.
        auto ctx = AnalysisContext::from_dex_files(
            {"tests/data/classes.dex", "tests/data/fibonacci.dex", "tests/data/polymorphic.dex",
             "tests/data/annotated.dex"});
        ASSERT_TRUE(ctx.has_value()) << ctx.error().message;

        std::vector<Observed> seen(kThreads);
        {
            std::latch start(kThreads);
            dex::detail::JoiningThreads threads;
            threads.reserve(kThreads);
            for (int t = 0; t < kThreads; ++t) {
                threads.start([&, t] {
                    start.arrive_and_wait(); // release all threads together
                    seen[t] = walk(*ctx);    // each writes its own slot
                });
            }
        } // the threads join here

        for (int t = 1; t < kThreads; ++t)
            EXPECT_EQ(seen[t], seen[0]) << "thread " << t << " disagrees on iteration " << iter
                                        << " (torn read or lost update under concurrency)";

        // Sanity: the walk actually observed a non-trivial program.
        EXPECT_GT(seen[0].cg_nodes, 0u);
        EXPECT_GT(seen[0].instructions, 0u);
        EXPECT_GT(seen[0].annotations, 0u);
        EXPECT_GT(seen[0].initial_values, 0u);
        EXPECT_TRUE(seen[0].hierarchy_nonempty);
    }
}

TEST(ThreadedStress, SameMethodCachesAreStableUnderContention)
{
    // Many threads request instructions() and cfg() for the SAME method at
    // once.  The caches must hand back one stable span / reference regardless
    // of which thread wins the first decode.
    auto ctx = AnalysisContext::from_dex("tests/data/fibonacci.dex");
    ASSERT_TRUE(ctx.has_value()) << ctx.error().message;

    auto cls = ctx->find_class("LFibonacci;");
    ASSERT_TRUE(cls.has_value());
    std::optional<Method> target;
    for (const auto &m : cls->methods())
        if (m.name() == "compute")
            target = m;
    ASSERT_TRUE(target.has_value());

    constexpr int kThreads = 16;
    std::vector<const Instruction *> insn_ptr(kThreads);
    std::vector<const Cfg *> cfg_ptr(kThreads);
    {
        std::latch start(kThreads);
        dex::detail::JoiningThreads threads;
        threads.reserve(kThreads);
        for (int t = 0; t < kThreads; ++t) {
            threads.start([&, t] {
                start.arrive_and_wait();
                insn_ptr[t] = target->instructions().data();
                cfg_ptr[t] = &target->cfg();
            });
        }
    }

    for (int t = 1; t < kThreads; ++t) {
        EXPECT_EQ(insn_ptr[t], insn_ptr[0]) << "instructions() span not stable across threads";
        EXPECT_EQ(cfg_ptr[t], cfg_ptr[0]) << "cfg() reference not stable across threads";
    }
}

// Threads that ask for the same method at the same moment may both decode it,
// but only one result is kept: every caller gets the same instructions and the
// same graph, so views taken on different threads stay valid and equal.
TEST(ThreadedStress, EveryThreadGetsTheSameInstructionsAndCfg)
{
    constexpr std::size_t kThreads = 8;
    for (int round = 0; round < 20; ++round) {
        auto ctx = AnalysisContext::from_dex("tests/data/shapes.dex");
        ASSERT_TRUE(ctx.has_value()) << ctx.error().message;
        std::vector<std::vector<const void *>> seen(kThreads);
        std::latch start(kThreads);
        {
            detail::JoiningThreads threads;
            for (std::size_t t = 0; t < kThreads; ++t)
                threads.start([&, t] {
                    start.arrive_and_wait();
                    for (const Class &cls : ctx->classes())
                        for (const Method &method : cls.methods()) {
                            // The graph first on half of the threads.
                            const void *cfg = t % 2 == 0 ? &method.cfg() : nullptr;
                            seen[t].push_back(method.instructions().data());
                            seen[t].push_back(cfg != nullptr ? cfg : &method.cfg());
                        }
                });
        }
        ASSERT_FALSE(seen[0].empty());
        for (std::size_t t = 1; t < kThreads; ++t)
            EXPECT_EQ(seen[t], seen[0]) << "thread " << t;
    }
}
