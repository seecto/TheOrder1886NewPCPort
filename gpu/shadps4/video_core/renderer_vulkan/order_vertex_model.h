// SPDX-License-Identifier: GPL-2.0-or-later
// How a vertex shader of The Order places its vertices, read from its translated SPIR-V.
//
// Every scene shader of the engine computes
//     clip = view_projection (4x4) * object (4x3) * position
// with both matrices in the shader's constants (the flattened user data, column by column, four
// floats a column) and the position in an interleaved vertex buffer it reads itself. Instanced
// objects first apply a 3x4 matrix from a global array, characters a blend of up to four bones.
// The ray-tracing scene (vk_order_scene.h) builds its meshes and instances from those buffers.
//
// No Vulkan or engine dependency: tests/test_order_vertex_model.cpp runs it on files.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Vulkan {

struct OrderVertexModel {
    enum class Kind : uint8_t { Unknown, Rigid, Instanced, Skinned };
    static constexpr uint32_t None = ~0u;

    Kind kind = Kind::Unknown;
    uint32_t object = None;          ///< flattened user data: object to world, 4 columns of 4
    uint32_t view_projection = None; ///< flattened user data: world to clip, 4 columns of 4
    // Indices into Info::buffers.
    uint32_t positions = None;
    uint32_t matrices = None;  ///< instances: 3x4 by columns; bones: 3x4 by rows
    uint32_t records = None;   ///< instanced: {matrix base, first, matrix stride, -, objects}
    uint32_t remap = None;     ///< instanced: u16 matrix index of every visible instance
    uint32_t record_index = None; ///< instanced: flattened user data, multiplies records[4]
    uint32_t weights[2] = {None, None}; ///< skinned: unorm8x4, the second for heads only
    uint32_t bones[2] = {None, None};   ///< skinned: uint8x4 or uint16x4
    /// Outputs that carry two half floats of a vertex as they are: texture coordinates.
    struct Halves {
        uint32_t location, component, buffer;
    };
    std::vector<Halves> halves;
    const char* problem = "";
};

/// How a pixel shader cuts holes into what it draws: where the alpha of one texture is low.
struct OrderCutOutModel {
    static constexpr uint32_t None = ~0u;
    uint32_t image = None; ///< index into Info::images; None: not a cut-out, or not a plain one
    uint32_t location = None, component = None; ///< the two half floats its coordinates come in
    float scale[2] = {1.0f, 1.0f};
    uint32_t scale_constant[2] = {None, None}; ///< flattened user data, multiplies `scale`
    bool linear = false; ///< tests the alpha raised to 2.2
    const char* problem = "";
};

class OrderVertexModelReader {
public:
    explicit OrderVertexModelReader(std::span<const uint32_t> spirv, bool pixel = false)
        : words{spirv} {
        Parse(pixel);
    }

    OrderVertexModel Read() {
        OrderVertexModel m;
        ReadHalves(m);
        const uint32_t x = PositionX();
        if (!x) {
            return Fail(m, "no position output");
        }
        std::vector<Product> products;
        std::set<uint32_t> seen;
        Collect(x, products, seen);
        // The products whose other factor is itself a sum of products belong to the outer matrix.
        uint32_t inner = None, outer = None, source = 0;
        for (const Product& p : products) {
            if (IsTransformed(p.other)) {
                outer = std::min(outer, p.constant);
            } else if (p.constant < inner) {
                inner = p.constant;
                source = p.other;
            }
        }
        if (inner == None || outer == None) {
            return Fail(m, "not two matrices");
        }
        for (const Product& p : products) {
            const bool in_outer = IsTransformed(p.other);
            const uint32_t at = p.constant - (in_outer ? outer : inner);
            if (at >= 12 || (in_outer ? at % 4 != 0 : at % 4 == 3)) {
                return Fail(m, "constants not laid out as matrices");
            }
        }
        m.object = inner;
        m.view_projection = outer;
        const Load direct = AsLoad(source);
        if (direct.variable) {
            if (!DependsOnVertex(direct.index)) {
                return Fail(m, "position not indexed by the vertex");
            }
            m.positions = Binding(direct.variable);
            m.kind = OrderVertexModel::Kind::Rigid;
            return m;
        }
        return ReadIndirect(m, source);
    }

protected:
    static constexpr uint32_t None = OrderVertexModel::None;
    enum Op : uint32_t {
        Name = 5, ExtInst = 12, Constant = 43, Variable = 59, OpLoad = 61, OpStore = 62,
        AccessChain = 65, Decorate = 71, VectorShuffle = 79, CompositeConstruct = 80,
        CompositeExtract = 81, UConvert = 113, Bitcast = 124, IAdd = 128, FAdd = 129, ISub = 130,
        IMul = 132, FMul = 133, ShiftRight = 194, BitFieldUExtract = 203, Phi = 245,
        Broadcast = 337, BroadcastFirst = 338,
        SampledImage = 86, ImageSample = 87, FConvert = 115, Label = 248,
        BranchConditional = 250, Kill = 252, Demote = 5380,
    };
    struct Inst {
        uint32_t op = 0;
        std::vector<uint32_t> args; ///< without the result type and id
    };
    struct Product {
        uint32_t constant, other;
    };
    struct Load {
        uint32_t variable = 0, index = 0;
    };

    std::span<const uint32_t> words;
    std::unordered_map<uint32_t, Inst> insts;
    std::unordered_map<uint32_t, std::string> names;
    std::unordered_map<uint32_t, uint32_t> bindings, built_ins, locations;
    std::set<uint32_t> cuts; ///< pixel shaders: conditions of a discard, and sample masks
    std::vector<std::pair<uint32_t, uint32_t>> stores;

    static OrderVertexModel Fail(OrderVertexModel& m, const char* why) {
        m.problem = why;
        return m;
    }

    void Parse(bool pixel) {
        uint32_t block = 0;
        std::unordered_map<uint32_t, uint32_t> conditions; // by the block they lead to
        for (size_t i = 5; i < words.size();) {
            const uint32_t op = words[i] & 0xFFFF, count = words[i] >> 16;
            if (count == 0 || i + count > words.size()) {
                return;
            }
            const auto a = words.subspan(i + 1, count - 1);
            i += count;
            switch (op) {
            case Name:
                names[a[0]] = std::string{reinterpret_cast<const char*>(&a[1])};
                break;
            case Decorate:
                if (a.size() > 2 && a[1] == 33) {
                    bindings[a[0]] = a[2];
                } else if (a.size() > 2 && a[1] == 11) {
                    built_ins[a[0]] = a[2];
                } else if (a.size() > 2 && a[1] == 30) {
                    locations[a[0]] = a[2];
                }
                break;
            case OpStore:
                stores.emplace_back(a[0], a[1]);
                break;
            case ExtInst: case Constant: case Variable: case OpLoad: case AccessChain:
            case VectorShuffle: case CompositeConstruct: case CompositeExtract: case UConvert:
            case Bitcast: case IAdd: case FAdd: case ISub: case IMul: case FMul: case ShiftRight:
            case BitFieldUExtract: case Phi: case Broadcast: case BroadcastFirst:
                insts[a[1]] = {op, {a.begin() + 2, a.end()}};
                break;
            case Label:
                block = a[0];
                break;
            case BranchConditional:
                conditions[a[1]] = a[0];
                break;
            case Kill: case Demote:
                if (const auto it = conditions.find(block); it != conditions.end()) {
                    cuts.insert(it->second);
                }
                break;
            default:
                // Everything a pixel shader computes with: images, conversions, arithmetic.
                if (pixel && op > CompositeExtract && op < 206 && a.size() > 2) {
                    insts[a[1]] = {op, {a.begin() + 2, a.end()}};
                }
                break;
            }
        }
    }

    /// A value that is just two half floats of a vertex buffer.
    void ReadHalves(OrderVertexModel& m) const {
        for (const auto& [pointer, object] : stores) {
            const Inst& chain = At(pointer);
            const auto location = chain.op == AccessChain ? locations.find(chain.args[0])
                                                          : locations.end();
            if (location == locations.end()) {
                continue;
            }
            uint32_t value = Strip(object);
            if (const Inst& pack = At(value); pack.op == ExtInst && pack.args[1] == 58) {
                const Inst& pair = At(pack.args[2]);
                if (pair.op != CompositeConstruct || pair.args.size() != 2) {
                    continue;
                }
                const Inst &x = At(Strip(pair.args[0])), &y = At(Strip(pair.args[1]));
                if (x.op != CompositeExtract || y.op != CompositeExtract ||
                    x.args[0] != y.args[0] || x.args[1] != 0 || y.args[1] != 1) {
                    continue;
                }
                const Inst& unpack = At(x.args[0]);
                if (unpack.op != ExtInst || unpack.args[1] != 62) {
                    continue;
                }
                value = unpack.args[2];
            }
            const Load load = AsLoad(value);
            if (load.variable && bindings.contains(load.variable) && IsPositionIndex(load.index)) {
                m.halves.push_back({location->second, Constant32(chain.args.back()),
                                    Binding(load.variable)});
            }
        }
    }

    const Inst& At(uint32_t id) const {
        static const Inst none;
        const auto it = insts.find(id);
        return it == insts.end() ? none : it->second;
    }

    uint32_t Constant32(uint32_t id, uint32_t otherwise = None) const {
        const Inst& i = At(id);
        return i.op == Constant ? i.args[0] : otherwise;
    }

    uint32_t Binding(uint32_t variable) const {
        // The buffers of a stage take consecutive bindings, in the order of Info::buffers.
        uint32_t first = None;
        for (const auto& [id, binding] : bindings) {
            first = std::min(first, binding);
        }
        const auto it = bindings.find(variable);
        return it == bindings.end() ? None : it->second - first;
    }

    uint32_t PositionX() const {
        uint32_t value = 0;
        for (const auto& [pointer, object] : stores) {
            const auto is_position = [&](uint32_t id) {
                const auto it = built_ins.find(id);
                return it != built_ins.end() && it->second == 0;
            };
            const Inst& chain = At(pointer);
            if (is_position(pointer)) {
                const Inst& whole = At(object);
                value = whole.op == CompositeConstruct && whole.args.size() == 4 ? whole.args[0] : 0;
            } else if (chain.op == AccessChain && is_position(chain.args[0]) &&
                       Constant32(chain.args.back()) == 0) {
                value = object;
            }
        }
        return value;
    }

    /// The value behind casts, subgroup broadcasts and vector packing.
    uint32_t Strip(uint32_t id) const {
        for (int guard = 0; guard < 64; ++guard) {
            const Inst& i = At(id);
            if (i.op == Bitcast || i.op == UConvert) {
                id = i.args[0];
            } else if (i.op == Broadcast || i.op == BroadcastFirst) {
                id = i.args[1];
            } else if (i.op == Phi) {
                // Values leaving the per-instance loop or a bone-weight test: the computed one
                // comes first, as does the original of one that the loop only carries.
                id = i.args[0];
            } else if (i.op == CompositeExtract && i.args.size() == 2) {
                const uint32_t component = i.args[1];
                const Inst& whole = At(i.args[0]);
                if (whole.op == CompositeConstruct && component < whole.args.size()) {
                    id = whole.args[component];
                } else if (whole.op == VectorShuffle && 2 + component < whole.args.size()) {
                    // All shuffles here take two four-component vectors.
                    const uint32_t pick = whole.args[2 + component];
                    const Inst& from = At(whole.args[pick < 4 ? 0 : 1]);
                    if (from.op != CompositeConstruct || pick % 4 >= from.args.size()) {
                        return id;
                    }
                    id = from.args[pick % 4];
                } else {
                    return id;
                }
            } else {
                return id;
            }
        }
        return id;
    }

    Load AsLoad(uint32_t id) const {
        const Inst& load = At(Strip(id));
        if (load.op != OpLoad) {
            return {};
        }
        const Inst& chain = At(load.args[0]);
        if (chain.op != AccessChain || chain.args.size() != 3) {
            return {};
        }
        if (const auto it = names.find(chain.args[0]);
            it != names.end() && it->second == "push_data") {
            return {};
        }
        return {chain.args[0], chain.args[2]};
    }

    /// Index into the flattened user data, if `id` reads it.
    uint32_t AsConstant(uint32_t id) const {
        const Load load = AsLoad(id);
        const auto it = names.find(load.variable);
        return it != names.end() && it->second == "srt_flatbuf" ? Constant32(load.index) : None;
    }

    void Collect(uint32_t id, std::vector<Product>& out, std::set<uint32_t>& seen) const {
        id = Strip(id);
        if (!seen.insert(id).second) {
            return;
        }
        const Inst& i = At(id);
        if (i.op == FAdd) {
            Collect(i.args[0], out, seen);
            Collect(i.args[1], out, seen);
        } else if (i.op == FMul) {
            for (int side = 0; side < 2; ++side) {
                if (const uint32_t constant = AsConstant(i.args[side]); constant != None) {
                    out.push_back({constant, Strip(i.args[1 - side])});
                    Collect(i.args[1 - side], out, seen);
                    return;
                }
            }
        }
    }

    bool IsTransformed(uint32_t id) const {
        std::vector<Product> products;
        std::set<uint32_t> seen;
        Collect(id, products, seen);
        return !products.empty();
    }

    template <typename F>
    void Walk(uint32_t id, std::set<uint32_t>& seen, F&& visit) const {
        if (!seen.insert(id).second) {
            return;
        }
        const Inst& i = At(id);
        if (i.op == 0 || !visit(id, i)) {
            return;
        }
        for (size_t a = i.op == ExtInst ? 2 : 0; a < i.args.size(); ++a) {
            if ((i.op == CompositeExtract || i.op == VectorShuffle) &&
                a >= (i.op == VectorShuffle ? 2u : 1u)) {
                break; // literals
            }
            Walk(i.args[a], seen, visit);
        }
    }

    bool DependsOn(uint32_t id, uint32_t built_in) const {
        bool found = false;
        std::set<uint32_t> seen;
        Walk(id, seen, [&](uint32_t at, const Inst&) {
            const auto it = built_ins.find(at);
            found |= it != built_ins.end() && it->second == built_in;
            return !found;
        });
        return found;
    }

    bool DependsOnVertex(uint32_t id) const {
        return DependsOn(id, 42);
    }

    /// A load, or the one of a vertex position that facial shapes are added to.
    Load AsPosition(uint32_t id) const {
        const Load load = AsLoad(id);
        const Inst& sum = At(Strip(id));
        if (load.variable || sum.op != FAdd) {
            return load;
        }
        for (const uint32_t term : sum.args) {
            if (const Load base = AsLoad(term); base.variable && IsPositionIndex(base.index)) {
                return base;
            }
        }
        return {};
    }

    /// The position went through an instance or bone matrix.
    OrderVertexModel ReadIndirect(OrderVertexModel& m, uint32_t source) const {
        std::set<uint32_t> positions, matrices, matrix_indices, weights, bones;
        std::set<uint32_t> seen;
        Walk(source, seen, [&](uint32_t, const Inst& i) {
            if (i.op == ExtInst && i.args[1] == 64) { // UnpackUnorm4x8
                if (const uint32_t variable = AsLoad(i.args[2]).variable) {
                    weights.insert(Binding(variable));
                }
                return false;
            }
            if (i.op == FMul) {
                const Load a = AsPosition(i.args[0]), b = AsPosition(i.args[1]);
                if (a.variable && b.variable) {
                    const bool a_position = IsPositionIndex(a.index);
                    const bool b_position = IsPositionIndex(b.index);
                    if (a_position != b_position) {
                        positions.insert((a_position ? a : b).variable);
                        matrices.insert((a_position ? b : a).variable);
                        matrix_indices.insert((a_position ? b : a).index);
                    }
                    return false;
                }
            }
            return i.op != OpLoad;
        });
        if (positions.size() != 1 || matrices.size() != 1) {
            return Fail(m, positions.empty() ? "position source not recognised"
                                             : "several position sources");
        }
        m.positions = Binding(*positions.begin());
        m.matrices = Binding(*matrices.begin());
        // Buffers the matrix index comes from.
        uint32_t records = 0, remap = 0;
        seen.clear();
        const auto source_of = [&](uint32_t id, const Inst& i) {
            if (i.op != OpLoad) {
                return true;
            }
            const Load load = AsLoad(id);
            if (!load.variable) {
                return false;
            }
            if (DependsOnVertex(load.index)) {
                bones.insert(Binding(load.variable));
            } else if (DependsOn(load.index, 43)) {
                remap = load.variable;
                std::set<uint32_t> inside;
                Walk(load.index, inside, [&](uint32_t at, const Inst& j) {
                    if (j.op == IMul) {
                        for (const uint32_t factor : j.args) {
                            if (const uint32_t c = AsConstant(factor); c != None) {
                                m.record_index = c;
                            }
                        }
                    }
                    if (j.op == OpLoad) {
                        const Load record = AsLoad(at);
                        if (record.variable && AsConstant(at) == None) {
                            records = record.variable;
                        }
                        return false;
                    }
                    return true;
                });
            }
            return false;
        };
        for (const uint32_t index : matrix_indices) {
            Walk(index, seen, source_of);
        }
        if (!weights.empty() && weights.size() == bones.size() && weights.size() <= 2) {
            // The vertex buffers are bound in the order of the attributes: set by set.
            std::ranges::copy(weights, m.weights);
            std::ranges::copy(bones, m.bones);
            m.kind = OrderVertexModel::Kind::Skinned;
        } else if (remap && records) {
            m.records = Binding(records);
            m.remap = Binding(remap);
            m.kind = OrderVertexModel::Kind::Instanced;
        } else {
            return Fail(m, "matrix index not recognised");
        }
        return m;
    }

    /// A vertex attribute: indexed by the vertex alone, not by something read with it.
    bool IsPositionIndex(uint32_t index) const {
        bool vertex = false, data = false;
        std::set<uint32_t> seen;
        Walk(index, seen, [&](uint32_t id, const Inst& i) {
            const auto it = built_ins.find(id);
            vertex |= it != built_ins.end() && it->second == 42;
            data |= i.op == OpLoad && AsLoad(id).variable != 0;
            return true;
        });
        return vertex && !data;
    }
};

class OrderCutOutReader : OrderVertexModelReader {
public:
    explicit OrderCutOutReader(std::span<const uint32_t> spirv)
        : OrderVertexModelReader{spirv, true} {}

    OrderCutOutModel Read() {
        OrderCutOutModel m;
        for (const auto& [pointer, object] : stores) {
            const Inst& chain = At(pointer);
            const auto it = built_ins.find(chain.op == AccessChain ? chain.args[0] : pointer);
            if (it != built_ins.end() && it->second == 20) { // SampleMask
                cuts.insert(object);
            }
        }
        std::set<uint32_t> alphas, others, seen;
        for (const uint32_t cut : cuts) {
            Walk(cut, seen, [&](uint32_t id, const Inst& i) {
                if (i.op == CompositeExtract && At(i.args[0]).op == ImageSample) {
                    (i.args[1] == 3 ? alphas : others).insert(i.args[0]);
                    return false;
                }
                m.linear |= i.op == ExtInst && i.args[1] == 30; // Log2
                if (i.op == ImageSample) {
                    others.insert(id);
                }
                return i.op != OpLoad;
            });
        }
        // Several layers of leaves are blended by a mask and the vertices: one of them has about
        // the same holes. A single alpha under a mask is cloth with a solid layer on top.
        if (alphas.empty() || (alphas.size() == 1 && !others.empty())) {
            m.problem = cuts.empty() ? "solid" : "not the alpha of a texture";
            return m;
        }
        const Inst& sample = At(*alphas.begin());
        const uint32_t loaded = At(sample.args[0]).args[0];
        const auto name = names.find(At(loaded).op == OpLoad ? At(loaded).args[0] : 0);
        const size_t digits = name == names.end() ? std::string::npos : name->second.rfind("img");
        const Inst& uv = At(sample.args[1]);
        if (digits == std::string::npos || uv.op != CompositeConstruct || uv.args.size() != 2) {
            m.problem = "image or coordinates not recognised";
            return m;
        }
        for (uint32_t axis = 0; axis < 2; ++axis) {
            if (!ReadAxis(m, axis, uv.args[axis])) {
                m.problem = "coordinates not recognised";
                return m;
            }
        }
        m.image = std::strtoul(name->second.c_str() + digits + 3, nullptr, 10);
        return m;
    }

private:
    /// Two interpolated half floats, times a tiling factor: one of them.
    bool ReadAxis(OrderCutOutModel& m, uint32_t axis, uint32_t id) const {
        for (int guard = 0; guard < 4; ++guard) {
            id = Strip(id);
            const Inst& i = At(id);
            if (i.op != FMul) {
                break;
            }
            uint32_t rest = 0;
            for (int side = 0; side < 2 && !rest; ++side) {
                if (const Inst& factor = At(i.args[side]); factor.op == Constant) {
                    float value;
                    std::memcpy(&value, &factor.args[0], sizeof(value));
                    m.scale[axis] *= value;
                    rest = i.args[1 - side];
                } else if (const uint32_t at = AsConstant(i.args[side]);
                           at != None && m.scale_constant[axis] == None) {
                    m.scale_constant[axis] = at;
                    rest = i.args[1 - side];
                }
            }
            if (!rest) {
                break;
            }
            id = rest;
        }
        bool plain = true, halves = false, upper = false;
        std::set<uint32_t> seen;
        Walk(id, seen, [&](uint32_t at, const Inst& i) {
            halves |= i.op == FConvert || (i.op == ExtInst && i.args[1] == 62);
            upper |= i.op == ShiftRight;
            plain &= i.op != ImageSample;
            if (i.op != OpLoad) {
                return true;
            }
            const Inst& chain = At(i.args[0]);
            if (chain.op != AccessChain) {
                plain &= built_ins.contains(i.args[0]); // the barycentric coordinates
                return false;
            }
            const auto location = locations.find(chain.args[0]);
            const uint32_t component = Constant32(chain.args.back());
            if (location == locations.end()) {
                plain &= built_ins.contains(chain.args[0]);
            } else if (m.location == None) {
                m.location = location->second;
                m.component = component;
            } else {
                plain &= m.location == location->second && m.component == component;
            }
            return false;
        });
        return plain && halves && upper == (axis == 1) && m.location != None;
    }
};

[[nodiscard]] inline OrderVertexModel ReadOrderVertexModel(std::span<const uint32_t> spirv) {
    return OrderVertexModelReader{spirv}.Read();
}

} // namespace Vulkan
