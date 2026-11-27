#include "process_posix.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <string_view>

extern char** environ;

namespace startup::detail {
    namespace {
        constexpr std::size_t maxCapture = 64 * 1024;

        void setNonBlocking(int fd)
        {
            const auto flags = ::fcntl(fd, F_GETFL, 0);
            if(flags >= 0) {
                static_cast<void>(::fcntl(fd, F_SETFL, flags | O_NONBLOCK));
            }
        }

        /// @brief Appends a bounded amount of pipe data; marks the first drop.
        void drain(int fd, std::string& sink, bool& closed, bool& truncated)
        {
            char buffer[4096];
            for(;;) {
                const auto count = ::read(fd, buffer, sizeof buffer);
                if(count > 0) {
                    if(sink.size() < maxCapture) {
                        const auto take = std::min<std::size_t>(static_cast<std::size_t>(count),
                            maxCapture - sink.size());
                        sink.append(buffer, take);
                        if(take < static_cast<std::size_t>(count) && !truncated) {
                            truncated = true;
                            sink += "\n[output truncated]\n";
                        }
                    }
                    continue;
                }
                if(count == 0) {
                    closed = true;
                    return;
                }
                if(errno == EAGAIN || errno == EWOULDBLOCK) {
                    return;
                }
                if(errno == EINTR) {
                    continue;
                }
                closed = true;
                return;
            }
        }
    }

    std::expected<ProcessResult, Error> runCommand(const std::vector<std::string>& arguments,
        std::chrono::milliseconds timeout)
    {
        if(arguments.empty()) {
            return std::unexpected { Error::make(ErrorCode::Internal, "Empty command") };
        }
        auto outPipe = std::array<int, 2> { -1, -1 };
        auto errPipe = std::array<int, 2> { -1, -1 };
        if(::pipe2(outPipe.data(), O_CLOEXEC) != 0) {
            return std::unexpected { Error::make(ErrorCode::IoError,
                "Cannot create a pipe: " + std::string { std::strerror(errno) }, errno) };
        }
        if(::pipe2(errPipe.data(), O_CLOEXEC) != 0) {
            const auto code = errno;
            ::close(outPipe[0]);
            ::close(outPipe[1]);
            return std::unexpected { Error::make(ErrorCode::IoError,
                "Cannot create a pipe: " + std::string { std::strerror(code) }, code) };
        }

        // posix_spawn with an explicit file_actions set: the child gets only the two
        // write ends, and no descriptor leak survives into a long-running daemon.
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, outPipe[1], STDOUT_FILENO);
        posix_spawn_file_actions_adddup2(&actions, errPipe[1], STDERR_FILENO);
        // Do not close a descriptor that is now the child's stdout/stderr: when the
        // parent had them closed, pipe2 may hand out fd 1/2 and the close would undo
        // the dup2 (the child would then have no stdout at all).
        const auto closeIfNotTarget = [&actions](int descriptor) {
            if(descriptor != STDOUT_FILENO && descriptor != STDERR_FILENO) {
                posix_spawn_file_actions_addclose(&actions, descriptor);
            }
        };
        closeIfNotTarget(outPipe[0]);
        closeIfNotTarget(errPipe[0]);
        closeIfNotTarget(outPipe[1]);
        closeIfNotTarget(errPipe[1]);

        posix_spawnattr_t attributes;
        posix_spawnattr_init(&attributes);
        // Own process group: a timeout can kill the whole tree, not just the leader.
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
        posix_spawnattr_setpgroup(&attributes, 0);

        auto argv = std::vector<char*> {};
        argv.reserve(arguments.size() + 1);
        for(const auto& argument : arguments) {
            argv.push_back(const_cast<char*>(argument.c_str()));
        }
        argv.push_back(nullptr);

        // posix_spawnp resolves PATH itself; no shell, no quoting rules to get wrong.
        auto pid = pid_t { 0 };
        const auto spawned = ::posix_spawnp(&pid, arguments.front().c_str(), &actions, &attributes,
            argv.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attributes);
        ::close(outPipe[1]);
        ::close(errPipe[1]);
        if(spawned != 0) {
            ::close(outPipe[0]);
            ::close(errPipe[0]);
            return std::unexpected { Error::make(ErrorCode::Unsupported,
                "Cannot execute " + arguments.front() + ": " + std::string { std::strerror(spawned) }, spawned,
                "the host has no " + arguments.front() + " in PATH") };
        }

        setNonBlocking(outPipe[0]);
        setNonBlocking(errPipe[0]);

        auto result = ProcessResult {};
        auto outClosed = false;
        auto errClosed = false;
        auto reaped = false;
        auto status = 0;
        auto timedOut = false;
        auto truncated = false;
        const auto deadline = std::chrono::steady_clock::now() + timeout;

        // One loop, three exit conditions: child reaped, both pipes drained, deadline.
        // 100 ms slices bound the waitpid polling latency without burning CPU.
        for(;;) {
            if(!reaped) {
                const auto waited = ::waitpid(pid, &status, WNOHANG);
                if(waited == pid) {
                    reaped = true;
                }
                else if(waited < 0 && errno != EINTR) {
                    reaped = true;
                    status = 0;
                }
            }
            if(!outClosed) {
                drain(outPipe[0], result.out, outClosed, truncated);
            }
            if(!errClosed) {
                drain(errPipe[0], result.err, errClosed, truncated);
            }
            // Once the child is reaped, its pipes are drained; do not wait for EOF held
            // open by a grandchild, or a successful command would time out.
            if(reaped) {
                break;
            }
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if(remaining.count() <= 0) {
                timedOut = true;
                break;
            }
            auto fds = std::array<pollfd, 2> {
                pollfd { outClosed ? -1 : outPipe[0], POLLIN, 0 },
                pollfd { errClosed ? -1 : errPipe[0], POLLIN, 0 },
            };
            const auto slice = static_cast<int>(std::min<std::int64_t>(remaining.count(), 100));
            if(::poll(fds.data(), fds.size(), slice) < 0 && errno != EINTR) {
                timedOut = true;
                break;
            }
        }

        if(!reaped) {
            static_cast<void>(::kill(-pid, SIGKILL));
            static_cast<void>(::kill(pid, SIGKILL));
            while(::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            timedOut = true;
        }

        // Final drain after the child is gone: the pipes now hold EOF, not data.
        if(!outClosed) {
            drain(outPipe[0], result.out, outClosed, truncated);
        }
        if(!errClosed) {
            drain(errPipe[0], result.err, errClosed, truncated);
        }
        ::close(outPipe[0]);
        ::close(errPipe[0]);

        if(timedOut) {
            return std::unexpected { Error::make(ErrorCode::Timeout,
                arguments.front() + " did not finish in time: " + firstLine(result.err), 0,
                "the service manager may be busy or unreachable") };
        }
        if(WIFEXITED(status)) {
            result.exitCode = WEXITSTATUS(status);
            return result;
        }
        result.exitCode = 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        return result;
    }

    bool commandExists(const std::string& name)
    {
        if(name.find('/') != std::string::npos) {
            return ::access(name.c_str(), X_OK) == 0;
        }
        const auto* path = std::getenv("PATH");
        if(!path) {
            return false;
        }
        auto search = std::string_view { path };
        while(!search.empty()) {
            const auto separator = search.find(':');
            const auto directory = search.substr(0, separator);
            const auto candidate = directory.empty() ? "/" + name : std::string { directory } + "/" + name;
            if(::access(candidate.c_str(), X_OK) == 0) {
                return true;
            }
            if(separator == std::string_view::npos) {
                break;
            }
            search.remove_prefix(separator + 1);
        }
        return false;
    }

    std::string firstLine(const std::string& text)
    {
        const auto begin = text.find_first_not_of("\r\n \t");
        if(begin == std::string::npos) {
            return {};
        }
        const auto end = text.find_first_of("\r\n", begin);
        auto line = text.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        if(line.size() > 500) {
            line.resize(500);
            line += "...";
        }
        return line;
    }
}
