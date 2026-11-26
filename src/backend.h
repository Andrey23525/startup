#pragma once

// Internal contract between the portable Service/CLI layer and one platform backend.
// Nothing here is installed or exported: backends never see the public API and the
// public API never sees a native handle.

#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "startup/error.h"
#include "startup/service.h"

namespace startup::detail {
    /// @brief Arguments of the supervised child: the spec's, or the default verb.
    [[nodiscard]] std::vector<std::string> supervisedArguments(const ServiceSpec& spec);

    /// @brief Builds the absolute launch command: executable plus arguments.
    [[nodiscard]] std::filesystem::path executablePath(const ServiceSpec& spec);

    /// @brief Fills empty spec fields from the running image; never fails.
    [[nodiscard]] ServiceSpec normalize(ServiceSpec spec);

    // --- Backend operations. Each one either fully succeeds or leaves the previous
    // --- registration untouched; none of them throws.

    [[nodiscard]] std::expected<void, Error> install(const ServiceSpec& spec);
    [[nodiscard]] std::expected<void, Error> uninstall(const ServiceSpec& spec);
    [[nodiscard]] std::expected<void, Error> start(const ServiceSpec& spec);
    [[nodiscard]] std::expected<void, Error> stop(const ServiceSpec& spec, std::chrono::milliseconds timeout);
    [[nodiscard]] std::expected<Status, Error> query(const ServiceSpec& spec);

    /// @brief Becomes the supervised process and runs `body`.
    ///
    /// Windows: starts the SCM dispatcher and runs `body` on the service thread.
    /// Linux: runs `body` in the foreground; the supervisor owns the process tree.
    /// A Windows process not started by the SCM reports `Unsupported` so the caller
    /// can fall back to console mode deliberately instead of dying with error 1063.
    [[nodiscard]] std::expected<int, Error> run(const ServiceSpec& spec, const std::function<int()>& body,
        const std::function<void()>& onStop);
}
