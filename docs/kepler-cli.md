# kepler — CLI, конфиг и планировщик памяти

`kepler` — единая точка входа: модели, сервер/движок, остановка, план по
памяти и чат. Подробные замеры и решения — в `docs/history.md`.

## Установка

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
```

Установщик берёт готовый архив релиза или собирает из исходников
(`KEPLER_PREBUILT=0` — всегда сборка). Обновление из чекаута:

```sh
cd ~/kepler-llm
make -s install          # symlink в ~/.local/bin (PREFIX=...)
make -s uninstall
```

PATH установщик не меняет: добавьте `$PREFIX/bin` в `~/.profile`/`~/.bashrc`
(см. `INSTALL.md`). `make install` также ставит ярлык **Kepler Chat** из
`contrib/kepler-chat.desktop` + `contrib/kepler.svg`; `make uninstall` его
убирает.

Основные команды:

```sh
./tools/kepler list                 # модели: размер, выбранная/загруженная
./tools/kepler use [model]          # выбрать модель по умолчанию
./tools/kepler unload [model]       # выгрузить модель из движка (движок живёт)
./tools/kepler pull qwen3.5-0.8b    # скачать GGUF
./tools/kepler pull --list          # встроенный список
./tools/kepler voice status|list|check|pull   # ASR/TTS/VAD пакеты и готовность
./tools/kepler vision status|list|check|pull  # лёгкие perception-модели (ONNX)
./tools/kepler face list|enroll|identify|forget  # локальная книга лиц (SFace, 0600)
./tools/kepler person list|show|sync|merge|forget # единые профили людей (лицо+голос+память)
./tools/kepler run [model]          # меню/сервер (занятый порт -> следующий)
./tools/kepler chat [model]         # интерактивный чат
./tools/kepler ps                   # запущенные инстансы и слоты
./tools/kepler serve start [model]  # резидентный движок (+ сразу загрузить модель)
./tools/kepler serve stop [model]   # остановить движок или выгрузить одну модель
./tools/kepler serve status         # состояние движка, модели и выбранной по умолчанию
./tools/kepler start                # алиас `serve start`
./tools/kepler stop [name|all|engine]
./tools/kepler info <model>         # план памяти без загрузки весов
./tools/kepler config [init|set|path]
./tools/kepler models [--json]      # арх., ctx, слои, vision
./tools/kepler sessions list|export|delete
./tools/kepler memory list|search|suggest|set|forget|export|import|path
./tools/kepler schedule list|add|cancel|run|log|next|path
./tools/kepler queue list|add|show|cancel|clear|run|path
./tools/kepler daemon [--interval DURATION] [--speak] [--camera [--camera-source SOURCE]] [--sensors] [--mic]
./tools/kepler sensor list|add|remove|link|mute|emit|events|path
./tools/kepler chatd start|stop|restart|status|ping|ask|speak|voice
./tools/kepler ask TEXT...           # то же, что `chatd ask`
./tools/kepler planner [--month YYYY-MM] [--out FILE] [--open] [--json]
./tools/kepler planner --serve [--port N] [--json]
./tools/kepler debug paths|config|agents|tuning [--json]
```

Состояние — `~/.local/share/kepler/runs/<name>.json/.log`, движок —
`engine.json/engine.log`. Остановка: SIGTERM, затем SIGKILL через 3 с
(движку — 15 с на выгрузку модели).

## Каталог моделей: `list`, `models`, `pull`

- `kepler list` печатает `*.gguf` из `[model].dir`: размер, звёздочку и
  метку `selected` у выбранной по умолчанию модели, `loaded`/`loading` у
  резидентной модели движка (с `--json` — `{name,path,size,selected,loaded}`
  в `models`). `kepler use [model]` разрешает имя по каталогу (подстрока —
  если однозначна), пишет `model.file` в `kepler.conf` и уведомляет
  запущенный движок о новом значении по умолчанию (загруженную модель не
  переключает); без аргумента показывает текущий выбор.
- `kepler models [подстрока] [--json]` читает только заголовок GGUF:
  архитектура, training ctx, слои, embedding, поддерживаемость и `vision`
  (путь к совместимому `mmproj*.gguf` или `null`). Поддерживаются имена с
  `mmproj` в середине (`gemma-4-E2B-it-mmproj-F16.gguf`).
- `kepler pull <имя|hf:repo/файл|owner/repo/файл|https://...>` качает в
  `[model].dir` через `curl`/`wget` с докачкой (`.part`) и проверяет
  сигнатуру `GGUF`. Обычные ссылки Hugging Face на файл (`/blob/main/...`,
  `/raw/main/...`) автоматически превращаются в `/resolve/main/...`; ссылка
  на страницу модели без файла отклоняется с подсказкой. Уже скачанное не
  перекачивается; `--force`, `--dir`/`--out`, `--dry-run`.
  Для встроенных имён размер сверяется с манифестом. Встроенные
  `qwen3.5-0.8b/2b/4b` дополнительно тянут парный `mmproj-F16.gguf` из того
  же репозитория как `mmproj-Qwen3.5-<size>-F16.gguf` рядом с моделью;
  `--dry-run`/`--json` показывают его URL, путь и размер.

## Голос: `kepler voice`

`kepler voice` не загружает модели и работает без GPU/Python: он смотрит те
же пути, что `chat --mic` и озвучка, проверяет файлы и скачивает готовые
пакеты в `~/.local/share/kepler/{asr,tts,vad,speaker}/`.

```sh
kepler voice status [--json]       # что найдено и готово ли (ASR, TTS, VAD)
kepler voice list [--json]         # пакеты, размеры/статус и установленные каталоги
kepler voice check [asr|tts|vad] [--json]  # 0 — готово, 1 — нет (причина в problem)
kepler voice pull gigaam-v4-ctc    # GigaAM-v4 CTC int8 + словарь (ASR, ~250 МБ)
kepler voice pull gigaam-v4-rnnt   # GigaAM-v4 RNN-T: encoder+decoder+joint (~252 МБ)
kepler voice pull gigaam-v4-rnnt-stream  # потоковый RNN-T: tar ~251 МБ
kepler voice pull gigaam-vad       # GigaAM-v4 VAD (~8 МБ)
kepler voice pull silero-v5-6-ru   # Silero v5.6, 5 голосов, 48 кГц (~195 МБ)
kepler voice pull ru-vits          # русский VITS, два голоса, 16 кГц (~51 МБ)
kepler voice pull speaker-campplus # CAM++ отпечатки голоса для доступа
kepler voice pull all [--dry-run] [--force] [--mirror URL]
kepler voice speakers [--json]     # зарегистрированные профили голосов
kepler voice enroll NAME FILE.wav  # запомнить голос (16 кГц моно PCM16, 0600)
kepler voice forget NAME           # удалить профиль голоса
```

Пакеты закреплены на ревизиях Hugging Face: `gigaam-v4-ctc` и
`gigaam-v4-rnnt` (`istupakov/gigaam-v4-onnx`, `ca06ac6f…`): у CTC
`v4_ctc.int8.onnx` → `model.onnx` и словарь `v4_ctc_e2e_vocab.txt`; у RNN-T
`v4_rnnt_encoder.int8.onnx` → `model.onnx`, отдельные
`v4_rnnt_e2e_decoder.int8.onnx` (2.16 МБ), `v4_rnnt_e2e_joint.int8.onnx`
(704 КБ) и словарь `v4_rnnt_e2e_vocab.txt` (1025 меток, `<blk>` = 1024).
`gigaam-v4-rnnt-stream` — `Tdhdcd/gigaam-v4-rnnt-stream-int8-onnx@8bfa195d…`:
один ustar-архив `gigaam-v4-rnnt-stream-int8.tar` (250 695 680 Б, SHA-256
`819f8f3bf414c6316543119b3658c8d30d5eac038205f961d08c19518ade13a5`) с
членами `frontend.onnx` (3 228 802 Б, `5fd2b06f…`), `step.onnx`
(240 140 760 Б, `edbf6dea…`), `decoder.onnx` (4 599 970 Б, `087ea392…`),
`joint.onnx` (2 712 938 Б, `4964b0a3…`), `pieces.txt` (5 961 Б, `73b3f2e0…`).
`pull` скачивает архив во временный `.part`, проверяет его размер и
SHA-256, распаковывает только ожидаемые обычные файлы (без путей наружу,
ссылок и чужих членов) с проверкой SHA-256 каждого члена во временные
`.part` и лишь затем переименовывает их; манифест пишет `frontend`,
`graph: step.onnx`, `decoder`, `joint`, `vocab: pieces.txt`,
`vocab_format: lines`, `future_context_ms: 640`, `max_tokens_per_step: 3`.
`gigaam-vad` — `istupakov/gigaam-vad-onnx@17f30d12…`:
`vad.onnx` (8 052 755 Б, SHA-256 `d1f2e262…397e0e`), `config.json` (35 Б) и
`vad.yaml` (585 Б); манифест `{"kind":"vad","family":"gigaam-vad",
"graph":"vad.onnx"}` кладёт каталог в `~/.local/share/kepler/vad/`.
`silero-v5-6-ru` — `aiparkmsg/silero-tts-v5_6_ru@e292af96…` (CC BY-NC-SA 4.0):
четыре ONNX-графа для CPU-исполнителя (`acoustic_v5_6_ru.onnx` 26,4 МБ,
`dur_predictor_v5_6_ru.onnx` 2,5 МБ, `pitch_predictor_v5_6_ru.onnx` 2,5 МБ,
`vocoder_v5_6_ru.onnx` 150,8 МБ), `ngram_core.onnx` (8,2 МБ),
`silero_ru.json` (2,7 МБ) и словарь ударений `silero_ngrams.tsv` (1,9 МБ).
Словарь лежит в репозитории/установке как `data/silero_ngrams.tsv` и
копируется из неё (без скачивания) с проверкой размера и SHA-256; остальные
семь файлов качаются с закреплёнными размером и SHA-256. `pull` пишет
`kepler.json` с `family: "silero"`, `graph`, `dur_graph`, `pitch_graph`,
`vocoder_graph`, `text_config`, `ngram_graph`, `ngrams`, `rate: 48000` и
`speaker: "xenia"`. Пакет даёт 48 кГц, 5 голосов (`aidar`, `baya`, `kseniya`,
`eugene`, `xenia`; имена и номера 0…4), ударения/ё, обработку омографов и
выделение фраз; синтез идёт на CPU.
`ru-vits` — `utrobinmv/tts_ru_free_hf_vits_low_multispeaker` (`0e9a3958…`,
`model.onnx`, `vocab.json`, `config.json`). `pull` пишет `kepler.json`
(`kind`, `family`, `graph`, `vocab`, `rate`/`text_profile`, а для RNN-T ещё
`decoder`, `joint`, `audio_input`, `length_input`, `encoded_output`,
`lengths_output`, `max_tokens_per_step`) и качает каждый файл в `<name>.part`
с докачкой (`curl -C -` / `wget -c`), проверяет точный размер (и SHA-256 для
файлов `silero-v5-6-ru`, локального словаря и tar-членов/архива) и атомарно
переименовывает; при ошибке
`.part` удаляется, а годный файл остаётся. `--dry-run` печатает URL или
локальный путь и ничего не создаёт, `--force` перекачивает и перезаписывает;
уже установленные файлы (в том числе после `pull gigaam-v4-ctc`) повторно не
скачиваются. Зеркало — `--mirror URL` или `KEPLER_VOICE_MIRROR` (по
умолчанию `https://huggingface.co`); в тестах поддерживается `file:///каталог`.
Для ASR `mel` не нужен: встроенная матрица 64-mel (161×64) компилируется в
бинарник, а `KEPLER_ASR_MEL` или `~/.local/share/kepler/asr/gigaam_v4_mel.f32`
перекрывают её, если заданы. `kepler voice status`/`check` показывают
`family` TTS (`silero`/`vits`), частоту, число голосов и имя выбранного
голоса Silero, а для Silero также проверяют наличие всех четырёх графов,
`silero_ru.json`, `ngram_core.onnx` и `silero_ngrams.tsv`; для ASR — режим
(`mode`: `ctc` или `rnnt`) и для RNN-T ещё decoder и joint; у потокового
пакета также `streaming: true`, `frontend` и `context_ms`. Отсутствие любого
обязательного файла — понятная ошибка готовности; `check` не запускает
инференс.
VAD (`gigaam-vad`) проверяется отдельно (`vad` в JSON статуса, `check vad`);
он необязателен для `check` по умолчанию и не загружает граф в
`status`/`list`. `status`/`list` не загружают движки; готовность бэкендов
(`KEPLER_ASR_GPU`, `KEPLER_TTS_GPU`, `KEPLER_VAD_GPU`) смотрите в
`kepler debug`/`tools/onnx_probe`. Автопоиск
установленного ASR выбирает `gigaam-v4-ctc` раньше `gigaam-v4-rnnt`;
чтобы использовать RNN-T, передайте каталог явно:
`KEPLER_ASR_ONNX=~/.local/share/kepler/asr/gigaam-v4-rnnt` или
`tools/asr_native --model ~/.local/share/kepler/asr/gigaam-v4-rnnt`. Алиасы
`pull`: `asr` = `gigaam-v4-ctc`, `rnnt` = `gigaam-v4-rnnt`,
`stream`/`rnnt-stream` = `gigaam-v4-rnnt-stream`, `vad` = `gigaam-vad`,
`tts` = `silero-v5-6-ru` (также `silero`, `silero-v5`, `silero-v5-6`,
`silero-tts`, `v5-6`, `v5-6-ru`); `ru-vits` (или `ru_vits`) ставится явно.

## Зрение: `kepler vision`

Лёгкие постоянные perception-головы (детектор лиц YuNet, эмбеддинги лиц
SFace, детектор людей MediaPipe, детектор объектов NanoDet) ставятся в
`~/.local/share/kepler/perception/<пакет>/` с плоским `kepler.json`
(`kind: perception`, `family`, `graph`, `input_width`, `input_height`,
`output_dim`). Команда не открывает ONNX-сессию: `status`/`check` проверяют
манифест и наличие графа, `pull` скачивает закреплённые ревизии с
проверкой размера и SHA-256.

```sh
kepler vision status [--json]        # готовность yunet, sface, person, nanodet
kepler vision list [--json]          # каталог пакетов, лицензии, размеры, пути
kepler vision check [KEY...] [--json]  # 0 — готово, 1 — нет (KEY: yunet|sface|person|nanodet)
kepler vision pull yunet             # YuNet 2023mar, 640×640, MIT (~227 КБ)
kepler vision pull sface             # SFace MobileFaceNet, 112×112 → 128-d, Apache-2.0 (~37 МБ)
kepler vision pull person            # MediaPipe person, 224×224, Apache-2.0 (~11 МБ)
kepler vision pull nanodet           # NanoDet-m-plus 1.5x, 416×416, Apache-2.0 (~3,6 МБ)
kepler vision pull all [--dry-run] [--force] [--mirror URL]
```

Пакеты закреплены на ревизиях Hugging Face (`opencv/*`), зеркало —
`--mirror URL` или `KEPLER_VISION_MIRROR` (по умолчанию
`https://huggingface.co`; поддерживается `file://`). Явные пути к графам:
`KEPLER_YUNET_MODEL`, `KEPLER_SFACE_MODEL`, `KEPLER_PERSON_MODEL`,
`KEPLER_NANODET_MODEL`; готовность также видна в `kepler vision status --json`.
Ошибки (битый манифест, чужой `kind`/`family`, отсутствующий граф)
показываются в поле `problem`, а не скрываются.

## Лица: `kepler face`

Явная локальная книга лиц для presence-подсказок. Хранится в
`~/.local/share/kepler/faces/reference.json` с правами `0600`
(`KEPLER_FACE_PROFILE` переопределяет путь), содержит только имена, роли и
L2-нормированные 128-d эмбеддинги SFace; сами эмбеддинги CLI никогда не
печатает. Для `enroll`/`identify` нужны установленные YuNet и SFace
(`kepler vision pull yunet sface`) либо явные `KEPLER_YUNET_MODEL` и
`KEPLER_SFACE_MODEL`; `list`/`forget`/`role`/`transfer` модели не открывают и
работают без сети.

```sh
kepler face list [--json]            # люди, роли, число отпечатков (без эмбеддингов)
kepler face enroll NAME IMAGE [--role owner|member|guest]
                                     # добавить отпечаток лица из PNG/JPEG/BMP (0600)
kepler face identify IMAGE [--threshold F] [--margin F]
                                     # сравнить самое крупное лицо с книгой
kepler face forget NAME              # удалить все отпечатки человека
kepler face role NAME ROLE           # owner|member|guest (owner явно передаётся)
kepler face transfer FROM TO         # передать роль owner от текущего владельца
```

Первый записанный человек получает роль `owner`, следующие — `member`;
`guest` задаётся явно. Второй `owner` требует явной передачи
(`face role NAME owner` или `face transfer FROM TO`), а повторный `enroll`
существующего имени добавляет ещё один отпечаток, сохраняя роль. При
нескольких лицах в кадре `enroll`/`identify` берут самое крупное. Порог
косинуса по умолчанию `0.363`, зазор до второго кандидата `0.05`
(`--threshold`, `--margin`). Если книга пуста, `identify` печатает
`unknown`; совпадение — только presence-подсказка, не авторизация (для
owner-only действий нужен голос говорящего или явное действие). В `--json`
`list` отдаёт `{faces:[{name,role,prints}],count}`, `identify` —
`{match,name,role,score,threshold,margin,faces}`, остальные команды —
`{ok:true,...}`.

## Люди: `kepler person`

Единый локальный профиль человека связывает книгу лиц, книгу голосов,
память агента и presence. Хранится в
`~/.local/share/kepler/persons/persons.json` с правами `0600`
(`KEPLER_PERSONS_FILE` переопределяет путь); эмбеддинги остаются в
`faces/reference.json` и `voices/reference.json`, а каждая запись там
несёт тот же `person_id` (поле `person`). Поля профиля: стабильный
`id` (`p-…`), `name`, `role` (`owner`/`member`/`guest`), `status`
(`confirmed`/`provisional`), `aliases`, `notes`, `first_seen`/`last_seen`.

```sh
kepler person list [--json]          # все профили: id, имя, роль, статус, алиасы
kepler person show NAME|ID [--json]  # один профиль с заметками и алиасами
kepler person sync                   # связать книги лиц/голоса и память с person_id
kepler person merge FROM TO          # слить дубликат FROM в TO везде
kepler person forget NAME|ID         # удалить профиль, отпечатки лиц/голоса и память
kepler person role NAME|ID ROLE      # owner|member|guest (профиль + книги)
kepler person status NAME|ID confirmed|provisional
kepler person note NAME|ID TEXT...   # свободные заметки профиля
kepler person alias NAME|ID ALIAS    # добавить алиас для поиска/слияния
kepler person encrypt                # необязательное at-rest шифрование хранилищ
kepler person decrypt                # вернуть персональные хранилища в plaintext
```

`sync` (а также старт `kepler chat`, `kepler face enroll|forget|role|transfer`
и `kepler voice enroll|forget`) создаёт недостающие профили по именам из книг,
проставляет им `person_id` и подтягивает поле `person` в записи памяти;
`guest-N` остаются провизорными и не закрепляются как постоянные алиасы,
поэтому слот `guest-N` можно переиспользовать. `merge` переносит отпечатки
лиц и голоса, переименовывает записи памяти, чистит presence и оставляет
имя-источник алиасом цели. `forget` удаляет профиль по имени/алиасу/id,
все его отпечатки лиц и голоса, персональные записи памяти и присутствие.
В промпт голосового хода и presence-подсказку добавляется компактная строка
профиля (`[Person profile: id=…, role=…, status=…; notes: …]` /
`[Person profiles in view: …]`) — в пользовательское сообщение, не в
системный блок, чтобы кэш префикса не сбрасывался. В `--json` `list`
отдаёт `{persons:[…]}`, `show` — объект профиля, остальные команды —
`{ok:true,…}`.

### Шифрование персональных данных (at-rest)

Персональные хранилища можно зашифровать парольной фразой, чтобы кража
диска/сервера не открыла биометрию и факты без пароля. Пароль не хранится
рядом с данными: он берётся из `KEPLER_ATREST_PASSPHRASE` (тесты/автоматизация),
`KEPLER_ATREST_PASSPHRASE_FILE` (файл `0600` с одной строкой) или
запрашивается интерактивно: в терминале без эха, а в голосовом режиме
`kepler chat` (`--hands-free`/`--mic`) — через TTS и микрофон с ASR.
Новая парольная фраза обязательно подтверждается повторным вводом (в
терминале — два no-echo ввода, в аудио — фраза произносится дважды);
минимум 8 символов. При разблокировке фраза запрашивается один раз и
проверяется тегом конверта.

```sh
kepler person encrypt --json    # зашифровать все персональные хранилища
kepler person decrypt --json    # расшифровать обратно в plaintext
```

`encrypt`/`decrypt` проходят по `persons/persons.json`,
`faces/reference.json`, `voices/reference.json`, `memory.jsonl` (или
`memory.sqlite3` при `KEPLER_MEMORY_BACKEND=sqlite`/другом плагине — на
уровне потока памяти), `vectors.jsonl`, `knowledge-graph.jsonl`,
`presence.json` и `presence-events.json`, а также журналы сессий
(каталог `KLLM_CHAT_LOG_DIR`/`~/.local/share/kepler/sessions`, основной
журнал `KLLM_CHAT_MAIN_JOURNAL`/`chat-main.jsonl`) и их sidecar-файлы
(`.summary`, `.meta`, `.queue`, `.park`, `.allow`, `.deny`, `.kv`,
`tabs.state`), хранилища демона `queue/queue.jsonl`,
`schedule/schedule.jsonl` и `schedule/history.jsonl` (каталоги
переопределяются `KEPLER_QUEUE_DIR`/`KEPLER_SCHEDULE_DIR`), а также
реестр датчиков `sensors/sensors.json` и валидируемую политику
`sensors/policy.json` (`KEPLER_SENSORS_DIR`) и
fast/episodic-память `fast-memory/events.json` (`KEPLER_FAST_MEMORY_DIR`).
При отсутствии
парольной фразы режим остаётся plaintext
(обратная совместимость). Если фраза задана (env/file) или конкретный
файл уже зашифрован, все последующие записи в него автоматически
перешифровываются; чтение прозрачно расшифровывает конверт, а без
правильной фразы возвращает явную ошибку (зашифрованный журнал без фразы
не открывается и не принимает plaintext). Повторный `encrypt` проверяет
уже зашифрованные файлы и не меняет их.

### Датчики, зоны и fast/episodic-память

Базовый слой для трёхуровневой обработки (детекторы → sentinel →
deliberator): реестр датчиков с зонами и графом соседства, единый конверт
наблюдения/события и ограниченная по времени/размеру быстрая память.
Хранилища: `~/.local/share/kepler/sensors/sensors.json` и
`~/.local/share/kepler/sensors/policy.json` (каталог
переопределяется `KEPLER_SENSORS_DIR`) и
`~/.local/share/kepler/fast-memory/events.json` (`KEPLER_FAST_MEMORY_DIR`),
права `0700`/`0600`; оба файла прозрачно шифруются at-rest при активной
парольной фразе и конвертируются `kepler person encrypt|decrypt`. Прямые
файловые инструменты агента считают эти каталоги sensitive, как и
остальные персональные хранилища.

- **Реестр датчиков** (`sensor_registry.h`): у датчика стабильный
  `sensor_id` (`s-…`, не зависит от `/dev/video0`), `kind` (`camera`,
  `mic`, `motion`, `door`, `water`, `temperature`, `smoke`, `power`,
  `screen`, …), `alias`, `zone`, `caps`, `private_zones` (список зон или
  `*`), `muted`/`disabled` (kill-switch), `raw_ttl_sec` (0 — сырьё не
  хранится), `health`/`last_seen_ms`. Граф зон задаётся
  `sensor_zone_link()`; `sensor_neighbors()` возвращает датчики той же и
  соседних зон (сам датчик исключается, дубликаты убираются). Политики:
  `sensor_is_muted()` учитывает kill-switch и приватные зоны,
  `sensor_allows_raw()` дополнительно требует `raw_ttl_sec > 0` и не
  `offline`.
- **Конверт события** (`sensor_event.h`): `event_id`, `sensor_id`,
  `modality`, `type`, `wall_ms` + `mono_ms`, `seq`, `frame_id`,
  `confidence`, `zone`, краткий `detail`, опциональный `raw_ref` со своим
  `raw_expires_ms` и `ttl_sec` (по умолчанию 86400 с). Сырые кадры/аудио в
  конверт не встраиваются; `sensor_event_set_raw()` отказывает приватным,
  замьюченным датчикам и датчикам без `raw_ttl_sec`.
  `sensor_event_prompt_note()` даёт модели одну строку с источником:
  `camera "hall-cam" (hall) [motion] conf=0.90: ...`.
- **Fast/episodic-память** (`fast_memory.h`): кольцо до 512 событий,
  `fast_memory_add()` лениво чистит истёкшие TTL и отбрасывает самые
  старые, `fast_memory_read()` отдаёт до `max` новейших живых событий в
  хронологическом порядке и очищает истёкшие `raw_ref`, `purge` удаляет
  истёкшие с диска, `forget` — по `sensor_id`/`type`/`zone`, `clear` —
  целиком.

- **Симуляторы датчиков** (`sensor_sim.h`): `SensorSim` с виртуальными
  часами и счётчиком `seq`; `sensor_sim_emit()` эмитит детерминированное
  наблюдение через тот же путь `SensorEvent`, отказывая muted/disabled и
  приватным зонам. Нужны для тестов сценариев без камер и микрофонов.
- **Sentinel** (`sentinel.h`): детерминированный фильтр между детекторами
  и deliberator. `sentinel_evaluate()` проверяет политику датчика, порог
  уверенности (`min_confidence`, по умолчанию 0.35), классифицирует тип
  (`noise` отбрасывается; `motion`/`person`/`door` пишутся в fast-память;
  `sound_anomaly`, `smoke`, `fire`, `water`, `fall`, `intrusion` требуют
  эскалации), подавляет дубликаты в пределах `dedup_window_sec` (по
  `event_id` или той же категории в своей/смежной зоне) и пишет принятое
  событие в fast-память (`fast_memory_add_at` с временем кандидата). При
  эскалации опрашивает соседние датчики через `probe` (результаты также
  попадают в fast-память), собирает контекст из fast-памяти за
  `neighbor_window_sec` и замораживает хронологическое окно до 24 событий
  в `SentinelEscalation` (`escalation_id`, `root_event_id`, категория,
  severity 0–2, причина, счётчики соседей, `window[]`). Решение об
  оповещении и выборе динамика/захвате микрофона принимает следующий
  уровень (deliberator).

- **Deliberator** (`deliberator.h`): детерминированная политика поверх
  `SentinelEscalation`. `deliberator_decide()` ищет пользователя в окне
  эскалации (события `person`/`face`/`presence` выше порога, не из
  приватной/замьюченной зоны) или во свежем `PresenceSnapshot` (лицо или
  активный распознанный голос); при `require_owner_match` принимается
  только `owner_name` из политики. Если пользователь найден, выбирается
  ближайший доступный динамик (своя зона, затем смежная) и прямой захват
  микрофона в той же/смежной зоне на `mic_capture_sec` (по умолчанию 8 с);
  если аудио рядом нет — все доступные динамики без звонка. Если
  пользователь не найден — все доступные динамики плюс уведомление
  контакта (`contact_target`, по умолчанию `owner`) звонком и сообщением.
  Замьюченные/disabled/offline датчики и приватные зоны исключаются;
  сообщение — детерминированная сводка `[critical|warning|info] категория
  в зоне: причина`. `deliberator_execute()` прогоняет решение через
  `DeliberatorHooks` (`speak`/`capture_mic`/`notify`), считает успехи и
  ошибки в `DeliberatorReport`; `deliberator_escalation_note()` даёт
  source-подписанный текст окна для промпта большой модели.

- **Консолидация эпизодов** (`episode_consolidate.h`): старые события
  fast-памяти (старше `min_age_sec`, по умолчанию 1 ч) группируются по
  зоне и категории sentinel, события ближе `window_sec` (по умолчанию
  300 с) сливаются в эпизод и сохраняются компактной записью в долгую
  память (`agent_memory`, scope `sensors`, ключ `ep-<hash>`). В записи —
  зона, категория, severity, число событий, интервал времени и строки с
  alias датчика, типом, уверенностью и деталью; управляющие символы
  очищаются. Повторные запуски идемпотентны (`agent_memory_has`),
  fast-память не очищается раньше своего TTL/кольца.

- **Политика датчиков** (`sensor_policy.h`): единый валидируемый JSON
  `sensors/policy.json` (schema 1) описывает `sentinel`
  (`min_confidence`, `dedup_window_sec`, `neighbor_window_sec`,
  `fast_ttl_sec`, `category_actions`), `deliberator` (`owner_name`,
  `contact_target`, `mic_capture_sec`, `user_confidence`,
  `require_owner_match`) и `episodes` (`window_sec`, `min_age_sec`,
  `scope`). Отсутствующий файл даёт дефолты; повреждённый/неизвестная
  schema/неверная фраза дают явную ошибку. Запись — только после строгой
  проверки диапазонов, enum, строк (без управляющих символов) и
  архитектурных инвариантов: категории `smoke`/`fire`/`water`/`fall`/
  `intrusion` нельзя понизить ниже `escalate`; остальные
  (`sound_anomaly`, `door`, `person`, `motion`, `observation`, `noise`)
  можно переопределить на `drop`/`record`/`escalate`. Файл пишется
  атомарно под lock, права `0600`, прозрачно шифруется at-rest и входит
  в `kepler person encrypt|decrypt` и sensitive-контроль агента.
  Инструменты модели: `sensor_policy_get` (read-only) возвращает
  эффективную политику; `sensor_policy_set` (с подтверждением) принимает
  плоские структурированные поля (пороги, строки, `category_actions`
  вида `cat=action,...`, `clear_category_actions`, `reset`
  section/all), отвергает неизвестные ключи/значения/недопустимые
  понижения и при любой ошибке не меняет файл.

- **Модельные советники** (`sensor_model.h`): опциональный слой поверх
  детерминированных sentinel/deliberator. Модель — только советник:
  privacy/mute/confidence/policy-гейты, дедупликация, запись в fast-память,
  маршрутизация (динамики/микрофон/контакт) и safety-инварианты остаются в
  детерминированном коде. Для sentinel модель вызывается после dedup и до
  записи только для не-safety категорий (и не для policy-drop); для
  deliberator — после детерминированного решения, может менять `notify` и
  `message` только у не-safety эскалаций. У safety-категорий
  (`smoke`/`fire`/`water`/`fall`/`intrusion`) `notify` принудительно 1,
  детерминированное сообщение сохраняется как префикс, а текст модели
  только дописывается. Любая ошибка запуска, таймаут, невалидный JSON или
  неизвестное действие дают детерминированный fallback; применённый совет
  отмечается `SentinelResult.model_used`/`DeliberatorDecision.model_used`.
  `sentinel_evaluate_ex()`/`deliberator_decide_ex()`/`deliberator_execute_ex()`
  принимают callback-советник, а `*_with_model()` — настроенный
  `SensorModel`; `deliberator_execute()` не запускает hooks при
  `notify == 0`. Конфигурация только через env:
  `KEPLER_SENTINEL_MODEL` (малая модель), `KEPLER_DELIBERATOR_MODEL`
  (большая), общий fallback `KEPLER_SENSOR_MODEL`, таймауты
  `KEPLER_SENTINEL_MODEL_TIMEOUT`/`KEPLER_DELIBERATOR_MODEL_TIMEOUT`
  (секунды, 1..600, по умолчанию 15/60), `KEPLER_CHAT_BIN` (иначе sibling
  `chat`/PATH). Значения `off`/`0`/`false`/`none`/`disabled` отключают
  советник. Транспорт — headless `chat --mode chat --format json --greedy`
  с системным и пользовательским промптом; ответ — строгий JSON внутри
  `answer` (обёртка ```json допускается). Без env-переменных поведение
  полностью детерминированное.

Слой библиотечный, с живым событийным входом в демоне.
`kepler sensor <list|add|remove|link|mute|emit|events|path>` управляет
реестром датчиков, графом зон, kill-switch и отправкой событий детекторов;
`emit <id|alias> <modality> <type> [--confidence F] [--detail TEXT]` пишет
`SensorEvent` в приватный inbox `<sensors>/inbox` (`0700`/`0600`, атомарно,
plaintext-спул, удаляется сразу после обработки). `kepler daemon --sensors`
на каждом тике забирает inbox (`sensor_ingest_drain`) и прогоняет каждое
событие через `sentinel_evaluate_with_model` → `deliberator_execute_with_model`
с реальными hooks: `speak` — фоновая очередь нативного TTS
(`SchedSpeakQueue`, дефолтный выход и `title "Kepler"`), `capture_mic` —
фоновый захват микрофона (`audio_capture_open`, 16 кГц, длительность из
`mic_capture_sec`), `notify` — desktop-уведомление (`notify-send` или
`KEPLER_NOTIFY_CMD` на Linux, Win32 Shell_NotifyIcon на Windows; звонок и
сообщение идут через тот же notifier с указанием адресата в тексте, пока
нет телефонии). Битые файлы inbox считаются и удаляются, чтобы один
сломанный детектор не блокировал очередь. Эскалации выводятся в stdout
демона (человекочитаемо или JSON-событием `sensor_escalation`). После
inbox тик чистит истёкшие fast-события и консолидирует старые эпизоды в
долгую память по политике из `sensors/policy.json`.

Живые детекторы (`sensor_detector.h`) подают события в тот же inbox без
сырого медиа: при `--sensors` демон примерно раз в секунду дочитывает
`presence-events.json` (курсор по последнему `ts_ms`, первый опрос
становится на текущий хвост, так что старые события не проигрываются) и
отправляет `person_entered`/`face_recognized`/`person_left`/`camera_*` как
`SensorEvent` страны `camera` с `detail` `name=/role=/track=`; `--camera`
регистрирует датчик `camera` по умолчанию (`live-camera`, зона
`default`), если такого ещё нет. `--mic` (включает `--sensors`) запускает
фоновый поток захвата микрофона 16 кГц: энергетический VAD с адаптивным
порогом шума выдаёт `speech` после `min_speech_ms` активной речи (с
гистерезисом `hang_ms`) и `sound_anomaly` при аномально громком блоке, не
чаще раза в `anomaly_cooldown_ms`; регистрируется датчик `mic`
(`live-mic`). Оба детектора пропускают датчики с `muted`, `disabled` или
приватной зоной (kill-switch), не хранят PCM/кадры и пишут ошибки в stderr
не чаще раза в 10 секунд. Опрос детекторов идёт внутри сна демона, поэтому
не сокращает интервал напоминаний.

**Диспетчер событий** (`event_dispatcher.h`) — детерминированный маршрутизатор
эскалаций внутри `kepler daemon --sensors`: каждое событие один раз
классифицируется и получает риск. Safety-категории
(`smoke`/`fire`/`water`/`fall`/`intrusion`) всегда идут детерминированным
fast-path `fast_safety` и никогда не понижаются до agent-задачи (даже при
`KEPLER_DAEMON_AGENT_TASKS=0`); команды «стоп/тише», напоминания и
наблюдения камеры/присутствия тоже обрабатываются без модели (`fast_stop`,
`fast_notify`, `fast_record`). Неоднозначные события датчиков (например
`sound_anomaly`) и пользовательские вопросы ставятся в существующую очередь
как ограниченная autonomous agent-задача с бюджетом (по умолчанию
`steps=4`, `model_requests=4`, `tool_calls=6`, `max_ms=120000`) и строгой
политикой: локальные read-only инструменты (`view_camera`) разрешены,
запись/шелл/desktop/внешние действия и `run_subagent` запрещены, остальное
спрашивает подтверждение. Повтор того же события в пределах cooldown (30 с)
подавляется. Удалённые запросы требуют явного подтверждения
(`DISPATCH_CONFIRM`) и автоматически не исполняются. Переопределения:
`KEPLER_DAEMON_AGENT_TASKS=off|0` отключает agent-задачи (события остаются
`fast_record`), `KEPLER_DAEMON_AGENT_STEPS=1..8` меняет лимит шагов.
Результат задачи (`task_result`) попадает в родительский журнал демона, в
stdout-событии `sensor_escalation` добавляются поля `dispatch`,
`dispatch_queue_id`, `dispatch_task_id`, `dispatch_suppressed`.

Основной `kepler daemon` всегда поднимает локальный сокет-API владения
журналом/состоянием чата (`KEPLER_DAEMON_SOCKET`, иначе
`$XDG_RUNTIME_DIR/kepler/daemon.sock`, иначе `/tmp/kepler-daemon-<uid>.sock`;
права `0600`, проверка uid пира через `SO_PEERCRED`, отказ перехватить
живой сокет другого демона). Клиенты (`chat`, `chatd`, voice) для главного
журнала (`KLLM_CHAT_MAIN_JOURNAL` или `chat-main.jsonl` в каталоге сессий)
ходят через newline-JSON операции сокета: open/append/count/read/peek/
visible_back/last_role, meta, compact и ping; сокет обслуживает только этот
путь и его sidecars. Поэтому passphrase at-rest нужна только демону:
клиент без фразы читает и дописывает зашифрованный журнал, а демон сам
шифрует записи. Если демон не запущен (соединение не установлено), клиент
прозрачно работает с файлом напрямую, как раньше; если демон ответил
ошибкой, операция честно завершается ошибкой без fallback (чтобы не
дублировать append и не просить фразу у клиента). Sidecars главного журнала (`.kv`,
`.queue`, `.park`, `.allow`, `.deny`) тоже идут через сокет: бинарный blob
передаётся после JSON-строки (`sidecar_read`/`sidecar_write`), удаление —
`sidecar_remove`; сервер принимает только эти суффиксы от пути главного
журнала, лимит `.kv` — 512 МБ, tab-sidecars — 16 МБ; клиент без passphrase
читает/пишет зашифрованные sidecars, а при превышении `max` получает `-2`.
Прокси sidecars для `.kv`-снапшотов (`runtime_snap.c`) вынесен в core
`chat_sidecars.c`, чтобы libkepler/`serve` могли сохранять снапшоты без
зависимости от frontend-журнала. Сканирование и чтение по байтовому смещению
(`journal_scan` потоком строк с `done`, `journal_read_offset`) тоже идут через
сокет, так что поиск по зашифрованному журналу работает без фразы у
клиента. `tabs.state` принимается по точному пути (каталог сессий или
`KEPLER_TABS_DIR`) и тоже шифруется/читается демоном; подписи вкладок
берутся из журнала через `journal_scan`. Блокировка `.run.lock` главного
журнала — аренда у демона (`lock_try` с pid/start-id, `lock_transfer` для
фонового воркера, `lock_release`): демон держит файловую блокировку и
снимает аренду, если процесс-владелец умер; остальные журналы и случай
отсутствия демона используют локальный `kl_file_lock`. Демон при старте
проверяет на at-rest главный журнал, его `.meta`/`.summary`/`.kv` sidecars
и `tabs.state`.

`kepler daemon` при старте один раз разблокирует at-rest хранилища
(`queue.jsonl`, `schedule.jsonl`, `history.jsonl`, а также sensors/fast/
memory при активном at-rest): парольная фраза
берётся из `KEPLER_ATREST_PASSPHRASE`/`KEPLER_ATREST_PASSPHRASE_FILE`
(например, systemd `LoadCredential` с файлом `0600`) и остаётся в памяти
процесса; если зашифрованное хранилище есть, а фразы нет или она неверна,
демон завершается с явной ошибкой до запуска воркеров. В plaintext-режиме
фраза не требуется. Записи демона (включая результаты фоновых задач и
историю напоминаний) остаются зашифрованными.

Формат конверта `KEPLER-ATREST-V1` — ASCII-строки:
`kdf=pbkdf2-sha256`, `iter=210000` (допустимо 1000..5000000),
`salt=<base64 16 байт>`, `nonce=<base64 12 байт>`, `ct=<base64
шифртекст+тег 16 байт>`; строки заголовка до `ct=` входят в AAD. Ключ —
PBKDF2-HMAC-SHA256, шифрование — ChaCha20-Poly1305 (RFC 8439),
сравнение тега константное, при ошибке открытый текст затирается.
Salt переиспользуется для существующего файла, nonce — новый на каждую
запись; производные ключи кэшируются в памяти процесса. Журналы `.jsonl`
шифруются построчно append-only форматом `KEPLER-ATREST-LINE-V1
kdf=... iter=... salt=... nonce=... ct=...` (заголовок строки входит в
AAD, salt/iter берутся из первой строки, nonce новая на каждую строку):
каждая строка остаётся самостоятельной, поэтому сохраняются смещения,
дозапись, обрезка недописанного хвоста и произвольное чтение. Sidecar и
`.kv`-снапшоты используют whole-file конверт `KEPLER-ATREST-V1`.

Каталоги персональных хранилищ (`persons/`, `faces/`, `voices/`, каталог
памяти, `KEPLER_PRESENCE_DIR`, граф) создаются с правами `0700`, файлы —
`0600`. Если более старый файл хранилища найден с ослабленными правами
(`0644` и т.п.), первое чтение/конвертация автоматически ужимают его до
`0600` (на POSIX; на Windows права задаются платформой).

Прямые файловые инструменты агента и read-only команды не дают обойти
защиту: `read_file`, `list_dir`, `table_query`, `view_image`,
`search_text`, `find_files` и команды allowlist (`wc`, `ls`, `stat` и
т.п.) отказывают при обращении к персональным хранилищам (и не
перечисляют/не обходят их при рекурсивном поиске в родительском
каталоге), а классификация таких вызовов не считает их безопасными без
подтверждения. Доступ к данным остаётся через собственные API/инструменты
памяти, персон (`person_lookup` поверх `person_store_load`, прозрачно
расшифровывающего при разблокированной фразе) и присутствия.

Так же отгорожены журналы сессий (`$KLLM_CHAT_LOG_DIR` или
`~/.local/share/kepler/sessions`, основной журнал
`KLLM_CHAT_MAIN_JOURNAL`/`chat-main.jsonl`) и их sidecar-файлы
(`.summary`, `.meta`, `.queue`, `.park`, `.allow`, `.kv`): модель читает
их только через `session_search`/`session_read`, а не прямыми
файловыми инструментами и не через `find_files`/`search_text`.

Что это защищает и что нет: без парольной фразы содержимое файлов на
украденном диске/сервере не читается (остаются только метаданные размера и
имён). Это не ACL для запущенного процесса: пока ассистент разблокирован
(или фраза лежит в env/файле), владелец, память/swap процесса, терминал, а
также активный бэкенд модели (включая облачный) видят расшифрованные
данные; прямые файловые инструменты агента от персональных хранилищ и
журналов отгорожены, но подсказки промпта и активная память процесса
остаются ограничением. Потеря парольной фразы необратима.

## Фоновый наблюдатель: `kepler daemon --camera`

`kepler daemon --camera` — единственный владелец камеры и perception-воркера,
поэтому зрение живёт независимо от открытого чата и переживает его
перезапуск. Чат, напоминания и инструменты читают только
`presence.json`/`presence-events.json` (каталог `~/.local/share/kepler`,
переопределяется `KEPLER_PRESENCE_DIR`; файлы `0600`, запись атомарная).
Приватные сырые кадры на диск не пишутся; лица публикуются только как
bbox/трек/имя из явно зачисленной книги `kepler face` и score, а без
совпадения — анонимный `unknown`-трек. Для реальной камеры нужен `ffmpeg`
в `PATH`: например `kepler daemon --camera --camera-source v4l2:/dev/video0`
или `KEPLER_VIDEO_SRC=v4l2 kepler daemon --camera`. Для проверки без камеры
используется `synthetic`; модели ставятся через `kepler vision pull yunet`
и опционально `kepler vision pull sface`. Шаг 6 проверен на реальной
`/dev/video0` (v4l2, GT 740M 2 ГБ VRAM): `view_camera` с `frames:2` вернул
два кадра 640×480 и person-подсказку; распознавание известного/незнакомого
лица в подсказке и отключение через `KEPLER_CAMERA_FACES=0` покрыты
тестами с mock-бэкендом.

## Диагностика: `kepler debug`

```bash
kepler debug paths         # home/data/cache/config/state/tmp/models/runs/sessions
kepler debug config        # путь к kepler.conf и действующие значения
kepler debug agents        # режимы chat/agent/plan, инструменты, policy
kepler debug tuning        # профиль карты, оверлеи, PTX-пак/kernels, хэш и статус autotune-кэша
kepler debug formats       # контракты форматов весов, активаций и KV (--json)
kepler debug ops           # контракты операций и покрытие ONNX-исполнителя (--json)
kepler debug providers     # реализованные backend-провайдеры и их контракт (--json)
kepler debug resolve OP FMT SM R W [KERNEL]  # проверка binding (--json)
kepler debug manifest DIR  # проверка kepler.json по схеме ключей (--json)
kepler debug paths --json
kepler debug tuning --json
```

`paths` помечает `(missing)`; `config` совпадает с `kepler config` и
показывает источник (или `(defaults)`); `agents --json` отдаёт
`{agents,policy,policy_files}`.

## Движок (`kepler serve`) и порты

Порт по умолчанию — **11435** (11434 обычно занят Ollama).

- `kepler serve start [model]` поднимает резидентный движок; необязательное
  имя модели сразу загружает её через control API (`--port N`, `--host H`,
  `--ctx N`, `--idle SEC`, `--workers N`, `--devices 0,1`,
  `--group-devices 0,1,2,3` + `--split 10,21,31`, `--max-models N`,
  `--foreground/-f`;
  `--foreground` модель не предзагружает и оставляет процесс в переднем плане
  для systemd). `--workers N` (1..8, env `KEPLER_ENGINE_WORKERS`) поднимает
  N HTTP-реплик `serve`, загружая модель во все параллельно; `--devices LIST`
  (env `KEPLER_ENGINE_DEVICES`, например `0,1`) пиннит воркеры round-robin
  через `KLLM_DEVICE` (и убирает `KLLM_DEVICES` у потомка); при `--devices`
  без `--workers` число воркеров равно числу устройств. `--group-devices L`
  вместо реплик поднимает один воркер с раскладкой слоёв на все карты списка
  (`KLLM_DEVICES=L`, плюс `KLLM_SPLIT` из `--split`), несовместим с
  `--devices` и `--workers > 1`. Без `--devices`
  пиннинга нет. Каждый запрос получает наименее занятую реплику
  (`worker_active`), idle-таймер общий; `serve stop` мягко гасит все реплики.
  Старый `kepler start [опции]` — алиас. Движок держит порт и грузит модель
  по имени из API-запроса, а если имя не указано — выбранную `kepler use`
  (или `[model].file` из конфига). Планировщик держит в памяти до
  `--max-models N` моделей (env `KEPLER_ENGINE_MAX_MODELS`, по умолчанию 2,
  диапазон 1..4): каждая резидентная модель имеет свой набор реплик, запросы
  к загружающейся модели ждут её готовности, а при переполнении пула
  вытесняется самая давно не использованная простаивающая модель (занятая
  генерацией модель не выгружается). После `--idle` секунд простоя (300)
  каждая модель выгружается сама; `/api/ps` и `models`/`resident_models` в
  `/api/kepler/status` перечисляют всех резидентов.
  При SIGTERM движок мягко останавливает дочерний `serve` (даёт ему
  дописать текущий запрос/загрузку и освободить GPU; по умолчанию до 30 с,
  `KLLM_ENGINE_STOP_GRACE_SEC`), отправляет systemd `STOPPING=1` и только
  затем выходит; `READY=1` уходит после открытия порта.
- Юнит [`contrib/kepler-serve.service`](../contrib/kepler-serve.service)
  запускает именно `kepler serve start --foreground` с `Type=notify`;
  модель по умолчанию выбирается `kepler use`, порт/ctx/idle — флагами в
  `ExecStart` (по умолчанию `--idle 300`), а старый ручной `serve -m ...`
  больше не нужен. Дополнительно можно указать `ExecStartPost=... kepler
  serve start <model>`, чтобы прогрузить модель сразу после `READY=1`.
- `kepler serve status [--json]` печатает pid/порт, состояние
  `idle|loading|ready`, загруженную модель, оставшееся время до `--idle`,
  число активных запросов и модель по умолчанию; в `--json` для пула есть
  `workers`, `pool_workers`, `worker_pids`, `worker_ports`, `worker_active`,
  `resident_models`, `max_models` и массив `models`
  (в человекочитаемом виде при `workers > 1` — строка
  `workers: N live / M configured`). `kepler serve stop`
  останавливает движок целиком (модель выгружается, процесс завершается),
  `kepler serve stop <model>` / `kepler unload [model]` — только модель,
  движок продолжает слушать порт. `kepler unload` без имени выгружает
  текущую модель.
- Control API (только локально, как и остальной движок):
  `GET /api/kepler/status`, `POST /api/kepler/load {"model":...,"ctx":N}`
  (`ctx` опционален; при смене бэкенд перезапускается с новым размером),
  `POST /api/kepler/unload [{"model":...}]`,
  `POST /api/kepler/default {"model":...}`. Загрузка/выгрузка выполняются в
  отдельных потоках на соединение, поэтому статус и остальные запросы
  отвечают во время загрузки или генерации; новый `load`/`unload` отменяет
  идущую загрузку. `/api/tags`, `/api/ps`, `/api/version`, `/api/show`,
  `/props` отвечают без загрузки модели; в `/api/kepler/status` и `/props`
  есть `model_dir`. Неизвестная модель или модель вне `model_dir` в
  `/api/kepler/load` — HTTP 404.
- `serve` и движок понимают llama.cpp-совместимые запросы:
  `GET /props` (`n_ctx`, `model_path`, `model_alias`, `model_dir`,
  `default_generation_settings`), `POST /tokenize` (`content` → `tokens`,
  `eos_token_id`), `POST /completion` (`prompt`, `n_predict`,
  `stream:true|false`; SSE `data: {"content":...,"stop":bool}` и финальный
  чанк с `tokens_predicted`/`tokens_evaluated`/`timings` + `data: [DONE]`,
  либо один JSON). Движок отдаёт `/props` сразу из состояния/конфига и
  маршрутизирует `/tokenize`, `/completion` и snapshot-запросы к дочернему
  `serve`, выбирая/загружая модель по полю `model` или по выбранной
  `kepler use`; неизвестная модель — HTTP 404.
- KV-снимки сессий: `POST /api/kepler/snapshot/save` (`{"path": "..."}`) и
  `POST /api/kepler/snapshot/load` (`{"path": "...", "ids": [1, 2, ...]}`)
  активной модели. Снимок передаётся абсолютным путём `*.jsonl.kv` внутри
  разрешённых каталогов сессий (`KLLM_CHAT_LOG_DIR`,
  `$XDG_DATA_HOME/kepler/sessions`, `$HOME/.local/share/kepler/sessions`),
  без symlink; при несовпадении модели/ctx/token ids — HTTP 409, при
  отсутствии файла — 404.
- Если порт занят, `kepler serve start` сообщает об ошибке (адрес должен
  быть стабильным): поможет `--port N` или остановка занявшего порт.
  `kepler run` берёт следующий свободный порт и печатает URL.
- `kepler ps` показывает процессы и слоты из `$XDG_RUNTIME_DIR/kepler/slots`
  (fallback `~/.cache/kepler/slots`): модальность, pid, веса, VRAM, RSS,
  бэкенд, capabilities. Мёртвые/переиспользованные pid чистятся при чтении;
  `kepler ps --json` отдаёт `slots` и `slots_total`.

## API: счётчики, ctx и кэш префикса

- `prompt_eval_count` — токенов в промпте, `eval_count` — сгенерировано,
  `cached_tokens` — взято из живого KV/кэша (тогда `prompt_eval_duration` —
  только новая часть).
- Промпт длиннее `[model] ctx` даёт HTTP 413, сервер остаётся жив.
- `keep_alive` (`300`, `"5m"`, `-1`) управляет выгрузкой в движке; без него
  действует `--idle`. Явная выгрузка — `kepler unload [model]` или
  `kepler serve stop <model>` через `/api/kepler/unload`, без остановки
  движка.
- `serve` слушает `[server] host` (`127.0.0.1`); выход в сеть — только
  явным `host = 0.0.0.0`, `--host 0.0.0.0` или `KLLM_HOST`. Движок принимает
  путь к модели только внутри `model_dir` (имена и symlink’и проверяются
  через `realpath`).
- `think` (top-level или в `options`) прокидывается в шаблон;
  `chat_template_kwargs.enable_thinking=false` выключает рассуждения;
  неразмеченный текст перед `</think>` уходит в `reasoning_content`.
- `format:"json"` включает JSON-грамматику (маска логитов; корень — объект
  или массив; после завершения разрешён только EOG). JSON-схемы не
  поддерживаются (HTTP 400).

## Большой контекст и KV

- `kv_k`/`kv_v` (или `KLLM_KV_K`/`KLLM_KV_V`): `0=f16`, `1=q8_0`,
  `2=q4_0`, `3=q6_0`. q6 требует `hd=256` и только GPU-путь; CPU всегда
  считает KV в f32. Дефолт — q8_0/q8_0.
- 0.8B, ctx 40960 (VRAM 2.0 ГБ): f16/f16 — 1157 МБ, q8/q8 — 921 МБ,
  q8/q4 — 874 МБ. q6/q6 — ~14% меньше KV, чем q8, но ~18% медленнее
  prefill; decode почти не меняется; без поддержки берётся q8.
- Qwen3.5-2B (Q4_0) при ctx 40960 с q8/q8 помещается на 2 ГБ: по
  `kepler info` нужно ~1.6 ГБ, замер на GT 740M — занято ~1.6 ГБ, генерация
  работает; максимум по расчёту ~91k токенов. На 2 ГБ лучше не поднимать
  ctx выше ~49k, иначе остаётся мало запаса под драйвер и рабочий стол.
- Decode на 40k: split-K attention (чанки по 128 ключей) ~19.7 мс на
  attention-слой (~118 мс на 6 слоёв) вместо ~1.6 с; полный токен ≈ 0.17 с.
- Prefill идёт чанками до 64 токенов: плотные проекции — батчем
  (`gemv_b2/b4/b6`), последовательные части (conv-ring, GDN-scan,
  KV-append) — по токенам, результат совпадает с пошаговым (cos ≥ 0.999999).
  Hybrid-чанк по умолчанию 8 (`KLLM_PREFILL_B=1..16`), `KLLM_PREFILL_NOBATCH=1`
  возвращает пошаговый путь. 0.8B Q4_K_M, q8 KV, ctx 16384: 529 токенов —
  93.6 tok/s, 925 — 95.3, 1509 — 89.7, 5686 — 77.1.
- `ctx` включает промпт и ответ: для промпта 40960 нужен ctx больше 40960.
- Точность KV (`tests/test_attn_q8`, длины 1…40960): q8/f16 ≥ 0.9998,
  q4/f16 ≈ 0.9975; q4 заметно деградирует генерацию, включать осознанно.

Опциональные диеты памяти (по умолчанию выключены):

- `KLLM_HEAD_Q4=1` — tied LM-голова в Q4_0: 19.8 → 20.5 tok/s, −137 МБ
  VRAM, cos логитов 0.99885 → 0.99419, top-1 прежний.
- `KLLM_DIET_Q4=ffn_down,...` — Q4_0 для перечисленных классов тензоров
  (`ffn_gate,ffn_up,ffn_down,attn_qkv,attn_gate,ssm_out`); на 0.8B
  `ffn_down` даёт +1.5%, но cos падает до 0.99448, поэтому список пуст.

## Конфиг-файл

Порядок поиска: `$KEPLER_CONFIG` → `./kepler.conf` →
`~/.config/kepler/kepler.conf`. CLI и `KLLM_*` перекрывают файл.

```ini
[model]
dir = ~/models          # где искать *.gguf
file =                  # модель по умолчанию (пусто = спрашивать/искать)
ctx = 8192              # или `auto` — под свободную VRAM
backend = auto          # auto | gpu | cpu
n_gpu_layers = -1       # -1 все, 0 cpu, N последних слоёв на GPU
kv_k = q8_0            # f16 | q8_0 | q6_0
kv_v = q8_0            # f16 | q8_0 | q4_0 | q6_0
flash = 1               # принят для совместимости; плитка prefill всегда

[runtime]
threads = 0             # 0 = решает CPU-путь
reserve_mb = 0          # 0 = auto: clamp(5% VRAM, 64..512 MB)
seed = 1234
place = auto            # auto | voice_gpu | voice_cpu | llm_cpu | sequential

[sampling]
temperature = 0.70
top_k = 20
top_p = 0.80
min_p = 0.0
repeat_penalty = 1.05
repeat_last = 64
n_predict = 1024

[server]
host = 127.0.0.1
port = 11435
```

Проверка: `kepler config`, `kepler info <model>`.

## План по памяти

`kepler info` читает только заголовок GGUF и считает:

- `weights` — размер данных после выравнивания (`file - data_start`);
- `kv` — `2 × n_attn_layers × n_head_kv × head_dim × ctx × kv_elem`
  (`kv_elem`: f16=2, q8_0=1, f32=4);
- `state` — рекуррентное состояние + conv-кольцо;
- `scratch` — logits/scores/векторы/запас CUDA graph;
- `reserve` — `reserve_mb`.

Печатается строка `vision:` (совместимый `mmproj` или `none` с причиной),
в `--json` — поле `vision`. Итог:
`gpu = weights(gpu_layers) + kv + state + scratch + reserve`, сравнение с
`cuMemGetInfo`. Если не влезает, `kepler run` уходит на CPU (или `--force`).

```
arch:    qwen35
layout:  24 layers (6 attn + 18 recurrent), hidden 1024, vocab 248320
weights: 513.8 MB
ctx:     8192 tokens, kv K=q8_0 V=q8_0 (48.8 MB total), state 19.3 MB
scratch: 33.3 MB compute + 256.0 MB reserve
gpu:     871.1 MB needed (24/24 layers on gpu)
device:  NVIDIA GeForce GT 740M total, 2.0 GB free 1.9 GB
verdict: fits in VRAM
```

Поддерживаются гибридный **qwen35**, экспериментальный плотный **qwen3**
(GPU/CPU/гибрид, KV по умолчанию f16) и **gemma4** (E2B; текст/звук пока
CPU-only, vision-энкодер умеет GPU). Gemma 4 vision — через
`mmproj` семейства `gemma4v` (`KEPLER_VISION_GPU=1/0`), звук — `gemma4a`
(библиотечный `audio.h`, `rt_feed_audio`; `--mic`/`--mic-file` — ASR).

`serve` дополнительно учитывает RAM: репак весов ≈1.125 байта/вес, KV,
состояние, буферы и снапшот (`KLLM_SNAP=0` выключает). GGUF читается через
`mmap` и отпускается (`MADV_DONTNEED`) полосами `KLLM_REPACK_BAND=64`, пик
не включает вторую копию:

| модель | файл GGUF | пик загрузки | веса после загрузки |
|---|---:|---:|---:|
| 0.8B Q4_K_M | 533 МБ | ~0.76 ГБ | ~0.70 ГБ |
| 4B Q4_K_M | 2.74 ГБ | ~3.5 ГБ | ~3.4 ГБ |

При оффлоаде хост-копии слоёв на GPU отпускаются (`qw_layer_drop_host`):
4B с 14 слоями на GPU — −1.23 ГБ; пик `VmHWM` 3.74 ГБ, после запросов
RSS 3.16–3.26 ГБ, swap 0 (`KLLM_KEEP_HOST=1` оставляет копии для отладки).
4B при ctx 16384 достигает ~5–6 ГБ: на 8 ГБ машине это одна модель.

## Чат: режимы, инструменты, политики

`kepler chat` имеет режимы `chat` / `agent` / `plan` (`--mode` или `/mode`,
также `Shift+Tab`). Смена режима не сбрасывает историю/KV: добавляется
короткое примечание и актуальные схемы инструментов.

| режим | инструменты | что делает |
|---|---|---|
| `chat` | нет | обычный диалог, потоковый ответ |
| `agent` | `read_file`, `list_dir`, `view_image`, `view_camera`, `list_devices`, `listen_mic`, `speak`, `find_files`, `search_text`, `table_query`, `fetch_url`, `web_search`, `read_page`, `browser_action`, `memory_save`, `memory_recall`, `memory_extract`, `memory_forget`, `person_lookup`, `enroll_speaker`, `transfer_owner`, `session_search`, `session_read`, `graph_query`, `graph_link`, `schedule_add`, `schedule_list`, `schedule_cancel`, `queue_list`, `queue_add`, `queue_cancel`, `run_subagent`, `write_file`, `write_doc`, `write_report`, `edit_file`, `undo_edit`, `run_command`, `check_command`, `change_log`, `calculate`, `screenshot`, `open`, `volume`, `player`, `brightness`, `notify`, `system_info`, `list_processes`, `kill_process`, `list_windows`, `window`, `active_window`, `clipboard_read`, `clipboard_write`, `type_text`, `press_key`, `mouse` | читает/правит файлы и документы, помнит факты, ищет по журналам сессий, ставит локальные напоминания, управляет фоновой очередью, ищет в сети и локально, читает вкладки браузера и управляет ими, запускает команды и управляет рабочим столом |
| `plan` | `read_file`, `list_dir`, `view_image`, `list_devices`, `find_files`, `search_text`, `table_query`, `fetch_url`, `web_search`, `read_page`, `memory_recall`, `person_lookup`, `memory_extract`, `session_search`, `session_read`, `graph_query`, `schedule_list`, `queue_list`, `check_command`, `change_log`, `calculate`, `system_info`, `list_processes`, `list_windows`, `active_window`, `clipboard_read` | только чтение (файлы, поиск, веб, память, журналы сессий, напоминания, очередь, безопасные проверки, система, буфер обмена); без записи, команд и управления рабочим столом |

- Промпт режимов `agent`/`plan` короткий и на английском: инструменты
  перечисляются компактными строками `name(param,opt?:type): описание`
  вместо повторения JSON-схем в каждом запросе (полные схемы остаются в
  `ChatTool` для Gemma и OpenAI-совместимого API/облачного шлюза); блок
  всех 60 инструментов агента занимает ~2k токенов и помещается в ctx
  4k вместе с историей и ответом. В начало каждого не-raw пользовательского
  хода подставляется `[Local time: HH:MM, Weekday, YYYY-MM-DD. ...]`, чтобы
  модель отвечала на вопросы о времени/дате без вызова инструментов.
  `view_camera` (только в `agent`, не в `plan`) по явному подтверждению
  делает свежий кадр 640×480 через `video_capture` (источник
  `KEPLER_VIDEO_SRC`, затем доступная `/dev/video0`, иначе `synthetic`), кладёт его во временный
  BMP и отдаёт существующему `view_image`/VLM-пути как inline-маркер.
  Агент сам решает, когда смотреть/слушать (вопрос о комнате, людях,
  звуке, неясная сцена/голос), а не гоняет VLM на каждый ход — в промпте
  прямо указан лимит 2 ГБ VRAM; `view_camera` принимает только alias/room,
  `frames` 2..4 — для движения, `listen_mic` — только по необходимости,
  1..15 с, с подтверждением перед записью и без записи разговоров.
  Описывать нужно только то, что вернул инструмент, честно отмечать
  неуверенность и не угадывать имена незнакомых лиц. Подтверждения,
  бюджет, cooldown и audit для `view_camera`/`listen_mic`/`speak`
  сохраняются.
  К результату `view_camera` добавляется компактная person-подсказка из
  кадра: локальные YuNet/SFace (`perception_engine_backend`) находят лица,
  сравнивают с явно зачисленной книгой `kepler face` и общим person store
  и печатают имена/роли/`person_id`/статус/score и число незнакомых лиц
  (`no faces detected`, если лиц нет); ошибка детектора молча пропускает
  подсказку, `KEPLER_CAMERA_FACES=0` её отключает. Лицо — только подсказка
  присутствия, не авторизация для owner-only действий; сырой кадр и
  результат распознавания на диск не сохраняются.
  Для нескольких комнат/камер задаётся реестр
  `KEPLER_CAMERAS="room1=v4l2:/dev/video0, room4=synthetic"` или общий
  реестр устройств `KEPLER_DEVICES` (по строке на устройство:
  `alias=kind:source[|room=...][|zone=...][|caps=...][|label=...]`;
  `kind` = `camera`/`mic`/`speaker`/`sensor`/`switch`, по одному устройству
  на строку, атрибуты `|` или `;`; без `KEPLER_DEVICES` работает fallback
  на `KEPLER_CAMERAS` с разделителями `,`/`;`/`\n`). Модель передаёт только alias из списка
  (`view_camera`: `device`/`room`/`camera`), без произвольных путей/URL;
  для обзора можно запросить `frames` 1..4 и `interval_ms` (0..2000, по
  умолчанию 300) — вернётся серия отдельных временных кадров-маркеров.
  `list_devices` (read-only, доступен и в `plan`) показывает алиасы,
  типы, комнаты и возможности без источников/путей/URL; `listen_mic`
  (`device`, `seconds` 1..15) пишет с микрофона, обрезает тишину,
  прогоняет локальный ASR и возвращает расшифровку (сырое аудио не
  сохраняется); `speak` (`device`, `text`) озвучивает текст локальным TTS.
  `listen_mic` и `speak` требуют подтверждения и пишутся в audit; для
  аудиоустройств всегда доступен системный алиас `default`. При активном
  реестре карта устройств добавляется в agent-правила; неизвестный alias
  отклоняется со списком доступных.
  Временные файлы удаляются в конце хода (и при выходе процесса); в
  историю, журнал и `/resume` вместо пути пишется
  `[ephemeral camera frame: image not kept]`, профиль-медиа не
  сохраняется. Повторный вызов в пределах cooldown и лимита кадров
  отклоняется: `KEPLER_CAMERA_COOLDOWN_MS` (по умолчанию 10000),
  `KEPLER_CAMERA_BUDGET` (30, максимум 256; 0 — всегда отказ; burst
  расходует кадры по числу снимков), `KEPLER_CAMERA_WINDOW_MS`
  (3600000), `KEPLER_CAMERA_TIMEOUT_MS` (3000, максимум 60000).
  Неудачный захват не расходует cooldown и бюджет; вызов всегда требует
  подтверждения и пишется в audit. Для `listen_mic` источники `file:`/`wav:`
  и `KEPLER_ASR_CMD` используются в тестах; `speak` с `AUDIO_OUT_CMD`
  (`null`/`discard`/`cmd:...`) выбирает вывод.
  Ожидание заголовков `/completion` при холодном префилле — 180 с, а
  ошибка удалённой генерации сохраняется в `last_error` (`spoken_answer`
  остаётся пустым и TTS не читает сырой текст ошибки).
- Без модели открывается полноэкранный выбор; выбор сохраняется в
  `chat.conf`. `/model [путь]`, `/models`, `/ctx [N]` — смена модели/ctx
  внутри процесса с сохранением истории (при ошибке модель откатывается).
  `llama://host:port` — удалённый llama.cpp или движок `kepler serve`
  (`/props`, `/tokenize`, `/completion`; KV-снимки через
  `/api/kepler/snapshot/save|load` движка; автообнаружение портов
  8080–8085/18080 или `KLLM_ENGINE_PORTS`). Если локальный движок
  `kepler serve` запущен (реестр `$HOME/.local/share/kepler/engine.json` или
  `KEPLER_ENGINE_PORT`), `kepler chat` с локальным GGUF (путём внутри
  `model_dir` движка или именем модели) сам просит движок загрузить модель
  через `/api/kepler/load` и подключается к нему как `llama://`-клиент;
  журнал, `.meta` и KV-снимки при этом остаются локальными для chat.
  `KLLM_CHAT_ENGINE=0` отключает авто-подключение и оставляет in-process
  режим (он же используется для `--image`/`--mmproj`/`--raw`). В режиме
  движка `/model` и `/ctx` переключаются на месте через движок, сохраняя
  интерфейс, журнал и историю (история пересобирается, если влезает);
  модель вне `model_dir` отклоняется с сохранением прежней, ошибка загрузки
  возвращает прежнюю модель.
- Интерактивный TUI в TTY не блокируется на загрузке модели: модель
  грузится и ходы выполняются в фоновом worker-потоке. Введённые во время
  хода сообщения встают в очередь (`[queued: N]`) и выполняются строго по
  порядку; очередь лежит в `<journal>.queue`, переживает аварийный выход и
  подхватывается при `/resume` этой сессии, а после опустошения файл
  удаляется. `/status` показывает `idle`/`loading`/`generating`, модель,
  бэкенд, ctx, очередь и состояние движка; `/stop`, одиночный Esc или
  `Ctrl+C` прерывают генерацию (загрузка модели не отменяется). Пока
  worker занят, разрешены только `/stop`, `/status`, `/settings`, `/lang`,
  `/speak`, `/help`, `/keys` и выход. `/settings` в это время применяет безопасные
  поля интерфейса сразу, а смену модели/ctx откладывает до освобождения
  worker'а; `/model` и `/ctx` в TUI ставят фоновую загрузку/перезагрузку и
  при ошибке откатывают модель, ctx и `chat.conf`.
- Вкладки сессий: набор открытых журналов и активная вкладка хранятся в
  `tabs.state` рядом с журналами (`KEPLER_TABS_DIR` переопределяет каталог)
  и восстанавливаются при открытии TUI; пропавшие журналы вычищаются.
  `/tab new`, `/tab N`, `/tab close [N]`, `/tabs` управляют вкладками, в
  строке заголовка `*` — активная, `!` — ждёт подтверждения, `+` — есть
  очередь. Очередь каждого журнала (`<journal>.queue`) продолжают фоновые
  worker'ы `chat --session-worker <journal>` (соседний `chat` или
  `KEPLER_CHAT_BIN`), стартующие при закрытии TUI, переключении вкладки и
  после `/approve`; `<journal>.run.lock` гарантирует один worker на журнал,
  припаркованная вкладка без `<journal>.allow` не запускается. Если
  инструменту нужно подтверждение, ход паркуется в `<journal>.park`
  (`tool=`, `args=`, `message=`, `call_id=`, `hash=`, `since=`), сообщение
  возвращается в начало очереди; `/approve` превращает парк в одноразовый
  `<journal>.allow` с тем же `tool=`, `hash=` и `call_id=` и будит worker,
  `/deny` удаляет парк, разрешение и сообщение из очереди и запоминает
  отпечаток аргументов в `<journal>.deny`, чтобы тот же вызов не спрашивали
  снова. Отпечаток — 128-битный FNV-1a хеш `tool+args`; одноразовое
  разрешение и always-подтверждения в памяти действуют только на точное
  совпадение аргументов, а не на одно имя инструмента.
- `cloud://MODEL` — локальный OFM-шлюз
  (`KEPLER_CLOUD_URL`/`KEPLER_CLOUD_KEY`, ключ из
  `~/.local/share/ofm/settings.json`); ответы SSE, `tool_calls`
  перекладываются в Qwen XML; KV-снимков нет, `/resume` переигрывает
  историю из журнала.
- `write_file`/`write_doc`/`write_report`/`edit_file`/`undo_edit`/`run_command`/MCP и инструменты ввода/буфера обмена/запуска,
  а также `read_page`, `browser_action`, `memory_save`/`memory_forget`,
  `enroll_speaker`/`transfer_owner`,
  `schedule_add`/`schedule_cancel`, `queue_add`/`queue_cancel`,
  `sensor_policy_set`, `run_subagent`, `graph_link` (`open`,
  `volume`, `player`, `brightness`, `notify`, `kill_process`, `window`,
  `clipboard_read`, `clipboard_write`, `type_text`, `press_key`, `mouse`)
  спрашивают подтверждение (Enter/`н`/`y` — один раз, `т`/`n` — отказ,
  `ф`/`a` — always в сессии). Решение по умолчанию принимается по
  конкретному вызову: read-only действия смешанных инструментов
  (`run_command` с разрешённой командой вроде `git status`, `volume get`,
  `player status`, `brightness get`, `window list`) не спрашивают, а
  изменяющие аргументы, чувствительное чтение (`read_page`,
  `clipboard_read`), `browser_action` и неизвестные/MCP-инструменты просят
  подтверждение. `--allow-tools` отключает вопросы, `--auto`
  подтверждает только `ask` (но не `deny`). `find_files`, `search_text`,
  `table_query`, `fetch_url`, `web_search`, `memory_recall`, `person_lookup`, `memory_extract`, `session_search`,
  `session_read`, `graph_query`, `schedule_list`, `queue_list`,
  `active_window`, `list_windows`, `system_info`, `list_processes`,
  `calculate`, `check_command` (только разрешённые read-only проверки),
  `sensor_policy_get` и `change_log` читают и разрешены без вопроса, как и
  `screenshot`. Ресурс политики для
  `fetch_url` — URL, для
  `web_search` — канонизированный запрос, для `read_page` — `tab:<N>`,
  для `browser_action` — `tab:<N>:<action>`, для
  `memory_save`/`memory_forget` — `<scope>/<key>[@<speaker>]` (для
  `all=true` — `scope:<scope>` или `*`), для `memory_recall` — запрос,
  иначе `scope:<scope>`/`*`; для `enroll_speaker` — `voice:<name>`, для
  `transfer_owner` — `voice:owner`; для `schedule_add` — заголовок напоминания
  (по умолчанию `Reminder`), для `schedule_list` — `schedule`, для
  `schedule_cancel` — `id:<N>`, для `queue_list`/`queue_add` — `queue`,
  для `queue_cancel` — `id:<N>`, для `run_subagent` — роль (`research` по
  умолчанию), для `check_command` — командная строка,
  для `calculate` — выражение.
- `find_files` (без подтверждения) рекурсивно ищет под `path` (по умолчанию
  текущий каталог) файлы и каталоги, у которых относительный путь содержит
  `query` без учёта регистра (ASCII и кириллица). Результат — заголовок
  `find: N matches ...` и отсортированные относительные пути (каталоги с `/`);
  `limit` — по умолчанию 20, максимум 200. Символические ссылки-каталоги не
  обходятся, псевдофайловые системы `proc`/`sys`/`dev`/`run` под `/`
  пропускаются, глубина ограничена 16, счётчики обрезаны до 50000 записей и
  2000 совпадений, а недоступные каталоги отмечаются в конце вывода.
- `search_text` (без подтверждения) рекурсивно ищет `query` без учёта регистра
  (ASCII и кириллица) в текстовых файлах под `path` (по умолчанию текущий
  каталог) и выводит заголовок `search: N matches ...`, затем строки
  `<путь>:<строка>: <текст>` (до 240 байт, управляющие символы заменены
  пробелами), отсортированные по пути и номеру строки. `limit` — по умолчанию
  20, максимум 200. Бинарные файлы (NUL-байт), файлы больше 1 МиБ и каталоги
  `.git` пропускаются, симлинки-каталоги не обходятся, псевдофайловые системы
  `proc`/`sys`/`dev`/`run` под `/` пропускаются, глубина ограничена 16,
  обход — 50000 записей и 2000 совпадений.
- `table_query` (без подтверждения, только чтение) — нативный разбор
  CSV/TSV/XLSX без Python/внешних zip/офисных пакетов: разделитель
  определяется по первому ряду (`,`/`;`/tab/`|`), для `.tsv`/`.tab` —
  tab, либо задаётся `delimiter`; `.xlsx`/`.xlsm` читаются встроенным
  ZIP-ридером (stored и Deflate через общий zlib/Deflate-декодер),
  поддерживаются `sharedStrings`/inline-строки, rich-text `<r><t>`,
  XML-сущности/числовые ссылки и выбор листа `sheet` (по умолчанию
  первый; отсутствующий лист перечисляет доступные); заголовок автоопределяется (первая
  строка — непустые уникальные нечисловые имена, во второй есть число),
  `header:true/false` переопределяет. Ячейки обрезаются по пробелам,
  кавычки и `""`/переносы внутри поддерживаются; строки с лишними/недостающими
  полями и незакрытыми кавычками не выбрасываются, а считаются в
  `parse_errors`/`errors` (до 5 сообщений), нечисловые значения при
  `agg` — в `invalid_cells`. `where` — условия через `&&`/`and`
  (`= == != < <= > >= contains startswith endswith`; числа сравниваются
  численно, строки без учёта регистра ASCII/кириллицы), `sort` +
  `desc`, `group_by` + `agg` (`count`, `sum:col`, `avg:col`, `min:col`,
  `max:col`), `limit` 1–500 (по умолчанию 100), `offset`. Без
  сортировки/группировки строки читаются потоково; с ними — до 100000
  строк/32 МиБ (флаг `partial`). Файл до 64 МиБ, до 256 колонок, ячейка
  до 4096 байт (для xlsx — 64 МиБ архив/запись, до 200000 строк и 256
  колонок). Ответ — компактный JSON: `file`, `format` (`csv`/`tsv`/`xlsx`),
  `delimiter`,
  `columns`, `rows`, `total_rows`, `matched`, `returned`, `offset`,
  `groups`, `parse_errors`, `invalid_cells`, `elapsed_ms`, `cells_per_sec`,
  `partial`/`has_more`, `errors`. Сценарий: отчёт/таблица в CSV → фильтр/
  агрегат в движке (`table_query`) → при необходимости `write_doc` в
  `.xlsx`/`.docx`/`.pdf`.
- `fetch_url` (без подтверждения, только чтение) загружает http:// или
  https:// страницу через установленный `curl` (argv без shell) и возвращает
  `title`, `url`, `content-type`, разделитель `---` и читаемый текст. HTML
  и XHTML очищаются от `<script>`, `<style>`, `<noscript>`, `<svg>`,
  `<template>`, комментариев, а также от `<nav>`, `<header>`, `<footer>`,
  `<aside>` и блоков с class/id `nav/menu/banner/breadcrumb/cookie/share/...`, основные сущности и числовые ссылки
  раскрываются, блочные теги дают переносы, пустые строки схлопываются;
  обычный текст сохраняется с нормализованными переводами строк; JSON/XML
  отдаются как текст. `max_chars` — 8000 по умолчанию, максимум 48000,
  обрезка помечается `[truncated]` с подсказкой повторить запрос с большим `max_chars`; заголовок ограничен 300 символами, тело
  ответа — 2 МиБ. Отвергаются не-HTTP схемы (`file://`), URL с
  логином/паролем, управляющие символы и обратные слэши, локальные имена
  (`localhost`, `*.localhost`, `*.local`, `*.internal`, `*.home.arpa`) и
  приватные/служебные адреса (`0/8`, `10/8`, `100.64/10`, `127/8`,
  `169.254/16`, `172.16/12`, `192.168/16`, `198.18/15`, multicast,
  `::1`, `fc00::/7`, `fe80::/10`, `2001:db8::/32` и т.п.). Каждый
  DNS-ответ и каждый редирект проверяются заново (до 5 переходов),
  выбранный публичный IP закрепляется через `curl --resolve`; таймауты
  подключения 5 с и запроса 15 с, `--proto =http,https`, редиректы следуют
  вручную. Бинарные тела (NUL-байт), неподдерживаемые типы
  (`application/pdf` и др.), HTTP 4xx/5xx, таймаут и отсутствие `curl`
  возвращают конкретную ошибку; временный файл тела удаляется. Успешно
  извлечённые страницы кэшируются в `$XDG_CACHE_HOME/kepler/web` (иначе
  `~/.cache/kepler/web`): каталог `0700`, файлы `0600`, атомарная запись
  через temp+rename, не более 200 записей и 32 МиБ, лишние вытесняются по
  времени изменения; `KEPLER_WEB_CACHE=0` отключает кэш. `offline=true`
  читает страницу только из кэша (без сети и `curl`), возвращает
  `cache: hit (fetched ...)` и `[truncated]` при `max_chars`, а для
  отсутствующей страницы — ошибку `no cached copy ... (offline)`.
- `web_search` (без подтверждения, только чтение) ищет через `curl` по
  шаблону `KEPLER_WEB_SEARCH_URL` (по умолчанию
  `https://lite.duckduckgo.com/lite/?q={query}`): все вхождения `{query}`
  заменяются percent-кодировкой канонизированного запроса (пробелы
  схлопываются, до 512 байт), а при отсутствии плейсхолдера дописывается
  `?q=` или `&q=`. `limit` — по умолчанию 5, максимум 10. Результат —
  `search: N results for "<запрос>"` и блоки `[N] <заголовок>`, URL и
  сниппет для цитат; HTML-выдача DuckDuckGo (`result-link`/`result__a`,
  `result-snippet`/`result__snippet`, редиректы `uddg`) разбирается нативно,
  как и JSON `{"results":[{"title","url","content"}]}` (SearXNG
  `format=json` или собственный индекс; тело, начинающееся с `{`/`[`,
  распознаётся как JSON). Локальные и приватные URL в результатах
  отфильтровываются, а к самому эндпоинту применяются те же проверки схемы,
  DNS/приватных адресов, лимит тела 2 МиБ и ручные редиректы, что у
  `fetch_url`; HTTP-ошибки, неверный JSON и отсутствие `curl` возвращают
  конкретную ошибку. Ресурс политики — канонизированный запрос
  (`policy web_search ... allow|ask|deny`). С `offline=true` поиск
  выполняется локально по кэшированным страницам без сети: запрос
  разбивается на слова (до 16), каждое слово без учёта регистра (ASCII и
  кириллица) должно встречаться в заголовке, URL или тексте, результаты
  ранжируются (заголовок, URL, текст; свежие выше) и выводятся как
  `search: N cached results ...` со сниппетами вокруг совпадения; пустой
  кэш даёт `search: 0 cached results ...`, а отключённый кэш — конкретную
  ошибку.
- `read_page` (с подтверждением, локально только чтение, но даёт доступ к
  содержимому браузера) читает открытую вкладку Chromium/Chrome нативным
  CDP-клиентом без `curl`, shell и внешних помощников по `KEPLER_CDP_URL`
  (по умолчанию `http://127.0.0.1:9222`; допустимы только loopback
  `127.0.0.1`/`localhost`/`[::1]` с портом). Сначала запрашивается
  `/json/list` (только `type=page`), затем один `Runtime.evaluate` по
  WebSocket к выбранной вкладке. Вывод: `tabs: N`, строки
  `[i] [* ]<заголовок> - <url>` (до 64 вкладок, остальные считаются как
  `... N more tabs`), `tab: N/M`, `title`, `url`, `text` (нормализованные
  пробелы, без скриптов и стилей; `max_chars` — по умолчанию 8000, максимум
  48000, обрезка отмечается `[truncated]`) и `links: N (showing K)` со
  строками `[i] <подпись> - <url>` только для http(s) (`max_links` — по
  умолчанию 20, максимум 100, `0` скрывает ссылки). `main=true` включает
  извлечение основного текста: приоритет у `<article>`/`<main>`/
  `role="main"`, иначе выбирается контейнер с наибольшим объёмом абзацев
  при штрафе за ссылки, лишние дочерние узлы и классы/идентификаторы
  `nav/menu/header/footer/sidebar/comment/advert/promo/related/share/
  breadcrumb/banner`; заголовок вывода меняется на `text (main):`.
  `errors=true` дополнительно включает `Log.enable` и отдаёт раздел
  `console_errors: N` со строками `[i] <source>: <text> (<url>)` для
  записей уровня `error` (консольные исключения и сетевые ошибки, до 20
  строк, остальные считаются как `... N more errors`); предупреждения
  отбрасываются.
  `tab` — 1-based номер вкладки (по умолчанию 1). Каждый
  `webSocketDebuggerUrl` обязан быть loopback и на том же порту; неверный/
  недоступный `KEPLER_CDP_URL`, выход `tab` за диапазон, отсутствие вкладок
  и ошибки CDP дают конкретную ошибку. Ресурс политики — `tab:<N>`
  (`policy read_page ... allow|ask|deny`).
- `browser_action` (с подтверждением, недоступен в `plan`) управляет
  открытой вкладкой Chromium/Chrome через тот же loopback CDP-клиент:
  `action=navigate` (обязателен `url` только `http://`/`https://`, до 2048
  байт, без управляющих символов; через `Page.navigate`, ошибка
  `errorText` возвращается как `navigation failed: ...`), `reload`
  (`Page.reload`), `back`/`forward` (`history.back/forward`), `click`
  (обязателен CSS `selector` до 512 байт, без управляющих символов;
  прокрутка к элементу и `click()`/`MouseEvent`), `fill` (`selector` и
  `value` до 4096 байт; устанавливает значение через нативный setter
  `HTMLInputElement`/`HTMLTextAreaElement`/`HTMLSelectElement`, шлёт
  события `input` и `change`). Пользовательские строки передаются в
  страницу только как JSON/JS-литералы; отсутствие элемента — конкретная
  ошибка `selector not found on tab N`. Вывод — короткая строка
  `navigated tab N to URL`, `reloaded tab N`, `went back/forward on tab N`,
  `clicked/filled <selector> on tab N`. Ресурс политики —
  `tab:<N>:<action>` (`policy browser_action ... allow|ask|deny`).
- `read_file` (без подтверждения, доступен в `plan`) читает текстовый файл
  пронумерованными строками (`offset`/`limit`, обрезка помечается
  `[truncated]`) и отвергает бинарные файлы с NUL-байтом. Если в первых
  1024 байтах есть `%PDF-`, файл разбирается нативно без библиотек и
  утилит: объекты и потоки (`FlateDecode` собственным zlib/Deflate-декодером,
  `ASCIIHexDecode`/`ASCII85Decode`), объектные потоки `/ObjStm`, дерево
  страниц с наследуемыми ресурсами, `/ToUnicode` CMap (`bfchar`/`bfrange`/
  `codespacerange`, Type0 `Identity-H`) и простые шрифты WinAnsi; из
  контента берутся текстовые операторы (`Tj`/`TJ`/`'`/`"`, `Td`/`TD`/`Tm`/
  `T*`), а результат выдаётся теми же нумерованными строками с
  `offset`/`limit`. Зашифрованный или повреждённый PDF возвращает
  конкретную ошибку. Если у PDF нет селектируемого текста (скан/только
  изображения), `read_file` рендерит запрошенные страницы (`offset` —
  первая страница, `limit` — число страниц, по умолчанию 1, максимум 4)
  опциональным `pdftoppm` (poppler) в 144 DPI, таймаут 20 с на страницу,
  без shell, в приватный кеш `$XDG_CACHE_HOME/kepler/pdf-pages` (каталоги
  `0700`, PNG `0600`). Затем для каждой страницы опционально запускается
  OCR-помощник `tesseract` (`tesseract PNG stdout [-l lang]`, argv без
  shell, таймаут 20 с и до 256 КиБ текста на страницу; `KEPLER_OCR_HELPER`,
  `KEPLER_OCR_LANG`), результат кешируется рядом с PNG в `.ocr` (`0600`,
  версионированный заголовок с ключом helper+язык; повреждённый кеш
  перестраивается). Распознанные страницы возвращаются как `Page N:` с
  текстом, а нераспознанные — инлайн-маркерами `RT_IMG`
  (`\x01IMG:путь\x01`) для зрения модели; если OCR не дал текста или
  отключён (`KEPLER_PDF_OCR=0`), все страницы отдаются изображениями.
  `KEPLER_PDFTOPPM=путь` переопределяет `pdftoppm`, `KEPLER_PDF_RENDER=0`
  отключает рендер; при отсутствии `pdftoppm` или его сбое возвращается
  исходная ошибка «no extractable text». Лимиты — 64 МиБ файла и 8 МиБ
  текста; не-PDF бинарные файлы по-прежнему отвергаются как раньше.
- `write_doc` (с подтверждением; ресурс политики — путь) создаёт документ
  из markdown-подобного `content`: заголовки `#`…`######`, абзацы (строки
  склеиваются пробелом), маркированные `- `/`* `, нумерованные `1. ` и
  правило `---`/`***`/`___`. Форматы: `txt`, `md`, `csv` (как есть), `json`
  (проверяется `kl_json`), `html` (готовая страница со стилями, экранирует
  текст, `**жирный**`, `*курсив*`, `` `код` ``), `docx` (WordprocessingML:
  заголовки, жирные шапки, списки, границы, поля A4), `xlsx` (входной
  `content` — CSV с кавычками/запятыми/переводами строк до 10000 строк и
  256 колонок; числа пишутся числами, остальное inline-строками), `pptx`
  (PowerPoint: `#`/`##` и `---` начинают новый слайд, `###` — жирный
  подзаголовок, остальные абзацы и списки идут на слайд; заголовок первого слайда
  берётся из `title`, если не задан `#`/`##`; ширина 16:9) и `pdf`
  (A4, перенос по метрикам глифов, автоматические страницы, заголовок,
  списки и правила; TrueType-шрифт встраивается как Type0/CIDFontType2
  Identity-H с картой ToUnicode, поэтому кириллица копируется и ищется;
  инлайн-маркеры снимаются). Шрифт для PDF — путь из `KEPLER_PDF_FONT` или
  первый доступный из DejaVu Sans, Liberation Sans, FreeSans, Noto Sans,
  `~/.local/share/fonts`, `~/.fonts`; без шрифта — конкретная ошибка.
  Формат — расширение пути (`html`/`htm`, `md`/`markdown`) или `format`;
  `title` — `<title>`/шапка DOCX/заголовок PDF/имя листа XLSX/титул PPTX
  (до 31 байта, запрещённые символы заменяются на `_`).
  `.docx`/`.xlsx`/`.pptx` собираются нативным ZIP-писателем (stored, CRC32)
  без `zip` и офисных пакетов; XML экранируется, кириллица UTF-8 без
  шрифтов. Лимиты: 1 МиБ входа, 16 МиБ выхода; запись атомарная (temp +
  `rename`).
- `write_report` (с подтверждением; ресурс политики — путь) собирает
  структурированный документ из `title` (обязательно), `subtitle`,
  `summary`, `content`, `author`, `date`, `to`, `lang` (`ru` по умолчанию
  или `en`) и `sources` по шаблону `template`:
  - `report` (по умолчанию) — заголовок/метаданные, раздел `## Кратко` с
    `summary`, тело `content` и финальный `## Источники`;
  - `brief` — одностраничная выжимка, `summary` идёт вводным абзацем без
    отдельного заголовка;
  - `memo` — шапка `Кому: … · От: … · Дата: …` (`To/From/Date` для `en`)
    плюс `summary`/`content`;
  - `slides` — титульный слайд, слайд «Кратко», слайды из `#`/`##`-разделов
    `content` (перед телом ставится `---`) и слайд источников.
  `sources` — JSON-массив строк или объектов `{title,url,note}` (до 100;
  поля сворачиваются в одну строку, части объекта соединяются через ` — `);
  источники нумеруются `1. …` в порядке массива и выводятся финальным
  разделом, так что ссылки `[1]` в тексте сохраняют смысл. Форматы: `txt`
  (Markdown-блоки как читаемый текст), `md`, `html`, `docx`, `pdf`, `pptx`
  — из расширения или `format`; таблицы/`xlsx` — через `write_doc`. Нужно
  хотя бы одно из `content`/`summary`; неизвестный шаблон/язык/формат,
  кривой JSON источников, пустой источник, поля длиннее 512 байт, источник
  длиннее 2048 байт или больше 100 источников дают конкретную ошибку;
  лимит отчёта — 1 МиБ. Рендер идёт через те же нативные писатели и
  атомарную запись, что у `write_doc`. Сценарий: `web_search`/`fetch_url` →
  `write_report` (выжимка/отчёт/слайды с источниками), таблица — `write_doc`
  с `.xlsx`.
- `edit_file` (с подтверждением; ресурс политики — путь) правит существующий
  текстовый файл двумя способами: точной заменой `old`→`new` (одно вхождение;
  при нескольких — ошибка с числом совпадений, `replace_all=true` заменяет
  все) или стандартным unified diff в `patch` (один файл, несколько `@@`
  хунков, проверяет совпадение контекста/удаляемых строк, понимает
  `\ No newline at end of file`, сохраняет `LF`/`CRLF`). Файл до 1 МиБ;
  бинарные (NUL), картинки, симлинки и не-regular файлы отвергаются;
  запись атомарная (temp+fsync+rename) с сохранением POSIX-прав. Перед
  записью прежнее содержимое сохраняется как снимок undo, а в
  `$KEPLER_EDIT_DIR/changes.jsonl` (по умолчанию
  `$XDG_STATE_HOME/kepler/edit` или `~/.local/state/kepler/edit`, каталог
  `0700`, файлы `0600`) добавляется запись с id, путём, размерами и
  64-битным хешем FNV-1a до/после; при ошибке журнала запись откатывается.
- `undo_edit` (с подтверждением; ресурс политики — путь или `*`) откатывает
  последнюю undoable-правку (или по `id`, или последнюю для `path`),
  проверяя, что текущий файл всё ещё совпадает с после-состоянием правки;
  если файл менялся — конкретная ошибка, `force=true` восстанавливает
  снимок принудительно. Цепочка последовательных undo работает, повторный
  undo уже отменённой правки сообщает об этом. Восстановление атомарное и
  тоже дописывает запись `undo` в журнал.
- `change_log` (без подтверждения, доступен в `plan`; ресурс — путь или `*`)
  показывает последние записи журнала изменений (`edit_file`, `undo_edit`,
  `write_file`, `write_doc`, `write_report`) с фильтром `path` и `limit`
  (по умолчанию 20, максимум 200). `audit=true` добавляет журнал действий
  `$KEPLER_EDIT_DIR/audit.jsonl`: подтверждаемые и командные инструменты
  (`write_file`, `edit_file`, `undo_edit`, `run_command`, `check_command`,
  управление рабочим столом, память, напоминания, очередь, браузер, MCP)
  пишут туда время, имя, сводку, ресурс, `call_id` выполнения и `ok`/`fail`
  после выполнения. Для `run_command` запись дополняется деталями
  `detail`: код возврата, `cwd`, длительность, отпечатки окружения и
  вывода, число байт и флаги `timeout`/`interrupted`/`truncated`.
- `run_command` (с подтверждением, если команда не входит в read-only
  allowlist `check_command`) на POSIX выполняется в постоянном
  pipe-сеансе: один non-interactive `/bin/bash --noprofile --norc -s` (или
  `/bin/sh -s`, если bash нет) с очищенными `BASH_ENV`/`ENV`/`CDPATH` и
  прочими стартовыми хуками. `cd` и экспортированные переменные сохраняются
  между вызовами. Конкретная команда передаётся через heredoc и `eval`,
  после неё сеанс печатает случайный маркер завершения с кодом возврата и
  `PWD`, поэтому в выводе не остаётся служебных строк; в конце идут
  `[exit: N]`, `[cwd: ...]`, время и отпечаток вывода. Таймаут (30 с) или
  прерывание убивают всю группу процессов сеанса; следующая команда
  запускает новый shell в исходном каталоге и окружении. Это не TTY:
  интерактивные/full-screen программы и чтение stdin не поддерживаются
  (stdin команды — `/dev/null`). На Windows по-прежнему используется
  одноразовый `cmd.exe /c` без сохранения состояния.
- `check_command` (без подтверждения, доступен в `plan`) запускает одну
  команду проверки без shell: строка делится на argv по пробелам, кавычки
  группируют слова, операторы `; | & < > ( ) $(...)` отвергаются. В
  argv разрешены: `git status|log|diff|show` (к `log`/`diff`/`show`
  принудительно добавляются `--no-ext-diff --no-textconv`), списочные формы
  `branch`/`tag`/`remote`/`stash list|show`/`worktree list`/`reflog show`,
  а также `rev-parse`, `rev-list`, `describe`, `blame`, `grep`, `shortlog`,
  `ls-files`, `ls-tree`, `cat-file`, `for-each-ref`, `name-rev`,
  `merge-base`, `diff-tree`, `show-ref`, `symbolic-ref` (только чтение
  одного ref), `ls`, `pwd`, `stat`, `file` (без `-C`), `wc`, `du`, `df`,
  `uname`, `id`, `readlink`. Флаги записи (`--output`, `branch -D`,
  `tag -d`, `remote add`, `stash drop`, `worktree add`, `reflog expire`,
  `symbolic-ref -d`), `--open-files-in-pager`, `--filters`, `--textconv`,
  `--ext-diff` и `-O` отвергаются; глобальные опции git перед подкомандой
  тоже. Дочерний процесс получает `/dev/null` на stdin,
  `GIT_OPTIONAL_LOCKS=0`, `GIT_PAGER=cat`, `PAGER=cat`,
  `GIT_TERMINAL_PROMPT=0` и без `GIT_EXTERNAL_DIFF`, чтобы `git status` не
  обновлял индекс. Вывод ограничен 32 КиБ (пометка `[truncated]`), таймаут
  20 с, прерывание убивает группу процессов; в конце печатается
  `[exit: N]`. Ресурс политики — командная строка.
- `calculate` (без подтверждения, доступен в `plan`) вычисляет выражение без
  переменных, shell и выполнения кода: `+ - * / ^`, скобки, постфиксный `%`
  (деление на 100), константы `pi`/`tau`/`e`, функции `sqrt`, `cbrt`, `abs`,
  `round`, `floor`, `ceil`, `trunc`, `ln`, `log`, `log2`, `log10`, `exp`,
  `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `sinh`, `cosh`, `tanh`, `pow`,
  `mod`, `atan2`, `hypot`, `min`, `max`, `clamp` (углы в радианах) и
  типизированные величины с единицами: `10 km to mi`, `1 h + 30 min`,
  `60 mph to km/h`, `10 m^2 to ft^2`, `1 GB to MiB`, `100 C to F`, `-40 C to F`,
  `180 deg to rad`, `sin(90 deg)`. Поддерживаются длина, масса, время,
  температура, информация, объём, площадь, скорость, углы, давление, энергия,
  мощность и частота; несовместимые размерности отвергаются, температура
  хранит шкалу (сложение двух абсолютных температур — ошибка, разность даёт
  разность температур). Даты: `date("YYYY-MM-DD")`,
  `date_add("2026-12-26", 10 days)`, `date_add("2026-12-26", 1, "month")`
  (месяцы/годы с календарным переносом и зажимом конца месяца),
  `date_diff(from, to [, "days"|"weeks"|"hours"|"minutes"|"seconds"])` и
  `weekday(date)`; диапазон лет 1–9999, неверные даты отвергаются. Валюты:
  `10 USD to EUR` использует встроенные статические ориентировочные курсы и
  помечает результат `(static rates)`; переменная
  `KEPLER_CURRENCY_RATES="USD=1,EUR=0.9,XYZ=2.5"` (код=RATE, единиц кода за
  1 USD) переопределяет или добавляет курсы и помечает результат
  `(custom rates)`. Конверсия `to` имеет самый низкий приоритет (для
  сочетания с арифметикой нужны скобки). Деление на ноль, доменные ошибки,
  несовместимые единицы и мусор в выражении возвращают конкретную ошибку.
  Ресурс политики — выражение.
- `memory_save`/`memory_recall`/`memory_extract`/`memory_forget` (встроенная локальная
  долговременная память фактов и предпочтений) хранят записи в JSONL
  `$KEPLER_MEMORY_DIR/memory.jsonl` (иначе
  `$XDG_DATA_HOME/kepler/memory/memory.jsonl` или
  `~/.local/share/kepler/memory/memory.jsonl`): каталог `0700`, файл `0600`,
  атомарная запись temp+rename, до 500 записей и 2 МиБ. Поля записи:
  `scope` (пространство имён, по умолчанию `global`), `key` (уникален в
  рамках scope+speaker), `speaker` (необязательный идентификатор человека
  из CAM++-профиля; пустая строка — общая/глобальная запись, старые JSONL
  без поля читаются как общие), `content` (до 4096 байт, переводы строк и
  кавычки экранируются JSON), `tags` (необязательные теги через запятую),
  `created`/`updated`, `version`, `expires` (TTL в секундах: `ttl` при
  сохранении, 0 — бессрочно), `prev`/`prev_updated` (предыдущее значение) и
  необязательный `person` (`person_id` из общего хранилища людей; старые
  записи без поля читаются как пустые и дозаполняются при синхронизации).
  `memory_save`/`memory_recall`/`memory_forget` принимают необязательный
  аргумент `speaker`: если он опущен в голосовом ходе с уверенно
  распознанным говорящим, используется активный спикер (`Anna`,
  `Boris`, …); явный `"speaker":""` принудительно адресует общие записи.
  В голосовом ходе идентичность и персональная карточка `speaker/<name>`
  добавляются в пользовательское сообщение (не в системный блок, чтобы
  кеш префикса оставался стабильным); если у человека есть профиль
  `kepler person`, рядом выводится компактная строка профиля (id/роль/
  статус/заметки), а в presence-подсказку — профили видимых людей; модель
  обращается к человеку по имени; незнакомый принятый голос получает провизорный профиль `guest-N`
  и тоже использует персональную память (после названного имени записи
  переносятся на него), а неоднозначный/шумовой голос не приписывается
  человеку. `person_lookup` даёт модели штатный read-only доступ к профилям
  персон (`persons.json`): по имени/id/алиасу возвращает id, имя, роль,
  статус, алиасы и заметки, без имени — список профилей (limit до 50).
  Это единственный способ прочитать профиль другого человека без прямого
  доступа к файлу хранилища (прямые файловые инструменты его не читают).
  Профильные факты и материалы (`profile`, `profile,media`)
  сохраняются в той же памяти и видны в персональной карточке.
  Повторный `memory_save` с тем же `scope`+`key`+`speaker` обновляет запись,
  поднимает версию и сохраняет прежний текст как `old` (вытесняя ещё более
  старый); вывод — `saved memory "<scope>/<key>" (v1)` или
  `saved memory "<scope>/<key>@<speaker>" (v1)` / `updated memory
  "<scope>/<key>[@<speaker>]" (vN; previous value kept as old)`.
  `memory_recall` с именованным `speaker` возвращает записи этого человека и
  (при `include_global=true`, по умолчанию) общие записи области `global`;
  `include_global=false` оставляет только его записи; строки с говорящим
  помечаются `; speaker: <name>`. Без `speaker` (обычный набор с клавиатуры)
  recall остаётся общим по всем записям; явный пустой `speaker` возвращает
  только общие. Базовый лексический поиск:
  ищет лексически без учёта регистра (ASCII и кириллица): запрос режется на
  слова, все слова обязаны встречаться в key/tags/scope/content, совпадения
  key (и точный key) и tags ранжируются выше content; фильтры `scope` и
  `tag` (точный тег через запятую), `limit` — 10 по умолчанию, максимум 50;
  `history=true` добавляет строку `old (vN-1, updated ...):` с прежним
  значением. Формат вывода — `[<scope>] <key> (vN, updated <UTC>; tags:
  ...; expires <UTC>)`, затем текст; при обрезке —
  `(K of M matching memories shown; raise limit)`, пустая память —
  `(memory is empty)`, отсутствие совпадений — `(no matching memories)`.
  Просроченные по TTL записи не выдаются и вычищаются при следующей записи.
  `memory_forget` (с подтверждением) удаляет запись по `key`+`scope`
  (`forgot memory "<scope>/<key>[@<speaker>]" (vN)`), область при
  `all=true`+`scope` или всю память при `all=true`
  (`forgot N memory/memories ...`); при активном/заданном `speaker`
  `all=true` очищает только записи этого человека, а явный пустой `speaker`
  — только общие; отсутствующая запись — конкретная ошибка. Лимиты
  валидируются (key/scope/speaker ≤64 байт, content ≤4096, tags ≤256,
  ttl 0..10 лет; управляющие символы в key/scope/speaker/tags запрещены).
  Канонический JSON-снимок `kepler-memory` v1 сохраняет `speaker` и
  считает дубликатами только совпадение `scope`+`key`+`speaker`. Память
  можно редактировать из CLI
  (`kepler memory`, см. ниже) и переносить каноническим JSON-снимком
  `kepler-memory` v1 (`export`/`import`). Гибридный поиск опционален:
  при `KEPLER_MEMORY_EMBED` не `0` и доступном OpenAI-совместимом
  `/v1/embeddings` (явный `KEPLER_EMBED_URL` или локальный движок из
  `KEPLER_ENGINE_PORT`/`~/.local/share/kepler/engine.json`,
  `http://127.0.0.1:<port>/v1/embeddings`) `memory_recall` запрашивает
  векторы для запроса и отсутствующих в кеше записей (батчи до 16 входов,
  до 4 запросов, общий бюджет 10 с), кеширует их в перестраиваемом
  `$KEPLER_MEMORY_DIR/vectors.jsonl` (0600, base64 float32, подпись
  scope+key по тексту и endpoint/модели/префиксам), добавляет семантические
  попадания с косинусом не ниже `KEPLER_EMBED_MIN_SIM` (по умолчанию 0.75) и
  помечает их `; sim 0.XX`; выдача объединяется Reciprocal Rank Fusion
  (лексический и семантический ранги, `1/(60+rank)`), при равенстве
  приоритет у лексического совпадения, а дубликаты с одинаковым
  одинаковым текстом схлопываются (остаётся лучший по рангу). `KEPLER_EMBED_MODEL` задаёт поле `model`, `KEPLER_EMBED_API_KEY`
  — bearer-токен (передаётся через приватный файл заголовка, не в argv),
  `KEPLER_EMBED_PREFIXES=auto|1|0` включает префиксы `query: `/`passage: `
  (авто — для моделей e5). Любая ошибка curl/HTTP/разбора, таймаут или
  повреждённый кеш молча откатывают recall к лексике; `save`/`forget`/
  `import` инвалидируют изменённые записи и чистят удалённые. Экспорт и
  импорт снимка кеш не включают. `memory_save` синхронизирует запись в
  граф знаний как fact-узел с рёбрами `about` (человек) и `source`
  (память), а `memory_forget` каскадно удаляет узел и его рёбра. Детерминированное автоизвлечение фактов:
  `memory_extract` (без подтверждения, доступен в `plan`) разбирает текст на
  предложения без модели и предлагает кандидатов для явных просьб
  «запомни…»/«remember…»/«не забудь…» (ключ `fact-<fnv64>`, теги `auto`) и
  якорных профильных фраз «меня зовут…»/«my name is…», «я живу в…»/«I live
  in…», «я предпочитаю…»/«I prefer…», «я работаю…»/«I work…», «я родился
  в…»/«I was born in…» (ключи `user-*`, теги `auto,profile`); вопросы
  пропускаются, дубликаты схлопываются, лимит 16 кандидатов. Инструмент
  только предлагает и ничего не сохраняет: агент показывает кандидатов
  пользователю и вызывает `memory_save` после подтверждения. В обычном
  интерактивном чате сильная подсказка (`[подсказка памяти: … (key …;
  подтвердите, чтобы сохранить)]`) выводится автоматически после хода;
  `KEPLER_MEMORY_EXTRACT=0` отключает её. Ресурс политики —
  нормализованный текст. Хранилище можно заменить опциональным
  бэкендом-плагином: встроенный JSONL остаётся по умолчанию, а
  `KEPLER_MEMORY_BACKEND=<path.so|имя>` (имя без `/` ищется в
  `KEPLER_MEMORY_PLUGIN_DIR` или через динамический загрузчик; `jsonl`/
  `file`/`builtin` — явный встроенный) загружает разделяемый объект с
  C ABI из `include/memory_backend.h` (`kepler_memory_backend_init`: load/
  save канонического JSONL-потока, необязательные location/close, проверка
  `abi_version == 1`). Ядро по-прежнему отвечает за валидацию, лимиты, TTL,
  версии, поиск, эмбеддинги и снимки export/import, поэтому плагину
  достаточно атомарно сохранять и возвращать тот же byte stream. В дереве
  есть опциональный плагин `plugins/memory_sqlite.c` (собирается в
  `build/plugins/memory_sqlite.so` и ставится в
  `~/.local/lib/kepler-llm/plugins/`): он подгружает `libsqlite3.so.0`
  через `dlopen` только при выборе, пишет `$KEPLER_MEMORY_DIR/memory.sqlite3`
  (0600, одна транзакция на save) и не создаёт обязательной зависимости
  сборки или установки от SQLite. Ошибки загрузки/инициализации/ABI/чтения/
  записи плагина возвращаются конкретным сообщением; код плагина исполняется
  в процессе kepler, поэтому указывать можно только доверенные локальные
  библиотеки.
- `graph_query`/`graph_link` — локальный граф знаний с провенансом
  (`$KEPLER_MEMORY_DIR/knowledge-graph.jsonl`, иначе XDG/HOME как у памяти;
  `0600` в каталоге `0700`, атомарная запись, JSONL без SQLite). Узлы типов
  `person`, `device`, `room`, `place`, `event`, `task`, `thing`, `fact`,
  `source`; id вида `<type>:<slug>`, имена и id ищутся без учёта регистра.
  Рёбра задаются `from -rel-> to` и хранят провенанс: `source`, `ts`,
  `confidence` (0..1), `note`. `graph_query` (read-only, доступен в `plan`,
  без подтверждения) фильтрует по `query` (все слова в узле/ребре и его
  провенансе), `type`, `entity` (узел или инцидентные рёбра), `rel`,
  `limit` 1..100 (по умолчанию 20); выдаёт `[node]`/`[edge]` с
  `source/conf/ts/note`. `graph_link` (с подтверждением) по умолчанию
  создаёт/обновляет связь (`from`, `to`, `rel`, необязательные
  `from_type`/`to_type`, `source`, `confidence`, `note`; отсутствующие узлы
  создаются, повтор идемпотентен), а при `action=forget` удаляет сущность
  (`entity`) со всеми инцидентными рёбрами или рёбра по фильтрам
  `from`/`to`/`rel`. Реестр устройств (`KEPLER_DEVICES`/`KEPLER_CAMERAS`/
  `KEPLER_VIDEO_SRC`) лениво зеркалируется в узлы `device`/`room` и рёбра
  `in_room` (только alias/kind/room/caps, без source URL). Сводка политики —
  `graph:<entity|query>` / `graph:<from>-><to>`. В пользовательское
  сообщение хода (не в системный префикс) подмешивается компактная выжимка
  релевантных узлов/рёбер и окружения активного говорящего (до ~700 байт),
  а не весь граф.
- `screenshot` поддерживает `target=active` (активное окно; при отсутствии
  оконного бэкенда честно отдаёт снимок всего экрана с пометкой) и `url`
  (headless-браузер). `open` открывает URL/файл/каталог приложением по
  умолчанию без shell (`xdg-open`, иначе `gio open`; пути `~`/`Desktop/`
  раскрываются, цель с `-` отвергается). `volume` читает/меняет громкость
  вывода (`action`: `get`, `set` + `percent` 0–100, `up`/`down` + `step`,
  `mute`/`unmute`/`toggle`) через `wpctl` (PipeWire, приоритет) или `pactl`
  (PulseAudio); результат — `Volume: N% (muted|unmuted)`. `player` —
  управление активным медиаплеером MPRIS через `playerctl`
  (`action`: `status`, `play`, `pause`, `play-pause`, `next`, `previous`,
  `stop`); статус обогащается метаданными
  (`Media: Playing - <artist> - <title>`). `brightness` читает/меняет
  яркость экрана (`action`: `get`, `set` + `percent` 0–100, `up`/`down` +
  `step`) через `brightnessctl`; результат — `Brightness: N%`, при отказе
  доступа — подсказка про группу `video`/udev. `notify` показывает
  уведомление рабочего стола (`title` — необязательный, по умолчанию
  `Kepler`; `body` — обязательный) через `notify-send`, текст передаётся
  после `--` без shell. `system_info` (без подтверждения, без внешних
  помощников) читает `uname`, `/proc/uptime`, `/proc/loadavg`, модель CPU из
  `/proc/cpuinfo`, `/proc/meminfo` (память и swap), `statvfs($HOME)`, батарею
  из `/sys/class/power_supply` и местное время; недоступные разделы
  опускаются. `list_processes` (без подтверждения, только `/proc`) выводит
  `processes: N total, top K by memory` и строки `<pid> <MiB> MiB <имя>`
  крупнейших по RSS процессов (`limit` — по умолчанию 10, максимум 100).
  `kill_process` (с подтверждением, ресурс политики — `pid`) шлёт `SIGTERM`
  (`signal: term`, по умолчанию) или `SIGKILL` (`signal: kill`) через
  `kill(2)`; `pid` ≤ 1 и собственный процесс ассистента отвергаются,
  отсутствующий процесс и `EPERM` возвращают конкретную ошибку. `list_windows`
  (без подтверждения) перечисляет окна
  строками `- <заголовок> [<класс>] (<id>)`; `window` (с подтверждением,
  ресурс политики — действие, для `focus`/`close` с `match` —
  `focus:<match>`/`close:<match>`) умеет `focus` + `match` (подстрока
  заголовка/класса), `next`, `prev`, `close` (с `match` или активное окно).
  В Hyprland это `hyprctl clients -j` + `dispatch focuswindow/closewindow`
  по адресу, `cyclenext` и `killactive`; в X11 — `xdotool`/`xprop`
  (list/focus/close, а `next`/`prev` возвращают честную ошибку). Рабочий
  стол обслуживают внешние консольные помощники (`xdg-open`/`gio`,
  `wpctl`/`pactl`, `playerctl`, `brightnessctl`, `notify-send`, `hyprctl`,
  `xprop`, `xdotool`,
  `grim`/`gnome-screenshot`/`spectacle`/`scrot`/`import`/`maim`,
  `wl-copy`/`wl-paste`, `xclip`/`xsel`, `wtype`, `ydotool`); если нужного
  нет, инструмент возвращает конкретную ошибку.
- Политики: `policy <инструмент> <шаблон> <allow|ask|deny>` в `chat.conf`,
  `/policy` или `--policy "..."` (повторяемый). Шаблон понимает `*`, `?`,
  `~`, `$HOME`, `Desktop/`, `Рабочий стол/`; для `fetch_url` шаблон
  применяется к URL, для `web_search` — к канонизированному запросу,
  для `read_page` — к `tab:<N>`, для `browser_action` — к
  `tab:<N>:<action>`, для `memory_save`/`memory_forget` — к
  `<scope>/<key>[@<speaker>]` (или `scope:<scope>`/`*` при `all=true`), для
  `memory_recall` — к запросу, иначе `scope:<scope>`/`*`, для
  `enroll_speaker`/`transfer_owner` — к `voice:<name>`/`voice:owner`, для
  `memory_extract` — к нормализованному тексту,
  для `write_file`/`write_doc`/`write_report`/`edit_file`/`read_file`/`table_query`/`change_log` —
  к пути, для `undo_edit` — к пути или `*` (последняя правка), для
  `run_command` — к командной строке. Побеждает последнее правило.
  `deny` не обходится `--auto`/`--allow-tools`.
- Показ вызова — компактная карточка; неполный `<tool_call>` выводится с
  предупреждением, а не теряется. `--max-steps N` ограничивает раунды
  (0 — без потолка); защита от зацикливания кэширует повторные вызовы и
  останавливает третий одинаковый запрос. `Ctrl+C`/двойной `Esc` (1.5 с)
  прерывают генерацию и дочерние команды.
- Состояние агентной задачи хранится рядом с журналом в `<journal>.task`
  (атомарная запись JSON, `0600`, `0700`-каталог): явная машина состояний
  `planning → running → pausing/paused/awaiting_input/interrupted →
  succeeded/failed/stopped`, запрет недопустимых переходов и выхода из
  терминальных состояний. После падения процесса задача при загрузке
  становится `interrupted`, незавершённый изменяющий вызов — `uncertain`
  (его повтор с теми же инструментом и аргументами отклоняется до сверки
  состояния), а зависший запрос к модели не принимается. Номера запросов
  выдаются по возрастанию: устаревший или чужой ответ отклоняется, дубль
  принятого ответа не расходует бюджет дважды. Счётчики шагов, подшагов и
  запросов к модели переживают `/resume` и рестарт; лимиты — `--max-steps`
  для шагов (раундов инструментов), `KEPLER_MAX_SUBSTEPS` и
  `KEPLER_MAX_MODEL_REQUESTS` для новых задач. Исчерпанный бюджет
  останавливает работу с ошибкой/прерыванием, а не помечает задачу
  успешной. `/reset` и новый терминальный ход начинают свежую задачу.
- Автосжатие: при `compact_pct` (75%) старая история сворачивается в
  извлекающий конспект, последние ходы остаются дословно, KV пересобирается
  один раз; `/compact`, `/set compact off`, `/set compact_pct N`. В режиме
  `chat` схемы инструментов в промпт не попадают. Оригиналы всех сегментов
  остаются в журнале; на границе пишется служебная запись
  `{"role":"compact","content":""}`, а текст сводки и указатели
  `boundary`/`keep`/`compactions` — в сайдкар `<journal>.summary` (JSONL,
  последняя валидная запись). `/reset` и `/sys` пишут такую же метку
  `reset`; служебные записи не попадают в `/save`, `/sessions`, поиск и
  ленту чата.

### Журнал, `/sessions` и `/resume`

- Каждое сообщение дописывается в JSON Lines журнал. Главный чат (текст,
  TUI и голос в `--repl`) и `kepler chatd` по умолчанию используют один
  долгоживущий журнал `<sessions>/chat-main.jsonl` (`$XDG_DATA_HOME`,
  `KLLM_CHAT_LOG_DIR`); `KLLM_CHAT_MAIN=0` возвращает отдельный
  `chat-ГГГГММДД-ЧЧММСС-PID.jsonl` на запуск, `KLLM_CHAT_MAIN_JOURNAL=FILE`
  задаёт другой путь. Ручная вкладка (`/tab new`) ведёт свой журнал, а
  одноразовый `-p`/`--mic` без журнала остаётся эфемерным. Права `0600`,
  рядом `.meta` (`version`, `model`, `ctx`) и `.kv` (снимок KV/состояния).
  `log on|off`,
  `snap on|off`, `snap_every N` (`KLLM_CHAT_SNAP=0`,
  `KLLM_CHAT_SNAP_EVERY`). Снимок пишется после первых двух ходов, затем
  раз в N и при выходе; `/resume` восстанавливает его вместо префилла
  (4B, 575 токенов: 64 с → 0.45 с). Неподходящий снимок удаляется.
- С движком (`llama://`, в том числе `kepler serve`) журнал и `.jsonl.kv`
  остаются локальными рядом друг с другом; чат просит движок сохранить/
  загрузить KV активной модели через `/api/kepler/snapshot/save|load`
  (модель, ctx и token ids проверяются движком). Без снимка или при
  несовпадении движок получает ту же историю и до-префиллит её на
  следующем `/completion` (общий префикс переиспользуется).
- В памяти держится окно транскрипта (мягкий потолок ~2000 блоков/2 МБ),
  старые страницы подгружаются с диска по `PgUp`/колесу (`KLLM_CHAT_PAGE=120`).
- `/tabs`, `/tab N|new|close [N]` — открытые вкладки и их переключение;
  `/approve`, `/deny` — подтвердить или отклонить припаркованный вызов
  инструмента (см. раздел об отзывчивом TUI выше). Журнал `--session-worker`
  открывается по переданному пути и модели/ctx из его `.meta`.
- `/sessions` — список (время, сообщения, первая строка, модель/ctx, kv),
  `/resume N|PATH` — открыть и продолжить тот же журнал; не влезающий хвост
  отклоняется с предложением увеличить `/ctx`. После компакта `/resume`
  восстанавливает сводку и счётчик `compactions`, загружает дословный хвост
  с `keep` (пропуская метку), не дублирует оригиналы и держит KV-снимок
  выключенным; метка `reset` позже границы отменяет старую сводку.
  `/sessions clean [дней] [yes]`
  удаляет старые сессии (`keep_days`, `keep_mb`, `keep_auto`; текущая не
  трогается). `/save` собирает полный текст диалога из журнала.
- `session_search` ищет по JSONL-журналам только на чтение (без SQLite и
  боковых индексов): слова ASCII/кириллицы без учёта регистра, общий
  префикс/основа, ранжирование BM25, фильтры `role`/`person`/`tool`/
  `since`/`until`, `scope=current` (по умолчанию) или `all` (главный чат и
  дочерние сессии), либо `session=<id|path>`; `limit` и `offset` листают
  выдачу. Записи журнала могут необязательно хранить `person` (имя
  распознанного говорящего) и `tool` (имя инструмента у tool-записи);
  старые журналы читаются совместимо. Пустой запрос выдаёт новые записи;
  результат содержит `session`, `record`, `role`, `person`, `tool`, `time`,
  `ts`, `score` и сниппет; после компакта находятся оригиналы всех
  сегментов. `session_read` читает полный текст по `session`+`record` или
  `offset`/`limit` и показывает `person`/`tool`. Оба инструмента read-only,
  доступны в `plan` и не требуют подтверждения; битый хвост журнала не
  читается и не обрезается.
- Общий кэш системного блока для новых сессий —
  `$XDG_CACHE_HOME/kepler/prefix/pfx-<hash>.kv`: ключ — модель, ctx и текст
  system+tools (компактный системный блок агента — ~1.1k токенов); на 0.8B
  первый запуск ~9 с до первого токена, повторный — ~0.8 с.
  `KLLM_CHAT_PREFIX=0`, `KLLM_CHAT_PREFIX_KEEP=16`, `KLLM_DBG_PREFIX=1`.

### One-shot из CLI

```sh
kepler chat -m model.gguf -p "Что в файле?" --file notes.txt --format json
# {"type":"response","answer":"...","summary":"...",
#  "spoken_answer":"...","actions":[...],"findings":[],"sources":[],
#  "artifacts":[],"open_questions":[],"ptok":23,"gtok":10,
#  "prefill_ms":961.6,"decode_ms":1064.4,"ttfb_ms":963.1,
#  "exit_code":0,"error":null}
kepler chat -p "Кратко: что тут?" --file a.c --file b.h -q
printf 'контекст\n' | kepler chat -p "вопрос" -q
```

- `--format json` (`--json`) печатает один документ: `answer`, счётчики,
  времена, `exit_code`, `error`, а также компактный конверт результата:
  `summary`, `spoken_answer` (короткий текст для TTS, не сырой вывод
  инструментов; получается из финального ответа через `speech_prepare`,
  пробелы схлопываются, ~480 байт с обрезкой по предложению/слову и
  UTF-8), `findings`, `sources`, `artifacts`, `open_questions`,
  `actions` (`{"name","summary","ok","at"}` по каждому вызову
  инструмента); при ошибке до генерации конверт пуст
  (`spoken_answer:""`, массивы `[]`). `--session-journal FILE` (только с
  `-p`/headless stdin) пишет полный ход `user`/`tool`/`assistant` в
  указанный JSONL-журнал, создавая каталоги и файл `0600`; так фоновые
  дочерние задачи получают отдельный журнал, который находят
  `session_search`/`session_read`. `--file PATH` (до 2 МиБ на файл)
  оборачивает файл в `<<<FILE path>>> … <<<END FILE>>>` перед промптом.
- При `-p` и непустом stdin stdin приклеивается к промпту как контекст.
  `-q` оставляет только ответ в stdout (служебное — в stderr). У `kepler
  chat` `-f` — это `--format`; у `run`/`start` `-f` — `--foreground`.
- Без TTY (`-p`, конвейер) режимы `agent` и `plan` (`--mode` или
  `chat.conf`) выполняют тот же цикл инструментов, что и REPL: политика,
  подтверждения, `--allow-tools`, `--auto`, `--policy`, `--max-steps`,
  защита от зацикливания. Без TTY `ask`-вызовы запрещаются
  (`needs approval and there is no TTY`), пока их не разрешают
  `--allow-tools`, `--auto` или правило `policy … allow`; `deny` не
  обходится. В stdout идёт только финальный ответ (или один JSON-документ,
  где `ptok`/`gtok`/времена — сумма по раундам), трейс инструментов и
  служебные примечания — в stderr. Для обычного ответа без инструментов
  при `mode agent` в `chat.conf` укажите `--mode chat`.

```sh
kepler chat -m model.gguf --ctx 8192 --mode agent --allow-tools \
  -p "Найди TODO в проекте и перечисли файлы" --format json
```

### Сессии из CLI

```sh
kepler sessions list                 # ID, сообщения, ctx, снимок, время
kepler sessions list -n 20 --json
kepler sessions export <ID> [-o out.json]
kepler sessions delete <ID> --yes    # журнал + .kv + .meta
```

ID — имя файла без `.jsonl` (`chat-20261216-005851-294601`) или полный
путь; модель не загружается. `delete` без `--yes` спрашивает
подтверждение, а в неинтерактивном режиме отказывается.

### Память из CLI

```sh
kepler memory list [--scope S] [--tag T] [--limit N] [--history] [--json]
kepler memory search QUERY [--scope S] [--tag T] [--limit N] [--history] [--json]
kepler memory suggest TEXT [--scope S] [--tags T] [--json]   # TEXT `-` — stdin
kepler memory set KEY CONTENT [--scope S] [--tags T] [--ttl SEC] [--json]
kepler memory set KEY - [--scope S] [--tags T] [--ttl SEC]   # CONTENT из stdin
kepler memory forget KEY [--scope S] [--json]
kepler memory forget --all [--scope S] --yes [--json]
kepler memory export [--query Q] [--scope S] [--tag T] [--limit N] [-o FILE] [--json]
kepler memory import FILE [--replace --yes] [--json]         # FILE `-` — stdin
kepler memory path [--json]
```

`list` выводит записи в формате `memory_recall` (сортировка по scope/key),
`search` — поиск с ранжированием: лексические совпадения и опциональные
семантические (`--limit` 1..50, по умолчанию 10), `suggest` только предлагает
кандидатов из текста (`-` читает до 64 КиБ из stdin) и никогда не пишет в
хранилище: без `--json` строки `- <key>: <content> (scope …; tags …; source
…)` или `no memory candidates`, с `--json` — `{"format":"kepler-memory-suggest",
"version":1,"candidates":[{"key","content","scope","tags","source"}]}`;
`set` сохраняет/обновляет
запись (CONTENT `-` читает до 4096 байт из
stdin), `forget` удаляет ключ, область (`--all --scope S`) или всю память.
`forget --all` и `import --replace` требуют `--yes`; без него в
неинтерактивном режиме команда отказывается, а в TTY спрашивает
подтверждение. `list`/`search` с `--json` и `export` всегда печатают
канонический снимок в stdout; `set`/`forget`/`path`/`import` с `--json`
выводят JSON-объект (`ok`, счётчики импорта, `path`). `export -o FILE`
пишет снимок атомарно (temp+rename, файл `0600`) и без `--json` сообщает
путь; без `-o` или с `-o -` снимок идёт в stdout.

Бэкенд хранилища выбирается для всех команд и инструментов памяти:
`KEPLER_MEMORY_BACKEND=jsonl` (по умолчанию) — встроенный
`$KEPLER_MEMORY_DIR/memory.jsonl`; `KEPLER_MEMORY_BACKEND=sqlite`
(при `KEPLER_MEMORY_PLUGIN_DIR=~/.local/lib/kepler-llm/plugins` или
`build/plugins`) — опциональный SQLite-плагин с файлом
`$KEPLER_MEMORY_DIR/memory.sqlite3`; либо путь/имя любого другого плагина
по ABI `include/memory_backend.h`. `kepler memory path` и `path --json`
показывают путь, который вернул бэкенд. Пример:

```sh
KEPLER_MEMORY_BACKEND=~/.local/lib/kepler-llm/plugins/memory_sqlite.so \
  kepler memory list
```

Снимок — один JSON-объект без хвостовых данных (до 4 МиБ):

```json
{"format":"kepler-memory","version":1,"entries":[
  {"key":"city","scope":"global","content":"Казань","tags":"city",
   "created":1700000000,"updated":1700000100,"version":2,
   "expires":0,"prev_updated":1700000000,"prev":"Москва"}
]}
```

Поля записи те же, что в `memory.jsonl`; `tags`, `prev` и времена
необязательны. `import` по умолчанию сливает снимок с хранилищем: новые
ключи добавляются, изменённые `content`/`tags`/`expires` обновляются с
учётом максимальной версии (+1) и сохранением прежнего значения в `prev`,
совпадающие считаются неизменными; просроченные записи снимка
пропускаются со счётчиком `expired`. Некорректный JSON, чужие
`format`/`version`, дубликаты `scope`/`key`, превышение лимита записей или
размера дают конкретную ошибку и не меняют хранилище. `--replace --yes`
заменяет всё хранилище непустыми и неистёкшими записями снимка (атомарная
запись).


### Напоминания и демон

```sh
kepler schedule list [--limit N] [--history] [--json]
kepler schedule add MESSAGE|--message TEXT \
    (--in DURATION | --at UNIX_TIME | --cron EXPR | --watch PATH | --web URL | --event SPEC) \
    [--title TITLE] [--every DURATION] [--json]
kepler schedule cancel ID [--json]
kepler schedule run [--speak] [--json]       # разово обработать созревшие
kepler schedule log [--limit N] [--json]     # журнал срабатываний
kepler schedule next [--json]                # ближайший due (0 — пусто)
kepler schedule path [--json]                # путь к schedule.jsonl
kepler daemon [--interval DURATION] [--speak] [--camera [--camera-source SOURCE]] [--sensors] [--mic] [--json]
                                                      # foreground-цикл доставки/зрения/датчиков
```

`add` принимает сообщение позиционно или через `--message`, триггер — ровно
один из `--in` (задержка от текущего момента, `0` — сразу), `--at`
(положительный Unix timestamp), `--cron` (календарное выражение),
`--watch` (путь к файлу/каталогу), `--web` (`http://`/`https://` URL
страницы) или `--event` (системное событие `proc:NAME`, `power:ac`,
`net:IFACE`). `DURATION` — секунды или число с
суффиксом `s`/`m`/`h`/`d`/`w` (`30m`,
`2h`, `1d`); `--every` задаёт повтор, `0` или отсутствие — одноразовое
напоминание. Заголовок необязателен (по умолчанию `Reminder`), сообщение до
4096 байт (переводы строк и табуляция разрешены), заголовок до 128 байт,
повтор до 10 лет, `due` не дальше 10 лет от текущего времени; лимит — 500
напоминаний.

`--cron EXPR` задаёт расписание из 5 полей `min hour day-of-month month
day-of-week` в локальном времени: `*`, списки через запятую, диапазоны
`a-b`, шаги `/n` (в т.ч. `*/n`), имена месяцев `jan`..`dec` и дней
`sun`..`sat`, `7` — воскресенье; макросы `@hourly`, `@daily`/`@midnight`,
`@weekly`, `@monthly`, `@yearly`/`@annually`. Если заданы и день месяца, и
день недели (не `*`), совпадение засчитывается по любому из них. `--cron`
нельзя сочетать с `--in`, `--at` или `--every`; `due` становится
ближайшим совпадением после текущего момента (если в пределах 10 лет
совпадений нет, выражение отвергается).

`--watch PATH` создаёт напоминание-триггер по изменению файла или каталога:
путь приводится к абсолютному (`~/...` раскрывается через `HOME`,
относительный — от текущего каталога; до 4096 байт, без управляющих
символов), путь должен существовать в момент добавления. Снимок метаданных
`watch_sig` (mtime/ctime с наносекундами и размер) хранится в задании
вместе с `"due":0,"every":0`; `due`-время у такого задания отсутствует и в
`next` не учитывается. `run`/`daemon` сравнивают текущий `stat` с
`watch_sig`: изменение, удаление или повторное появление пути запускает
уведомление, после чего напоминание остаётся активным и перевзводится с
новым снимком (`"missing"`, если пути нет). `--watch` нельзя сочетать с
`--in`, `--at`, `--cron` или `--every`; в истории событие хранит путь
`watch`.

`--web URL` создаёт напоминание-триггер по изменению читаемого текста
веб-страницы: URL канонизируется (`http://`/`https://`, до 2048 байт, без
управляющих символов, пробелов и табуляции), при добавлении страница
обязательно загружается (ошибка фетча отклоняет добавление), а хеш её
извлечённого текста (FNV-1a 64, 16 hex-цифр) хранится как `web_sig` вместе
с `"due":0,"every":0`. `run` и каждый тик `daemon` опрашивают страницу:
изменение текста (новый `web_sig`) запускает уведомление, после чего
напоминание перевзводится с новым отпечатком; ошибка фетча не вызывает
срабатывания и не меняет сигнатуру. `--web` нельзя сочетать с `--in`,
`--at`, `--cron`, `--every` или `--watch`; в истории событие хранит
`; web URL`.

`--event SPEC` создаёт напоминание-триггер по изменению системного
состояния. Поддерживаются `proc:NAME` (1..15 байт, печатные без пробела;
состояние `running`/`stopped` по совпадению `comm` процессов в `/proc`),
`power:ac` (`online`/`offline` по сумме `online` у источников
`/sys/class/power_supply/*` с `type` `Mains` или `USB*`) и `net:IFACE`
(1..15 байт, печатные без пробела и `/`; `up`/`down` по
`/sys/class/net/IFACE/operstate`, при `unknown` дополнительно учитывается
`carrier`). Начальное состояние сохраняется в `event_sig` вместе с
`"due":0,"every":0`; `run`/`daemon` опрашивают источник на каждом тике:
изменение состояния запускает уведомление и перевзводит напоминание с новой
сигнатурой, недоступность источника не срабатывает и сигнатуру не меняет.
`--event` нельзя сочетать с `--in`, `--at`, `--cron`, `--every`, `--watch`
или `--web`; в истории событие хранит `; event SPEC`. Для тестов корень
sysfs можно подменить переменной `KEPLER_SYSFS_ROOT` (по умолчанию `/sys`).
На Windows `proc:NAME` сверяется с именем процесса (`szExeFile`, с `.exe`
или без), `power:ac` читается через `GetSystemPowerStatus`, а `net:IFACE`
ищется через `GetAdaptersAddresses` по имени адаптера, дружественному имени
или описанию; `KEPLER_SYSFS_ROOT` там не используется.
Хранилище:
`$KEPLER_SCHEDULE_DIR/schedule.jsonl`, иначе абсолютный
`$XDG_DATA_HOME/kepler/schedule/schedule.jsonl`, иначе
`~/.local/share/kepler/schedule/schedule.jsonl` (каталог `0700`, файлы
`0600`, атомарная запись temp+rename, блокировка мутаций
`schedule.lock`); рядом `history.jsonl` (до 500 событий, 2 МиБ) и
`daemon.lock`.

`run` и `daemon` выбирают все `due <= now`, сортируют по времени и
отправляют уведомление через `notify-send --app-name=Kepler -- <title>
<message>` (argv, без shell, таймаут 2 с). Отсутствие `notify-send` или его
ненулевой выход не фатальны: напоминание считается сработавшим и пишется в
историю со статусом `unavailable`/`failed` и причиной. У повторяющегося
напоминания пропущенные за время сна/простоя срабатывания сворачиваются в
одно: в историю попадает `missed`, а `due` сдвигается на целое число
интервалов вперёд за `now`; у cron-напоминания `due` сдвигается к
следующему совпадению после `now` (пропущенные совпадения так же
сворачиваются в одно с `missed`, лимит подсчёта 10000), одноразовое
удаляется после срабатывания. Watch-напоминание при срабатывании не
удаляется и не имеет `next`; его событие в истории получает `due = now` и
поле `watch`. Web-напоминание тоже не удаляется после срабатывания и не
имеет `next`; его событие получает `due = now` и поле `web`. Event-напоминание
устроено так же: не удаляется, не имеет `next`, событие получает
`due = now` и поле `event`.
`daemon` — foreground-цикл с интервалом 30 с по умолчанию (`--interval`
от 1 с до 24 ч), эксклюзивный `daemon.lock` (второй экземпляр получает
ошибку), остановка по `Ctrl-C`/`SIGTERM`. `daemon` в human-режиме печатает
строку запуска и вывод `run` только при срабатываниях; `run` без
срабатываний печатает `(no reminders due)`, а с `--json` всегда отдаёт
сводку. При запуске из systemd (`NOTIFY_SOCKET` задан) `daemon` отправляет
`READY=1` после захвата блокировки, `WATCHDOG=1` на каждом тике и во время
сна (шаг — половина `WATCHDOG_USEC`, не меньше 10 мс) и `STOPPING=1` перед
выходом; ошибка отправки не фатальна. Кроме напоминаний `daemon` удерживает
блокировку очереди `worker.lock` и на каждом тике запускает обработку
`kepler queue run` (см. ниже) в отдельном фоновом потоке, поэтому долгая
задача не задерживает напоминания и `WATCHDOG=1`; если лок уже занят другим
воркером, он пишет в stderr `kepler daemon: queue disabled: ...` и
продолжает работать только с напоминаниями. По `SIGINT`/`SIGTERM` демон
прерывает дочерний процесс выполняющейся задачи (SIGTERM, затем SIGKILL),
дожидается записи результата и оставляет задачу `pending` с ошибкой
`interrupted before completion` без расхода попытки. Готовый юнит —
`contrib/kepler-daemon.service` (`Type=notify`, `WatchdogSec=120`).

`--camera` вместе с `--sensors` использует/создаёт датчик `camera` и подаёт
события presence в sentinel; без `--sensors` камера только ведёт
`presence.json`/`presence-events.json` для чата и других инструментов.
`--camera` (или `--camera-source SOURCE`, который включает камеру и задаёт
источник) запускает в том же демоне фоновый perception-воркер: захват ~1 fps
640×480, frame-diff гейт, YuNet по движению/heartbeat, SFace при появлении
стабильного трека и атомарная запись `presence.json`/`presence-events.json`
(сырые кадры не сохраняются). Источник: `SOURCE`, иначе `KEPLER_VIDEO_SRC`,
иначе доступная `/dev/video0`, иначе `synthetic`; поддерживаются
`synthetic`/`test`, `v4l2[:DEV]`, `dshow:NAME` и `ffmpeg:INPUT` (для
ffmpeg-источников нужен `ffmpeg` в `PATH`). Для старта нужен установленный
YuNet (`kepler vision pull yunet`); SFace опционален. Ошибка моделей/источника
на старте завершает демон с кодом 1 и освобождает блокировки. Если воркер
падает уже после старта, демон пишет `kepler daemon: camera stopped: ...`,
в `--json` — событие `{"event":"camera_stopped","error":"..."}`, помечает
камеру неактивной в `presence.json` и продолжает доставлять напоминания и
очередь. При `SIGTERM`/`SIGINT` воркер останавливается до снятия блокировок.

`--speak` (или `KEPLER_SCHEDULE_SPEAK=1`) дополнительно озвучивает каждое
сработавшее напоминание нативным TTS-голосом (Silero/VITS) через `audio_output`:
заголовок и сообщение очищаются от markdown и делятся на предложения, как
в голосе чата. Отсутствие или ошибка TTS-модели либо аудио-бэкенда не
фатальны — напоминание всё равно уходит через `notify-send` и пишется в
историю. `run --speak` озвучивает синхронно, а `daemon --speak` складывает
срабатывания в ограниченную фоновую очередь (16 слотов), чтобы синтез и
проигрывание не задерживали тики напоминаний и `WATCHDOG=1`; при останове
очередь отменяется, а ожидающие объявления отбрасываются. Человеческий
вывод `run` помечает срабатывание `; spoken`, `; speak unavailable: ...`
или `; speak failed: ...`, а JSON-сводка дополняется полями
`spoken`/`speak_failed`. В голосовом режиме без рук напоминания можно
добавлять, смотреть и отменять голосом — см. «Голос: ASR, TTS и раскладка»
выше.

### Визуальный планировщик

```sh
kepler planner [--month YYYY-MM] [--out FILE] [--open] [--json]
```

`kepler planner` собирает самодостаточный HTML-документ (без сети,
внешних шрифтов и запросов; встроенный `<script>` даёт локальный поиск и
фильтр по типу, а в режиме `--serve` ещё и опрос `/api/revision`) из двух
read-only снимков — `schedule.jsonl` с `history.jsonl` и `queue.jsonl` — и
не изменяет хранилища планировщика и очереди. На странице: месячный
календарь с чипами напоминаний по дням (до трёх на день плюс счётчик
остальных), панели «Ближайшие напоминания» (с просроченными и
повторяющимися), «Триггеры» (cron, watch, web, event с текущим
`event_sig`), «Очередь задач» (статус, попытки/таймаут, код выхода, ошибка)
и «История срабатываний» (уведомление, `missed`, событие/файл/веб/ошибка).
Все пользовательские строки экранируются (`&`, `<`, `>`, `"`, `'`), ссылки
ведут к якорям заданий; цвета и вёрстка встроены в `<style>`, тёмная тема
не требуется. Даты показываются в локальном времени, `--month YYYY-MM`
выбирает отображаемый месяц (по умолчанию текущий), `--out FILE` задаёт
путь (родительские каталоги создаются, запись атомарная temp+rename),
`--out -` печатает HTML в stdout, `--open` после записи запускает
`xdg-open FILE` через fork/exec без shell. Без `--out` файл пишется в
`$XDG_DATA_HOME/kepler/planner.html` или
`~/.local/share/kepler/planner.html`; в этом режиме `--json` печатает
`{"format":"kepler-planner","path":"...","month":"YYYY-MM"}`, иначе —
строку `planner: PATH`. Снимки читают те же переменные
`KEPLER_SCHEDULE_DIR`/`KEPLER_QUEUE_DIR` (и `HOME`/`XDG_DATA_HOME`), что и
`kepler schedule`/`kepler queue`.

### Интерактивный веб-планировщик: `kepler planner --serve`

```sh
kepler planner --serve [--port N] [--json]
```

Запускает локальный HTTP-сервер только на `127.0.0.1` (порт по умолчанию
8765, `--port 0` выбирает свободный). В JSON-режиме при старте печатается
одна строка `{"format":"kepler-planner-serve","url":"http://127.0.0.1:PORT/",
"port":PORT}`, иначе — `planner: serving http://127.0.0.1:PORT/ (Ctrl-C to
stop)`. Сервер останавливается по `SIGINT`/`SIGTERM` с кодом 0.

Возможности и маршруты:
- `GET /` — та же страница планировщика, плюс ссылки перехода по месяцам
  (`?month=YYYY-MM`), форма «Добавить напоминание» (режимы `in`, `at`,
  `cron`, опциональный повтор `every`, заголовок и текст), кнопки
  «Отменить» у напоминаний и задач очереди, «Запустить готовые» и
  «Очистить завершённые», а также автообновление раз в 4 секунды, пока
  вкладка активна и фокус не в поле ввода.
- `GET /settings` — браузерная форма настроек: статус резидентного движка
  (состояние, модель, контекст, порт, простой до автовыгрузки), кнопки
  «Загрузить модель сейчас» / «Выгрузить модель» / «Сделать моделью по
  умолчанию», выбор модели из `model_dir`, контекст, режим чата, раскладка
  устройств, язык, голос (hands-free, слово вызова, ASR, озвучка, barge-in,
  автоскачивание ASR), пресеты «Голосовой ассистент» / «Только текст»,
  генерация и инструменты. В шапке планировщика (`served`-режим) есть
  ссылка «Настройки», обратно — «Планировщик».
- `POST /settings/save` сохраняет `chat.conf` (атомарно) и синхронизирует
  модель, `ctx`, `place` и сэмплирование с `kepler.conf`; имя модели
  разрешается в путь внутри `model_dir`, при запущенном движке обновляется
  его модель по умолчанию. `POST /settings/preset` применяет пресет
  `voice` (hands-free, `wake_word кеплер`, озвучка, `asr_auto_pull`, режим
  `agent`) или `text` (голос выключен). `POST /settings/engine` выполняет
  `load`/`unload`/`default` через control API движка. Все три маршрута
  требуют CSRF, валидируют значения до записи и отвечают `303 See Other`
  с `notice` (и `level=error` при ошибке).
- `GET /api/revision` — `{"revision":"<16 hex>"}` (FNV-хеш состояния
  расписания и очереди; страница перезагружается при его изменении).
- `POST /schedule/add`, `POST /schedule/cancel`, `POST /schedule/run`,
  `POST /queue/cancel`, `POST /queue/clear` — формы
  `application/x-www-form-urlencoded`; после действия отвечают `303 See
  Other` с `notice` (и `level=error` при ошибке) обратно на страницу.
- Все POST требуют скрытый `csrf`-токен, случайно сгенерированный на
  процесс; без него возвращается `403`. Тело ограничено 64 КиБ,
  `Transfer-Encoding: chunked` отклоняется (`400`), слишком большой
  `Content-Length` — `413`. Ответы содержат `Content-Security-Policy`
  (`default-src 'none'`, только inline-стили/скрипт и `connect-src
  'self'`), `X-Content-Type-Options: nosniff` и `Referrer-Policy:
  no-referrer`; внешние ресурсы не загружаются.
- `--serve` не сочетается с `--month`, `--out` и `--open`; `--port`
  допустим только вместе с `--serve`.
- Одновременно обслуживается одно соединение (локальный сценарий для
  одного пользователя); снимки читаются на каждый запрос, поэтому
  изменения из CLI или `kepler daemon` видны сразу.

JSON-формы: `add` — `{"format":"kepler-schedule","version":1,"action":"add",
"job":{id,title,message,due,every,created,updated,last_fired,fired}}`;
у cron-напоминания в `job` (в `add` и `list`) добавляется `"cron":"EXPR"`
после `"every":0`, у watch-напоминания — `"watch":"ABS_PATH"` и
`"watch_sig":"..."` (при этом `due` и `every` равны 0), у
web-напоминания — `"web":"URL"` и `"web_sig":"<16 hex>"` (`due` и `every`
тоже 0), у event-напоминания — `"event":"SPEC"` и
`"event_sig":"running|stopped|online|offline|up|down"` (`due` и `every`
тоже 0); события истории получают `"watch":"ABS_PATH"`, `"web":"URL"` или
`"event":"SPEC"`;
`cancel` —
`action:"cancel"` с `id` и `title`; `list` —
`jobs` (и `history` при `--history`); `log` — `{"format":"kepler-schedule-log",
"version":1,"history":[...]}`; `run` — `{"format":"kepler-schedule-run",
"version":1,"fired":N,"notified":N,"notify_failed":N,"missed":M,
"next_due":T,"spoken":N,"speak_failed":N}`; `next` — `{"next_due":T}`; `path` — `{"path":"..."}`;
`daemon --json` печатает событие `{"format":"kepler-schedule-daemon",
"version":1,"event":"started","interval":...,"pid":...,"path":"..."}`
(с `"camera":true,"camera_source":"..."` при `--camera`), затем JSON-сводки
`run` при срабатываниях; падение воркера камеры добавляет событие
`"event":"camera_stopped","error":"..."`.

Инструменты агента: `schedule_add` (требует подтверждения; `message`
обязателен, `title`, ровно одно из `in`/`at`/`cron`/`watch`/`web`/`event`,
`every`; `cron` и `watch` нельзя сочетать с `in`/`at`/`every`, а `watch` —
ещё и с `cron`, `web` — с `in`/`at`/`cron`/`every`/`watch`, `event` — с
`in`/`at`/`cron`/`every`/`watch`/`web`; сообщение — как в CLI),
`schedule_list` (только чтение; `limit`
1..100, по умолчанию 20, `history=true` добавляет историю) и
`schedule_cancel` (требует подтверждения; `id`). Сводка `schedule_add` при
`cron` — `schedule_add(TITLE, cron EXPR)`, при `watch` —
`schedule_add(TITLE, watch PATH)`, при `web` —
`schedule_add(TITLE, web URL)`, при `event` —
`schedule_add(TITLE, event SPEC)`. `plan` содержит весь read-only набор
(включая `schedule_list`, но без изменения напоминаний).

Инструменты агента для очереди: `queue_list` (только чтение; `limit`
1..500, по умолчанию 20, `status` — `pending`/`running`/`done`/`failed`),
`queue_add` (требует подтверждения; `prompt` обязателен, до 4096 байт с
`\n`/`\t`; `mode` — `agent` (по умолчанию) или `plan`; `max_steps` 1..100,
по умолчанию 20; `in`/`at` — задержка в секундах или Unix timestamp;
`attempts` 1..20, по умолчанию 3; `timeout` 1..86400 с, по умолчанию 300;
`policy` — JSON-массив до 32 правил `"tool pattern allow|ask|deny"`;
`allow_tools`, `auto`; опционально `model`, `ctx` и `npred` 0..максимума
токенов, а также `task_id` и `parent_session` — по умолчанию
`parent_session` — журнал текущего чата) и `queue_cancel` (требует
подтверждения; `id`). Сводки —
`queue_list(limit N, status S)`, `queue_add(mode, "prompt-oneline")`
(длинный промпт обрезается с `...`), `queue_cancel(#N)`. `queue_add`
создаёт фоновую headless-задачу, которую позже выполняет `kepler queue
run` или `kepler daemon`. `plan` содержит `queue_list`, но не добавление
и отмену задач.

Субагент запускается синхронно инструментом `run_subagent` (в `agent`,
требует подтверждения; ресурс политики — имя роли): `prompt` обязателен,
`role` — один из шаблонов, `max_steps` 1..100 (по умолчанию 20), `timeout`
1..86400 с (180), `allow_tools`, `model`, `ctx`, `npred`. Роли:
`research` (по умолчанию, `--mode plan`: только чтение файлов/веба/памяти/
журналов и `list_devices`), `files` (`--mode agent`; правка файлов/доков и
отчётов, `run_command` только с `allow_tools`), `camera`
(`view_camera`/`view_image`), `devices` (`list_devices`, `listen_mic`,
`speak`, `view_camera`), `general` (набор `agent`, изменения — через
`allow_tools`). У ролей с allowlist политика начинается с `* * deny`, затем
разрешённые инструменты; всем ролям запрещены `run_subagent`, `queue_add`
и `queue_cancel`, а дочернему процессу выставляется
`KEPLER_SUBAGENT_DEPTH=<глубина+1>` (при `KEPLER_SUBAGENT_DEPTH >=
KEPLER_SUBAGENT_MAX_DEPTH` (по умолчанию 1) вложенный спавн отклоняется).
Запуск идёт через тот же механизм, что и агентная очередь: дочерняя
headless-сессия с отдельным журналом `task-<id>.jsonl`, но задача сразу
помечается `running` и выполняется на месте без `worker.lock`, одной
попыткой и без записи `task_result` в журнал родителя. До 4 вызовов
`run_subagent` в одном ответе модели выполняются параллельно (очередь
выделяет каждому запуску слот отмены; пятый одновременный вызов ждёт
освобождения слота). Инструмент
возвращает компактный JSON-конверт `task_result` (`status`, `child_session`,
`journal`, `summary`, `spoken_answer`, `findings`, `sources`, `artifacts`,
`open_questions`, `actions`, `error`, ...); при неудаче ребёнка это
`status:"failed"` с `error`, а не отдельная ошибка вызова. Сводка —
`run_subagent(role, "prompt-oneline")` (до 60 символов + `...`). Полный
дочерний транскрипт доступен через `session_search`/`session_read`.

### Очередь задач

```sh
kepler queue list [--limit N] [--status pending|running|done|failed] [--json]
kepler queue add [--in DURATION | --at UNIX_TIME] [--attempts N] \
    [--timeout DURATION] [--json] -- COMMAND [ARG...]
kepler queue add --agent|--plan -p PROMPT [--max-steps N] \
    [--policy RULE]... [--allow-tools] [--auto] [--model PATH] \
    [--ctx N] [-n N] [--task-id ID] [--parent-session SESSION] \
    [--in DURATION | --at UNIX_TIME] [--attempts N] \
    [--timeout DURATION] [--json]
kepler queue show ID [--json]             # детали и хвост вывода
kepler queue cancel ID [--json]           # убрать задачу из очереди
kepler queue clear [--json]               # удалить завершённые (done/failed)
kepler queue run [--max-tasks N] [--json] # разово выполнить созревшие
kepler queue path [--json]                # путь к queue.jsonl
```

`queue add` по умолчанию ставит задачу на сейчас, с 3 попытками и таймаутом
60 с на попытку (300 с для агентной задачи); `--in` — задержка от текущего
момента (секунды или суффикс `s/m/h/d/w`, `0` — сразу), `--at` —
положительный Unix timestamp; `--attempts` — 1..20, `--timeout` — 1 с..24 ч
(86400 с). Опции разбираются только до `--` или до первого не-опционного
аргумента: всё остальное — argv команды как есть (включая аргументы,
начинающиеся с `-`). Команда запускается напрямую через `execvp`, без
shell, stdin — `/dev/null`; stdout и stderr объединяются и захватываются в
хвост до 64 КиБ (при переполнении начало отбрасывается и добавляется маркер
`[...truncated...]`). Лимиты: 1..64 аргумента, каждый до 4096 байт, суммарно
до 16384 байт, без управляющих символов, первый аргумент непустой; `due`
положительный и не дальше 10 лет вперёд.

Агентная задача вместо argv хранит промпт и параметры запуска:
`--agent` (по умолчанию) или `--plan` выбирает режим, `-p/--prompt`
(или все позиционные аргументы после опций, склеенные пробелами) задаёт
prompt 1..4096 байт (`\n`/`\t` разрешены, прочие управляющие символы
нет), `--max-steps` — 1..100 (по умолчанию 20), `--policy RULE`
повторяется до 32 раз (правило `"tool pattern allow|ask|deny"`, до 511
байт, проверяется локально), `--allow-tools` и `--auto` включают
одноимённые флаги `chat`, `--model PATH` (до 512 байт без управляющих),
`--ctx N` и `-n/--n-predict N` (0 — по умолчанию). Агентные опции без
`--agent`/`--plan` отклоняются; `--agent` и `--plan` можно указывать
повторно (побеждает последний). `--task-id ID` (1..64 байт из букв, цифр,
`.`, `_`, `-`, `:`; по умолчанию `task-<id>`) и `--parent-session SESSION`
(1..1024 байт без управляющих символов; путь журнала с `/`/`~` или id
сессии в каталоге `KLLM_CHAT_LOG_DIR`/`sessions`, с `.jsonl` или без)
задают родословную дочерней задачи. Каждая агентная задача получает
собственный журнал `task-<id>.jsonl` в каталоге сессий (при занятом имени
после очистки очереди — `task-<id>-<время>[-<pid>].jsonl`), который виден
`session_search`/`session_read`. Воркер запускает headless-фронтенд
`sibling chat` (или `$KEPLER_CHAT_BIN`, иначе `chat` из `PATH`) как
`chat --mode MODE --max-steps N [--policy RULE]... [--allow-tools]
[--auto] [--model PATH] [--ctx N] [-n N] [--session-journal FILE]
--format json -p PROMPT` с раздельным захватом stdout (до 1 МиБ) и stderr
(до 64 КиБ). Успех — выход 0, JSON-документ `{"type":"response",...}` с
`exit_code:0` и пустым `error`; сохранённый `output` — финальный `answer`,
`error` пуст. Из JSON-конверта сохраняются `summary` (если пуст —
из `spoken_answer`/`answer`), `spoken_answer` (если пуст — короткая версия
ответа), `findings`, `sources`, `artifacts`, `open_questions`, `actions`
(отсутствующие массивы — `[]`, текст очищается от управляющих символов и
ограничивается). Невалидный JSON, ненулевой `exit_code`/статус процесса
или JSON-ошибка считаются неудачной попыткой: `error` — текст
JSON-ошибки, `exited with status N`, `agent returned invalid JSON` или
ошибка exec/таймаута, а `output` — безопасно очищенный хвост stdout (или
stderr) для отладки. Ретраи, backoff и восстановление после падения
работают так же, как для argv-задач. По завершении (`done` или `failed`
после исчерпания попыток; не при ретрае/прерывании/отмене) в журнал
`parent_session` дописывается компактная запись `{"role":"task_result",
"content":"{...}","ts":...}`, где `content` — JSON с `type:"task_result"`,
`task_id`, `queue_id`, `status`, `child_session`, `journal`,
`parent_session`, `started`, `finished`, `updated`, `attempts`,
`max_attempts`, `exit_code`, `error`, `summary`, `spoken_answer`,
`findings`, `sources`, `artifacts`, `open_questions`, `actions`; полный
дочерний журнал в родителя не копируется.

Хранилище — `$KEPLER_QUEUE_DIR/queue.jsonl`, иначе абсолютный
`$XDG_DATA_HOME/kepler/queue/queue.jsonl`, иначе
`~/.local/share/kepler/queue/queue.jsonl` (каталог `0700`, файлы `0600`,
атомарная запись temp+rename, до 500 задач и 4 МиБ). Мутации сериализуются
`queue.lock`, а выполнение — эксклюзивным `worker.lock` (второй `queue run`
или воркер получает ошибку `another kepler queue worker is already
running`). Задача хранит `id`, `kind` (`argv` или `agent`), для argv —
`argv`, для агента — `prompt`, `mode`, `max_steps`, `policy`,
`allow_tools`, `auto`, опционально `model`, `ctx`, `npred`, а также общие
`due`, `attempts`, `max_attempts`, `timeout`, `status` (`pending`,
`running`, `done`, `failed`), `exit_code`, `output`, `error`, `created`,
`updated`, `last_run`, а для агентной — `task_id`, `parent_session`,
`journal`, `started`, `finished`, `summary`, `spoken_answer`, `findings`,
`sources`, `artifacts`, `open_questions`, `actions`. Старые строки без
`kind` считаются argv-задачами;
неизвестный `kind` отклоняется. `list` сортирует активные
(`pending`/`running`) по `due` и `id`, завершённые — по времени обновления;
для агентной задачи в человекочитаемом выводе метка —
`agent[режим] <однострочный prompt до 160 байт>` (переводы строк и
табуляция заменяются пробелами, при обрезке добавляется `...`). `show`
печатает команду в shell-подобном виде или поля агентной задачи (prompt,
mode, max steps, policy, allow tools, auto, model/ctx/npred при наличии,
а также `task id`, `parent session`, `journal`, `started`/`finished`,
`summary`, `spoken answer`, непустые массивы результата)
только для чтения, счётчики, коды и хвост вывода; `cancel` удаляет задачу
(если она выполнялась, результат будет отброшен, а в сводке `run`
увеличится `cancelled`); `clear` оставляет только активные.

`queue run` (и `kepler daemon`, удерживающий `worker.lock` на всё время
работы и выполняющий задачи в фоновом потоке) выполняет созревшие задачи
(`due <= now`) по одной в собственной процессной группе. Ненулевой выход,
смерть от сигнала, ошибка `exec` (`exit_code` 127, `exec failed: ...`) или
таймаут (SIGTERM всей группе,
через 200 мс SIGKILL; `error` — `timed out after Ns`, `exit_code` —
отрицательный номер сигнала либо 124) считаются неудачной попыткой: пока
`attempts < max_attempts`, задача возвращается в `pending` с задержкой
5 с, 10 с, 20 с, ... (экспоненциально, максимум 1 ч), иначе переходит в
`failed`. Успешный выход 0 — `done`, `error` пуст, `output` содержит хвост
вывода. Задача, оставшаяся в `running` после падения воркера,
восстанавливается при следующем `run` (проверка владения `worker.lock`):
если попытки исчерпаны — `failed` с `error="interrupted before
completion"`, иначе `pending` с `due=now` и той же ошибкой, после чего
может выполниться в этом же запуске; счётчик `recovered` показывает число
таких задач. Прерванная штатным завершением `daemon` задача (сигнал
`SIGINT`/`SIGTERM`) не считается неудачной попыткой: попытка возвращается,
задача остаётся `pending` с `due=now` и `error="interrupted before
completion"`, чтобы выполниться после следующего запуска. `run --max-tasks
N` ограничивает число выполнений за запуск.
Если задачи нет в хранилище к моменту завершения команды (её отменили во
время работы), результат отбрасывается.

CLI `queue run` без `--json` печатает `(no tasks due)`, если ничего не
выполнялось и не восстанавливалось; `daemon` при `--json` печатает
сводку `kepler-queue-run` только на тиках с `ran > 0` или `recovered > 0`.
JSON-формы: `add` — `{"format":"kepler-queue","version":1,"action":"add",
"task":{...}}`; `list` — `{"format":"kepler-queue","version":1,"now":T,
"total":N,"tasks":[...]}`; `show` — `{"format":"kepler-queue","version":1,
"task":{...}}`; `cancel` — `action:"cancel"` с `id` и `command`
(метка задачи); `clear` — `{"format":"kepler-queue","version":1,
"action":"clear","removed":N,"remaining":M}`; `run` —
`{"format":"kepler-queue-run","version":1,"ran":N,"succeeded":N,
"retried":N,"failed":N,"cancelled":N,"recovered":N,"next_due":T}`; `path` —
`{"path":"..."}`. У агентной задачи в JSON есть `"kind":"agent"`, `prompt`,
`mode`, `max_steps`, `policy`, `allow_tools`, `auto` (и опциональные
`model`, `ctx`, `npred`), а также `task_id`, `parent_session`, `journal`,
`started`, `finished`, `summary`, `spoken_answer`, `findings`, `sources`,
`artifacts`, `open_questions`, `actions` вместо `argv`. Повреждённая строка JSONL,
неизвестный статус, дубликат `id`, превышение размера/числа задач или
символическая ссылка вместо `queue.jsonl` отклоняются конкретной ошибкой
без перезаписи хранилища. Агентные задачи для очереди — `queue_list`
(только чтение, в том числе в `plan`), `queue_add` и `queue_cancel`
(с подтверждением/политикой).

### Постоянный голосовой сервис: `kepler chatd`

```sh
kepler chatd start [--foreground] [--voice] [--wake-word WORD]
                   [--model MODEL] [--ctx N] [--mode chat|agent|plan]
                   [--socket PATH] [--journal FILE] [--json]
kepler chatd stop|restart|status|ping [--socket PATH] [--json]
kepler chatd ask [--mode chat|agent|plan] [--max-steps N]
                 [--speak|--no-speak] [--timeout SEC] TEXT... [--json]
kepler chatd speak|say TEXT...
kepler chatd voice on|off [--wake-word WORD]
kepler ask TEXT...                   # алиас `kepler chatd ask`
```

`chatd` — постоянный голосовой агент поверх того же headless-чата: один
долгоживущий процесс держит загруженную модель, прогретый контекст и
канонический append-only JSONL-журнал, а управляется через AF_UNIX
control socket (по строкам JSON, без TCP и без демона в отдельном
интерпретаторе). `chatd start` без `--foreground` запускает дочерний
`chat --daemon`, отвязанный через `setsid`, пишет stdout/stderr в
`<socket>.log` и ждёт ответа `ping`; повторный `start` идемпотентен
(`already_running:true`). `--foreground` делает `execv` в `tools/chat`
(удобно для systemd). `kepler chatd restart` сначала штатно останавливает
старый экземпляр, затем запускает новый.

Сокет: `--socket`, иначе `KEPLER_CHATD_SOCKET`, иначе
`$XDG_RUNTIME_DIR/kepler/chatd.sock`, иначе
`/tmp/kepler-chatd-<uid>.sock`; каталоги создаются `0700`, сокет `0600`.
Эксклюзивность обеспечивает `flock` на `<socket>.lock` (внутри pid
процесса); занятый lock — ошибка запуска. Журнал по умолчанию — тот же
главный `chat-main.jsonl` в каталоге сессий (`--journal FILE`
переопределяет, `KLLM_CHAT_MAIN=0` откатывает на `chatd.jsonl`); при
старте существующий журнал восстанавливается в live-историю/KV (запись
продолжается в тот же файл, полный лог не копируется). Модель и режим
берутся из `kepler.conf`/`chat.conf` и переопределяются `--model`, `--ctx`,
`--mode`; `cloud://NAME` и `http(s)://` передаются как есть, локальные имена
разрешаются каталогом моделей. `--voice` (или сохранённый `hands_free=on`)
поднимает голосовой поток: микрофон/ASR, wake-word, barge-in и голосовые
команды, ответы озвучиваются (`spoken_answer`, короткая версия для TTS).

Протокол — один JSON-объект в строке на соединение; несколько запросов
можно слать в одном соединении. Операции:

- `ping` → `{"ok":true,"pong":true,"pid":...,"version":1}`.
- `status` → `pid`, `model`, `ctx`, `mode`, `journal`, `ready`, `busy`,
  `queue`, `voice`, `listening`, `hands_free`, `wake_word`, `barge_in`,
  `speak_busy`, `uptime_ms`, `requests`, `turns`, `last_error`.
- `ask` (`text`, опционально `mode`, `max_steps`, `speak`) → `answer`,
  `spoken_answer`, `actions` (`name`, `summary`, `ok`, `at`), `mode`,
  `ptok`, `gtok`, `prefill_ms`, `decode_ms`, `ttfb_ms`, `journal`; ошибка —
  `{"ok":false,"error":"..."}`. Ходы сериализуются через одну очередь
  (до 64 ожидающих), поэтому `ping`/`status`/`stop` отвечают сразу даже
  во время долгого хода или генерации. `stop` прерывает текущий ход и
  останавливает озвучку, но не завершает сервис (следующий `ask` снова
  работает — флаг прерывания сбрасывается атомарно перед ходом).
- `speak`/`say` (`text`) — поставить текст в TTS (ошибка `speech is busy`,
  если озвучка занята); `voice` (`enable: bool`, опционально `wake_word`) —
  включить/выключить голосовой поток.
- `shutdown` — штатно завершить сервис (закрыть сокет, дождаться
  соединений, отправить `STOPPING=1`); `kepler chatd stop` использует его и
  при необходимости откатывается на SIGTERM, а затем ждёт удаления сокета и
  lock-файла.

Обратная совместимость ошибок: неизвестная операция, битый JSON, пустой
текст, неверный `mode`/`max_steps`/`speak`/`enable` и слишком длинный
`wake_word` возвращают `{"ok":false,"error":"..."}` без падения демона.
`--json` у CLI печатает машинный JSON (включая ошибки) и возвращает
ненулевой код при `ok:false`/сбое соединения. Для systemd есть
`contrib/kepler-chatd.service` (`Type=notify`, `ExecStart=... kepler chatd
start --foreground`, `WatchdogSec=120`): демон шлёт `READY=1` после bind,
`WATCHDOG=1` с шагом половины `WATCHDOG_USEC` (в том числе во время хода)
и `STOPPING=1` перед выходом.

### MCP-серверы

В `agent` подключаются MCP-серверы (stdio или Streamable HTTP) из
`~/.config/kepler/mcp.conf` (`$KLLM_MCP_CONFIG`), по строке: имя, пробел,
команда или `http://` URL.

```ini
# ~/.config/kepler/mcp.conf
engram  engram serve
code    http://127.0.0.1:8337/mcp
ast     http://127.0.0.1:8338/mcp
```

- HTTP: `Mcp-Session-Id`, `MCP-Protocol-Version`, ответы JSON и SSE
  (включая chunked), при закрытии best-effort `DELETE`. TLS не влинкован:
  для HTTPS поднимите локальный `stunnel`/`socat`/nginx на loopback и
  укажите `http://127.0.0.1:PORT/mcp`.
- Инструменты получают префикс имени сервера (`engram_save`,
  `code_search_code_advanced`); в `plan` MCP-инструментов нет. Вызов требует
  подтверждения, если не `--allow-tools`/`--auto`/always и не запрещён
  `policy`.
- `/mcp` — статус, `/mcp tools`, `/mcp reload`, `/mcp on|off`; зависший или
  упавший сервер не роняет чат (ошибка/таймаут вызова). Если `engram` есть в
  `PATH`, чат один раз предложит `/mcp add engram`.
- Автоматический engram recall: если среди MCP-инструментов есть
  `engram_context` (или запасной `engram_search`), каждый обычный ход
  запрашивает у engram релевантные факты по тексту пользователя (лимит 4) и
  добавляет их компактной карточкой в пользовательское сообщение, а не в
  системный префикс (кэш префикса остаётся байтовым). Проект берётся из
  `KEPLER_ENGRAM_PROJECT`, затем `KEPLER_PROJECT`, затем имя текущего
  каталога (иначе `general`); факты engram помечены как внешняя память и не
  смешиваются с локальной `memory_recall`. `KEPLER_ENGRAM_AUTO=0` отключает
  авто-вызовы. Во время `/resume` и прогрева системного префикса
  авто-подмешивание выключено, чтобы снапшоты и воспроизведение журнала не
  зависели от сети; упавший/пустой ответ engram молча пропускается.

## Настройки чата

Файл отдельный от `kepler.conf`. Слои (следующий перекрывает): встроенные
значения + `[sampling]`/модель/ctx из `kepler.conf` → `/etc/kepler/chat.conf`
(`$KLLM_CHAT_SYS_CONFIG`) → `$XDG_CONFIG_HOME/kepler/chat.conf`
(`$KLLM_CHAT_CONFIG`) → CLI. Записывается только пользовательский файл,
атомарно (temp + `rename`). Комментарии — `#`/`;`, разделитель — пробел
или `=`.

```ini
# ~/.config/kepler/chat.conf
mode        chat        # chat | agent | plan
temp        0.70
top_k       40
top_p       0.95
min_p       0.05
repeat      1.05
repeat_last 64
n_predict   1024        # 0 = до eos/конца контекста
think       off
stats       on
greedy      off
allow_tools off
max_steps   0
compact     on
compact_pct 75
mcp         on
log         on
snap        on
snap_every  4
keep_days   3650
keep_mb     102400
keep_auto   off
mouse       on
update_check on
lang        en          # ru для русской локали, иначе en; en | ru
speak       off         # Ctrl+T / /speak last
speak_auto  off
speak_model             # каталог TTS; пусто = KEPLER_TTS_ONNX, silero_v5_6_ru, ru_vits
speak_max   0
asr_model   gigaam-v4-e2e-ctc
asr_auto_pull off       # скачать ASR при первом запуске
hands_free  off         # непрерывный голосовой цикл (--hands-free)
wake_word               # слово вызова; пусто/off/any = любая речь
wake_ttl    300         # сек: окно после слова вызова без повтора (0 = каждый раз)
voice_only  off         # ожидаемый профиль голоса (--voice NAME; другие слышны отдельным профилем)
barge_in    off         # перебивать озвучку по слову вызова (--barge-in)
dict_silence 0          # мс тишины (0 = 1600; при wake_word не меньше 3000)
place       auto
model       ~/models/Qwen3.5-0.8B-Q4_K_M.gguf
ctx         8192
seed        1234
# policy write_file /etc/* deny
# policy run_command git * allow
```

- `/set key value` применяет и сохраняет; `/policy ...` — правило доступа.
  `/settings` (или `kepler chat --settings` без загрузки модели) открывает
  панель: стрелки, Enter, `s`, Esc; в ней `ctx`, `language`, `layout`.
  Полная форма настроек (включая голос и модель) доступна в браузере:
  `kepler planner --serve` → «Настройки» (`/settings`).
- `hands_free on` из `chat.conf` действует только в интерактивном TTY и не
  ломает `-p`, piped-ввод, `--mic`, `--image`, `--file`, `--json`,
  `--quiet` и `--repl`; явный `--hands-free` с несовместимыми флагами
  по-прежнему ошибка. Если пользовательского/системного `chat.conf` ещё
  нет, установлены ASR и TTS и запуск интерактивный, чат включает
  голосовой ассистент (`hands_free`, слово «кеплер», озвучка) по умолчанию;
  сохранённый конфиг всегда важнее. Если пакетов ASR/TTS нет, первый
  интерактивный запуск один раз предлагает скачать `gigaam-v4-ctc` и
  `silero-v5-6-ru` (`[y/N]`); отказ/попытка запоминаются в
  `$XDG_STATE_HOME/kepler/voice-prompted` (по умолчанию
  `~/.local/state/kepler/voice-prompted`), удалите файл, чтобы предложить
  снова.
- Проверка обновлений GitHub (`update_check on`, `KLLM_UPDATE_CHECK=0`
  выключает, `KEPLER_UPDATE_URL` меняет ленту): зелёный `↑ vX.Y.Z` или
  `/update` (подтверждение `[y/N]`, принимает `y`/`н` в русской раскладке),
  `/update check` — только проверка. Установщик заменяет файлы атомарно,
  поэтому `/update` и повторный запуск `install.sh` работают при запущенных
  `chat`/`serve`; перезапустите процесс, чтобы использовать новую версию.
- Мышь (`mouse on|off`, `/set mouse off`, `Ctrl+O`): колесо/`PgUp`/`PgDn`
  листают, клик ставит курсор/открывает настройки, перетаскивание выделяет
  и копирует (`wl-copy`, `xclip`/`xsel`, OSC 52). Справа панель сессии и
  полоса прокрутки, при прокрутке — «Jump to latest ↓».
- Клавиши TUI собраны в слоистый реестр (`include/chat_keymap.h`,
  `src/chat_keymap.c`): у слоёв есть область фокуса (ввод, палитра, панель) и
  приоритет, а последовательности могут быть многошаговыми с тайм-аутом.
  `/keys` печатает слои, привязки и перекрытые (shadowed) клавиши прямо из
  реестра; `Ctrl+X` — префикс: `b` панель, `p` палитра, `m` режим, `t`
  озвучка. Одиночные клавиши (`Ctrl+P`, `Ctrl+B`, `Shift+Tab`, `Ctrl+G`,
  `Ctrl+T`, `Ctrl+O`, `Esc`, `PgUp`/`PgDn`) и ввод текста работают как
  раньше: необработанная клавиша уходит в редактор строки.
- `Ctrl+B`: вкладки `Subagents`/`Shell`/`Terminals`; `Shell` показывает
  выполняющиеся команды, их карточки в истории раскрываются кликом.
  Тривиальные `touch`/`echo >` как shell-карточка не показываются.
  `Subagents` показывает живые и недавние запуски `run_subagent` (роль/задача,
  статус `running`/`done`/`failed`/`cancelled` и время); `↑↓` выбирает,
  `Enter` или клик открывает задачу и полный отчёт отдельной раскрываемой
  карточкой в истории, `Ctrl+D` останавливает все активные запуски
  (дочерние процессы завершаются, родительский ход получает компактные
  `failed`-конверты с ошибкой `cancelled by user`, в списке они помечаются
  `stopping`). `Esc`/`Ctrl+C` тоже останавливают активных субагентов.
  Список ограничен 16 записями (старые завершённые вытесняются).
- Язык: `/lang en|ru`, `--lang`, `language` в `chat.conf` (команды/ключи
  остаются английскими). Пока `chat.conf` и `--lang` не заданы, язык
  выбирается по локали (`LC_ALL` → `LC_MESSAGES` → `LANG` → `LANGUAGE`):
  `ru*` — русский, иначе английский.

## Голос: ASR, TTS и раскладка

- `--mic` — одна фраза до паузы; `--mic-file FILE.wav` — готовый WAV.
  Конец фразы определяет дешёвый энергетический VAD в `audio_capture`
  (`dict_silence`, 20 мс кадры, по умолчанию 1600 мс): порог 1.5× шумового
  пола и не ниже 250 RMS, после 250 мс калибровки для старта нужно ~200 мс
  речи. Затухающий DC-щелчок, с которого иногда стартует HDA/PipeWire-вход,
  гасится: первые 260 мс сглаживаются, сигнал идёт через ФВЧ 400 Гц, а порог
  поднят до подтверждения речи; поэтому щелчок не взводит VAD и не съедает
  начало фразы. Если установлен нативный GigaAM VAD, запись
  дополнительно прерывается раньше по потоковым вероятностям (`VadStream`,
  окно 2000 мс, шаг 80 мс, минимум речи 150 мс, endpoint 400 мс хвоста
  тишины не раньше 900 мс энергетической тишины; после слова вызова без
  запроса и до его появления в партиалах ранний endpoint не срабатывает;
  для завершённого запроса (`speech_request_complete`: точка/вопрос/восклицание,
  два слова без висящего предлога/союза или голосовая команда) достаточно
  900 мс тишины, а незавершённая фраза и одно слово вызова по-прежнему ждут
  полные 4 с), а затем границы готовой записи уточняются тем же VAD перед
  ASR; без модели или с `KEPLER_VAD=0` остаётся порог `dict_silence`. В режиме без
  рук ожидание в тишине не печатает «слушаю»/«речь не обнаружена» на
  каждом цикле. После слова вызова играет короткий тихий двухнотный сигнал
  (запись и распознавание идут сразу, без ожидания сигнала), а затем в
  строке состояния просто горит `слушаю…` до завершения фразы: 4 секунды
  тишины после сигнала (любая речь сбрасывает интервал), по их окончании
  ход уходит в распознавание. Видимого отсчёта секунд нет.
  `--hands-free` (или `/hands-free [on|off|wake WORD]`) — цикл без рук:
  запись до тишины (`dict_silence`), ход, ожидание конца озвучки, снова
  запись. Полудуплекс: во время генерации и речи микрофон закрыт.
  `--barge-in` (или `barge_in on`, `/set barge_in on`) при заданном
  `wake_word` оставляет микрофон открытым во время озвучки: фраза, начатая
  со слова вызова, останавливает TTS (при потоковом ASR — сразу по
  совпадению партиала, иначе после расшифровки) и сразу становится
  следующим ходом; речь без слова вызова отбрасывается. Опция выключена по
  умолчанию и не содержит эхоподавления — включайте, если колонки не
  перебивают слово вызова.
  «стоп»/`stop` останавливает озвучку и текущий ход, но не выключает
  режим — чат продолжает слушать; выключить его можно только `Ctrl+C` в
  терминале или `/hands-free off`, а голосовые «выход»/`exit`/`goodbye`
  объясняют это и не завершают сессию. «Включи режим свободные руки» (и
  английские варианты) подтверждает включённый режим. «Повтори»/`repeat`/
  «ещё раз» повторяют озвучку последнего ответа (`last_answer`) без запроса
  к модели; `wake_word` (`--wake-word`) требует слово в начале
  фразы, пустое значение принимает любую речь. `wake_ttl` (`--wake-ttl`,
  по умолчанию 300 с; 0 — слово вызова каждый раз) открывает после
  слова вызова сессию на указанное время: следующие фразы можно говорить
  без повтора, каждое успешное обращение продлевает окно, а модель
  получает пометку об активной сессии. Для фоновых реплик «не ко мне»
  модель отвечает ровно `0`: клиент не озвучивает и не показывает такой
  ответ, не обновляет `last_answer` и не продлевает сессию. `--voice NAME`
  (или `voice_only NAME`) задаёт ожидаемый профиль говорящего по
  приватному профилю голоса (`kepler voice enroll NAME FILE.wav`, файл
  `~/.local/share/kepler/voices/reference.json` с правами 0600): CAM++
  узнаёт этого человека при cosine ≥ 0.6 и отрыве от второго кандидата
  ≥ 0.05. Другие говорящие при этом не отбрасываются (при несовпадении
  один раз пишется предупреждение): известный человек сохраняет свой
  профиль, а незнакомый голос автоматически получает провизорный профиль
  `guest-N` с ролью `guest` (без отдельного владельца) и слышен в диалоге;
  `off`/`any` снимает ожидание. Шум, пустая запись
  или отсутствие модели говорящего в ограниченном режиме по-прежнему
  отклоняются. Профили перечисляет `kepler voice speakers`, удаляет
  `kepler voice forget NAME`; `speakers --json` и таблица `speakers` также
  показывают роль (`owner`/`member`/`guest`).
  CAM++-идентификация выполняется для каждой принятой голосовой фразы и в
  обычном голосовом режиме (не только с `--voice`): уверенное совпадение
  (cosine ≥ 0.65) плавно подмешивает новый вектор в сохранённый отпечаток
  в фоне (`voice_book_adapt`, вес 0.1, атомарная запись 0600), улучшая
  распознавание со временем, и передаёт имя/роль говорящего в ход (память
  и обращение по имени). Профиль человека наполняется поэтапно:
  1) по голосу — незнакомый принятый голос сразу закрепляется как
     `guest-N` (роль `guest`), поэтому повторные фразы того же говорящего
     узнаются до того, как он назовётся; слишком неоднозначный голос
     остаётся в буфере последних до 3 принятых фраз (после фильтра
     шума/эха) для диалогового заучивания;
  2) по фактам из разговора — для активного голосового профиля
     детерминированно извлекаются якорные профильные фразы («меня зовут…»,
     «я живу в…», «я предпочитаю…», «я работаю…», «я родился в…») и явные
     «запомни…»/«remember…» и сохраняются в персональной памяти этого
     профиля; модель также сохраняет факты через `memory_save` (по
     умолчанию активный speaker). Если `guest-N` называет имя, профиль
     автоматически переименовывается/повышается (первый человек становится
     `owner`, последующие — `member`/`guest`), а его записи памяти
     переносятся на новое имя; `enroll_speaker(name, role)` делает то же
     явно (при совпадении имени с существующим профилем отпечатки
     объединяются). Владелец остаётся главным до явной передачи
     `transfer_owner(from, to)` (повторный `enroll_speaker` с ролью `owner`
     при существующем владельце отклоняется);
  3) по фото/видео и прочим материалам — просмотренные в голосовом ходе
     изображения (`view_image`), а также вложения `@file` автоматически
     записываются в профиль активного говорящего с тегами `profile,media`
     (ключ `profile-media-…`, путь/размер в `content`); модель дополняет их
     наблюдениями через `memory_save` с тегами `profile,media` (например
     `profile-photo`/`profile-video`). Эти записи попадают в персональную
     карточку профиля и переносятся при переименовании.
  Пока говорящий не назвался, он остаётся провизорным `guest-N`; если
  голос слишком неоднозначен для авто-профиля, он всё равно слышен и может
  быть заучен через `enroll_speaker`. В профиле ещё без владельца ассистент
  попросит имя и закрепит владельца. Консольный `kepler voice enroll NAME
  FILE.wav` остаётся альтернативой.
  Слово вызова сравнивается
  без учёта регистра и с латиницей/кириллицей (`Kepler` совпадает с
  `кеплер`, `Jarvis` — с `джарвис`); для фразы с ним пауза-фолбэк длиннее
  (`dict_silence` не меньше 3000 мс), а пауза после одного только слова
  вызова не завершает ход. При доступном потоковом пакете
  GigaAM-v4-RNNT слово вызова ищется в партиалах во время записи (совпадение
  «залипает»), поэтому фраза без него завершается без полного прохода ASR, а
  при найденном слове возвращается итоговая расшифровка потока; при сбое
  потока или без потоковой модели работает прежний полный проход с проверкой
  слова вызова в цикле. В этом режиме `speak` и
  `speak_auto` включаются на сессию. Подтверждение инструмента
  (`approve_tool` в `tools/chat_turn.c`) тоже голосовое: один короткий
  ответ через `chat_voice_listen` и `speech_approval()` — «да»/«yes»,
  «нет»/«no» или «всегда»/«always»; нераспознанный или неоднозначный
  ответ, ошибка микрофона/ASR — отказ.
  В режиме без рук работают и детерминированные голосовые команды
  планировщика (`speech_schedule_command` + `hf_schedule_run`, без запроса
  к модели): «напомни через 5 минут выпить чай», «напомни мне через 1 час
  30 минут позвонить маме», «напомни завтра в 9 утра принять лекарство»,
  «напомни в 18:30 позвонить маме», «напоминай каждый день в 9 утра пить
  воду», «напоминай каждые 5 минут проверять чат» и английские аналоги
  (`remind me in 5 minutes to drink tea`, `remind me tomorrow at 9am to
  take medicine`, `set a reminder every day at 9 to drink water`). Время
  можно назвать до или после текста; понимаются словесные числа и составные
  интервалы («через двадцать пять минут», «через 1 час 30 минут»),
  локальное время («в 18:30», «9pm», «завтра в 9») и повторы («каждый день
  в 9», «каждые 5 минут», «every day at 9», «every 5 minutes»). Часы без
  дня и маркера утра/вечера и явно прошедшее «сегодня» не угадываются, а
  уходят модели. Список — «покажи напоминания»/`show my reminders` (и
  «история напоминаний»/`show reminder history`), отмена — «отмени
  напоминание 3»/`cancel reminder number 3` (число можно словом «три»).
  Подтверждения и ошибки локализованы по языку чата, изменение сразу
  пишется в `schedule.jsonl` (без ожидания approve), логируется и
  озвучивается. Запрос без времени или с неоднозначной формулировкой
  уходит в обычный чат; команда с временем, но без текста («напомни через
  5 минут») детерминированно переспрашивает «Что напомнить?».
  В интерактивном чате `Ctrl+G` — push-to-talk: скользящее окно 4 с/1.5 с,
  текст растёт в строке ввода, после отпускания полная расшифровка
  уточняет регистр/пунктуацию; отправляет только Enter. `dict_hold
  on|off|auto`, `dict_silence <мс>` (1600 по умолчанию, до 10000; со словом
  вызова не меньше 3000). Внешний мост (`KEPLER_ASR_NATIVE=0`/`asr_cmd`) даёт
  текст только после распознавания.
- Нативный ASR: `src/onnx_exec.c` + 64-mel GigaAM-v4 CTC и RNN-T, без
  onnxruntime и Python. Нужны `KEPLER_ASR_ONNX` (по умолчанию
  `v4_ctc.int8.onnx` из кэша HF) и словарь `KEPLER_ASR_VOCAB`; матрица
  мел-фильтров встроена в бинарник (`src/asr_mel_data.h`), поэтому установка
  не требует Python/numpy. Явный `KEPLER_ASR_MEL` (или `mel` в манифесте) и
  существующий `~/.local/share/kepler/asr/gigaam_v4_mel.f32` имеют
  приоритет над встроенной; `python3 tools/asr_export.py` нужен только
  чтобы пересобрать/подменить файл. Каталог может содержать `kepler.json`
  (`graph`, `vocab`, `mel`, `audio_input`, `length_input`, `logits_output`;
  `KEPLER_ASR_MANIFEST`); без него — исторические имена и поиск в HF-кэше.
  Для RNN-T манифест добавляет `decoder`, `joint` и при необходимости
  `encoded_output`/`lengths_output`/`max_tokens_per_step`; режим также
  определяется по `rnnt` в имени графа. Движок проверяет входы/выходы всех
  трёх графов до чтения весов, жадный трансдьюсер повторяет эталон
  onnx-asr (состояние `h/c` и кэш выхода decoder переживают кадры, blank
  переиспользует кэш, не более `max_tokens_per_step` токенов на кадр,
  `▁` в словаре → пробел). Decoder и joint всегда открываются на CPU
  (`pipeline_open_cpu`), энкодер следует `KEPLER_ASR_GPU`.
  Потоковый пакет (`frontend` + `step` + `decoder` + `joint`, `vocab_format:
  lines`, `future_context_ms`: 640) даёт настоящий инкрементальный тракт:
  `AsrStream` копит 4×context кадров мел (64 кадра на чанк), гоняет
  `frontend` (`front_*` состояния) → `step` (`cache_0..53`, `position`,
  `cache_valid`, `context_frames`), переносит все `next_*`, затем жадно
  декодирует кадры `encoded` с постоянными `hi/ci/dec` и публикует
  накопительный текст; финальный хвост дополняется до кратного размера
  чанка с фактической длиной в `feature_lengths`. `tools/asr_native --info`
  печатает `frontend` и `context`; `asr_stream_update(..., final=1)` у
  потокового движка проходит тот же тракт и возвращает итоговый текст. В слот-реестр
  пишется суммарный размер трёх графов. `kepler voice status|check`
  проверяет этот набор до запуска движка. `tools/asr_native FILE.wav
  [--stream] [--info]`, `ASR_STREAM_SHOW=1`; `KEPLER_ASR_GPU=1/0` (иначе
  `KEPLER_ONNX_GPU`), `OX_PROF=1`, `OX_TRACE=1` (`OX_SHAPE=1` добавляет
  форму/размер выхода), `KEPLER_MI_CACHE=0`/`KEPLER_MI_CACHE_MB`,
  `ASR_TIMING=1` (для RNN-T печатает `T`, `Tenc`, `len`, `tokens`). На
  GT 740M фраза 4.5 с — ~1 с GPU / ~5 с CPU (было ~173 с); RNN-T CPU на
  фразе 2.35 с — ~2.9 с, пик RSS ~258 МБ; потоковый RNN-T CPU (640 мс
  контекст, 4 чанка) — ~2.3–2.4 с (было ~5.1 с), установившийся шаг
  ~0.5 с на чанк 640 мс (первый чанк ~0.7 с из-за упаковки кэша
  `MatMulInteger`), партиалы `""` → `Привет, мир` →
  `Привет, мир, как дела` → `Привет, мир, как дела?` на
  0.7/1.3/1.9/2.4 с аудио.
- Нативный VAD: GigaAM-v4 (`src/vad.c`, `include/vad.h`) на том же
  ONNX-исполнителе, без onnxruntime/Python. Вход — те же 64-mel признаки
  20/10 мс и встроенная матрица 161×64 (`src/gigaam_mel.c`,
  `include/gigaam_mel.h`, общий фронтенд с ASR), окно 10 с (1000 кадров,
  160 160 сэмплов) со сдвигом 160 000 сэмплов, хвост короче окна
  дополняется; выход `logits` → сигмоида на сетке 40 мс (640 сэмплов).
  Сегментатор повторяет `onnx_asr.vad._Segmenter`: порог 0.5, отрицательный
  порог `max(порог-0.15, 0.01)`, минимум речи 250 мс, тишина 100 мс,
  пауза-разделитель 98 мс, максимум 20 с с разрезом по лучшей паузе,
  отступы по 30 мс и обрезка по длине клипа. Граф ищется по
  `KEPLER_VAD_ONNX`/`KEPLER_VAD_MANIFEST`, в
  `~/.local/share/kepler/vad/` (`kepler.json`, `graph` по умолчанию
  `vad.onnx`) или в HF-кэше `istupakov/gigaam-vad-onnx`; ключи манифеста
  `audio_input`/`length_input`/`logits_output` по умолчанию
  `features`/`lengths`/`logits`, бэкенд — `KEPLER_VAD_GPU`. Для раннего
  завершения фразы есть инкрементальный `VadStream`
  (`vad_stream_open`/`vad_stream_push_pcm`/`vad_stream_step`/`vad_stream_endpoint`):
  скользящее окно от 400 мс (по умолчанию 1000 мс) с шагом `hop_ms` по
  сетке 40 мс, непрерывная история вероятностей и проверка хвоста
  `vad_endpoint_probs` — речь дольше `min_speech_ms`, затем не меньше
  `endpoint_ms` (по умолчанию 160 мс) вероятностей ниже отрицательного
  порога; возобновление речи сбрасывает endpoint. Проверка на WAV:
  `tools/vad_probe [--model DIR|FILE] [--json] [--probs] FILE.wav`, для
  потока — `--stream [--stream-window MS] [--stream-hop MS]
  [--endpoint MS]` (выводит время первого endpoint и вероятности по шагам);
  `--info` печатает контракт графа. На CPU 2.35-секундная фраза
  обрабатывается за ~0.19 с, 8.7-секундная — за ~0.72 с; спаны и средние
  вероятности совпадают с эталоном onnx-asr, а `vad_probe --stream` находит
  endpoint на 1.68 с (речь до ~1.51 с) за ~0.82 с при окне 400 мс
  (1.2 с при 640 мс, 1.7 с при 1000 мс).
- Нативный TTS: Silero v5.6 (по умолчанию) и VITS на том же ONNX-исполнителе.
  `silero_v5_6_ru` (`~/.local/share/kepler/tts/silero_v5_6_ru`, семь файлов из
  `kepler voice pull silero-v5-6-ru`) запускает четыре CPU-графа
  (duration, pitch, acoustic, vocoder) с нативным русским фронтендом
  ударений/ё/омографов и отдаёт 48 кГц; `KEPLER_TTS_SPEAKER` принимает имя
  или номер голоса 0…4 (по умолчанию `xenia` = 4). Манифест Silero:
  `kind: tts`, `family: silero`, `graph`, `dur_graph`, `pitch_graph`,
  `vocoder_graph`, `text_config`, `ngram_graph`, `ngrams`, `rate`, `speaker`.
  Fallback — мультиспикерный `ru_vits` (`model.onnx`, `vocab.json`,
  `config.json` в `~/.local/share/kepler/tts/ru_vits` или
  `KEPLER_TTS_ONNX/VOCAB/CONFIG`), затем `mms_rus` (114 МБ, один голос);
  их манифест может задавать `graph`, `text_input`, `mask_input`,
  `sid_input`, `audio_output`, `rate`, `text_profile`, `speaker`;
  `KEPLER_TTS_MANIFEST` перекрывает путь. `tools/tts_native [--play]
  [--out FILE] "текст"`, `KEPLER_TTS_GPU=1` (VITS; Silero всегда CPU),
  `KEPLER_TTS_SPEAKER=...`, `TTS_TIMING=1`. На CPU i3-3217U (2 ядра, AVX)
  фраза 3,46 с синтезируется за ~0,36–0,38 с (RTF ~0,11); `TTS_TIMING=1` печатает
  время duration/pitch/acoustic/vocoder. `tools/model_info DIR
  [--list|--scan DIR]` проверяет манифесты и файлы.
- Синтез: markdown/ссылки/код/таблицы озвучиваются словами, предложения
  синтезируются по очереди с паузой 125 мс, декодер режет длинный текст
  чанками по 128 кадров с перекрытием 16 (пик VRAM зависит от чанка, не от
  длины: 10.4 с — 478 МиБ; на CPU — 273 МБ). Короткие фразы склеиваются
  (`chat_speak_merge_short`), числа раскладываются в слова, «+» перед
  ударной гласной понимается VITS-моделью; Silero сам расставляет ударения,
  ё и интонацию по словарю и ngram-графу. Плеер — `pw-play`/`pacat`/`aplay`
  (`AUDIO_OUT_CMD` для тестов), `pw-play` получает `--raw`.
- Озвучка в чате: `speak on`, `Ctrl+T` (работает и при `speak off`),
  `/speak [on|off|auto|stop]`, `speak_auto on`, `speak_max N`,
  `--speak`, `--speak-auto`, `--speak-model`. В интерактивном чате с
  `speak_auto` видимый текст ответа режется на предложения по мере
  генерации и сразу встаёт в очередь TTS (`tools/chat_speak.c`), поэтому
  синтез и проигрывание идут параллельно генерации; код-блоки не читаются,
  а объявляются после закрытия. `speak_max N` ограничивает суммарную длину
  всего потокового ответа (надлишнее режется по границам предложений, первое
  предложение произносится всегда). Одиночный `-p` ждёт конца проигрывания;
  `--hands-free` ждёт опустошения очереди перед следующим прослушиванием
  (с `--barge-in` и словом вызова во время ожидания слушает микрофон и
  обрывает TTS по слову вызова).
- Зрение: `--image FILE`; `chat --mmproj DIR|FILE` или авто-поиск
  `mmproj*.gguf` рядом с моделью/в подкаталогах/в
  `~/.local/share/kepler/vision` по `kepler.json` (`kind: vision`,
  `family: qwen3vl|gemma4v`). Кандидат берётся только при совпадении ширины
  проектора с `embedding_length` и архитектуры (`qwen3vl_merger` ↔
  `qwen35`, `gemma4v` ↔ `gemma4`). Бэкенд Qwen3.5-VL: до 96 патч-токенов —
  CPU, дальше GPU (`KEPLER_VISION_GPU=1/0`). Большие изображения
  уменьшаются до 131 072 пикселей (~352×352; `KEPLER_VISION_MAX_PIXELS`,
  минимум 8192); внимание энкодера считается блоками запросов и на CPU, и
  на GPU, без квадратичного буфера на всю картинку.
- `place` (в `[runtime]`, `KEPLER_PLACE`, `--place`, `layout` в панели):
  - `auto` — `voice_gpu` при CUDA, иначе `llm_cpu`;
  - `voice_gpu` — LLM по конфигу, ASR CPU, TTS GPU;
  - `voice_cpu` — TTS CPU (RTF ~40), когда мало VRAM;
  - `llm_cpu` — всё на CPU;
  - `sequential` — ASR/TTS тоже GPU, пул решает, что влезет.
  Явный `KEPLER_ASR_GPU`/`KEPLER_TTS_GPU` имеет приоритет. Если профиль
  требует GPU и модель не влезает — явная ошибка, тихого отката нет.
  Контекст CUDA в процессе один.
- `serve` ведёт учёт резидентов: LLM закреплена, ASR/TTS/vision грузятся
  по первому запросу и вытесняются LRU при нехватке бюджета
  (`KEPLER_RAM_BUDGET_MB`/`KEPLER_VRAM_BUDGET_MB`, по умолчанию из
  `MemAvailable` и свободной VRAM). Стоимость VRAM пересчитывается по
  пику (`tts_cost_refresh`).

## Что уже работает / что в плане

Работает: выбор модели и несколько инстансов на портах; резидентный движок
`start` с загрузкой по API и выгрузкой по простою; `ps`/`stop`;
Ollama/OpenAI-совместимый сервер (`/api/generate`, `/api/chat`,
`/api/embed`, `/api/embeddings`, `/api/tags`, `/api/ps`, `/api/version`,
`/api/show`, `/v1/models`, `/v1/chat/completions`, `/v1/embeddings`,
`/v1/audio/transcriptions`, `/v1/audio/speech`, `/props`, `/tokenize`,
`/completion`, snapshot API движка), streaming, JSON-грамматика
и tools; пул резидентов, очередь, дисковый кэш и idle-prewarm; чат
`chat`/`agent`/`plan` с инструментами, MCP, голосом, журналом/`/resume`,
автосжатием, панелями и ярлыком; кванты Q4_0/Q4_K/Q5_K/Q6_K/Q8_0, KV
f16/q8/q6/q4, split-K, батчевый/плиточный prefill и CUDA-граф; оффлоад
`n_gpu_layers`, layer split `KLLM_DEVICES`/`KLLM_SPLIT`; нативные ONNX
TTS/ASR, preview-зрение Qwen3.5-VL/Gemma 4, эмбеддинги; `sessions`,
одноразовый JSON, `doctor`, `models`, `debug`, `pull`, постоянный
сервис `kepler chatd` (control socket, очередь ходов, журнал, голос).

Открыто: параллельный GDN scan для длинного prefill; MTP/спекулятивный
decode на этой карте не окупается; отдельный classify endpoint; генерации
изображений/музыки нет; `mp3/opus` на входе аудио не поддерживаются;
Qwen3.8-27B проверен юнит-тестами, но не на реальной 27B. План развития
ассистента (веб-поиск и цитаты, мини-офис и документы, долговременная
память, планировщик/триггеры и фоновый демон, чтение браузера и дерева
доступности ОС, терминал/калькулятор, песочница и аудит, автономные
задачи, голос, коннекторы) — в `docs/open-issues.md`.

## Плотный qwen3

`qwen3` — плотный трансформер без gated delta net: все слои full attention,
компактный `attn_q` `[H*D, E]` без output gate (`QW_GATE_NONE`),
`q_norm`/`k_norm`, пост-attention норма `ffn_norm.weight`, untied
`output.weight`. Поддержан экспериментально на GPU, CPU и гибридном
разрезе. Его KV по умолчанию — f16 (28 full-attention слоёв усиливают
по-строчную ошибку q8); `kv_k`/`kv_v = q8_0` или `KLLM_KV_K/V=1` остаются
явным выбором для экономии VRAM.
