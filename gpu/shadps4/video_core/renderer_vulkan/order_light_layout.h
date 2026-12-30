// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "video_core/renderer_vulkan/order_vertex_model.h"

namespace Vulkan {
struct OrderLightLayout {
    static constexpr uint32_t None = ~0u;
    uint32_t tile = None, indices = None, records = None, matrices = None;
    uint32_t pitch_word = None, channel_word = None;
    uint32_t logical_width = 0, logical_height = 0;
    bool Valid() const {
        return tile != None && indices != None && records != None && matrices != None &&
               pitch_word != None && channel_word != None && logical_width && logical_height &&
               indices != records && indices != matrices && records != matrices;
    }
};

// Recognize the recovered 128-byte tile list / 48-byte spot-light record family
// from the actual translated shader. Ambiguous or unfamiliar layouts stay out.
// Existing OrderVertexModelReader is local GPL-2.0-or-later parser
// infrastructure.
class OrderLightLayoutReader : public OrderVertexModelReader {
  public:
    explicit OrderLightLayoutReader(std::span<const uint32_t> code)
        : OrderVertexModelReader(code, true) {}
    OrderLightLayout Read() const {
        OrderLightLayout result;
        std::set<uint32_t> tiles, lists, records, matrices, pitches, masks;
        std::set<std::pair<uint32_t, uint32_t>> domains;
        for (const auto& [id, instruction] : insts) {
            if (instruction.op == 95 && instruction.args.size() >= 2 &&
                Has(instruction.args[1], ShiftRight, 4)) {
                const auto& image = At(instruction.args[0]);
                if (image.op == OpLoad && !image.args.empty()) {
                    const auto it = bindings.find(image.args[0]);
                    if (it != bindings.end()) {
                        tiles.insert(it->second);
                        const auto& coord = At(Strip(instruction.args[1]));
                        if (coord.op == CompositeConstruct && coord.args.size() == 2) {
                            std::set<uint32_t> x, y;
                            ConvertConstants(coord.args[0], x);
                            ConvertConstants(coord.args[1], y);
                            if (x.size() == 1 && y.size() == 1)
                                domains.emplace(*x.begin(), *y.begin());
                        }
                    }
                }
            }
            const auto load = AsLoad(id);
            const auto bound = bindings.find(load.variable);
            if (bound == bindings.end() || IsFlat(load.variable))
                continue;
            if (Has(load.index, IMul, 128)) {
                lists.insert(bound->second);
                Constants(load.index, pitches);
            }
            if (Has(load.index, IMul, 48))
                records.insert(bound->second);
            if (HasLiteral(load.index, 308))
                matrices.insert(bound->second);
        }
        if (tiles.size() != 1 || lists.size() != 1 || records.size() != 1 || matrices.size() != 1 ||
            pitches.size() != 1)
            return result;
        result.tile = *tiles.begin();
        result.indices = *lists.begin();
        result.records = *records.begin();
        result.matrices = *matrices.begin();
        result.pitch_word = *pitches.begin();
        if (domains.size() == 1) {
            result.logical_width = domains.begin()->first;
            result.logical_height = domains.begin()->second;
        }
        // Per-object channels: (record.flags >>16) & flat_constants[word].
        for (const auto& [id, instruction] : insts) {
            if (instruction.op != 199 || instruction.args.size() != 2)
                continue;
            for (unsigned side = 0; side < 2; ++side) {
                const auto& shift = At(Strip(instruction.args[side]));
                if (shift.op != ShiftRight || shift.args.size() != 2 ||
                    Constant32(shift.args[1]) != 16)
                    continue;
                const auto flags = AsLoad(shift.args[0]);
                const auto binding = bindings.find(flags.variable);
                if (binding == bindings.end() || binding->second != result.records)
                    continue;
                const auto at = AsConstant(instruction.args[1 - side]);
                if (at != None)
                    masks.insert(at);
            }
        }
        if (masks.size() == 1)
            result.channel_word = *masks.begin();
        return result;
    }

  private:
    void ConvertConstants(uint32_t root, std::set<uint32_t>& out) const {
        std::set<uint32_t> seen;
        const auto walk = [&](auto&& self, uint32_t id, unsigned depth) -> void {
            if (depth > 48 || !seen.insert(id).second)
                return;
            const auto& op = At(id);
            if (op.op == 112 && !op.args.empty()) { // OpConvertUToF
                const auto value = Constant32(op.args[0]);
                if (value != None && value >= 128 && value <= 16384)
                    out.insert(value);
            }
            if (op.op == OpLoad || op.op == Constant || op.op == Variable)
                return;
            for (auto child : op.args)
                self(self, child, depth + 1);
        };
        walk(walk, root, 0);
    }
    bool IsFlat(uint32_t variable) const {
        const auto it = names.find(variable);
        return it != names.end() && it->second == "srt_flatbuf";
    }
    bool Has(uint32_t root, uint32_t opcode, uint32_t literal) const {
        std::set<uint32_t> seen;
        const auto walk = [&](auto&& self, uint32_t id, unsigned depth) -> bool {
            if (depth > 48 || !seen.insert(id).second)
                return false;
            const auto& op = At(id);
            if (op.op == opcode && op.args.size() == 2 &&
                (Constant32(op.args[0]) == literal || Constant32(op.args[1]) == literal))
                return true;
            if (op.op == OpLoad || op.op == Constant || op.op == Variable)
                return false;
            for (auto child : op.args)
                if (self(self, child, depth + 1))
                    return true;
            return false;
        };
        return walk(walk, root, 0);
    }
    bool HasLiteral(uint32_t root, uint32_t literal) const {
        std::set<uint32_t> seen;
        const auto walk = [&](auto&& self, uint32_t id, unsigned depth) -> bool {
            if (depth > 48 || !seen.insert(id).second)
                return false;
            if (Constant32(id) == literal)
                return true;
            const auto& op = At(id);
            if (op.op == OpLoad || op.op == Constant || op.op == Variable)
                return false;
            for (auto child : op.args)
                if (self(self, child, depth + 1))
                    return true;
            return false;
        };
        return walk(walk, root, 0);
    }
    void Constants(uint32_t root, std::set<uint32_t>& out) const {
        std::set<uint32_t> seen;
        const auto walk = [&](auto&& self, uint32_t id, unsigned depth) -> void {
            if (depth > 48 || !seen.insert(id).second)
                return;
            const auto at = AsConstant(id);
            if (at != None) {
                out.insert(at);
                return;
            }
            const auto& op = At(id);
            if (op.op == OpLoad || op.op == Constant || op.op == Variable)
                return;
            for (auto child : op.args)
                self(self, child, depth + 1);
        };
        walk(walk, root, 0);
    }
};
} // namespace Vulkan
