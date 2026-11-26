# Дизайн: служба при старте компьютера, Windows + Linux

Документ отвечает на три вопроса: что именно было не так в двух заменяемых файлах; что
предлагают люди, которые решали эту задачу десятилетиями; и как эти выводы превратились
в конкретный API и код этой библиотеки.

---

## 1. Что заменяется и почему одного «общего» файла мало

Исходная система содержала два самописных платформенных бэкенда:

| Файл | Что делал | Контракт |
|---|---|---|
| `servicehost_windows.cpp` | SCM: `CreateService`/`OpenService`/`StartServiceW`/`DeleteService`, `StartServiceCtrlDispatcherW`, control handler, console handler | `dispatchService`, `installConsoleHandler` |
| `servicehost_posix.cpp` | запись `/etc/systemd/system/<name>.service`, `systemctl daemon-reload/enable/start/stop`, `SIGINT`/`SIGTERM` | те же две функции |

Оба файла решали **одну** задачу: «сделать процесс долгоживущим, запускаемым без
человека». Общего кода в них не было вообще: разъезжались имена юнита, набор действий,
поведение при повторной установке, коды возврата. Первый же рефакторинг показал, что
платформенная разница — это не «две реализации одной функции», а **два разных набора
политик** (идемпотентность, состояние, права, экранирование, перезапуск). Поэтому
библиотека выносит политику в общий слой (`ServiceSpec`, `Service`, CLI), а бэкенду
оставляет только вызовы супервизора.

### 1.1. Дефекты, найденные в заменяемых файлах

Это не стилистика: каждый пункт — воспроизводимый отказ в продакшене.

Windows (`servicehost_windows.cpp`):

1. `CreateServiceW` вызывается всегда. Если служба уже есть — `ERROR_SERVICE_EXISTS`,
   установка падает; обновление бинарника не переписывает ImagePath, и служба
   продолжает запускать старый exe (ровно та же болезнь, что в
   [kardianos/service](https://github.com/kardianos/service) и [WinSW #104](https://github.com/winsw/winsw/issues/104)).
2. `SC_MANAGER_ALL_ACCESS` / `SERVICE_ALL_ACCESS` — права шире необходимых; никакой
   диагностики «не хватает прав», только сырой Win32-код.
3. `quoted()` экранирует `"` как `\"`, но не учитывает серии `\`: путь, оканчивающийся
   на `\`, съедает закрывающую кавычку, аргументы склеиваются. Неэкранированный путь в
   ImagePath — это [CWE-428](https://cwe.mitre.org/data/definitions/428.html)
   (Windows попробует `C:\Program.exe`).
4. `dwCheckPoint` всегда `1` при `dwWaitHint = 30000`: SCM не видит прогресса и по
   истечении hint может счесть старт зависшим
   ([SERVICE_STATUS](https://learn.microsoft.com/en-us/windows/win32/api/winsvc/ns-winsvc-service_status)).
5. `SERVICE_STOPPED` всегда репортится с `NO_ERROR`: реальный код выхода теряется, Event
   Viewer не пишет 7023, `sc query` не отличает штатную остановку от падения.
6. Control handler вызывает `std::function` на потоке SCM — приложение получает
   возможность заблокировать обработчик (лимит 30 с) вместо того, чтобы только
   выставить событие.
7. Нет failure actions: упавшая служба остаётся мёртвой до ручного вмешательства.
8. Нет delayed auto-start: служба встаёт в критический путь загрузки.
9. `--service run` из консоли даёт 1063 с невнятным текстом вместо осмысленного отказа.
10. Uninstall не обрабатывает `ERROR_SERVICE_MARKED_FOR_DELETE` и `START_PENDING`, спит
    фиксированные 10 с вместо ожидания состояния.

POSIX (`servicehost_posix.cpp`):

1. Всегда пишет в `/etc/systemd/system` — только root, без user-режима и без подсказки.
2. `ExecStart="%1" … "%3"` — systemd **не** снимает кавычки для `%`: `%` в пути
   трактуется как спецификатор, `$` — как подстановка переменной, одиночный `\` — как
   начало C-escape. Путь `/opt/My App/100%` ломает юнит.
3. `Description=` зашит в платформенный слой; `WorkingDirectory=` нет — относительные пути
   конфигурации разрешаются от `/`.
4. `Restart=on-failure` с дефолтным `RestartSec=100ms` и без `StartLimit*`: падающий
   процесс устраивает шторм перезапусков.
5. Нет проверки наличия systemd (контейнер, WSL) — ошибки `systemctl` вместо диагностики.
6. Uninstall не идемпотентен: если юнита нет, `QFile::remove` даёт ошибку.
7. Нет удаления drop-in каталога `<unit>.d`, нет `reset-failed`.
8. `servicehost.cpp` ставит console handler только в ветке `Run`, а в `Console` — нет:
   Ctrl+C в консольном режиме не останавливает движок кооперативно.
9. `Type=simple` (по умолчанию): неверный `ExecStart` даёт «active (running)», который
   умирает через миллисекунду, и `systemctl start` возвращает успех.

Вывод: «общий» слой должен владеть **политиками**, а бэкенд — только примитивами
супервизора. Это и есть структура библиотеки.

---

## 2. Кто это решал десятилетиями

### 2.1. Windows: SCM как контракт, а не как набор функций

Первичные источники — [Service Functions](https://learn.microsoft.com/en-us/windows/win32/services/service-functions),
[SERVICE_STATUS](https://learn.microsoft.com/en-us/windows/win32/api/winsvc/ns-winsvc-service_status),
[ChangeServiceConfig2](https://learn.microsoft.com/en-us/windows/win32/api/winsvc/nf-winsvc-changeserviceconfig2a),
[Service Security and Access Rights](https://learn.microsoft.com/en-us/windows/win32/services/service-security-and-access-rights),
[Delayed Auto-Start](https://learn.microsoft.com/en-us/windows/win32/api/winsvc/ns-winsvc-service_delayed_auto_start_info).

Кто уже обжёгся и что из этого следует:

- **`golang.org/x/sys/windows/svc`** — эталонная реализация на выделенном пакете:
  `Execute` возвращает `(svcSpecific bool, exitCode uint32)`, и эти два значения
  превращаются в `ERROR_SERVICE_SPECIFIC_ERROR` + `dwServiceSpecificExitCode`. Отсюда
  правило «STOPPED репортится один раз и с настоящим кодом». `svc.IsWindowsService`
  различает «запущен SCM» и «запущен человеком» — отсюда fallback в консольный режим,
  а не fatal 1063.
- **`kardianos/service`** (Go, самая распространённая кросс-платформенная обёртка) — взял
  правильную структуру (`Interface Start/Stop`, `Service Install/Uninstall/Start/Stop/
  Status`, `System.New/Interactive`), но его баги стали учебником:
  [CreateService не обновляет конфигурацию](https://github.com/kardianos/service/issues/108),
  `StartPending` без checkpoint/wait hint → 1053,
  `stopWait` с `break` внутри `select` (таймаут не срабатывал, [PR #268](https://github.com/kardianos/service/pull/268)),
  `Status()` считает `StartPending` запущенной,
  `Interactive()` OR-ит `SERVICE_INTERACTIVE_PROCESS`, который Microsoft запрещает с Vista.
  Вывод: API удобный, но «спрятать state machine SCM» нельзя — её надо реализовать
  явно.
- **WinSW / NSSM** (обёртки-исполнители, миллионы установок) — их issue-трекеры дали
  два продакшен-урока: (а) сервисный враппер, который переписывает exe при обновлении,
  блокируется открытым Event Viewer (NSSM), (б) «служба уже существует» после частичного
  удаления — обычный сценарий, поэтому install обязан быть upsert.
- **Daniel Colascione, «Everyone quotes command line arguments the wrong way»** — точный
  алгоритм квотирования: 2n `\` перед закрывающей кавычкой, 2n+1 перед встроенной.

Чего бы они потребовали (и что реализовано): upsert вместо create; advancing checkpoint;
STOPPED один раз и с кодом; control handler, который только сигналит; минимальные
access-маски; failure actions; delayed start; ожидание RUNNING/STOPPED с таймаутом;
delete-pending как отдельное состояние.

### 2.2. Linux: systemd — это не init-скрипт

Первичные источники — [daemon(7)](https://man7.org/linux/man-pages/man7/daemon.7.html),
[systemd.service(5)](https://www.freedesktop.org/software/systemd/man/latest/systemd.service.html),
[systemd.exec(5)](https://www.freedesktop.org/software/systemd/man/latest/systemd.exec.html),
[systemd.unit(5)](https://www.freedesktop.org/software/systemd/man/latest/systemd.unit.html),
[freedesktop autostart spec](https://specifications.freedesktop.org/autostart-spec/latest/).

- **Lennart Poettering / `daemon(7)`** сформулировал главный сдвиг: double fork, `setsid`,
  закрытие stdio, `chdir("/")` и pid-файлы — это SysV-ритуал, который под systemd
  **вредит** (ломает мониторинг cgroup, журнал, передачу дескрипторов, `Restart=`).
  Правильная модель: один foreground-процесс, логи в stderr/journal, `SIGTERM` — штатная
  остановка, `SIGHUP` — перезагрузка конфигурации.
- **Эволюция `Type=`**: `forking` (не рекомендуется) → `simple` (старт успешен даже при
  отсутствующем бинарнике) → `exec` (systemd 240, 2018: ждёт `execve`, отдаёт
  `203/EXEC`) → `notify` (ждёт `READY=1`, даёт `WatchdogSec`). В библиотеке
  `Type=exec`, если `systemctl --version >= 240`, иначе `Type=simple`: RHEL 8 (systemd
  239) всё ещё в строю, и генерировать непарсящийся юнит нельзя. `notify` не
  используется: он требует `sd_notify` в приложении, а библиотека не должна заставлять
  приложение линковаться с libsystemd.
- **Три слоя экранирования, которые нельзя смешивать**: значение юнита (C-escape,
  кавычки), имя юнита (`systemd-escape`, `\xNN`), и подстановки (`%%` для `%`, `$$` для
  `$`, которые работают **и внутри кавычек**). `WorkingDirectory=` при этом кавычки не
  снимает: проверено на systemd 262 — `WorkingDirectory="/tmp"` даёт
  `path is not absolute`, а `WorkingDirectory=/tmp/dir with space` работает.
- **`systemctl is-active`/`is-enabled` — не API.** Текстовый вывод и LSB-коды не
  различают «не установлено» и «неактивно»; эту ошибку собрали
  [kardianos #201](https://github.com/kardianos/service/issues/201) и
  [#334](https://github.com/kardianos/service/issues/334). Машинные данные —
  `systemctl show -p LoadState,ActiveState,UnitFileState,MainPID`.
- **`/etc/systemd/system` — территория администратора.** Опыт gitlab-runner и
  [kardianos #259](https://github.com/kardianos/service/issues/259): приложение не должно
  писать туда, куда пишет пакетный менеджер; локальные правки — только drop-in
  `*.d/*.conf`. Библиотека — не пакетный менеджер: она ставит юнит в `/etc` (это
  осознанный компромисс, см. §7), но удаляет drop-ins вместе с юнитом и не переписывает
  неизменённый файл (сравнение перед записью), чтобы не гонять `daemon-reload` зря.
- **Перезапуск и лимиты.** `Restart=on-failure` + `RestartSec` **меньше**
  `StartLimitIntervalSec`, иначе лимит никогда не срабатывает и получается вечный цикл.
  `StartLimitIntervalSec`/`StartLimitBurst` живут в `[Unit]` (в `[Service]` — только
  устаревший алиас). Библиотека ставит 300 с / 5 попыток.
- **`network.target` — не барьер.** Он пассивный; если сервису реально нужна сеть —
  `Wants=` + `After=network-online.target`. Библиотека добавляет `Wants=`, только если
  вызывающий явно положил `network-online.target` в `after`.
- **Rust `auto-launch`, Electron `node-auto-launch`, Python `python-daemon`** — те же
  грабли на других языках: XDG-часть с корректным `%%`, но systemd-часть с
  `args.join(" ")` без экранирования и без `daemon-reload`; `python-daemon` реализует
  PEP 3143, то есть ровно тот double fork, который `daemon(7)` просит не делать.

### 2.3. Эволюция взглядов в одной таблице

| Раньше (и до сих пор в самописных обёртках) | Боль | Современное правило | Где в коде |
|---|---|---|---|
| `CreateService` один раз | не обновляется ImagePath, «уже существует» | upsert: open → change config → create | `backend_windows.cpp: install()` |
| checkpoint = 1 | 1053 на медленном старте | ++checkpoint с waitHint | `ServiceContext::report` |
| STOPPED с `NO_ERROR` | падение неотличимо от остановки | `ERROR_SERVICE_SPECIFIC_ERROR` | там же |
| код приложения в handler | зависший handler, дедлок | handler = event + flag, код на потоке-наблюдателе | `StopChannel`, `StopWatcher` |
| `*_ALL_ACCESS` | нет диагностики прав | минимальные маски + AccessDenied | `openService`/`openManager` |
| `fork()/setsid` | журнал и `Restart=` разваливаются | foreground | `backend_systemd.cpp: run()` |
| `Type=simple` | «active», но мёртв | `Type=exec` при systemd ≥ 240 | `unitText` |
| `"%1"` в ExecStart | `%`, `$`, `\` ломают юнит | три слоя экранирования | `escapeUnitArgument` |
| `is-active` парсинг | не отличает not-found | `systemctl show` | `query()` |
| перезапись юнита всегда | churn, гонки с админом | сравнить → писать только при изменении | `install()` |
| нет failure actions | упавшая служба мёртвая | SC_ACTION_RESTART + delayed start | `configure()` |
| нет лимитов рестарта | шторм перезапусков | `RestartSec < StartLimitIntervalSec` | `unitText` |
| install = create | неидемпотентность | upsert/uninstall идемпотентны | `Service` |

---

## 3. Что бы они предложили для нашей задачи

Если спросить этих людей «у меня Windows и Linux, надо запускать службу при старте,
вот два самописных файла», ответ будет один и тот же по структуре:

1. **Один декларативный спекулятор и один набор глаголов.** `install/uninstall/start/
   stop/status/run`. Не `dispatchService` с платформенной веткой.
2. **Политику — в общий слой, примитивы — в бэкенд.** Идемпотентность, ожидание
   состояния, коды выхода, экранирование, автозапуск — общие решения с платформенными
   вариациями, а не «два файла, которые делают разное».
3. **Не прятать состояния супервизора.** `Status` — из живого супервизора, не из
   pid-файла и не из памяти процесса.
4. **Не демонизировать и не запускать шелл.** На Linux — foreground, на обеих ОС —
   прямой `exec`/`ImagePath` без `sh -c`.
5. **Разделить «служба» и «логин-автозапуск».** Первая — boot, SYSTEM/root, без сессии;
   второй — вход пользователя, HKCU/`~/.config/autostart`, без прав.
6. **Ошибки как данные.** Классифицированный `ErrorCode` + сообщение + подсказка + native
   код; без исключений и без «вернуть -1».
7. **Проверка там, где её можно автоматизировать.** `systemd-analyze verify` на
   сгенерированном юните, тесты квотирования, интеграционный прогон против заглушки
   `systemctl`.

Именно эта последовательность и определила API библиотеки.

---

## 4. Архитектура

```
include/startup/          публичный API, без Qt и без платформенных типов
    error.h               ErrorCode + Error { message, hint, nativeCode }
    service.h             ServiceSpec, Service, Status, State, Account, RestartPolicy
    commandline.h         Action, Invocation, parseCommandLine, usage, runMain
    runtime.h             StopChannel, isSupervised
    autostart.h           AutostartSpec, set/isAutostartEnabled
    export.h              STARTUP_API для static/shared

src/                      ядро и бэкенды
    backend.h             внутренний контракт: install/uninstall/start/stop/query/run
    service.cpp           нормализация, валидация, политики, installAndStart с откатом
    commandline.cpp       CLI, runMain, консольный путь
    backend_systemd.cpp   юнит, systemctl, systemd-специфика
    backend_windows.cpp   SCM: upsert, state machine, failure actions
    runtime_posix.cpp     self-pipe + sigaction + StopWatcher
    runtime_windows.cpp   console control handler + event + StopWatcher
    autostart_linux.cpp   .desktop
    autostart_windows.cpp HKCU\...\Run
    process_posix.cpp     posix_spawn + poll + timeout (без шелла)
    systemd_unit.h/.cpp-часть, win_quote.* — чистые функции, тестируемые на Linux
```

Ключевые решения и их причины:

- **Без Qt.** Библиотека должна годиться и для Qt-приложения, и для CLI без Qt. Qt
  подключается адаптером в 40 строк (пример). Заодно исчезает зависимость от версии Qt в
  тестах.
- **`std::expected` (C++23).** Ошибка — значение, а не исключение: установщик службы
  вызывается из кода, где исключения могут быть выключены (`-fno-exceptions`), и из
  обработчиков, где их быть не может.
- **`Service` — значение без состояния.** Всё состояние у супервизора, поэтому два
  процесса всегда видят одно и то же.
- **`runMain`.** Даёт полный CLI и корректный fallback: Windows-процесс, запущенный не
  SCM, продолжает работу в консольном режиме с объяснением, а не падает с 1063.
- **`runSupervised`.** Публичная точка входа для приложений со своим CLI: Windows —
  SCM-диспетчер, Linux — foreground; `Unsupported` означает «запущено не SCM», решение
  о консольном режиме остаётся за приложением.
- **`StopChannel` + `StopWatcher`.** Публичный примитив для event-loop приложения
  (`requested()`, `wakeHandle()`), внутренний наблюдатель, который превращает сигнал в
  обычный поток для колбэка. Обработчик сигнала не делает ничего, кроме `store` и
  `write(2)`.
- **`install` не запускает.** Установщик, который ещё и стартует, прячет ошибки старта в
  логах установки. `installAndStart` — отдельный метод и откатывает **только** то, что
  создал сам (не удаляет существующую рабочую установку из-за неудачного старта новой
  версии).

---

## 5. Windows: принятые решения

- **Upsert.** `OpenService(SERVICE_CHANGE_CONFIG)` → `ChangeServiceConfigW` (тип запуска,
  ImagePath, display name) → `ChangeServiceConfig2` (описание, delayed start, failure
  actions) → и только если службы нет, `CreateServiceW`. `ERROR_SERVICE_MARKED_FOR_DELETE`
  — секунда ожидания и повтор: запись исчезает при закрытии последнего хэндла.
- **Минимальные права.** `SC_MANAGER_CONNECT|SC_MANAGER_CREATE_SERVICE` для установки;
  `SERVICE_START|SERVICE_QUERY_STATUS`, `SERVICE_STOP|SERVICE_QUERY_STATUS`,
  `SERVICE_STOP|DELETE` для глаголов. `ERROR_ACCESS_DENIED` → `AccessDenied` с подсказкой
  про elevation.
- **State machine.** START_PENDING (hint 30 с, checkpoint 1) → RUNNING (checkpoint 0,
  accepted STOP/SHUTDOWN/PRESHUTDOWN) → по возврату движка STOPPED (один раз, после этого
  `statusHandle = nullptr`). `SERVICE_STOP_PENDING` приходит из control handler с
  увеличивающимся checkpoint.
- **Код выхода.** `code != 0` → `ERROR_SERVICE_SPECIFIC_ERROR` +
  `dwServiceSpecificExitCode = code`; это событие 7023 и `sc query`/`sc qc`.
- **Control handler.** Только `report(STOP_PENDING)` + `channel->request()`; прикладной
  колбэк вызывает `StopWatcher` на своём потоке. Лимит 30 с на возврат соблюдается даже
  если приложение останавливается минуту.
- **Failure actions.** Три `SC_ACTION_RESTART` с нарастающей задержкой (delay, 2×, 4×),
  `dwResetPeriod` = сутки, чтобы «перезапускается каждые 10 секунд вечно» не выглядело
  штатной работой. Для `RestartPolicy::Never` действия явно очищаются (`SC_ACTION_NONE`),
  иначе старые настройки продолжают перезапускать службу, которую просили не
  перезапускать.
- **Delayed auto-start** включён по умолчанию: служба не удлиняет критический путь
  загрузки. Явный `StartService` при этом стартует её немедленно.
- **Квотирование** — отдельная чистая функция (`win_quote.cpp`), протестированная на
  Linux: хвостовой `\`, встроенная кавычка, серии `\`, пустой аргумент, принудительные
  кавычки для первого токена ImagePath.
- **Ожидание состояний.** `StartServiceW` возвращается до RUNNING — `start()` ждёт
  RUNNING до 30 с, `stop()` — STOPPED с переданным таймаутом; `ControlService` во время
  START_PENDING даёт 1052, поэтому повтор с паузой (это же было в kardianos #30).

---

## 6. Linux: принятые решения

- **Foreground, без fork.** `run()` только ставит обработчики и вызывает движок.
- **Тип юнита** — `exec` на systemd ≥ 240, иначе `simple` (RHEL 8). `notify` осознанно
  не используется: требует `sd_notify` в приложении.
- **Экранирование.**
  - `ExecStart=` и `Environment=`: двойные кавычки; `\` удваивается всегда (иначе
    `C:\dir` даёт «unknown escape»), `"` → `\"`, `%` → `%%`, `$` → `$$`.
  - `WorkingDirectory=`: **без** кавычек (systemd 262 их не снимает), только `%` → `%%`.
  - `Description=`/`Documentation=`: `%` → `%%`, переводы строк схлопываются.
  - `After=`/`WantedBy=`/`User=`: валидируются по алфавиту имён, чтобы нельзя было
    вставить вторую директиву.
- **Запись.** Временный файл в том же каталоге → `chmod 0644` → `rename`. Если содержимое
  не изменилось, файл не трогается: не гоняем mtime и `daemon-reload`, не воюем с
  пакетным менеджером и SELinux-метками.
- **Установка.** `daemon-reload` → `enable` (или `disable` при `autoStart == false`).
  `enable` не запускает — это осознанно.
- **Удаление.** `disable --now` (ошибка игнорируется: служба могла быть уже остановлена),
  `remove_all(<unit>.d)`, удаление юнита, `daemon-reload`, `reset-failed`. Нет юнита —
  успех.
- **Состояние.** `systemctl show -p LoadState,ActiveState,UnitFileState,MainPID`:
  `LoadState=not-found` → `NotInstalled`; `active/activating/deactivating/failed/inactive`
  → `Running/Starting/Stopping/Failed/Stopped`; `MainPID` → `pid`.
- **Права и область.** `Account::System` требует root (кроме тестового `STARTUP_ROOT`) и
  даёт понятную ошибку; `Account::CurrentUser` пишет user-юнит и требует живой
  `systemctl --user` (иначе `Unsupported`, а не загадочный код 1).
- **Нет systemd / Flatpak.** `Unsupported` с объяснением, что делать.
- **Процессы.** `posix_spawn` без `sh`, свой process group, таймаут убивает группу,
  stderr первых строк попадает в сообщение об ошибке (`systemctl` объясняет причину
  лучше, чем код возврата).

---

## 7. Осознанные компромиссы

| Решение | Почему так | Что было бы «по учебнику» |
|---|---|---|
| Юнит в `/etc/systemd/system` | приложение само ставит себя и само удаляет; один владелец файла | вендорный юнит в `/usr/lib/systemd/system` + пакетный менеджер; для библиотеки без пакета это не работает |
| Перезапись юнита при `install` | `install` — авторитетный рендер спеки, иначе обновление пути не доедет | drop-in для правок администратора; конфликт «кто владеет» решается документацией |
| `Type=exec` при ≥240 | современный systemd даёт честный старт | `notify` + `WatchdogSec` — сильнее, но требует кода в приложении |
| Windows `Account::CurrentUser` → `Unsupported` | нет хранения пароля; служба от интерактивного пользователя не переживает логаут | `CreateService` с паролем и `SeServiceLogonRight` |
| Flatpak → `Unsupported` | портал требует D-Bus-клиент, а библиотека без зависимостей | `org.freedesktop.portal.Background` |
| Нет macOS/launchd | задача — Windows + Linux | `SMAppService` (13+) или `LaunchAgents` |

---

## 8. Миграция существующего приложения

1. Удалить `src/platform/servicehost_windows.cpp` и `src/platform/servicehost_posix.cpp`
   (вместе с `servicehostbackend.h`).
2. Подключить библиотеку: `add_subdirectory(../startup)` или `find_package(startup)` и
   `target_link_libraries(app_platform PRIVATE startup::startup)`.
3. Оставить доменный фасад (его используют `main`/`console`), но реализовать через
   `startup::` — см. `examples/embedded-cli-adapter.cpp`. Там же показано, как
   `application::Failure` собирается из `startup::Error` и как `--config` остаётся
   аргументом приложения, а не платформенного слоя.
4. Предметную специфику убрать из платформенного слоя: имя, описание, аргументы, пути —
   в `ServiceSpec` в composition root (`src/app`), а не в бэкенде.
5. Проверить поведение CLI: `--service run|install|uninstall|start|stop` совместимы;
   `--service <unknown>` теперь ошибка использования (код 2), а не console-запуск.

---

## 9. Проверка

Выполнено в этой среде (Linux, GCC 16, C++23):

- shared и static сборки с `-Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror`;
- 100 проверок в `tests/`, включая сквозной CLI-прогон `runMain` и интеграционный цикл install/query/start/stop/uninstall
  против заглушки `systemctl` и временного `STARTUP_ROOT`;
- `systemd-analyze verify` на сгенерированном юните (systemd 262) — проходит;
- каждый публичный заголовок компилируется отдельно (`-fsyntax-only`);
- `cmake --install` + `find_package(startup)` + сборка внешнего потребителя — работает.

Windows-бэкенд проверен синтаксически: три TU (`backend_windows.cpp`,
`runtime_windows.cpp`, `autostart_windows.cpp`) компилируются `g++ -std=c++23
-fsyntax-only -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror` против заглушки
`windows.h` с сигнатурами из документации Microsoft. Эта проверка поймала два дефекта,
которые Linux-сборка не видела: затенение `requested` методом `StopChannel::requested()`
(жёсткая ошибка компиляции) и вызов `quoteWindowsArgument` без `detail::` в
`autostart_windows.cpp`. Настоящая компиляция с Windows SDK — задача CI
(`.github/workflows/ci.yml`, матрица Windows/Linux).
Не проверено также реальное поведение на живом systemd-хосте (тест использует заглушку,
чтобы не трогать службы машины) и на настоящем SCM.

---

## 10. Что дало ревью

Библиотека прошла независимое ревью (в том числе построчный разбор Windows-бэкенда без
компилятора). Найденное и исправленное — хорошая иллюстрация того, что «работает на
Linux» не значит «правильно»:

- `Environment=` экранировался как `ExecStart=`; systemd не раскрывает `$` в значениях
  окружения, поэтому `a$b` превращался в `a$$b`. Теперь отдельный эскейпер.
- `Description=` собирался из display name без схлопывания переводов строк: `\n[Service]`
  в имени внедрял вторую секцию юнита. Добавлена валидация control-символов.
- `StopWatcher` вычитывал self-pipe, который приложение одновременноpoll-ит через
  `wakeHandle()`: один из потребителей терял событие. Теперь наблюдатель только ждёт
  готовности, не вычитывая.
- Гонка «STOP до инициализации движка» задокументирована как контракт: `onStop` может
  прийти раньше, чем `body` закончил инициализацию.
- `posix_spawn`: `adddup2(x, 1)` + `addclose(x)` при закрытом у родителя stdout убивал
  stdout ребёнка; теперь close пропускается, если дескриптор и есть цель.
- Ожидание EOF после `waitpid` превращало успешный `systemctl` в `Timeout`, если
  внук держал пайп; теперь после reap цикл завершается.
- Windows: `report()`/`statusHandle` не были защищены от гонки с потоком SCM; control
  handler мог обратиться к уже обнулённому handle. Добавлены мьютекс и проверка.
- Windows: uninstall удалял службу, не дождавшись STOPPED, и игнорировал 1052 во время
  START_PENDING; теперь общий `stopService()` с повтором и ожиданием.
- Windows: delayed auto-start выставлялся и для demand-start служб; теперь только для
  auto-start.
- Linux: неудачный `enable` оставлял юнит установленным; добавлен откат для установки,
  созданной этим вызовом. Добавлена проверка существования исполняемого файла.
- Autostart: имя не проверялось, поэтому `name = "/tmp/x"` писал `.desktop` вне каталога
  автозапуска; добавлена валидация имени и однострочных полей.
- `std::filesystem::absolute` (бросающая перегрузка) вызывался в конструкторе `Service`,
  нарушая контракт «методы не бросают»; заменён на версию с `error_code`.

## 11. Что дальше

- macOS/launchd: `SMAppService` (macOS 13+) — отдельный бэкенд, тот же `ServiceSpec`.
- `Type=notify` + `WatchdogSec` (Linux) и `SERVICE_STATUS_PENDING` с прогрессом
  (Windows) — протокол готовности для приложений, которым он нужен.
- Регистрация источника Event Log на Windows (`EventMessageFile`) — чтобы сообщения
  приложения попадали в журнал с человеческим текстом.
- Flatpak-портал `org.freedesktop.portal.Background` за отдельным build-флагом.
- `install` с `--now`/`--start` как отдельный глагол, если понадобится сценарий
  «поставить и сразу запустить одной командой».
