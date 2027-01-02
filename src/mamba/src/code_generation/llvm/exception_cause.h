#pragma once

#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/operations.h>
#include <status_abi.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/TargetParser/Triple.h>

namespace mamba::codegen {
    // Desktop providers return signed 32-bit statuses. The standard library
    // reserves one high word per provider only on its own error enumeration.
    // Application enums retain the full uintptr, even for lookalike values.
    struct native_cause {
        llvm::Value* code;
        llvm::Value* provider;
    };

    inline native_cause decode_cause(llvm::IRBuilder<>& ir, const compilation_context& context, const llvm::Triple& target, llvm::Value* identity, llvm::Value* payload) {
        llvm::Value* provider = ir.getInt32(0);
        native_cause result{payload, provider};
        if (!payload->getType()->isIntegerTy(64) || !(target.isMacOSX() || target.isOSLinux() || target.isOSWindows())) return result;
        const auto& profile = jvav::host::status_abi(target);
        for (const auto& type : context.declarations.enums) {
            if (context.module(type.file_index) != "$std") continue;
            const auto role = detail::enum_operation(context, type, "status_domain");
            if (role.empty()) continue;
            auto* offset = ir.CreateSub(identity, ir.getInt32(type.first_exception));
            auto* member = ir.CreateICmpULT(offset, ir.getInt32(type.members.size()));
            for (const auto& encoding : profile.providers) {
                if (!encoding.ordinal || encoding.role != role) continue;
                auto* matches = ir.CreateICmpEQ(ir.CreateLShr(payload, 32), ir.getInt64(encoding.marker()));
                provider = ir.CreateSelect(ir.CreateAnd(member, matches), ir.getInt32(encoding.ordinal), provider);
            }
        }
        if (provider != result.provider) {
            result.provider = provider;
            result.code = ir.CreateSelect(ir.CreateIsNull(provider), payload, ir.CreateAnd(payload, 0xffffffffULL));
        }
        return result;
    }
}
