# startup

Кроссплатформенная библиотека (C++23, static или shared) для регистрации приложения
как службы, запускаемой при старте компьютера: Windows Service Control Manager и Linux
systemd. Заменяет самописные платформенные бэкенды вроде `servicehost_windows.cpp` /
`servicehost_posix.cpp` и даёт один API на оба мира.

Библиотека не зависит от Qt, Boost и фреймворков: только стандартная библиотека и
платформенный SDK. Приложение на Qt подключается к ней через тонкий адаптер (см.
`examples/`).

## Что внутри

| Модуль | Заголовок | Назначение |
|---|---|---|
| Служба | `<startup/service.h>` | `ServiceSpec`, `Service`: install / uninstall / start / stop / restart / query |
| CLI-диспетчер | `<startup/commandline.h>` | `--service <verb>`, разбор аргументов, `runMain` |
| Процесс службы | `<startup/runtime.h>` | `StopChannel` (SIGTERM/CTRL_C → кооперативная остановка), `isSupervised` |
| Логин-автозапуск | `<startup/autostart.h>` | per-user автозапуск: `HKCU\...\Run` и `~/.config/autostart/*.desktop` |

Служба и логин-автозапуск — разные продукты. Служба стартует при загрузке без сессии и
требует прав администратора; логин-автозапуск стартует при входе пользователя и прав не
требует. Путать их — типичная ошибка; библиотека разводит их по разным API.

## Установка

```sh
cmake -S . -B build -DSTARTUP_BUILD_TESTS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix /usr/local
```

По умолчанию собирается shared-библиотека (`libstartup.so`, `startup.dll`). Статическая:
`-DBUILD_SHARED_LIBS=OFF` → `libstartup.a` / `startup.lib`. Оба варианта протестированы,
экспорт символов настраивается заголовком `<startup/export.h>`.

В своём `CMakeLists.txt`:

```cmake
find_package(startup 1.0 REQUIRED)
target_link_libraries(app PRIVATE startup::startup)
```

## Минимальный пример

```cpp
#include <startup/commandline.h>
#include <startup/service.h>

int main(int argc, char* argv[])
{
    auto spec = startup::ServiceSpec {};
    spec.name = "demo-service";
    spec.displayName = "Demo Service";
    spec.description = "Moves documents into the archive";
    spec.arguments = { "--service", "run", "--config", "/etc/demo/app.conf" };
    // spec.account = startup::Account::System;   // по умолчанию: загрузка без входа в систему

    return startup::runMain(argc, argv, spec, [&] {
        // движок приложения: должен вернуть код выхода и завершиться после onStop
        return runEngine();
    }, [] {
        // кооперативная остановка: только выставить флаг, без блокировок и join
        requestEngineStop();
    });
}
```

Что получает приложение из коробки:

```
app --service install     # идемпотентно: создать или обновить регистрацию
app --service uninstall   # идемпотентно: остановить, удалить, почистить drop-ins
app --service start|stop|restart
app --service status      # состояние из живого супервизора, код 0/3 как у LSB
app --service run         # точка входа дочернего процесса (его вызывает SCM/systemd)
app                       # обычный консольный запуск, на Windows — с Ctrl+C
```

`--` отделяет аргументы, которые нужно дописать к аргументам службы:

```sh
app --service install -- --config /etc/demo/app.conf
```

## Гарантии

- **Идемпотентность.** `install` — это upsert. Повторный запуск не падает «уже
  существует», а приводит регистрацию к текущему `ServiceSpec` (переписывает ImagePath
  при переезде бинарника — иначе после обновления служба продолжает запускать старый exe).
- **Проверяемый старт.** `start` ждёт реального состояния RUNNING/active, а не только
  кода возврата `StartServiceW`/`systemctl start`. Неудачный старт возвращается как
  ошибка с подсказкой, где смотреть журнал.
- **Коды выхода.** Windows: `ERROR_SERVICE_SPECIFIC_ERROR` + `dwServiceSpecificExitCode`,
  поэтому сбой виден в Event Viewer как 7023 и в `sc query`; Linux: код процесса видит
  systemd (`Result=exit-code`).
- **Остановка.** Обработчики сигналов/консоли не выполняют код приложения: они
  выставляют флаг и событие, прикладной колбэк вызывается на обычном потоке. На POSIX
  используется self-pipe, безопасный в обработчике сигнала.
- **Никаких `*_ALL_ACCESS`.** На Windows каждое действие открывает SCM и службу с
  минимальными правами; `ERROR_ACCESS_DENIED` превращается в «нужны права
  администратора», а не в общий сбой.
- **Нет самодемонизации.** На Linux процесс остаётся foreground-процессом: systemd
  владеет деревом процессов, журналом и перезапуском. Двойной fork под systemd — баг.
- **Остановка достижима.** Для `run` обязателен `onStop`: без него колбэк не вызвать, и
  библиотека не притворяется, что остановка сработает. Колбэк может прийти до окончания
  инициализации движка, поэтому флаг остановки ставится первым.
- **Нет `shell`.** `systemctl` вызывается через `posix_spawn` с массивом аргументов,
  без `sh -c`; имена и пути не проходят повторный разбор оболочкой.
- **Безопасное экранирование.** Windows: алгоритм `CommandLineToArgvW` (закрывающая
  кавычка не съедается хвостовым `\`). Linux: три слоя по отдельности — `systemd.exec`
  quoting (`%%`, `$$`, удвоение `\`), имя юнита, свободные поля.

## Платформы

| | Windows | Linux |
|---|---|---|
| Супервизор | SCM | systemd |
| Область | LocalSystem | system unit (`/etc/systemd/system`) или user unit (`~/.config/systemd/user`) |
| Автозапуск | `SERVICE_AUTO_START` + delayed | `systemctl enable` |
| Перезапуск | failure actions (`ChangeServiceConfig2`) | `Restart=on-failure` + `RestartSec` |
| Описание | `SERVICE_CONFIG_DESCRIPTION` | `Description=` |
| Состояние | `QueryServiceStatusEx` | `systemctl show -p …` |
| Логин-автозапуск | `HKCU\...\Run` | `$XDG_CONFIG_HOME/autostart/*.desktop` |

Ограничения по среде: на Linux требуется systemd (в контейнерах и WSL без systemd
`install` вернёт `Unsupported` с объяснением, а не сделает вид, что установил). В
Flatpak запись systemd-юнита и `.desktop` в `~/.config/autostart` игнорируется песочницей
— для автозапуска нужен `org.freedesktop.portal.Background`; библиотека сообщает об
этом ошибкой `Unsupported`. Постоянные Windows-службы от интерактивного пользователя
требуют сохранённого пароля, поэтому `Account::CurrentUser` на Windows отклоняется с
подсказкой использовать `setAutostartEnabled`.

## Сборка под Windows

Требуется MSVC 2022 (C++23: `std::expected`) или новее, Windows 10+. В CMake
автоматически линкуется `advapi32`. Проверка в этой среде выполнена только для Linux;
Windows-бэкенд собирается в CI (`.github/workflows/ci.yml`).

## Тесты

`tests/test_main.cpp` — обычный исполняемый файл без фреймворков:

- разбор CLI, включая отказ на опечатку (`--service instal` не должен стать вторым демоном);
- валидация `ServiceSpec`, включая инъекцию в `After=`/`WantedBy=`/`User=`;
- Windows-квотирование (в том числе хвостовой `\` и встроенная кавычка);
- экранирование systemd (`%%`, `$$`, `\\`) — оба слоя;
- текст юнита: `Type=exec`/`Type=simple`, `Restart=*`, `WantedBy`, отсутствие кавычек
  вокруг `WorkingDirectory=` (systemd 262 не снимает их — проверено);
- сквозной CLI-прогон `runMain`: `status` → 3, опечатка в глаголе → 2 без запуска
  второго демона, `run` → код выхода движка;
- обработчик остановки: `SIGTERM` доходит до колбэка через поток-наблюдатель;
- интеграционный прогон install → query → start → stop → uninstall против заглушки
  `systemctl` и временного `STARTUP_ROOT`, без касания служб хоста;
- `systemd-analyze verify` на сгенерированном юните, если он есть в системе;
- `.desktop` автозапуска: запись, чтение, устаревшая запись, удаление.

`STARTUP_ROOT` — тестовый префикс (аналог `DESTDIR`). Он компилируется только при
`-DSTARTUP_BUILD_TESTS=ON`: production-сборка его переменную окружения игнорирует, чтобы
установщик службы нельзя было перенаправить через env.

## Документы

- [`DESIGN.md`](DESIGN.md) — разбор задачи глазами людей, которые решали её десятилетиями:
  что они предлагают, какие ошибки уже собраны, и как эти выводы отражены в коде.
- [`examples/embedded-cli-adapter.cpp`](examples/embedded-cli-adapter.cpp) — как заменить
  самописные платформенные бэкенды одним адаптером поверх библиотеки.
