#include "cfg.hpp"

#include "cfg_builder.hpp"

#include <algorithm>
#include <optional>
#include <span>
#include <type_traits>
#include <variant>

namespace dex {

Cfg::Cfg(std::vector<BasicBlock> blocks) : blocks_(std::move(blocks))
{
    offset_index_.reserve(blocks_.size());
    for (const auto &b : blocks_)
        offset_index_.emplace_back(b.start_offset, b.index);
    // build_cfg constructs blocks_ in increasing start_offset order, so
    // offset_index_ is already sorted.
}

const BasicBlock *Cfg::block_at_offset(uint32_t code_unit_offset) const
{
    auto it = std::lower_bound(
        offset_index_.begin(), offset_index_.end(), code_unit_offset,
        [](const std::pair<uint32_t, uint32_t> &p, uint32_t v) { return p.first < v; });
    if (it == offset_index_.end() || it->first != code_unit_offset)
        return nullptr;
    return &blocks_[it->second];
}

namespace {

// The leaders of a method: the instructions that start a basic block.  An offset
// that is not the start of an instruction (a branch into the middle of one, in a
// malformed DEX) is never a leader.
class Leaders
{
  public:
    explicit Leaders(std::span<const Instruction> insns)
        : insn_at_(base_of(insns.back()).offset + 1u, kNone), block_at_(insns.size(), kNone)
    {
        for (uint32_t i = 0; i < static_cast<uint32_t>(insns.size()); ++i)
            insn_at_[base_of(insns[i]).offset] = i;
    }

    /** Make the instruction at @p off a leader, if one starts there. */
    void add(uint32_t off)
    {
        if (const uint32_t insn = insn_at(off); insn != kNone)
            block_at_[insn] = 0; // numbered by finish()
    }

    /** Number the blocks in offset order.  @return each block's first
     *  instruction, as an index. */
    std::vector<uint32_t> finish()
    {
        std::vector<uint32_t> first;
        for (uint32_t i = 0; i < static_cast<uint32_t>(block_at_.size()); ++i) {
            if (block_at_[i] == kNone)
                continue;
            block_at_[i] = static_cast<uint32_t>(first.size());
            first.push_back(i);
        }
        return first;
    }

    /** The block that starts at @p off, or nullopt when none does. */
    std::optional<uint32_t> block_of(uint32_t off) const
    {
        const uint32_t insn = insn_at(off);
        if (insn == kNone || block_at_[insn] == kNone)
            return std::nullopt;
        return block_at_[insn];
    }

  private:
    static constexpr uint32_t kNone = UINT32_MAX;

    uint32_t insn_at(uint32_t off) const { return off < insn_at_.size() ? insn_at_[off] : kNone; }

    std::vector<uint32_t> insn_at_;  // code unit offset -> instruction index
    std::vector<uint32_t> block_at_; // instruction index -> block index
};

} // namespace

namespace detail {

/** Lets the builder below use Cfg's private constructor. */
struct CfgAccess
{
    static Cfg make(std::vector<BasicBlock> blocks) { return Cfg(std::move(blocks)); }
};

Cfg build_cfg(const raw::CodeItem &code, std::span<const Instruction> insns,
              const TypeResolver &type_name)
{
    if (insns.empty())
        return Cfg{};

    // One past the last decoded instruction.  Trailing payload data (skipped
    // by decode_instructions) is intentionally excluded — payloads are not
    // executable and never appear as block ranges.
    uint32_t insns_end = base_of(insns.back()).offset + base_of(insns.back()).size;

    // A. Find the leaders
    Leaders leaders(insns);
    leaders.add(base_of(insns.front()).offset);

    for (const auto &insn : insns) {
        const auto &b = base_of(insn);
        uint32_t next_off = b.offset + b.size;

        std::visit(
            [&](const auto &v) {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, GotoInstruction>) {
                    leaders.add(b.offset + v.branch_offset);
                    // next_off must be a leader too: any dead/unreachable code
                    // after the goto starts a new block, so the goto stays at
                    // the end of its own block (where section C dispatches).
                    leaders.add(next_off);
                }
                else if constexpr (std::is_same_v<T, IfInstruction>) {
                    leaders.add(b.offset + v.branch_offset);
                    leaders.add(next_off);
                }
                else if constexpr (std::is_same_v<T, IfZeroInstruction>) {
                    leaders.add(b.offset + v.branch_offset);
                    leaders.add(next_off);
                }
                else if constexpr (std::is_same_v<T, SwitchInstruction>) {
                    leaders.add(next_off);
                    for (const auto &c : v.cases)
                        leaders.add(b.offset + c.target);
                }
                else if constexpr (std::is_same_v<T, ReturnInstruction> ||
                                   std::is_same_v<T, ThrowInstruction>) {
                    // Next instruction (if any) starts a new block; if none, no leader added.
                    leaders.add(next_off);
                }
            },
            insn);
    }

    // Try-block boundaries
    for (const auto &t : code.tries) {
        leaders.add(t.start_addr);
        leaders.add(t.start_addr + t.insn_count);
    }
    // Catch-handler entries
    for (const auto &h : code.handlers) {
        for (const auto &p : h.handlers)
            leaders.add(p.addr);
        if (h.catch_all_addr.has_value())
            leaders.add(*h.catch_all_addr);
    }

    const std::vector<uint32_t> first_insns = leaders.finish();

    // B. Build blocks
    std::vector<BasicBlock> blocks;
    blocks.reserve(first_insns.size());
    for (std::size_t k = 0; k < first_insns.size(); ++k) {
        // The next leader (or the end of the method) ends the block.
        const bool is_last = k + 1 == first_insns.size();
        BasicBlock blk{};
        blk.index = static_cast<uint32_t>(k);
        blk.first_insn = first_insns[k];
        blk.start_offset = base_of(insns[blk.first_insn]).offset;
        blk.end_offset = is_last ? insns_end : base_of(insns[first_insns[k + 1]]).offset;
        const uint32_t next_first =
            is_last ? static_cast<uint32_t>(insns.size()) : first_insns[k + 1];
        blk.insn_count = next_first - blk.first_insn;
        blk.is_handler_entry = false;
        blocks.push_back(std::move(blk));
    }

    // C. Normal successors
    for (auto &blk : blocks) {
        const auto &last = insns[blk.first_insn + blk.insn_count - 1];
        const auto &lb = base_of(last);
        const uint32_t next = lb.offset + lb.size;

        std::visit(
            [&](const auto &v) {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, GotoInstruction>) {
                    if (auto t = leaders.block_of(lb.offset + v.branch_offset))
                        blk.successors.push_back({*t, CfgEdgeKind::Goto, {}, {}});
                }
                else if constexpr (std::is_same_v<T, IfInstruction>) {
                    if (auto t = leaders.block_of(lb.offset + v.branch_offset))
                        blk.successors.push_back({*t, CfgEdgeKind::BranchTaken, {}, {}});
                    if (auto t = leaders.block_of(next))
                        blk.successors.push_back({*t, CfgEdgeKind::BranchNotTaken, {}, {}});
                }
                else if constexpr (std::is_same_v<T, IfZeroInstruction>) {
                    if (auto t = leaders.block_of(lb.offset + v.branch_offset))
                        blk.successors.push_back({*t, CfgEdgeKind::BranchTaken, {}, {}});
                    if (auto t = leaders.block_of(next))
                        blk.successors.push_back({*t, CfgEdgeKind::BranchNotTaken, {}, {}});
                }
                else if constexpr (std::is_same_v<T, SwitchInstruction>) {
                    for (const auto &c : v.cases) {
                        if (auto t = leaders.block_of(lb.offset + c.target))
                            blk.successors.push_back({*t, CfgEdgeKind::SwitchCase, c.key, {}});
                    }
                    if (auto t = leaders.block_of(next))
                        blk.successors.push_back({*t, CfgEdgeKind::SwitchDefault, {}, {}});
                }
                else if constexpr (std::is_same_v<T, ReturnInstruction> ||
                                   std::is_same_v<T, ThrowInstruction>) {
                    // No normal successors.
                }
                else {
                    // Non-terminator block ender → fallthrough.
                    if (auto t = leaders.block_of(next))
                        blk.successors.push_back({*t, CfgEdgeKind::Fallthrough, {}, {}});
                }
            },
            last);
    }

    // D. Exception edges (per-block).
    for (const auto &t : code.tries) {
        // Resolve handler_off → handlers index via handler_byte_offsets.
        auto hit = std::find(code.handler_byte_offsets.begin(), code.handler_byte_offsets.end(),
                             t.handler_off);
        if (hit == code.handler_byte_offsets.end())
            continue;
        std::size_t handler_idx =
            static_cast<std::size_t>(std::distance(code.handler_byte_offsets.begin(), hit));
        if (handler_idx >= code.handlers.size())
            continue;
        const auto &handler = code.handlers[handler_idx];

        uint32_t try_end = t.start_addr + t.insn_count;
        for (auto &blk : blocks) {
            if (blk.start_offset < t.start_addr)
                continue;
            if (blk.start_offset >= try_end)
                continue;

            for (const auto &p : handler.handlers) {
                if (auto target = leaders.block_of(p.addr)) {
                    blk.successors.push_back(
                        {*target, CfgEdgeKind::Exception, {}, type_name(p.type_idx)});
                    blocks[*target].is_handler_entry = true;
                }
            }
            if (handler.catch_all_addr.has_value()) {
                if (auto target = leaders.block_of(*handler.catch_all_addr)) {
                    blk.successors.push_back({*target, CfgEdgeKind::ExceptionCatchAll, {}, {}});
                    blocks[*target].is_handler_entry = true;
                }
            }
        }
    }

    // E. Predecessors mirror successors, deduped.  Multiple parallel edges
    // (e.g. several switch cases targeting the same block) collapse to one
    // predecessor entry — most consumers expect predecessor uniqueness.
    for (const auto &blk : blocks) {
        for (const auto &edge : blk.successors)
            blocks[edge.target_block].predecessors.push_back(blk.index);
    }
    for (auto &blk : blocks) {
        std::sort(blk.predecessors.begin(), blk.predecessors.end());
        blk.predecessors.erase(std::unique(blk.predecessors.begin(), blk.predecessors.end()),
                               blk.predecessors.end());
    }

    return CfgAccess::make(std::move(blocks));
}

} // namespace detail

} // namespace dex
