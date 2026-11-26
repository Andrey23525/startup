// Пример: замена самописных платформенных бэкендов одним адаптером поверх startup.
//
// Было: два независимых файла (Win32 SCM и systemd), плюс внутренний контракт и разбор
// CLI. Стало: доменный фасад остаётся (его вызывают main/console), но его тело — этот
// файл. Ни одного платформенного #ifdef, ни Qt-специфики, ни знаний о предметной области.
//
// Не собирается в составе библиотеки: зависит от заголовков приложения. Показан как
// образец миграции.

#include "example/platform/host.h"

#include <startup/commandline.h>
#include <startup/runtime.h>
#include <startup/service.h>

namespace example::platform {
    namespace {
        /// @brief Переводит платформенную ошибку библиотеки в отказ приложения.
        ///
        /// Классификация: Validation — ошибка вызова, повторять бессмысленно;
        /// Unavailable — среда, можно повторить; AccessDenied — нужны права.
        Failure failure(const startup::Error& error)
        {
            auto result = Failure {};
            result.message = QString::fromStdString(startup::toString(error));
            switch(error.code) {
            case startup::ErrorCode::InvalidSpec:
            case startup::ErrorCode::InvalidArgument:
                result.kind = Failure::Kind::Validation;
                break;
            case startup::ErrorCode::AccessDenied:
                result.kind = Failure::Kind::Unavailable;
                break;
            default:
                result.kind = Failure::Kind::Unavailable;
                break;
            }
            result.retryable = result.kind == Failure::Kind::Unavailable
                && error.code != startup::ErrorCode::AccessDenied;
            return result;
        }

        /// @brief Приложение задаёт спеку один раз; платформа её только применяет.
        startup::ServiceSpec serviceSpec(const HostInvocation& invocation)
        {
            auto spec = startup::ServiceSpec {};
            spec.name = invocation.serviceName.toStdString();
            spec.displayName = "Example Daemon";
            spec.description = "Runs the application engine in the background";
            // `--config` — аргумент приложения, а не платформенного слоя: библиотека не
            // знает, что такое конфиг, и не проверяет его существование.
            spec.arguments = { "--service", "run", "--service-name", spec.name };
            if(!invocation.configPath.isEmpty()) {
                spec.arguments.emplace_back("--config");
                spec.arguments.push_back(invocation.configPath.toStdString());
            }
            // Аккаунт и политику перезапуска выбирает приложение, а не бэкенд.
            spec.account = startup::Account::System;
            spec.restart = startup::RestartPolicy::OnFailure;
            spec.restartDelay = std::chrono::seconds(5);
            return spec;
        }
    }

    std::expected<HostInvocation, Failure> ServiceHost::parse(int argc, char* argv[])
    {
        // Разбор позаимствован у библиотеки: одна реализация на обе платформы,
        // `--service <unknown>` — ошибка, а не тихий запуск в консольном режиме.
        const auto parsed = startup::parseCommandLine(argc, argv);
        if(!parsed) {
            return std::unexpected { failure(parsed.error()) };
        }
        auto result = HostInvocation {};
        for(auto index = 1; index < argc; ++index) {
            const auto argument = QString::fromLocal8Bit(argv[index] ? argv[index] : "");
            const auto next = index + 1 < argc ? QString::fromLocal8Bit(argv[index + 1]) : QString {};
            if(argument == QStringLiteral("--service-name") && !next.isEmpty()) {
                result.serviceName = next;
            }
            if(argument == QStringLiteral("--config") && !next.isEmpty()) {
                result.configPath = next;
            }
        }
        switch(parsed->action) {
        case startup::Action::Console: result.action = HostAction::Console; break;
        case startup::Action::Run: result.action = HostAction::Run; break;
        case startup::Action::Install: result.action = HostAction::Install; break;
        case startup::Action::Uninstall: result.action = HostAction::Uninstall; break;
        case startup::Action::Start: result.action = HostAction::Start; break;
        case startup::Action::Stop: result.action = HostAction::Stop; break;
        case startup::Action::Restart: result.action = HostAction::Restart; break;
        case startup::Action::Status: result.action = HostAction::Status; break;
        }
        return result;
    }

    std::expected<int, Failure> ServiceHost::dispatch(const HostInvocation& invocation,
        const std::function<int()>& run, const std::function<void()>& stop)
    {
        if(invocation.action == HostAction::Console) {
            // Консольный путь тоже ставит обработчик остановки: раньше Ctrl+C в
            // консольном режиме не останавливал движок кооперативно.
            auto channel = startup::StopChannel {};
            if(auto installed = channel.install(); !installed) {
                return std::unexpected { failure(installed.error()) };
            }
            return run ? run() : 1;
        }

        auto service = startup::Service { serviceSpec(invocation) };
        if(invocation.action == HostAction::Run) {
            // runSupervised — публичная точка входа: Windows запускает SCM-диспетчер,
            // Linux работает в форграунде. Отказ Unsupported означает «запущено не SCM»,
            // и приложение само решает, продолжаться ли в консольном режиме.
            const auto result = startup::runSupervised(service.spec(), run, stop);
            if(!result) {
                return std::unexpected { failure(result.error()) };
            }
            return *result;
        }
        const auto result = [&]() -> std::expected<void, startup::Error> {
            switch(invocation.action) {
            case HostAction::Install: return service.install();
            case HostAction::Uninstall: return service.uninstall();
            case HostAction::Start: return service.start();
            case HostAction::Stop: return service.stop();
            case HostAction::Restart: return service.restart();
            case HostAction::Status: {
                const auto status = service.query();
                if(!status) {
                    return std::unexpected { status.error() };
                }
                return {};
            }
            default: return {};
            }
        }();
        if(!result) {
            return std::unexpected { failure(result.error()) };
        }
        return 0;
    }

    std::expected<void, Failure> ServiceHost::installConsoleHandler(const std::function<void()>& stop)
    {
        // Один вызов: канал и наблюдатель живут до конца процесса, колбэк вызывается на
        // обычном потоке. Обработчик сигнала ничего не делает, кроме флага и события.
        if(auto installed = startup::installConsoleStop(stop); !installed) {
            return std::unexpected { failure(installed.error()) };
        }
        return {};
    }
}
