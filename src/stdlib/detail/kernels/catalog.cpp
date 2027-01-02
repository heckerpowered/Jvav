#include <llvm/AsmParser/Parser.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>

#include <string>

namespace jvav::kernels {
    void build_catalog(const char* directory);
}

int main(int argc, char** argv) {
    if (argc != 3) return 1;
    llvm::LLVMContext context;
    llvm::SMDiagnostic error;
    auto module = llvm::parseAssemblyFile(argv[2], error, context);
    if (!module) {
        error.print(argv[0], llvm::errs());
        return 1;
    }
    if (llvm::verifyModule(*module, &llvm::errs())) return 1;
    std::error_code ec;
    llvm::raw_fd_ostream output(std::string(argv[1]) + "/instructions.bc", ec);
    if (ec) {
        llvm::errs() << ec.message() << '\n';
        return 1;
    }
    llvm::WriteBitcodeToFile(*module, output);
    output.close();
    if (output.has_error()) return 1;
    jvav::kernels::build_catalog(argv[1]);
}
