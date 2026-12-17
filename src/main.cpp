#include <CLI/CLI.hpp>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>

#include "create_command.hpp"
#include "join_command.hpp"
#include "model_profile_cli.hpp"
#include "process/memory_scope.hpp"

#ifndef SWARM_VERSION
#define SWARM_VERSION "v0.0.1"
#endif

namespace {

std::string argument_mismatch_message(int argc, char** argv, const CLI::ArgumentMismatch& error) {
    bool join_command = false;
    for (int index = 1; index < argc; ++index) {
        if (std::string_view{argv[index]} == "join") {
            join_command = true;
            break;
        }
    }

    const std::string_view message = error.what();
    if (message.find("--model") != std::string_view::npos) {
        return "Параметр --model: не указан путь к файлу модели";
    }
    if (message.find("--memory") != std::string_view::npos) {
        return join_command ? "Параметр --memory: требуется целое число от 1 до 999"
                            : "Параметр --memory: требуется целое число от 2 до 999";
    }
    if (message.find("--port") != std::string_view::npos) {
        return "Параметр --port: требуется целое число от 1024 до 65535";
    }
    if (join_command) {
        return "Параметр адрес роя: ожидается IPv4:порт длиной не более 21 символа";
    }
    return {};
}

}  // namespace

int main(int argc, char** argv) {
    try {
        // Acknowledge a possible systemd-run re-exec before parsing or exiting.
        swarm::process::verify_scope_startup();

        swarm::initiator::CreateCliArguments create_args;
        swarm::neighbor::JoinCliArguments join_args;

        CLI::App app{"Launch large language models on locally connected PCs", "swarm"};
        app.set_version_flag("-v,--version", SWARM_VERSION);
        app.require_subcommand(1);

        const auto& join = swarm::neighbor::add_join_command(app, join_args);
        const auto& create = swarm::initiator::add_create_command(app, create_args);

        swarm::ProfileOptions options;
        auto* profile = app.add_subcommand("model-profile", "Inspect GGUF headers and estimate node RAM (F16 KV)");
        profile->add_option("file", options.file, "GGUF file")->required();
        profile->add_option("--placement", options.placement, "Node placement file; memory parameters in bytes");
        profile->add_option("--context", options.context, "KV context tokens")->check(CLI::PositiveNumber);
        profile->add_flag("--tensors", options.tensors, "Print tensor descriptors");
        profile->add_flag("--header-only", options.header_only, "Inspect without attention/RAM profiling");
        profile->add_flag("--bytes", options.bytes, "Print node table in exact bytes instead of MiB");
        profile->callback([&] { swarm::print_model_profile(options); });

        try {
            app.parse(argc, argv);
        } catch (const CLI::CallForHelp& error) {
            return app.exit(error);
        } catch (const CLI::CallForVersion& error) {
            return app.exit(error);
        } catch (const CLI::ArgumentMismatch& error) {
            const auto message = argument_mismatch_message(argc, argv, error);
            if (!message.empty()) {
                std::cerr << message << '\n';
                return EXIT_FAILURE;
            }
            app.exit(error);
            return EXIT_FAILURE;
        } catch (const CLI::RequiredError& error) {
            if (profile->parsed()) {
                return app.exit(error);
            }
            if (argc > 1) {
                std::cerr << "Неизвестная команда: " << argv[1] << '\n';
                return EXIT_FAILURE;
            }
            app.exit(error);
            return EXIT_FAILURE;
        } catch (const CLI::ParseError& error) {
            app.exit(error);
            return EXIT_FAILURE;
        }

        if (profile->parsed()) {
            return EXIT_SUCCESS;
        }

        if (join.parsed()) {
            return swarm::neighbor::run_join({.address = join_args.address, .memory = join_args.memory});
        }

        if (create.parsed()) {
            return swarm::initiator::run_create(create_args);
        }

        std::cerr << "Неизвестная команда\n";
        return EXIT_FAILURE;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
