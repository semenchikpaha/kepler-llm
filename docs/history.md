## 2026-12-31 — §15.5 п.3: tabs.state и .run.lock во владении демона (срез 4)

- `tabs.state` добавлен в core `chat_sidecars.c/h` (`chat_tabs_state_path`:
  `KEPLER_TABS_DIR` или каталог сессий) и в разрешённые sidecars сервера
  (точный путь, лимит 16 МБ); `session_tabs_file` делегирует core-функции.
  Blob-хелперы `chat_state_blob_read/write_ex` получили out-параметр
  `not_owner`; при чужом главном журнале sidecar-прокси откатывается на
  локальный файл (как обычные `slog_*`), а ошибка демона остаётся отказом.
- `tab_first_user` в `src/session_tabs.c` переведён на `slog_scan_file_ex`
  с остановкой на первой не-boundary записи, поэтому подписи вкладок
  зашифрованного главного журнала читаются через демон без passphrase.
  `cap`-память и UTF-8-обрезка сохранены в `tab_label_collapse`.
- `tools/chat_async.c`: `queue_save/queue_load` переведены с прямого
  `kl_atrest_*` на `slog_sidecar_write/read/remove` (очередь вкладки в
  зашифрованном режиме без passphrase у клиента).
- `.run.lock` главного журнала теперь арендуется у демона: операции
  `lock_try` (`pid` + `start_id`), `lock_transfer` и `lock_release`,
  токен-аренда, проверка liveness/start-id на каждом poll и снятие
  мёртвых аренд; файл блокирует сам демон через `kl_file_lock`.
  `session_lock_try` использует демон для главного журнала (остальные
  журналы — локальный `kl_file_lock`), `spawn_detached` передаёт токен
  воркеру через `KEPLER_SESSION_LOCK_REMOTE`, `chat_tabs.c` усыновляет
  аренду (`session_lock_adopt_remote`); локальный путь через
  `KEPLER_SESSION_LOCK_FD` сохранён.
- `daemon_unlock_atrest` в `tools/schedule_cli.c` проверяет и зашифрованный
  `tabs.state` при старте демона.
- Тест `tests/test_daemon_chat_state`: tabs.state roundtrip и шифрование
  через демон без passphrase, подпись вкладки по зашифрованному журналу,
  аренда/занятость/освобождение `.run.lock` и reap аренды упавшего
  воркера, аренда в зашифрованном режиме. `make test-fast` 106/106,
  strict syntax-check, `git diff --check`.

## 2026-12-31 — fix: прокси sidecars вынесен в core `chat_sidecars.c`

- `src/runtime_snap.c` входит в `SRC_MODEL` (libkepler и `tools/serve`,
  `tools/bench`, `tools/vision_probe`, MinGW/MSVC), а `slog_sidecar_*` жили
  во frontend-модуле `session_log.c`; из-за этого сборка baseline/Windows
  падала на линковке `tools/serve`, `tools/bench`, `tools/vision_probe`
  (`undefined reference to slog_sidecar_write/read`).
- Добавлены `include/chat_sidecars.h` и `src/chat_sidecars.c` в `SRC_CORE`:
  `chat_main_journal_path`, общий флаг local-mode, `chat_sidecar_read/write/remove`
  (прокси через сокет демона с fallback на прямой `kl_atrest_*`).
  `slog_sidecar_*`/`slog_main_path`/`slog_set_local_mode` в `session_log.c`
  стали тонкими обёртками, `runtime_snap.c` использует core-функции.
- Проверено: `make all` (все инструменты, включая serve/bench/vision_probe),
  `make lib`, `make test-fast` 106/106, strict syntax-check, `git diff --check`.

## 2026-12-31 — §15.5 п.3: сканирование и чтение по смещению через демон (срез 3)

- Протокол и сервер: `journal_scan` (потоковый ответ — по JSON-строке на
  запись с `index/role/text/ts/off/person/tool`, в конце `{"ok":true,
  "done":true}`; при обрыве клиента сервер прекращает сканирование) и
  `journal_read_offset` (`off` → поля записи). Добавлен билдер
  `cs_req_journal_offset`; путь по-прежнему только главный журнал.
- `src/session_log.c`: `slog_scan_file*` и `slog_read_offset*` для главного
  журнала идут через демон (клиент без passphrase сканирует и читает
  зашифрованный журнал, `person`/`tool` сохраняются); при недоступном
  демоне — fallback на локальный файл, ошибка демона — отказ. Сервер
  сканирует в local mode, поэтому `session_search` и листинг сессий больше
  не требуют фразы у клиента.
- Тест `tests/test_daemon_chat_state`: `slog_scan_file_ex`/`slog_scan_file`
  (включая раннюю остановку), `slog_read_offset_ex` по смещению записи,
  fallback без демона и зашифрованный журнал без passphrase. `make
  test-fast`, strict syntax-check, `git diff --check`.

## 2026-12-31 — §15.5 п.3: sidecars главного журнала во владении `kepler daemon` (срез 2)

- Протокол `include/chat_state_proto.h` расширен бинарным blob-каналом поверх
  newline-JSON: `sidecar_read` (ответ-строка с `size` + сырые байты на том же
  соединении) и `sidecar_write` (строка с `size` → `ready` → сырые байты →
  финальный JSON), плюс `sidecar_remove`; лимит `.kv` —
  `CHAT_STATE_SIDECAR_MAX` (512 МБ), tab-sidecars — 16 МБ. Добавлены
  `cs_blob_read_at`/`cs_blob_write_at`/`chat_state_blob_read/write`.
- Сервер принимает только точные суффиксы `.kv`, `.queue`, `.park`, `.allow`,
  `.deny` от главного журнала; чужие пути и неизвестные суффиксы отклоняются
  без записи. Чтение/запись идут через `kl_atrest_*` в главном потоке демона,
  буферы затираются; превышение `max`/лимита возвращает `too_large` (клиент
  видит `-2` как у локального at-rest чтения).
- `session_log.h`: `slog_sidecar_read/write/remove` — проксируют sidecars
  главного журнала через демон (клиент без passphrase работает с
  зашифрованными `.kv`/`.queue`/`.park`/`.allow`/`.deny`); при недоступном
  демоне — прямой локальный путь, при ошибке демона — отказ. На них
  переведены `src/runtime_snap.c` (`rt_snapshot_save/load`),
  `tools/chat_resume.c` (`snapshot_forget`), `src/session_tabs.c`
  (`.queue/.park/.allow/.deny`, списки, `lines_write`).
- Тест `tests/test_daemon_chat_state` расширен: tab-sidecars через демон,
  сырой бинарный `.kv` roundtrip и `-2` при превышении `max`, отказы для
  чужих путей/суффиксов, fallback без демона, зашифрованные `.queue`,
  `.allow`, `.deny`, `.kv` при passphrase только в демоне. `make test-fast`
  106/106, strict syntax-check, `git diff --check`.

## 2026-12-31 — §15.5 п.3: журнал чата во владении `kepler daemon` (срез 1)

- Добавлен header-only протокол `include/chat_state_proto.h` (newline-JSON
  через `kl_socket_*`, путь `KEPLER_DAEMON_SOCKET` →
  `$XDG_RUNTIME_DIR/kepler/daemon.sock` → `/tmp/kepler-daemon-<uid>.sock`,
  таймаут ожидания ответа 10 с, лимит строки 16 МБ) и сервер
  `include/daemon_chat_state.h` + `tools/chat_state_server.c` в составе
  `SCHEDULE_CLI_OBJ`. Демон создаёт сокет всегда при старте (права `0600`,
  проверка uid пира `SO_PEERCRED`, отказ перехватить живой сокет),
  обрабатывает запросы в главном потоке и удаляет сокет при выходе.
- Операции API: `ping`, `journal_open/append/count/read/visible_back/
  last_role/peek`, `meta_read/write`, `compact_load/append`; разрешён
  только точный путь главного журнала (`slog_main_path()`), чужие пути
  отклоняются без записи.
- `src/session_log.c` прозрачно проксирует `slog_*` для главного журнала
  через сокет (`slog_set_local_mode`/`slog_refresh` в `session_log.h`).
  Демон включает local mode на процесс и временно вокруг обработчика;
  если сокет недоступен (connect failure) — fallback на прямой файл, если
  демон ответил ошибкой — операция неуспешна без fallback. В первом срезе
  `.kv`-снапшоты, `slog_scan_file*`/`slog_read_offset*` и tab-sidecars
  остаются локальными. `daemon_unlock_atrest` проверяет также главный
  журнал и его `.meta`/`.summary`/`.kv`.
- Тест `tests/test_daemon_chat_state` (POSIX): сокет `0600`, roundtrip
  всех операций (включая большие записи и `slog_each`), общий доступ двух
  клиентов, изоляция путей, fallback без демона, зашифрованный журнал и
  sidecars при passphrase только в демоне, запуск реального
  `./tools/kepler daemon` и отказ без фразы. Обновлены `docs/kepler-cli.md`,
  `tests/suites.json`; `make test-fast`, strict syntax-check, `git diff
  --check`.

## 2026-12-30 — §15.9 срез 5: валидируемая политика датчиков и «руки» модели

- Добавлен `sensor_policy` (`include/sensor_policy.h`, `src/sensor_policy.c`):
  единый `sensors/policy.json` внутри `KEPLER_SENSORS_DIR` под
  `kl_atrest_*` (0600, lock, атомарная запись), schema 1 и секции
  `sentinel`/`deliberator`/`episodes`. Отсутствие файла — дефолты;
  битый JSON, неизвестная schema, NUL/управляющие символы, выход за
  диапазоны и неверная фраза — явные ошибки.
- Sentinel получил таблицу категорий (`SentinelCategoryDef`) и
  override-действия по категориям (маска+массив): `smoke`, `fire`,
  `water`, `fall`, `intrusion` — safety-critical, понизить ниже
  `escalate` нельзя ни через файл, ни через инструмент;
  `sound_anomaly`/`door`/`person`/`motion`/`observation`/`noise`
  переопределяются на `drop`/`record`/`escalate` и применяются в
  `sentinel_evaluate`.
- Agent-инструменты: `sensor_policy_get` (read-only, в `tool_read_only`)
  и `sensor_policy_set` (требует подтверждения) — плоские
  структурированные поля с атомарной валидацией до сохранения,
  `category_actions`/`clear_category_actions`/`reset`; неизвестные
  ключи/значения, недопустимое понижение или пустой запрос отклоняются
  без изменения файла. Число инструментов агента 60 (plan 27),
  облачный промпт 62 функции с gateway-парой.
- `kepler daemon --sensors` загружает `policy.json` для консолидации
  эпизодов, at-rest unlock проверяет `policy.json`; `kepler person
  encrypt|decrypt` конвертирует 13-е хранилище.
- Тесты: `tests/test_sensor_policy` (дефолты, roundtrip, границы,
  safety-инварианты, override в sentinel, at-rest/wrong pass, get/set,
  approval и отказы без записи); обновлены `test_agent_tools`,
  `test_chatd`, `test_person_cli` (13 хранилищ), порог компактного промпта
  `test_chat` — 60 строк ниже 9 КБ. `make test-fast`, строгий
  `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-30 — §14.17: at-rest для хранилищ демона и трёхуровневая схема

- Хранилища `kepler daemon` (`queue/queue.jsonl`, `schedule/schedule.jsonl`,
  `schedule/history.jsonl`) переведены на прозрачный whole-file конверт
  `KEPLER-ATREST-V1` через `kl_atrest_read_file`/`kl_atrest_write_file`:
  plaintext-совместимость сохранена, неверная фраза/повреждение/tamper
  дают явную ошибку, без фразы зашифрованный store не читается и не
  перезаписывается открытым текстом. Лимиты plaintext-размера проверяются
  после расшифровки (конверт больше исходника).
- `agent_queue_convert_atrest`/`agent_schedule_convert_atrest` включены в
  `kepler person encrypt|decrypt`; конвертация идемпотентна и покрывает
  оба файла расписания.
- `kepler daemon` разблокирует at-rest хранилища один раз при старте из
  env/file (systemd credential), до запуска очереди/камеры; plaintext-режим
  не требует фразы. Очередь и расписание пишутся зашифрованными, включая
  результаты фоновых задач и историю напоминаний.
- Зафиксирована трёхуровневая схема обработки датчиков в `PLAN-DRAFT.md
  §15.8`: детекторы/захват (рефлекс) → sentinel (малая модель, фильтр и
  fast-память) → deliberator (большая модель, решение и действие).
- Тесты: `tests/test_atrest` (roundtrip, wrong pass, tamper, миграция
  очереди/расписания), `tests/test_queue_cli` (daemon со
  зашифрованными store, запись остаётся зашифрованной), `tests/test_person_cli`
  (CLI-конвертация 10 хранилищ). `make test-fast`, строгий `-Werror`,
  `git diff --check`.
- Документация: `docs/kepler-cli.md` (at-rest демона), `docs/history.md`,
  `PLAN-DRAFT.md §14.17`.

## 2026-12-30 — §14.16: at-rest шифрование журналов сессий и sidecar-файлов

- Журналы сессий (`chat-*.jsonl`, `chat-main.jsonl`) теперь шифруются
  построчно append-only форматом `KEPLER-ATREST-LINE-V1`: каждая строка —
  самостоятельный конверт с AAD=заголовок строки, случайной `nonce` и
  переиспользованием `salt`/`iter` из шаблона (PBKDF2-ключ кэшируется).
  Байтовые `off[]`, `O_APPEND`, обрезка torn-tail и случайный доступ
  сохранены; plaintext-журналы без фразы работают по-прежнему.
- `SessionLog` кэширует шаблон первой зашифрованной строки, прозрачно
  расшифровывает при чтении/индексации/поиске/компакции и пишет
  зашифрованные строки, если фраза активна или файл уже зашифрован. Без
  фразы зашифрованный журнал не открывается и не принимает plaintext.
- Sidecar-файлы `.meta`, `.summary`, `.queue`, `.park`, `.allow`, `.deny`,
  `tabs.state` и `.kv` переведены на whole-file конверт `KEPLER-ATREST-V1`;
  `.summary` при append переписывается целиком, `.kv` снапшота
  сериализуется в неименованный поток и читается через tmpfile.
- `kepler person encrypt|decrypt` (`slog_convert_atrest`) конвертирует
  `.jsonl` построчно, а sidecar/`.kv` целиком (64 MiB / 512 MiB), включая
  каталог журналов, основной журнал и его sidecar.
- Тесты: `tests/test_atrest.c` (line-конверт, roundtrip журнала и всех
  sidecar, отказ без фразы, неверная фраза, tamper, миграция
  encrypt/decrypt, plaintext-совместимость), `tests/test_snapshot.c`
  (зашифрованный `.kv` снапшота). `make test-fast` 97/97, строгий
  `-Werror`, `git diff --check`.
- Документация: `docs/kepler-cli.md` (at-rest), `PLAN-DRAFT.md §14.16`.

## 2026-12-30 — §14.15: защита журналов сессий от прямого доступа агента

- После §14.13 прямые файловые инструменты всё ещё могли прочитать журналы
  сессий (`~/.local/share/kepler/sessions/chat-*.jsonl`,
  `chat-main.jsonl`, `KLLM_CHAT_LOG_DIR`, `KLLM_CHAT_MAIN_JOURNAL`) и их
  sidecar `.summary`/`.meta`/`.queue`/`.park`/`.allow`/`.kv` в обход
  `session_search`/`session_read`. Теперь `agent_search.c` добавляет в
  sensitive-корни каталог журналов (`slog_default_dir`) и основной журнал с
  sidecar-файлами (`slog_main_path`, новый тип корня `kind=2`: точный файл
  + `<journal>.*` в том же каталоге).
- `read_file`, `list_dir`, `table_query`, `view_image`, `find_files`,
  `search_text`, `check_command` и классификация read-only не читают такие
  пути; рекурсивный обход пропускает их, обычные файлы в том же каталоге
  остаются доступны.
- Тесты: `tests/test_agent_tools.c` (отказ чтения журнала и sidecar,
  `list_dir`, пропуск в `search_text`, обычные файлы, отказ `check_command`
  и классификации). `make test-fast` 97/97, строгий `-Werror`,
  `git diff --check`.
- Документация: `docs/kepler-cli.md` (at-rest), `PLAN-DRAFT.md §14.15`.

## 2026-12-30 — §14.14: `person_lookup` — штатный доступ к профилям персон

- После запрета прямого чтения sensitive-хранилищ модели стал недоступен
  разбор профилей людей из `persons.json` (кроме автоматической строки
  активного говорящего/видимых лиц). Добавлен read-only инструмент
  `person_lookup`: по `name` (id/имя/алиас, поиск через `person_find`)
  возвращает id, имя, роль, статус, алиасы и заметки; без `name` — список
  профилей (`limit` 1..50, по умолчанию 20). Неизвестное имя — явную ошибку
  `person "..." not found`, пустое хранилище — `(empty)`. Доступ идёт только
  через `person_store_load`/API (с прозрачной расшифровкой at-rest), без
  обхода файловых запретов.
- Инструмент read-only: входит в набор `plan` и разрешён без подтверждения
  (как `memory_recall`), ресурс политики `person:<name>`/`person:*`,
  summary `person_lookup(<name>)`/`person_lookup(all)`. Всего инструментов
  агента 58, `plan` 26; обновлены счётчики в `test_chatd`
  (облачный промпт: 60 функций с gateway-парой).
- Тесты: `tests/test_agent_tools.c` (поиск по алиасу с заметками, список,
  точный фильтр, ошибка «not found», read-only/plan, summary/resource).
  `make test-fast` 97/97, строгий `-Werror -fsyntax-only`,
  `git diff --check`.
- Документация: `docs/kepler-cli.md` (таблицы инструментов, описание
  персональной памяти, at-rest), `PLAN-DRAFT.md §14.14`.

## 2026-12-29 — §14.11: права хранилищ и защита от read-only инструментов

- Каталоги `persons/`, `faces/`, `voices/`, `KEPLER_PRESENCE_DIR` создаются
  через `kl_dir_create_p(..., 0700, ...)` вместо `kl_mkdir_p` (0755).
  Существующие чужие каталоги (например, `/tmp`) не пережимаются.
- `kl_atrest_read_file`/`kl_atrest_convert_file` на POSIX ужимают
  найденный plaintext-файл хранилища с ослабленными правами до `0600`
  (`kl_file_mode` + `kl_file_chmod`); Windows-ветка no-op.
- `agent_path_is_sensitive`/`agent_path_reaches_sensitive` (в
  `agent_search.c`, объявлены в `agent_tools_internal.h`): канонические
  пути persons/faces/voices/memory/граф/presence и
  `KEPLER_ATREST_PASSPHRASE_FILE` (с учётом env-override и default
  app-dir; для presence по умолчанию — точные файлы, а не весь app-dir).
- `read_file`, `list_dir`, `table_query`, `view_image` отказывают на
  sensitive-путях; `find_files`/`search_text` отказывают на корне
  хранилища и пропускают sensitive-поддерево при обходе; `agent_check.c`
  отклоняет аргументы-пути, достигающие хранилища. `agent_tool_is_read_only`
  возвращает 0 для sensitive-вызовов, `approve_tool` в `tools/chat_turn.c`
  учитывает per-call read-only для всех локальных инструментов.
- Тесты: `tests/test_atrest.c` (режимы `0700` каталогов и `0600`
  loose-файла), `tests/test_agent_tools.c` (отказ/обход sensitive-путей,
  классификация, обычные файлы по-прежнему доступны). `make test-fast`
  97/97, строгий `-Werror -fsyntax-only`, `git diff --check`.
- Документация: `docs/kepler-cli.md`, `PLAN-DRAFT.md §14.13`.

## 2026-12-29 — at-rest шифрование персональных данных (ChaCha20-Poly1305)

- Новое (2026-12-29, дополнение): парольная фраза подтверждается и в
  голосовом (аудио) канале. `kl_atrest_set_voice_prompt` регистрирует
  speak+listen callback; `kepler chat --hands-free/--mic` подключает его
  (TTS-вопрос + `chat_voice_listen`/ASR), новая фраза произносится дважды
  (совпадение обязательно), разблокировка — один раз. Без аудиоканала
  остаётся no-echo терминал; при недоступности микрофона возможен откат
  на терминал. Защита от рекурсии: распознавание голоса само может
  читать зашифрованную книгу голосов. Тест `test_atrest` (mock voice:
  подтверждение, несовпадение, unlock, env без prompt).

- `include/kl_crypto.h`, `src/kl_crypto.c` (новый, в `SRC_CORE`): локальные
  SHA-256/HMAC/PBKDF2-HMAC-SHA256 и ChaCha20-Poly1305 (RFC 8439) без
  внешних зависимостей; самопроверка по тест-векторам PBKDF2 и RFC 8439.
  Конверт `KEPLER-ATREST-V1` (kdf/iter/salt/nonce/ct, AAD = заголовок),
  PBKDF2 210000 итераций, 16-байтовый salt, 12-байтовый nonce на запись,
  константное сравнение тега, затирание секретов, кэш ключей в процессе.
- Парольная фраза: `KEPLER_ATREST_PASSPHRASE`,
  `KEPLER_ATREST_PASSPHRASE_FILE` (`0600`, иначе отказ) или no-echo
  промпт терминала (POSIX termios / `_getch`, минимум 8 символов); по
  умолчанию хранилища остаются plaintext, при заданной фразе/уже
  зашифрованном файле записи перешифровываются, чтение прозрачно.
- Интеграция: `person_store.c`, `face_profile.c`, `voice_profile.c`,
  `presence.c`, `agent_memory.c` (`memory.jsonl`, `vectors.jsonl`,
  SQLite/плагинный поток), `agent_graph.c`; FILE*-сериализаторы переведены
  на `KlBuf` + атомарную запись через at-rest helpers.
- CLI: `kepler person encrypt|decrypt [--json]` (миграция всех
  персональных файлов и плагинного бэкенда памяти), обновлён help.
- Тесты: `tests/test_atrest.c` (векторы, roundtrip, неверный пароль,
  tamper/truncate/заголовок/KDF, passphrase-file и права, конвертация,
  шифрование person/face/voice/presence); `tests/test_person_cli.c`
  (полная миграция всех 8 файлов, запрет чтения без/с неверной фразой,
  запись в зашифрованную память, decrypt); `tests/test_memory_cli.c`
  (SQLite-плагин: конверт в БД без plaintext, чтение/запись/decrypt).
- Документация: `docs/kepler-cli.md` (команды, формат, модель угроз и
  ограничения), `PLAN-DRAFT.md §14.11`.

## 2026-12-29 — §14.10: table_query читает .xlsx нативно (ZIP/Deflate/XML)

- `src/agent_xlsx.c` (новый): встроенный read-only ридер `.xlsx`/`.xlsm` —
  ZIP (central directory, local headers, CRC32, stored и Deflate, ZIP64
  отклоняется), выбор листа по `sheet` или первого листа через
  `workbook.xml` + `relations`, `sharedStrings.xml` (включая rich-text
  `<r><t>` и сущности), inline-строки, числа/boolean, ячейки по ссылкам
  `r="B3"`; результат — CSV для общего конвейера `table_query`. Лимиты:
  64 МиБ архив/запись, 200000 строк, 256 колонок.
- `src/agent_pdf_read.c`: `zlib_inflate` стал общим `agent_zlib_inflate`
  (сообщения об ошибках уточнены до zlib/Deflate), используется и PDF,
  и xlsx.
- `src/agent_table.c`: `.xlsx`/`.xlsm` распознаются по расширению,
  CSV-результат буферизуется через `tmpfile()`; `format:"xlsx"`;
  добавлен параметр `sheet`; `src/agent_tools_internal.h` и
  `src/agent_tools.c` (schema + вызов) обновлены.
- `Makefile`: `src/agent_xlsx.o` в `AGENT_OBJ`.
- Тесты `tests/test_agent_tools.c`: xlsx из `write_doc` (фильтр/сортировка,
  group-by, выбор листа и список листов при ошибке), отдельный Deflate-
  архив с `sharedStrings`, rich-text, `&amp;` и кириллицей; битый `.xlsx`.
- `docs/kepler-cli.md` и `PLAN-DRAFT.md §14.10`: xlsx-срез отмечен
  реализованным; очередь тяжёлых ingest-запросов остаётся кандидатом.

## 2026-12-29 — §14.10: нативный потоковый table_query для CSV/TSV

- `src/agent_table.c` (новый): read-only запрос к CSV/TSV без внешних
  конвертеров — потоковый разбор с кавычками, `""`, переносами и
  автоопределением разделителя (`,`/`;`/tab/`|`, `.tsv`/`.tab` → tab) и
  заголовка (эвристика + явный `header`), очистка пробелов, `where`
  (`= == != < <= > >= contains startswith endswith`, `&&`/`and`, числа
  численно, кириллица без учёта регистра), `sort`/`desc`, `group_by` +
  `agg` (`count`/`sum`/`avg`/`min`/`max`), `limit`/`offset`, компактный
  JSON с `columns`/`rows`, `parse_errors`/`errors` (грязные строки не
  выбрасываются), `invalid_cells`, `elapsed_ms`, `cells_per_sec`,
  `partial`/`has_more`. Лимиты: 64 МиБ файла, 256 колонок, 4096 байт
  ячейки, 100000 строк/32 МиБ для сортировки/группировки; без них скан
  потоковый. Сортировка/группировка — собственный merge sort без
  глобального состояния.
- `src/agent_tools.c`: инструмент `table_query` (57 у агента, 25 у plan),
  read-only (без подтверждения), summary `table_query(path)`, ресурс
  политики — путь; добавлен в allowlists субагентов research/files/
  camera/devices. `Makefile`: `src/agent_table.o` в `AGENT_OBJ`.
- Тесты `tests/test_agent_tools.c`: авто-заголовок/разделитель, фильтр,
  сортировка, group-by sum, потоковый offset/limit + `has_more`, грязные
  строки/нечисловые ячейки, все-текстовая таблица и явный `header`,
  `.tsv`, ошибки unknown column/limit/missing file.
- `docs/kepler-cli.md`: описание `table_query` и сценария CSV → движок →
  `write_doc` (xlsx/docx/pdf). `PLAN-DRAFT.md §14.10`: отмечен как
  частично реализованный (CSV/TSV; потоковый xlsx — кандидат далее).

## 2026-12-29 — параллельные субагенты: до 4 одновременно, отмена всех, мок на двух агентов

- `src/agent_queue.c`: вместо одиночного `g_subagent_cancel` — 4 слота
  отмены (`used`/`cancel`, мьютекс на acquire/release);
  `agent_queue_cancel_subagent()` помечает все активные слоты; лимит
  одновременных запусков — 4, пятый получает ошибку. `queue_run_impl()`
  принимает `task_cancel`, отмена до старта переводит задачу в терминальную
  (`status=failed`, `error=cancelled by user`, `exit_code=130`), а не
  оставляет `running`.
- `tools/chat_turn.c`: вызовы `run_subagent` одного раунда запускаются в
  рабочих потоках (`SubagentJob`), лимит 4 активных (при переполнении
  join самого старого), финализация после join — UI-карточка, guard/audit,
  task ledger, headless-действия и результат на своём месте; порядок
  результатов соответствует порядку вызовов.
- `src/chat_ui.c`: `Ctrl+D`/stop помечает `CUI_SUB_STOPPING` все активные
  строки `Subagents`, так как отменяются все слоты.
- Промпт/справка инструмента и `docs/kepler-cli.md` описывают параллельный
  запуск до 4 субагентов.
- Проверки: `tests/test_agent_tools` (два мок-агента реально перекрываются
  по времени и возвращают свои отчёты, лимит 4, четыре одновременных
  завершаются), `tests/test_chat_oneshot` (мок-модель за один ответ шлёт
  два `run_subagent`, оба выполняются параллельно и попадают в `actions`),
  `make test-fast`, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-29 — вкладка Subagents: список, отчёт, отмена активного запуска

- `include/chat_ui.h`, `src/chat_ui.c`, `src/chat_ui_internal.h`: состояние
  субагентов в `ChatUI` (`cui_subagent_begin/end/count/status`, до 16
  записей, вытесняются старые завершённые). Статусы
  `running/done/failed/cancelled/stopping`; `id` стабилен для пары begin/end.
- Вкладка `Subagents` панели `Ctrl+B` показывает роль/задачу, значок
  статуса и время; `↑↓` выбирает строку, `Enter` или клик открывает
  раскрываемую карточку с задачей и полным отчётом и закрывает панель,
  `Ctrl+D` помечает выбранный активный запуск как `stopping` и просит
  `agent_queue_cancel_subagent()`. Пустая вкладка показывает
  «No subagents yet».
- `tools/chat_turn.c` регистрирует `run_subagent` в UI до вызова и
  завершает запись после него (конверт `failed`/`cancelled` из ребёнка
  считается неудачей). `src/agent_queue.c`: отдельный флаг отмены
  синхронного субагента наблюдается `q_exec_impl` через явный параметр
  `cancel_flag`; `agent_queue_run_subagent()` сбрасывает его на входе/выходе,
  отменённый дочерний процесс получает `exit_code=130`, а задача остаётся
  терминальной (`status=failed`, `error=cancelled by user`) вместо
  `pending`, чтобы не перезапускаться. `Esc`/`Ctrl+C`/`chat_async_cancel()`
  также выставляют этот флаг.
- Проверки: `tests/test_chat_ui` (begin/end, статусы, Enter/карточка,
  Ctrl+D→stopping→cancelled, лимит 16), `tests/test_agent_tools` (медленный
  ребёнок убивается отменой, конверт с `cancelled by user`), `make test-fast`,
  строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-29 — камера и микрофон по решению агента, person-подсказка из кадра

- Политика/промпт агентного режима: смотреть (`view_camera`) и слушать
  (`listen_mic`) только по необходимости (вопрос о комнате/людях/звуках,
  неясная сцена или голос), не каждый ход из-за 2 ГБ VRAM; только alias/
  room, `frames` 2..4 для движения, `listen_mic` 1..15 с с подтверждением
  перед записью и без записи разговоров. Модель описывает только то, что
  вернул инструмент, честно говорит о неуверенности, не угадывает имена
  незнакомцев, а лицо/профиль считает подсказкой присутствия, не
  авторизацией; подтверждения/бюджет/cooldown/audit не обходятся.
- Person-подсказка из кадра: после успешного захвата `view_camera` локальный
  YuNet/SFace (`perception_engine_backend`) находит лица, идентифицирует их
  по зачисленной книге `kepler face` и добавляет к результату инструмента
  компактную строку с именами, ролями, `person_id`/статусом, score и числом
  незнакомых лиц; без лиц — `no faces detected`, ошибка детектора
  пропускается, `KEPLER_CAMERA_FACES=0` отключает. Сырой кадр и подсказка
  на диск не сохраняются. Реализация: `agent_camera_face_hint` в
  `src/agent_camera.c` (тестируемая точка `agent_camera_face_hint_ex`).
- Проверено: `test_agent_tools` (known/unknown/no faces, ошибка детектора,
  отключение, невалидные аргументы), `test_chat_oneshot` (политика в
  системном промпте), реальный `/dev/video0` (v4l2, 2 кадра 640×480,
  GT 740M 2 ГБ VRAM), `make test-fast` 96/96, строгий
  `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-29 — граф знаний, гибридная память RRF, engram auto-recall, поиск по всем сессиям

- Граф знаний: `include/agent_graph.h` + `src/agent_graph.c` —
  JSONL-хранилище `$KEPLER_MEMORY_DIR/knowledge-graph.jsonl` (`0600` в
  каталоге `0700`, атомарная запись). Узлы `person`/`device`/`room`/
  `place`/`event`/`task`/`thing`/`fact`/`source`, рёбра с провенансом
  (`source`, `ts`, `confidence`, `note`). Новые инструменты `graph_query`
  (read-only, в `plan`, без подтверждения) и `graph_link` (link/forget,
  подтверждение): фильтры query/type/entity/rel/limit, `action=forget`
  удаляет сущность с инцидентными рёбрами или рёбра по фильтрам.
  `memory_save` синхронизирует fact-узел с рёбрами `about`+`source`,
  `memory_forget` каскадно удаляет узел и рёбра. Реестр устройств
  (`KEPLER_DEVICES`/`KEPLER_CAMERAS`/`KEPLER_VIDEO_SRC`) лениво
  зеркалируется в `device`/`room` и `in_room` без source URL. В
  пользовательское сообщение хода подмешивается компактная выжимка
  релевантных узлов/рёбер и окружения говорящего (до ~700 байт).
- Гибридная память: `memory_recall` объединяет лексический и семантический
  ранги через Reciprocal Rank Fusion (`1/(60+rank)`), при равенстве выше
  лексика, дубликаты с одинаковым текстом схлопываются. Кэш векторов
  по-прежнему ленивый и инвалидируется только по изменённым записям;
  `memory_save` embeddings не вызывает.
- Engram: `mcp_engram_project` (`KEPLER_ENGRAM_PROJECT` →
  `KEPLER_PROJECT` → basename cwd → `general`) и `mcp_engram_recall`
  автоматически запрашивают `engram_context` (fallback `engram_search`) по
  ходу и добавляют fact-карточку в user-note отдельно от локальной памяти;
  `KEPLER_ENGRAM_AUTO=0` выключает, `/resume` и прогрев префикса не
  вызывают сеть.
- Журнал и поиск: необязательные поля `person`/`tool` в JSONL-записях
  (`slog_append_meta`, `slog_scan_file_ex`, `slog_read_offset_ex`);
  `session_search`/`session_read` фильтруют по `person`/`tool`, печатают
  метаданные, поддерживают `offset`; `scope=all` покрывает главный чат и
  дочерние сессии, оригиналы всех сегментов после компакта доступны.
- Инструментов агента 56, в `plan` 24 (обновлены счётчики и облачный
  шлюз: read/shell + 56). Тесты расширены: метаданные журнала
  (`test_session_log`), фильтры/offset поиска (`test_session_search`),
  граф/провенанс/устройства/дедупликация (`test_agent_tools`), engram
  auto-recall и fallback (`test_mcp` + `tests/fake_engram_server.py`);
  `make test-fast` — 96/96.

## 2026-12-28 — единый person store: лицо, голос, память, presence

- `include/person_store.h` + `src/person_store.c`: общий профиль человека
  (`person_id` вида `p-…`, имя, роль `owner`/`member`/`guest`, статус
  `confirmed`/`provisional`, алиасы, заметки, first/last_seen) в приватном
  JSON `~/.local/share/kepler/persons/persons.json` (`0600`, атомарная
  запись, `KEPLER_PERSONS_FILE` для тестов/переноса). Роли/статусы
  валидируются, алиасы и имена регистронезависимы; `guest-N` — временные
  слоты, не закрепляются алиасами и переиспользуются.
- Книги лиц и голосов получили необязательное поле `person` и
  `face_book_person`/`face_book_set_person`/`voice_book_person`/
  `voice_book_set_person`; старые файлы без поля читаются совместимо.
  `person_store_sync` создаёт/дополняет профили по именам из книг, хранит
  роль владельца, проставляет `person_id` в книги и дозаполняет поле
  `person` в JSONL-записях памяти (`agent_memory_sync_person_ids`).
  `memory_save` и переименование спикера сами подставляют `person_id` по
  имени/алиасу, не создавая профиль.
- `person_store_merge` сливает дубликат по имени везде: профиль, отпечатки
  лиц и голоса (с сохранением owner-роли), персональные записи памяти
  (`agent_memory_rename_speaker`), presence; имя-источник становится
  алиасом цели. `person_store_forget` удаляет профиль со всеми алиасами,
  отпечатки, память и присутствие. Промоушен `guest-N` в
  `enroll_speaker`/`agent_profile_observe` и передача owner синхронизируют
  хранилище и переносят гостя в постоянный профиль.
- Промпт: `turn_speaker_note` добавляет `[Person profile: …]` для
  распознанного говорящего, `turn_presence_note` — `[Person profiles in
  view: …]` для известных лиц (только user-сообщение, кэш системного
  префикса не ломается). Старт `kepler chat`, а также мутации
  `kepler face`/`kepler voice` автоматически вызывают `person_store_sync`.
- CLI: `kepler person list|show|sync|merge|forget|role|status|note|alias`
  (`--json` у всех; `role` обновляет профиль и книги лиц/голоса).
- Тесты: новый `tests/test_person_store` (16 проверок: id/алиасы/заметки,
  sync/person_id, память, merge, промоушен гостя, forget, битый JSON) и
  `tests/test_person_cli` (20 проверок CLI на изолированных HOME/книгах);
  `tests/test_agent_tools` изолирован по `KEPLER_PERSONS_FILE`, обновлён
  `tests/suites.json`.

## 2026-12-28 — прогрев system-префикса, pid-identity движка, чистые прерывания remote

- Сразу после загрузки модели (и после перезагрузки движка на месте) чат
  прогревает системный блок через `make_turn_prompt(..., first=1)` —
  системный промпт, правила режима, стиль озвучки и схемы инструментов
  байтово совпадают с первым ходом. Один токен ответа выбрасывается, а
  движок сохраняет KV-префикс на границе user-хода в `pfx-*.kv` и
  переиспользует его на первом вопросе; на Qwen3.5-0.8B agent-префикс
  (1759 токенов) прогревается один раз, первый ход идёт со скоростью
  восстановленного префикса. Тёплая raw-проба воркера (`hi`) в
  `tools/engine.c` остаётся и в prefix-кэш не пишет.
- Записи запущенных движков и воркеров (`engine.json`, записи запусков)
  содержат `proc_start`; `run_alive()` и `registry_port()` сверяют pid и
  время старта, чтобы переиспользованный pid чужого процесса не считался
  живым движком и не останавливался по ошибке.
- Прерывания remote-потока приведены к контракту `REMOTE_ABORTED (-2)`:
  abort до заголовков/до первого токена откатывает промпт и историю,
  частичный текст сохраняется с `<|im_end|>`, но ход помечается
  прерванным; облачный путь ведёт себя так же. `generate_remote()` при
  прерывании без текста возвращает ошибку `interrupted` вместо пустой
  реплики ассистента, `rm_hist_rollback()` сбрасывает устаревшую позицию
  токенов.
- Зрение в локальном чате: сервер больше не полагается на `\x01IMG:<путь>\x01`
  в тексте HTTP-запроса (сервер вырезает control-байт, поэтому маркер до
  `generation_prepare()` не доходил). `remote_generate()` превращает
  маркеры во временный промпт `\x01IMG:<n>\x01` и прикладывает сами файлы
  base64-массивом `images`; `/completion` сохраняет их во временные файлы
  сервера и подставляет пути только по проверенным индексам. После хода
  старые маркеры в истории remote-чата заменяются на `[image]`, чтобы
  изображение не пере-префиллилось на каждом следующем вопросе.
- В agent-правилах (`mode_rules_alloc`) модель явно нацелена вызывать
  `view_image`/`view_camera` и не отвечать «я текстовый ИИ» без попытки;
  `tests/test_chat_oneshot` проверяет эти строки. E2E: `view_image
  benchmark.png` и `view_camera` реально описывают кадр (с
  `KEPLER_VIDEO_SRC=v4l2:/dev/video0`), в логе сервера появляется
  `serve: vision model ready`.
- Тесты: сценарии abort/стрима в `test_snapshot_api`, recycled pid в
  `test_engine_cli`, прогрев в `test_chat_async`; `make test-fast` —
  94 проверки.
- Голос: TTS произносит унарный минус («-4 -8» → «минус четыре минус
  восемь») в `tts_text.c`; добавлены wake-сессия `wake_ttl` (по умолчанию
  300 с, `--wake-ttl`, `wake_ttl` в `chat.conf`/панели/веб-настройках):
  одиночное слово вызова открывает окно, фразы внутри окна идут без
  повтора, успешный ход продлевает окно, истёкшее окно снова требует
  слово вызова. В промпт голосового хода добавляется пометка об активе
  (`turn_voice_note`). Сентинел `0`/`[skip]` для фоновых реплик: модель
  отвечает `0`, потоковые первые байты придерживаются до снятия
  кандидата, совпавший ответ не попадает в TTS/экран, не обновляет
  `last_answer` и не продлевает сессию; обновлён стиль озвучки (без
  markdown/списков/эмодзи). Тесты: `test_tts`, `test_speak`,
  `test_chat_config`, `test_planner_settings`, `test_voice_loop`.
- Камеры/комнаты: `KEPLER_CAMERAS="room1=v4l2:/dev/video0,room4=synthetic"`
  задаёт реестр alias→источник; `view_camera` принимает `room`/`camera`
  (только alias, с нормализацией регистра/пробелов/«комната N»), `frames`
  1..4 и `interval_ms` 0..2000 для burst-серии временных BMP-маркеров.
  Без реестра остаётся один источник `KEPLER_VIDEO_SRC`. Список комнат
  попадает в agent-правила; неизвестная комната отклоняется со списком
  доступных alias, burst расходует бюджет по числу кадров. Тесты: новые
  проверки `camera rooms` в `test_agent_tools`. Schedule daemon:
  обработчики SIGTERM ставятся до запуска camera-worker (`fbf26b9`),
  чтобы ранний сигнал не убивал процесс до чистого shutdown.

## 2026-12-28 — общий реестр устройств, `list_devices`/`listen_mic`/`speak`

- `KEPLER_DEVICES` — общий реестр именованных устройств (камеры, микрофоны,
  динамики, сенсоры, переключатели и другие типы): по строке
  `alias=kind:source|room=...|zone=...|caps=...|label=...`; `KEPLER_CAMERAS`
  остаётся camera-only fallback, без реестра — один `KEPLER_VIDEO_SRC`/`synthetic`.
  Модель видит только алиасы/типы/комнаты/возможности; источники, пути и
  URL не попадают ни в список, ни в ошибки.
- `view_camera` переведён на общий реестр (принимает `device`/`room`/`camera`,
  ошибки `unknown camera`/`several cameras configured`/`no cameras configured`,
  burst и бюджет сохранены). Новые инструменты: `list_devices` (read-only,
  фильтры `kind`/`room`), `listen_mic` (запись 1..15 с, VAD-обрезка, локальный
  ASR, временный WAV удаляется) и `speak` (локальный TTS в выбранный
  динамик); оба требуют подтверждения и audit. Системный алиас `default`
  доступен для микрофона и динамика всегда.
- Карта устройств добавляется в agent-правила (`chat_prompt`); тесты
  `devices` в `test_agent_tools` проверяют типы/комнаты/фильтры, fallback
  `KEPLER_CAMERAS`, сокрытие источников, ASR-мок и отказ без TTS.

## 2026-12-28 — v0.6.2: голосовые профили, зрение и камера, SoA-8 Q4_K/Q6_K, Windows CI

- Релиз v0.6.2 собирает изменения после v0.6.1: нативные эмбеддинги CAM++,
  `kepler voice`, speaker-scoped память и доступ `--voice`/`voice_only`;
  Silero VAD v5, фильтрация по confidence/VAD/эху, нормализация тихого
  микрофона; Qwen2/Qwen2.5 на CPU/GPU, Q5_0/Q5_1 → Q8, Gemma 4 GPU GEMV.
- Зрение и камера: `kepler vision` (YuNet/SFace, presence store, tracking
  worker, synthetic/ffmpeg capture), приватная книга лиц `0600` и `kepler
  face`, presence/face-подсказка в пользовательском сообщении,
  speaker-targeted напоминания, `kepler daemon --camera` и эфемерный
  `view_camera` с бюджетом и очисткой временного кадра из истории.
- GPU: SoA-8 для Q4_K/Q6_K (`gemv_*_soa8_R8W4`, smem `B=2..8 R2W32`,
  `gemm_tile_*_soa8`) с откатами `KLLM_NO_Q4K_SOA` / `KLLM_NO_Q6K_SOA` /
  `KLLM_NO_SOA`; потоковые слои остаются row-major.
- Windows: исправлены ссылки CLI на vision/face, проверка источника камеры
  до ffmpeg, монотонный дедлайн `kl_cond_wait_until` по QPC, переносимые
  temp-dir и `setenv`/`_putenv_s` в тестах; `kl_file_read_all` открывает файл
  с `FILE_SHARE_DELETE`, а атомарная замена повторяет `MoveFileExW` при
  конфликте с открытым читателем, чтобы presence-снимки не терялись при
  параллельном чтении в Wine.
- Версия поднята до 0.6.2 (`LIB_VERSION`, встроенные `KEPLER_VERSION`,
  MSVC-скрипты), добавлены `docs/release-v0.6.2.md`, обновлены гайды и
  счётчики fast-набора (94 проверки).

## 2026-12-28 — SoA-8 для Q4_K/Q6_K на GPU

- Q4_K и Q6_K теперь пакуются в SoA-8 (row-interleaved, 8-строчные группы,
  чанки по 256 весов) на путях загрузки модели: для каждого `(rg, c, pair)`
  32 дорожки варпа держат две строки, масштабы сгруппированы по дорожкам.
  Объём VRAM совпадает с row-major; условия включения те же —
  `K % 256 == 0 && Mp % 8 == 0`.
- Новый генератор `kernels/gen_k_soa.py` выпускает `gemv_{q4k,q6k}_soa8_R8W4`
  (B=1), smem-ядра `gemv_b{2..8}_{q4k,q6k}_soa8_R2W32` и тайловые
  `gemm_tile_{q4k,q6k}_soa8` для B=64. Диспетчер `src/gpu.c` обобщён на
  все три формата; Q4_0 сохраняет прежнюю геометрию и sm_30-декомпозицию.
- Потоковые слои остаются row-major (`d->soa = 0`). Откаты:
  `KLLM_NO_SOA=1`, `KLLM_NO_Q4_SOA`, `KLLM_NO_Q4K_SOA`, `KLLM_NO_Q6K_SOA`.
- `tests/test_soa.c` проверяет Q4_0/Q4_K/Q6_K: B=1, B=2..8, B=64 tile и
  row-major fallback против CPU-эталона и одиночных запусков; добавлен в
  full-набор. PTX проходят `tools/lint_ptx` без local memory.

## 2026-12-27 — v0.6.1: TUI, `@file`, надёжные агентные ходы, dense Qwen3

- Релиз v0.6.1 собирает изменения после v0.6.0: полировка TUI из PR #19
  (OpenTUI `auto` по умолчанию, Markdown-разметка ответов, вкладки и `+`,
  трёхстрочный композер, карточки shell-команд, полоса прокрутки, светлая
  тема), вложения `@file`/`@file#a-b`, исправление самообновления,
  `web_search`-подсказка и видимые/озвученные пустые и прерванные ответы,
  постоянный shell, привязка подтверждений к аргументам вызова, durable
  состояние задачи и dense Qwen3 на CPU/GPU.
- Инлайн-`**`/`` ` `` больше не печатаются как символы: маркеры рисуются
  только стилем, совпадающая закрывающая группа обратных кавычек ищется по
  длине, fence открывается только строкой-забором; `vline_plain` отдаёт то
  же, что видно на экране. `tests/test_chat_ui` проверяет Markdown без
  терминала (`cui_wrap_headless`), `make test-fast` — 86 проверок.
- Версия поднята до 0.6.1 (`LIB_VERSION`, встроенные `KEPLER_VERSION`),
  добавлены `docs/release-v0.6.1.md` и ссылки на текущий релиз в гайдах.

## 2026-12-26 — durable-состояние агентной задачи, бюджеты и защита от повторов

- Новый `include/agent_task.h` / `src/agent_task.c`: задача хранится в
  `<journal>.task` (атомарный JSON `0600`, каталог создаётся) и проходит
  явную машину состояний `planning/running/pausing/paused/awaiting_input/
  interrupted/succeeded/failed/stopped`; запрещённые переходы и выход из
  терминальных состояний отклоняются. При загрузке после падения
  `running/pausing` становятся `interrupted`, активный запрос сбрасывается,
  а `started`-вызовы — `uncertain`.
- Запросы к модели получают монотонный `request_id`: `stale`, `mismatch`,
  `inactive` и дубль принятого ответа отклоняются без повторного списания
  бюджета. Бюджеты `max_steps`, `max_substeps`, `max_model_requests` и их
  счётчики сохраняются между `/resume`/рестартом; исчерпание — ошибка, не
  `succeeded`. Для `run_command` после таймаута/прерывания вызов остаётся
  `uncertain`, повтор изменяющего вызова с теми же tool+digest блокируется.
- `chat_turn.c` ведёт задачу в режимах `agent`/`plan` при включённом журнале:
  `--max-steps` сохраняется как лимит шагов, `KEPLER_MAX_SUBSTEPS` и
  `KEPLER_MAX_MODEL_REQUESTS` задают остальные лимиты; `/reset` очищает
  `<journal>.task`. `tests/test_agent_task.c` добавлен в fast-набор;
  `make test-fast` — 85 проверок, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-26 — постоянный shell для `run_command`

- Новый `include/agent_shell.h` / `src/agent_shell.c`: на POSIX один
  non-interactive shell (`/bin/bash --noprofile --norc -s`, fallback
  `/bin/sh -s`) переиспользуется между вызовами `run_command`. `cd` и
  экспортированные переменные сохраняются, стартовые хуки
  (`BASH_ENV`, `ENV`, `CDPATH`, `PROMPT_COMMAND`, ...) очищаются.
- Команда передаётся через heredoc + `eval` (stdin команды —
  `/dev/null`), после неё shell печатает уникальный маркер со статусом,
  `PWD` и снимком `env`; маркер и env-блок вырезаются из вывода, в хвосте
  остаются `[exit: N]`, `[cwd: ...]`, длительность и отпечаток вывода.
  Сессия ведёт группу процессов (`setsid`): таймаут или прерывание убивают
  всю группу и сбрасывают shell, следующий вызов стартует новый в исходном
  каталоге/окружении; `exit`/синтаксическая смерть shell обрабатываются и
  отдают код возврата. Вывод ограничен 64 КиБ (с пометкой `truncated`),
  полный поток хешируется. Это pipe-протокол, не TTY: интерактивные
  программы не поддерживаются; на Windows сохранён одноразовый `cmd.exe /c`.
- Аудит `change_log audit=true` получил необязательное поле `detail`
  (`agent_edit_record_audit_detail`); для `run_command` туда пишутся
  `exit`, `cwd`, длительность, отпечатки env/вывода, размер и флаги.
- `tests/test_agent_shell.c` добавлен в fast-набор (cwd/env, маркер,
  stdin, exit/restart, timeout, interrupt, truncation, fingerprints).
  `make test-fast` — 84 проверки, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-26 — подтверждения привязаны к аргументам вызова

- Подтверждения инструментов привязаны к точному вызову: `tool_approval_digest`
  в `include/tool_policy.h` / `src/tool_policy.c` считает 128-битный FNV-1a
  отпечаток `tool+args`; `ToolApprovalLog` помнит always-разрешения и отказы
  в сессии только по отпечатку, а не по имени инструмента.
- `agent_tool_is_read_only(name, args)` в `src/agent_tools.c` классифицирует
  конкретный вызов: read-only действия смешанных инструментов (git/ls в
  `run_command`, `volume`/`player`/`brightness`/`window` get/list)
  разрешены по умолчанию, изменяющие аргументы, `read_page`,
  `clipboard_read`, `browser_action`, неизвестные и MCP-инструменты просят
  подтверждение; `check_command` использует общий разбор read-only команд.
- `<journal>.park`, `<journal>.allow` и новый `<journal>.deny`
  (`src/session_tabs.c`) хранят/проверяют `hash=` и `call_id=`;
  одноразовое разрешение потребляется только совпавшим отпечатком, отказ
  запоминается для точных аргументов, старые allow-файлы без `hash=`
  сохраняют прежнее совпадение по имени. `/status` и `/approve`/`/deny`
  показывают `call_id`.
- Журнал аудита `$KEPLER_EDIT_DIR/audit.jsonl` получил поле `call_id`
  (`agent_edit_record_audit_call`); цикл инструментов `tools/chat_turn.c`
  присваивает стабильный `call_id` (`turnN-roundM-callK`) и передаёт его в
  аудит. Тесты `test_tool_policy`, `test_agent_tools`, `test_session_tabs`
  дополнены; `make test-fast` (83 проверки), строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-26 — слоистый реестр клавиш TUI

- Обработка клавиш основного промпта TUI переведена на нативный реестр
  `include/chat_keymap.h` / `src/chat_keymap.c`: слои с областью фокуса
  (`global`, `input`, `palette`, `panel`), приоритетом и затенением, одно- и
  многошаговые последовательности, префикс-leader (`Ctrl+X`) с тайм-аутом
  1000 мс, ожидающие последовательности с дедлайном и разрешением более
  короткой привязки по истечении, чистый поиск и диагностика (`km_key_name`,
  `km_describe`, `km_describe_buf`).
- `read_message_tty` в `tools/chat_tui.c` переводит события
  `read_key`/OpenTUI в `KmKey` и диспетчеризует действия по реестру:
  `Ctrl+P`, `Ctrl+B`, `Shift+Tab`, `PgUp`/`PgDn`, `Ctrl+C`, `Ctrl+O`,
  `Ctrl+G`, `Ctrl+T`, `Esc` во время генерации, а также навигация палитры и
  панели (`Tab`, `Shift+Tab`, стрелки, `Enter`, `Esc`); необработанные байты
  по-прежнему уходят в `LineEdit`, поэтому ввод, вставка и редактирование не
  меняются. Ожидающая последовательность ждёт следующую клавишу не дольше
  тайм-аута; неверное продолжение сбрасывает префикс и обрабатывается как
  новая клавиша. `Ctrl+X` + `b`/`p`/`m`/`t` дублирует панель, палитру, смену
  режима и озвучку.
- `/keys` печатает слои и привязки из реестра; `/help` и
  `docs/kepler-cli.md` обновлены. Новый `tests/test_chat_keymap.c` проверяет
  приоритеты, области фокуса, последовательности, leader, тайм-ауты,
  неверные продолжения, lookup, имена клавиш и диагностику.
- `make test-fast`, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-26 — OpenTUI-рендерер

- В TUI добавлен опциональный бэкенд OpenTUI (`src/chat_ui_opentui.[ch]`,
  вендоренный заголовок `third_party/opentui/opentui.h`, ABI v2):
  существующий рендерер продолжает собирать ANSI-кадр, бэкенд разбирает
  его в стилизованные строки с широкими символами и курсором и отдаёт
  OpenTUI-сценой (`remote=1`, `ot_scene_paint` → `frame_commit` → чтение
  выходных байтов), с диффом кадров, resize рендерера, пересборкой строк
  при смене высоты и автоматическим откатом на прямой вывод при любой
  ошибке. Библиотека ищется через `KEPLER_OPENTUI_LIB`/`OPENTUI_LIB_DIR`
  или системный `dlopen`; режим `auto` включён по умолчанию, а
  `KEPLER_TUI_OPENTUI=0` отключает backend.
- При включённом бэкенде ввод идёт через `ot_session_input_feed`: события
  клавиш (включая Kitty/modifyOtherKeys и таймаут одиночного Escape), мыши,
  фокуса и вставки переводятся в прежние байтовые последовательности для
  `LineEdit` и обработчика мыши, поэтому строка ввода и горячие клавиши
  работают без изменений; при любой ошибке парсера ввод возвращается к
  прямому чтению stdin.
- По умолчанию используется `auto`: если `libopentui` доступна, рендеринг и
  ввод проходят через OpenTUI; без библиотеки остаётся прежний ANSI-вывод.
  `KEPLER_TUI_OPENTUI=0` отключает backend, `=1` требует библиотеку.
- Ответы форматируют распространённый Markdown в терминале: заголовки,
  списки и fenced code-блоки с меткой языка и базовой подсветкой кода;
  `KEPLER_TUI_THEME=light` включает светлую палитру без чередования фона
  строк. Нижняя панель показывает только короткое имя модели и контекст,
  команды доступны через палитру `Ctrl+P`, вывод shell-команд свёрнут до
  явного раскрытия, версия убрана из постоянного статуса. Основная история
  и боковая панель адаптируются к ширине терминала, у вкладок есть кнопка
  новой сессии, в области истории отображается полоса прокрутки, верхняя
  строка не накладывает путь на вкладки, а композер поддерживает три
  видимые строки и прокрутку к курсору.
- Тесты: `tests/test_chat_ui_opentui.c` (парсер кадров: CUP/SGR/индексные и
  truecolor цвета, атрибуты, широкие UTF-8 символы, очистка, курсор;
  кодирование событий ввода в легаси-последовательности; auto по умолчанию
  и fallback без библиотеки; опциональный прогон с реальной
  `libopentui.so` через `KEPLER_OPENTUI_TEST_LIB` — первый кадр, дифф,
  resize, высота, поток ввода и таймаут Escape). `make test-fast`, строгий
  `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-26 — calculate: единицы, даты и валюты

- `calculate` расширен типизированными величинами: числовой литерал с
  суффиксом единицы (`10 km`, `5 kg`, `3 h`, `1 GiB`, `100 C`), составные
  единицы (`km/h`, `m/s^2`, `m^2`), арифметика с проверкой размерностей,
  конверсия `to` самого низкого приоритета (`10 km to mi`, `100 C to F`,
  `-40 C to F`, `1 GB to MiB`, `180 deg to rad`). Поддержаны длина, масса,
  время, температура (аффинные шкалы C/F/K, разность и масштабирование),
  информация, объём, площадь, скорость, углы, давление, энергия, мощность и
  частота; несовместимые единицы и возведение температуры в степень дают
  конкретную ошибку, `sin(90 deg)` принимает угловые величины.
- Календарные функции в пролептическом григорианском календаре: `date`,
  `date_add` (количество времени или явные дни/недели/месяцы/годы с зажимом
  конца месяца, диапазон лет 1–9999), `date_diff` (по умолчанию `N days`,
  опционально недели/часы/минуты/секунды, результат — конвертируемая
  величина времени) и `weekday`.
- Валюты: встроенная таблица статических ориентировочных курсов (результат
  помечается `(static rates)`), переопределение/добавление кодов через
  `KEPLER_CURRENCY_RATES="USD=1,EUR=0.9"` с пометкой `(custom rates)` и
  ошибкой на некорректную запись; отношение одинаковых валют остаётся
  безразмерным числом.
- Тесты: новые проверки в `tests/test_agent_tools.c` на конверсии, аффинные
  температуры, размерности, даты/календарь, валюты и ошибки; описание
  инструмента и `include/calc.h` обновлены, документация и роадмап
  синхронизированы. `make test-fast`, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-26 — edit_file, undo_edit и журналы изменений/действий

- `edit_file` (с подтверждением, ресурс политики — путь) правит существующий
  текстовый файл: точная замена `old`→`new` (одно вхождение; при нескольких
  ошибка с числом совпадений, `replace_all=true` заменяет все) или unified
  diff в `patch` (несколько `@@`-хунков, проверка контекста/удаляемых строк,
  `\ No newline at end of file`, сохранение `LF`/`CRLF`). Атомарная запись
  temp+fsync+rename сохраняет POSIX-права; бинарные файлы, картинки,
  симлинки и не-regular пути отвергаются, лимит 1 МиБ.
- `undo_edit` (с подтверждением; ресурс — путь или `*`) восстанавливает
  снимок до-состояния по `id`, `path` или последнюю правку, сверяя текущий
  файл с после-хешем (при расхождении ошибка, `force=true` восстанавливает
  принудительно). Цепочка undo работает; при сбое записи журнала правка
  откатывается.
- Журналы в `$KEPLER_EDIT_DIR` (по умолчанию `$XDG_STATE_HOME/kepler/edit`
  или `~/.local/state/kepler/edit`, каталог `0700`, файлы `0600`):
  `changes.jsonl` пишет `edit_file`/`undo_edit` и успешные
  `write_file`/`write_doc`/`write_report`; `audit.jsonl` получает
  подтверждаемые/командные инструменты и MCP (`ok`/`fail`, сводка, ресурс).
- Новый read-only `change_log` (доступен в `plan`) показывает последние
  изменения с фильтрами `path`/`limit`, а `audit=true` добавляет журнал
  действий. Счётчики инструментов: 47 в `agent`, 22 в `plan`; `debug agents`
  и документация обновлены.
- `tool_guard` сбрасывает кэш после успешных `write_file`/`write_doc`/
  `write_report`/`edit_file`/`undo_edit`; `kl_platform` получил
  `kl_file_mode`. Тесты: `tests/test_agent_tools.c` (замена, patch, CRLF,
  no-newline, права, undo/force/цепочка, отказы, журналы и аудит),
  `tests/test_tool_guard.c` (инвалидация), `test_chat`/`test_chatd` (число
  инструментов), `make test-fast`, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-26 — Плотный Qwen3 на GPU и гибридном разрезе (experimental)

- Убраны CPU-only ограничения плотного `qwen3` (`QW_GATE_NONE`, компактный
  `attn_q` `H*D`): планировщик, загрузка на GPU, состояние, decode, batched
  prefill, гибридный offload, paged- и snapshot-пути.
- Ядра attention (`attn_prep_q8`, `attn_decode_q8`, split-K, batched
  `decode_q8_b`, tile prefill) принимают `gate_type=2` (без output gate,
  компактный Q); те же ядра исправлены на точность при распаковке
  `q4/q4k/q5k/q6k/q4_soa` (вычитание magic bias до масштабирования).
- Для плотного `qwen3` KV по умолчанию — f16: 28 full-attention слоёв с
  q8-масштабом на 128-значную голову дают дрейф, заметный на эмбеддингах и
  batched prefill; q8 остаётся явным выбором и предупреждается в тестах
  точности. Гибридный `qwen35` сохраняет q8 по умолчанию.
- Добавлены `tests/test_attn_q8_dense.c` (реальная геометрия H=16/KVH=8/HD=128,
  `gate_type=2`: prep/decode/batched/split-K против CPU-эталона) и проверки
  планировщика f16/q8 в `test_qwen3_dense`; `test_embed`, `test_prefill_b`,
  `test_prefill_hyb`, `test_qwen3_dense` проходят на
  `qwen3-0.6b-q4_K_M.gguf` (GPU/гибрид, f16 KV), `test_attn_q8` покрывает
  `gate_type=2` для tile-read, `make test-fast`, строгий
  `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-26 — Плотный Qwen3 на CPU (experimental)

- Загрузчик и CPU-forward понимают `general.architecture = qwen3`: все слои
  full attention, компактный `attn_q` `[H*D, E]` без output gate,
  отсутствие `ssm.*`/`full_attention_interval`/`rope.dimension_count`,
  пост-attention норма `ffn_norm.weight`, untied `output.weight`.
- GPU-загрузчик пока осознанно отклоняет плотный Qwen3 (сообщает про
  `KLLM_CPU=1`), планировщик помечает модель CPU-only, а runtime сам
  выбирает CPU-путь без повторных попыток GPU.
- Тест `tests/test_qwen3_dense.c` (синтетический GGUF в fast/full) проверяет
  загрузку, `QW_GATE_NONE`, batched prefill == token-by-token, снимок
  состояния, планировщик и отказ GPU; `test_families` знает `llm/qwen3` как
  experimental.
- Проверено на реальной `qwen3-0.6b-q4_K_M.gguf`: `kepler info`,
  `tools/chat` (raw и chat template) выдают осмысленный жадный текст на CPU;
  `make test-fast`, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-25 — v0.6.0: платформенный слой, Windows/MSVC, Win32-инструменты и укрепление

- Платформенный шов `include/kl_platform.h`/`src/kl_platform.c` закрыл пути,
  app-каталоги, временные и атомарные файлы, блокировки, директории,
  процессы/пайпы, локальные сокеты и TCP, потоки, мьютексы/condvar, часы,
  сигналы, dlopen/env/random и терминал; продуктивный код `src/`/`tools/` и
  переносимые тесты переведены на него, GNU-расширения убраны в
  `kl_compat.h`/`kl_atomic.h`.
- Windows: MinGW-джоба собирает пять `.exe` и `testsuite.exe`, гоняет
  fast-набор (80 проверок) под Wine/Xvfb и smoke с синтетической
  CPU-моделью; MSVC-джоба проходит синтаксис, собирает и линкует те же
  бинарники, smoke и 80 проверок нативно. Пути/argv/env в UTF-8 через
  широкие Win32 API, нативные `%APPDATA%`/`%LOCALAPPDATA%`, `cmd.exe /c`,
  циклбек-фолбэк для локальных сокетов; захват/вывод звука через WinMM
  `waveIn`/`waveOut`, уведомления и события планировщика через Win32
  (`Shell_NotifyIconW`, Toolhelp32/`GetSystemPowerStatus`/
  `GetAdaptersAddresses`); `self-update` на Windows даёт явную ошибку.
- Windows-архив: `make windows-release-archive` собирает предварительный
  `kepler-llm-windows-x86_64.zip` (пять `.exe`, `libwinpthread-1.dll`,
  PTX-ядра, `data/`, `README-WINDOWS.md`), релизный workflow прикладывает
  его к GitHub Release, а `windows-mingw` в CI распаковывает архив и гоняет
  smoke под Wine; в v0.6.0 архив помечен как preview и просит присылать
  отчёты о запуске на реальных Windows-машинах.
- CPU/Windows: CPUID-детект ISA под MSVC, SSE4.1 `qfmt` и
  `MatMulInteger`, AVX/AVX2-ядра `gemm_f32`, `qfmt`, `forward_cpu.c` и
  `onnx_exec_cpu*.c` через out-of-line `__declspec(noinline)`-хелперы
  (VEX-код не встраивается в SSE2-диспетчер); inline-asm-шаг
  `MatMulInteger` остаётся GCC/clang-веткой.
- Рабочий стол Windows: `active_window`/`window
  list/focus/close/next/prev`, `open` (`ShellExecuteW`), `type_text`/
  `press_key`/`mouse`/медиа-клавиши (`SendInput`), `player status` через
  PowerShell/WinRT SMTC, UTF-8 буфер обмена, громкость Core Audio,
  уведомления `Shell_NotifyIconW`, яркость через PowerShell WMI, скриншоты
  рабочего стола/активного окна через GDI и встроенный PNG-писатель;
  недоступные устройства/бэкенды возвращают конкретную ошибку.
- Архитектура/диагностика: профили и autotune-кэш по слотам, оверлеи
  профилей карт, выбор kernel-кандидатов, проверка launch-shape, контракты
  форматов/операций, диагностика `kepler.json` и команды `kepler debug
  formats|ops|providers|manifest|resolve`.
- GPU: оптимайзы prefill из PR #11 (flamesugar) — split-SMEM `BK_S=16`,
  zero-I2F unpack, `grid.y` L2 reuse, batched norm/add/silu и GDN-prefill
  (`gdn_r8` до 2.28x), алиасинг scratch-буферов gate/up с мёртвыми буферами
  attention.
- Укрепление: `serve` отклоняет локальные image-пути и вырезает
  инъецированные маркеры; строгий JSON и проверки массивов; безопасный
  парсинг GGUF/токенизатора и границы; close-on-exec и exec-handshake;
  ограничения file/HTTP/process-capture; установщик обновлений привязан к
  тегу и проверяет контрольные суммы; блокировка файлов Windows не портит
  данные; бинарный LF для журналов/очередей.
- Проверка: `make test-fast` 80/80, `make mingw-check` 295 файлов, MinGW
  build/test-build, строгий `-Werror -fsyntax-only`, `git diff --check`;
  релизный архив сообщает версию `0.6.0`.

## 2026-12-23 — v0.5.0: браузер, плагины памяти, OCR и быстрый GPU-декод

- Собран **v0.5.0**: CDP-чтение `read_page` (`main=true` — основной текст,
  `errors=true` — консольные/сетевые ошибки через `Log.enable`), управление
  вкладкой `browser_action` под подтверждением и политикой
  `tab:<N>:<action>` (`navigate/reload/back/forward/click/fill`), OCR
  сканов PDF с кэшем tesseract и fallback на страницы-изображения для
  vision.
- Память: ABI плагинов хранения (`include/memory_backend.h`,
  `KEPLER_MEMORY_BACKEND`), опциональный SQLite-плагин
  (`plugins/memory_sqlite.c`, dlopen `libsqlite3.so.0` без зависимости
  сборки), гибридный семантический поиск с кэшем `vectors.jsonl` и
  извлечение кандидатов фактов из диалога (`memory_extract`,
  `kepler memory suggest`).
- Сессии и фон: инструменты `session_search`/`session_read`, журналы
  дочерних headless-сессий с `task_result`, постоянный AF_UNIX-сервис
  `chatd`; инструмент `calculate`; сжатые сигнатуры 44 инструментов агента
  и таймаут удалённого completion 180 с.
- GPU: Q4_0 SoA-8 и pure-LOP zero-I2F GEMV для Q8_0/Q6_K/Q5_K/Q4_K,
  v2.u32 для Q6_K/Q5_K, R=4 по умолчанию: +18–29% декода на Kepler sm_30
  без потерь (PR #10 flamesugar, участия учтены в `CONTRIBUTORS.md`).
- Проверка: `make test-fast` 73/73, строгий `-Werror -fsyntax-only`,
  `git diff --check`, `make release-tarball`; архив и метаданные
  показывают версию `0.5.0`.

# История изменений kepler-llm

Краткий журнал: что сделано, зачем и как проверено. Числа относятся к дате
записи и задним числом не переписываются; актуальные команды и замеры — в
`README.md` и `docs/kepler-cli.md`.

## 2026-12-22 — инструмент calculate

- `include/calc.h`, `src/calc.c`, `src/agent_tools.c`: добавлен локальный
  инструмент `calculate` — безопасный рекурсивный вычислитель выражений
  (арифметика, степени, постфиксный `%`, константы и математические
  функции; без переменных, shell и выполнения кода). Инструмент read-only,
  доступен в `agent` и `plan`, не требует подтверждения; ошибки (деление на
  ноль, домен, лишний ввод) возвращают понятный текст, ресурс политики —
  само выражение. `src/calc.o` добавлен в `AGENT_OBJ`.
- Проверка: `make test-fast` 70/70, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-22 — голосовые команды, видимый прогресс, отмена и контекст

- `tools/chat_voice_loop.c`, `src/speech_text.c`: голосовое «стоп» больше
  не выключает режим свободных рук — оно останавливает озвучку и работающий
  ход, после чего чат продолжает слушать; выйти из режима можно только
  Ctrl+C в терминале или `/hands-free off`. Голосовое «выход»/«goodbye»
  объясняет это и не завершает сессию. Добавлена команда «включи режим
  свободные руки» (и английские варианты), которая подтверждает режим.
- `tools/chat_turn.c`: запрос подтверждения инструмента в hands-free теперь
  сначала озвучивается, и только потом открывается микрофон (раньше
  приглашение было только текстом и голосом не подтверждалось); при отказе,
  недоступном микрофоне или остановке agent loop пользователь слышит
  понятное «Не получилось…»/«Действие отменено». В обычном терминале перед
  ожиданием ответа показывается `[думаю…]`, ошибки генерации переводятся в
  читаемую причину вместо технического HTTP-текста.
- `src/remote.c`, `tools/serve_chat.c`: прерывание/`стоп` теперь будит
  ожидание HTTP-заголовков и закрывает сокет; сервер проверяет уход клиента
  между чанками prefill и во время генерации и прекращает работу над
  запросом, который клиент больше не ждёт. Таймаут ожидания ответа движка
  снижен с 10 до 2 минут.
- Контекст: замер показал, что в промпте погодного запроса 4760 токенов, из
  них 4381 — схемы 39 инструментов агента (описания и JSON Schema); сама
  история и системные правила занимают ~379. В пользовательских
  `chat.conf`/`kepler.conf` контекст снижен с 40960 до 16384 (для 2B-модели
  с автосжатием этого достаточно, меньше KV/снимки), а порог автосжатия по
  умолчанию снижен с 90% до 75%, чтобы история не разрасталась. Схемы
  инструментов остаются основным резервом сокращения первого промпта.
- `src/agent_tools.c`: описания и JSON Schema 17 самых длинных инструментов
  слегка сокращены без изменения имён параметров и семантики; промпт
  инструментов уменьшился с 18827 до 15723 байт (4381 → 3742 токена, −15%).
  Обычный запуск `chat` без флагов берёт `hands_free on` из `chat.conf` и
  сразу входит в голосовой цикл; при выключенном режиме `/hands-free on`
  включает его в текущей сессии без перезапуска.
- `src/chat_config.c`, `tools/chat.c`: язык интерфейса по умолчанию берётся
  из локали (`LC_ALL` → `LC_MESSAGES` → `LANG` → `LANGUAGE`, `ru*` → `ru`,
  иначе `en`), пока его не переопределили `chat.conf` или `--lang`. При
  первом интерактивном запуске без `chat.conf` и без голосовых пакетов чат
  один раз предлагает скачать `gigaam-v4-ctc` и `silero-v5-6-ru`; после
  успешной загрузки сразу включает голосовой режим, а отказ/попытка
  запоминаются в `$XDG_STATE_HOME/kepler/voice-prompted`.
- `tools/kepler_pull.c`: `kepler pull` теперь принимает обычные ссылки
  Hugging Face на файл (`/blob/main/...`, `/raw/main/...` автоматически
  становятся `/resolve/main/...`) и сокращение `owner/repo/file.gguf` без
  `hf:`. Ссылка на страницу модели без файла отклоняется с подсказкой, а не
  скачивает HTML; при ошибке HTTP не пишется ложное «part kept», если файл
  не создан.
- Документация: README/README.en/`docs/kepler-cli.md` синхронизированы с
  новым смыслом голосовых команд (стоп не выключает режим, выход не
  завершает сессию, выйти можно только `Ctrl+C`/`/hands-free off`).
- Проверка: `make test-fast` 70/70, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-22 — голосовой быт: сигнал, вкладки, речь, время, контекст

- `tools/chat_voice_loop.c`: после wake-слова играет тихий двухнотный
  сигнал (A5→E6, фоновый поток), при этом запись и распознавание
  начинаются сразу, без ожидания сигнала. Повторы «не услышал wake word»
  от фонового шума больше не засоряют ленту (только при
  `KEPLER_VOICE_DEBUG=1`). Убрано дублирование просьбы пользователя в TUI.
- Вкладки сессий включены и в синхронном hands-free TUI; подпись вкладки
  берётся из первого сообщения пользователя в журнале, а без сообщений —
  из читаемой даты/времени (`chat-YYYYMMDD-HHMMSS-…`). При старте
  восстанавливается активная вкладка и её история.
- `src/speech_text.c`: `speech_prepare` разворачивает единицы, валюты,
  проценты и сокращения для TTS (`20 гр.` → «20 граммов», `555 р.` →
  «555 рублей», `т.е.` → «то есть», `т.с.` и т.п.); `speak_style`
  просит модель писать числа и сокращения полными словами.
- `tools/chat_prompt.c`, `tools/chat_resume.c`, `src/session_log.c`: в
  каждый ход в user-часть подставляется текущее локальное время, день
  недели и дата с просьбой опираться на них. В журнал пишется `ts`, а
  восстановление сессии собирает промпт с тем же временем, чтобы
  совпадал KV-снимок.
- Контекст: проверено, что Qwen3.5-2B Q4_0 с q8/q8 при ctx 40960
  помещается в 2 ГБ GT 740M (~1.6 ГБ занято), генерация работает;
  `kepler.conf`/`chat.conf` подняты до 40960, замечание в
  `docs/kepler-cli.md` исправлено.
- Проверка: `make test-fast` 70/70, строгий `-Werror -fsyntax-only` по
  изменённым файлам, `git diff --check`, `make install`.

## 2026-12-22 — hands-free: пауза 4 с, живой текст и экономия CPU

- `tools/chat_voice.c`: hands-free больше не обрывает фразу на короткой
  паузе — early-probe ждёт ~4.2 с тишины (fallback 4.6 с) перед
  завершением turn'а. В wake-gated ASR добавлен энергетический gate с
  pre-roll 500 мс: в тишине worker не гоняет нейросеть, поэтому ожидание
  в режиме свободных рук ест ~0% CPU вместо ~150–200% на i3; первая
  половина секунды речи всё равно попадает в распознаватель. Стартовый
  thump HDA/PipeWire отсекается первыми 300 мс.
- `tools/chat_voice_loop.c`, `tools/chat_tui.c`: в нижней строке видно
  «🎤 слушаю…» и живой частичный transcript во время речи.
- `tools/chat_turn.c`: строка статуса показывает выполняемый инструмент
  («выполняю: web_search(...)», затем снова «думаю…»), чтобы действия
  агента были видны не только в ленте.
- Проверка: `make test-fast` 70/70; end-to-end фраза с паузой 3 с
  распознана целиком («проверь погоду в Омске»), агент вызвал
  web_search; idle CPU чата 0.0%.

## 2026-12-22 — hands-free: тихий микрофон, потерянный transcript и wake

- `src/audio_capture.c`: энергетический VAD не вооружался на тихой встроенной
  микрофонной записи (RMS ~150–250 при пороге 250): `abs_floor` снижен до
  110, порог `audio_vad_bounds` — до 100. На системе также были выкручены
  Capture 31 (+30 дБ) и Mic Boost 3 (+36 дБ), из-за насыщения ASR слышал
  шум; уровни выставлены в Capture 18 / Mic Boost 0.
- `tools/chat_voice.c`: в wake-gate финальный streaming-transcript теперь
  забирается через `voice_stream_finish` и при `clip.n == 0` (тихая фраза
  не разбудила энергетический VAD, но уже прошла через потоковый ASR);
  раньше такой transcript выбрасывался через `voice_stream_stop`.
  Добавлена отладка `KEPLER_VOICE_DEBUG=1` (что услышал ASR).
- `src/speech_text.c`: wake-слово допускает одну ошибку распознавания
  (Кеплер -> Теплер/Чеплер/Кэплер), границы слова и длинные слова
  («кеплеровец») по-прежнему отсекаются; тесты в `tests/test_speak.c`.
- Проверка: `make test-fast` 70/70; end-to-end «Кеплер, проверь погоду в
  Омске» распознан, передан агенту, вызваны web_search/fetch_url.

## 2026-12-22 — hands-free: исправлено падение VAD+ASR на общем par_run

- `src/par.c`: глобальный пул `par_run` имеет один слот задания и не был
  реентерабельным. В hands-free чате VAD (главный поток) и потоковый
  ASR (фоновый поток) одновременно вызывали GEMM через `par_run`, из-за
  чего аргументы/задания перетирали друг друга и `chat` падал с SIGSEGV
  через несколько секунд после старта прослушивания. Теперь вызовы
  `par_run` сериализуются `g_run_mu`, а инициализация пула защищена
  `pthread_once`; статические мьютекс/cond инициализированы сразу.
- `tests/test_gemm_f32.c`: регрессионный тест из двух потоков, которые
  одновременно считают GEMM и проверяют результат.
- Проверка: `make test-fast` 70/70; `chat --hands-free` прожил больше
  20 секунд без падения (раньше SIGSEGV за 15–25 с).

## 2026-12-22 — v0.4.1: Silero TTS и ускоренный CPU-синтез речи

- Собран **v0.4.1**: основной TTS — нативный Silero v5.6 Russian (4 графа,
  48 кГц, 5 голосов, ударения/ё/омографы, словарь n-грамм в комплекте),
  пакет `kepler voice pull silero-v5-6-ru` с проверкой размеров и SHA-256.
  Это продолжение v0.4.0: в релиз вошли интеграция Silero, улучшения
  захвата микрофона/wake word/early endpoint, веб-настройки планировщика и
  серия оптимизаций CPU-исполнителя ONNX (GEMM, Conv1d/im2col, AVX
  elementwise/unary/transpose/Col2Im, фьюжны GELU/RMSNorm/iSTFT/DFT/
  ScaleTrAdd).
- Скорость на i3-3217U: фраза 3,46 с синтезируется за ~0,36–0,38 с
  (RTF ~0,11), фраза 10,99 с — за ~1,15–1,20 с; относительно первых
  замеров после интеграции Silero (RTF ~2,45) синтез быстрее ~22–23×,
  вокодер ~25×, acoustic ~18×. Waveform побитово совпадает с эталоном.
- Проверка: `make test-fast` 70/70, `make release-tarball`, строгий
  `-Werror -fsyntax-only`, `git diff --check`; архив и метаданные
  показывают версию `0.4.1`.

## 2026-12-22 — Scale+Transpose+Add слиты в один проход остаточных блоков

- `src/onnx_exec_cpu_shape.c`, `src/onnx_exec.c`, `src/onnx_exec_internal.h`:
  новый фьюжн `ScaleTrAdd` объединяет `Mul` на вектор `gamma`, `Transpose`
  `[0,2,1]` и `Add` остатка в 8 остаточных блоках вокодера. Умножение
  выполняется до транспонирования в AVX-плитке 8×8, сложение с остатком —
  при записи; промежуточные тензоры не создаются. Порядок операций над
  каждым элементом сохранён, waveform побитово совпадает с эталоном.
  В профиле 8 вызовов `ScaleTrAdd` ~2,8 мс вместо ~3,9 мс у `Mul`+`Transpose`+
  `Add`; TTS-замер шумный, но медиана вокодера та же или немного ниже.
  Проверки: `test_onnx_exec`, `make test-fast`, строгий `-Werror
  -fsyntax-only`, `git diff --check`.

## 2026-12-22 — IstftPrep слит с IstftDft в один проход

- `src/onnx_exec_cpu.c`, `src/onnx_exec.c`, `src/onnx_exec_internal.h`:
  новый фьюжн `IstftPrepDft` (26 узлов) считает exp/clamp/sin/cos из выхода
  линейного слоя прямо в переставленные f64-буферы DFT, не создавая два
  промежуточных f32-тензора `[1,2400,277]` (~5,3 МБ) и пропуская отдельный
  параллельный запуск. Группы по 4 кадра считаются в AVX, хвост — по
  скалярному пути; редкие элементы на границах чанков исходного prep
  (SSE/scalar fallback) пересчитываются теми же функциями, поэтому waveform
  побитово совпадает с эталоном (проверено на трёх фразах). В профиле
  `IstftPrepDft` ~14,7 мс против ~16,9 мс у пары `IstftPrep`+`IstftDft`;
  парный замер TTS: медиана вокодера ~282→279 мс. Проверки:
  `test_onnx_exec`, `make test-fast` 70/70, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-22 — Prefetch строк B при упаковке панелей GEMM

- `src/gemm_f32.c`: в AVX/AVX2-упаковке панелей B для `gemm_f32_nn_fast*`
  добавлен `__builtin_prefetch` на 16 строк вперёд. Строки B отстоят на N
  float, аппаратный префетчер за ними не идёт; при холодных весах
  вокодера/акустики упаковка ждала память. Микробенч на 16 разных
  матрицах `[512,1536]` (как 16 проекций вокодера): 187,6→183,0 мс
  суммарно (~2%); в TTS медиана вокодера ~288→283,5 мс (шумно),
  waveform побитово совпадает с эталоном. Проверки: `test_onnx_exec`,
  `make test-fast` 70/70, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — IstftPrep обрабатывает две AVX-группы за итерацию

- `src/onnx_exec_cpu.c`: в `IstftPrep` две соседние 8-кадровые группы
  (16 float) собираются и считаются вместе: общий быстрый путь Exp и
  SinCos, независимые цепочки для скрытия latency, затем две записи. Если
  в одной из групп срабатывает scalar-fallback (|x|>=87 или NaN), вторая
  группа всё равно идёт по быстрому пути; границы групп и семантика
  округления прежние, поэтому waveform побитово совпадает с эталоном.
  На одном потоке `IstftPrep` ~13,4→~11,8 мс; в параллельном профиле
  ~6,7–8 мс (шумно). Проверки: `test_onnx_exec`, `make test-fast`,
  строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — GELU-цепочка развёрнута на два AVX-вектора

- `src/onnx_exec_cpu.c`: в `gelu5_range_avx` основной цикл обрабатывает 16
  float за итерацию — две независимые цепочки Div→Erf→Add→Mul→Mul рядом,
  чтобы скрыть длинные latency `vdivps` и полинома `erf`. Результаты и
  fallback для NaN побитово те же, waveform совпадает с эталоном.
  Суммарное время 8 `GeluChain` в профиле ~13,6→~9,0–9,6 мс.
  Проверки: `test_onnx_exec`, `make test-fast`, строгий `-Werror
  -fsyntax-only`, `git diff --check`.

## 2026-12-22 — Подготовка iSTFT слита в один проход IstftPrep

- `src/onnx_exec_cpu.c`, `src/onnx_exec.c`: 15 узлов iSTFT
  (`Transpose, Split, Exp, Clip, Cos, Sin, 2 Mul, Slice/Slice/Concat` для
  real и `Slice/Slice/Neg/Concat` для imag) слиты в `IstftPrep`. Он читает
  линейную проекцию `[1,F,2H]`, сразу считает `exp(clip())` и `cos/sin`
  AVX-циклом по 8 кадров и пишет сразу два зеркальных буфера `[1,2H-2,F]`
  без промежуточных транспонирований и копий; границы 8/4/скалярных
  хвостов совпадают с прежним разбиением unary-воркеров, поэтому waveform
  побитово совпадает с эталоном при 4 потоках. На профиле подготовка
  ~6,8 мс вместо ~7,5 мс у цепочки узлов, и несколько промежуточных буферов.
  Проверки: `test_onnx_exec`, `make test-fast`, строгий `-Werror
  -fsyntax-only`, `git diff --check`.

## 2026-12-22 — Оконная Mul iSTFT слита в DFT-хвост

- `src/onnx_exec_cpu.c`, `src/onnx_exec.c`: в `IstftDft` добавлен 11-й узел
  `Mul(window)` — окно `[1,N,1]` применяется сразу при конвертации FFT-выхода
  в f32, без промежуточного буфера `_to_copy_2` и отдельного прохода Mul.
  Узел 235 (~1,8 мс) исчез, `IstftDft` остался ~9,2 мс; waveform побитово
  совпадает с эталоном. Проверки: `test_onnx_exec`, `make test-fast`,
  строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — Фьюжн iSTFT DFT-хвоста с векторным FFT по 4 кадрам

- `src/onnx_exec_cpu.c`, `src/onnx_exec.c`: цепочка Transpose→Cast→
  Transpose→Cast→MatMul(cos)→MatMul(sin)→Sub→Div→Transpose→Cast
  (10 узлов) выполняется одним вызовом `ox_exec_istft_dft`. Обе матрицы
  распознаются `dft_ctx_init` как cos/sin ДПФ; преобразование идёт прямо
  из f32-буфера `[1,N,F]` в 4 кадра параллельно AVX-double полосами и
  сразу пишет итоговый f32 `[1,N,F]` (Sub/Div/Transpose/Cast слиты).
  Порядок операций внутри каждого кадра совпадает со скалярным FFT,
  поэтому waveform побитово идентичен. Хвост ~29→~9,3 мс. Проверки:
  `make test-fast` 70/70, `test_onnx_exec`, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-22 — Балансировка задач Transpose+Cast по строкам

- `src/onnx_exec_cpu_shape.c`: задачи Transpose+Cast теперь режутся и по
  строкам (блоки по 256 строк) в дополнение к колонкам, чтобы 9 колоночных
  тайлов равномерно ложились на 4 потока; для iSTFT-узлов 225/227
  ~4,0→~3,05 мс каждый. Побитовое совпадение сохранено, `make test-fast`
  70/70, `test_onnx_exec`, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — Фьюжн Expand→Transpose→Col2Im для нормировки окна iSTFT

- `src/onnx_exec_cpu_shape.c`, `src/onnx_exec.c`: развёрнутое окно `pow[k]`
  сразу раскладывается в overlap-add выход Col2Im по кадрам от новых к
  старым (порядок сложения по k возрастающий, как в Col2Im); промежуточные
  `[1,F,2400]`/`[1,2400,F]` тензоры и отдельный Col2Im не создаются.
  Узлы Expand→Transpose→Col2Im_1: ~5,0→~0,5 мс. Waveform побитово
  совпадает. Проверки: `make test-fast` 70/70, `test_onnx_exec`, строгий
  `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — Фьюжн iSTFT-цепочки комплексного зеркала (9 узлов)

- `src/onnx_exec_cpu.c`, `src/onnx_exec.c`: цепочка Mul(clamp·cos)→
  Mul(clamp·sin)→Slice→Slice(reverse)→Concat→Slice→Slice(reverse)→Neg→
  Concat исполняется одним AVX-проходом `ox_exec_cmplxcat`: прямо пишутся
  два буфера `[1,2R-2,F]` (прямые и зеркальные отсчёты с инверсией знака
  мнимой части), без шести промежуточных тензоров; узел 216: ~6,0→~1,7 мс.
- Waveform побитово совпадает; `make test-fast` 70/70, `test_onnx_exec`,
  строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — Фьюжн цепочки RMSNorm (9 узлов)

- `src/onnx_exec_cpu.c`, `src/onnx_exec.c`: ReduceMean→Sub→Pow(2)→
  ReduceMean→Add(eps)→Sqrt→Div→Mul(weight)→Add(bias) над `[1,F,C]`
  исполняется построчным проходом `ox_exec_rmsnorm9` с тем же порядком
  суммирования (SSE2-пары double, как в ReduceMean) и теми же f32
  округлениями; промежуточные тензоры (включая двойное использование
  sub для Pow и Div) не создаются. В вокодере 10 цепочек: ~8,5→~2,1 мс;
  в acoustic-графе цепочки также ускоряются. Waveform побитово совпадает.
  Проверки: `make test-fast` 70/70, `test_onnx_exec`, строгий
  `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — Фьюжн Transpose→Split и Sub→Div→Transpose→Cast (iSTFT-хвост)

- `src/onnx_exec_cpu_shape.c`, `src/onnx_exec.c`: `Transpose` [1,F,2H] с
  perm [0,2,1] → `Split(axis=1, 2 выхода)` исполняется одним проходом
  `ox_exec_transpose_split` (4×4 SSE-тайлы сразу в два выходных буфера без
  промежуточного тензора [1,2H,F]); узел 210+211: ~6,0 → ~1,0–1,5 мс.
- `Sub(f64) → Div(скаляр f64) → Transpose → Cast(f32)` в хвосте iSTFT
  исполняется одним AVX-проходом `ox_exec_subdiv_trcast`: 4×4 double-тайлы
  считают `(a-b)/d`, транспонируют и конвертируют в f32; узлы 231–234:
  ~7,4 → ~3,7 мс.
- Waveform побитово совпадает; `make test-fast` 70/70, `test_onnx_exec`,
  строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — Фьюжн цепочки GELU (Div→Erf→Add→Mul→Mul)

- `src/onnx_exec.c`, `src/onnx_exec_cpu.c`: пять последовательных
  single-consumer узлов Div→Erf→Add→Mul→Mul (скалярные константы деления,
  сдвига и множителя, вход последнего Mul совпадает с делением)
  исполняются одним AVX-проходом `ox_exec_gelu5`: деление, векторный Erf,
  сложение и умножения над одним регистром без четырёх промежуточных
  тензоров; маски NaN и SSE/scalar-хвост сохранены. В вокодере 8 таких
  цепочек: ~20+ мс суммарно → ~12,4 мс (`GeluChain`), синтез ~0,40 →
  ~0,38–0,39 с; waveform побитово совпадает.
  Проверки: `make test-fast` 70/70, `test_onnx_exec`, строгий
  `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — Фьюжн MatMul→Add(bias) в эпилоге GEMM

- `src/gemm_f32.c`, `include/gemm_f32.h`: `gemm_f32_nn_fast_bias` добавляет
  векторный bias один раз в эпилоге (на последнем k-блоке, до сохранения;
  для неполной панели — по `nc` столбцам), сохраняя порядок округления
  «MatMul, затем Add».
- `src/onnx_exec.c`, `src/onnx_exec_cpu.c`: соседние узлы MatMul→Add, где
  второй операнд — f32 bias `[N]`/`[1,N]`, а выход MatMul имеет одного
  потребителя, исполняются `ox_exec_matmul_fused_add`. Add-узлы вокодера:
  ~13.2→~5.6 мс суммарно; waveform побитово совпадает.
  Проверки: `make test-fast` 70/70, `test_onnx_exec`, `test_gemm_f32`,
  строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — Фьюжн Transpose→Cast (f32↔f64)

- `src/onnx_exec.c`, `src/onnx_exec_cpu_shape.c`: соседние узлы
  `Transpose`→`Cast` для single-consumer 2-D/3-D транспонирований
  (f32↔f64) исполняются одним проходом `ox_exec_transpose_cast`: 4×4 AVX
  тайлы конвертируют и сразу пишут в транспонированный буфер, без
  промежуточного многомегабайтного тензора. Для прочих случаев (GPU,
  OX_DUMP, keep_all, многопотребительские выходы) путь прежний.
  iSTFT-хвост: ~11→~7.6 мс на три пары узлов; waveform побитово совпадает.
  Проверки: `make test-fast` 70/70, `test_onnx_exec`, строгий
  `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — AVX 8-ширинные Exp/Sigmoid/Tanh/Sin/Cos

- `src/onnx_exec_cpu.c`: `un_range` при `QF_ISA_AVX` для Exp, Sigmoid, Tanh,
  Sin, Cos уходит в `un_range_tr_avx` (8 float на итерацию, тем же порядком
  операций; `un_sincos_ps_avx` на `__m256d`-редукции; маски fallback на libm
  и SSE-хвост сохранены). Exp в вокодере ~2.3→~1.1 мс, Sin ~2.1→~1.1 мс,
  Cos ~1.5→~0.6 мс; waveform побитово совпадает.
  Проверки: `make test-fast` 70/70, `test_onnx_exec`, строгий
  `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — AVX Col2Im и тайловый транспонирующий путь

- `src/onnx_exec_cpu_shape.c`: `Col2Im` для неперекрывающегося окна
  (`strides[1] == block_width && W == L*strides[1]`) переиспользует
  батчевый AVX-транспоз `tr2_worker`; перекрывающийся путь получил
  `col2im_overlap_avx` (8×8 блоки `__m256`, тайлы 32×32, хвосты скалярно).
  Col2Im в вокодере ~2.2→~1.3–1.5 мс на узел; waveform побитово совпадает.
  Проверки: `make test-fast` 70/70, `test_onnx_exec`, строгий
  `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — AVX 8-ширинные f32-элементные операции

- `src/onnx_exec_cpu.c`: `ew_f32_full/rowvec/colvec/scalar` при `QF_ISA_AVX`
  уходят в AVX-варианты по 8 float на итерацию (ADD/SUB/MUL/DIV, с корректным
  порядком операндов для `vec_left`/`scalar_left` и скалярным хвостом);
  POW и CPU без AVX остаются на SSE. Waveform побитово совпадает.
  Проверки: `make test-fast` 70/70, `test_onnx_exec` (включая `ew fast`),
  строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — AVX 8-ширинный Erf (и exp внутри него)

- `src/onnx_exec_cpu.c`: `un_range` для `UN_ERF` при `QF_ISA_AVX` вызывает
  `un_range_erf_avx`: тот же полином A&S 7.1.26 и `rcp+Newton` по 8 float
  за итерацию (`__m256`), с SSE- и скалярным хвостами; для AVX1-совместимости
  целочисленная сборка экспоненты делается двумя `__m128i` половинами.
  Waveform побитово совпадает с SSE-версией. Суммарное время 8 Erf-узлов
  ~17 → ~14–15 мс на фоне шума. Проверки: `make test-fast` 70/70,
  `test_onnx_exec`, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — AVX 8×8 тайлы f32-транспонирования

- `src/onnx_exec_cpu_shape.c`: 2-D f32 transpose в AVX-режиме использует
  тайлы 8×8 (`unpacklo/hi_ps`, `shuffle_ps`, `permute2f128_ps`), границы
  дописываются прежним скалярным циклом; CPU без AVX и fallback остаются на
  SSE 4×4. Waveform побитово совпадает. Проверки: `make test-fast` 70/70,
  `test_onnx_exec`, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — AVX-пути для f64-хвоста iSTFT (Cast/Transpose/элементные)

- `src/onnx_exec_cpu.c`: преобразования `f32↔f64` в `cast_worker` получили
  AVX-варианты (`_mm256_cvtps_pd`/`_mm256_cvtpd_ps` по 8 элементов), а
  `ew_f64_full`/`ew_f64_scalar` — 4-ширинные `__m256d` циклы ADD/SUB/MUL/DIV
  с SSE-хвостом; диспетчеризация через `qf_isa_at_least(QF_ISA_AVX)`.
- `src/onnx_exec_cpu_shape.c`: f64-транспонирование 2-D теперь использует
  4×4 AVX-тайлы (`unpacklo/hi_pd` + `permute2f128_pd`) с прежним скалярным
  fallback для границ и CPU без AVX. Waveform побитово совпадает; синтез
  фразы 3,46 с ~0,41–0,42 с (RTF ~0,12). Проверки: `make test-fast` 70/70,
  `test_onnx_exec`, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — векторная обработка неполной колонковой панели в f32 GEMM

- `src/gemm_f32.c`: если `N` не кратно `NN_FAST_NR=16`, последняя панель
  считается векторно (`nn_fast_partial_avx`/`_avx2`, 4 строки × 2×`__m256`
  с упаковкой валидных `nc` колонок и нулевым дополнением) вместо скалярного
  хвоста по всем `M` строкам; это ускоряет `[277,512]×[512,2402]` и любые
  GEMM с некратным `N` без выравнивания выходного буфера. Waveform побитово
  совпадает с предыдущей версией. Проверки: `make test-fast` 70/70,
  `test_onnx_exec`, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — векторный хвост строк в f32 GEMM

- `src/gemm_f32.c`: неполный остаток `mr < NN_FAST_MR` в AVX/AVX2-ядрах
  считается векторно по 16 колонок (2×`__m256` на строку) вместо скалярного
  цикла по `n`; при `M=277` хвостовая строка больше не тормозит каждый
  GEMM. `[277,512]×[512,1536]` ~11,4 → ~10,6–10,7 мс,
  `[277,512]×[512,2402]` ~18,3 → ~17,2 мс; waveform побитово совпадает,
  синтез фразы 3,46 с ~0,416–0,428 с (RTF ~0,12).
- Проверки: `make test-fast` 70/70, `test_onnx_exec`, строгий
  `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — кэш таблиц DFT и распознавание без деления по модулю

- `src/onnx_exec_cpu.c`: twiddle-таблицы `rc/rs`, перестановка и факторизация
  `N` кэшируются per-thread по `N` (два iSTFT-`MatMul` и повторные вызовы TTS
  не пересчитывают 4800 `cos/sin` и перестановку), а `dft_recognize` идёт по
  строке инкрементом `idx += k` с вычитанием `N` вместо 64-битного `%` на
  каждый элемент. DFT-узлы ~9,5 → ~7,8–8,3 мс каждый; синтез фразы 3,46 с
  ~0,423–0,432 с (RTF ~0,12); waveform побитово совпадает с `113e3ba`-версией
  (кроме уже принятого 1-LSB от rcp Erf). Проверки: `make test-fast` 70/70,
  `test_onnx_exec`, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — rcp+Newton вместо деления в векторном Erf

- `src/onnx_exec_cpu.c`: `un_erf_ps` считает `1/(1+0.3275911|x|)` через
  `_mm_rcp_ps` + один шаг Ньютона вместо `_mm_div_ps`; точность A&S 7.1.26
  сохраняется (~1e-7), waveform отличается от предыдущего не более чем на
  1 LSB/32768 (1323 отсчёта из 166200). `make test-fast` 70/70,
  `test_onnx_exec`, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — адаптивный G в f32 GEMM и без нулевого calloc для im2col Conv1d

- `src/gemm_f32.c`: число панелей на задачу (`g`) выбирается динамически:
  `g=2` только если худшее число панелей на воркер не хуже, чем при `g=1`
  (`g*ceil(groups/nt)`), иначе `g=1`. На малых `N` (conv 1×1 acoustic,
  `[128,512]×[512,64]`) это задействует все воркеры и убирает перекос, на
  больших `N` остаётся переиспользование A-плитки; `512×1344×288`
  ~10,8 → ~10,0–10,1 мс, `128×512×64` ~0,42 → ~0,37 мс.
- `src/onnx_exec_cpu.c`: im2col-буфер плотного `Conv1d` выделяется `malloc`
  и обнуляются только невалидные окна и хвост панели вместо `calloc` всего
  `CK×Lpad`; waveform побитово совпадает. Проверки: `make test-fast` 70/70,
  `test_onnx_exec`, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — SSE-транспонирование 4×4 и raw-выделения в shape-операциях

- `src/onnx_exec_cpu_shape.c`: внутренность плитки 16×16 `Transpose` f32
  переписана на SSE `_MM_TRANSPOSE4_PS` (4×4 загрузка/сохранение без
  промежуточного массива), граница плитки остаётся скалярной; shape-операции
  с полностью перезаписываемым выходом (`Gather`, `Slice`, `Split`, `Pad`,
  `Tile`, `Clip`, `Mod`, `Reshape` и т.п.) используют `ox_ot_new_raw` без
  предварительного обнуления буфера. `Transpose` в вокодере ~14,5 → ~12–13 мс,
  синтез ~0,43 с (RTF ~0,12–0,13); waveform побитово совпадает с предыдущим
  срезом. Важно: при `ox_ot_new_raw` любая ветка записи обязана заполнить все
  элементы (в `tr2_tile` хвостовые колонки сначала терялись для строк внутри
  4-строчной группы — исправлено до коммита).
- Проверка: `make test-fast` 70/70, `test_onnx_exec`, строгий
  `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — Winograd radix-5, scratch на поток и дешёвое распознавание DFT-матриц

- `src/onnx_exec_cpu.c`: radix-5 бабочка FFT переписана по Winograd (8
  вещественно-комплексных произведений вместо 25 комплексных), буферы
  re/im выделяются один раз на поток в `dft_matmul_rows`, а `dft_recognize`
  проверяет только выборочные полные строки без обхода всех строк по
  столбцам (на матрице 46 МБ это убрало ~10 мс кэш-промахов на узел).
  Два DFT-узла вокодера ~34 → ~14 мс, вокодер ~377 → ~355 мс, синтез
  ~0,44–0,45 с (RTF ~0,13); waveform побитово совпадает с предыдущим
  результатом; `make test-fast` 70/70.

## 2026-12-22 — im2col-GEMM для всех плотных Conv1d с выравниванием панелей

- `src/onnx_exec_cpu.c`: плотный `Conv1d` (`group=1`, `stride=1`, `dil=1`)
  использует im2col + `gemm_f32_nn_fast` при любой длине выхода, а не только
  `Lout >= 128`; выходные колонки дополняются до 16-колоночной панели GEMM
  (нулевой хвост, затем копирование нужных `Lout` значений), чтобы хвост не
  уходил в медленный скалярный цикл. Acoustic Conv ~72 → ~40 мс, acoustic
  ~97 → ~66 мс; waveform ±28/32768 от прежней эталонной записи, длина и
  тесты сохранены.

## 2026-12-22 — специализированные radix-2/3/5 бабочки FFT

- `src/onnx_exec_cpu.c`: в `dft_fft_row` radix 2/3/5 развёрнуты в прямые
  комплексные бабочки без массивов twiddle-таблиц; вокодер ~401 → ~377 мс,
  синтез ~0,49 с (RTF ~0,14), waveform побитово тот же; `make test-fast`
  70/70.

## 2026-12-22 — быстрый IFFT вместо плотных f64 iSTFT-матриц в вокодере

- `src/onnx_exec_cpu.c`: `MatMul` в f64 распознаёт квадратные матрицы
  косинус/синус-преобразования `cos/sin(2πkn/N)` (проверка выборочных
  строк/столбцов) и считает произведение как вещественную/мнимую часть
  нечётного ДПФ строки: упакованный real-вход, комплексное FFT длины N/2
  смешанным radix 2/3/5 (таблица корней один раз на вызов), параллельно по
  строкам. Два узла `node_matmul`/`node_matmul_1` вокодера 570 → ~56 мс;
  вокодер ~812 → ~401 мс, синтез ~0,52–0,59 с (RTF ~0,15–0,17);
  waveform ±19/32768 (побитово совпадает с прежним DFТ-результатом);
  `make test-fast` 70/70.

## 2026-12-22 — Gemm на tiled GEMM для крупных матриц

- `src/onnx_exec_cpu.c`: `Gemm` при `M*K*N >= 100000` вызывает
  `gemm_f32_nn_fast` вместо скалярного `gemm_f32_nn`; малые и
  broadcast-C случаи без изменений. Acoustic ~107 → ~98 мс, синтез
  ~0,92–0,95 с (RTF ~0,26–0,27); waveform ±19/32768; `make test-fast` 70/70.

## 2026-12-22 — batched MatMul [B,1,K]×[K,N] одним плоским GEMM

- `src/onnx_exec_cpu.c`: если у `MatMul` батчевый `A` без broadcast и `B`
  без батча, все батчи `[B...,M,K]×[K,N]` сворачиваются в один
  `[B*M,K]×[K,N]` и уходят в tiled `gemm_f32_nn_fast`. Acoustic duration
  predictor делал сотни `[1,128]×[128,384]` отдельными вызовами мелкого
  `gemm_f32_nn` (35+ мс); acoustic ~160 → ~107 мс, синтез ~0,93–0,98 с
  (RTF ~0,27–0,28); waveform ±19/32768; `make test-fast` 70/70.

## 2026-12-22 — выделение пула без обнуления для пишущих операторов

- `src/onnx_exec.c`/`src/onnx_exec_internal.h`: `ox_ot_new_raw` — буфер из
  пула без `memset`/`calloc`; используется операторами, которые сами
  перезаписывают все элементы выхода (elementwise, unary, cast, softmax,
  matmul, gemm, conv/convtranspose, avgpool, transpose, concat, expand).
  Операторы с частичной записью (pad, scatter и т.п.) остаются на
  обнуляемом `ox_ot_new`. Вокодер ~830–840 → ~812–813 мс, синтез
  ~0,996–1,00 с (RTF ~0,29); waveform ±19/32768; `make test-fast` 70/70.

## 2026-12-22 — Transpose: alias для size-1 перестановок, батчевые 3-D плитки

- `src/onnx_exec_cpu_shape.c`: `Transpose`, переставляющий только оси
  размера 1, возвращает alias без копии; 2-D плитка обобщена на батч
  `[B,R,C]→[B,C,R]`; для `[R,C,K]→[C,R,K]` копируются целые строки `K`
  (attention-транспонирования acoustic). Acoustic ~166 → ~160 мс, синтез
  ~1,00–1,02 с (RTF ~0,29–0,30), waveform ±19/32768; `make test-fast` 70/70.

## 2026-12-22 — параллельные плотные elementwise-пути

- `src/onnx_exec_cpu.c`: быстрые f32/f64 `Add/Sub/Mul/Div` (full, scalar,
  row-vector) для больших тензоров делятся на `par_threads()`; f64-хвост
  iSTFT и f32 GELU/проекции используют оба ядра. Вокодер в трейсе
  ~870 → ~839 мс (Sub 7,4 → 4,0, Div 16,8 → 13,3, Add 22,2 → 19,1 мс),
  waveform и кадры те же; `make test-fast` 70/70.

## 2026-12-22 — SIMD Softmax в acoustic attention

- `src/backend_ops.c`: для `softmax_f64` с непрерывными строками (`inner=1`,
  `dim>=32`, не log) — SSE2 max/exp (быстрый exp ~1e-7) и нормировка;
  малые размеры и log-вариант идут старым точным путём. Два узла Softmax в
  acoustic attention 10,3 → ~2 мс; acoustic ~166 мс.
- Проверка: `test_backend_ops`, `test_onnx_exec`, `make test-fast` 70/70;
  waveform ±19/32768; синтез ~1,03 с (RTF ~0,30).

## 2026-12-22 — Col2Im-плитки и точное обнуление пула буферов

- `src/onnx_exec_cpu_shape.c`: быстрый путь `Col2Im` для iSTFT-вокодера
  (плитки 32×32: чтение входных строк подряд, запись выходных `kw`-блоков
  подряд) — два узла 10,5 → ~4,3 мс.
- `src/onnx_exec.c`: при повторной выдаче пула обнуляется только
  запрошенный объём, а не весь класс (до 2× меньше записи).
- Проверка: фраза 3,46 с — синтез ~1,03–1,10 с (RTF ~0,30–0,32), вокодер
  ~0,82–0,84 с, acoustic ~0,17–0,19 с; waveform ±14/32768; `make test-fast`
  70/70, строгий синтаксис, `git diff --check`.

## 2026-12-22 — CPU-синтез Silero: im2col-Conv, пул буферов и SIMD-унарные

- `src/onnx_exec.c`: пул host-буферов активаций (классы до 16 МБ) с
  обнулением при повторной выдаче; убирает `calloc/free` и page fault на
  каждом узле графа.
- `src/onnx_exec_cpu.c`: плотный `Conv1d` (`group=1`, `Lout>=128`) через
  im2col и `gemm_f32_nn_fast` (в acoustic начальный/большие Conv ускорены);
  f64-элементуайз iSTFT-хвоста; `Cast` f32↔f64 через SSE2 и no-op `Cast`
  того же типа через alias; SIMD `Erf`/`Exp`/`Sigmoid`/`Tanh`/`Sin`/`Cos`
  (SSE2, `Erf` A&S 7.1.26, ошибка ~1.5e-7; fallback на libm для
  неограниченных/нефинитных значений).
- `src/onnx_exec_cpu_shape.c`: f64 2-D `Transpose` плитками; быстрый
  `Expand` для строки `[K] → [..., K]` (повторный `memcpy`).
- Проверка: фраза 3,46 с — синтез ~1,07–1,15 с (RTF ~0,31–0,33), вокодер
  ~0,86–0,93 с, acoustic ~0,18 с; waveform отличается от базы до ±14/32768
  (порядок суммирования GEMM), длина и кадры те же; `test_onnx_exec`,
  `test_backend_ops`, `make test-fast` 70/70, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-22 — CPU-синтез Silero: быстрый GEMM, transpose и Pow²

- `src/gemm_f32.c`: f32 и f64 `MatMul` для вокодера Silero переписаны на
  K-блочную упаковку панелей B в стек (устраняет конфликты L1-сетов из-за
  степенных шагов строк) и группировку нескольких N-панелей на задачу
  (переиспользование строк A); AVX1/AVX2+FMA/scalar пути и хвосты сохранены.
  Микробенч: f32 16× `[277,512]×[512,1536]` 0,445 → 0,21–0,23 с (T=2),
  f64 2× iSTFT `[277,2400]×[2400,2400]` ~0,80 → ~0,46 с (T=2).
- `src/onnx_exec_cpu_shape.c`: 2-D f32 `Transpose` (в т.ч. `[1,R,C]→[1,C,R]`)
  плитками 16×16 с распределением по колонкам-плиткам.
- `src/onnx_exec_cpu.c`: скалярный `Pow(x, 2.0f)` через SSE2 `x*x` вместо
  `powf` (вклад Pow в вокодере 45 → <1 мс).
- Проверка: фраза 3,46 с — вокодер ~1,0 с, весь синтез ~1,16–1,25 с
  (RTF ~0,34–0,36 против ~0,60–0,64 до среза); `test_gemm_f32`,
  `make test-fast` 70/70, строгий синтаксис и `git diff --check`; waveform
  совпадает с базой до ±11/32768 (округление Pow²), длительность кадров та же.

## 2026-12-21 — v0.4.0: голосовой ассистент, инструменты агента и движок

- Собран **v0.4.0**: нативные GigaAM-v4 ASR (CTC, RNN-T и потоковый
  stateful RNN-T) и VAD, голосовой пакет `kepler voice`, hands-free цикл с
  wake word, opt-in barge-in, потоковой озвучкой предложений, голосовыми
  подтверждениями и голосовыми командами планировщика, озвучка сработавших
  напоминаний.
- Инструменты агента: рабочий стол и система, файлы/поиск, веб и CDP,
  нативные документы (txt/md/html/docx/xlsx/pptx/pdf), шаблоны отчётов с
  источниками, локальная память с CLI/экспортом, планировщик с cron/
  календарём/watch/web/event-триггерами, очередь задач и `kepler daemon`,
  HTML-планировщик и интерактивный `kepler planner --serve`.
- Движок: единый владелец LLM с control API, совместимыми endpoints и
  KV-снимками, команды `kepler list/use/unload/serve`, подключение TUI как
  клиента, отзывчивый TUI с фоновой загрузкой/очередью/настройками,
  вкладки и фоновый session runtime с `/approve`/`/deny`, systemd-юнит
  `Type=notify` с мягкой остановкой бэкенда и пул HTTP-реплик с пинами по
  устройствам.
- Ускорения: GPU-фьюжны decode (RMSNorm+residual, GDN, SWAR Q4/Q4_K,
  argmax, split-KV), GPU prefix snapshot `RtGpuSnap`, потоковый host-RAM
  без дублирующих слэбов, быстрый ONNX CPU `MatMulInteger`/SSE2 и
  `DynamicQuantizeLSTM`.
- Проверка: `make test-fast` — 69/69, `make test` на
  Qwen3.5-0.8B-MTP-Q4_K_M — 79/79, строгий `-Werror -fsyntax-only` и
  `git diff --check` чистые; исправлены `chat_tabs_resume` и вывод итога
  `/resume` (dangling else), тесты снимков/префикса изолированы от
  резидентного движка, `test_chat_prefix` расширен под выросший системный
  блок инструментов.

## 2026-12-20 — host-RAM streaming без дублирующих слэбов

- `gpu_model.c`/`gpu_stream.c`: streamed-слои читаются для H2D прямо из
  host-буферов модели (`gpu_tensor_host_src`), для `(scale,min)`-форматов
  отдельно пакуются только скейлы. Раньше на каждый streamed-слой
  выделялся отдельный pinned-слэб, что на 8 ГБ RAM не помещалось вместе с
  моделью и блокировало авто-streaming 4B.
- Host-копии резидентных слоёв освобождаются через `qw_gpu_release_host`
  только после успешной проверки состояния; неудачный GPU-план оставляет
  модель целой для CPU-отката.
- Авто-streaming выбирается только если в VRAM помещается не меньше
  половины слоёв: на GT 740M 4B ctx 512 даёт 3/32 resident и 2.4 ГБ
  трафика на токен (1.2 tok/s) против partial offload 5.2 tok/s.
  `test_stream` на 0.8B подтверждает bit-exact логиты и токены.

## 2026-12-12 — THP и affinity: замер без изменений по умолчанию

- `KLLM_THP=1` (`MADV_HUGEPAGE`) на 0.8B/4B дал ±1% — оставлен opt-in.
- Привязка `KLLM_THREADS=2 taskset -c 0,1` на 0.8B даёт +5% decode, но −8%
  prefill на 4B; автоматический пиннинг не включён.

## 2026-12-12 — дисковый кэш системного блока в `serve`

- `serve` сохраняет KV после system-сообщения и схем инструментов в
  `$XDG_CACHE_HOME/kepler/prefix/pfx-<hash>.kv` (`KLLM_PREFIX_DIR=off`
  выключает, `--prefix-cache DIR` переносит).
- Ключ — модель, ctx и текст блока; при загрузке проверяются отпечаток
  модели и точная история токенов (`rt_snapshot_match`), битый/чужой файл
  удаляется и пересобирается.

## 2026-12-12 — ретенция сессий и настройки снимков

- `/sessions clean [дней]` показывает, какие журналы/`.kv`/`.meta` будут
  удалены; `... yes` удаляет, текущая сессия не трогается.
- В `chat.conf`: `keep_days` (3650), `keep_mb` (102400), `keep_auto` (off),
  `snap` (on), `snap_every` (4).

## 2026-12-12 — метаданные журнала и предупреждение о ctx

- Рядом с журналом пишется `chat-….jsonl.meta` (`version`, `model`, `ctx`,
  права `0600`); старые журналы дозаполняют его при первом `/resume`.
- `/resume` предупреждает, если сессия сохранена с другой моделью/ctx.

## 2026-12-12 — снимок KV рядом с журналом (`/resume` без префилла)

- После хода пишется `chat-….jsonl.kv` (`rt_snapshot`: KV, рекуррентное
  состояние, история токенов). `/resume` пробует `rt_snapshot_load` +
  `rt_snapshot_match`, остаток хвоста добирает prefill’ом.
- Снимок применяется только к точному префиксу контекста; иначе удаляется.
  На 4B хвост 575 токенов собирается 64 с, со снимком — 0.45 с.

## 2026-12-12 — сервер: имя модели и версия в JSON

- `/api/tags`, `/api/ps`, `/api/show` собирают JSON через `BUF_S` +
  `json_escape_cat`, а не `snprintf("%s")`: кавычки и слэши в имени файла
  больше не ломают ответ.

## 2026-12-12 — `/sessions` и `/resume`

- `session_log`: открытие готового журнала на дописывание, восстановление
  индекса, обрезка оборванного хвоста без `\n`; `slog_peek` читает только
  счётчик для списка сессий.
- `/sessions` показывает время, сообщения, первую строку, модель/ctx и
  размер KV-снимка; `/resume N|PATH` поднимает хвост и продолжает запись.

## 2026-12-12 — журнал сессии и прокрутка до начала

- `include/session_log.h` / `src/session_log.c`: append-only JSON Lines в
  `~/.local/share/kepler/sessions` (`$XDG_DATA_HOME`, `KLLM_CHAT_LOG_DIR`),
  права `0600`. Старые страницы подгружаются по `PgUp`/колесу, память
  ограничена окном транскрипта.

## 2026-12-12 — долгая сессия: память ограничена

- После автосжатия `hist_drop_prefix` освобождает ушедшие в сводку строки;
  `/save` пишет и сводку начала диалога.

## 2026-12-11 — `serve.c`: транспорт вынесен в `serve_http.c`

- `tools/serve_http.c`: растущие буферы `BUF_*`, `json_escape_cat`, запись
  в сокет, `http_reply`/`reply_error`, JSON-парсер и разбор HTTP.

## 2026-12-11 — `qfmt.c`: CPU GEMV вынесен в отдельный модуль

- `src/qfmt_gemv.c`: worker pool, fused-dot, int8×q8_K и батчевый
  prefill-GEMV; SIMD-макросы и host-dispatch — в `src/qfmt_internal.h`.

## 2026-12-03 — подготовка к релизу v0.1.0

- Формы issue (hardware report, баг, фича), release notes
  `docs/release-v0.1.0.md`, установка и публикация.

## 2026-12-03 — диагностика Kepler на ядре 7.x

- Проверена схема Ubuntu 26.04 + ядро 7.x + DKMS 470.256.02 с
  community-патчами; команды добавлены в `INSTALL.md` и beginner-гайд.

## 2026-12-03 — жёсткая проверка `kepler chat` и HTTP API

- CLI и сервер сверены на одних промптах с замерами prefill/decode; пути
  `kepler chat` и HTTP дают одинаковый результат.

## 2026-12-03 — экспериментальный статус, окружение и гигиена тестов

- README/INSTALL/beginner явно помечают проект экспериментальным; эталон —
  GT 740M (sm_30), Ubuntu 26.04.1 LTS.
- Тесты разделены на модельно-независимые и полные с реальной моделью.

## 2026-12-03 — контекст 8192 по умолчанию и `--ctx auto`

- `ctx` поднят с 2048 до **8192**; q8_0 KV и плиточный prefill attention
  включены по умолчанию. `--ctx auto`/`ctx = auto` подбирает контекст под
  свободную VRAM.

## 2026-12-03 — установка, лицензия и публикация

- `install.sh` ставит готовый релиз или собирает из исходников; добавлены
  лицензия, `make install`, релизный архив и SHA256.

## 2026-12-03 — GDN beta/alpha, растяжка Q5_K и масштаб Q8_0 в int8-полосе

- Исправлены: порядок `ssm_beta_alpha`, repack Q5_K и масштаб активации
  int8-полосы Q5_K/Q6_K/Q8_0 (`sh[b] * g_x8s`). До этого 0.8B выдавал
  случайные токены, cosine падал до 0.2948.
- Проверка: `test_matrix` 32/32, `exq` 158/158 OK на 0.8B (на 2B шум только
  на `ssm_alpha/beta` и `nextn.eh_proj`).

## 2026-12-03 — Q5_K/Q6_K/Q8_0: масштаб активации в int8-полосе

- `test_matrix` падал на Q5_K (`relerr=6.12e-01`), `test_embed` давал GPU
  `cos_vs_cpu=0.9929`. Причина — потеря множителя `1/d8` в int8-полосе;
  исправлено в `row_dot8`/`row_dot8_b`.

## 2026-12-03 — Корректность qwen35: жадный декод совпал с llama.cpp

- Разобрана цепочка из четырёх независимых багов (раскладка/масштабы
  весов, GDN и голова); greedy-декод на CPU совпал с llama.cpp:
  `Hello -> ","`, `The capital of France is -> " the"`.

## 2026-12-10 — CPU-префилл: ширина батча, attention и GDN

- На 0.8B Q4_K_M, 4 потока: prefill ~26.3–26.8 tok/s против ~27.5 у
  llama.cpp (≈0.95–0.97×), decode ~10.2 против ~8.1 (≈1.27×).
- Ширина батча GEMV (`QF_GEMV_MAXB=8`), плиточный attention и batched GDN.

## 2026-12-10 — CPU-префилл: одна квантизация активаций на слой

- `quant8k_row` занимал 15% времени `qf_gemv_cpu_b`: активация в слое одна
  и та же для всех матриц, теперь квантуется один раз на слой.

## 2026-12-10 — KV q6, единый описатель форматов, релиз v0.1.3

- `kv_type = q6_0` (`KLLM_KV_K=3`, `KLLM_KV_V=3`): 6 бит со знаком
  `[-31,31]`, f32-скейл на 32 значения, 3 байта на 4 значения.
- Единый описатель форматов и релиз **v0.1.3**.

## 2026-12-10 — Чат: режимы chat/agent/plan и локальные инструменты

- `tools/chat`: режимы `chat`/`agent`/`plan` (`--mode`, `/mode`), локальные
  инструменты `read_file`/`list_dir`/`write_file`/`run_command`,
  подтверждения и лимит шагов; `kepler chat` пробрасывает флаги.

## 2026-12-11 — Настройки чата, панель `/settings`, мышь и ярлыки

- Отдельный `chat.conf`: встроенные значения → `/etc/kepler/chat.conf` →
  пользовательский файл → CLI; запись только пользовательского файла,
  атомарно. Панель `/settings`, `/set key value`, захват мыши.

## 2026-12-11 — v0.1.4.1: полноэкранный чат

- Alternate screen и полный кадр за перерисовку; транскрипт хранится
  блоками со стилями, переносится по ширине, есть спиннер и нижняя рамка.

## 2026-12-11 — Чат: выделение текста, живые режимы и выбор модели внутри окна

- Выделение/копирование мышью и через OSC 52, `Ctrl+O` переключает захват;
  `/model` и `/ctx` подменяют движок в процессе с сохранением истории,
  при ошибке восстанавливается прежняя модель.

## 2026-12-11 — Чат: режимы без обрезки, язык ru/en и панель настроек

- Неполный `<tool_call>` больше не теряется: при обрыве выводится
  предупреждение и сырой хвост. Добавлены `/lang en|ru`, панель настроек.

## 2026-12-11 — разбор аудита

- Исправлено подтвердившееся по коду: `need_mat()` без `static QTensor`
  (слот в `QwModel::scratch`), безопасный `qw_free()`, устранены утечки и
  небезопасные предположения.

## 2026-12-11 — KV q6: K и V независимы

- `KLLM_KV_K`/`KLLM_KV_V` задают формат каждой стороны отдельно; q6K+q8V
  экономит ~7% KV без заметного влияния, q8K+q6V — компромисс по качеству.

## 2026-12-11 — матрица q6 на 2B и 4B

- Проверены `q8/q8`, `q6K/q8V`, `q8K/q6V`, `q6/q6` на 2B Q4_0 (целиком в
  VRAM) и 4B Q4_K_M (частичный оффлоад, `KLLM_GPU_LAYERS=14`); дефолт
  остаётся q8_0.

## 2026-12-11 — Снапшоты префикса на диске

- `rt_snapshot_save()`/`rt_snapshot_load()` и `KLLM_SNAP_FILE`
  (`KLLM_SNAP_SAVE=1`): общая шапка агента переживает перезапуск `serve`.

## 2026-12-11 — Hybrid prefill: узкий чанк и 64-рядная плитка

- Причина регресса 4B hybrid prefill — не tiled-GEMM, а чанк 2 токена при
  64-рядном ядре. Hybrid-чанк поднят до 8 (`KLLM_PREFILL_B=1..16`).

## 2026-12-12 — Кэш префикса между ходами и атомарная запись снапшота

- Снимок снимается на границе системного блока/пользовательского хода, а
  не в конце промпта; запись атомарная через временный файл + `rename`.

## 2026-12-12 — Автосжатие контекста в `kepler chat`

- При `compact_pct` (90%) старые ходы сворачиваются в извлекающий конспект,
  последние ходы остаются дословно, KV пересобирается один раз; `/compact`
  запускает вручную, `/set compact off` отключает.

## 2026-12-12 — MCP-серверы в `kepler chat`

- В `agent` добавляются MCP-серверы по stdio (JSON-RPC 2.0, строка на
  сообщение) из `~/.config/kepler/mcp.conf`; инструменты с префиксом имени
  сервера, подтверждения как у локальных инструментов.

## 2026-12-12 — MCP по HTTP для code-index и tree-sitter

- Streamable HTTP (POST + JSON/SSE, chunked), `Mcp-Session-Id`,
  `MCP-Protocol-Version`; для TLS используется локальный прокси (stunnel).

## 2026-12-12 — MCP: DELETE сессии и HTTPS через локальный прокси

- При закрытии HTTP-сессии отправляется best-effort `DELETE` с
  `Mcp-Session-Id`; ошибки и таймаут игнорируются.

## 2026-12-12 — v0.1.5: MCP, автосжатие и снапшоты на диск

- Собраны MCP (stdio/HTTP), автосжатие контекста, независимые q6 K/V,
  снапшоты префикса на диске, hybrid-prefill fix и мелкие исправления.
  Проверка: полный `make test` — exit 0, `test_mcp` без сбоев.

## 2026-12-12 — сервер: surrogate pairs и фазз `j_str`

- `j_str` собирает UTF-16 surrogate pairs в один код-поинт, битые/одиночные
  заменяет на U+FFFD, обрезка `\u` даёт ошибку. `tests/test_jstr` (21
  проверка), `tools/fuzz_jstr` — 500 000 строк под ASan/UBSan без падений.

## 2026-12-15 — v0.2.0 (KeplerAI): голос, зрение и нативный ONNX-рантайм

- Собран **v0.2.0**: собственный ONNX-исполнитель CPU/GPU, `BackendOps`,
  манифесты `kepler.json`, `make conform` против ONNX Runtime.
- Нативные TTS (VITS, потоковый декодер, `/v1/audio/speech`) и ASR
  (GigaAM-v4 CTC, 64-mel, streaming push-to-talk, `/v1/audio/transcriptions`).
- Preview-зрение Qwen3.5-VL через `mmproj` и собственный CLIP-энкодер;
  раскладки `place`, бюджеты и вытеснение резидентов в `serve`.
- Журнал и `/resume` с KV-снимками, удалённые движки llama.cpp, повторная
  защита вызовов. Проверка: полный `make test` — exit 0; `make test-fast` —
  33 теста; PTY-прогон диктовки и потокового TTS на GPU.

## 2026-12-19 — рефакторинг сборки, тестов и крупных модулей

- `make`/`all` собирает только production-tools; тесты — в
  `tests/suites.json`/`tests/run_tests.py`, C-тесты слинкованы в один
  `tests/testsuite`, быстрый набор идёт параллельно с tmpfs.
- Общие хелперы — в `include/kl_util.h`; модули разделены по связным швам:
  `serve.c` → `serve_audio/image/queue.c`, `chat_ui.c` → `chat_ui_render.c`,
  `onnx_exec.c` → `onnx_exec_cpu/gpu.c`, `gpu.c` → `gpu_tune.c`,
  `runtime.c` → `runtime_snap.c`, `kepler.c` → `kepler_pull.c`.
- Убраны дубли, мёртвый код и предупреждения; документация сокращена.
  Проверка: `make -j4 all` без предупреждений, `test-fast` — 58 проверок,
  полный `make test` — 78 проверок, SSE2 `baseline` собирается.

## 2026-12-19 — v0.3.0: Gemma 4, worker-движок и политики инструментов

- Собран **v0.3.0**: экспериментальный Gemma 4 (текст/чат/tool DSL, зрение
  CPU/GPU, аудио CPU библиотечно), worker-процесс с RPC и общим loaded-моделью,
  GPU-инвентарь/пул/лизы, layer split и host-RAM streaming, n-граммный
  speculative decode, opt-in paged KV phase 1, очередь запросов и prewarm.
- Чат/CLI: политики инструментов `allow/ask/deny`, `kepler sessions`,
  одноразовый `kepler chat -p/-q/-f` с JSON, `cloud://`-шлюз OFM,
  `/models`, `/update`, `kepler debug`.
- `libkepler`: отмена/таймаут, очередь генераций, отчёт о возможностях
  устройства, C++-обёртки и абстракции `GpuDriver`/`KlBackend`.
- Исправлен разбор стандартных JSON tool-call; крупные модули разнесены,
  тесты переведены на манифест и общий `tests/testsuite`, `make/all` собирает
  только production-инструменты.
- Проверка: `make test` — 78/78, `make test-fast` — 58/58, SSE2-baseline —
  58/58, `make lint` — 153 ядра/0 ошибок, фазз под ASan/UBSan, python/smoke,
  serve/git/agent/soak-скрипты и сборка `dist`/`release-tarball` — успешно;
  `make memcheck` выполняется в CI.

## 2026-12-22 — голос: захват микрофона, wake word и ранний endpoint

- `audio_capture`: энергетический VAD 1.5×/250 RMS, 250 мс калибровки и
  ~200 мс речи для старта; затухающий DC-щелчок HDA/PipeWire-входа гасится
  (первые 260 мс, ФВЧ 400 Гц, поднятый порог до подтверждения речи) и не
  взводит VAD и не съедает начало фразы.
- `speech_text`: `speech_wake_strip`/`speech_wake_match` сравнивают
  латиницу и кириллицу (`Kepler` = `кеплер`, `Jarvis` = `джарвис`) и
  правильно режут слово вызова при разной байтовой длине.
- `chat_voice`: ранний endpoint `VadStream` — окно 2000 мс, endpoint
  400 мс после 900 мс энергетической тишины; не срабатывает до появления
  слова вызова в партиалах и на паузе после одного только слова вызова;
  фолбэк `dict_silence` 1600 мс (3000 мс с wake word); тишина hands-free
  не печатает «слушаю»/«речь не обнаружена» на каждом цикле.
- Проверки: `test_audio` (DC-щелчок и тон после него), `test_speak`
  (латиница/кириллица), `test_voice_loop` (хвост тишины длиннее hang),
  `make test-fast` 70/70, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-22 — голос без простоя CPU и пул моделей в kepler serve

- `chat_voice`: потоковый ASR в hands-free получает только реальную речь.
  Порог считается от адаптивного шума (`noise*2.2`, не ниже 120 RMS),
  активация требует 4 подряд громких блоков (~120 мс), после 600 мс
  тишины шлюз закрывается, а непрерывный «громкий фон» без слова вызова
  через 10 с сворачивается в шумовой порог. Раньше шлюз после первого
  срабатывания не закрывался и ASR крутил оба ядра в простое (~90–200%);
  после правки простой `chat --hands-free` — около 0% CPU (1 тик за 5 с).
- Видимый отсчёт 4 секунд убран: после сигнала в строке состояния просто
  `слушаю…`, поведение 4-секундной тишины сохранено.
- `engine`: планировщик `kepler serve` стал мультимодельным — пул до
  `--max-models N` (по умолчанию 2), вытеснение самой давней простаивающей
  модели, ожидание загрузки вместо ошибки, независимые реплики у каждой
  модели, общий `--idle` по моделям, `/api/ps` и `/api/kepler/status`
  (`models`, `resident_models`, `max_models`). Тест `test_engine_cli`
  проверяет сосуществование двух моделей.
- Проверки: `make test-fast` 70/70, строгий `-Werror -fsyntax-only`,
  `git diff --check`, `make install`.

## 2026-12-22 — голос: сигнал после слова вызова, отсчёт и вкладки

- Hands-free: после слова вызова играет тихий двухнотный сигнал, запись и
  потоковое распознавание стартуют сразу; в строке состояния горит
  `слушаю…`, а ход завершается после 4 секунд тишины (речь сбрасывает
  интервал). Видимый отсчёт секунд убран по просьбе пользователя.
- TUI: вкладки сессий с подписями по первому сообщению или дате/времени,
  восстановление активной вкладки; дубль просьбы пользователя убран;
  повторы «не услышал wake word» скрыты до `KEPLER_VOICE_DEBUG=1`.
- `speech_text`: разворачивание сокращений и единиц перед TTS (`20 гр.` →
  «20 граммов», `555 р.` → «555 рублей», `т.е.` → «то есть»); в промпт
  подставлены локальное время/дата/день недели, в журнал — `ts`.
- Контекст Qwen3.5-2B Q4_0 поднят до 40960 (влезает в 2 ГБ GT 740M).
- Проверки: `make test-fast` 70/70, строгий `-Werror -fsyntax-only`,
  `git diff --check`, `make install`.

## 2026-12-22 — голос: гибридный энерго-семантический endpoint и кэш env в ONNX

- `speech_text`: `speech_request_complete` оценивает потоковый партиал после
  слова вызова. Готовая фраза (`. ! ? …`, два и более слова без висящего
  предлога/союза в конце или известная голосовая команда «стоп/выход/…»)
  разрешает ранний endpoint после 900 мс тишины; одно слово вызова,
  обрывок, хвост «в/и/что/the» и запятая в конце по-прежнему держат полные
  4 с. Решение об окончании всё равно принимает `VadStream` по хвосту тишины,
  так что это гибрид энергии, VAD и текста, а не таймер.
- `chat_voice`: `VOICE_WAKE_FAST_MS=900`; быстрый порог выбирается только
  при `wake_gated`, открытом шлюзе и семантически завершённом партиале.
  Захваченное аудио не теряется: партиал лишь останавливает запись, финальный
  проход ASR дообрабатывает весь хвост.
- `onnx_exec`: `OX_DUMP`/`OX_TRACE`/`OX_LIVE_DEBUG` читаются один раз на
  запуск графа (раньше `getenv` звался на каждом узле/входе — 4,3% сэмплов
  приходилось на `strcmp` внутри поиска переменных окружения). Замер
  `asr_native --stream bench16.wav`: 5,26 → 5,08–5,18 с; `wake16`:
  2,15 → 2,07–2,15 с, расшифровка не изменилась.
- Проверки: `test_speak` (семантика endpoint), `make test-fast` 70/70,
  строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-28 — главный чат, границы компактов и сводка в сайдкаре

- Один постоянный журнал главного чата `chat-main.jsonl` (текст, TUI, голос
  в `--repl`, `chatd`): при старте он автоматически восстанавливается в
  live-историю/KV, а ручные вкладки и `KLLM_CHAT_MAIN=0` остаются на
  отдельных журналах. Запись в общий журнал атомарна (`_IONBF` + один
  `O_APPEND` write); перед дописью и после гонки индекса журнал
  пересканируется (`refresh_tail`), недописанный хвост обрезается.
- Компакт больше не теряет оригиналы и не прячет текст сводки в журнале:
  на границе пишется пустая служебная запись `compact` (также `reset` для
  `/reset`/`/sys`), а сводка/`boundary`/`keep`/`compactions` — в
  `<journal>.summary` (JSONL, последняя валидная запись с проверкой по
  журналу). Служебные записи отфильтрованы в `/save`, `/sessions`,
  `session_search`, экспорте и ленте TUI.
- `/resume` восстанавливает сводку и `compactions`, стартует с `keep`,
  пропуская маркеры, не дублирует промпт (remote reset вместо set_history),
  сбрасывает старый KV-снимок и держит `snap_off`, а `reset` новее границы
  отменяет сводку (в том числе пустой после reset журнал открывается как
  0 сообщений).
- Проверки: `tests/test_session_log` (маркеры, сайдкар, `visible_back`,
  внешняя допись), `tests/test_chat_compact.py` (маркеры/сайдкар/резюме),
  `make test-fast` 96/96, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-29 — субагенты: синхронный `run_subagent` и роли-шаблоны

- Инструмент `run_subagent` (54-й агентный, только в `agent`, требует
  подтверждения, ресурс политики — роль) запускает дочернюю headless-сессию
  синхронно поверх `agent_queue_run_subagent`: задача сразу вставляется
  `running`, выполняется на месте одной попыткой без `worker.lock` и без
  записи `task_result` в журнал родителя; результат — компактный конверт
  `task_result` (`status`, `child_session`, `journal`, `summary`,
  `findings`, `sources`, `artifacts`, `open_questions`, `actions`, `error`).
  Неудача ребёнка — `status:"failed"` в конверте, а не ошибка вызова.
- Роли-шаблоны: `research` (по умолчанию, `plan`, read-only файлы/веб/память/
  журналы/`list_devices`), `files` (`agent`, правка файлов/доков,
  `run_command * ask` с `allow_tools`), `camera`, `devices`, `general`
  (набор `agent`). У ролей с allowlist политика начинается с `* * deny`;
  всем запрещены `run_subagent`, `queue_add`, `queue_cancel`. Дочернему
  процессу выставляется `KEPLER_SUBAGENT_DEPTH=<глубина+1>`, вложенный
  спавн отклоняется при `KEPLER_SUBAGENT_DEPTH >= KEPLER_SUBAGENT_MAX_DEPTH`
  (по умолчанию 1).
- Промпт агентного режима подсказывает звать `run_subagent` для объёмных
  подзадач и брать полный транскрипт из журнала ребёнка через
  `session_search`/`session_read`; документация и `PLAN-DRAFT.md` §14.9
  обновлены.
- Проверки: `tests/test_agent_tools` (валидация, роли, argv/политика, глубина,
  конверт, изоляция журнала родителя), `tests/test_chatd` (56 функций
  шлюза), `make test-fast`, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-30 — реестр датчиков, конверт наблюдения и fast/episodic-память

- `sensor_registry`: локальный реестр датчиков `sensors/sensors.json`
  (`KEPLER_SENSORS_DIR`, at-rest через `kl_atrest_*`) со стабильным
  `sensor_id`, типом, alias, зоной, возможностями, приватными зонами,
  kill-switch (`muted`/`disabled`), `raw_ttl_sec`, `health`/`last_seen_ms`
  и графом соседства зон (`sensor_zone_link`/`sensor_neighbors`).
- `sensor_event`: единый конверт наблюдения (`event_id`, `sensor_id`,
  `modality`, `type`, `wall_ms`+`mono_ms`, `seq`, `frame_id`,
  `confidence`, `zone`, `detail`, `raw_ref`+`raw_expires_ms`, `ttl_sec`),
  JSON-roundtrip, проверка политики (`sensor_event_allowed`,
  `sensor_event_set_raw`) и источник-подписанная строка для промпта.
- `fast_memory`: ограниченное кольцо до 512 событий в
  `fast-memory/events.json` (`KEPLER_FAST_MEMORY_DIR`, at-rest), ленивая
  чистка TTL, очистка истёкших `raw_ref`, `read` (новейшие живые в
  хронологическом порядке), `purge`, `forget` по sensor/type/zone и
  `clear`.
- `kepler person encrypt|decrypt` конвертирует и эти два хранилища;
  `agent_search` считает каталоги датчиков и fast-памяти sensitive;
  `docs/kepler-cli.md` описывает слой. Интеграция с живым
  `kepler daemon`/детекторами — следующие срезы.
- Проверки: `tests/test_sensor` (реестр, зоны/соседи, приватность/mute,
  конверт, TTL, кольцо, forget, at-rest wrong pass/tamper/plaintext,
  sensitive-доступ), `tests/test_person_cli` (12 хранилищ), `make
  test-fast`, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-30 — симуляторы датчиков и sentinel-эскалация

- `sensor_sim`: детерминированные виртуальные датчики (`SensorSim`,
  виртуальные `wall_ms`/`mono_ms`, счётчик `seq`); `sensor_sim_emit`
  порождает обычный `SensorEvent` и отказывает muted/disabled/приватным.
- `sentinel`: `sentinel_evaluate` — первый уровень фильтрации после
  детекторов: проверка политики и порога уверенности, классификация типа
  (шум/движение/человек/дверь/звук/дым/вода/падение/вторжение/пожар),
  подавление дублей по `event_id` или категории в своей/смежной зоне,
  запись в fast-память через `fast_memory_add_at` (время кандидата),
  опрос соседних датчиков по графу зон и заморозка окна до 24 событий в
  `SentinelEscalation` для deliberator.
- `fast_memory_add_at`: добавление события с явным `now_ms` для
  воспроизводимых сценариев и виртуальных часов.
- `docs/kepler-cli.md` описывает симуляторы и sentinel; `tests/
  test_sentinel` покрывает запись/дедуп/шум/порог, приватные зоны, эскалацию
  странного звука с опросом камер, воду, падение и окно эскалации.
- Проверки: `tests/test_sentinel`, `tests/test_sensor`, `make test-fast`
  99/99, строгий `-Werror -fsyntax-only`, `git diff --check`.

## 2026-12-30 — deliberator: маршрутизация динамиков, микрофон, контакт

- `deliberator`: детерминированная политика поверх `SentinelEscalation`.
  `deliberator_decide` ищет пользователя в окне (person/face/presence выше
  порога, не из приватной/замьюченной зоны) или во свежем
  `PresenceSnapshot` (лицо/голос), учитывает `owner_name` и
  `require_owner_match`. Если пользователь найден — ближайший доступный
  динамик (своя зона → смежная) + прямой захват микрофона на
  `mic_capture_sec`; без локального аудио — все динамики. Если не найден —
  все доступные динамики + звонок и сообщение контакту
  (`contact_target`). Приватные зоны, muted/disabled/offline исключаются.
- `deliberator_execute` прогоняет план через `DeliberatorHooks`
  (`speak`/`capture_mic`/`notify`) и отчитывается в `DeliberatorReport`;
  `deliberator_escalation_note` формирует source-подписанное окно для
  промпта.
- `tests/test_deliberator` покрывает маршрутизацию по зонам/смежности,
  приватные зоны, presence/owner-match, выполнение hooks, ошибки и note.
- Проверки: `make test-fast` 100/100, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-30 — консолидация эпизодов и daemon --sensors

- `episode_consolidate`: старые события fast-памяти (старше
  `min_age_sec`) группируются по зоне и категории sentinel, события ближе
  `window_sec` сливаются в эпизод и пишутся в долгую память
  (`agent_memory`, scope `sensors`, ключ `ep-<hash>`) с alias датчиков,
  типами, уверенностью, интервалом и очищенными деталями. Повторный
  запуск идемпотентен через новый `agent_memory_has`; fast-память
  сохраняется до своего TTL/кольца.
- `kepler daemon --sensors`: daemon-owned maintenance tick
  (`schedule_daemon_sensors_tick`) чистит истёкшие fast-события и
  консолидирует старые эпизоды; `daemon_unlock_atrest` учитывает
  sensors/fast/memory stores; `--sensors` отражён в help/JSON-баннере.
- `sentinel_category_of`/`sentinel_severity_of` — общая классификация
  типов для sentinel и консолидации.
- Тесты: `tests/test_episode_consolidate`, обновлён
  `tests/test_schedule_cli` (daemon tick + идемпотентность). Проверки:
  `make test-fast` 101/101, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-30 — модельные советники sentinel/deliberator с fallback

- `sentinel_evaluate_ex`/`deliberator_decide_ex`/`deliberator_execute_ex`:
  опциональные callback-советники поверх детерминированных правил.
  Sentinel вызывает модель после privacy/mute/policy/confidence/dedup и до
  записи в fast-память только для не-safety категорий; DROP моделью не
  оставляет событие в памяти. Deliberator маршрутизацию всегда решает
  детерминированно, модель может менять `notify`/`message` только у
  не-safety эскалаций; для `smoke/fire/water/fall/intrusion` `notify=1`,
  детерминированное сообщение остаётся префиксом, текст модели
  дописывается. `model_used` отмечает применение совета; ошибка/таймаут/
  невалидный ответ дают детерминированный fallback. `execute` не запускает
  hooks при `notify == 0`.
- `sensor_model`: env-конфиг (`KEPLER_SENTINEL_MODEL`,
  `KEPLER_DELIBERATOR_MODEL`, общий `KEPLER_SENSOR_MODEL`, таймауты,
  `KEPLER_CHAT_BIN`), вызов headless `chat --format json` через
  `kl_process_run_capture`, строгий разбор JSON-конверта и ответа
  (обёртка ```json допускается), санитизация текста модели; `off`/`none`
  отключают советник. `tests/test_sensor_model` покрывает callback-сценарии,
  safety-инварианты, fallback, конфиг и fake-chat адаптер.
- Проверки: `make test-fast` 103/103, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## 2026-12-31 — живой событийный вход daemon и реальные hooks deliberator

- `sensor_ingest` (`include/sensor_ingest.h`): `sensor_ingest_process`
  прогоняет `SensorEvent` через sentinel с опциональным модель-советником,
  затем при эскалации через deliberator с моделью, presence и hooks,
  возвращая `SensorIngestOutcome`. Inbox `<sensors>/inbox` — приватный
  каталог `0700` с атомарными plaintext-файлами `0600` (спул, удаляются
  сразу после обработки); `sensor_ingest_submit` пишет событие,
  `sensor_ingest_drain` обрабатывает файлы в детерминированном порядке,
  считает и удаляет битые JSON, отдаёт до 16 outcomes.
- `kepler sensor` (`tools/sensor_cli.c`): `list`, `add`, `remove`, `link`,
  `mute`, `emit`, `events`, `path` с `--json`. `kepler daemon --sensors`
  на каждом тике вызывает `schedule_daemon_sensors_tick_ex`: drain inbox →
  модель/hooks → sink эскалаций в stdout (JSON `sensor_escalation` или
  строка) → purge и консолидация эпизодов.
- Реальные hooks (`tools/sensor_hooks.c`): `speak` через
  `SchedSpeakQueue` (очередь создаётся и без `--speak` при `--sensors`),
  `capture_mic` через `audio_capture_open/read/close` в фоновом потоке,
  `notify` через `notify-send`/`KEPLER_NOTIFY_CMD` на Linux и Win32
  Shell_NotifyIcon на Windows; звонок и сообщение пока идут через
  notifier с адресатом в тексте (телефония — позже).
- Link-списки: `src/sensor_ingest.c` в `SRC_CORE`,
  `tools/sensor_cli.c`/`tools/sensor_hooks.c` в `SCHEDULE_CLI_OBJ`,
  `src/audio_capture.c` в `tools/kepler`, MinGW и MSVC (авто из Makefile).
- Тесты: `tests/test_sensor_ingest` (детерминированная эскалация safety,
  маршрутизация по presence к ближайшему динамику/микрофону, drop/mute,
  inbox drain+битый JSON, dedup, daemon tick+sink) и
  `tests/test_sensor_cli` (команды реестра/inbox). Проверки:
  `make test-fast` 105/105, строгий `-Werror -fsyntax-only`,
  `git diff --check`.

## Как ведётся журнал

- Каждое логическое изменение — один коммит с префиксом
  (`fix:`, `feat:`, `perf:`, `docs:`, `test:`): короткий заголовок, в теле —
  причина и способ проверки.
- Подробности и замеры — здесь, открытые задачи — в `docs/open-issues.md`.
