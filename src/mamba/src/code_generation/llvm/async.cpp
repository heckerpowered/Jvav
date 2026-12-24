#include "async.h"

#include <code_generation/llvm/debug_info.h>
#include <code_generation/source_error.h>
#include <messages.h>

#include <algorithm>
#include <llvm/IR/InstIterator.h>
#include <llvm/Support/MathExtras.h>
#include <llvm/Transforms/Utils/Local.h>

namespace mamba::codegen {
    namespace {
        // The expression emitter splits the block at each suspension. Demote
        // inter-block values before adding new edges from the resume switch,
        // while all definitions still dominate their uses.
        void spill_values(llvm::Function& body) {
            llvm::SmallVector<llvm::PHINode*> phis;
            for (auto& op : llvm::instructions(body))
                if (auto* phi = llvm::dyn_cast<llvm::PHINode>(&op)) phis.push_back(phi);
            for (auto* phi : phis) llvm::DemotePHIToStack(phi);
            llvm::SmallVector<llvm::Instruction*> spills;
            for (auto& op : llvm::instructions(body))
                if (!llvm::isa<llvm::AllocaInst>(op) && op.isUsedOutsideOfBlock(op.getParent())) spills.push_back(&op);
            for (auto* op : spills) llvm::DemoteRegToStack(*op);
        }

        struct frame_layout {
            const llvm::DataLayout& layout;
            std::uint64_t bytes = 4; // resume index, with zero denoting first entry
            llvm::Align alignment{8};

            std::uint64_t reserve(llvm::Type* type, llvm::Align align) {
                alignment = std::max(alignment, align);
                const auto offset = llvm::alignTo(bytes, align);
                bytes = offset + layout.getTypeAllocSize(type);
                return offset;
            }
        };
    }

    void emit_coroutine_method(llvm::Function& entry, const compilation_context& compilation, const function_symbol& signature) {
        auto& module = *entry.getParent();
        llvm::IRBuilder<> ir(llvm::BasicBlock::Create(module.getContext(), "entry", &entry));
        auto* ptr = ir.getPtrTy();
        auto* i32 = ir.getInt32Ty();
        const auto method = signature.coroutine_method;
        if (method == "wait_all" || method == "when_any") {
            auto* word = ir.getIntPtrTy(module.getDataLayout());
            const auto count = signature.parameters.size();
            auto* length = llvm::ConstantInt::get(word, count);
            auto* tasks = ir.CreateAlloca(ptr, length);
            for (std::size_t i = 0; i < count; ++i)
                ir.CreateStore(entry.getArg(i), ir.CreateConstGEP1_64(ptr, tasks, i));
            // Only awaiting the join can raise an input's exception.
            if (!signature.is_noexcept()) ir.CreateStore(ir.getInt32(0), entry.getArg(count));
            const auto operation = method == "when_any" ? "std.detail.native.async_any" : "std.detail.native.async_join";
            ir.CreateRet(ir.CreateCall(module.getOrInsertFunction(operation, ptr, ptr, word), {tasks, length}));
            return;
        }
        llvm::Value* owner = entry.getArg(0);
        const auto& self = std::get<parameter_symbol>(compilation[signature.parameters.front()].value);
        if (self.by_address()) owner = ir.CreateLoad(ptr, owner);
        const bool async = compilation.declarations.awaited_type(self.type) != type_symbol::error;
        const auto name = (async ? "std.detail.native.async_" : "std.detail.native.coroutine_") + std::string(method);
        const bool reads_value = method == "result" || method == "next";
        const bool may_resume = method == "next" || method == "resume" || method == "has_next";
        const bool borrowed = self.by_address() || self.borrowed_handle();
        // A callback or destructor can replace the caller's last handle.
        const bool pin = borrowed && (may_resume || method == "close");
        if (pin) ir.CreateCall(module.getOrInsertFunction("std.detail.native.retain", ir.getVoidTy(), ptr), {owner});
        const bool predicate = method == "has_next" || method == "running" || method == "suspended" || method == "done";
        llvm::Type* type = ir.getVoidTy();
        if (method == "iterator") type = ptr;
        else if (predicate) type = i32;
        llvm::SmallVector<llvm::Value*> arguments{owner};
        llvm::SmallVector<llvm::Type*> types{ptr};
        if (may_resume || method == "result") {
            arguments.push_back(signature.is_noexcept() ? static_cast<llvm::Value*>(ir.CreateAlloca(i32)) : entry.getArg(1));
            types.push_back(ptr);
        }
        auto* call = ir.CreateCall(module.getOrInsertFunction(name, llvm::FunctionType::get(type, types, false)), arguments);
        llvm::Value* result = nullptr;
        if (predicate) result = ir.CreateIsNotNull(call);
        else if (method == "iterator") result = call;
        else if (reads_value && !entry.getReturnType()->isVoidTy()) {
            auto* slot = ir.CreateCall(module.getOrInsertFunction("std.detail.native.payload", ptr, ptr), {owner});
            result = ir.CreateLoad(entry.getReturnType(), slot);
            if (method == "next") ir.CreateStore(ir.getInt64(0), slot);
            else if (owns_handle(signature.return_type)) ir.CreateCall(module.getOrInsertFunction("std.detail.native.retain", ir.getVoidTy(), ptr), {result});
        }
        if (!borrowed || pin) ir.CreateCall(module.getOrInsertFunction("std.detail.native.release", ir.getVoidTy(), ptr), {owner});
        if (result) ir.CreateRet(result);
        else ir.CreateRetVoid();
    }

    void emit_resumable(llvm::Function& entry, const compilation_context& compilation, symbol_id id, function_body body, const control_flow_graph& graph, const addresses& globals, const native_assembly& assembly, debug_info* debug) {
        auto& module = *entry.getParent();
        auto& context = module.getContext();
        const auto& signature = std::get<function_symbol>(compilation[id].value);
        const bool manual = compilation.function_syntax(id).yielding;
        const auto element = compilation.declarations.generator_element(signature.return_type);
        const bool generator = element != type_symbol::error;
        const auto result = compilation.declarations.body_result(signature.return_type);
        const auto& language = body.syntax.language;
        const auto parameters = compilation.runtime_parameters(id);
        llvm::IRBuilder<> start(llvm::BasicBlock::Create(context, "entry", &entry));
        auto* ptr = start.getPtrTy();
        auto* word = start.getIntPtrTy(module.getDataLayout());
        auto* i32 = start.getInt32Ty();
        auto* unit = start.getVoidTy();
        if (entry.getName().starts_with("std.concurrency.async.sleep_nanoseconds$private") && compilation.module(id.file_index) == "$std") {
            start.CreateRet(start.CreateCall(module.getOrInsertFunction("std.detail.native.async_sleep", ptr, start.getInt64Ty()), {entry.getArg(0)}));
            return;
        }
        if (compilation.module(id.file_index) == "$std" && entry.getName().starts_with("std.concurrency.async.new_signal$private")) {
            start.CreateRet(start.CreateCall(module.getOrInsertFunction("std.detail.native.async_new_signal", ptr)));
            return;
        }
        if (compilation.module(id.file_index) == "$std" && entry.getName() == "std.concurrency.async.yield_now") {
            start.CreateRet(start.CreateCall(module.getOrInsertFunction("std.detail.native.async_yield_now", ptr)));
            return;
        }

        // Keep the public return type a shared handle. Lower the body with
        // the original result type so returns and exception cleanup retain
        // exactly the same ownership rules as their synchronous equivalents.
        auto* storage_type = llvm_type(context, result, compilation);
        auto* payload_type = generator ? llvm_type(context, element, compilation) : storage_type;
        if (!payload_type->isVoidTy() && module.getDataLayout().getTypeAllocSize(payload_type) > sizeof(std::uint64_t))
            throw source_error(id.file_index, compilation[id].name_span, language(manual ? msg::yield_signature : msg::async_signature));
        auto* type = llvm::FunctionType::get(storage_type, entry.getFunctionType()->params(), false);
        auto* code = llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, ".async.body", module);
        auto* resume_type = llvm::FunctionType::get(unit, {ptr}, false);
        auto* resume = llvm::Function::Create(resume_type, llvm::GlobalValue::InternalLinkage, entry.getName() + ".resume", module);
        if (debug) {
            debug->begin_function(*resume, id, parameters, graph);
            // The emitter uses its current function's scope for synthetic branches.
            code->setSubprogram(resume->getSubprogram());
        }
        function_emitter(*code, compilation, body, globals, assembly, debug).emit(graph, parameters);
        spill_values(*code);

        auto* frame = resume->getArg(0);
        llvm::IRBuilder<> dispatch(llvm::BasicBlock::Create(context, "dispatch", resume));
        auto storage = module.getOrInsertFunction("std.detail.native.async_storage", ptr, ptr);
        auto* base = dispatch.CreateCall(storage, {frame});
        auto* output = dispatch.CreateCall(module.getOrInsertFunction("std.detail.native.async_output", ptr, ptr), {frame});
        frame_layout layout{module.getDataLayout()};
        llvm::SmallVector<std::uint64_t> inputs;
        for (auto& arg : code->args()) {
            if (arg.getArgNo() == parameters.size()) {
                arg.replaceAllUsesWith(dispatch.CreateCall(module.getOrInsertFunction(manual ? "std.detail.native.coroutine_error" : "std.detail.native.async_error", ptr, ptr), {output}));
                continue;
            }
            const auto offset = layout.reserve(arg.getType(), layout.layout.getABITypeAlign(arg.getType()));
            inputs.push_back(offset);
            auto* address = dispatch.CreateConstGEP1_64(dispatch.getInt8Ty(), base, offset);
            arg.replaceAllUsesWith(dispatch.CreateLoad(arg.getType(), address));
        }
        llvm::SmallVector<llvm::AllocaInst*> slots;
        llvm::SmallVector<llvm::ReturnInst*> exits;
        llvm::SmallVector<llvm::CallInst*> suspensions;
        for (auto& op : llvm::instructions(*code)) {
            if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&op)) slots.push_back(slot);
            if (auto* exit = llvm::dyn_cast<llvm::ReturnInst>(&op)) exits.push_back(exit);
            if (auto* call = llvm::dyn_cast<llvm::CallInst>(&op); call && call->getCalledFunction() &&
                (manual ? call->getCalledFunction()->getName().starts_with(".jvav.yield") : call->getCalledFunction()->getName() == ".jvav.await")) suspensions.push_back(call);
        }
        for (auto* slot : slots) {
            if (slot->isArrayAllocation()) throw source_error(id.file_index, compilation[id].name_span, language(msg::async_frame));
            const auto offset = layout.reserve(slot->getAllocatedType(), slot->getAlign());
            slot->replaceAllUsesWith(dispatch.CreateConstGEP1_64(dispatch.getInt8Ty(), base, offset));
            slot->eraseFromParent();
        }
        auto* first = &code->getEntryBlock();
        resume->splice(resume->end(), code);
        code->eraseFromParent();
        auto* invalid = llvm::BasicBlock::Create(context, "invalid", resume);
        llvm::IRBuilder<>(invalid).CreateUnreachable();
        llvm::Value* closing = nullptr;
        if (manual) closing = dispatch.CreateIsNotNull(dispatch.CreateCall(module.getOrInsertFunction("std.detail.native.coroutine_closing", i32, ptr), {output}));
        auto* states = dispatch.CreateSwitch(dispatch.CreateLoad(i32, base), invalid, suspensions.size() + 1);
        auto finish = module.getOrInsertFunction(manual ? "std.detail.native.coroutine_finish" : "std.detail.native.async_finish", unit, ptr);
        if (manual) {
            // Before the first resume the parameter slots have not been
            // initialized. Only the captured arguments need to be dropped.
            auto* initial = llvm::BasicBlock::Create(context, "initial", resume);
            auto* discard = llvm::BasicBlock::Create(context, "discard", resume);
            states->addCase(dispatch.getInt32(0), initial);
            llvm::IRBuilder<>(initial).CreateCondBr(closing, discard, first);
            llvm::IRBuilder<> drop(discard);
            for (std::size_t i = inputs.size(); i-- > 0;) {
                if (!owns_handle(std::get<parameter_symbol>(compilation[parameters[i]].value).type)) continue;
                auto* slot = drop.CreateConstGEP1_64(drop.getInt8Ty(), base, inputs[i]);
                drop.CreateCall(module.getOrInsertFunction("std.detail.native.release", unit, ptr), {drop.CreateLoad(ptr, slot)});
            }
            drop.CreateCall(finish, {frame});
            drop.CreateRetVoid();
        } else states->addCase(dispatch.getInt32(0), first);
        auto* paused = llvm::BasicBlock::Create(context, "paused", resume);
        llvm::IRBuilder<>(paused).CreateRetVoid();
        for (auto* marker : suspensions) {
            auto* branch = marker->getParent()->getTerminator();
            auto* next = branch->getSuccessor(0);
            llvm::IRBuilder<> ir(marker);
            auto* index = ir.getInt32(states->getNumCases());
            ir.CreateStore(index, base);
            if (manual) {
                if (generator) {
                    auto* slot = ir.CreateCall(module.getOrInsertFunction("std.detail.native.payload", ptr, ptr), {output});
                    ir.CreateStore(marker->getArgOperand(0), slot);
                }
                // The emitter built cleanup in the exact lexical scope of
                // this yield. Select it only when closing a suspended frame.
                auto* route = llvm::BasicBlock::Create(context, "continue", resume);
                states->addCase(index, route);
                llvm::IRBuilder<>(route).CreateCondBr(closing, next, branch->getSuccessor(1));
                ir.CreateBr(paused);
                auto* placeholder = marker->getCalledFunction();
                branch->eraseFromParent();
                marker->eraseFromParent();
                placeholder->eraseFromParent();
                continue;
            }
            states->addCase(index, next);
            auto* wait = ir.CreateCall(module.getOrInsertFunction("std.detail.native.async_wait", i32, ptr, ptr), {frame, marker->getArgOperand(0)});
            ir.CreateCondBr(ir.CreateIsNull(wait), next, paused);
            branch->eraseFromParent();
            marker->eraseFromParent();
        }
        for (auto* exit : exits) {
            llvm::IRBuilder<> ir(exit);
            if (auto* value = exit->getReturnValue()) {
                auto* slot = ir.CreateCall(module.getOrInsertFunction("std.detail.native.payload", ptr, ptr), {output});
                ir.CreateStore(value, slot);
            }
            ir.CreateCall(finish, {frame});
            ir.CreateRetVoid();
            exit->eraseFromParent();
        }

        if (!signature.is_noexcept()) start.CreateStore(start.getInt32(0), entry.getArg(parameters.size()));
        llvm::Value* copy = llvm::ConstantPointerNull::get(ptr);
        if (generator) {
            // A traversal owns its own copies of the arguments. Never copy
            // an active frame, which can contain addresses into itself.
            auto* factory = llvm::Function::Create(llvm::FunctionType::get(ptr, {ptr}, false), llvm::GlobalValue::InternalLinkage, entry.getName() + ".iterator", module);
            llvm::IRBuilder<> clone(llvm::BasicBlock::Create(context, "entry", factory));
            auto* source = clone.CreateCall(storage, {factory->getArg(0)});
            llvm::SmallVector<llvm::Value*> args;
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                auto* address = clone.CreateConstGEP1_64(clone.getInt8Ty(), source, inputs[i]);
                auto* value = clone.CreateLoad(entry.getArg(i)->getType(), address);
                if (owns_handle(std::get<parameter_symbol>(compilation[parameters[i]].value).type))
                    clone.CreateCall(module.getOrInsertFunction("std.detail.native.retain", unit, ptr), {value});
                args.push_back(value);
            }
            if (!signature.is_noexcept()) args.push_back(clone.CreateAlloca(i32));
            clone.CreateRet(clone.CreateCall(&entry, args));
            copy = factory;
        }
        auto* owned = start.getInt32(owns_handle(generator ? element : result));
        auto* task = manual ? start.CreateCall(module.getOrInsertFunction("std.detail.native.coroutine_create", ptr, i32, ptr), {owned, copy}) :
            start.CreateCall(module.getOrInsertFunction("std.detail.native.async_create", ptr, i32), {owned});
        auto allocate = module.getOrInsertFunction(manual ? "std.detail.native.coroutine_start" : "std.detail.native.async_start", ptr, ptr, ptr, word, word);
        auto* allocation = start.CreateCall(allocate, {task, resume, llvm::ConstantInt::get(word, layout.bytes), llvm::ConstantInt::get(word, layout.alignment.value())});
        auto* data = start.CreateCall(storage, {allocation});
        start.CreateStore(start.getInt32(0), data);
        for (std::size_t i = 0; i < inputs.size(); ++i)
            start.CreateStore(entry.getArg(i), start.CreateConstGEP1_64(start.getInt8Ty(), data, inputs[i]));
        // Async calls start eagerly. Manual frames keep their captured
        // arguments until their first resume or destruction.
        if (!manual) start.CreateCall(resume, {allocation});
        start.CreateRet(task);
    }
}
