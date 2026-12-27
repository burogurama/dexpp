/** Python bindings for the dex++ analysis API.
 *
 *  Mirrors the public surface of src/dex.hpp.  Conventions at the boundary:
 *  - std::expected errors raise dexpp's own exceptions (dexpp_errors.hpp):
 *    InvalidApkError, InvalidDexError, or their base class dexpp.Error, which
 *    is a ValueError.  A path that cannot be opened raises FileNotFoundError.
 *  - Not-found results (std::nullopt, null pointers) become None.
 *  - The C++ enums are Python enum.Enum classes, converted by value
 *    (dexpp_enums.hpp).
 *  - Class, Method, Field and ClassRef use the C++ operator== and std::hash:
 *    equal when they point at the same thing of the same analysis.  Every
 *    class with __eq__ also has __hash__ (pybind11 makes a class that defines
 *    only __eq__ unhashable).
 *  - Small span-returning accessors copy into Python lists.  The whole-program
 *    index tables (CallGraph.nodes/edges, Xrefs.referrers, Cfg.blocks) are
 *    zero-copy sequence views instead, and call-graph nodes/edges are handles
 *    with direct navigation (edge.callee, node.out_edges) — see bind_view.
 *  - Lazily-built singletons (call_graph / class_hierarchy / xrefs / cfg) are
 *    returned by reference with keep_alive so the owning context outlives them.
 *  - No Python object reads memory it does not keep alive.  Handles, views and
 *    the singletons above keep their owner alive.  Value objects do not, so
 *    they own all their data: a C++ value struct with a std::string_view
 *    member is never bound itself, but copied into an owned twin when it
 *    becomes a Python object (see namespace owned).  A new value struct with a
 *    view member must get an owned twin too.
 *  - A property is cheap or cached.  Anything that walks the whole program
 *    (or archive, or graph neighbourhood, or a method's bytecode) again on
 *    every read is a method instead: classes(), strings(), entries(),
 *    callers(), callees(), and Method's calls(), field_accesses(),
 *    string_loads(), type_uses(). */

#include <pybind11/operators.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <cstddef>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "analysis/build_state.hpp"
#include "apk/apk_build_state.hpp"
#include "dex.hpp"
#include "dexpp_access_flags.hpp"
#include "dexpp_bytes.hpp"
#include "dexpp_enums.hpp"
#include "dexpp_errors.hpp"
#include "dexpp_gil.hpp"

namespace py = pybind11;
using namespace dex;
using namespace dex::apk;
using dex::apk::detail::ApkBuildState;
using dex::detail::BuildState;
using dexpp_py::without_gil;

/** Registers the dex::model editable-DEX bindings (dexpp_model_py.cpp). */
void register_model(py::module_ &m);

namespace {

std::string method_repr_id(const MethodId &id)
{
    return id.class_descriptor + "->" + id.name + id.proto;
}

/** Recursively convert a resolved AnnotationValue into native Python objects:
 *  None / bool / int / float / str / list, the bound *Value classes for the
 *  values that name a type, a member, a prototype or a method handle, and
 *  Annotation for nested annotations. */
py::object annotation_value_to_py(const AnnotationValue &v)
{
    return std::visit(
        [](const auto &x) -> py::object {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, std::nullptr_t>)
                return py::none();
            else if constexpr (std::is_same_v<T, std::vector<AnnotationValue>>) {
                py::list out;
                for (const auto &item : x)
                    out.append(annotation_value_to_py(item));
                return out;
            }
            else if constexpr (std::is_same_v<T, std::shared_ptr<const Annotation>>)
                return py::cast(Annotation(*x)); // copy into a Python-owned object
            else
                return py::cast(x);
        },
        v.value);
}

// ===== value objects that own their strings =====
//
// Some C++ value structs hold std::string_view members that point into the
// AnalysisContext's string cache: StringLoad, TypeUse, CatchHandler,
// ParameterRegister and CfgEdge, and through them TryBlock and BasicBlock.  A
// view is valid only while the context lives.  A Python object that held such
// a struct would not keep the context alive, because a value has no handle.  So
// once the last Method and AnalysisContext were gone, reading its string would
// read freed memory.
//
// So those C++ structs are never bound.  Each one has a twin here with the
// same fields, where every view is a std::string, and it is copied into its
// twin at the moment it becomes a Python object.  The Python object then owns
// all its data and needs nothing else alive.
// Decode the APK's resource table on the first call, without the GIL.  Reading
// it afterwards returns at once.
void decode_resources(const Apk &apk)
{
    if (!ApkBuildState::has_resources(apk))
        without_gil([&] { (void)apk.resources(); });
}

namespace owned {

struct StringLoad
{
    uint32_t code_offset;
    std::string value;
};

struct TypeUse
{
    uint32_t code_offset;
    std::string descriptor;
    TypeUseKind kind;
};

struct CatchHandler
{
    std::string type_descriptor;
    uint32_t handler_offset;
};

struct TryBlock
{
    uint32_t start_offset;
    uint32_t end_offset;
    std::vector<CatchHandler> handlers;
    std::optional<uint32_t> catch_all_offset;
};

struct ParameterRegister
{
    uint16_t reg;
    std::string type;
    bool is_this;
    bool is_wide;
};

struct CfgEdge
{
    uint32_t target_block;
    CfgEdgeKind kind;
    std::optional<int32_t> case_key;
    std::optional<std::string> catch_type;
};

struct BasicBlock
{
    uint32_t index;
    uint32_t start_offset;
    uint32_t end_offset;
    uint32_t first_insn;
    uint32_t insn_count;
    std::vector<CfgEdge> successors;
    std::vector<uint32_t> predecessors;
    bool is_handler_entry;
};

StringLoad from(const dex::StringLoad &s) { return {s.code_offset, std::string(s.value)}; }

TypeUse from(const dex::TypeUse &t) { return {t.code_offset, std::string(t.descriptor), t.kind}; }

CatchHandler from(const dex::CatchHandler &h)
{
    return {std::string(h.type_descriptor), h.handler_offset};
}

ParameterRegister from(const dex::ParameterRegister &p)
{
    return {p.reg, std::string(p.type), p.is_this, p.is_wide};
}

CfgEdge from(const dex::CfgEdge &e)
{
    std::optional<std::string> catch_type;
    if (e.catch_type)
        catch_type.emplace(*e.catch_type);
    return {e.target_block, e.kind, e.case_key, std::move(catch_type)};
}

// Declared before from_all, so that it can find them: a vector of try blocks
// is copied with from_all too.
TryBlock from(const dex::TryBlock &t);
BasicBlock from(const dex::BasicBlock &b);

/** The owned twin of every element of @p values, in order. */
template <typename T> auto from_all(const std::vector<T> &values)
{
    std::vector<decltype(from(values.front()))> out;
    out.reserve(values.size());
    for (const T &v : values)
        out.push_back(from(v));
    return out;
}

TryBlock from(const dex::TryBlock &t)
{
    return {t.start_offset, t.end_offset, from_all(t.handlers), t.catch_all_offset};
}

BasicBlock from(const dex::BasicBlock &b)
{
    return {b.index,      b.start_offset,         b.end_offset,   b.first_insn,
            b.insn_count, from_all(b.successors), b.predecessors, b.is_handler_entry};
}

} // namespace owned

// ===== zero-copy views and call-graph handles =====
//
// The whole-program structures (call graph, xrefs, CFG) are flat C++ tables
// that refer to each other by index: an edge names its callee as an index into
// the node table, an xref site names its method as an index into referrers.
// Copying a table into a Python list on every property access made the
// natural `cg.nodes[e.callee_node]` cost a full copy per edge.  Instead each
// table is exposed as a read-only sequence view over the C++ storage: O(1)
// indexing, elements built only when touched, nothing copied up front.  A view
// holds the Python object that owns the table, which keeps the
// AnalysisContext alive for as long as the view or its elements live.

std::size_t checked_index(py::ssize_t i, std::size_t size)
{
    if (i < 0)
        i += static_cast<py::ssize_t>(size);
    if (i < 0 || static_cast<std::size_t>(i) >= size)
        throw py::index_error("index out of range");
    return static_cast<std::size_t>(i);
}

/** Forward iterator over a view, yielding view.at(pos). */
template <typename View> struct ViewIterator
{
    const View *view;
    std::size_t pos;

    py::object operator*() const { return view->at(pos); }
    ViewIterator &operator++()
    {
        ++pos;
        return *this;
    }
    bool operator==(const ViewIterator &other) const { return pos == other.pos; }
};

/** Bind @p View (which provides `size()` and `py::object at(i)`) as a
 *  read-only Python sequence: len, int and slice indexing, iteration. */
template <typename View>
py::class_<View> bind_view(py::module_ &m, const char *name, const char *doc)
{
    py::class_<View> cls(m, name, doc);
    cls.def("__len__", &View::size)
        .def(
            "__getitem__",
            [](const View &v, py::ssize_t i) { return v.at(checked_index(i, v.size())); },
            py::arg("index"))
        .def(
            "__getitem__",
            [](const View &v, const py::slice &s) {
                std::size_t start = 0, stop = 0, step = 0, length = 0;
                if (!s.compute(v.size(), &start, &stop, &step, &length))
                    throw py::error_already_set();
                py::list out;
                for (std::size_t k = 0; k < length; ++k, start += step)
                    out.append(v.at(start));
                return out;
            },
            py::arg("index"))
        .def(
            "__iter__",
            [](const View &v) {
                return py::make_iterator(ViewIterator<View>{&v, 0},
                                         ViewIterator<View>{&v, v.size()});
            },
            py::keep_alive<0, 1>());
    py::module_::import("collections.abc").attr("Sequence").attr("register")(cls);
    return cls;
}

/** Handle to one call-graph node, bound as `CallNode`.  Like Class/Method it
 *  is a cheap reference, not a copy: it holds the Python CallGraph object
 *  (keeping the context alive) and the node's index. */
struct NodeRef
{
    py::object owner;
    const CallGraph *graph;
    uint32_t index;

    const CallNode &get() const { return graph->nodes()[index]; }
    bool operator==(const NodeRef &other) const
    {
        return graph == other.graph && index == other.index;
    }
};

/** Handle to one call-graph edge, bound as `CallEdge`. */
struct EdgeRef
{
    py::object owner;
    const CallGraph *graph;
    uint32_t index;

    const CallEdge &get() const { return graph->edges()[index]; }
    bool operator==(const EdgeRef &other) const
    {
        return graph == other.graph && index == other.index;
    }
};

/** All nodes of the graph (when @p subset is unset), or the nodes whose
 *  indices @p subset lists — a node's dispatch targets / sources, or the
 *  result of callees() / callers().  @p storage owns the indices when they
 *  were computed for this view. */
struct CallNodeView
{
    py::object owner;
    const CallGraph *graph;
    std::optional<std::span<const uint32_t>> subset = std::nullopt;
    std::shared_ptr<const std::vector<uint32_t>> storage = nullptr;

    std::size_t size() const { return subset ? subset->size() : graph->nodes().size(); }
    py::object at(std::size_t i) const
    {
        uint32_t index = subset ? (*subset)[i] : static_cast<uint32_t>(i);
        return py::cast(NodeRef{owner, graph, index});
    }

    /** A view over node indices computed for it (callees / callers). */
    static CallNodeView owning(py::object owner, const CallGraph *graph,
                               std::vector<uint32_t> indices)
    {
        auto held = std::make_shared<const std::vector<uint32_t>>(std::move(indices));
        return CallNodeView{std::move(owner), graph, std::span<const uint32_t>(*held), held};
    }
};

/** All edges of the graph (when @p subset is null), or the edges whose
 *  indices @p subset lists — a node's outgoing / incoming vector, or the
 *  result of where().  @p storage owns @p subset when where() built it. */
struct CallEdgeView
{
    py::object owner;
    const CallGraph *graph;
    const std::vector<uint32_t> *subset = nullptr;
    std::shared_ptr<const std::vector<uint32_t>> storage = nullptr;

    std::size_t size() const { return subset ? subset->size() : graph->edges().size(); }
    uint32_t index_at(std::size_t i) const
    {
        return subset ? (*subset)[i] : static_cast<uint32_t>(i);
    }
    py::object at(std::size_t i) const { return py::cast(EdgeRef{owner, graph, index_at(i)}); }

    /** The edges of this view matching every given filter, selected in C++:
     *  a large app has millions of call sites, too many to filter one by one
     *  in Python. */
    CallEdgeView where(std::optional<EdgeOrigin> origin, std::optional<InvokeKind> kind) const
    {
        auto picked = std::make_shared<std::vector<uint32_t>>();
        auto edges = graph->edges();
        for (std::size_t i = 0, n = size(); i < n; ++i) {
            uint32_t index = index_at(i);
            const CallEdge &e = edges[index];
            if ((!origin || e.origin == *origin) && (!kind || e.kind == *kind))
                picked->push_back(index);
        }
        return CallEdgeView{owner, graph, picked.get(), picked};
    }
};

struct ReferrerView
{
    py::object owner;
    const Xrefs *xrefs;

    std::size_t size() const { return xrefs->referrers().size(); }
    py::object at(std::size_t i) const { return py::cast(xrefs->referrers()[i]); }
};

/** Cfg.blocks.  Each block it hands out is an owned copy (owned::BasicBlock),
 *  so a block stays valid after the view and the analysis are gone. */
struct BasicBlockView
{
    py::object owner;
    const Cfg *cfg;

    std::size_t size() const { return cfg->blocks().size(); }
    py::object at(std::size_t i) const { return py::cast(owned::from(cfg->blocks()[i])); }
};

/** Method.instructions: one method's decoded bytecode, straight from the
 *  context's instruction cache.  The span stays valid while the Method lives
 *  (a Method keeps its context alive), and the view holds the Method object.
 *  Each element is copied into a new Python object when it is read. */
struct InstructionView
{
    py::object owner;
    std::span<const Instruction> insns;

    std::size_t size() const { return insns.size(); }
    py::object at(std::size_t i) const { return py::cast(insns[i], py::return_value_policy::copy); }
};

py::object method_or_none(std::optional<Method> m)
{
    if (!m.has_value())
        return py::none();
    return py::cast(std::move(*m));
}

} // namespace

PYBIND11_MODULE(dexpp, m)
{
    m.doc() = "Python bindings for dex++, a static-analysis library for Android DEX files";
    m.attr("__version__") = DEXPP_VERSION;

    dexpp_py::define_error_classes(m);
    dexpp_py::define_access_flags(m);
    dexpp_py::define_enums(m);

    // ===== free functions =====

    m.def("opcode_name", &opcode_name, py::arg("opcode"),
          "Mnemonic for a raw Dalvik opcode byte (e.g. 0x6e -> 'invoke-virtual').");
    m.def("to_string", &to_string, py::arg("instruction"),
          "Render a decoded instruction as '<mnemonic> <operands>' with raw pool indices; "
          "Method.disassemble() names them.");

    // ===== identities =====

    py::class_<MethodId>(m, "MethodId")
        .def(py::init<std::string, std::string, std::string>(), py::arg("class_descriptor"),
             py::arg("name"), py::arg("proto"))
        .def_readonly("class_descriptor", &MethodId::class_descriptor)
        .def_readonly("name", &MethodId::name)
        .def_readonly("proto", &MethodId::proto)
        .def(py::self == py::self)
        .def("__hash__", [](const MethodId &id) { return MethodIdHash{}(id); })
        .def("__repr__", [](const MethodId &id) { return "MethodId(" + method_repr_id(id) + ")"; });

    py::class_<FieldId>(m, "FieldId")
        .def(py::init<std::string, std::string, std::string>(), py::arg("class_descriptor"),
             py::arg("name"), py::arg("type"))
        .def_readonly("class_descriptor", &FieldId::class_descriptor)
        .def_readonly("name", &FieldId::name)
        .def_readonly("type", &FieldId::type)
        .def(py::self == py::self)
        .def("__hash__", [](const FieldId &id) { return FieldIdHash{}(id); })
        .def("__repr__", [](const FieldId &id) {
            return "FieldId(" + id.class_descriptor + "->" + id.name + ":" + id.type + ")";
        });

    // ===== annotations =====

    py::class_<AnnotationValue::TypeValue>(m, "TypeValue")
        .def_readonly("descriptor", &AnnotationValue::TypeValue::descriptor)
        .def(py::self == py::self)
        .def("__hash__",
             [](const AnnotationValue::TypeValue &t) {
                 return std::hash<std::string>{}(t.descriptor);
             })
        .def("__repr__",
             [](const AnnotationValue::TypeValue &t) { return "TypeValue(" + t.descriptor + ")"; });

    py::class_<AnnotationValue::EnumValue>(m, "EnumValue")
        .def_readonly("constant", &AnnotationValue::EnumValue::constant)
        .def(py::self == py::self)
        .def("__hash__",
             [](const AnnotationValue::EnumValue &e) { return FieldIdHash{}(e.constant); })
        .def("__repr__", [](const AnnotationValue::EnumValue &e) {
            return "EnumValue(" + e.constant.class_descriptor + "->" + e.constant.name + ")";
        });

    py::class_<AnnotationValue::FieldValue>(m, "FieldValue")
        .def_readonly("field", &AnnotationValue::FieldValue::field)
        .def(py::self == py::self)
        .def("__hash__",
             [](const AnnotationValue::FieldValue &f) { return FieldIdHash{}(f.field); });

    py::class_<AnnotationValue::MethodValue>(m, "MethodValue")
        .def_readonly("method", &AnnotationValue::MethodValue::method)
        .def(py::self == py::self)
        .def("__hash__",
             [](const AnnotationValue::MethodValue &r) { return MethodIdHash{}(r.method); });

    py::class_<AnnotationValue::MethodTypeValue>(m, "MethodTypeValue")
        .def_readonly("proto", &AnnotationValue::MethodTypeValue::proto)
        .def(py::self == py::self)
        .def("__hash__", [](const AnnotationValue::MethodTypeValue &t) {
            return std::hash<std::string>{}(t.proto);
        });

    py::class_<AnnotationValue::MethodHandleValue>(m, "MethodHandleValue")
        .def_readonly("kind", &AnnotationValue::MethodHandleValue::kind)
        .def_readonly("member", &AnnotationValue::MethodHandleValue::member)
        .def(py::self == py::self)
        .def("__hash__",
             [](const AnnotationValue::MethodHandleValue &h) {
                 std::size_t member = std::visit(
                     [](const auto &id) -> std::size_t {
                         if constexpr (std::is_same_v<std::decay_t<decltype(id)>, MethodId>)
                             return MethodIdHash{}(id);
                         else
                             return FieldIdHash{}(id);
                     },
                     h.member);
                 return member * 31 + static_cast<std::size_t>(h.kind);
             })
        .def("__repr__", [](const AnnotationValue::MethodHandleValue &h) {
            std::string member = std::visit(
                [](const auto &id) -> std::string {
                    if constexpr (std::is_same_v<std::decay_t<decltype(id)>, MethodId>)
                        return method_repr_id(id);
                    else
                        return id.class_descriptor + "->" + id.name + ":" + id.type;
                },
                h.member);
            return "MethodHandleValue(" + member + ")";
        });

    py::class_<Annotation>(m, "Annotation")
        .def_readonly("type_descriptor", &Annotation::type_descriptor)
        .def_readonly("visibility", &Annotation::visibility)
        .def_property_readonly("elements",
                               [](const Annotation &a) {
                                   py::dict out;
                                   for (const auto &e : a.elements)
                                       out[py::str(e.name)] = annotation_value_to_py(e.value);
                                   return out;
                               })
        .def("__repr__",
             [](const Annotation &a) { return "Annotation(" + a.type_descriptor + ")"; });

    // ===== instructions =====

    py::class_<InstructionBase>(m, "InstructionBase")
        .def_readonly("offset", &InstructionBase::offset)
        .def_readonly("opcode", &InstructionBase::opcode)
        .def_readonly("size", &InstructionBase::size);

    py::class_<NopInstruction>(m, "NopInstruction").def_readonly("base", &NopInstruction::base);

    py::class_<InvalidInstruction>(m, "InvalidInstruction")
        .def_readonly("base", &InvalidInstruction::base);

    py::class_<GotoInstruction>(m, "GotoInstruction")
        .def_readonly("base", &GotoInstruction::base)
        .def_readonly("branch_offset", &GotoInstruction::branch_offset);

    py::class_<IfInstruction>(m, "IfInstruction")
        .def_readonly("base", &IfInstruction::base)
        .def_readonly("branch_offset", &IfInstruction::branch_offset)
        .def_readonly("reg_a", &IfInstruction::reg_a)
        .def_readonly("reg_b", &IfInstruction::reg_b);

    py::class_<IfZeroInstruction>(m, "IfZeroInstruction")
        .def_readonly("base", &IfZeroInstruction::base)
        .def_readonly("branch_offset", &IfZeroInstruction::branch_offset)
        .def_readonly("reg", &IfZeroInstruction::reg);

    py::class_<SwitchCase>(m, "SwitchCase")
        .def_readonly("key", &SwitchCase::key)
        .def_readonly("target", &SwitchCase::target);

    py::class_<SwitchInstruction>(m, "SwitchInstruction")
        .def_readonly("base", &SwitchInstruction::base)
        .def_readonly("payload_offset", &SwitchInstruction::payload_offset)
        .def_readonly("reg", &SwitchInstruction::reg)
        .def_readonly("is_packed", &SwitchInstruction::is_packed)
        .def_readonly("cases", &SwitchInstruction::cases);

    py::class_<ReturnInstruction>(m, "ReturnInstruction")
        .def_readonly("base", &ReturnInstruction::base)
        .def_readonly("reg", &ReturnInstruction::reg)
        .def_readonly("width", &ReturnInstruction::width);

    py::class_<ThrowInstruction>(m, "ThrowInstruction")
        .def_readonly("base", &ThrowInstruction::base)
        .def_readonly("reg", &ThrowInstruction::reg);

    py::class_<MoveInstruction>(m, "MoveInstruction")
        .def_readonly("base", &MoveInstruction::base)
        .def_readonly("dest", &MoveInstruction::dest)
        .def_readonly("src", &MoveInstruction::src)
        .def_readonly("width", &MoveInstruction::width);

    py::class_<ConstInstruction>(m, "ConstInstruction")
        .def_readonly("base", &ConstInstruction::base)
        .def_readonly("dest", &ConstInstruction::dest)
        .def_readonly("value", &ConstInstruction::value)
        .def_readonly("width", &ConstInstruction::width);

    py::class_<ConstStringInstruction>(m, "ConstStringInstruction")
        .def_readonly("base", &ConstStringInstruction::base)
        .def_readonly("dest", &ConstStringInstruction::dest)
        .def_readonly("string_index", &ConstStringInstruction::string_index);

    py::class_<ConstClassInstruction>(m, "ConstClassInstruction")
        .def_readonly("base", &ConstClassInstruction::base)
        .def_readonly("dest", &ConstClassInstruction::dest)
        .def_readonly("type_index", &ConstClassInstruction::type_index);

    py::class_<ConstMethodHandleInstruction>(m, "ConstMethodHandleInstruction")
        .def_readonly("base", &ConstMethodHandleInstruction::base)
        .def_readonly("dest", &ConstMethodHandleInstruction::dest)
        .def_readonly("method_handle_index", &ConstMethodHandleInstruction::method_handle_index);

    py::class_<ConstMethodTypeInstruction>(m, "ConstMethodTypeInstruction")
        .def_readonly("base", &ConstMethodTypeInstruction::base)
        .def_readonly("dest", &ConstMethodTypeInstruction::dest)
        .def_readonly("proto_index", &ConstMethodTypeInstruction::proto_index);

    py::class_<TypeInstruction>(m, "TypeInstruction")
        .def_readonly("base", &TypeInstruction::base)
        .def_readonly("type_index", &TypeInstruction::type_index)
        .def_readonly("dest", &TypeInstruction::dest)
        .def_readonly("src", &TypeInstruction::src);

    py::class_<FilledNewArrayInstruction>(m, "FilledNewArrayInstruction")
        .def_readonly("base", &FilledNewArrayInstruction::base)
        .def_readonly("type_index", &FilledNewArrayInstruction::type_index)
        .def_readonly("arg_regs", &FilledNewArrayInstruction::arg_regs);

    py::class_<MonitorInstruction>(m, "MonitorInstruction")
        .def_readonly("base", &MonitorInstruction::base)
        .def_readonly("reg", &MonitorInstruction::reg)
        .def_readonly("is_enter", &MonitorInstruction::is_enter);

    py::class_<FillArrayInstruction>(m, "FillArrayInstruction")
        .def_readonly("base", &FillArrayInstruction::base)
        .def_readonly("reg", &FillArrayInstruction::reg)
        .def_readonly("payload_offset", &FillArrayInstruction::payload_offset);

    py::class_<CompareInstruction>(m, "CompareInstruction")
        .def_readonly("base", &CompareInstruction::base)
        .def_readonly("dest", &CompareInstruction::dest)
        .def_readonly("src_a", &CompareInstruction::src_a)
        .def_readonly("src_b", &CompareInstruction::src_b)
        .def_readonly("src_width", &CompareInstruction::src_width);

    py::class_<ArrayOpInstruction>(m, "ArrayOpInstruction")
        .def_readonly("base", &ArrayOpInstruction::base)
        .def_readonly("value_reg", &ArrayOpInstruction::value_reg)
        .def_readonly("array_reg", &ArrayOpInstruction::array_reg)
        .def_readonly("index_reg", &ArrayOpInstruction::index_reg)
        .def_readonly("is_write", &ArrayOpInstruction::is_write)
        .def_readonly("width", &ArrayOpInstruction::width);

    py::class_<ArrayLengthInstruction>(m, "ArrayLengthInstruction")
        .def_readonly("base", &ArrayLengthInstruction::base)
        .def_readonly("dest", &ArrayLengthInstruction::dest)
        .def_readonly("array_reg", &ArrayLengthInstruction::array_reg);

    py::class_<FieldInstruction>(m, "FieldInstruction")
        .def_readonly("base", &FieldInstruction::base)
        .def_readonly("field_index", &FieldInstruction::field_index)
        .def_readonly("value_reg", &FieldInstruction::value_reg)
        .def_readonly("object_reg", &FieldInstruction::object_reg)
        .def_readonly("is_static", &FieldInstruction::is_static)
        .def_readonly("is_write", &FieldInstruction::is_write)
        .def_readonly("width", &FieldInstruction::width);

    py::class_<InvokeInstruction>(m, "InvokeInstruction")
        .def_readonly("base", &InvokeInstruction::base)
        .def_readonly("method_index", &InvokeInstruction::method_index)
        .def_readonly("arg_regs", &InvokeInstruction::arg_regs);

    py::class_<InvokePolymorphicInstruction>(m, "InvokePolymorphicInstruction")
        .def_readonly("base", &InvokePolymorphicInstruction::base)
        .def_readonly("method_index", &InvokePolymorphicInstruction::method_index)
        .def_readonly("proto_index", &InvokePolymorphicInstruction::proto_index)
        .def_readonly("arg_regs", &InvokePolymorphicInstruction::arg_regs);

    py::class_<InvokeCustomInstruction>(m, "InvokeCustomInstruction")
        .def_readonly("base", &InvokeCustomInstruction::base)
        .def_readonly("call_site_index", &InvokeCustomInstruction::call_site_index)
        .def_readonly("arg_regs", &InvokeCustomInstruction::arg_regs);

    py::class_<UnaryOpInstruction>(m, "UnaryOpInstruction")
        .def_readonly("base", &UnaryOpInstruction::base)
        .def_readonly("dest", &UnaryOpInstruction::dest)
        .def_readonly("src", &UnaryOpInstruction::src)
        .def_readonly("dest_width", &UnaryOpInstruction::dest_width)
        .def_readonly("src_width", &UnaryOpInstruction::src_width);

    py::class_<BinaryOpInstruction>(m, "BinaryOpInstruction")
        .def_readonly("base", &BinaryOpInstruction::base)
        .def_readonly("dest", &BinaryOpInstruction::dest)
        .def_readonly("src_a", &BinaryOpInstruction::src_a)
        .def_readonly("src_b", &BinaryOpInstruction::src_b)
        .def_readonly("width", &BinaryOpInstruction::width);

    py::class_<BinaryLitInstruction>(m, "BinaryLitInstruction")
        .def_readonly("base", &BinaryLitInstruction::base)
        .def_readonly("dest", &BinaryLitInstruction::dest)
        .def_readonly("src", &BinaryLitInstruction::src)
        .def_readonly("literal", &BinaryLitInstruction::literal);

    bind_view<InstructionView>(m, "InstructionView",
                               "Read-only sequence of one method's instructions; reading one "
                               "does not copy the others.");

    // ===== CFG =====

    py::class_<owned::CfgEdge>(m, "CfgEdge")
        .def_readonly("target_block", &owned::CfgEdge::target_block)
        .def_readonly("kind", &owned::CfgEdge::kind)
        .def_readonly("case_key", &owned::CfgEdge::case_key)
        .def_readonly("catch_type", &owned::CfgEdge::catch_type);

    py::class_<owned::BasicBlock>(m, "BasicBlock")
        .def_readonly("index", &owned::BasicBlock::index)
        .def_readonly("start_offset", &owned::BasicBlock::start_offset)
        .def_readonly("end_offset", &owned::BasicBlock::end_offset)
        .def_readonly("first_insn", &owned::BasicBlock::first_insn)
        .def_readonly("insn_count", &owned::BasicBlock::insn_count)
        .def_readonly("successors", &owned::BasicBlock::successors)
        .def_readonly("predecessors", &owned::BasicBlock::predecessors)
        .def_readonly("is_handler_entry", &owned::BasicBlock::is_handler_entry);

    bind_view<BasicBlockView>(m, "BasicBlockView",
                              "Read-only sequence of a CFG's blocks; indexing does not copy "
                              "the others.");

    py::class_<Cfg>(m, "Cfg")
        .def_property_readonly(
            "blocks",
            [](py::object self) { return BasicBlockView{self, &self.cast<const Cfg &>()}; })
        .def_property_readonly("entry",
                               [](const Cfg &c) -> py::object {
                                   if (c.empty())
                                       return py::none();
                                   return py::cast(owned::from(c.entry()));
                               })
        .def(
            "block_at_offset",
            [](const Cfg &c, uint32_t offset) -> py::object {
                const BasicBlock *b = c.block_at_offset(offset);
                if (!b)
                    return py::none();
                return py::cast(owned::from(*b));
            },
            py::arg("offset"))
        .def_property_readonly("empty", &Cfg::empty)
        .def("__len__", [](const Cfg &c) { return c.blocks().size(); });

    // ===== handles =====

    py::class_<ClassRef>(m, "ClassRef")
        .def_property_readonly("descriptor",
                               [](const ClassRef &r) { return std::string(r.descriptor()); })
        .def_property_readonly("is_resolved", &ClassRef::is_resolved)
        .def("resolve", &ClassRef::resolve)
        .def(py::self == py::self)
        .def("__hash__", [](const ClassRef &r) { return std::hash<ClassRef>{}(r); })
        .def("__repr__",
             [](const ClassRef &r) { return "ClassRef(" + std::string(r.descriptor()) + ")"; });

    py::class_<Field>(m, "Field")
        .def_property_readonly("name", [](const Field &f) { return std::string(f.name()); })
        .def_property_readonly("declaring_class", &Field::declaring_class)
        .def_property_readonly("type", [](const Field &f) { return std::string(f.type()); })
        .def_property_readonly("id", &Field::id)
        .def_property_readonly("access_flags",
                               [](const Field &f) {
                                   return dexpp_py::access_flags_to_py(
                                       static_cast<uint32_t>(f.access_flags()));
                               })
        .def_property_readonly("is_public", &Field::is_public)
        .def_property_readonly("is_static", &Field::is_static)
        .def_property_readonly("is_final", &Field::is_final)
        .def_property_readonly("annotations", &Field::annotations)
        .def_property_readonly("initial_value",
                               [](const Field &f) -> py::object {
                                   auto v = f.initial_value();
                                   if (!v.has_value())
                                       return py::none();
                                   return annotation_value_to_py(*v);
                               })
        .def(py::self == py::self)
        .def("__hash__", [](const Field &f) { return std::hash<Field>{}(f); })
        .def("__repr__", [](const Field &f) { return "Field(" + std::string(f.name()) + ")"; });

    // ===== forward references & try blocks =====

    py::class_<MethodCall>(m, "MethodCall")
        .def_readonly("code_offset", &MethodCall::code_offset)
        .def_readonly("target", &MethodCall::target)
        .def_readonly("kind", &MethodCall::kind);

    py::class_<FieldAccess>(m, "FieldAccess")
        .def_readonly("code_offset", &FieldAccess::code_offset)
        .def_readonly("field", &FieldAccess::field)
        .def_readonly("is_write", &FieldAccess::is_write)
        .def_readonly("is_static", &FieldAccess::is_static);

    py::class_<owned::StringLoad>(m, "StringLoad")
        .def_readonly("code_offset", &owned::StringLoad::code_offset)
        .def_readonly("value", &owned::StringLoad::value);

    py::class_<owned::TypeUse>(m, "TypeUse")
        .def_readonly("code_offset", &owned::TypeUse::code_offset)
        .def_readonly("descriptor", &owned::TypeUse::descriptor)
        .def_readonly("kind", &owned::TypeUse::kind);

    py::class_<owned::CatchHandler>(m, "CatchHandler")
        .def_readonly("type_descriptor", &owned::CatchHandler::type_descriptor)
        .def_readonly("handler_offset", &owned::CatchHandler::handler_offset);

    py::class_<owned::TryBlock>(m, "TryBlock")
        .def_readonly("start_offset", &owned::TryBlock::start_offset)
        .def_readonly("end_offset", &owned::TryBlock::end_offset)
        .def_readonly("handlers", &owned::TryBlock::handlers)
        .def_readonly("catch_all_offset", &owned::TryBlock::catch_all_offset);

    py::class_<DisassemblyLine>(m, "DisassemblyLine")
        .def_readonly("offset", &DisassemblyLine::offset)
        .def_readonly("text", &DisassemblyLine::text);

    py::class_<owned::ParameterRegister>(m, "ParameterRegister")
        .def_readonly("reg", &owned::ParameterRegister::reg)
        .def_readonly("type", &owned::ParameterRegister::type)
        .def_readonly("is_this", &owned::ParameterRegister::is_this)
        .def_readonly("is_wide", &owned::ParameterRegister::is_wide);

    py::class_<Method>(m, "Method")
        .def_property_readonly("name", [](const Method &m_) { return std::string(m_.name()); })
        .def_property_readonly("declaring_class", &Method::declaring_class)
        .def_property_readonly("id", &Method::id)
        .def_property_readonly("proto", [](const Method &m_) { return std::string(m_.proto()); })
        .def_property_readonly("return_type",
                               [](const Method &m_) { return std::string(m_.return_type()); })
        .def_property_readonly("parameters",
                               [](const Method &m_) {
                                   std::vector<std::string> out;
                                   for (std::string_view p : m_.parameters())
                                       out.emplace_back(p);
                                   return out;
                               })
        .def_property_readonly("access_flags",
                               [](const Method &m_) {
                                   return dexpp_py::access_flags_to_py(
                                       static_cast<uint32_t>(m_.access_flags()));
                               })
        .def_property_readonly("has_code", &Method::has_code)
        .def_property_readonly("is_constructor", &Method::is_constructor)
        .def_property_readonly("is_static", &Method::is_static)
        .def_property_readonly("is_public", &Method::is_public)
        .def_property_readonly("is_private", &Method::is_private)
        .def_property_readonly("is_abstract", &Method::is_abstract)
        .def_property_readonly("is_native", &Method::is_native)
        .def_property_readonly("instructions",
                               [](py::object self) {
                                   const Method &m_ = self.cast<const Method &>();
                                   return InstructionView{self, m_.instructions()};
                               })
        .def_property_readonly("cfg", &Method::cfg, py::return_value_policy::reference_internal)
        .def_property_readonly("register_count", &Method::register_count)
        .def_property_readonly(
            "parameter_registers",
            [](const Method &m_) { return owned::from_all(m_.parameter_registers()); })
        .def("calls", &Method::calls)
        .def("field_accesses", &Method::field_accesses)
        .def("string_loads", [](const Method &m_) { return owned::from_all(m_.string_loads()); })
        .def("type_uses", [](const Method &m_) { return owned::from_all(m_.type_uses()); })
        .def("disassemble", &Method::disassemble)
        .def_property_readonly("try_blocks",
                               [](const Method &m_) { return owned::from_all(m_.try_blocks()); })
        .def_property_readonly("annotations", &Method::annotations)
        .def(py::self == py::self)
        .def("__hash__", [](const Method &m_) { return std::hash<Method>{}(m_); })
        .def("__repr__", [](const Method &m_) {
            return "Method(" + std::string(m_.declaring_class().descriptor()) + "->" +
                   std::string(m_.name()) + ")";
        });

    py::class_<Class>(m, "Class")
        .def_property_readonly("descriptor",
                               [](const Class &c) { return std::string(c.descriptor()); })
        .def_property_readonly("package", &Class::package)
        .def_property_readonly("superclass", &Class::superclass)
        .def_property_readonly("interfaces", &Class::interfaces)
        .def_property_readonly("methods", &Class::methods)
        .def_property_readonly("fields", &Class::fields)
        .def_property_readonly("annotations", &Class::annotations)
        .def_property_readonly("access_flags",
                               [](const Class &c) {
                                   return dexpp_py::access_flags_to_py(
                                       static_cast<uint32_t>(c.access_flags()));
                               })
        .def_property_readonly("source_file",
                               [](const Class &c) -> py::object {
                                   auto sf = c.source_file();
                                   if (!sf.has_value())
                                       return py::none();
                                   return py::cast(std::string(*sf));
                               })
        .def_property_readonly("is_public", &Class::is_public)
        .def_property_readonly("is_abstract", &Class::is_abstract)
        .def_property_readonly("is_interface", &Class::is_interface)
        .def_property_readonly("is_final", &Class::is_final)
        .def_property_readonly("is_enum", &Class::is_enum)
        .def(py::self == py::self)
        .def("__hash__", [](const Class &c) { return std::hash<Class>{}(c); })
        .def("__repr__",
             [](const Class &c) { return "Class(" + std::string(c.descriptor()) + ")"; });

    // ===== call graph =====

    py::class_<EdgeRef>(m, "CallEdge")
        .def_property_readonly("caller_node", [](const EdgeRef &e) { return e.get().caller_node; })
        .def_property_readonly("callee_node", [](const EdgeRef &e) { return e.get().callee_node; })
        .def_property_readonly(
            "caller",
            [](const EdgeRef &e) { return NodeRef{e.owner, e.graph, e.get().caller_node}; },
            "The calling node (same as graph.nodes[caller_node]).")
        .def_property_readonly(
            "callee",
            [](const EdgeRef &e) { return NodeRef{e.owner, e.graph, e.get().callee_node}; },
            "The called node (same as graph.nodes[callee_node]).")
        .def_property_readonly("kind", [](const EdgeRef &e) { return e.get().kind; })
        .def_property_readonly("code_offset", [](const EdgeRef &e) { return e.get().code_offset; })
        .def_property_readonly("origin", [](const EdgeRef &e) { return e.get().origin; })
        .def_property_readonly(
            "dispatch_targets",
            [](const EdgeRef &e) {
                return CallNodeView{e.owner, e.graph, e.graph->dispatch_targets(e.get())};
            },
            "Where this call site may also dispatch at runtime (class-hierarchy "
            "analysis): callee.dispatch_targets for a DECLARED invoke-virtual / "
            "invoke-interface edge, empty for every other edge.")
        .def(py::self == py::self)
        .def("__hash__", [](const EdgeRef &e) { return std::hash<uint32_t>{}(e.index); })
        .def("__repr__", [](const EdgeRef &e) {
            const auto &nodes = e.graph->nodes();
            return "CallEdge(" + method_repr_id(nodes[e.get().caller_node].id) + " -> " +
                   method_repr_id(nodes[e.get().callee_node].id) + ")";
        });

    py::class_<NodeRef>(m, "CallNode")
        .def_property_readonly("index", [](const NodeRef &n) { return n.index; })
        .def_property_readonly(
            "id", [](const NodeRef &n) -> const MethodId & { return n.get().id; },
            py::return_value_policy::reference_internal)
        .def_property_readonly("kind", [](const NodeRef &n) { return n.get().kind; })
        .def_property_readonly("outgoing", [](const NodeRef &n) { return n.get().outgoing; })
        .def_property_readonly("incoming", [](const NodeRef &n) { return n.get().incoming; })
        .def_property_readonly(
            "out_edges",
            [](const NodeRef &n) { return CallEdgeView{n.owner, n.graph, &n.get().outgoing}; },
            "Edges leaving this node (its call sites), as CallEdge objects.")
        .def_property_readonly(
            "in_edges",
            [](const NodeRef &n) { return CallEdgeView{n.owner, n.graph, &n.get().incoming}; },
            "Edges entering this node (its callers' call sites), as CallEdge objects.")
        .def_property_readonly(
            "dispatch_targets",
            [](const NodeRef &n) {
                return CallNodeView{n.owner, n.graph, n.graph->dispatch_targets(n.index)};
            },
            "Methods a virtual / interface call declared against this one may dispatch "
            "to at runtime, besides itself and its own upward resolution.  Shared by "
            "every such call site.")
        .def_property_readonly(
            "dispatch_sources",
            [](const NodeRef &n) {
                return CallNodeView{n.owner, n.graph, n.graph->dispatch_sources(n.index)};
            },
            "The reverse of dispatch_targets: methods through which a virtual / "
            "interface call can dispatch to this one.")
        .def(
            "callees",
            [](const NodeRef &n) {
                return CallNodeView::owning(n.owner, n.graph, n.graph->callees(n.index));
            },
            "Every node this method's call sites may reach, dispatch targets included; "
            "deduplicated, in index order.  Computed and sorted again on each call.")
        .def(
            "callers",
            [](const NodeRef &n) {
                return CallNodeView::owning(n.owner, n.graph, n.graph->callers(n.index));
            },
            "Every node with a call site that may reach this method, through virtual "
            "dispatch included; deduplicated, in index order.  Computed and sorted again "
            "on each call.")
        .def_property_readonly(
            "method", [](const NodeRef &n) { return method_or_none(n.graph->method_for(n.get())); },
            "The Method of a DEFINED node; None for an EXTERNAL or CALL_SITE node.")
        .def(py::self == py::self)
        .def("__hash__", [](const NodeRef &n) { return std::hash<uint32_t>{}(n.index); })
        .def("__repr__",
             [](const NodeRef &n) { return "CallNode(" + method_repr_id(n.get().id) + ")"; });

    bind_view<CallNodeView>(m, "CallNodeView",
                            "Read-only sequence of call-graph nodes; indexing does not copy "
                            "the graph.");
    bind_view<CallEdgeView>(m, "CallEdgeView",
                            "Read-only sequence of call-graph edges; indexing does not copy "
                            "the graph.")
        .def("where", &CallEdgeView::where, py::kw_only(), py::arg("origin") = py::none(),
             py::arg("kind") = py::none(),
             "The edges of this view matching every given filter, selected in C++ "
             "(e.g. graph.edges.where(origin=EdgeOrigin.DECLARED) for one edge per "
             "call site).");

    py::class_<CallGraph>(m, "CallGraph")
        .def_property_readonly(
            "nodes",
            [](py::object self) { return CallNodeView{self, &self.cast<const CallGraph &>()}; })
        .def_property_readonly(
            "edges",
            [](py::object self) { return CallEdgeView{self, &self.cast<const CallGraph &>()}; })
        .def(
            "find",
            [](py::object self, const MethodId &id) -> py::object {
                const auto &g = self.cast<const CallGraph &>();
                const CallNode *n = g.find(id);
                if (!n)
                    return py::none();
                return py::cast(NodeRef{self, &g, n->index});
            },
            py::arg("id"))
        .def(
            "method_for",
            [](const CallGraph &g, const NodeRef &node) -> py::object {
                // A node from another context's graph is looked up by id.
                if (node.graph == &g)
                    return method_or_none(g.method_for(node.get()));
                const CallNode *own = g.find(node.get().id);
                if (!own)
                    return py::none();
                return method_or_none(g.method_for(*own));
            },
            py::arg("node"))
        .def_property_readonly("empty", &CallGraph::empty);

    // ===== class hierarchy =====

    py::class_<ClassHierarchy>(m, "ClassHierarchy")
        .def(
            "supertypes",
            [](const ClassHierarchy &h, std::string_view d) {
                auto v = h.supertypes(d);
                return std::vector<std::string>(v.begin(), v.end());
            },
            py::arg("descriptor"))
        .def(
            "subclasses",
            [](const ClassHierarchy &h, std::string_view d) {
                auto v = h.subclasses(d);
                return std::vector<std::string>(v.begin(), v.end());
            },
            py::arg("descriptor"))
        .def(
            "implementers",
            [](const ClassHierarchy &h, std::string_view d) {
                auto v = h.implementers(d);
                return std::vector<std::string>(v.begin(), v.end());
            },
            py::arg("descriptor"))
        .def(
            "all_supertypes",
            [](const ClassHierarchy &h, std::string_view d) {
                auto v = h.all_supertypes(d);
                return std::vector<std::string>(v.begin(), v.end());
            },
            py::arg("descriptor"))
        .def(
            "all_descendants",
            [](const ClassHierarchy &h, std::string_view d) {
                auto v = h.all_descendants(d);
                return std::vector<std::string>(v.begin(), v.end());
            },
            py::arg("descriptor"))
        .def("is_subtype_of", &ClassHierarchy::is_subtype_of, py::arg("sub"), py::arg("super"))
        .def("is_loaded", &ClassHierarchy::is_loaded, py::arg("descriptor"))
        .def("is_interface", &ClassHierarchy::is_interface, py::arg("descriptor"))
        .def_property_readonly("empty", &ClassHierarchy::empty);

    // ===== xrefs =====

    py::class_<StringXref>(m, "StringXref")
        .def_readonly("referrer", &StringXref::referrer)
        .def_readonly("code_offset", &StringXref::code_offset);

    py::class_<FieldXref>(m, "FieldXref")
        .def_readonly("referrer", &FieldXref::referrer)
        .def_readonly("code_offset", &FieldXref::code_offset)
        .def_readonly("is_write", &FieldXref::is_write)
        .def_readonly("is_static", &FieldXref::is_static);

    py::class_<TypeXref>(m, "TypeXref")
        .def_readonly("referrer", &TypeXref::referrer)
        .def_readonly("code_offset", &TypeXref::code_offset)
        .def_readonly("kind", &TypeXref::kind);

    py::class_<MethodXref>(m, "MethodXref")
        .def_readonly("referrer", &MethodXref::referrer)
        .def_readonly("code_offset", &MethodXref::code_offset)
        .def_readonly("kind", &MethodXref::kind);

    bind_view<ReferrerView>(m, "ReferrerView",
                            "Read-only sequence of xref referrer methods; indexing does not "
                            "copy the others.");

    py::class_<Xrefs>(m, "Xrefs")
        .def_property_readonly(
            "referrers",
            [](py::object self) { return ReferrerView{self, &self.cast<const Xrefs &>()}; })
        .def(
            "referrer_id",
            [](const Xrefs &x, uint32_t referrer) -> MethodId {
                if (referrer >= x.referrers().size())
                    throw py::index_error("referrer index out of range");
                return x.referrer_id(referrer);
            },
            py::arg("referrer"))
        .def(
            "referrer_method",
            [](const Xrefs &x, uint32_t referrer) -> py::object {
                return method_or_none(x.referrer_method(referrer));
            },
            py::arg("referrer"))
        .def(
            "method_refs",
            [](const Xrefs &x, const MethodId &id) {
                auto v = x.method_refs(id);
                return std::vector<MethodXref>(v.begin(), v.end());
            },
            py::arg("id"))
        .def(
            "method_refs_by_name",
            [](const Xrefs &x, std::string_view name) {
                std::vector<std::pair<MethodId, std::vector<MethodXref>>> out;
                for (const auto &[id, sites] : x.method_refs_by_name(name))
                    out.emplace_back(*id, std::vector<MethodXref>(sites.begin(), sites.end()));
                return out;
            },
            py::arg("name"))
        .def(
            "field_refs",
            [](const Xrefs &x, const FieldId &id) {
                auto v = x.field_refs(id);
                return std::vector<FieldXref>(v.begin(), v.end());
            },
            py::arg("id"))
        .def("field_reads", &Xrefs::field_reads, py::arg("id"))
        .def("field_writes", &Xrefs::field_writes, py::arg("id"))
        .def(
            "string_refs",
            [](const Xrefs &x, std::string_view value) {
                auto v = x.string_refs(value);
                return std::vector<StringXref>(v.begin(), v.end());
            },
            py::arg("value"))
        .def("referenced_strings",
             [](const Xrefs &x) {
                 auto v = x.referenced_strings();
                 return std::vector<std::string>(v.begin(), v.end());
             })
        .def(
            "type_refs",
            [](const Xrefs &x, std::string_view descriptor) {
                auto v = x.type_refs(descriptor);
                return std::vector<TypeXref>(v.begin(), v.end());
            },
            py::arg("descriptor"))
        .def_property_readonly("empty", &Xrefs::empty);

    // ===== context =====

    py::class_<AnalysisContext>(m, "AnalysisContext")
        .def_static(
            "from_dex",
            [](const std::string &path) {
                auto result = without_gil([&] { return AnalysisContext::from_dex(path); });
                if (!result.has_value())
                    dexpp_py::raise(result.error());
                return std::move(result.value());
            },
            py::arg("path"), "Parse a single DEX file from disk.")
        .def_static(
            "from_dex_files",
            [](const std::vector<std::string> &paths) {
                auto result = without_gil([&] { return AnalysisContext::from_dex_files(paths); });
                if (!result.has_value())
                    dexpp_py::raise(result.error());
                return std::move(result.value());
            },
            py::arg("paths"), "Parse multiple DEX files (e.g. multi-dex splits) in one context.")
        .def_static(
            "from_apk",
            [](const std::string &path, unsigned threads) {
                auto result = without_gil(
                    [&] { return AnalysisContext::from_apk(path, {.threads = threads}); });
                if (!result.has_value())
                    dexpp_py::raise(result.error());
                return std::move(result.value());
            },
            py::arg("path"), py::arg("threads") = 0,
            "Open an APK and load every classes*.dex inside it, in multidex order. "
            "threads: 0 = automatic, 1 = the calling thread only.  Used to load "
            "(extra threads only when at least 3 DEX entries are deflated) and "
            "later to build the call graph (one thread per DEX file).")
        .def("classes", &AnalysisContext::classes)
        .def("strings",
             [](const AnalysisContext &ctx) {
                 auto v = without_gil([&] { return ctx.strings(); });
                 return std::vector<std::string>(v.begin(), v.end());
             })
        .def(
            "find_class",
            [](const AnalysisContext &ctx, std::string_view descriptor) -> py::object {
                auto cls = ctx.find_class(descriptor);
                if (!cls.has_value())
                    return py::none();
                return py::cast(std::move(*cls));
            },
            py::arg("descriptor"))
        // Built on first use, without the GIL; later reads return at once and
        // keep it (see without_gil).
        .def_property_readonly(
            "call_graph",
            [](const AnalysisContext &ctx) -> const CallGraph & {
                if (!BuildState::has_call_graph(ctx))
                    without_gil([&] { (void)ctx.call_graph(); });
                return ctx.call_graph();
            },
            py::return_value_policy::reference_internal)
        .def_property_readonly(
            "class_hierarchy",
            [](const AnalysisContext &ctx) -> const ClassHierarchy & {
                if (!BuildState::has_class_hierarchy(ctx))
                    without_gil([&] { (void)ctx.class_hierarchy(); });
                return ctx.class_hierarchy();
            },
            py::return_value_policy::reference_internal)
        .def_property_readonly(
            "xrefs",
            [](const AnalysisContext &ctx) -> const Xrefs & {
                if (!BuildState::has_xrefs(ctx))
                    without_gil([&] { (void)ctx.xrefs(); });
                return ctx.xrefs();
            },
            py::return_value_policy::reference_internal);

    // ===== APK layer =====

    py::class_<IntentFilter>(m, "IntentFilter")
        .def_readonly("actions", &IntentFilter::actions)
        .def_readonly("categories", &IntentFilter::categories)
        .def("has_action", &IntentFilter::has_action, py::arg("name"))
        .def_property_readonly("is_launcher", &IntentFilter::is_launcher);

    py::class_<PathPermission>(m, "PathPermission")
        .def_readonly("path", &PathPermission::path)
        .def_readonly("match", &PathPermission::match)
        .def_readonly("path_unknown", &PathPermission::path_unknown)
        .def_readonly("read_permission", &PathPermission::read_permission)
        .def_readonly("read_permission_unknown", &PathPermission::read_permission_unknown)
        .def_readonly("write_permission", &PathPermission::write_permission)
        .def_readonly("write_permission_unknown", &PathPermission::write_permission_unknown)
        .def("__repr__", [](const PathPermission &p) { return "PathPermission(" + p.path + ")"; });

    py::class_<Component>(m, "Component")
        .def_readonly("kind", &Component::kind)
        .def_readonly("name", &Component::name)
        .def_readonly("name_reference", &Component::name_reference)
        .def_readonly("name_unknown", &Component::name_unknown)
        .def_readonly("target_activity", &Component::target_activity)
        .def_readonly("exported", &Component::exported)
        .def_readonly("exported_reference", &Component::exported_reference)
        .def_readonly("exported_unknown", &Component::exported_unknown)
        .def_readonly("exported_varies", &Component::exported_varies)
        .def_readonly("exported_default", &Component::exported_default)
        .def_readonly("permission", &Component::permission)
        .def_readonly("permission_reference", &Component::permission_reference)
        .def_readonly("permission_unknown", &Component::permission_unknown)
        .def_readonly("permission_inherited", &Component::permission_inherited)
        .def_readonly("read_permission", &Component::read_permission)
        .def_readonly("read_permission_reference", &Component::read_permission_reference)
        .def_readonly("read_permission_unknown", &Component::read_permission_unknown)
        .def_readonly("write_permission", &Component::write_permission)
        .def_readonly("write_permission_reference", &Component::write_permission_reference)
        .def_readonly("write_permission_unknown", &Component::write_permission_unknown)
        .def_readonly("path_permissions", &Component::path_permissions)
        .def_readonly("intent_filters", &Component::intent_filters)
        .def_readonly("guarded_by_signature_permission",
                      &Component::guarded_by_signature_permission)
        .def_property_readonly("is_exported", &Component::is_exported)
        .def_property_readonly("is_reachable", &Component::is_reachable)
        .def("__repr__", [](const Component &c) { return "Component(" + c.name + ")"; });

    py::class_<Manifest>(m, "Manifest")
        .def_property_readonly("package",
                               [](const Manifest &m_) { return std::string(m_.package()); })
        .def_property_readonly("version_code", &Manifest::version_code)
        .def_property_readonly("version_code_reference", &Manifest::version_code_reference)
        .def_property_readonly("version_code_unknown", &Manifest::version_code_unknown)
        .def_property_readonly("version_name",
                               [](const Manifest &m_) -> py::object {
                                   auto v = m_.version_name();
                                   if (!v.has_value())
                                       return py::none();
                                   return py::cast(std::string(*v));
                               })
        .def_property_readonly("version_name_reference", &Manifest::version_name_reference)
        .def_property_readonly("version_name_unknown", &Manifest::version_name_unknown)
        .def_property_readonly("min_sdk", &Manifest::min_sdk)
        .def_property_readonly("min_sdk_reference", &Manifest::min_sdk_reference)
        .def_property_readonly("min_sdk_unknown", &Manifest::min_sdk_unknown)
        .def_property_readonly("target_sdk", &Manifest::target_sdk)
        .def_property_readonly("target_sdk_reference", &Manifest::target_sdk_reference)
        .def_property_readonly("target_sdk_unknown", &Manifest::target_sdk_unknown)
        .def_property_readonly("permissions", &Manifest::permissions)
        .def_property_readonly("declared_permissions", &Manifest::declared_permissions)
        .def("declared_permission_protection_level",
             &Manifest::declared_permission_protection_level, py::arg("name"))
        .def("declared_permission_protection_level_varies",
             &Manifest::declared_permission_protection_level_varies, py::arg("name"))
        .def_property_readonly("components", &Manifest::components)
        .def(
            "components_of",
            [](const Manifest &m_, Component::Kind kind) {
                std::vector<Component> out;
                for (const auto *c : m_.components_of(kind))
                    out.push_back(*c);
                return out;
            },
            py::arg("kind"))
        .def_property_readonly("launcher_activity",
                               [](const Manifest &m_) -> py::object {
                                   auto v = m_.launcher_activity();
                                   if (!v.has_value())
                                       return py::none();
                                   return py::cast(std::string(*v));
                               })
        .def_property_readonly("debuggable", &Manifest::debuggable)
        .def_property_readonly("debuggable_reference", &Manifest::debuggable_reference)
        .def_property_readonly("debuggable_unknown", &Manifest::debuggable_unknown)
        .def_property_readonly("debuggable_varies", &Manifest::debuggable_varies)
        .def_property_readonly("allow_backup", &Manifest::allow_backup)
        .def_property_readonly("allow_backup_reference", &Manifest::allow_backup_reference)
        .def_property_readonly("allow_backup_unknown", &Manifest::allow_backup_unknown)
        .def_property_readonly("allow_backup_varies", &Manifest::allow_backup_varies)
        .def_property_readonly("application_permission",
                               [](const Manifest &m_) -> py::object {
                                   auto v = m_.application_permission();
                                   if (!v)
                                       return py::none();
                                   return py::str(std::string(*v));
                               })
        .def_property_readonly("application_permission_reference",
                               &Manifest::application_permission_reference)
        .def_property_readonly("application_permission_unknown",
                               &Manifest::application_permission_unknown);

    py::class_<ResourceName>(m, "ResourceName")
        .def_readonly("package", &ResourceName::package)
        .def_readonly("type", &ResourceName::type)
        .def_readonly("entry", &ResourceName::entry)
        .def(py::self == py::self)
        .def("__hash__",
             [](const ResourceName &n) {
                 return py::hash(py::make_tuple(n.package, n.type, n.entry));
             })
        .def("__repr__", [](const ResourceName &n) {
            return "ResourceName(" + n.package + ":" + n.type + "/" + n.entry + ")";
        });

    py::class_<ResourceValue>(m, "ResourceValue")
        .def_readonly("configuration", &ResourceValue::configuration)
        .def_readonly("type", &ResourceValue::type)
        .def_readonly("data", &ResourceValue::data)
        .def_readonly("string", &ResourceValue::string)
        .def("as_bool", &ResourceValue::as_bool)
        .def("as_int", &ResourceValue::as_int)
        .def("__repr__", [](const ResourceValue &v) {
            return std::format("ResourceValue({}, type=0x{:02x}, data=0x{:08x})",
                               v.configuration.empty() ? "default" : v.configuration, v.type,
                               v.data);
        });

    py::class_<ResourceTable>(m, "ResourceTable")
        .def(
            "name_of",
            [](const ResourceTable &rt, uint32_t id) -> py::object {
                auto n = rt.name_of(id);
                if (!n.has_value())
                    return py::none();
                return py::cast(std::move(*n));
            },
            py::arg("id"))
        .def(
            "resolve_string",
            [](const ResourceTable &rt, uint32_t id) -> py::object {
                auto s = rt.resolve_string(id);
                if (!s.has_value())
                    return py::none();
                return py::cast(std::string(*s));
            },
            py::arg("id"))
        .def("values", &ResourceTable::values, py::arg("id"))
        .def("resolve_bool", &ResourceTable::resolve_bool, py::arg("id"))
        .def("resolve_int", &ResourceTable::resolve_int, py::arg("id"))
        .def("id_of", &ResourceTable::id_of, py::arg("type"), py::arg("entry"))
        .def_property_readonly("empty", &ResourceTable::empty);

    py::class_<Certificate>(m, "Certificate")
        .def_property_readonly("der",
                               [](const Certificate &c) {
                                   return py::bytes(reinterpret_cast<const char *>(c.der.data()),
                                                    c.der.size());
                               })
        .def_readonly("subject", &Certificate::subject)
        .def_readonly("issuer", &Certificate::issuer)
        .def_readonly("serial_hex", &Certificate::serial_hex)
        .def_readonly("not_before", &Certificate::not_before)
        .def_readonly("not_after", &Certificate::not_after)
        .def_readonly("sha1_hex", &Certificate::sha1_hex)
        .def_readonly("sha256_hex", &Certificate::sha256_hex)
        .def_property_readonly("self_signed", &Certificate::self_signed)
        .def("__repr__", [](const Certificate &c) { return "Certificate(" + c.subject + ")"; });

    py::class_<SigningInfo>(m, "SigningInfo")
        .def_readonly("v1", &SigningInfo::v1)
        .def_readonly("v2", &SigningInfo::v2)
        .def_readonly("v3", &SigningInfo::v3)
        .def_readonly("certificates", &SigningInfo::certificates)
        .def_property_readonly("is_signed", &SigningInfo::is_signed);

    py::class_<Apk>(m, "Apk")
        .def_static(
            "open",
            [](const std::string &path) {
                auto result = without_gil([&] { return Apk::open(path); });
                if (!result.has_value())
                    dexpp_py::raise(result.error());
                return std::move(result.value());
            },
            py::arg("path"), "Open an APK (ZIP) from disk.")
        .def_static(
            "from_bytes",
            [](py::buffer data, const std::string &label) {
                // The Apk keeps its own copy, so the Python object may change
                // or go away afterwards.
                dexpp_py::ContiguousBytes bytes(data);
                auto result = Apk::from_buffer(bytes.bytes(), label);
                if (!result.has_value())
                    dexpp_py::raise(result.error());
                return std::move(result.value());
            },
            py::arg("data"), py::arg("label") = "<apk>",
            "Open an APK (ZIP) from its bytes in memory.  label names the bytes in error messages.")
        .def("entries", &Apk::entries)
        .def(
            "read",
            [](const Apk &apk, std::string_view name) -> py::object {
                auto data = apk.read(name);
                if (!data.has_value())
                    return py::none();
                return py::bytes(reinterpret_cast<const char *>(data->data()), data->size());
            },
            py::arg("name"))
        .def_property_readonly("manifest",
                               [](const Apk &apk) -> py::object {
                                   if (!ApkBuildState::has_manifest(apk))
                                       without_gil([&] { (void)apk.manifest(); });
                                   const Manifest *m_ = apk.manifest();
                                   if (!m_) {
                                       // None for an APK without a manifest;
                                       // an error for one that has a manifest
                                       // that cannot be decoded.
                                       if (std::optional<dex::Error> error = apk.manifest_error())
                                           dexpp_py::raise(*error);
                                       return py::none();
                                   }
                                   return py::cast(m_, py::return_value_policy::reference_internal,
                                                   py::cast(apk));
                               })
        .def(
            "analysis",
            [](const Apk &apk, unsigned threads) {
                auto result = without_gil([&] { return apk.analysis({.threads = threads}); });
                if (!result.has_value())
                    dexpp_py::raise(result.error());
                return std::move(result.value());
            },
            py::arg("threads") = 0,
            "The code of the APK.  threads as for AnalysisContext.from_apk; the result is kept "
            "per threads value.")
        .def_property_readonly("resources",
                               [](const Apk &apk) -> py::object {
                                   decode_resources(apk);
                                   const ResourceTable *rt = apk.resources();
                                   if (!rt) {
                                       // As for the manifest: None only when
                                       // the APK has no resource table.
                                       if (std::optional<dex::Error> error = apk.resources_error())
                                           dexpp_py::raise(*error);
                                       return py::none();
                                   }
                                   return py::cast(rt, py::return_value_policy::reference_internal,
                                                   py::cast(apk));
                               })
        .def(
            "resolve_string",
            [](const Apk &apk, uint32_t ref) -> py::object {
                decode_resources(apk);
                auto s = apk.resolve_string(ref);
                if (!s.has_value()) {
                    // The same rule as Apk.resources, which this goes through.
                    if (std::optional<dex::Error> error = apk.resources_error())
                        dexpp_py::raise(*error);
                    return py::none();
                }
                return py::cast(std::string(*s));
            },
            py::arg("reference_id"))
        .def_property_readonly("signing", &Apk::signing,
                               py::return_value_policy::reference_internal);

    // ===== type aliases =====

    // The stubs name two unions, dexpp.Instruction and dexpp.AnnotationValue.
    // They exist here too, so code that names them outside an annotation
    // (isinstance(x, dexpp.Instruction), a cast, an eagerly evaluated
    // annotation) works at runtime.
    {
        py::object union_of = py::module_::import("typing").attr("Union");
        py::object builtins = py::module_::import("builtins");
        py::list instructions;
        for (const char *name : {"NopInstruction",
                                 "GotoInstruction",
                                 "IfInstruction",
                                 "IfZeroInstruction",
                                 "SwitchInstruction",
                                 "ReturnInstruction",
                                 "ThrowInstruction",
                                 "MoveInstruction",
                                 "ConstInstruction",
                                 "ConstStringInstruction",
                                 "ConstClassInstruction",
                                 "ConstMethodHandleInstruction",
                                 "ConstMethodTypeInstruction",
                                 "TypeInstruction",
                                 "FilledNewArrayInstruction",
                                 "MonitorInstruction",
                                 "FillArrayInstruction",
                                 "CompareInstruction",
                                 "ArrayOpInstruction",
                                 "ArrayLengthInstruction",
                                 "FieldInstruction",
                                 "InvokeInstruction",
                                 "InvokePolymorphicInstruction",
                                 "InvokeCustomInstruction",
                                 "UnaryOpInstruction",
                                 "BinaryOpInstruction",
                                 "BinaryLitInstruction",
                                 "InvalidInstruction"})
            instructions.append(m.attr(name));
        m.attr("Instruction") = union_of[py::tuple(instructions)];

        // A list value holds more values and a nested annotation is an
        // Annotation; at runtime the union names just `list`.
        py::list values;
        values.append(py::none());
        for (const char *name : {"bool", "int", "float", "str"})
            values.append(builtins.attr(name));
        for (const char *name : {"TypeValue", "EnumValue", "FieldValue", "MethodValue",
                                 "MethodTypeValue", "MethodHandleValue"})
            values.append(m.attr(name));
        values.append(builtins.attr("list"));
        values.append(m.attr("Annotation"));
        m.attr("AnnotationValue") = union_of[py::tuple(values)];
    }

    // ===== editable DEX model (dex::model) =====

    register_model(m);
}
