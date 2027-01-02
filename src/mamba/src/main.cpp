#include <mamba.h>
#include <code_analysis/assembly.h>
#include <code_analysis/standard_library.h>
#include <code_analysis/transitions.h>
#include <code_generation/llvm.h>
#include <code_generation/managed.h>
#include <code_generation/machine.h>
#include <code_generation/native_libraries.h>
#include <code_generation/source_error.h>
#include <code_generation/spirv.h>
#include <messages.h>
#include <code_analysis/instance_limits.h>

#include <diagnostic_printer.h>
#include "progress.h"
#include "project.h"
#include "sarif.h"
#include "codeql.h"
#include "test_discovery.h"
#include <library_roles.h>
#include "cpp_headers.h"
#include "objc_headers.h"
#ifdef MAMBA_HAS_LLVM
#include "cpp.h"
#endif

#include <algorithm>
#include <charconv>
#include <clocale>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "console.h"

#ifdef MAMBA_HAS_LLVM
#include "crash_debugger.h"
#include "c_headers.h"
#endif
#include <boost/json.hpp>

namespace {
    namespace msg = mamba::msg;
    using mamba::console::perrln;
    using mamba::console::println;
    using fast_io::mnp::os_c_str;

    enum class machine_output { program, object, bootstrap };
    struct shader_output {};

    struct output_format {
        std::string_view option;
        const char* extension;
        std::variant<mamba::llvm_output, mamba::managed_target, machine_output, shader_output> target;
    };

    constexpr output_format formats[] = {
        { "--emit-machine", ".bin", machine_output::program },
        { "--emit-machine-object", ".o", machine_output::object },
        { "--assemble-bootstrap", ".o", machine_output::bootstrap },
        { "--emit-spirv", ".spv", shader_output{} },
        { "--driver",    ".sys",   mamba::llvm_output::windows_driver },
        { "--emit-llvm", ".ll",    mamba::llvm_output::ir },
        { "-c",          ".o",     mamba::llvm_output::object },
        { "--emit-jvm",  ".class", mamba::managed_target::jvm },
        { "--emit-msil", ".dll",   mamba::managed_target::dotnet },
        { "--emit-wasm", ".wasm",  mamba::managed_target::wasm }
    };

    struct optimization_option {
        std::string_view option;
        mamba::llvm_optimization level;
    };

    constexpr output_format windows_executable{ "", ".exe", mamba::llvm_output::windows_executable };
    constexpr output_format posix_executable{ "", "", mamba::llvm_output::posix_executable };

    constexpr optimization_option optimizations[] = {
        { "-O0", mamba::llvm_optimization::O0 },
        { "-O1", mamba::llvm_optimization::O1 },
        { "-O2", mamba::llvm_optimization::O2 },
        { "-O3", mamba::llvm_optimization::O3 },
        { "-Os", mamba::llvm_optimization::Os },
        { "-Oz", mamba::llvm_optimization::Oz }
    };

    enum class analysis_mode { none, analyze, compare };
    enum class report_format { none, sarif, codeql };

    struct options {
        analysis_mode mode = analysis_mode::none;
        std::string_view function;
        std::vector<std::string> sources;
        std::vector<std::string> cpp_flags;
        std::vector<std::string_view> defines;
        bool gcc = false;
        bool cpp_index = false;
        std::filesystem::path build_file;
        std::filesystem::path build_workspace;
        std::string product;
        std::filesystem::path artifact_directory;
        std::filesystem::path dependency_plan;
        std::filesystem::path test_manifest;
        bool describe = false;
        bool sources_only = false;
        bool script_only = false;
        bool release = false;
        bool script = false;
        bool json = false;
        report_format report = report_format::none;
        const output_format* format = nullptr;
        mamba::llvm_optimization optimization = mamba::llvm_optimization::unspecified;
        bool tune_native = false;
        std::optional<bool> contract_fp;
        bool debug = false;
        bool crash_dump = false;
        progress_mode progress = progress_mode::compact;
        std::filesystem::path output;
        std::string_view machine, entry, shader_stage;
        std::string native_target;
        mamba::native_options native;
        bool shader_f32 = false;
        std::vector<std::string_view> cpu_features;
    };

    std::size_t instance_limit(std::string_view option, std::string_view flag, const char* env,
                               std::size_t fallback,
                               const mamba::language_pack& language) {
        if (option.empty()) {
            const char* value = std::getenv(env);
            if (!value || !*value) return fallback;
            option = value;
            flag = env;
        }
        std::size_t limit{};
        const auto end = option.data() + option.size();
        const auto parsed = std::from_chars(option.data(), end, limit);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !limit)
            throw std::invalid_argument(language(msg::invalid_instance_limit, flag));
        return limit;
    }

    options parse_options(int argc, char* argv[], mamba::language_pack& language) {
        options result;
        std::string_view max_instances, per_template;
        bool positional = false;
        for (int i = 1; i < argc; ++i) {
            const std::string_view argument = argv[i];
            if (positional || !argument.starts_with('-')) {
                result.sources.emplace_back(argv[i]);
            } else if (argument == "--") {
                positional = true;
            } else if (argument == "--max-template-instances" || argument == "--max-instances-per-template") {
                if (++i == argc || !*argv[i]) throw std::invalid_argument(language(msg::missing_language, argument));
                (argument == "--max-template-instances" ? max_instances : per_template) = argv[i];
            } else if (argument == "--progress" || argument == "--progress=full") {
                result.progress = progress_mode::live;
            } else if (argument == "--progress=replay") {
                result.progress = progress_mode::replay;
            } else if (argument == "--progress=compact") {
                result.progress = progress_mode::compact;
            } else if (argument == "--progress=plain") {
                result.progress = progress_mode::plain;
            } else if (argument == "--progress=off") {
                result.progress = progress_mode::off;
            } else if (argument == "--analyze" || argument == "--compare") {
                if (result.mode != analysis_mode::none || ++i == argc || !*argv[i] || argv[i][0] == '-')
                    throw std::invalid_argument(language(msg::proof_usage));
                result.mode = argument == "--compare" ? analysis_mode::compare : analysis_mode::analyze;
                result.function = argv[i];
            } else if (argument == "--locale" || argument == "--language-pack") {
                if (++i == argc || !*argv[i]) throw std::invalid_argument(language(msg::missing_language, argument));
                if (argument == "--language-pack") {
                    language = language.load(argv[i]);
                } else {
                    language = language.select_locale(argv[i]);
                }
            } else if (const auto* format = std::ranges::find(formats, argument, &output_format::option); format != std::end(formats)) {
                if (result.format) throw std::invalid_argument(language(msg::choose_format));
                result.format = format;
                if (argument == "--assemble-bootstrap") {
                    result.machine = "aarch64_bootstrap";
                } else if (std::holds_alternative<machine_output>(format->target)) {
                    if (++i == argc || !*argv[i] || argv[i][0] == '-') throw std::invalid_argument(language(msg::missing_language, argument));
                    result.machine = argv[i];
                } else if (std::holds_alternative<shader_output>(format->target)) {
                    if (++i == argc) throw std::invalid_argument(language(msg::shader_stage));
                    result.shader_stage = argv[i];
                    if (result.shader_stage != "vertex" && result.shader_stage != "fragment" && result.shader_stage != "compute")
                        throw std::invalid_argument(language(msg::shader_stage));
                }
            } else if (argument == "--shader-f32") {
                result.shader_f32 = true;
            } else if (const auto* level = std::ranges::find(optimizations, argument, &optimization_option::option); level != std::end(optimizations)) {
                result.optimization = level->level;
            } else if (argument == "-mtune=native") {
                result.tune_native = true;
            } else if (argument == "-ffp-contract=fast" || argument == "-ffp-contract=off") {
                result.contract_fp = argument == "-ffp-contract=fast";
            } else if (argument == "-g") {
                result.debug = true;
            } else if (argument == "--strict-asm") {
                continue; // Accepted for existing build scripts. Raw instruction checks are always enabled.
            } else if (argument == "--crash-dump") {
                result.crash_dump = true;
            } else if (argument == "--gcc") {
                result.gcc = true;
            } else if (argument == "--cpp-index") {
                result.cpp_index = true;
            } else if (argument.starts_with("-I") || argument.starts_with("-D") || argument.starts_with("-U") ||
                       argument.starts_with("-std=gnu++") || argument.starts_with("-std=c++") ||
                       argument.starts_with("-march=") || argument.starts_with("-mcpu=")) {
                result.cpp_flags.emplace_back(argument);
                if (argument.size() == 2) {
                    if (++i == argc || !*argv[i]) throw std::invalid_argument(language(msg::missing_language, argument));
                    result.cpp_flags.emplace_back(argv[i]);
                }
            } else if (argument == "--define") {
                if (++i == argc || !*argv[i]) throw std::invalid_argument(language(msg::condition_argument, ""));
                result.defines.emplace_back(argv[i]);
            } else if (argument == "--test-manifest") {
                if (!result.test_manifest.empty() || ++i == argc || !*argv[i] || argv[i][0] == '-')
                    throw std::invalid_argument(language(msg::test_option));
                result.test_manifest = argv[i];
            } else if (argument == "--dependency-plan") {
                if (!result.dependency_plan.empty() || ++i == argc || !*argv[i] || argv[i][0] == '-')
                    throw std::invalid_argument(language(msg::project_plan, argument));
                result.dependency_plan = argv[i];
            } else if (argument == "--describe-project") {
                result.describe = true;
            } else if (argument == "--materialize-artifacts") {
                if (!result.artifact_directory.empty() || ++i == argc || !*argv[i] || argv[i][0] == '-')
                    throw std::invalid_argument(language(msg::project_path));
                result.artifact_directory = argv[i];
            } else if (argument == "--script") {
                result.script = true;
            } else if (argument == "--script-only") {
                result.script_only = true;
            } else if (argument == "--release") {
                result.release = true;
            } else if (argument == "--sources-only") {
                result.sources_only = true;
            } else if (argument == "--json") {
                result.json = true;
            } else if (argument == "--sarif" || argument == "--emit-codeql") {
                if (result.report != report_format::none) throw std::invalid_argument(language(msg::choose_format));
                result.report = argument == "--sarif" ? report_format::sarif : report_format::codeql;
            } else if (argument == "--product") {
                if (!result.product.empty() || ++i == argc || !*argv[i] || argv[i][0] == '-')
                    throw std::invalid_argument(language(msg::project_path));
                result.product = argv[i];
            } else if (argument == "--build-workspace") {
                if (!result.build_workspace.empty() || ++i == argc || !*argv[i] || argv[i][0] == '-')
                    throw std::invalid_argument(language(msg::project_path));
                result.build_workspace = argv[i];
            } else if (argument == "--project") {
                if (!result.build_file.empty() || ++i == argc || !*argv[i] || argv[i][0] == '-')
                    throw std::invalid_argument(language(msg::project_path));
                result.build_file = argv[i];
                if (result.build_file.filename() != "build.jvav") result.build_file /= "build.jvav";
            } else if (argument == "--target") {
                if (!result.native_target.empty()) throw std::invalid_argument(language(msg::native_target_option));
                if (++i == argc || !*argv[i] || argv[i][0] == '-') throw std::invalid_argument(language(msg::missing_language, argument));
                result.native_target = argv[i];
            } else if (argument == "--subsystem") {
                if (!result.native.subsystem.empty() || ++i == argc || !mamba::valid_windows_subsystem(argv[i]))
                    throw std::invalid_argument(language(msg::windows_subsystem));
                result.native.subsystem = argv[i];
            } else if (argument == "--no-red-zone") {
                result.native.red_zone = false;
            } else if (argument == "--no-simd") {
                result.native.simd = false;
            } else if (argument == "--linker-script") {
                if (result.native.custom_layout() || ++i == argc || !*argv[i] || argv[i][0] == '-')
                    throw std::invalid_argument(language(msg::native_setting, argument));
                result.native.linker_script = argv[i];
            } else if (argument == "--allocation-failure") {
                if (!result.native.allocation_failure.empty() || ++i == argc || !*argv[i] || argv[i][0] == '-')
                    throw std::invalid_argument(language(msg::native_setting, "--allocation-failure"));
                result.native.allocation_failure = argv[i];
            } else if (argument == "--code-model") {
                if (!result.native.code_model.empty() || ++i == argc || !*argv[i] || argv[i][0] == '-')
                    throw std::invalid_argument(language(msg::native_setting, argument));
                result.native.code_model = argv[i];
            } else if (argument == "--cpu-feature") {
                if (++i == argc || !*argv[i] || argv[i][0] == '-') throw std::invalid_argument(language(msg::missing_language, argument));
                result.cpu_features.emplace_back(argv[i]);
            } else if (argument == "--entry") {
                if (++i == argc || !*argv[i] || argv[i][0] == '-') throw std::invalid_argument(language(msg::missing_language, argument));
                result.entry = argv[i];
            } else if (argument == "-o") {
                if (!result.output.empty()) throw std::invalid_argument(language(msg::multiple_outputs));
                if (++i == argc || !*argv[i]) throw std::invalid_argument(language(msg::missing_output));
                result.output = argv[i];
            } else {
                throw std::invalid_argument(language(msg::unknown_option, argument));
            }
        }

        if (result.report != report_format::none && (result.format || result.describe || result.cpp_index || result.mode != analysis_mode::none ||
            result.script || !result.test_manifest.empty()))
            throw std::invalid_argument(language(msg::choose_format));
        if ((result.mode != analysis_mode::none && result.format) ||
            (result.mode == analysis_mode::compare && result.sources.size() < 2))
            throw std::invalid_argument(language(msg::proof_usage));
        if (result.script && (result.sources.size() != 1 || !result.build_file.empty() ||
            result.mode != analysis_mode::none || result.output.empty() || result.output == "-" ||
            (result.format && result.format->option != "-c" && result.format->option != "--emit-wasm")))
            throw std::invalid_argument(language(msg::jvav_file));
        auto& limits = mamba::specialization_limits;
        limits.total = instance_limit(max_instances, "--max-template-instances", "MAMBA_MAX_TEMPLATE_INSTANCES",
                                      limits.total, language);
        limits.per_template = instance_limit(per_template, "--max-instances-per-template", "MAMBA_MAX_INSTANCES_PER_TEMPLATE",
                                             limits.per_template, language);
        if (result.describe != result.json || (result.sources_only && !result.describe && result.format && result.output.empty()) ||
            (result.script_only && (!result.describe || result.sources_only || !result.dependency_plan.empty())) ||
            (!result.build_workspace.empty() && (!result.describe || result.sources_only || result.script_only)) ||
            (!result.artifact_directory.empty() && (!result.describe || result.sources_only || result.script_only)) ||
            (result.describe && !result.output.empty()) ||
            ((result.describe || result.sources_only || !result.dependency_plan.empty()) &&
                (result.build_file.empty() || result.mode != analysis_mode::none || result.cpp_index)))
            throw std::invalid_argument(language(msg::project_plan, result.dependency_plan.string()));
        if (!result.test_manifest.empty() && (result.build_file.empty() || !result.native_target.empty() || result.script ||
            result.describe || result.script_only || result.cpp_index || result.mode != analysis_mode::none ||
            (result.format && !std::holds_alternative<mamba::llvm_output>(result.format->target)) || result.test_manifest == result.output))
            throw std::invalid_argument(language(msg::test_option));
        if (result.build_file.empty() && result.sources.empty()) throw std::invalid_argument(language(msg::no_inputs));
        if (result.format && result.format->option == "--assemble-bootstrap" &&
            (result.sources.size() != 1 || !result.entry.empty() || !result.cpu_features.empty() ||
                !result.defines.empty() || !result.build_file.empty()))
            throw std::invalid_argument("--assemble-bootstrap expects one bootstrap module");
        if (!result.build_file.empty() && !result.sources.empty()) throw std::invalid_argument(language(msg::project_inputs));
        if (!result.entry.empty() && result.machine.empty() && result.shader_stage.empty()) throw std::invalid_argument(language(msg::machine_option));
        if (result.shader_f32 && result.shader_stage.empty()) throw std::invalid_argument(language(msg::shader_precision));
        return result;
    }

    void check_format(const options& result, bool mixed, const mamba::language_pack& language) {
        const bool llvm = result.format && std::holds_alternative<mamba::llvm_output>(result.format->target);
        if (!llvm && !mixed && (result.tune_native || result.contract_fp))
            throw std::invalid_argument(language(msg::optimization_option));
        if (result.crash_dump && (mixed ? result.output.empty() : !llvm))
            throw std::invalid_argument(language(msg::crash_dump_option));
        if (mixed) {
            if (result.native.configured()) throw std::invalid_argument(language(msg::cpp_mode));
#ifndef MAMBA_HAS_LLVM
            throw std::runtime_error(language(msg::no_backend));
#endif
            if (result.format || result.mode != analysis_mode::none || result.output == "-" || (result.cpp_index && !result.output.empty()) ||
                (!result.native_target.empty() && result.native_target != "x86_64_windows") || !result.cpu_features.empty())
                throw std::invalid_argument(language(msg::cpp_mode));
            return;
        }
        if (result.gcc || result.cpp_index || std::ranges::any_of(result.cpp_flags, [](const auto& flag) {
            return flag.starts_with("-std=");
        })) throw std::invalid_argument(language(msg::cpp_mode));
        if (result.debug && !llvm) throw std::invalid_argument(language(msg::debug_option));
        if (result.optimization != mamba::llvm_optimization::unspecified && !llvm && result.shader_stage.empty())
            throw std::invalid_argument(language(msg::optimization_option));
        const bool check = !result.format && result.mode == analysis_mode::none;
        if (!result.native_target.empty() && !llvm && !check) throw std::invalid_argument(language(msg::native_target_option));
        if (check && !result.native_target.empty() && mamba::native_project_target(result.native_target).os.empty())
            throw std::invalid_argument(language(msg::llvm_target, result.native_target));
        if (!result.cpu_features.empty() && result.machine.empty() && !llvm) throw std::invalid_argument(language(msg::machine_feature_option));
        if (!result.format) {
            if (!result.output.empty()) throw std::invalid_argument(language(msg::output_format));
            return;
        }
#ifndef MAMBA_HAS_LLVM
        if (llvm || !result.shader_stage.empty()) {
            throw std::runtime_error(language(msg::no_backend));
        }
#endif
    }

    struct input_file {
        const char* path;
        fast_io::native_file_loader mapping;
        std::optional<fast_io::error> read_error;

        std::string_view open() {
            try {
                mapping = fast_io::native_file_loader(os_c_str(path));
                if (mapping.empty()) return {};
                return { mapping.data(), mapping.size() };
            } catch (fast_io::error error) {
                read_error = error;
                return {};
            }
        }

        void report_read_error(const mamba::language_pack& language) const {
            perrln(os_c_str(path), ": ", os_c_str(language(msg::error)), ": ", os_c_str(language(msg::read_failed)), " (", *read_error, ")");
        }
    };

    void check_output(const options& arguments, const std::filesystem::path& output, const mamba::language_pack& language) {
        if (output == "-" || !std::filesystem::exists(output)) return;
        if (!arguments.build_file.empty() && std::filesystem::exists(arguments.build_file) && std::filesystem::equivalent(arguments.build_file, output))
            throw std::invalid_argument(language(msg::overwrite_input));
        for (const auto& source : arguments.sources) {
            if (std::filesystem::equivalent(source, output))
                throw std::invalid_argument(language(msg::overwrite_input));
        }
    }

    void write_image(const std::filesystem::path& output, std::string_view bytes) {
        if (output == "-") {
            fast_io::operations::write_all(fast_io::out(), bytes.data(), bytes.data() + bytes.size());
            return;
        }

        // Publish only a complete image. A failed write or close leaves any
        // earlier output in place.
        auto temporary = output;
        temporary += ".tmp." + std::to_string(std::random_device{}());
        bool created = false;
        try {
            fast_io::native_file file(os_c_str(temporary.c_str()), fast_io::open_mode::out | fast_io::open_mode::excl);
            created = true;
            fast_io::operations::write_all(file, bytes.data(), bytes.data() + bytes.size());
            file.close();
            std::filesystem::rename(temporary, output);
        } catch (...) {
            std::error_code ignored;
            if (created) std::filesystem::remove(temporary, ignored);
            throw;
        }
    }

    std::optional<mamba::project_description> load_project(const options& arguments, const mamba::language_pack& language, build_progress& progress, sarif_report* report) {
        const auto path = arguments.build_file.string();
        input_file script;
        script.path = path.c_str();
        const auto text = script.open();
        if (script.read_error) {
            progress.pause();
            script.report_read_error(language);
            return {};
        }
        std::optional<mamba::managed_target> target;
        if (arguments.format && std::holds_alternative<mamba::managed_target>(arguments.format->target))
            target = std::get<mamba::managed_target>(arguments.format->target);
        const auto native = mamba::native_project_target(arguments.native_target);
        if (native.os.empty()) throw std::invalid_argument(language(msg::llvm_target, arguments.native_target));
        if (target && !arguments.native_target.empty()) throw std::invalid_argument(language(msg::native_target_option));
        // Helicopter evaluates a proposed edit from a snapshot with the original package as cwd.
        const auto root = arguments.script_only ? std::filesystem::current_path() : std::filesystem::absolute(arguments.build_file).parent_path();
        const auto workspace = arguments.script_only ? std::filesystem::path{} : arguments.build_workspace.empty() ? root : arguments.build_workspace;
        auto project = mamba::describe_project(script.path, text, root, workspace, {target, native, arguments.release, arguments.artifact_directory, arguments.product}, language, progress, report);
        if (project && !arguments.product.empty() && project->name != arguments.product)
            throw std::invalid_argument(language(msg::project_product, arguments.product));
        return project;
    }

    void configure_native_target(options& arguments, mamba::project_description* project, const mamba::language_pack& language) {
        const auto invalid = [&](std::string_view setting) { throw std::invalid_argument(language(msg::native_setting, setting)); };
        if (!arguments.native.subsystem.empty() && (arguments.format || arguments.output.empty() || arguments.output == "-" || !arguments.test_manifest.empty()))
            throw std::invalid_argument(language(msg::windows_subsystem));
        if (project) {
            const auto& configured = project->native;
            if (configured.custom_layout()) {
                if (arguments.native.custom_layout()) invalid("--linker-script");
                arguments.native.layout = configured.layout;
                arguments.native.linker_script = configured.linker_script;
            }
            arguments.native.red_zone &= configured.red_zone;
            arguments.native.simd &= configured.simd;
            if (arguments.native.allocation_failure.empty()) arguments.native.allocation_failure = configured.allocation_failure;
            if (arguments.native.code_model.empty()) arguments.native.code_model = configured.code_model;
            if (arguments.native.subsystem.empty() && !arguments.format && arguments.test_manifest.empty())
                arguments.native.subsystem = configured.subsystem;
            if (!project->target.empty() || !project->environment.empty()) {
                const auto requested = mamba::native_project_target(project->target);
                if (requested.os.empty()) invalid(project->target);
                if (!project->environment.empty() && project->environment != "freestanding") invalid(project->environment);
                if (!project->environment.empty() && requested.arch != project->target && !project->target.empty() &&
                    requested.os != project->environment) invalid(project->target);
                // Explicit command-line targets take precedence over package defaults.
                if (arguments.native_target.empty()) {
                    arguments.native_target = project->environment.empty() ? requested.name() :
                        std::string(requested.arch) + "_" + project->environment;
                }
                project->target = arguments.native_target;
            }
            project->native = arguments.native;
        }
        if (!arguments.native.configured() && arguments.native_target.empty()) return;
        if (arguments.format && !std::holds_alternative<mamba::llvm_output>(arguments.format->target))
            invalid("target");
        const auto target = mamba::native_project_target(arguments.native_target);
        if (target.os.empty()) invalid(arguments.native_target);
        if (!arguments.native.subsystem.empty() && (target.os != "windows" || !mamba::valid_windows_subsystem(arguments.native.subsystem) ||
            (project && project->kind != "application")))
            throw std::invalid_argument(language(msg::windows_subsystem));
        if (arguments.native.custom_layout() && !(arguments.describe && arguments.sources_only)) {
            if (target.os != "freestanding") invalid("layout");
            if (!arguments.native.linker_script.empty() && !std::filesystem::is_regular_file(arguments.native.linker_script))
                invalid(arguments.native.linker_script);
        }
        const auto& policy = arguments.native.allocation_failure;
        if (!policy.empty() && policy != "terminate" && policy != "propagate") invalid(policy);
        const auto& model = arguments.native.code_model;
        if (!model.empty() && model != "small" && model != "large" && model != "kernel") invalid(model);
        if (model == "kernel" && (target.arch != "x86_64" || (target.os != "linux" && target.os != "freestanding"))) invalid(model);
        if (model == "large" && target.arch == "aarch64" && target.os != "freestanding") invalid(model);
        if (target.os == "freestanding" && (arguments.script || !arguments.test_manifest.empty() || arguments.crash_dump))
            invalid("freestanding");
    }

    std::string_view condition_target(const options& arguments) {
        if (!arguments.shader_stage.empty()) return "vulkan";
        if (arguments.format) {
            if (const auto* managed = std::get_if<mamba::managed_target>(&arguments.format->target))
                return mamba::target_name(*managed);
        }
        return arguments.native_target.empty() ? arguments.machine : arguments.native_target;
    }

    void print_project(const std::optional<mamba::project_description>& project, const std::vector<std::string>& sources, const std::vector<mamba::package_sources>& packages, const mamba::definitions& conditions, const mamba::language_pack& language) {
        namespace json = boost::json;
        json::object result;
        result["version"] = 1;
        if (project) {
            result["name"] = project->name;
            if (!project->target.empty() || project->native.configured()) {
                result["native"] = json::object{{"target", project->target}, {"redZone", project->native.red_zone},
                    {"simd", project->native.simd}, {"codeModel", project->native.code_model}};
                if (!project->native.layout.empty()) result["native"].as_object()["layout"] = project->native.layout;
                if (!project->native.linker_script.empty()) result["native"].as_object()["linkerScript"] = project->native.linker_script;
                if (!project->native.allocation_failure.empty()) result["native"].as_object()["allocationFailure"] = project->native.allocation_failure;
                if (!project->native.subsystem.empty()) result["native"].as_object()["subsystem"] = project->native.subsystem;
            }
            if (!project->artifacts.empty()) result["artifacts"] = project->artifacts;
            if (!project->artifact_key.empty()) result["artifactKey"] = project->artifact_key;
            if (!project->defines.empty()) result["defines"] = json::value_from(project->defines);
            result["kind"] = project->kind;
            if (project->test_sign) result["testSign"] = true;
            result["packageVersion"] = project->version;
            if (!project->products.empty()) result["products"] = project->products;
            if (!project->description.empty()) result["description"] = project->description;
            if (!project->license.empty()) result["license"] = project->license;
            json::array paths, dependencies;
            for (const auto& dependency : project->dependencies) {
                if (const auto* product = std::get_if<mamba::detail::product_dependency>(&dependency)) {
                    dependencies.emplace_back(json::object{{"product", *product->name}});
                } else if (const auto* named = std::get_if<mamba::detail::named_dependency>(&dependency)) {
                    dependencies.emplace_back(json::object{{"package", *named->name}, {"rev", *named->revision}});
                } else if (const auto* git = std::get_if<mamba::detail::git_dependency>(&dependency)) {
                    dependencies.emplace_back(json::object{{"git", *git->url}, {"rev", *git->revision}});
                } else {
                    const auto& path = *std::get<mamba::detail::local_dependency>(dependency).path;
                    paths.emplace_back(path);
                    dependencies.emplace_back(path);
                }
            }
            result["dependencyPaths"] = std::move(paths);
            result["dependencySources"] = std::move(dependencies);
            if (project->edit) result["edit"] = project->edit->to_json();
        }
        result["sources"] = json::value_from(sources);
        const auto needs_host_link = [&](const auto& paths, const mamba::definitions& defines) {
            auto local = conditions;
            local.insert(defines.begin(), defines.end());
            return std::ranges::any_of(paths, [&](const std::string& path) {
                if (mamba::cpp_source(path)) return true;
                input_file input;
                input.path = path.c_str();
                auto text = input.open();
                const auto selected = mamba::select_branches(text, local, language);
                if (selected.masked) text = *selected.masked;
                return mamba::imports_host_headers(text);
            });
        };
        result["mixed"] = needs_host_link(sources, project ? project->defines : mamba::definitions{}) ||
            std::ranges::any_of(packages, [&](const auto& package) { return needs_host_link(package.files, package.defines); });
        json::object dependencies;
        for (const auto& package : packages) dependencies[package.name] = json::value_from(package.files);
        result["dependencies"] = std::move(dependencies);
        const auto bytes = json::serialize(result);
        println(fast_io::mnp::strvw(bytes));
    }

    // Source packages share a compilation. Never silently merge declarations
    // from separate owners or let a dependency replace a bundled namespace.
    void check_packages(const std::vector<mamba::package_sources>& packages, const std::vector<std::string>& paths,
        const std::vector<std::string_view>& sources, const mamba::compilation_context& compilation,
        const mamba::language_pack& language) {
        std::map<std::string_view, std::pair<std::size_t, std::size_t>> owners;
        std::size_t package = 0, end = 0;
        for (std::size_t i = 0; i < paths.size(); ++i) {
            if (i == end && package < packages.size()) end += packages[package++].files.size();
            if (sources[i].empty()) continue;
            const auto& file = compilation.files[i];
            const auto& name = file.scope.name;
            if (i < end) {
                const auto& tree = file.syntax.tree;
                const auto& members = std::get<mamba::compilation_unit>(tree[tree.root].value).members;
                const bool main = std::ranges::any_of(members, [&](auto node) {
                    const auto* function = std::get_if<mamba::function_declaration>(&tree[node].value);
                    return function && !function->owner.length && function->name.text(sources[i]) == "main";
                });
                if (name.empty() || name == "std" || name.starts_with("std.") || main)
                    throw std::invalid_argument(language(msg::package_namespace, paths[i]));
            }
            const auto owner = i < end ? package : 0;
            const auto [it, inserted] = owners.try_emplace(name, owner, i);
            if (!inserted && it->second.first != owner)
                throw std::invalid_argument(language(msg::package_conflict, name, paths[it->second.second], paths[i]));
        }
    }

    int compare_versions(const mamba::compilation_context& before, mamba::symbol_id previous,
                         const mamba::compilation_context& after, mamba::symbol_id current, const mamba::language_pack& language) {
        using enum mamba::proof::verdict;
        const auto result = mamba::proof::compare(before, previous, after, current);
        const auto status = result.status == equivalent ? msg::proof_equivalent :
                            result.status == different ? msg::proof_different : msg::proof_unknown;
        println(os_c_str(language(status)), "  ", os_c_str(result.explanation));
        if (const auto& example = result.example) {
            println(os_c_str(language(msg::proof_example, mamba::proof::function_name(after, current), mamba::proof::format_arguments(example->inputs))));
            println(os_c_str(language(msg::proof_before_after, example->before, example->after)));
        }
        return result.status == equivalent ? EXIT_SUCCESS : result.status == different ? 2 : 3;
    }

    int print_analysis(const mamba::compilation_context& context, mamba::symbol_id id, const mamba::language_pack& language, std::string_view name) {
        const auto report = mamba::proof::analyze(context, id);
        println(os_c_str(language(msg::proof_report, name)));
        for (const auto& test : context.function_syntax(id).contracts.conditions)
            println("    ", os_c_str(describe_contract(context, id, test)));
        for (const auto& test : report.conditions)
            println("    ", os_c_str(describe_contract(context, id, test)));
        for (const auto& fact : report.ensures) println("    ensures ", os_c_str(fact));
        for (const auto& fact : report.properties) println("    ", os_c_str(fact));
        if (!report.mathematics.empty()) println(os_c_str(report.mathematics));
        for (const auto& item : report.observations) println("    ", os_c_str(item));
        if (!report.limitation.empty()) println("    ", os_c_str(report.limitation));
        if (report.complexity) println(os_c_str(mamba::proof::format_complexity(*report.complexity)));
        if (report.complexity && report.complexity->time != "unknown") return EXIT_SUCCESS;
        return !report.limitation.empty() && report.properties.empty() && report.ensures.empty() ? 3 : EXIT_SUCCESS;
    }

    std::string analysis_name(const mamba::compilation_context& context, mamba::symbol_id id) {
        std::string name(mamba::proof::function_name(context, id));
        if (context.function_overloads(id).empty()) return name;
        const auto& fn = context.function_syntax(id);
        if (!fn.patterns.empty()) return name + "<...>";
        name += '(';
        const auto& params = std::get<mamba::function_symbol>(context[id].value).parameters;
        for (std::size_t i = fn.has_receiver(); i < params.size(); ++i) {
            if (i != fn.has_receiver()) name += ", ";
            const auto& param = context[params[i]];
            name += param.scalar ? context.declarations.scalars[*param.scalar].name :
                context.declarations.spelling(std::get<mamba::parameter_symbol>(param.value).type);
        }
        return name + ')';
    }

    int analyze_function(const mamba::compilation_context& context, mamba::symbol_id id, const mamba::language_pack& language, std::string_view source) {
        if (!context.function_syntax(id).patterns.empty()) {
            const auto declaration = context.function_source(id);
            std::vector<std::size_t> instances;
            for (const auto& [index, _] : context.files[id.file_index].function_arguments)
                if (context.function_source({ id.file_index, index }) == declaration) instances.push_back(index);
            if (!instances.empty()) {
                std::ranges::sort(instances);
                int status = EXIT_SUCCESS;
                for (const auto index : instances) {
                    const mamba::symbol_id instance{ id.file_index, index };
                    status = std::max(status, print_analysis(context, instance, language, mamba::describe_instance(context, instance, source)));
                }
                return status;
            }
        }
        return print_analysis(context, id, language, analysis_name(context, id));
    }

#ifdef MAMBA_HAS_LLVM
    void print_build_report(const std::optional<mamba::llvm_debug_report>& report, std::span<const std::string> libraries, std::span<const std::string> frameworks) {
        namespace json = boost::json;
        json::object result;
        if (report) {
            json::object files;
            for (const auto& [path, changes] : report->files) {
                json::object lines;
                for (const auto& [line, change] : changes)
                    lines[std::to_string(line)] = change == mamba::llvm_debug_change::inlined ? "inline" : "optimized";
                files[path] = std::move(lines);
            }
            result["jvavDebugOptimizations"] = std::move(files);
        }
        if (!libraries.empty()) {
            json::array options;
            for (const auto& library : libraries) options.emplace_back(mamba::codegen::elf_library_option(library));
            result["jvavElfLibraries"] = std::move(options);
        }
        if (!frameworks.empty()) {
            json::array names;
            for (const auto& framework : frameworks) names.emplace_back(framework);
            result["jvavMachOFrameworks"] = std::move(names);
        }
        const auto bytes = json::serialize(result);
        println(fast_io::mnp::strvw(bytes));
    }
#endif

    int compile(options arguments, const mamba::language_pack& language, build_progress& progress, sarif_report* sarif = nullptr) {
        // A report directory must never trigger the executable output path.
        std::optional<mamba::codeql_output> codeql;
        if (arguments.report == report_format::codeql) codeql.emplace(std::exchange(arguments.output, {}), language);
        progress.phase(1, "LOADING", "Configuring project and target");
        std::optional<mamba::project_description> project;
        std::vector<mamba::package_sources> packages;
        std::vector<std::string> runtime_libraries;
        if (!arguments.build_file.empty() && !arguments.sources_only) {
            if (sarif) check_output(arguments, sarif->output, language);
            project = load_project(arguments, language, progress, sarif);
            if (!project) return EXIT_FAILURE;
        }
        configure_native_target(arguments, project ? &*project : nullptr, language);
        auto conditions = mamba::target_conditions(condition_target(arguments), arguments.release);
        if (!arguments.native.allocation_failure.empty()) conditions["target.allocation_failure"] = arguments.native.allocation_failure;
        mamba::definitions root_defines;
        if (!arguments.build_file.empty()) {
            if (arguments.script_only) {
                print_project(project, {}, {}, conditions, language);
                return EXIT_SUCCESS;
            }
            if (!arguments.describe && project && !project->dependencies.empty() && arguments.dependency_plan.empty())
                throw std::invalid_argument(language(msg::project_dependencies));
            // An editor can list a project before its first build generates any source files.
            const bool listing = arguments.describe && arguments.sources_only;
            auto source_root = arguments.build_file.parent_path();
            if (project && project->products.size() > 1) source_root /= project->name;
            progress.phase(3, "LOADING", "Discovering project sources and packages");
            auto root = mamba::project_sources(source_root, language, listing);
            if (!arguments.dependency_plan.empty()) packages = mamba::read_dependency_plan(arguments.dependency_plan, language, listing, root_defines, runtime_libraries);
            if (project) root_defines = project->defines;
            if (arguments.describe) {
                print_project(project, root, packages, conditions, language);
                return EXIT_SUCCESS;
            }
            for (const auto& package : packages)
                arguments.sources.insert(arguments.sources.end(), package.files.begin(), package.files.end());
            arguments.sources.insert(arguments.sources.end(), root.begin(), root.end());
        }
        if (arguments.mode != analysis_mode::none && arguments.sources.empty())
            throw std::invalid_argument(language(msg::no_inputs));
        if (sarif) check_output(arguments, sarif->output, language);
        std::vector<std::string> cpp_sources;
        if (std::ranges::any_of(arguments.sources, mamba::cpp_source)) {
#ifndef MAMBA_HAS_CLANG
            throw std::runtime_error(language(msg::cpp_unavailable));
#else
            if (!arguments.output.empty()) check_output(arguments, arguments.output, language);
            const auto split = std::stable_partition(arguments.sources.begin(), arguments.sources.end(),
                [](const auto& path) { return !mamba::cpp_source(path); });
            if (split == arguments.sources.begin()) throw std::invalid_argument(language(msg::cpp_mode));
            cpp_sources.assign(split, arguments.sources.end());
            arguments.sources.erase(split, arguments.sources.end());
#endif
        }
        progress.phase(4, "LOADING", "Reading sources and selecting conditional branches");
        std::vector<input_file> inputs(arguments.sources.size());
        std::vector<std::string_view> sources;
        sources.reserve(inputs.size());
        const auto target = mamba::source_target_for(condition_target(arguments));
        // Dependency sources precede the root and cannot contain C++ files.
        // Definitions belong to their declaring package and #define is file-local.
        auto local = conditions;
        std::size_t package_index = 0, package_end = 0;
        std::vector<mamba::conditional_source> filtered(inputs.size());
        bool conditions_ok = true;
        std::string_view bootstrap_module;
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            if (i == package_end) {
                local = conditions;
                if (package_index < packages.size()) {
                    const auto& package = packages[package_index++];
                    local.insert(package.defines.begin(), package.defines.end());
                    package_end += package.files.size();
                } else {
                    local.insert(root_defines.begin(), root_defines.end());
                    for (auto argument : arguments.defines) mamba::define_option(local, argument, language);
                    package_end = inputs.size();
                }
            }
            inputs[i].path = arguments.sources[i].c_str();
            const auto text = inputs[i].open();
            if (arguments.format && arguments.format->option == "--assemble-bootstrap") {
                // Only the architecture description goes through the Jvav parser.
                bootstrap_module = text;
                sources.emplace_back();
                continue;
            }
            // Keep source indices stable for read errors and diagnostics.
            if (!mamba::source_enabled(text, target)) {
                sources.emplace_back();
                continue;
            }
            auto& selected = filtered[i];
            selected = mamba::select_branches(text, local, language);
            if (!selected.issues.empty()) {
                progress.pause();
                if (!print_conditions(inputs[i].path, text, selected, language, sarif)) conditions_ok = false;
            }
            sources.push_back(selected.masked ? std::string_view(*selected.masked) : text);
        }
        if (!conditions_ok) return EXIT_FAILURE;
        // Keep expanded input alive through every analysis pass and emission.
        const auto transitions = mamba::lower_transitions(sources, arguments.sources);

        progress.phase(7, "IMPORTING", "Resolving imports and native headers");
        const auto cpp_includes = mamba::cpp_headers(arguments.sources, sources, language);
        if (!cpp_includes.empty() && (arguments.gcc || !arguments.native_target.empty() ||
            !arguments.machine.empty() || (arguments.cpp_index && cpp_sources.empty())))
            throw std::invalid_argument(language(msg::cpp_header_host));
        const auto objc_includes = mamba::host_headers(arguments.sources, sources, language, "objc");
        if (!objc_includes.empty() && (arguments.gcc || !arguments.native_target.empty() || !arguments.machine.empty() ||
            arguments.format || arguments.cpp_index || arguments.mode != analysis_mode::none))
            throw std::invalid_argument(language(msg::objc_header_host));
        const bool mixed = !cpp_sources.empty() || !cpp_includes.empty() || !objc_includes.empty();
        // An output path requests a final executable only when no intermediate
        // format was selected. Keep bare source invocations as checks.
        if (!mixed && !arguments.format && arguments.mode == analysis_mode::none &&
            !arguments.output.empty() && arguments.output != "-") {
            if (target == mamba::source_target::provider && !arguments.native_target.ends_with("_freestanding"))
                throw std::invalid_argument(language(msg::llvm_target, arguments.native_target));
            if (mamba::is_windows_target(target) || target == mamba::source_target::uefi) {
                if (arguments.debug) throw std::invalid_argument(language(msg::windows_debug));
                arguments.format = &windows_executable;
            } else {
                arguments.format = &posix_executable;
            }
            if (arguments.optimization == mamba::llvm_optimization::unspecified)
                arguments.optimization = mamba::llvm_optimization::O2;
        }
        if (arguments.format && std::get_if<mamba::llvm_output>(&arguments.format->target) &&
            std::get<mamba::llvm_output>(arguments.format->target) == mamba::llvm_output::windows_driver) {
            if (!mamba::is_windows_target(target) || arguments.crash_dump || arguments.script || arguments.debug ||
                !arguments.test_manifest.empty() || arguments.output == "-") throw std::invalid_argument(language(msg::driver_options));
            if (arguments.optimization == mamba::llvm_optimization::unspecified) arguments.optimization = mamba::llvm_optimization::O2;
        }
        if (arguments.release && arguments.optimization == mamba::llvm_optimization::unspecified &&
            (mixed || (arguments.format && std::holds_alternative<mamba::llvm_output>(arguments.format->target))))
            arguments.optimization = mamba::llvm_optimization::O2;
        check_format(arguments, mixed, language);
#ifdef MAMBA_HAS_LLVM
        std::optional<mamba::cpp::project> cpp;
        mamba::cpp_header_index bindings;
        mamba::objc_bindings objc;
        std::shared_ptr<mamba::cpp_header_environment> cpp_environment;
        std::size_t cpp_binding_file = 0;
        if (mixed) {
            if (!arguments.output.empty()) check_output(arguments, arguments.output, language);
            for (const auto& level : optimizations)
                if (level.level == arguments.optimization) arguments.cpp_flags.emplace_back(level.option);
            if (arguments.debug) arguments.cpp_flags.emplace_back("-g");
            if (arguments.crash_dump) arguments.cpp_flags.emplace_back("-fno-omit-frame-pointer");
            progress.external(8, "IMPORTING", "Preparing foreign source bindings");
            cpp.emplace(language, cpp_sources, arguments.cpp_flags, arguments.output, arguments.gcc, arguments.native_target);
            if (!objc_includes.empty()) {
                const auto environment = mamba::read_objc_headers(objc_includes, arguments.cpp_flags, language);
                objc = mamba::bind_objc_headers(*environment, sources, false);
                if (!arguments.output.empty() && std::filesystem::exists(arguments.output)) {
                    for (const auto& path : objc.declarations.dependencies)
                        if (std::filesystem::equivalent(path, arguments.output)) throw std::invalid_argument(language(msg::overwrite_input));
                }
            }
            if (!cpp_includes.empty()) {
                cpp_environment = mamba::read_cpp_headers(cpp_includes, arguments.cpp_flags, language);
                bindings = mamba::bind_cpp_headers(*cpp_environment, sources, language);
                if (!arguments.output.empty() && std::filesystem::exists(arguments.output)) {
                    for (const auto& path : bindings.declarations.dependencies)
                        if (std::filesystem::equivalent(path, arguments.output)) throw std::invalid_argument(language(msg::overwrite_input));
                }
            }
        }
#endif
        std::filesystem::path default_output;
        if (arguments.format) {
            if (project) {
                default_output = project->name + arguments.format->extension;
            } else {
                default_output = std::filesystem::path(arguments.sources.front()).filename();
                default_output.replace_extension(arguments.format->extension);
            }
            if (arguments.output.empty()) arguments.output = default_output;
            check_output(arguments, arguments.output, language);
        }

        mamba::c_header_calls c_calls;
#ifdef MAMBA_HAS_LLVM
        const auto headers = mamba::c_headers(arguments.sources, sources, language);
        if (headers.empty() && !mixed && !arguments.cpp_flags.empty()) throw std::invalid_argument(language(msg::cpp_mode));
        std::string c_imports;
        if (!headers.empty()) {
            if (arguments.format && !std::holds_alternative<mamba::llvm_output>(arguments.format->target))
                throw std::invalid_argument(language(msg::c_header_mode));
            const auto triple = arguments.native_target.empty() ? "" : mamba::llvm_target_triple(arguments.native_target, language);
            auto index = mamba::read_c_headers(headers, arguments.cpp_flags, triple, language, sources);
            c_imports = std::move(index.source);
            c_calls = std::move(index.calls);
            c_calls.file_index = sources.size();
            inputs.emplace_back().path = "<import C>";
            sources.push_back(c_imports);
        }
        if (!objc_includes.empty()) {
            c_calls.objc_binding_file = sources.size();
            inputs.emplace_back().path = "<import objc>";
            sources.push_back(objc.declarations.source);
        }
        if (!cpp_includes.empty()) {
            cpp_binding_file = sources.size();
            c_calls.cpp_binding_file = cpp_binding_file;
            inputs.emplace_back().path = "<import cpp>";
            sources.push_back(bindings.declarations.source);
        }
#else
        if (!arguments.cpp_flags.empty()) throw std::invalid_argument(language(msg::cpp_mode));
#endif
#ifdef MAMBA_HAS_CLANG
        std::vector<mamba::cpp::source> imports, exports;
        auto append_generated = [&](const std::vector<mamba::cpp::source>& files) {
            for (const auto& file : files) {
                inputs.emplace_back().path = file.path.c_str();
                sources.push_back(file.text);
            }
        };
        if (!cpp_sources.empty()) {
            imports = cpp->imports(sources);
            append_generated(imports);
        }
        const auto input_count = inputs.size();
#endif
        enum class analysis_pass { initial, with_cpp_adapters };
        auto check = [&](analysis_pass pass) -> std::optional<mamba::compilation_context> {
            const bool rebinding = pass == analysis_pass::with_cpp_adapters;
            if (!arguments.test_manifest.empty() && (arguments.format || mixed)) {
                inputs.emplace_back().path = "<test runner>";
                static const auto runner = std::string("import ") + mamba::library_roles::select_test + "\n";
                sources.emplace_back(runner);
            }
            const bool propagate = arguments.native.allocation_failure == "propagate";
            for (const auto& file : mamba::standard_library_for(sources, arguments.machine, target, propagate)) {
                inputs.emplace_back().path = file.path;
                sources.push_back(file.text);
            }
            std::vector<std::string> modules;
            for (const auto& package : packages) modules.insert(modules.end(), package.files.size(), package.name);
            modules.resize(arguments.sources.size(), project ? project->name : std::string{});
            modules.resize(sources.size(), "$std");
            auto analyze = [&](progress_mode mode) {
                if (progress.frontend()) {
                    std::vector<std::string> paths;
                    paths.reserve(inputs.size());
                    for (const auto& input : inputs) paths.emplace_back(input.path);
                    progress.sources(sources, std::move(paths));
                }
                return analyze_with_progress(sources, language, mode, progress, c_calls, modules, propagate);
            };
            auto compilation = analyze(arguments.progress);
#ifdef MAMBA_HAS_LLVM
            if (cpp_environment) {
                const auto program = std::span(sources).first(arguments.sources.size());
                while (mamba::resolve_cpp_calls(*cpp_environment, bindings, compilation, program, language)) {
                    sources[cpp_binding_file] = bindings.declarations.source;
                    compilation = analyze(progress_mode::off);
                }
                if (!rebinding && mamba::cpp_call_errors(bindings).empty() &&
                    std::ranges::none_of(compilation.files, [](const auto& file) {
                        return std::ranges::any_of(mamba::diagnostics_for(file), [](const auto& diagnostic) {
                            return diagnostic.severity == mamba::diagnostic_severity::error;
                        });
                    }) && mamba::prune_cpp_headers(*cpp_environment, bindings, compilation, cpp_binding_file)) {
                    sources[cpp_binding_file] = bindings.declarations.source;
                    compilation = analyze(progress_mode::off);
                }
                for (const auto& issue : mamba::cpp_call_errors(bindings)) {
                    auto& diagnostics = compilation.files[issue.file].binding_diagnostics;
                    std::erase_if(diagnostics, [&](const auto& diagnostic) {
                        return diagnostic.span.offset == issue.offset;
                    });
                    diagnostics.push_back({{issue.offset, issue.length}, issue.message});
                }
            }
#endif
            progress.pause();
            bool success = true;
            for (std::size_t i = 0; i < compilation.files.size(); ++i) {
                const auto& input = inputs[i];
                if (input.read_error) {
                    input.report_read_error(language);
                    success = false;
                    continue;
                }
                // Do not repeat warnings from the first pass or show style
                // suggestions about compiler-generated qualified names.
                if (mixed && (rebinding || i >= arguments.sources.size())) {
                    const auto diagnostics = mamba::diagnostics_for(compilation.files[i]);
                    if (std::ranges::none_of(diagnostics, [](const auto& diagnostic) {
                        return diagnostic.severity == mamba::diagnostic_severity::error;
                    })) continue;
                }
                if (!print_diagnostics(compilation, i, sources, [&](std::size_t j) { return inputs[j].path; }, sarif)) {
                    success = false;
                }
            }
            if (!success) return {};
            progress.phase(50, "CHECKING", "Checking package boundaries and output requirements");
            if (!packages.empty() && !rebinding) check_packages(packages, arguments.sources, sources, compilation, language);
            return compilation;
        };

        // The two versions are never in the same namespace. Keep the shared
        // files mapped once, but resolve each version's library independently.
        // Both compilations may contain views into the original source text.
        input_file alternate;
        std::optional<mamba::compilation_context> baseline;
        if (arguments.mode == analysis_mode::compare) {
            alternate = std::move(inputs[1]);
            const auto text = sources[1];
            inputs.erase(inputs.begin() + 1);
            sources.erase(sources.begin() + 1);
            if (c_calls.file_index > 1) --c_calls.file_index;
            const auto count = inputs.size();
            baseline = check(analysis_pass::initial);
            if (!baseline) return EXIT_FAILURE;
            inputs.resize(count);
            sources.resize(count);
            std::swap(inputs.front(), alternate);
            sources.front() = text;
        }
        auto checked = check(analysis_pass::initial);
#ifdef MAMBA_HAS_CLANG
        if (cpp && arguments.cpp_index) {
            // A renamed C++ function may invalidate its Jvav callers. Publish
            // the new imports so the editor can diagnose those calls.
            if (checked) cpp->exports(*checked);
            const auto index = cpp->editor_index(imports, checked.has_value());
            println(fast_io::mnp::strvw(index));
            return EXIT_SUCCESS;
        }
#endif
        if (!checked) return EXIT_FAILURE;
#ifdef MAMBA_HAS_CLANG
        if (!cpp_sources.empty()) {
            exports = cpp->exports(*checked);
            if (!exports.empty()) {
                // Exception inference and resolved types determine which Jvav
                // functions can be exported. Bind their adapters as ordinary
                // source, preserving the user file indices and library order.
                checked.reset();
                inputs.resize(input_count);
                sources.resize(inputs.size());
                append_generated(exports);
                checked = check(analysis_pass::with_cpp_adapters);
                if (!checked) return EXIT_FAILURE;
            }
        }
#endif
        const auto& compilation = *checked;
        if (codeql) {
            std::vector<mamba::codeql_source> files;
            files.reserve(arguments.sources.size());
            for (std::size_t i = 0; i < arguments.sources.size(); ++i) {
                const auto& mapping = inputs[i].mapping;
                const auto original = mapping.empty() ? std::string_view{} : std::string_view(mapping.data(), mapping.size());
                files.push_back({arguments.sources[i], original, sources[i], transitions.contains(i)});
            }
            codeql->emit(compilation, files);
            return EXIT_SUCCESS;
        }
        if (arguments.mode != analysis_mode::none) {
            auto select = [&](const mamba::compilation_context& version, std::string_view path) {
                bool ambiguous = false;
                const auto found = version.lookup_call(version.files.front().scope, arguments.function, ambiguous);
                if (ambiguous || found == version.functions.end() || (baseline && found->second.file_index != 0))
                    throw std::invalid_argument(language(msg::proof_missing, arguments.function, path));
                return found->second;
            };
            const auto current = select(compilation, inputs.front().path);
            const auto overloads = compilation.function_overloads(current);
            if (!baseline) {
                if (overloads.empty()) return analyze_function(compilation, current, language, sources[current.file_index]);
                int status = EXIT_SUCCESS;
                for (const auto id : overloads)
                    status = std::max(status, analyze_function(compilation, id, language, sources[id.file_index]));
                return status;
            }
            const auto previous = select(*baseline, arguments.sources.front());
            const auto originals = baseline->function_overloads(previous);
            if (overloads.empty() && originals.empty())
                return compare_versions(*baseline, previous, compilation, current, language);
            if (overloads.size() != originals.size()) {
                println(os_c_str(language(msg::proof_unknown)), "  ", os_c_str(language(msg::proof_previous_missing)));
                return 3;
            }
            int status = EXIT_SUCCESS;
            for (const auto id : overloads) {
                println(os_c_str(language(msg::proof_report, analysis_name(compilation, id))));
                const auto original = baseline->corresponding_function(compilation, id);
                if (!original) {
                    println(os_c_str(language(msg::proof_unknown)), "  ", os_c_str(language(msg::proof_previous_missing)));
                    if (!status) status = 3;
                    continue;
                }
                const auto comparison = compare_versions(*baseline, *original, compilation, id, language);
                if (comparison == 2 || !status) status = comparison;
            }
            return status;
        }
        try {
            if (arguments.format && !std::holds_alternative<mamba::llvm_output>(arguments.format->target)) {
                for (std::size_t i = 0; i < compilation.files.size(); ++i) {
                    const auto& attrs = compilation.files[i].native_symbols;
                    if (!attrs.empty()) throw mamba::source_error(i, attrs.begin()->second.site, language(msg::native_attr_backend));
                }
            }
            if (arguments.format) {
                const auto& target = arguments.format->target;
                const auto* managed = std::get_if<mamba::managed_target>(&target);
                const bool native_frames = std::holds_alternative<mamba::llvm_output>(target) &&
                    (std::get<bool>(conditions.at("target.desktop")) || std::get<bool>(conditions.at("target.freestanding")));
                // Wasm checks each reachable body when it binds its frame dispatchers.
                // Unused library declarations need no suspension support on any target.
                if (!native_frames && (!managed || *managed != mamba::managed_target::wasm)) {
                    for (const auto& [name, id] : compilation.functions)
                        if (compilation.module(id.file_index) != "$std" && compilation.function_syntax(id).resumable())
                            throw mamba::source_error(id.file_index, compilation[id].name_span, language(msg::async_backend));
                }
            }
            mamba::llvm_runtime_options runtime{arguments.crash_dump, arguments.script};
            runtime.progress = progress.backend();
            runtime.tune_native = arguments.tune_native;
            runtime.contract_fp = arguments.contract_fp.value_or(false);
            runtime.libraries = runtime_libraries;
            runtime.native = arguments.native;
            mamba::test_suite suite;
            if (!arguments.test_manifest.empty()) {
                std::size_t first = 0;
                for (const auto& package : packages) first += package.files.size();
                progress.phase(50, "DISCOVERING", "Writing test manifest");
                suite = mamba::discover_tests(compilation, sources, first, arguments.sources.size());
                write_image(arguments.test_manifest, boost::json::serialize(suite.manifest));
                runtime.tests = suite.functions;
            }
            if (!arguments.format && !mixed) return EXIT_SUCCESS;
#ifdef MAMBA_HAS_LLVM
            if (cpp) {
                const auto paths = arguments.debug ? std::span<const std::string>(arguments.sources) : std::span<const std::string>{};
                progress.external(51, "COMPILING", "Building native adapters");
                cpp->finish(compilation, arguments.output, arguments.optimization, paths, runtime, bindings.adapter, objc);
                return EXIT_SUCCESS;
            }
            if (!arguments.shader_stage.empty()) {
                const auto entry = arguments.entry.empty() ? "main" : arguments.entry;
                progress.external(55, "CODEGEN", "Compiling Vulkan shader");
                auto image = mamba::emit_spirv(compilation, arguments.shader_stage, entry, arguments.shader_f32, arguments.optimization);
                progress.phase(98, "WRITING", "Writing SPIR-V");
                if (arguments.output == "-") progress.pause();
                write_image(arguments.output, image);
                return EXIT_SUCCESS;
            }
            if (const auto* format = std::get_if<mamba::llvm_output>(&arguments.format->target)) {
                const auto paths = arguments.debug ? std::span<const std::string>(arguments.sources) : std::span<const std::string>{};
                // The editor opts in on the compiler process only. Keep stdout
                // available for the object or IR when the user selects -o -.
                const auto* request = std::getenv("MAMBA_DEBUG_OPTIMIZATIONS");
                std::optional<mamba::llvm_debug_report> report;
                if (arguments.debug && arguments.output != "-" && request && std::string_view(request) == "1")
                    report.emplace();
                mamba::emit_llvm(compilation, *format, arguments.output.string(), arguments.native_target,
                    arguments.cpu_features, arguments.optimization, paths, report ? &*report : nullptr, runtime);
                std::vector<std::string> libraries, frameworks;
                if (*format == mamba::llvm_output::object && arguments.output != "-") {
                    if (const auto* elf = std::getenv("MAMBA_ELF_LIBRARIES"); elf && std::string_view(elf) == "1") {
                        libraries = compilation.native_libraries;
                        if (compilation.has_dynamic_imports) libraries.emplace_back("dl");
                    }
                    if (const auto* macho = std::getenv("MAMBA_MACHO_FRAMEWORKS"); macho && std::string_view(macho) == "1") {
                        for (const auto& library : compilation.native_libraries) {
                            const auto name = mamba::codegen::macho_framework_name(library);
                            if (!name.empty()) frameworks.emplace_back(name);
                        }
                    }
                }
                if (report || !libraries.empty() || !frameworks.empty()) print_build_report(report, libraries, frameworks);
                return EXIT_SUCCESS;
            }
#endif
            std::string image;
            if (!arguments.machine.empty()) {
                const auto format = std::get<machine_output>(arguments.format->target);
                const auto entry = arguments.entry.empty() ? "main" : arguments.entry;
                progress.phase(55, format == machine_output::bootstrap ? "ASSEMBLING" : "CODEGEN", arguments.machine);
                if (format == machine_output::bootstrap) image = mamba::assemble_bootstrap(compilation, bootstrap_module);
                else if (format == machine_output::object)
                    image = mamba::emit_machine_object(compilation, arguments.machine, entry, arguments.cpu_features,
                        std::span(sources).first(arguments.sources.size()));
                else image = mamba::emit_machine(compilation, arguments.machine, entry, arguments.cpu_features);
            } else {
                const auto managed = std::get<mamba::managed_target>(arguments.format->target);
                if (arguments.script && managed == mamba::managed_target::wasm) {
                    // Wasm's i32 also represents references, bools and narrow
                    // integers. Check the source signature before erasing it.
                    if (compilation.overloads.contains("main")) throw std::invalid_argument(language(msg::jvav_entry));
                    if (const auto entry = compilation.find_function("main")) {
                        const auto& signature = std::get<mamba::function_symbol>(compilation[*entry].value);
                        const auto& syntax = compilation.function_syntax(*entry);
                        if (!syntax.body() || syntax.contracts.file_private || !signature.parameters.empty() || !signature.is_noexcept() ||
                            (signature.return_type != mamba::type_symbol::integer && signature.return_type != mamba::type_symbol::void_type))
                            throw mamba::source_error(entry->file_index, compilation[*entry].name_span, language(msg::jvav_entry));
                    }
                }
                const auto& name = arguments.output == "-" ? default_output : arguments.output;
                progress.phase(55, "CODEGEN", arguments.format->option);
                image = mamba::emit_managed(compilation, managed, name.stem().string());
            }
            progress.phase(98, "WRITING", "Writing target image");
            if (arguments.output == "-") progress.pause();
            write_image(arguments.output, image);
        } catch (const mamba::source_error& error) {
            const auto index = error.file_index;
            if (index >= inputs.size()) throw;
            progress.pause();
            print_diagnostic(inputs[index].path, sources[index], compilation.files[index], { error.span, error.what() }, sarif);
            return EXIT_FAILURE;
        } catch (fast_io::error error) {
            progress.pause();
            perrln("mamba: ", os_c_str(language(msg::error)), ": ", os_c_str(language(msg::write_failed, arguments.output.string())), " (", error, ")");
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    }

    int check_sarif(options arguments, const mamba::language_pack& language) {
        // Leave the compiler output empty so -o never requests an executable.
        sarif_report report(std::exchange(arguments.output, {}));
        arguments.progress = progress_mode::off;
        build_progress progress(progress_mode::off, true);
        const auto status = compile(std::move(arguments), language, progress, &report);
        // An input failure with no source error must not publish a clean run.
        if (status != EXIT_SUCCESS && !report.has_errors()) return status;
        try {
            write_image(report.output, std::move(report).serialize());
        } catch (fast_io::error error) {
            perrln("mamba: ", os_c_str(language(msg::error)), ": ", os_c_str(language(msg::write_failed, report.output.string())), " (", error, ")");
            return EXIT_FAILURE;
        }
        return status;
    }
} // namespace

int main(int argc, char* argv[]) try {
    std::setlocale(LC_CTYPE, "");
    auto language = mamba::language_pack::from_environment();
    try {
#ifdef MAMBA_HAS_LLVM
        if (argc > 1) {
            const std::string_view command = argv[1];
            if (command == "--crash-report" || command == "--run-with-crash-dump")
                return mamba::crash_debugger(command == "--crash-report", std::span(argv + 2, argc - 2), language);
        }
#endif
        auto arguments = parse_options(argc, argv, language);
        if (arguments.report == report_format::sarif) return check_sarif(std::move(arguments), language);
        const bool report = arguments.describe || arguments.script_only || arguments.cpp_index ||
            arguments.report == report_format::codeql || arguments.mode != analysis_mode::none;
        build_progress progress(report ? progress_mode::off : arguments.progress, !arguments.format && arguments.output.empty());
        const auto status = compile(std::move(arguments), language, progress);
        progress.finish(status == EXIT_SUCCESS);
        return status;
    } catch (const std::exception& error) {
        perrln("mamba: ", os_c_str(language(msg::error)), ": ", os_c_str(error.what()));
        return EXIT_FAILURE;
    }
} catch (fast_io::error) {
    // No further diagnostic can be written if stderr itself has failed.
    return EXIT_FAILURE;
}
