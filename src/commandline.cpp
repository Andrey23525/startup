#include "startup/commandline.h"

#include <cstdio>
#include <optional>
#include <string>

#include "backend.h"
#include "startup/runtime.h"
#include "stopwatcher.h"

namespace startup {
    namespace {
        /// @brief Reads `--key value` or `--key=value`, advancing `index`.
        std::optional<std::string> valueOf(int argc, const char* const argv[], int& index,
            const std::string& argument, const std::string& prefix)
        {
            if(argument == prefix) {
                if(index + 1 >= argc) {
                    return std::nullopt;
                }
                return std::string { argv[++index] };
            }
            if(argument.size() > prefix.size() + 1 && argument.starts_with(prefix + "=")) {
                return argument.substr(prefix.size() + 1);
            }
            return std::nullopt;
        }

        std::string lower(std::string text)
        {
            for(auto& character : text) {
                if(character >= 'A' && character <= 'Z') {
                    character = static_cast<char>(character - 'A' + 'a');
                }
            }
            return text;
        }
    }

    std::expected<Invocation, Error> parseCommandLine(int argc, const char* const argv[], std::string_view option)
    {
        auto invocation = Invocation {};
        const auto prefix = std::string { option };
        auto service = false;
        // `--name` is only claimed when a service verb is present: a console
        // application may legitimately have its own `--name` option.
        auto servicePresent = false;
        for(auto index = 1; index < argc; ++index) {
            const auto argument = std::string { argv[index] ? argv[index] : "" };
            if(argument == prefix || argument.starts_with(prefix + "=")) {
                servicePresent = true;
                break;
            }
        }
        for(auto index = 1; index < argc; ++index) {
            const auto argument = std::string { argv[index] ? argv[index] : "" };
            if(argument == "--") {
                for(auto rest = index + 1; rest < argc; ++rest) {
                    if(argv[rest]) {
                        invocation.passthrough.emplace_back(argv[rest]);
                    }
                }
                break;
            }
            if(servicePresent) {
                if(const auto value = valueOf(argc, argv, index, argument, std::string { "--name" })) {
                    invocation.name = *value;
                    continue;
                }
            }
            if(const auto value = valueOf(argc, argv, index, argument, prefix)) {
                service = true;
                const auto verb = lower(*value);
                if(verb == "run") {
                    invocation.action = Action::Run;
                }
                else if(verb == "install") {
                    invocation.action = Action::Install;
                }
                else if(verb == "uninstall" || verb == "remove") {
                    invocation.action = Action::Uninstall;
                }
                else if(verb == "start") {
                    invocation.action = Action::Start;
                }
                else if(verb == "stop") {
                    invocation.action = Action::Stop;
                }
                else if(verb == "restart") {
                    invocation.action = Action::Restart;
                }
                else if(verb == "status") {
                    invocation.action = Action::Status;
                }
                else {
                    // A typo must not silently become a console run: that would start a
                    // second daemon next to the installed one.
                    return std::unexpected { Error::make(ErrorCode::InvalidArgument,
                        "Unknown " + prefix + " verb: " + *value, 0,
                        "expected run, install, uninstall, start, stop, restart or status") };
                }
                continue;
            }
            // The others are the application's own flags; the library ignores them.
        }
        if(!service) {
            invocation.action = Action::Console;
        }
        return invocation;
    }

    std::string usage(std::string_view program, std::string_view option)
    {
        const auto name = std::string { program };
        const auto verb = std::string { option };
        return "Usage: " + name + " [application options]\n"
            "       " + name + " " + verb + " install|uninstall|start|stop|restart|status [-- name...]\n"
            "       " + name + " " + verb + " run\n"
            "\n"
            "Service verbs require the privileges of the configured account (administrator on\n"
            "Windows, root on Linux for a system unit). Pass-through arguments after `--` are\n"
            "stored as the supervised process arguments and appended to the configured ones.\n"
            "`" + verb + " run` is the supervised process entry point and is normally invoked by the\n"
            "service manager, not by a person.\n";
    }

    namespace {
        /// @brief Prints an error the same way for every verb; never throws.
        int report(const Error& error)
        {
            std::fprintf(stderr, "startup: %s\n", toString(error).c_str());
            return 1;
        }

        /// @brief Console process: stop handler plus the engine.
        ///
        /// The watcher thread turns SIGINT/CTRL_C into `onStop`; the engine is expected
        /// to return promptly once that callback has run.
        int runConsole(const std::function<int()>& body, const std::function<void()>& onStop)
        {
            auto channel = StopChannel {};
            if(auto installed = channel.install(); !installed) {
                return report(installed.error());
            }
            auto watcher = detail::StopWatcher {};
            if(onStop) {
                watcher.start(onStop);
            }
            const auto code = body ? body() : 0;
            watcher.stop();
            return code;
        }
    }

    int runMain(int argc, const char* const argv[], ServiceSpec spec,
        const std::function<int()>& body, const std::function<void()>& onStop)
    {
        auto parsed = parseCommandLine(argc, argv);
        if(!parsed) {
            std::fprintf(stderr, "startup: %s\n", toString(parsed.error()).c_str());
            return 2;
        }
        auto invocation = std::move(*parsed);

        // Install-time pass-through: keep the configured arguments, append the extra ones.
        if(invocation.action == Action::Install && !invocation.passthrough.empty()) {
            auto arguments = detail::supervisedArguments(spec);
            for(const auto& token : invocation.passthrough) {
                arguments.push_back(token);
            }
            spec.arguments = std::move(arguments);
        }

        if(!invocation.name.empty()) {
            spec.name = invocation.name;
        }
        auto service = Service { std::move(spec) };

        switch(invocation.action) {
        case Action::Console:
            return runConsole(body, onStop);
        case Action::Run: {
            // runSupervised validates and normalizes the spec, so a hand-written
            // `--service run` with a broken spec fails with a real message instead of
            // starting a process the platform cannot supervise.
            const auto result = runSupervised(service.spec(), body, onStop);
            if(result) {
                return *result;
            }
            if(result.error().code == ErrorCode::Unsupported) {
                // Started by hand. Behave as a console process rather than exiting with
                // "service does not exist"; the message explains the mismatch.
                std::fprintf(stderr, "startup: %s\n", toString(result.error()).c_str());
                return runConsole(body, onStop);
            }
            return report(result.error());
        }
        case Action::Install:
            if(const auto done = service.install(); !done) {
                return report(done.error());
            }
            std::printf("%s: installed\n", service.spec().name.c_str());
            return 0;
        case Action::Uninstall:
            if(const auto done = service.uninstall(); !done) {
                return report(done.error());
            }
            std::printf("%s: uninstalled\n", service.spec().name.c_str());
            return 0;
        case Action::Start:
            if(const auto done = service.start(); !done) {
                return report(done.error());
            }
            std::printf("%s: started\n", service.spec().name.c_str());
            return 0;
        case Action::Stop:
            if(const auto done = service.stop(); !done) {
                return report(done.error());
            }
            std::printf("%s: stopped\n", service.spec().name.c_str());
            return 0;
        case Action::Restart:
            if(const auto done = service.restart(); !done) {
                return report(done.error());
            }
            std::printf("%s: restarted\n", service.spec().name.c_str());
            return 0;
        case Action::Status: {
            const auto status = service.query();
            if(!status) {
                return report(status.error());
            }
            std::printf("%s: %s", service.spec().name.c_str(), toString(status->state));
            if(status->pid != 0) {
                std::printf(" pid=%llu", static_cast<unsigned long long>(status->pid));
            }
            if(!status->registration.empty()) {
                std::printf(" [%s]", status->registration.c_str());
            }
            if(!status->detail.empty()) {
                std::printf(" (%s)", status->detail.c_str());
            }
            std::printf("\n");
            return status->state == State::Running ? 0 : 3; // LSB: 3 = not running
        }
        }
        return 2;
    }
}
