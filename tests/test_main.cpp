// Tests for the portable layer and for the parts of the platform backends that are
// pure functions. The Linux integration test runs against a stub `systemctl` and a
// temporary STARTUP_ROOT, so it exercises the real install/query/uninstall path
// without touching the host service database.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <thread>
#include <string>
#include <vector>

#include "startup/autostart.h"
#include "startup/commandline.h"
#include "startup/runtime.h"
#include "startup/service.h"
#include "systemd_unit.h"
#include "win_quote.h"

namespace {
    int failures = 0;
    int checks = 0;

    void check(bool condition, const char* expression, const char* file, int line)
    {
        ++checks;
        if(!condition) {
            ++failures;
            std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
        }
    }

#define ARGC(array) static_cast<int>(sizeof(array) / sizeof((array)[0]))

#define CHECK(expression) check(static_cast<bool>(expression), #expression, __FILE__, __LINE__)

    std::string toString(const std::wstring& value)
    {
        auto text = std::string {};
        for(const auto character : value) {
            text += static_cast<char>(character);
        }
        return text;
    }

    void testValidation()
    {
        auto spec = startup::ServiceSpec {};
        spec.name = "ok-name_1.2";
        spec.executable = "/bin/true";
        CHECK(!startup::validate(spec).has_value());

        spec.name = "-leading";
        CHECK(startup::validate(spec).has_value());
        spec.name = "has space";
        CHECK(startup::validate(spec).has_value());
        spec.name = "";
        CHECK(startup::validate(spec).has_value());
        spec.name = std::string(65, 'a');
        CHECK(startup::validate(spec).has_value());

        spec.name = "env";
        spec.environment.emplace_back("BAD=NAME", "x");
        CHECK(startup::validate(spec).has_value());

        auto clean = startup::ServiceSpec {};
        clean.name = "clean";
        clean.executable = "/bin/true";
        clean.displayName = "line\nbreak";
        CHECK(startup::validate(clean).has_value());
        clean.displayName = "ok";
        clean.description = "tab\there";
        CHECK(startup::validate(clean).has_value());
        clean.description = "ok";
        clean.restartDelay = std::chrono::hours(25);
        CHECK(startup::validate(clean).has_value());
        clean.restartDelay = std::chrono::hours(1);
        CHECK(!startup::validate(clean).has_value());
    }

    void testParsing()
    {
        const char* const argv1[] = { "app", "--service", "install", "--config", "/etc/x" };
        auto parsed = startup::parseCommandLine(ARGC(argv1), argv1);
        CHECK(parsed.has_value());
        CHECK(parsed->action == startup::Action::Install);
        CHECK(parsed->passthrough.empty());

        const char* const argv2[] = { "app", "--service=run" };
        CHECK(startup::parseCommandLine(ARGC(argv2), argv2)->action == startup::Action::Run);

        const char* const argv3[] = { "app", "--service", "install", "--", "--config", "/a b" };
        parsed = startup::parseCommandLine(ARGC(argv3), argv3);
        CHECK(parsed.has_value());
        CHECK(parsed->action == startup::Action::Install);
        CHECK(parsed->passthrough.size() == 2);
        CHECK(parsed->passthrough[1] == "/a b");

        // A typo must not become a console run; that would start a second daemon.
        const char* const argv4[] = { "app", "--service", "instal" };
        const auto bad = startup::parseCommandLine(ARGC(argv4), argv4);
        CHECK(!bad.has_value());
        CHECK(bad.error().code == startup::ErrorCode::InvalidArgument);

        const char* const argv5[] = { "app", "--config", "/x" };
        CHECK(startup::parseCommandLine(ARGC(argv5), argv5)->action == startup::Action::Console);

        // The library must not eat application flags that happen to look similar.
        const char* const argv6[] = { "app", "--serviceman", "x" };
        CHECK(startup::parseCommandLine(ARGC(argv6), argv6)->action == startup::Action::Console);

        // `--name` belongs to the library only when a service verb is present.
        const char* const argv7[] = { "app", "--name", "own-flag" };
        const auto own = startup::parseCommandLine(ARGC(argv7), argv7);
        CHECK(own.has_value());
        CHECK(own->name.empty());
        const char* const argv8[] = { "app", "--service", "install", "--name", "svc" };
        const auto named = startup::parseCommandLine(ARGC(argv8), argv8);
        CHECK(named.has_value());
        CHECK(named->name == "svc");

        CHECK(!startup::usage("app").empty());
    }

    void testWindowsQuoting()
    {
        using startup::detail::quoteWindowsArgument;
        // Plain argument stays bare.
        CHECK(toString(quoteWindowsArgument(L"C:\\app.exe")) == "C:\\app.exe");
        // Spaces: quoted.
        CHECK(toString(quoteWindowsArgument(L"C:\\Program Files\\app.exe")) == "\"C:\\Program Files\\app.exe\"");
        // Trailing backslash: doubled so the closing quote is not escaped away.
        CHECK(toString(quoteWindowsArgument(L"C:\\build with space\\")) == "\"C:\\build with space\\\\\"");
        // Embedded quote: 2n+1 backslashes before it.
        CHECK(toString(quoteWindowsArgument(L"a\"b")) == "\"a\\\"b\"");
        // Backslash run before an embedded quote.
        CHECK(toString(quoteWindowsArgument(L"a\\\\\"b")) == "\"a\\\\\\\\\\\"b\"");
        // Empty argument must survive as an empty quoted token.
        CHECK(toString(quoteWindowsArgument(L"")) == "\"\"");
        // Forced quoting, as used for the first token of ImagePath (CWE-428).
        CHECK(toString(quoteWindowsArgument(L"C:\\app.exe", true)) == "\"C:\\app.exe\"");
    }

    void testUnitEscaping()
    {
        using startup::detail::escapeUnitArgument;
        CHECK(escapeUnitArgument("/opt/app") == "\"/opt/app\"");
        // systemd expands $ and % even inside quotes; both must be doubled.
        CHECK(escapeUnitArgument("/opt/$Recycle/100%") == "\"/opt/$$Recycle/100%%\"");
        // A trailing backslash must be doubled against the closing quote.
        CHECK(escapeUnitArgument("C:\\dir\\") == "\"C:\\\\dir\\\\\"");
        // A backslash before an ordinary character must be doubled too.
        CHECK(escapeUnitArgument("C:\\dir\\file") == "\"C:\\\\dir\\\\file\"");
        CHECK(escapeUnitArgument("a b") == "\"a b\"");
        CHECK(escapeUnitArgument("say \"hi\"") == "\"say \\\"hi\\\"\"");
    }

    void testUnitText()
    {
        auto spec = startup::ServiceSpec {};
        spec.name = "demo-service";
        spec.displayName = "Demo Service";
        spec.description = "Moves files\nwith a newline";
        spec.executable = "/opt/My App/bin/demo";
        spec.arguments = { "--service", "run", "--config", "/etc/100%/conf" };
        spec.workingDirectory = "/opt/My App/bin";
        spec.environment.emplace_back("LC_ALL", "C");
        // Environment= performs no $-expansion, so `$` stays literal; `%` is a specifier
        // and must be doubled. ExecStart needs both doubled.
        spec.environment.emplace_back("SHELL_PROMPT", "a$b");
        spec.environment.emplace_back("RATIO", "100%");
        spec.restartDelay = std::chrono::seconds(7);

        const auto text = startup::detail::unitText(spec, 255);
        const auto has = [&text](const std::string& needle) { return text.find(needle) != std::string::npos; };

        CHECK(has("Type=exec\n"));
        CHECK(has("ExecStart=\"/opt/My App/bin/demo\" \"--service\" \"run\" \"--config\" \"/etc/100%%/conf\"\n"));
        CHECK(has("Description=Demo Service\n"));
        CHECK(!has("\nDe\n"));                       // newline in description must be flattened
        CHECK(has("Documentation=local: Moves files with a newline\n"));
        CHECK(has("WorkingDirectory=/opt/My App/bin\n"));
        CHECK(has("Environment=\"LC_ALL=C\"\n"));
        CHECK(has("Environment=\"SHELL_PROMPT=a$b\"\n"));
        CHECK(has("Environment=\"RATIO=100%%\"\n"));
        CHECK(has("Restart=on-failure\n"));
        CHECK(has("RestartSec=7s\n"));
        CHECK(has("StartLimitBurst=5\n"));
        CHECK(has("WantedBy=multi-user.target\n"));
        CHECK(has("After=network.target\n"));

        // Old systemd must not receive Type=exec.
        CHECK(startup::detail::unitText(spec, 239).find("Type=simple\n") != std::string::npos);

        // Restart=never must not emit a RestartSec line.
        spec.restart = startup::RestartPolicy::Never;
        const auto never = startup::detail::unitText(spec, 255);
        CHECK(never.find("Restart=no\n") != std::string::npos);
        CHECK(never.find("RestartSec") == std::string::npos);

        // User scope uses default.target, machine scope uses the configured target.
        spec.account = startup::Account::CurrentUser;
        CHECK(startup::detail::unitText(spec, 255).find("WantedBy=default.target\n") != std::string::npos);
    }

    std::filesystem::path temporaryDirectory()
    {
        auto random = std::random_device {};
        const auto path = std::filesystem::temp_directory_path()
            / ("startup-tests-" + std::to_string(random()) + std::to_string(random()));
        std::filesystem::create_directories(path);
        return path;
    }

#if !defined(_WIN32)
    void writeFile(const std::filesystem::path& path, const std::string& text, bool executable = false)
    {
        std::filesystem::create_directories(path.parent_path());
        auto stream = std::ofstream { path, std::ios::binary | std::ios::trunc };
        stream << text;
        stream.close();
        if(executable) {
            std::filesystem::permissions(path, std::filesystem::perms::owner_all | std::filesystem::perms::group_read
                    | std::filesystem::perms::others_read | std::filesystem::perms::group_exec
                    | std::filesystem::perms::others_exec);
        }
    }

    std::string readFile(const std::filesystem::path& path)
    {
        auto stream = std::ifstream { path };
        return std::string { std::istreambuf_iterator<char> { stream }, std::istreambuf_iterator<char> {} };
    }
#endif

    void testSystemdAnalyzeVerify()
    {
#if !defined(_WIN32)
        if(std::system("command -v systemd-analyze >/dev/null 2>&1") != 0) {
            return; // Not a systemd host; the unit syntax test is skipped, not failed.
        }
        const auto directory = temporaryDirectory();
        auto spec = startup::ServiceSpec {};
        spec.name = "startup-verify";
        spec.displayName = "Startup Verify 100% path";
        spec.description = "Verifies the generated unit parses";
        spec.executable = "/bin/sh";
        spec.arguments = { "--service", "run", "--config", "/etc/100%/conf with space" };
        spec.workingDirectory = directory;
        spec.environment.emplace_back("LC_ALL", "C");
        const auto path = directory / "startup-verify.service";
        writeFile(path, startup::detail::unitText(spec, 255));
        // This is the check that catches a quoting rule that looks right but is not:
        // systemd-analyze parses the file exactly like the manager does.
        const auto quiet = "systemd-analyze verify '" + path.string() + "' >/dev/null 2>&1";
        const auto rc = std::system(quiet.c_str());
        CHECK(rc == 0);
        if(rc != 0) {
            const auto verbose = "systemd-analyze verify '" + path.string() + "'";
            static_cast<void>(std::system(verbose.c_str()));
        }
        std::filesystem::remove_all(directory);
#endif
    }

    void testSystemdLifecycle()
    {
#if !defined(_WIN32)
        const auto root = temporaryDirectory();
        const auto bin = temporaryDirectory();
        const auto log = root / "systemctl.log";
        const auto script = bin / "systemctl";
        // Stub: records every invocation, answers --version and show.
        writeFile(script,
            "#!/bin/sh\n"
            "printf '%s\\n' \"$*\" >> \"$SYSTEMCTL_LOG\"\n"
            "if [ \"$1\" = \"--version\" ]; then echo 'systemd 255'; exit 0; fi\n"
            "for arg in \"$@\"; do\n"
            "  if [ \"$arg\" = \"show\" ]; then\n"
            "    printf 'LoadState=loaded\\nActiveState=active\\nUnitFileState=enabled\\nMainPID=4242\\n'\n"
            "    exit 0\n"
            "  fi\n"
            "done\n"
            "exit 0\n",
            true);

        const auto previousPath = std::getenv("PATH") ? std::getenv("PATH") : "";
        const auto previousRoot = std::getenv("STARTUP_ROOT");
        const auto previousLog = std::getenv("SYSTEMCTL_LOG");
        ::setenv("PATH", (bin.string() + ":" + previousPath).c_str(), 1);
        ::setenv("STARTUP_ROOT", root.c_str(), 1);
        ::setenv("SYSTEMCTL_LOG", log.c_str(), 1);

        {
            auto spec = startup::ServiceSpec {};
            spec.name = "startup-e2e";
            spec.displayName = "Startup E2E";
            spec.executable = root / "bin/demo";
            writeFile(spec.executable, "#!/bin/sh\nexit 0\n", true);
            spec.arguments = { "--service", "run", "--config", "/etc/startup.conf" };

            auto service = startup::Service { spec };
            const auto installed = service.install();
            CHECK(installed.has_value());
            if(!installed) {
                std::fprintf(stderr, "install failed: %s\n", startup::toString(installed.error()).c_str());
            }
            const auto unit = root / "etc/systemd/system/startup-e2e.service";
            CHECK(std::filesystem::exists(unit));
            const auto text = readFile(unit);
            CHECK(text.find("ExecStart=\"" + spec.executable.string() + "\"") != std::string::npos);
            CHECK(text.find("WantedBy=multi-user.target") != std::string::npos);

            const auto calls = readFile(log);
            CHECK(calls.find("daemon-reload") != std::string::npos);
            CHECK(calls.find("enable startup-e2e.service") != std::string::npos);
            CHECK(calls.find("start startup-e2e.service") == std::string::npos);

            const auto status = service.query();
            CHECK(status.has_value());
            if(status) {
                CHECK(status->state == startup::State::Running);
                CHECK(status->pid == 4242);
                CHECK(status->registration == "enabled");
            }
            else {
                std::fprintf(stderr, "query failed: %s\n", startup::toString(status.error()).c_str());
            }

            CHECK(service.start().has_value());
            CHECK(service.stop().has_value());

            // Reinstall with an identical spec must not rewrite the unit (mtime kept).
            const auto stamp = std::filesystem::last_write_time(unit);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            CHECK(service.install().has_value());
            CHECK(std::filesystem::last_write_time(unit) == stamp);

            // A changed spec must rewrite it: that is the upgrade path.
            spec.displayName = "Startup E2E v2";
            auto upgraded = startup::Service { spec };
            CHECK(upgraded.install().has_value());
            CHECK(readFile(unit).find("Description=Startup E2E v2") != std::string::npos);

            // Drop-ins must disappear with the unit.
            writeFile(unit.string() + ".d/override.conf", "[Service]\nEnvironment=OLD=1\n");
            CHECK(service.uninstall().has_value());
            CHECK(!std::filesystem::exists(unit));
            CHECK(!std::filesystem::exists(unit.string() + ".d"));

            // Uninstalling twice is success.
            CHECK(service.uninstall().has_value());

            // Starting something not installed is a clear NotFound, not a systemctl dump.
            const auto missing = service.start();
            CHECK(!missing.has_value());
            CHECK(missing.error().code == startup::ErrorCode::NotFound);
        }

        if(previousRoot) {
            ::setenv("STARTUP_ROOT", previousRoot, 1);
        }
        else {
            ::unsetenv("STARTUP_ROOT");
        }
        ::setenv("PATH", previousPath, 1);
        if(previousLog) {
            ::setenv("SYSTEMCTL_LOG", previousLog, 1);
        }
        else {
            ::unsetenv("SYSTEMCTL_LOG");
        }
        std::filesystem::remove_all(root);
        std::filesystem::remove_all(bin);
#endif
    }

    void testCli()
    {
#if !defined(_WIN32)
        const auto root = temporaryDirectory();
        const auto bin = temporaryDirectory();
        const auto script = bin / "systemctl";
        writeFile(script,
            "#!/bin/sh\n"
            "if [ \"$1\" = \"--version\" ]; then echo 'systemd 255'; exit 0; fi\n"
            "for arg in \"$@\"; do\n"
            "  if [ \"$arg\" = \"show\" ]; then\n"
            "    printf 'LoadState=loaded\\nActiveState=inactive\\nUnitFileState=disabled\\nMainPID=0\\n'\n"
            "    exit 0\n"
            "  fi\n"
            "done\n"
            "exit 0\n",
            true);
        const auto previousPath = std::getenv("PATH") ? std::getenv("PATH") : "";
        const auto previousRoot = std::getenv("STARTUP_ROOT");
        ::setenv("PATH", (bin.string() + ":" + previousPath).c_str(), 1);
        ::setenv("STARTUP_ROOT", root.c_str(), 1);

        auto spec = startup::ServiceSpec {};
        spec.name = "startup-cli";
        spec.executable = "/bin/sh";
        auto bodyCalls = 0;
        const auto body = [&bodyCalls] { ++bodyCalls; return 7; };

        // status: inactive -> 3 (LSB), but the command itself succeeded.
        const char* const statusArgv[] = { "app", "--service", "status" };
        CHECK(startup::runMain(ARGC(statusArgv), statusArgv, spec, body) == 3);

        // Unknown verb: usage error 2, and the body must NOT run (no second daemon).
        const char* const typoArgv[] = { "app", "--service", "instal" };
        CHECK(startup::runMain(ARGC(typoArgv), typoArgv, spec, body) == 2);
        CHECK(bodyCalls == 0);

        // run: the supervised process path, body's exit code is the process code.
        const char* const runArgv[] = { "app", "--service", "run" };
        CHECK(startup::runMain(ARGC(runArgv), runArgv, spec, body) == 7);

        if(previousRoot) {
            ::setenv("STARTUP_ROOT", previousRoot, 1);
        }
        else {
            ::unsetenv("STARTUP_ROOT");
        }
        ::setenv("PATH", previousPath, 1);
        std::filesystem::remove_all(root);
        std::filesystem::remove_all(bin);
#endif
    }

    void testConsoleStop()
    {
#if !defined(_WIN32)
        auto fired = std::atomic<bool> { false };
        CHECK(startup::installConsoleStop([&fired] { fired.store(true); }).has_value());
        // raise() runs the installed handler on this thread; the watcher thread must
        // then invoke the callback outside the handler.
        CHECK(std::raise(SIGTERM) == 0);
        for(int attempt = 0; attempt < 50 && !fired.load(); ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(fired.load());
#endif
    }

    void testDesktopAutostart()
    {
#if !defined(_WIN32)
        const auto root = temporaryDirectory();
        const auto previousRoot = std::getenv("STARTUP_ROOT");
        const auto previousHome = std::getenv("HOME");
        const auto previousConfig = std::getenv("XDG_CONFIG_HOME");
        ::setenv("STARTUP_ROOT", root.c_str(), 1);
        ::setenv("HOME", "/home/startup-test", 1);
        ::unsetenv("XDG_CONFIG_HOME");

        {
            auto spec = startup::AutostartSpec {};
            spec.name = "startup-login-test";
            spec.displayName = "Startup Login Test";
            spec.executable = "/opt/My App/tray";
            spec.arguments = { "--minimized", "100%" };
            spec.icon = "startup";
            spec.gnomeDelaySeconds = 3;

            auto status = startup::isAutostartEnabled(spec);
            CHECK(status.has_value() && !*status);

            CHECK(startup::setAutostartEnabled(spec, true).has_value());
            const auto desktop = root / "home/startup-test/.config/autostart/startup-login-test.desktop";
            CHECK(std::filesystem::exists(desktop));
            const auto text = readFile(desktop);
            CHECK(text.find("Exec=\"/opt/My App/tray\" \"--minimized\" \"100%%\"") != std::string::npos);
            CHECK(text.find("X-GNOME-Autostart-Delay=3") != std::string::npos);
            CHECK(text.find("X-GNOME-Autostart-enabled=true") != std::string::npos);

            status = startup::isAutostartEnabled(spec);
            CHECK(status.has_value() && *status);

            // A stale entry pointing at another binary must read as "not enabled".
            spec.executable = "/opt/Other/tray";
            status = startup::isAutostartEnabled(spec);
            CHECK(status.has_value() && !*status);

            spec.executable = "/opt/My App/tray";
            CHECK(startup::setAutostartEnabled(spec, false).has_value());
            CHECK(!std::filesystem::exists(desktop));
            CHECK(startup::setAutostartEnabled(spec, false).has_value());
        }

        if(previousRoot) {
            ::setenv("STARTUP_ROOT", previousRoot, 1);
        }
        else {
            ::unsetenv("STARTUP_ROOT");
        }
        if(previousHome) {
            ::setenv("HOME", previousHome, 1);
        }
        if(previousConfig) {
            ::setenv("XDG_CONFIG_HOME", previousConfig, 1);
        }
        std::filesystem::remove_all(root);
#endif
    }
}

int main()
{
    testValidation();
    testParsing();
    testWindowsQuoting();
    testUnitEscaping();
    testUnitText();
    testSystemdAnalyzeVerify();
    testSystemdLifecycle();
    testCli();
    testConsoleStop();
    testDesktopAutostart();

    if(failures == 0) {
        std::printf("startup tests: %d checks passed\n", checks);
        return 0;
    }
    std::fprintf(stderr, "startup tests: %d of %d checks failed\n", failures, checks);
    return 1;
}
