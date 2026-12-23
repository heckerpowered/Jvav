#include "cpp.h"
#include <messages.h>

#include <clang/AST/ASTConsumer.h>
#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/Basic/IdentifierTable.h>
#include <clang/Basic/Module.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Basic/TargetInfo.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendAction.h>
#include <clang/Lex/Lexer.h>
#include <clang/Lex/Preprocessor.h>
#include <clang/Tooling/Tooling.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include <stdexcept>

namespace mamba::cpp {
    namespace {
        bool identifier(const std::string& name) {
            if (name.empty()) return false;
            return std::visit([](const auto& tokens) {
                return tokens.kinds.size() == 1 && tokens.kinds.front() == token_kind::identifier;
            }, lex({ 0, name }));
        }

        std::string name_of(const clang::NamedDecl& decl) {
            auto name = decl.getNameAsString();
            if (!identifier(name)) return {};
            for (auto* parent = decl.getDeclContext(); !parent->isTranslationUnit(); parent = parent->getParent()) {
                if (llvm::isa<clang::LinkageSpecDecl, clang::ExportDecl>(parent)) continue;
                const auto* space = llvm::dyn_cast<clang::NamespaceDecl>(parent);
                if (!space || !identifier(space->getNameAsString())) return {};
                name = qualify(space->getNameAsString(), name);
            }
            return name;
        }

        std::string type_of(clang::QualType type, const clang::ASTContext& context) {
            type = type.getCanonicalType();
            if (type->isVoidType()) return "void";
            if (type->isBooleanType()) return "bool";
            if (type->isSpecificBuiltinType(clang::BuiltinType::Float)) return "float";
            if (type->isSpecificBuiltinType(clang::BuiltinType::Double)) return "double";
            if (type->isIntegerType() && !type->isEnumeralType() && !type->isBitIntType() && !type->isAnyCharacterType()) {
                const auto width = context.getTypeSize(type);
                if (width != 32 && width != 64) return {};
                if (type->isUnsignedIntegerType()) return width == 32 ? "uint32" : "uint64";
                return width == 32 ? "int" : "int64";
            }
            if (const auto* record = type->getAsCXXRecordDecl()) {
                if (!record->getDescribedClassTemplate() && !llvm::isa<clang::ClassTemplateSpecializationDecl>(record))
                    return name_of(*record);
            }
            return {};
        }

        bool constant_text(const clang::FunctionDecl& fn) {
            if (!fn.isConstexpr() || fn.getNumParams()) return false;
            const auto* record = fn.getReturnType()->getAsCXXRecordDecl();
            const auto* specialization = llvm::dyn_cast_or_null<clang::ClassTemplateSpecializationDecl>(record);
            if (!specialization || !specialization->isInStdNamespace() ||
                (record->getName() != "basic_string" && record->getName() != "basic_string_view")) return false;
            const auto& args = specialization->getTemplateArgs();
            return args.size() && args[0].getKind() == clang::TemplateArgument::Type &&
                fn.getASTContext().hasSameType(args[0].getAsType(), fn.getASTContext().CharTy);
        }

        // A forced include cannot precede an explicit global module fragment.
        // Record an active include inside it for the editor's declarations.
        class module_includes final : public clang::PPCallbacks {
            clang::SourceManager& files;

        public:
            unsigned offset = 0;
            std::string name;

            explicit module_includes(clang::SourceManager& files) : files(files) {}

            void InclusionDirective(clang::SourceLocation hash, const clang::Token&, llvm::StringRef file,
                bool angled, clang::CharSourceRange, clang::OptionalFileEntryRef, llvm::StringRef, llvm::StringRef,
                const clang::Module*, bool, clang::SrcMgr::CharacteristicKind) override {
                if (!angled || !name.empty() || !files.isWrittenInMainFile(hash)) return;
                offset = files.getFileOffset(hash);
                name = file.str();
            }
        };

        class declarations final : public clang::ASTConsumer {
            translation_unit& unit;
            records& types;
            std::string& conflict;

            void add_record(const clang::CXXRecordDecl& record) {
                if (!record.isStruct() || !record.isThisDeclarationADefinition() || record.isDependentContext() ||
                    !record.isAggregate() || !record.isStandardLayout() || !record.isTriviallyCopyable() ||
                    record.getNumBases() || llvm::isa<clang::ClassTemplateSpecializationDecl>(record)) return;
                const auto name = name_of(record);
                if (name.empty() || lookup_type(name) != type_symbol::error) return;
                std::vector<field> fields;
                for (const auto* item : record.fields()) {
                    const auto type = type_of(item->getType(), record.getASTContext());
                    if (item->getType()->isRecordType() || lookup_type(type) == type_symbol::error ||
                        item->isBitField() || item->getType().hasQualifiers() ||
                        !identifier(item->getNameAsString())) return;
                    fields.push_back({ item->getNameAsString(), type });
                }
                if (fields.empty()) return;
                auto [entry, inserted] = types.try_emplace(name, fields);
                if (!inserted && entry->second != fields) conflict = name;
                unit.records.insert(name);
            }

            void add_function(const clang::FunctionDecl& fn) {
                if (!fn.isThisDeclarationADefinition()) return;
                if (fn.isMain()) {
                    unit.has_main = true;
                    return;
                }
                if (!fn.isExternallyVisible() || fn.isExternC() ||
                    fn.isVariadic() || fn.isDeleted() || fn.isTemplated() ||
                    !fn.getIdentifier() || llvm::isa<clang::CXXMethodDecl>(fn)) return;
                if (constant_text(fn)) {
                    if (auto name = name_of(fn); !name.empty()) unit.functions.push_back({ std::move(name), "string" });
                    return;
                }
                if (fn.isConsteval()) return;
                function value{ name_of(fn), type_of(fn.getReturnType(), fn.getASTContext()) };
                if (value.name.empty() || value.result.empty()) return;
                for (const auto* parameter : fn.parameters()) {
                    auto type = type_of(parameter->getType(), fn.getASTContext());
                    if (type.empty()) return;
                    value.parameters.push_back(std::move(type));
                }
                unit.functions.push_back(std::move(value));
            }

            void collect(const clang::DeclContext& scope, const clang::SourceManager& files) {
                for (const auto* decl : scope.decls()) {
                    if (decl->isImplicit() || decl->isInvalidDecl()) continue;
                    const auto location = files.getExpansionLoc(decl->getLocation());
                    if (location.isInvalid() || files.isInSystemHeader(location)) continue;
                    if (const auto* space = llvm::dyn_cast<clang::NamespaceDecl>(decl)) {
                        if (!space->isAnonymousNamespace()) collect(*space, files);
                    } else if (const auto* linkage = llvm::dyn_cast<clang::LinkageSpecDecl>(decl)) {
                        collect(*linkage, files);
                    } else if (const auto* exported = llvm::dyn_cast<clang::ExportDecl>(decl)) {
                        collect(*exported, files);
                    } else if (!unit.module_name.empty() && !decl->isInExportDeclContext()) {
                        continue;
                    } else if (const auto* record = llvm::dyn_cast<clang::CXXRecordDecl>(decl)) {
                        add_record(*record);
                    } else if (files.isWrittenInMainFile(location)) {
                        if (const auto* fn = llvm::dyn_cast<clang::FunctionDecl>(decl)) add_function(*fn);
                    }
                }
            }

        public:
            module_includes* includes = nullptr;

            declarations(translation_unit& unit, records& types, std::string& conflict) :
                unit(unit), types(types), conflict(conflict) {}

            void HandleTranslationUnit(clang::ASTContext& context) override {
                if (context.getDiagnostics().hasErrorOccurred()) return;
                unit.target_triple = context.getTargetInfo().getTriple().str();
                const auto& files = context.getSourceManager();
                if (const auto* module = context.getCurrentNamedModule()) {
                    unit.module_name = module->Name;
                    if (!module->isModuleInterfaceUnit() || module->isModulePartition()) return;
                    // A forced include containing declarations would precede
                    // 'export module'. Locate its terminator in the original buffer.
                    auto location = module->DefinitionLoc;
                    while (auto token = clang::Lexer::findNextToken(location, files, context.getLangOpts())) {
                        if (token->is(clang::tok::eof)) break;
                        location = token->getLocation();
                        if (!token->is(clang::tok::semi)) continue;
                        unit.module_declaration_end = files.getFileOffset(location) + token->getLength();
                        unit.module_source = files.getBufferData(files.getMainFileID()).str();
                        if (includes->offset < unit.module_declaration_end) unit.global_include = includes->name;
                        break;
                    }
                }
                collect(*context.getTranslationUnitDecl(), files);
            }
        };

        class index_action final : public clang::ASTFrontendAction {
            std::unique_ptr<declarations> consumer;

            bool BeginInvocation(clang::CompilerInstance& compiler) override {
                // Calls into Jvav become visible after binding. Parse bodies in
                // the final invocation, after both sets of names are available.
                compiler.getFrontendOpts().SkipFunctionBodies = true;
                return true;
            }

            std::unique_ptr<clang::ASTConsumer> CreateASTConsumer(clang::CompilerInstance& compiler, llvm::StringRef) override {
                auto includes = std::make_unique<module_includes>(compiler.getSourceManager());
                consumer->includes = includes.get();
                compiler.getPreprocessor().addPPCallbacks(std::move(includes));
                return std::move(consumer);
            }

        public:
            explicit index_action(std::unique_ptr<declarations> consumer) : consumer(std::move(consumer)) {}
        };
    }

    bool cpp_identifier_path(std::string_view path) {
        static const auto options = [] {
            clang::LangOptions result;
            std::vector<std::string> includes;
            clang::LangOptions::setLangDefaults(result, clang::Language::CXX, llvm::Triple(llvm::sys::getDefaultTargetTriple()),
                includes, clang::LangStandard::lang_gnucxx20);
            return result;
        }();
        static clang::IdentifierTable identifiers(options);
        for (;;) {
            const auto dot = path.find('.');
            const auto name = path.substr(0, dot);
            if (!identifier(std::string(name)) || identifiers.get(llvm::StringRef(name)).isKeyword(options)) return false;
            if (dot == path.npos) return true;
            path.remove_prefix(dot + 1);
        }
    }

    void read_declarations(const std::vector<std::string>& command, translation_unit& unit,
        records& types, const language_pack& language) {
        auto args = command;
        args.insert(args.end(), { "-x", "c++", "-fsyntax-only", unit.path });
        auto files = llvm::makeIntrusiveRefCnt<clang::FileManager>(clang::FileSystemOptions{});
        std::string conflict;
        auto consumer = std::make_unique<declarations>(unit, types, conflict);
        clang::tooling::ToolInvocation invocation(std::move(args), std::make_unique<index_action>(std::move(consumer)), files.get());
        if (!invocation.run()) throw std::runtime_error(language(msg::cpp_failed, unit.path));
        if (!unit.module_name.empty() && !unit.module_declaration_end)
            throw std::runtime_error(language(msg::cpp_failed, unit.path));
        if (!conflict.empty()) throw std::invalid_argument(language(msg::cpp_conflict, conflict));
    }
}
