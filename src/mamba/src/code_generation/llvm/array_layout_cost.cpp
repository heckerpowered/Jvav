#include "array_layout_cost.h"

#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/TargetTransformInfo.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <numeric>

namespace mamba::codegen {
    namespace {
        struct layout_cost {
            record_layout plan;
            double estimated = 0;
            double dense = 0;
        };

        // Compare relative work, not predicted cycles. Sequential traffic can
        // share a cache line across iterations. A lookup can only share it
        // between fields of the same element.
        class cost_model {
            unsigned count;
            unsigned line_bytes;
            unsigned vector_bytes;
            unsigned load_bytes;
            unsigned record_bytes;
            unsigned lookup_weight;
            llvm::SmallVector<unsigned, 16> sizes;
            llvm::SmallVector<unsigned, 16> offsets;

            double grouped_transfers(record_layout plan, unsigned fields, unsigned unit, bool sequential) const {
                if (!fields) return 0;
                const unsigned stride = plan.width == 1 ? record_bytes : std::popcount(plan.grouped) * plan.width * 4;
                // Account for blocks that straddle transfer boundaries. Only
                // the start offsets in one repeating alignment period matter.
                const unsigned period = unit / std::gcd(stride, unit);
                unsigned transfers = 0;
                unsigned next = 0;
                for (unsigned i = 0; i < period; ++i) {
                    if (!sequential) next = 0;
                    for (unsigned remaining = fields; remaining; remaining &= remaining - 1) {
                        const unsigned field = std::countr_zero(remaining);
                        const unsigned preceding = std::popcount(plan.grouped & ((1u << field) - 1));
                        const unsigned offset = plan.width == 1 ? offsets[field] : preceding * plan.width * 4;
                        const unsigned begin = i * stride + offset;
                        const unsigned end = begin + sizes[field] * (sequential ? plan.width : 1);
                        const unsigned first = std::max(next, begin / unit);
                        next = (end + unit - 1) / unit;
                        if (next > first) transfers += next - first;
                    }
                }
                return double(transfers) / (period * (sequential ? plan.width : 1));
            }

            double access_cost(record_layout plan, const array_access& access) const {
                const unsigned grouped = access.fields & plan.grouped;
                const unsigned columns = access.fields & ~plan.grouped;
                const bool blocked = plan.width > 1 && grouped;
                if (!access.sequential) {
                    const auto separate = std::popcount(columns);
                    const auto lines = separate + grouped_transfers(plan, grouped, line_bytes, false);
                    const auto loads = separate + grouped_transfers(plan, grouped, load_bytes, false);
                    // A blocked lookup needs both the block index and lane.
                    return loads + lines * lookup_weight + (blocked ? 2 : 0);
                }

                double lines = grouped_transfers(plan, grouped, line_bytes, true);
                double operations = 0;
                for (unsigned remaining = access.fields; remaining; remaining &= remaining - 1) {
                    const unsigned field = std::countr_zero(remaining);
                    const bool column = columns & (1u << field);
                    if (column) lines += double(sizes[field]) / line_bytes;
                    const unsigned width = column ? count : plan.width;
                    const unsigned lanes = std::max(1u, vector_bytes / sizes[field]);
                    operations += 1.0 / std::min(width, lanes);
                }
                return lines + operations + (blocked ? 1.0 / plan.width : 0);
            }

        public:
            cost_model(llvm::ArrayType* array, const llvm::DataLayout& layout, const llvm::TargetTransformInfo& target)
                : count(array->getNumElements()), line_bytes(target.getCacheLineSize()),
                  vector_bytes(target.getRegisterBitWidth(llvm::TargetTransformInfo::RGK_FixedWidthVector).getKnownMinValue() / 8) {
                if (!line_bytes) line_bytes = 64;
                if (!vector_bytes) vector_bytes = 1;
                auto* record = llvm::cast<llvm::StructType>(array->getElementType());
                const auto* structure = layout.getStructLayout(record);
                record_bytes = layout.getTypeAllocSize(record).getFixedValue();
                for (unsigned i = 0; i < record->getNumElements(); ++i) {
                    sizes.push_back(layout.getTypeAllocSize(record->getElementType(i)).getFixedValue());
                    offsets.push_back(structure->getElementOffset(i).getFixedValue());
                }
                // Without a vector register estimate, count scalar operations
                // and still allow one scalar load to cover its own field.
                load_bytes = std::max(vector_bytes, std::ranges::max(sizes));
                const auto l1 = target.getCacheSize(llvm::TargetTransformInfo::CacheLevel::L1D);
                lookup_weight = l1 && std::uint64_t(count) * record_bytes > *l1 ? 2 : 1;
            }

            layout_cost estimate(record_layout plan, llvm::ArrayRef<array_access> accesses) const {
                layout_cost cost{plan};
                for (const auto& access : accesses) {
                    const double work = access_cost(plan, access);
                    cost.estimated += work * access.visits;
                    cost.dense += work * access.dense_visits;
                }
                return cost;
            }
        };
    }

    record_layout choose_record_layout(llvm::ArrayType* array, const llvm::DataLayout& layout, const llvm::TargetTransformInfo& target, llvm::ArrayRef<array_access> accesses) {
        const auto* record = llvm::cast<llvm::StructType>(array->getElementType());
        const unsigned count = array->getNumElements();
        const unsigned all = (1u << record->getNumElements()) - 1;
        const cost_model model(array, layout, target);
        llvm::SmallVector<layout_cost, 10> costs;
        costs.push_back(model.estimate({1, all}, accesses));
        costs.push_back(model.estimate({count, 0}, accesses));

        // Keep a single compact group for fields consumed by the same lookup.
        // Other fields can still stream across the full array.
        unsigned together = 0;
        for (const auto& access : accesses)
            if (!access.sequential && std::popcount(access.fields) >= 2) together |= access.fields;
        unsigned eligible = 0;
        for (unsigned i = 0; i < record->getNumElements(); ++i) {
            auto* type = record->getElementType(i);
            if (type->isFloatTy() || type->isIntegerTy(32)) eligible |= 1u << i;
        }
        if (together && !(together & ~eligible)) {
            for (unsigned width : {4u, 8u, 16u, 32u}) {
                if (width >= count || count % width) continue;
                if (eligible == all) costs.push_back(model.estimate({width, all}, accesses));
                if (together != all) costs.push_back(model.estimate({width, together}, accesses));
            }
        }

        // Unknown lookup bounds are not evidence of a short loop. Minimize the
        // worst relative loss under the static and dense estimates. With exact
        // counts both estimates agree. Ties retain the earlier, simpler layout.
        const auto best = std::ranges::min(costs, {}, &layout_cost::estimated).estimated;
        const auto dense = std::ranges::min(costs, {}, &layout_cost::dense).dense;
        if (!best || !dense || !std::isfinite(best) || !std::isfinite(dense)) return costs.front().plan;
        return std::ranges::min(costs, {}, [&](const layout_cost& cost) {
            return std::max(cost.estimated / best, cost.dense / dense);
        }).plan;
    }
}
