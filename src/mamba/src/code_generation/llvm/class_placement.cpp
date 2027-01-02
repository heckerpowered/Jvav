#include <native_abi.h>
#include "class_storage.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>

namespace mamba::codegen {
    namespace {
        // Only physical slot order can depend on these estimates. They never
        // authorize retain elision, a different field offset or a non-atomic count.
        struct access_pattern {
            std::uint64_t step = 0;
            bool indirect = false;

            explicit operator bool() const { return step || indirect; }
            bool operator==(const access_pattern&) const = default;
        };

        struct frame {
            llvm::Function& function;
            llvm::CallBase* call = nullptr;
            const frame* caller = nullptr;
        };

        // A local record can be initialized as a whole and subsequently
        // read through field addresses. Refuse partial writes and escapes.
        llvm::Value* stored_value(llvm::AllocaInst& slot) {
            llvm::StoreInst* source = nullptr;
            for (auto* user : slot.users()) {
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user)) {
                    if (source || !store->isSimple() || store->getPointerOperand() != &slot) return nullptr;
                    source = store;
                } else if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
                    if (!gep->hasAllConstantIndices()) return nullptr;
                    for (auto* read : gep->users())
                        if (!llvm::isa<llvm::LoadInst>(read)) return nullptr;
                } else if (!llvm::isa<llvm::LoadInst>(user)) return nullptr;
            }
            return source ? source->getValueOperand() : nullptr;
        }

        // Walk backwards through the actual subscript, including user-defined
        // functions returning a reference. Keep formal substitutions local to
        // one caller so a constant call cannot inherit another call's stride.
        access_pattern trace(llvm::Value* value, const frame& scope, unsigned& budget) {
            if (!budget) return {};
            --budget;
            if (auto* arg = llvm::dyn_cast<llvm::Argument>(value)) {
                if (arg->getParent() != &scope.function) return {};
                if (!scope.call) return {arg->getType()->isIntegerTy() ? 1u : 0u};
                return trace(scope.call->getArgOperand(arg->getArgNo()), *scope.caller, budget);
            }
            if (auto* cast = llvm::dyn_cast<llvm::CastInst>(value))
                return trace(cast->getOperand(0), scope, budget);
            if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(value)) {
                auto* aggregate = extract->getAggregateOperand();
                if (auto* read = llvm::dyn_cast<llvm::LoadInst>(aggregate)) {
                    if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(read->getPointerOperand())) {
                        aggregate = stored_value(*slot);
                        if (!aggregate) return {};
                    }
                }
                while (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(aggregate)) {
                    if (insert->getIndices() == extract->getIndices())
                        return trace(insert->getInsertedValueOperand(), scope, budget);
                    aggregate = insert->getAggregateOperand();
                }
                return trace(aggregate, scope, budget);
            }
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value)) {
                if (!load->isSimple()) return {};
                auto* pointer = load->getPointerOperand();
                auto* source = pointer;
                if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(pointer); gep && gep->hasAllConstantIndices())
                    source = gep->getPointerOperand();
                if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(source)) {
                    if (auto* stored = stored_value(*slot)) return trace(stored, scope, budget);
                    return {};
                }
                // A data-dependent address does not preserve an affine stride.
                if (trace(pointer, scope, budget)) return {0, true};
                return {};
            }
            if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(value)) {
                for (auto& index : gep->indices())
                    if (auto pattern = trace(index, scope, budget)) return pattern;
                return trace(gep->getPointerOperand(), scope, budget);
            }
            if (auto* op = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
                auto lhs = trace(op->getOperand(0), scope, budget);
                auto rhs = trace(op->getOperand(1), scope, budget);
                if (!lhs && !rhs) return {};
                if (lhs.indirect || rhs.indirect) return {0, true};
                switch (op->getOpcode()) {
                case llvm::Instruction::Add: return {lhs.step + rhs.step};
                case llvm::Instruction::Sub: return {lhs.step - rhs.step};
                case llvm::Instruction::Mul:
                case llvm::Instruction::Shl: {
                    auto* constant = llvm::dyn_cast<llvm::ConstantInt>(op->getOperand(lhs ? 1 : 0));
                    if (!constant) return {0, true};
                    auto factor = constant->getValue().getLimitedValue();
                    if (op->getOpcode() == llvm::Instruction::Shl) {
                        if (!lhs || factor >= 64) return {};
                        factor = std::uint64_t{1} << factor;
                    }
                    return {(lhs ? lhs.step : rhs.step) * factor};
                }
                default: return {0, true};
                }
            }
            if (auto* call = llvm::dyn_cast<llvm::CallBase>(value)) {
                auto* callee = call->getCalledFunction();
                if (!callee || callee->isDeclaration() || callee->isInterposable() || callee->arg_size() > call->arg_size()) return {};
                std::optional<access_pattern> result;
                for (auto& block : *callee) {
                    auto* ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
                    if (!ret || !ret->getReturnValue()) continue;
                    auto pattern = trace(ret->getReturnValue(), {*callee, call, &scope}, budget);
                    if (result && *result != pattern) return {};
                    result = pattern;
                }
                return result.value_or(access_pattern{});
            }
            return {};
        }

        // Mirror the complete-tile permutations in the native page allocator.
        // A side byte covers sixteen payload bytes, so use wider lane spacing.
        unsigned position(unsigned layout, unsigned i, bool side) {
            switch (layout) {
            case 1: return i ^ ((i & 31) << 5);
            case 2: return (i & ~1023u) | (side ? ((i & 7) << 7) | ((i >> 3) & 127) : ((i & 31) << 5) | ((i >> 5) & 31));
            case 3: return (i & ~1023u) | ((i + (i << 5)) & 992) | (i & 31);
            case 4: return i ^ ((i & 127) << 5);
            default: return i;
            }
        }

        struct usage {
            llvm::SmallVector<access_pattern, 4> patterns;

            unsigned choose(unsigned bytes, bool side, unsigned line) const {
                if (patterns.empty()) return 0;
                const unsigned stride = side ? bytes - 8 : llvm::alignTo(bytes, 8u);
                if (!side && stride >= line) return 0;
                std::array<unsigned, 5> scores{};
                bool scatter = false;
                for (auto pattern : patterns) {
                    if (pattern.indirect) {
                        scatter = true;
                        continue;
                    }
                    // Estimate a small group of adjacent writers at different
                    // starting slots. These are cost samples, never bounds on
                    // the real writer count or assumptions about execution.
                    const auto step = std::min(pattern.step, std::uint64_t{0} - pattern.step);
                    if (!step || step > 4095) continue;
                    for (unsigned plan = 0; plan < scores.size(); ++plan) {
                        for (unsigned origin : {0u, 1u, 7u, 31u}) {
                            std::array<unsigned, 8> lines;
                            for (unsigned t = 0; t < lines.size(); ++t) {
                                const auto offset = position(plan, origin + t * step, side) * stride;
                                lines[t] = (64 + (side ? (64 + offset) / 16 : offset)) / line;
                                for (unsigned u = 0; u < t; ++u)
                                    scores[plan] += lines[t] == lines[u];
                            }
                        }
                    }
                }
                // Indirect access to side bytes cannot be widened without
                // changing the shared handle ABI. Spread their first lanes.
                if (scatter) return side ? 2 : (line == 128 ? 5 : 6);
                // For side bytes, prefer the transpose on a tie. It separates
                // adjacent lanes even on pages with byte-sized counters.
                if (side && scores[2] == 0 && scores[0]) return 2;
                auto best = std::min_element(scores.begin(), scores.end());
                return *best < scores[0] ? static_cast<unsigned>(best - scores.begin()) : 0;
            }
        };

        class placement_analysis {
            llvm::DenseMap<llvm::MDNode*, usage> families;
            llvm::SmallPtrSet<llvm::Function*, 16> active;
            llvm::Function* retain;
            unsigned contexts = 0;
            llvm::DenseMap<llvm::Function*, llvm::SmallVector<std::pair<llvm::CallBase*, bool>, 8>> calls;

            // A helper can be reached from many paths. Compute loop membership
            // once per definition, then specialize only the substitutions.
            void collect(llvm::Function& fn) {
                auto& sites = calls[&fn];
                llvm::DominatorTree dom(fn);
                llvm::LoopInfo loops(dom);
                for (auto& inst : llvm::instructions(fn)) {
                    auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
                    auto* target = call ? call->getCalledFunction() : nullptr;
                    if (!target || target->arg_size() > call->arg_size()) continue;
                    if (target == retain || (!target->isDeclaration() && !target->isInterposable()))
                        sites.emplace_back(call, loops.getLoopFor(inst.getParent()) != nullptr);
                }
            }

            void visit(const frame& scope, bool repeated) {
                auto& fn = scope.function;
                if (fn.isDeclaration() || fn.hasFnAttribute(llvm::Attribute::OptimizeNone) ||
                    contexts >= 1024 || active.size() >= 16 || !active.insert(&fn).second) return;
                ++contexts;
                if (!calls.contains(&fn)) collect(fn);
                // Copy before recursion, which can rehash the map.
                auto sites = calls.find(&fn)->second;
                for (auto [call, in_loop] : sites) {
                    auto* callee = call->getCalledFunction();
                    bool hot = repeated || in_loop;
                    if (callee != retain) {
                        visit({*callee, call, &scope}, hot);
                        continue;
                    }
                    if (!hot || call->arg_size() != 1) continue;
                    auto* load = llvm::dyn_cast<llvm::LoadInst>(call->getArgOperand(0));
                    auto* family = load ? load->getMetadata("jvav.class_family") : nullptr;
                    if (!family || !load->isSimple()) continue;
                    unsigned budget = 128;
                    auto pattern = trace(load->getPointerOperand(), scope, budget);
                    if (!pattern || !budget) continue;
                    auto& patterns = families[family].patterns;
                    if (!llvm::is_contained(patterns, pattern)) patterns.push_back(pattern);
                }
                active.erase(&fn);
            }

        public:
            explicit placement_analysis(llvm::Module& module) : retain(module.getFunction(native_abi::retain)) {
                if (!retain || !retain->isDeclaration()) return;
                for (auto& fn : module) {
                    if (fn.isDeclaration()) continue;
                    if (fn.getMetadata("jvav.export")) visit({fn}, false);
                    for (auto& inst : llvm::instructions(fn)) {
                        auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
                        auto* target = call ? call->getCalledFunction() : nullptr;
                        if (!target || !target->isDeclaration() || target->isIntrinsic()) continue;
                        for (auto& arg : call->args()) {
                            if (auto* worker = llvm::dyn_cast<llvm::Function>(arg->stripPointerCasts()))
                                visit({*worker}, false);
                        }
                    }
                }
            }

            void apply(llvm::CallInst& call, unsigned line) const {
                auto* family = call.getMetadata("jvav.class_family");
                if (!family || call.getFunction()->hasFnAttribute(llvm::Attribute::OptimizeNone)) return;
                auto it = families.find(family);
                if (it == families.end()) return;
                auto bytes = llvm::cast<llvm::ConstantInt>(call.getArgOperand(0))->getZExtValue();
                bool side = llvm::cast<llvm::ConstantInt>(call.getArgOperand(2))->isOne();
                unsigned plan = it->second.choose(bytes, side, line);
                if (!plan) return;
                llvm::IRBuilder<> builder(&call);
                llvm::SmallVector<llvm::Value*, 7> args(call.args());
                args.push_back(builder.getInt64(plan));
                auto* type = llvm::FunctionType::get(call.getType(), llvm::SmallVector<llvm::Type*, 7>(7, builder.getInt64Ty()), false);
                auto placed = call.getModule()->getOrInsertFunction(native_abi::new_placed_class, type);
                auto* allocation = builder.CreateCall(placed, args);
                allocation->setMetadata("jvav.pooled_class", call.getMetadata("jvav.pooled_class"));
                call.replaceAllUsesWith(allocation);
                call.eraseFromParent();
            }
        };
    }

    void infer_class_placement(llvm::Module& module) {
        auto* pooled = module.getFunction(native_abi::new_pooled_class);
        if (!pooled || !pooled->isDeclaration() || pooled->use_empty()) return;
        const llvm::Triple target(module.getTargetTriple());
        const unsigned line = target.isMacOSX() && target.isAArch64() ? 128 : 64;
        placement_analysis analysis(module);
        for (auto* user : llvm::make_early_inc_range(pooled->users())) {
            auto* call = llvm::dyn_cast<llvm::CallInst>(user);
            if (call && call->getCalledFunction() == pooled && call->getMetadata("jvav.pooled_class"))
                analysis.apply(*call, line);
        }
    }
}
