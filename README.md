# KeplerAI (kepler-llm)

**Русский** · [English](README.en.md)

**KeplerAI** — человекочитаемое имя проекта; репозиторий, бинарь `kepler`,
пакеты и пути установки остаются `kepler-llm` / `kepler`, чтобы не ломать
существующие установки и ссылки.

**Локальный AI-движок для старых NVIDIA GPU Kepler (sm_30, включая GT 740M)
и CPU — и собранный на его основе голосовой и агентный ассистент: локальные
LLM (GGUF, Qwen3.5, Gemma 4), распознавание и синтез речи (GigaAM-v4, TTS),
зрение (preview), инструменты для файлов, веба, документов и рабочего стола
Linux/Windows (Win32). Без CUDA toolkit, nvcc, Vulkan и onnxruntime.**

Основа проекта — движок: небольшой читаемый C/PTX-рантайм, который работает
с `libcuda` напрямую и несёт собственные PTX-ядра, JIT-компилируемые
драйвером при старте; на CPU он тоже работает, просто медленнее. Он
рассчитан на старые GPU, которые современные стеки уже плохо поддерживают.

Поверх движка собран локальный ассистент: `kepler serve` — единый владелец
моделей и OpenAI-совместимого API, `kepler chat` — полноэкранный TUI с
вкладками и фоновыми задачами, `kepler voice` и hands-free — голосовой ввод и
озвучка, `kepler daemon`/`kepler planner` — планировщик, очередь задач и
дашборд, а режимы `agent`/`plan` работают с инструментами под политикой
доступа. Инференс идёт локально, без облака; интернет нужен только
веб-инструментам.

> Этот README есть на русском (этот файл) и английском ([README.en.md](README.en.md)).
>
> **English version:** [README.en.md](README.en.md).
>
> **Впервые запускаете LLM?** Пошаговая инструкция для новичков, без опыта
> Linux и программирования: [docs/beginner.ru.md](docs/beginner.ru.md).

> **Статус: движок для старых GPU и локальный ассистент на его основе в
> активной разработке.** На нём уже можно запускать Qwen3.5-0.8B/2B/4B,
> поднимать OpenAI-совместимый сервер и работать в полноэкранном чате с
> вкладками и фоновыми задачами, в том числе на CPU без GPU; есть нативные
> TTS/ASR, голосовой режим hands-free, планировщик с демоном и
> preview-зрение Qwen3.5-VL. Проект молодой: глубже
> всего проверены Kepler (sm_30) и несколько GGUF-квантов, API и конфиги ещё
> могут меняться, а на нестандартных драйверах возможны шероховатости. Для
> личных задач и экспериментов — вполне; для продакшена сначала прогоните
> свои модели и сценарии.
>
> **Помочь проекту можно не только кодом:** нужны отчёты с других карт,
> тесты на Windows, новые модели, баг-репорты и просто вопросы. Чат
> сообщества в MAX: [присоединиться](https://max.ru/join/thrZ7gxAAC96pGKUqR_1bMNo417DUMh7VZRB-PrJiSY).

## Зачем

Запуск нейросети на старой видеокарте обычно упирается в то, что новые
CUDA toolkit'ы выкинули `sm_30`, а многие движки требуют Vulkan/Metal/CUDA 12.
У старых Kepler-карт (GT 640/740M, K80, …) всё ещё есть полезная пропускная
способность памяти, и этот проект оставляет их рабочими для локального
инференса LLM: чистый C, ручной PTX и загрузчик GGUF — с заделом под другие
legacy-GPU.

Всё началось со старого ноутбука и упрямого вопроса: почему GT 740M с 2 ГБ
должна быть бесполезна для локальных LLM? Современные стеки либо не видели
карту, либо еле ползли через Vulkan — поэтому runtime пришлось собирать заново
поверх `libcuda`, PTX и замеров. Движок сделан человеком вместе с ИИ-агентом:
каждое ядро сверялось с эталоном, а не с ощущением «вроде работает».

Движок умеет запускать модели **больше VRAM**. Если модель не влезает целиком,
он выбирает между максимальным суффиксом слоёв, который помещается, и
приоритетной раскладкой: attention/GDN всех слоёв остаются на GPU, FFN
кладутся в оставшуюся VRAM, а не поместившиеся FFN считает CPU. LM-голова
тоже остаётся на GPU, поэтому hidden state едет через PCIe несколько раз за
токен, а не на каждый слой.

Эталонная машина — ноутбук 2012 года: Intel Core i3-3217U (Ivy Bridge,
2 физ. ядра / 4 HT, SSE4.1 + AVX, **без AVX2/FMA**), 8 ГБ RAM и GeForce
GT 740M (GK107, 2 ГБ). На ней стоят Ubuntu 26.04.1 LTS, mainline-ядро
`7.2.6-070206-generic` и кастомная DKMS-сборка драйвера NVIDIA `470.256.02`
(штатный пакет 470 это ядро уже не знает), GCC 15.2. Сборка по умолчанию
рассчитана ровно на эту базу: SSE4.1 на хосте и автоопределение PTX под
локальную GPU. AVX2 и `sm_35` не требуются; Makefile сам запрашивает
compute capability у `libcuda`, а `KLLM_SM` по-прежнему переопределяет цель.

Проверено на этой машине с Qwen3.5-0.8B Q4_K_M и Qwen3.5-2B Q4_0 — после
свежей сборки с плиточными GEMM и оптимизациями prefill из PR #11 (спасибо
flamesugar). `llama.cpp` build `b12774` (Vulkan) запускался не «из коробки»,
а с оптимальными флагами: `-b 128 -ub 64 -fa off`, KV `f16`, `ngl 99`,
`mlock`, 2 потока. У kepler-llm — `KLLM_THREADS=2`, CUDA-граф и сжатый KV.

| модель | промпт | kepler prefill | llama.cpp prefill | kepler decode | llama.cpp decode |
|---|---:|---:|---:|---:|---:|
| 0.8B Q4_K_M | 128 | **166.4** | 65.1 | **21.5** | 9.4 |
| 0.8B Q4_K_M | 512 | **177.4** | 64.0 | **20.1** | 9.4 |
| 0.8B Q4_K_M | 1024 | **171.1** | 61.4 | **18.2** | 9.4 |
| 0.8B Q4_K_M | 2048 | **158.1** | 57.0 | **15.8** | 9.4 |
| 2B Q4_0 | 128 | **75.7** | 34.1 | **14.5** | 4.4 |
| 2B Q4_0 | 512 | **78.4** | 33.7 | **13.8** | 4.4 |
| 2B Q4_0 | 1024 | **77.3** | 33.0 | **12.9** | 4.4 |
| 2B Q4_0 | 2048 | **74.6** | 31.7 | **11.7** | 4.4 |

Единицы — токенов в секунду (tok/s); замер `tools/bench` (холодный prefill,
затем 32 жадных токена). Prefill у kepler-llm выше в 2,3–2,8 раза, decode —
в 2,0–3,3 раза, и на 2048 токенах разрыв не схлопывается. Причина
архитектурная: собственные PTX-ядра, плиточный GEMM по 64 токена, CUDA-граф
на токен, сжатый KV и отсутствие прослойки Vulkan.

Без флагов (дефолтный `ubatch 512`) Vulkan на этой Kepler-карте читает ~7
tok/s на 1k токенов, а генерация остаётся ~9.5 tok/s — поэтому честно
сравнивать именно с настроенным llama.cpp.

21.5 tok/s у 0.8B — это потолок forward-прохода на почти нулевом контексте
с включённым CUDA-графом (`tests/test_logits`, без сэмплера и накладных
расходов CLI). Реальный короткий чат на контексте 2048: `kepler chat` даёт
**94.0 tok/s prefill / 21.7 tok/s decode** на 0.8B и **41.5 / 14.5 tok/s**
на 2B (промпт ~68 токенов, жадная генерация). CPU-путь на 0.8B Q4_K_M
(4 потока) — около 28 tok/s на разборе и 10 tok/s в генерации.

Qwen3.5-2B Q4_0 целиком влезает в те же 2 ГБ и выдаёт 11.7–14.5 tok/s в
зависимости от длины контекста. LM-голова (248320×1024) идёт на 22.1 ГБ/с —
около 90% измеренного потолка 24.6 ГБ/с. Полный профиль:
[docs/architecture.md](docs/architecture.md).

В живых сценариях на 2B (ctx 2048, жадная генерация): переписать длинный
текст в 180 токенов — **17,8 с** у kepler против ~53 с ответа (~58 с вместе с
загрузкой модели) у llama.cpp; решить задачу в 512 токенов — **37,9 с**
против ~124 с; перевести абзац — **4,0 с** против ~10 с. Агентный мини-цикл
`search_text` → `read_file` → ответ модель проходит за **19,2 с** на 2B
(~1,4 ГБ RSS) и **11,3 с** на 0.8B (~0,87 ГБ). У llama.cpp встроенного
tool-loop в CLI нет — агентность там собирается снаружи.

CLI и API выдают одинаковый текст при том же промпте, seed и температуре
(сверено побайтово на жадных промптах). Если клиент закрывает streaming-ответ,
генерация останавливается и не блокирует следующий запрос.

## Частые вопросы

**Можно ли запустить нейросеть на старой видеокарте NVIDIA?** Да, если это
Kepler (`sm_30`): GT 640/650/660/740M, GTX 660/680, Tesla K40/K80 и т.п.
Движок работает через `libcuda` и собственный PTX, поэтому CUDA toolkit,
nvcc и Vulkan не нужны — достаточно драйвера 470 и ~2 ГБ VRAM. На GT 740M
Qwen3.5-2B Q4_0 помещается целиком.

**Подходит ли GT 740M или GT 700-серия для локального инференса LLM?**
Да, именно под такие старые ноутбуки и сделан проект: на i3-3217U + GT 740M
0.8B Q4_K_M выдаёт около 21 tok/s, 2B Q4_0 — 12–14 tok/s. Подробные замеры
— в таблице выше.

**Нужны ли CUDA 12, Vulkan или AVX2?** Нет. Сборка по умолчанию рассчитана
на SSE4.1 (Nehalem, 2008) и PTX под локальную карту; на Ivy Bridge без AVX2
всё работает. Если GPU нет — есть CPU-путь.

**Это замена llama.cpp?** Для старых Kepler-карт — рабочая и более быстрая
альтернатива; на современном железе llama.cpp остаётся более универсальным
выбором. Проверка совпадения логитов с llama.cpp — в разделе «Статус».

## Установка

Требуется Linux x86-64. Для GPU-пути нужен драйвер NVIDIA с `libcuda`
(Kepler или новее); без GPU работает CPU-путь, но медленнее.
**CUDA toolkit не нужен.** Установщик одной командой берёт готовый архив,
если он опубликован в релизе, — тогда нужны только `curl` и `tar`; иначе
собирает из исходников — тогда нужны ещё C-компилятор (`gcc`/`clang`),
`make` и `python3`.

Сборка хоста по умолчанию использует SSE4.1 (любой x86-64 с Nehalem, 2008).
`make baseline` целится в SSE2 и на CPU без SSE4.1 сам переключается на
скалярный путь; `make avx` — сборка под AVX (на эталонном Ivy Bridge
выигрыша нет). При установке из исходников код, не входящий в
runtime-dispatch, собирается с `-march=native`: бинарник всё равно
запускается на той же машине. `KEPLER_NATIVE=0` это отключает. Готовый
архив из релиза остаётся на базовой SSE4.1-сборке и компилятор не требует.
PTX по умолчанию целится в локальную карту:
Makefile спрашивает compute capability устройства `KLLM_DEVICE` (по
умолчанию 0) через `libcuda` и откатывается на `sm_30`. Для новой карты можно явно указать `make SM=61`
(или `KLLM_SM=61 make`).

### Драйвер на новом ядре

Официальный NVIDIA 470.256.02 не собирается на ядрах новее 6.8, а это
последняя ветка с поддержкой Kepler. Сначала нужен патченый драйвер:
готовый установщик с DKMS и патчами для 6.8 – 7.4 живёт отдельно —
[nvidia-470-modern-linux](https://github.com/semenchikpaha/nvidia-470-modern-linux).

Драйвер и движок ставятся двумя командами (между ними — перезагрузка):

```sh
# 1. драйвер: патчи, сборка, DKMS; спросит sudo
git clone --depth=1 https://github.com/semenchikpaha/nvidia-470-modern-linux.git \
  && cd nvidia-470-modern-linux && ./install.sh

# 2. после reboot — движок
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
```

На Debian/Ubuntu вместо шага 1 можно взять `nvidia-tesla-470-driver` из
Sid, на Fedora — `akmod-nvidia-470xx` из RPM Fusion. Secure Boot, X11 и
остальные подробности — в README установщика.

### Одной командой (готовый архив или сборка)

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
```

Скрипт ставит архив для Linux x86-64 из последнего релиза, если он там есть,
а иначе собирает из исходников. `KEPLER_PREBUILT=0` форсирует сборку,
`KEPLER_TARBALL=./archive.tar.gz` ставит из локального архива (без сети).

По умолчанию ставится в `~/.local`. Для системной установки:

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | PREFIX=/usr/local sh
```

### Вручную

```sh
git clone https://github.com/semenchikpaha/kepler-llm.git
cd kepler-llm
make -j"$(nproc)"          # сгенерировать PTX + собрать
make install               # PREFIX=~/.local по умолчанию
```

`make install` кладёт бинари и PTX-ядра в `$PREFIX/lib/kepler-llm/` и
симлинкует `kepler`, `chat`, `serve`, `engine`, `tokenize` в `$PREFIX/bin`.
Заодно в меню приложений появляется ярлык «Kepler Chat» (обычный
`kepler chat`) с иконкой `kepler`. Настройки открываются изнутри чата —
кнопкой `settings` в нижней строке или командой `/settings`.

Подробности и диагностика: [INSTALL.md](INSTALL.md).

## Модель

Текстовая LLM читает обычные GGUF с `general.architecture = qwen35`
(семейство Qwen3.5, GPU/CPU/гибрид) или `gemma4` (текстовый бэкбон Gemma 4:
проверен E2B, пока только CPU-путь и experimental; изображения через
`gemma4v` и звук через `gemma4a` `mmproj` подключены). Голосовые модели TTS/ASR — отдельные
ONNX-графы (при необходимости с манифестом `kepler.json`), зрение —
отдельный `mmproj*.gguf`. Модели в
репозиторий и релизный архив не входят. Текстовую модель быстрее всего
скачать так:

```sh
kepler pull qwen3.5-0.8b      # ~533 МБ, хороший дефолт для карты на 2 ГБ
kepler pull --list            # встроенный список
```

`kepler pull` качает с Hugging Face, докачивает после обрыва, проверяет
сигнатуру GGUF и кладёт файл в `[model].dir` (по умолчанию `~/models`).
Можно указать любой файл: `kepler pull hf:owner/repo/file.gguf` (или короче
`kepler pull owner/repo/file.gguf`), обычную ссылку на файл с Hugging Face
(`.../blob/main/...` или `.../resolve/main/...`) или прямую ссылку
`https://`. Встроенный список — `qwen3.5-0.8b`, `qwen3.5-2b` и
`qwen3.5-4b` (4B рассчитан на карту побольше или GPU+CPU offload). Вместе
с каждой встроенной Qwen3.5 скачивается парный vision-проектор
`mmproj-Qwen3.5-<size>-F16.gguf`, поэтому картинки работают сразу.

Что уже лежит в каталоге, показывают `kepler list` и `kepler models` (второй
читает заголовок GGUF и добавляет архитектуру, `ctx`, слои, эмбеддинг и
наличие совместимого `mmproj` для картинок; `--json` — для скриптов). `kepler list`
помечает выбранную модель (`selected`) и загруженную в движке (`loaded`).
Короткие команды движка: `kepler use [model]` выбирает модель по умолчанию
(пишет `model.file` в `kepler.conf` и обновляет запущенный движок, не
переключая уже загруженную модель), `kepler serve start [model]` поднимает
резидентный движок (модель можно предзагрузить), `kepler serve status`
показывает состояние, `kepler unload [model]` / `kepler serve stop <model>`
выгружают только модель (движок продолжает работать), `kepler serve stop`
останавливает движок целиком. На многокарточной машине `kepler serve start
--workers N --devices 0,1` держит N HTTP-реплик `serve` одной модели (каждая
пиннится к своей карте через `KLLM_DEVICE`), а запросы идут на наименее
занятую реплику. Старый `kepler start` — алиас
`kepler serve start`; контрольный API движка (`/api/kepler/status`,
`/api/kepler/load`, `/api/kepler/unload`, `/api/kepler/default`,
`/api/kepler/snapshot/save|load`) описан в `docs/kepler-cli.md`. `kepler debug paths|config|agents|tuning|formats|ops|providers|manifest|resolve`
печатает пути, действующий конфиг, режимы чата, профили/кэш, контракты
форматов и операций, провайдеры, диагностику `kepler.json` и выбранное
ядро — удобно приложить к bug report.

Голос и зрение настраиваются отдельно: TTS по умолчанию ищется в
`~/.local/share/kepler/tts/silero_v5_6_ru` (запасные — `ru_vits` и `mms_rus`),
ASR — GigaAM-v4
из кэша Hugging Face или `~/.local/share/kepler/asr`, vision — `mmproj*.gguf`
рядом с моделью (или в её подкаталогах) либо в
`~/.local/share/kepler/vision` по `kepler.json`; проектор обязан совпадать с
embedding текстовой модели и её архитектурой (`qwen3vl` или `gemma4v`).
Звук Gemma 4 (`gemma4a`) пока доступен только через библиотеку
(`audio_load`/`audio_encode` и `rt_feed_audio`): `mmproj*.gguf` с аудио-башней
берётся по `KEPLER_AUDIO_MMPROJ` или из `~/.local/share/kepler/audio` по
`kepler.json`; WAV обязан быть 16 кГц PCM16 (моно или стерео).
Голосовые пакеты ставит и проверяет `kepler voice`: `status [--json]`
показывает найденные ASR/TTS/VAD и готовность (без загрузки движков),
`list` — каталог пакетов и установленные каталоги, `check [asr|tts|vad]`
возвращает exit code 0/1, а `pull gigaam-v4-ctc|gigaam-v4-rnnt|gigaam-v4-rnnt-stream|gigaam-vad|silero-v5-6-ru|ru-vits|all
[--dry-run] [--force] [--mirror URL]` скачивает закреплённые ревизии с
Hugging Face (резюмируемо, через `.part` и `rename`, с проверкой размера,
SHA-256 для Silero/локального словаря/архивов и `kepler.json`) в
`~/.local/share/kepler/{asr,tts,vad}/`. Для ASR матрица
64-mel встроена в бинарник, поэтому Python/numpy и `asr_export.py` для
установки не нужны; файл `KEPLER_ASR_MEL`/`gigaam_v4_mel.f32` по-прежнему
имеет приоритет. Пакет `gigaam-v4-rnnt` ставит encoder как `model.onnx`
плюс `decoder`/`joint` и свой словарь; режим (`ctc`/`rnnt`) виден в
`status`/`check --json`, а выбрать установленный RNN-T можно каталогом
`KEPLER_ASR_ONNX=~/.local/share/kepler/asr/gigaam-v4-rnnt` (без него
автопоиск предпочитает `gigaam-v4-ctc`). Пакет `gigaam-v4-rnnt-stream`
(`Tdhdcd/gigaam-v4-rnnt-stream-int8-onnx@8bfa195d…`) ставит один
закреплённый по размеру и SHA-256 tar-архив (frontend/step/decoder/joint +
`pieces.txt`), безопасно распаковывает его в каталог пакета с проверкой
SHA-256 каждого члена и пишет манифест с `frontend`/`future_context_ms`;
`voice status|check --json` показывают `streaming`, `frontend` и
`context_ms`. Пакет `gigaam-vad` (`istupakov/gigaam-vad-onnx@17f30d12…`,
`vad.onnx` 8 МБ, `config.json`, `vad.yaml`) даёт нативный GigaAM-v4 VAD на
том же 64-mel фронтенде и ONNX-исполнителе; `voice check vad` проверяет
готовность, `KEPLER_VAD_ONNX`/`KEPLER_VAD_MANIFEST` переопределяют путь.
Потоковый `VadStream` (скользящее окно, непрерывные вероятности, ранний
endpoint) проверяется через `tools/vad_probe --stream`.
Пакет `silero-v5-6-ru` (`aiparkmsg/silero-tts-v5_6_ru@e292af96…`, CC
BY-NC-SA 4.0) — основной TTS: четыре CPU-графа (acoustic/duration/pitch/
vocoder), `ngram_core.onnx` и `silero_ru.json` с закреплёнными размером и
SHA-256 плюс локальный словарь `data/silero_ngrams.tsv` из установки;
`pull silero-v5-6-ru` (алиас `tts`) ставит 48 кГц, 5 голосов
(`aidar`, `baya`, `kseniya`, `eugene`, `xenia`) с именами/номерами через
`KEPLER_TTS_SPEAKER`, ударениями, ё и омографами. VITS (`ru-vits`,
`mms_rus`) остаётся запасным путём.
Проверить найденные пайплайны: `tools/model_info --scan
~/.local/share/kepler`; пошагово — [docs/kepler-cli.md](docs/kepler-cli.md)
и [docs/model-manifest.md](docs/model-manifest.md).

Тот же файл можно скачать через Hugging Face CLI:

```sh
pip install -U "huggingface_hub[cli]"

# шаблон include можно поменять на Q5_K_M / Q6_K / Q8_0
huggingface-cli download unsloth/Qwen3.5-0.8B-GGUF \
    --include "*Q4_K_M.gguf" --local-dir models
```

Для 0.8B Q4_K_M нужно примерно 0.7 ГБ VRAM под веса; есть и чисто CPU-режим
(`--n-gpu-layers 0`).

## Запуск

```sh
# интерактивный чат
kepler chat -m ~/models/Qwen3.5-0.8B-Q4_K_M.gguf

# один запрос, сырой промпт (без chat-шаблона)
chat -m ~/models/Qwen3.5-0.8B-Q4_K_M.gguf --raw --greedy \
     -p "The capital of France is" -n 32

# то же через обёртку: без REPL, только ответ (или -f json для скриптов)
kepler chat -m ~/models/Qwen3.5-0.8B-Q4_K_M.gguf -q -p "Привет!"

# HTTP-сервер, совместимый с Ollama/OpenAI (stream и tools)
serve -m ~/models/Qwen3.5-0.8B-Q4_K_M.gguf --ctx 4096
```

Проверить хост и выбранный backend:

```sh
kepler doctor ~/models/Qwen3.5-0.8B-Q4_K_M.gguf
kepler info   ~/models/Qwen3.5-0.8B-Q4_K_M.gguf
```

Контекст по умолчанию — **8192 токена**, KV-кэш `q8_0`, плиточный prefill
attention включён. На 2 ГБ это оставляет большой запас. Если хочется занять под контекст
всю свободную VRAM, есть `--ctx auto` (или `ctx = auto` в конфиге): движок
берёт максимальный контекст, который влезает после весов, state и резерва
(по умолчанию 5% VRAM в пределах 64..512 MB), и оставляет ещё 5% на
фрагментацию аллокатора:

```sh
kepler chat model.gguf --ctx auto
```

### Чат: режимы и настройки

`kepler chat` — полноэкранный TUI в терминале и one-shot CLI (`-p`, `-q`,
`--format json`). Три режима переключаются `--mode`, `/mode` или `Shift+Tab`:

- `chat` — обычный диалог без инструментов;
- `agent` — локальные инструменты: файлы и поиск (`read_file`, `write_file`,
  `find_files`, `search_text`, `run_command`), веб и браузер (`web_search`,
  `fetch_url`, `read_page`), память, сессии, напоминания и очередь, документы
  (`write_doc`, `write_report`), рабочий стол Linux и Windows (Win32: окна,
  буфер обмена, ввод, звук, уведомления, яркость, скриншоты, media status),
  зрение (`view_image`, `screenshot`);
- `plan` — только чтение: файлы, поиск, веб, память, сессии, напоминания и
  безопасные проверки без записи и команд.

Запись, команды и управление рабочим столом спрашивают подтверждение;
`--allow-tools` снимает вопросы для скриптов, `--auto` подтверждает только
`ask` (но не `deny`). Правила задаются `policy <tool> <pattern> allow|ask|deny`
в `chat.conf`, командой `/policy` или флагом `--policy`; побеждает последнее
правило. Без TTY `ask`-вызовы запрещены, пока их не разрешают `--allow-tools`,
`--auto` или правило `allow`. Пошаговый потолок — `--max-steps N`.

Агентный one-shot для скриптов:

```sh
kepler chat -m model.gguf --mode agent --allow-tools --max-steps 6 \
  -p "найди в заметках число и назови его"
# stdout — только финальный ответ или JSON; трейс инструментов идёт в stderr
```

Модель, контекст и сессии:

- `/model [путь]`, `/models`, `/ctx [N]` — смена модели и контекста на лету;
  при ошибке прежняя модель/ctx откатываются. `llama://host:port` подключает
  внешний llama.cpp, `kepler serve` — резидентный движок, `cloud://...` —
  модель через локальный OFM-шлюз.
- `/sessions`, `/resume` — сохранённые диалоги и KV-снимки; `/tab`, `/tabs` —
  вкладки; `/compact` — ручное сжатие контекста (автоматически при 75% окна).
- В TUI загрузка модели и генерация идут в фоне: можно ставить запросы в
  очередь, прерывать `Esc`/`Ctrl+C`/`/stop`, смотреть `/status`; журнал
  переживает перезапуск.
- Голос: `Ctrl+G` — потоковая диктовка в строку ввода, `--mic` — разовый
  ввод, `--hands-free` — цикл с wake-word и VAD; `Ctrl+T`/`/speak last`
  озвучивают ответ, `--speak-auto` озвучивает каждый ответ. Список
  распознавателей — `--asr-list`.

Настройки лежат в `~/.config/kepler/chat.conf` (`/set temp 0.6`,
`/settings`, `kepler chat --settings`), модель и язык — `/model`, `/lang`.
MCP-серверы для `agent` подключаются в `~/.config/kepler/mcp.conf`
(строка `имя команда` для stdio или `имя http://host:port/path`); состояние —
`/mcp`, список инструментов — `/mcp tools`. Раскладка LLM/ASR/TTS задаётся
строкой `place` или `--place`. Если голосовых пакетов нет, первый запуск
предложит их скачать. Чат проверяет обновления (`/update`), а `--no-stats`,
`--raw`, `--greedy` и `--quiet` управляют выводом и генерацией.

Полная инструкция по инструментам, политикам, сессиям, напоминаниям, очереди,
MCP и голосу: [docs/kepler-cli.md](docs/kepler-cli.md).

### systemd user service

Необязательный юнит
[`contrib/kepler-serve.service`](contrib/kepler-serve.service) запускает
резидентный движок `kepler serve` при входе (`kepler serve start
--foreground`, `Type=notify`) и перезапускает его после сбоя. Движок сам
сообщает systemd `READY=1` после открытия порта и `STOPPING=1` при
остановке. Модель по умолчанию выберите через `kepler use <model>` (или
раскомментируйте `ExecStartPost` в юните, чтобы загрузить её сразу после
старта). Скопируйте юнит в каталог пользовательских юнитов и при
необходимости поменяйте `--port`/`--ctx`/`--idle` в `ExecStart`:

```sh
mkdir -p ~/.config/systemd/user
cp contrib/kepler-serve.service ~/.config/systemd/user/
${EDITOR:-vi} ~/.config/systemd/user/kepler-serve.service
systemctl --user daemon-reload
systemctl --user enable --now kepler-serve
```

Движок постоянно слушает порт (по умолчанию `11435`, не конфликтует с
Ollama), модель загружается по запросу и выгружается после `--idle` секунд
простоя (`0` — держать всегда). Управление — командами `kepler serve
status`, `kepler serve start <model>`, `kepler unload`, `kepler use <model>`;
`systemctl --user stop kepler-serve` (или `kepler serve stop`) останавливает
движок целиком. Статус и логи: `systemctl --user status kepler-serve`,
`journalctl --user -u kepler-serve -f`. Старый юнит, запускавший
`serve -m ...` напрямую, замените этим: порт и загрузка модели теперь
управляются через `kepler serve`.

Чтобы сервис поднимался после перезагрузки, даже когда вы не вошли в систему,
один раз включите lingering:

```sh
loginctl enable-linger "$USER"
```

`serve` и движок по умолчанию слушают `127.0.0.1`. Чтобы открыть их в
локальной сети, задайте `host = 0.0.0.0` в `kepler.conf` или
`--host 0.0.0.0`; делайте это только в доверенной сети и ограничивайте порт
файрволом.

Для локальных напоминаний есть отдельный юнит
[`contrib/kepler-daemon.service`](contrib/kepler-daemon.service): он
запускает `kepler daemon` (`Type=notify`, `WatchdogSec=120`, перезапуск при
сбое) и доставляет созревшие напоминания и выполняет задачи `kepler queue`
в фоне, без открытого терминала. Установка такая же:

```sh
cp contrib/kepler-daemon.service ~/.config/systemd/user/
systemctl --user daemon-reload
systemctl --user enable --now kepler-daemon
```

Демон сообщает systemd `READY=1` после захвата `daemon.lock`, шлёт
`WATCHDOG=1` в том числе во время сна между тиками и `STOPPING=1` при
остановке; интервал опроса можно поменять в `ExecStart` (`--interval 10s`).
`notify-send` доставляет уведомления при наличии пользовательской шины
D-Bus. Статус и журнал: `systemctl --user status kepler-daemon`,
`journalctl --user -u kepler-daemon -f`.

Для постоянного голосового/чат-ассистента есть `kepler chatd`: сервис
держит одну модель, историю и JSONL-журнал, отвечает через AF_UNIX
control socket (`kepler chatd start|status|ask|voice|stop`, алиас
`kepler ask`), а при `--voice`/`hands_free` слушает микрофон с wake-word
и barge-in. Готовый юнит —
[`contrib/kepler-chatd.service`](contrib/kepler-chatd.service)
(`Type=notify`, `WatchdogSec=120`); установка и флаги — в
`docs/kepler-cli.md`, раздел «Постоянный голосовой сервис».

## Модели больше VRAM

Если модель влезает, весь forward идёт на GPU. Если нет — движок сам выбирает
между максимальным суффиксом слоёв и приоритетной раскладкой: attention/GDN
всех слоёв остаются на GPU, FFN кладутся в оставшуюся VRAM, а остальные FFN
считает CPU. Флаги не нужны:

```sh
kepler run model.gguf

# или зафиксировать разрез: последние N слоёв на GPU
kepler run model.gguf --n-gpu-layers 20
```

LM-голова остаётся на GPU, поэтому через PCIe за токен едет hidden state и
FFN, оставшиеся на хосте. На GT 740M с 2 ГБ модель f32 на 2.2 ГБ идёт с
20/24 слоями на GPU со скоростью 6.9 tok/s (Ollama на этой же машине —
5.5 tok/s).

## Возможности

- Гибридный forward Qwen3.5: full attention + gated delta-net (GDN).
- Gemma 4 text backbone (experimental, CPU): sliding/full attention с общим
  K/V, PLE, родной chat-template и DSL для tool-calls (`<|tool_call>`).
- Gemma 4 vision (experimental, CPU/GPU): башня `gemma4v` (patch 48, 3×3
  average pooling, проектор с GELU) через отдельный `mmproj`, маркеры
  `<|image>`/`<image|>`; энкодер сам выбирает CPU или GPU по размеру сетки
  патчей (карта — с 256 патч-токенов, `KEPLER_VISION_GPU=1/0` форсирует).
- Gemma 4 audio (experimental, CPU): Conformer-энкодер `gemma4a` со своим
  128-бинным log-mel фронтендом (16 кГц WAV), маркеры
  `<|audio>`/`<audio|>`; API `audio.h` и `rt_feed_audio` (маркеры
  `\x02AUD:путь\x02`), отдельного CLI-флага пока нет.
- Кванты: Q4_0, Q4_K, Q5_K, Q6_K, Q8_0 для матриц, F16/F32 для норм и
  мелких тензоров; типы GGUF перепаковываются в GPU-нативные раскладки при
  загрузке.
- Вся модель на GPU, только CPU или автоматический разрез GPU+CPU для моделей
  больше VRAM (`--n-gpu-layers N` фиксирует разрез).
- Батчевый prefill, CUDA-граф на токен, argmax LM head на устройстве.
- KV-кэш f16 / Q8_0 / Q6_0 / Q4_0 (V); K и V выбираются независимо.
  Q6_0 хранит 6 бит со скейлом на 32 значения: `q6/q6` даёт ~14% меньше
  байт KV, чем Q8_0 (с учётом per-32 скейлов), `q6 K + q8 V` или
  `q8 K + q6 V` — ~7%. Снапшоты
  префикса работают с любым набором форматов. Q6 — только GPU-путь и
  `hd=256`; смешанный режим с q6 K идёт через batched-prefill, без
  tiled-ядра.
- Токенизатор, сэмплер, JSON-грамматика, эмбеддинги.
- Свой ONNX-исполнитель для TTS/ASR/vision на CPU и GPU (без onnxruntime и
  Python): `kepler.json`-манифесты, автопоиск моделей, `tools/onnx_probe`,
  `tools/onnx_run`, `make conform` против ONNX Runtime.
- Речь: нативный TTS на том же ONNX-исполнителе, без onnxruntime и Python:
  Silero v5.6 (четыре CPU-графа, 48 кГц, 5 голосов, ударения/ё/омографы,
  RTF ~0.11 на CPU с AVX) и запасной VITS (`ru_vits`/MMS-TTS-RUS, RTF ~1.0 на
  GT 740M). Озвучка ответов в чате,
  `/v1/audio/speech` (wav/pcm, chunked), `tools/tts_native` (в дереве
  исходников). Новый голос добавляется манифестом `kepler.json` —
  [docs/model-manifest.md](docs/model-manifest.md).
- Распознавание: нативный GigaAM-v4 CTC и RNN-T (encoder+decoder+joint,
  жадный трансдьюсер) со своим 64-mel фронтендом; матрица мел-фильтров
  встроена в бинарник, сторонние Python/numpy не нужны; на этой карте
  фраза 4.5 с распознаётся примерно за 1 с (CPU ~5 с), без onnxruntime.
  Маленькие decoder/joint RNN-T всегда считаются на CPU и не занимают
  VRAM; `tools/asr_native --info` показывает выбранный режим и пути.
  Пакет `gigaam-v4-rnnt-stream` даёт настоящий потоковый RNN-T: stateful
  `frontend`/`step` с кэшами и постоянным состоянием decoder обрабатывают
  чанки по 4×context кадров мел (64 кадра = 640 мс контекста), `AsrStream`
  выдаёт накопительные партиалы после каждого чанка и финальный хвост с
  `feature_lengths`; на CPU установившийся шаг ~0.5 с на чанк 640 мс
  (первый чанк ~0.7 с из-за упаковки кэша весов), фраза 2.35 с целиком
  ~2.3–2.4 с.
  `Ctrl+G` в чате (потоковая диктовка), `--mic` / `--mic-file`,
  режим без рук `--hands-free` (`/hands-free`, слово вызова `--wake-word`,
  перебивание `--barge-in`),
  `/v1/audio/transcriptions` и `input_audio` в `/v1/chat/completions`,
  `tools/asr_native` (в дереве исходников). Нативный GigaAM-v4 VAD
  (`src/vad.c`, пакет `gigaam-vad`, `tools/vad_probe`) использует общий
  64-mel фронтенд (`src/gigaam_mel.c`), окно 10 с/шаг 40 мс и сегментатор
  с гистерезисом, разрезом по 20 с и отступами 30 мс; на CPU 2.35 с аудио
  ~0.19 с, спаны совпадают с onnx-asr. Потоковый `VadStream` считает
  вероятности скользящим окном 2000 мс с шагом 80 мс и после 900 мс
  энергетической тишины обрывает запись в `--mic`/`--hands-free`, если
  хвост 400 мс ниже отрицательного порога после речи (пауза после одного
  слова вызова ход не заканчивает); это раньше 1600-мс `dict_silence`, а
  для фразы со словом вызова фолбэк — 3000 мс. При старте с большим
  DC-смещением (HDA/PipeWire-щелчок) `audio_capture` гасит первые 260 мс,
  фильтрует вход ФВЧ 400 Гц и поднимает порог до подтверждения речи;
  проверка — `tools/vad_probe --stream` и `test_audio`.
- Зрение: Qwen3.5-VL и экспериментально Gemma 4 (изображения) через
  отдельный `mmproj*.gguf` (свои энкодеры, без llama.cpp; preview).
  `chat --image фото.png --mmproj mmproj.gguf -p "что здесь?"` (или
  `--image` с установленной vision-моделью). `chat` подбирает `mmproj`
  с той же шириной embedding и архитектурой (`qwen3vl`/`gemma4v`), что у
  текстовой модели, и при несовпадении предлагает подходящую модель.
  Qwen3.5-VL-энкодер сам выбирает CPU или GPU по размеру сетки патчей
  (карта — начиная с 96 патч-токенов; `KEPLER_VISION_GPU=1/0` форсирует
  выбор), эмбеддинги патчей подставляются вместо `<|image_pad|>` с
  mrope-позициями ряд/колонка; interleaved mrope (`rope_sections`) считается
  и на CPU, и на GPU, поэтому текстовая модель Qwen3.5 с картинками идёт по
  обычному выбранному бэкенду. Большие фото перед энкодером уменьшаются до
  131 072 пикселей (примерно 352×352; порог меняется
  `KEPLER_VISION_MAX_PIXELS`), а внимание энкодера идёт блоками запросов на
  GPU и на CPU без квадратичного буфера.
  Энкодер Gemma 4 тоже умеет считать на GPU
  (авто с 256 патч-токенов, та же переменная `KEPLER_VISION_GPU`), но
  текстовая модель Gemma 4 для картинок пока идёт по CPU-пути (`KLLM_CPU=1`
  выставляется только для Gemma 4 mmproj); эмбеддинги идут между
  `<|image>` и `<image|>` без pad-токена. В `agent`-режиме доступны
  `view_image`, `screenshot` (включая `target=active`) и нативные инструменты
  рабочего стола (`open`, `volume`, `player`, `brightness`, `notify`,
  `find_files`, `search_text`, `fetch_url`, `web_search`, `read_page`, `browser_action`, `memory_save`, `memory_recall`, `memory_extract`, `session_search`, `session_read`, `schedule_add`, `schedule_list`, `schedule_cancel`, `queue_list`, `queue_add`, `queue_cancel`, `write_doc`, `write_report`, `system_info`, `list_processes`, `kill_process`,
  `list_windows`, `window`, `active_window`, буфер обмена, ввод
  текста/клавиш/мыши) под контролем политики доступа.
- Интерактивный чат с режимами `chat`/`agent`/`plan`, локальными
  инструментами, MCP-серверами, автосжатием контекста, журналом и
  `/resume`, удалённым движком llama.cpp, отдельным файлом настроек, голосом,
  мышью и ярлыком в меню приложений.
- HTTP: `/api/generate`, `/api/chat`, `/v1/chat/completions` (stream,
  `tools`, изображения и `input_audio`), `/api/embed`, `/api/embeddings`,
  `/v1/embeddings`, `/v1/audio/transcriptions`, `/v1/audio/speech`
  (wav/pcm, chunked), `/v1/models`, `/api/tags`, `/api/ps`, `/api/version`
  (стиль Ollama/OpenAI), llama.cpp-совместимые `/props`, `/tokenize`,
  `/completion` и path-based `/api/kepler/snapshot/save|load` для
  KV-снимков сессий; движок `kepler serve` отдаёт `/props` сразу из
  состояния/конфига и маршрутизирует остальные запросы к активной модели,
  а `kepler chat` автоматически работает через запущенный движок.
- Без CUDA toolkit и nvcc: PTX генерируется Python-скриптами и
  JIT-компилируется установленным драйвером; ONNX-графы идут через тот же
  исполнитель на своих ядрах.

## Статус

**Рабочий движок для старых GPU и локальный ассистент на его основе в
активной разработке.** Это не релиз-кандидат, но и не демо: движок запускает
реальные модели на 12-летнем ноутбуке, а вокруг него уже работает голосовой и
агентный ассистент.

Что уже работает практически:

- Qwen3.5-0.8B/2B/4B в GGUF (Q4/Q5/Q6/Q8) — на GPU, CPU или гибридно, когда
  веса не влезают в VRAM; экспериментально Gemma 4 E2B (текст, чат,
  tool-calls и изображения через `mmproj`, в том числе GPU-энкодер зрения)
  с текстовым CPU-путём;
- `kepler serve` как единый владелец моделей и OpenAI/Ollama-совместимый
  endpoint для скриптов и приложений (control API, пул HTTP-реплик, KV-снимки);
- `kepler chat`: отзывчивый TUI с фоновой загрузкой, очередью, вкладками и
  фоновым session runtime, режимы chat/agent/plan, выбор модели, история,
  настройки, MCP-инструменты, автосжатие контекста, журнал/`/resume` и
  удалённый llama.cpp; сохранённые сессии, напоминания, очередь задач и
  планировщик доступны из CLI (`kepler sessions list|export|delete`,
  `kepler schedule ...`, `kepler planner ...`, `kepler queue ...`,
  `kepler daemon`, `--json`), а одноразовый запрос — в JSON
  (`kepler chat -p ... --format json --file ...`);
- нативные TTS/ASR (озвучка ответов, потоковая диктовка `Ctrl+G`,
  hands-free с wake word и opt-in barge-in), preview-зрение Qwen3.5-VL и
  Gemma 4 через `--image` и инструменты агента для файлов, веба, документов,
  памяти и рабочего стола Linux;
- Windows-порт собирается и проходит модельно-независимый набор в CI
  (MinGW-w64 + Wine и нативный MSVC): платформенный слой закрывает пути,
  процессы, сокеты, потоки, файлы и блокировки, а Win32-инструменты
  рабочего стола доступны ассистенту; готового архива/установщика Windows
  пока нет;
- проверки качества: `make test` сверяет логиты с llama.cpp, отдельные
  тесты покрывают кванты, offload, длинный контекст и HTTP; `make test-fast`
  гоняет модельно-независимый набор (80 проверок, включая Windows CI и
  портированные `test_debug_cli`, `test_memory_cli`, `test_planner_settings`).

Где пока сыровато:

- в глубину проверены одно семейство GPU (Kepler, sm_30) и узкий набор
  моделей — на других картах и драйверах возможны сюрпризы;
- API, формат `chat.conf` и набор флагов ещё могут меняться;
- голос и зрение — preview: проверены на Silero v5.6, `ru_vits`/MMS, GigaAM-v4 и
  Qwen3.5-VL и Gemma 4, но генерации изображений и музыки пока нет, а зрение
  обкатано меньше текста; у Gemma 4 текст и звук только на CPU (звук пока
  библиотечный), хотя башня зрения уже считает и на GPU; barge-in опционален,
  без эхоподавления и проверен не на всех колонках/микрофонах;
- промышленных гарантий нет: бэкапы, проверка ответов и собственные тесты
  остаются на пользователе.

Проект развивается, а не заморожен: CI собирает его, гоняет CPU-тесты и
`make memcheck`; за последнее время появились платформенный слой и
Windows-порт/MSVC, нативный ONNX-исполнитель, TTS/ASR и VAD,
preview-зрение, полноэкранный чат, движок с контролем моделей и пулом
реплик, вкладки и фоновый session runtime, голосовой hands-free-режим,
планировщик с демоном, очередью задач и веб-планировщиком, инструменты
агента, память и нативные документы. Текущий релиз — **v0.6.0**; журнал
изменений и воспроизводимые замеры — в [docs/history.md](docs/history.md).

Сверено с llama.cpp на том же GGUF и промпте:

| модель | CPU cosine логитов | GPU cosine логитов | жадное продолжение |
|---|---:|---:|---|
| Qwen3.5-0.8B Q4_K_M | 0.99944 (int16: 0.99972) | 0.99970 | ` Paris.` |
| Qwen3.5-2B Q4_0 | 0.99867 | 0.99962 | ` Paris. The capital…` |

`test_matrix` 40/40, `test_fmt` — все тензоры OK. Подробности:
[docs/history.md](docs/history.md), [docs/open-issues.md](docs/open-issues.md).

## Совместимость с железом

Эталон — GT 740M (GK107, `sm_30`, драйвер 470). Движок не привязан к этому
чипу: сборка сама определяет compute capability локальной карты через
`libcuda` и целится в неё, без изменения C-кода; `KLLM_SM` переопределяет
автоопределение. `35` — Tesla K80, `50` — GTX 750 Ti, `52` — GTX 960,
`61` — GTX 1060 / 1080 Ti / P102-100 / P106, `75`/`86` — более новые карты
(с более новым драйвером). На реальном железе здесь регулярно проверяется
только `sm_30`; отчёты с других карт очень приветствуются.

Основная платформа — Linux x86-64. Windows-порт собирается и проходит
тесты в CI (MinGW-w64 + Wine и нативный MSVC): пять исполняемых файлов,
fast-набор (80 проверок) и smoke-сценарии с синтетической CPU-моделью;
платформенный слой `kl_platform` закрывает пути, процессы, сокеты, потоки,
файлы и блокировки, а Win32-инструменты рабочего стола реализованы через
буфер обмена, `SendInput`, Core Audio, Shell_NotifyIcon, WMI и GDI.
Готового Windows-архива и инструкции по установке пока нет. GPU AMD, Intel
и Apple не поддерживаются — движок работает через `libcuda` и PTX NVIDIA.

На машине с несколькими GPU `kepler doctor` перечисляет все CUDA-устройства
и отмечает выбранное через `KLLM_DEVICE`. Один процесс по умолчанию ведёт
одну карту (`--device N` или `KLLM_DEVICE=N`). Чтобы занять несколько карт
репликами одной модели, `kepler serve start --workers N --devices 0,1` сам
поднимает N бэкендов `serve` (round-robin пин по `KLLM_DEVICE`) и маршрутизирует
каждый запрос на наименее занятый воркер; `kepler serve status` показывает
`workers`/`worker_pids`/`worker_ports`, а `serve stop` мягко гасит все реплики.
Для одной модели на нескольких картах есть **layer split / pipeline**:
`KLLM_DEVICES=0,1` делит слои между перечисленными устройствами (по одному
CUDA-контексту на слот), `KLLM_SPLIT=8,16` задаёт границы слоёв явно, а без
`KLLM_SPLIT` план раскладывается пропорционально свободной VRAM карт
(подходит для смешанного набора). Тензорного параллелизма (TP) нет — на
Pascal/P102 без NVLink он не планируется. Повтор индекса (`KLLM_DEVICES=0,0`)
создаёт виртуальные слоты на одной карте для проверки split-режима.

## Помочь проекту

Проект открыт для помощи — не только в GPU-ядрах. Вот что сейчас нужнее
всего; если чего-то нет в списке, но вы видите пробел, напишите об этом в
issue или в чат.

| направление | что есть сейчас | что нужно |
|---|---|---|
| Другие NVIDIA GPU | цель `sm_XX` выбирается через `libcuda`; в глубину проверен только Kepler `sm_30` | прогнать `kepler doctor`, `make test-fast` и модель на Maxwell/Pascal/Turing/Ampere, прислать карту, драйвер, ОС и результат |
| Windows | порт собирается и проходит 80 проверок в CI (MinGW/Wine, MSVC), Win32-инструменты рабочего стола | отчёты о запуске на Windows, архив и инструкция, остальные POSIX-обвязки тестов |
| Другие модели | Qwen3.5 и экспериментальный Gemma 4 | новые семейства (Onyx, Llama, Mistral, плотный Qwen3 и др.), манифесты `kepler.json`, тесты логитов |
| Чат, агент, API | TUI, режимы chat/agent/plan, MCP, OpenAI/Ollama API | баг-репорты, тесты, инструменты, улучшение TUI и документации |
| Голос и зрение | TTS/ASR, hands-free, preview-зрение Qwen3.5-VL и Gemma 4 | проверка на разном железе, новые ONNX-модели и операции |
| Без кода | — | отчёты о запуске, замеры, исправления в README/docs, переводы, вопросы и примеры |

Чего пока нет: готовой Windows-сборки, поддержки GPU AMD/Intel/Apple и
обещания, что любая модель заработает «из коробки». Если хочется начать с
маленького — пришлите отчёт `kepler doctor` со своей карты или поправьте
неточность в документации.

**Связь и сообщество:** [чат kepler-llm в мессенджере MAX](https://max.ru/join/thrZ7gxAAC96pGKUqR_1bMNo417DUMh7VZRB-PrJiSY) — вопросы,
отчёты о железе, обсуждение планов и первая помощь с PR. Задачи и
баг-репорты — в [issues](https://github.com/semenchikpaha/kepler-llm/issues),
правила и чек-лист — в [CONTRIBUTING.md](CONTRIBUTING.md).

## Переменные окружения

| переменная | смысл |
|---|---|
| `KLLM_CFG="Q6_K=2:4,Q4_K=4:4"` | launch-конфиг по формату (R:W) |
| `KLLM_CFG_SHAPE=off` | не применять таблицу по форме тензора |
| `KLLM_LAUNCH_PLAN=on\|off` | применить Kepler-таблицу (sm_30) на другой карте / отключить встроенную таблицу |
| `KLLM_AUTOTUNE=off` | не загружать кэш автоподбора launch-конфига |
| `KLLM_AUTOTUNE_FILE=FILE` | явный файл кэша autotune вместо `~/.cache/kepler/autotune-<gpu>-<driver>-<sm>.json` |
| `KLLM_UNROLL=2` | глубина unroll по k при генерации PTX |
| `KLLM_QMOD=lu` | кэш-модификатор загрузки весов (`.lu`/`cg`/`cs`) |
| `KLLM_NOGRAPH=1` | выключить CUDA-граф |
| `KLLM_PROF=1` / `2` | время токена / послойный профиль |
| `KLLM_SM=30` | переопределить автоопределённую цель PTX (`35`/`50`/`52`/`61`/`75`/`86`) |
| `KLLM_DEVICE=N` | индекс CUDA-устройства (по умолчанию 0) |
| `KLLM_DEVICES=0,1` | layer split по списку устройств: по слоту (своему CUDA-контексту) на устройство; повтор индекса (`0,0`) — виртуальные слоты для теста; границы слоёв авто по VRAM |
| `KLLM_SPLIT=8,16` | явные границы слоёв для `KLLM_DEVICES` (n-1 разрез для n слотов, например `12` для `0,0`) |
| `KLLM_NOPIPE=1` | выключить конвейерный prefill layer-split (оставить последовательную передачу между стадиями) |
| `KLLM_SPEC=ngram` | жадный speculative-декод с n-граммными черновиками (`1` — то же самое): `rt_greedy`/`rt_feed` проверяют черновик одним батчем (опционально `KLLM_SPEC_CTX=N`, по умолчанию 4; `KLLM_SPEC_K=N`, по умолчанию 8; токены бит-в-бит как без speculation) |
| `KLLM_SM_PACK=N` | форсировать `kernels/sm_<N>` вместо SM карты |
| `KLLM_KERNELS=DIR` | явный каталог ядер (отключает выбор SM-пакета) |
| `KLLM_CPU=1` | только CPU (с учётом планировщика; главнее остальных планов) |
| `KLLM_GPU_LAYERS=N` | сколько слоёв держать на GPU (`0` = только CPU) |
| `KLLM_STREAM=N` | host-RAM streaming: N слоёв резидентно в VRAM, остальные грузятся по слою из существующих host-копий весов в два VRAM-слота (все слои считает GPU); главнее `KLLM_GPU_LAYERS` |
| `KLLM_NO_STREAM=1` | выключить авто-выбор streaming, когда модель не влезает в VRAM (остаётся CPU/GPU-сплит); явный `KLLM_STREAM=N` не отменяет |
| `KLLM_HOST_RESERVE_MB=N` | сколько RAM оставлять системе в планировщике streaming (по умолчанию 128) |
| `KLLM_HOST_BUDGET_MB=N` | подменить чтение `MemAvailable` для планировщика streaming |
| `KLLM_PREFILL_B=N` | размер CPU-чанка prefill (1..16) |
| `KLLM_GBATCH_B=N` | ширина GPU-батча prefill, по умолчанию 64 (1..64) |
| `KLLM_GBATCH=1/0` | форс GPU-батча prefill |
| `KLLM_CPU_ACCURATE=1` | точный int16-путь CPU GEMV |
| `KLLM_CPU_NO_SIMD=1` | скалярный путь CPU dot (без SSE4.1/SSSE3) |
| `KLLM_THP=1` | `MADV_HUGEPAGE` на mmap весов (на i3-3217U эффекта не дал) |
| `KLLM_HEADER_TIMEOUT=N` | сколько всего секунд даётся на чтение HTTP-заголовков (30) |
| `KLLM_BODY_TIMEOUT=N` | сколько всего секунд даётся на чтение тела HTTP (120) |
| `KLLM_QUEUE_MAX=N` | размер очереди запросов `serve` (8, максимум 32; лишние сразу получают 503) |
| `KLLM_QUEUE_TIMEOUT=N` | сколько секунд запрос может ждать в очереди `serve` (60; 0 — без таймаута) |
| `KLLM_PREWARM=asr,tts,vision` | `serve` прогревает перечисленные опциональные движки после простоя (по умолчанию выкл.; `all` — все три) |
| `KLLM_PREWARM_IDLE_MS=N` | сколько миллисекунд тишины ждать перед фоновым прогревом (по умолчанию 5000) |
| `KLLM_HEAD_Q4=1` | Q4_0-копия tied LM-головы (opt-in, −137 МБ VRAM) |
| `KLLM_DIET_Q4=ffn_down,...` | Q4_0 для перечисленных тензоров только на GPU (по умолчанию выкл.) |
| `KLLM_CHAT_PREFIX=0` | выключить общий кэш system+tools между чат-сессиями |
| `KLLM_CHAT_PREFIX_DIR=DIR` | каталог кэша префикса (по умолчанию `~/.cache/kepler/prefix`) |
| `KLLM_CHAT_SNAP=0` | не писать KV-снимок рядом с журналом (`/resume`) |
| `KLLM_CHAT_SNAP_EVERY=N` | ходов между снимками (по умолчанию 4) |
| `KLLM_CHAT_ENGINE=0` | не подключать `chat` к запущенному движку `kepler serve`, работать in-process |
| `KLLM_MODEL=PATH` | модель по умолчанию для `chat`/`serve` |
| `KEPLER_CONFIG=FILE` | альтернативный путь к `kepler.conf` |
| `KEPLER_PLACE=auto\|voice_gpu\|voice_cpu\|llm_cpu\|sequential` | раскладка LLM/ASR/TTS |
| `KEPLER_RAM_BUDGET_MB=N`, `KEPLER_VRAM_BUDGET_MB=N` | бюджеты пула резидентов `serve` |
| `KEPLER_ENGINE_WORKERS=N`, `KEPLER_ENGINE_DEVICES=0,1` | число реплик-воркеров движка (1..8) и список карт для round-robin пина (по умолчанию один воркер без пина; `--devices` без `--workers` задаёт число воркеров по числу карт) |
| `KLLM_CHAT_CONFIG=FILE`, `KLLM_CHAT_LOG_DIR=DIR` | путь `chat.conf` и каталог журналов сессий |
| `KEPLER_TABS_DIR=DIR` | где лежит `tabs.state` (по умолчанию рядом с журналами сессий) |
| `KEPLER_CHAT_BIN=PATH` | исполняемый файл `chat` для фоновых задач очереди и session worker (по умолчанию соседний `chat`) |
| `KLLM_UPDATE_CHECK=0` | не проверять новые релизы GitHub при старте чата |
| `KEPLER_UPDATE_URL=URL` | альтернативный адрес ленты релизов для проверки обновлений |
| `KLLM_MCP_CONFIG=FILE` | путь к `mcp.conf` |
| `KLLM_ENGINE_PORTS=8080,18081` | порты поиска удалённых серверов llama.cpp |
| `KEPLER_CLOUD_URL=URL` | базовый URL OpenAI-совместимого облачного шлюза (по умолчанию OFM `http://127.0.0.1:18900/v1`) |
| `KEPLER_CLOUD_KEY=KEY` | ключ облачного шлюза (по умолчанию `forwardKey` из OFM) |
| `KEPLER_PDF_FONT=FILE` | путь к TrueType-шрифту для `write_doc`/`write_report` в PDF (по умолчанию ищется DejaVu Sans и др.) |
| `KEPLER_PDFTOPPM=FILE` | путь к `pdftoppm` для рендера сканов PDF в `read_file` (по умолчанию из PATH) |
| `KEPLER_PDF_RENDER=0` | отключить рендер сканов PDF в `read_file` |
| `KEPLER_OCR_HELPER=FILE` | путь к OCR-помощнику (`tesseract`) для сканов PDF в `read_file` (по умолчанию из PATH) |
| `KEPLER_OCR_LANG=LANG` | язык OCR сканов, например `rus+eng` (по умолчанию язык tesseract) |
| `KEPLER_PDF_OCR=0` | отключить OCR сканов PDF в `read_file` (страницы остаются изображениями для зрения) |
| `KEPLER_CDP_URL=URL` | loopback-эндпоинт CDP для `read_page` (по умолчанию `http://127.0.0.1:9222`) |
| `KEPLER_WEB_SEARCH_URL=URL` | шаблон поиска для `web_search` с `{query}` (по умолчанию DuckDuckGo Lite HTML; можно SearXNG JSON с `format=json`) |
| `KEPLER_WEB_CACHE=0` | отключить дисковый кэш страниц `$XDG_CACHE_HOME/kepler/web` и офлайн-режим `fetch_url`/`web_search` |
| `KEPLER_MEMORY_DIR=DIR` | каталог встроенной памяти (по умолчанию `$XDG_DATA_HOME/kepler/memory` или `~/.local/share/kepler/memory`) |
| `KEPLER_MEMORY_EMBED=0` | отключить гибридный семантический поиск памяти (по умолчанию `auto`) |
| `KEPLER_EMBED_URL=URL` | полный URL OpenAI-совместимого `/v1/embeddings` (иначе локальный движок из `KEPLER_ENGINE_PORT`/`engine.json`) |
| `KEPLER_EMBED_MODEL=NAME`, `KEPLER_EMBED_API_KEY=KEY` | модель эмбеддингов и bearer-токен (не попадает в argv) |
| `KEPLER_EMBED_PREFIXES=auto\|1\|0`, `KEPLER_EMBED_MIN_SIM=0.75` | префиксы `query: `/`passage: ` (авто для e5) и порог косинуса семантических попаданий |
| `KEPLER_TTS_ONNX=PATH`, `KEPLER_TTS_GPU=1/0` | путь к TTS-модели и её бэкенд |
| `KEPLER_SCHEDULE_SPEAK=1` | озвучивать сработавшие напоминания в `schedule run`/`daemon` |
| `KEPLER_ASR_ONNX=PATH`, `KEPLER_ASR_NATIVE=0` | путь к ASR-модели; мостовой `kepler-asr` |
| `KEPLER_ASR_GPU=1/0`, `KEPLER_VISION_GPU=1/0` | бэкенд ASR и vision (CPU/GPU) |
| `KEPLER_VISION_MMPROJ=PATH` | vision-проектор по умолчанию |
| `KEPLER_VISION_MAX_PIXELS=N` | предел пикселей фото перед энкодером Qwen3.5-VL (по умолчанию 131072) |
| `AUDIO_OUT_CMD=CMD` | команда проигрывания PCM (для тестов/своего плеера) |

Полный список переменных, ключей `kepler.conf`/`chat.conf` и путей к
моделям — в [docs/kepler-cli.md](docs/kepler-cli.md).

## Python

`python/kepler` — обёртка на ctypes над той же `libkepler.so` (без
extension-модуля и отдельной сборки):

```python
import sys; sys.path.insert(0, "python")
from kepler import Model, device_info

print(device_info())                # карта 0: имя, SM, VRAM
with Model("model.gguf", n_ctx=4096) as m:
    with m.session(n_ctx=2048) as s:
        print(s.generate("The capital of France is", max_tokens=16))
```

`KEPLER_LIB` указывает на установленную `libkepler.so`; в дереве сборки
она находится сама. После `make install` добавьте
`$(PREFIX)/lib/kepler-llm/python` в `PYTHONPATH` (и
`$(PREFIX)/lib/kepler-llm/lib` в `LD_LIBRARY_PATH`, если префикс не
системный). `make python-test` гоняет CPU-only проверки.

## C++

`include/kepler.hpp` — header-only обёртка C++17 над тем же C API. Хэндлы
move-only, ошибки бросаются как `kepler::Error` с кодом `kl_status`:

```cpp
#include <kepler.hpp>

kepler::Model model("model.gguf");
kepler::Session s(model);
auto ids = s.encode("The capital of France is");
std::string out = s.generate(ids, kepler::sample_params(0.0f), 16);

s.set_timeout(5000);        // 0 — без дедлайна
s.cancel();                 // из другого потока/callback
std::string be = s.backend(); // "cpu" | "cuda" | "hybrid"
kl_caps caps = kepler::device_caps(0);
```

`make test` запускает `tests/test_kepler_cpp` (без GPU и модели), а
`make install` кладёт заголовок рядом с `kepler.h`. `make memcheck` гоняет
быстрые CPU-тесты под valgrind (в CI; локально нужен установленный valgrind).

## Документация

| файл | о чём |
|---|---|
| [docs/kepler-cli.md](docs/kepler-cli.md) | CLI, конфиг, голос, зрение, API |
| [docs/beginner.ru.md](docs/beginner.ru.md) | пошаговая инструкция для новичков |
| [docs/libkepler.md](docs/libkepler.md) | C/C++/Python API библиотеки |
| [docs/architecture.md](docs/architecture.md) | шаг декода, память, граф, профиль |
| [docs/model-manifest.md](docs/model-manifest.md) | `kepler.json`: пайплайн и рёбра как данные |
| [docs/formats.md](docs/formats.md) | форматы квантов, раскладки, бюджет байт |
| [docs/target-model.md](docs/target-model.md) | что движок берёт из GGUF |
| [docs/acceptance.md](docs/acceptance.md) | гейты корректности до замеров tok/s |
| [docs/ptx-kepler.md](docs/ptx-kepler.md) | ловушки sm_30 / PTX / драйвера 470 |
| [docs/open-issues.md](docs/open-issues.md) | известные дефекты и план |

## Участники

Исправления, тесты, замеры и отчёты о железе приходят от сообщества; список —
в [CONTRIBUTORS.md](CONTRIBUTORS.md).

## Участие

PR и issue приветствуются. Нужны не только ядра и кванты, но и поддержка
других старых GPU, платформенный слой/Windows, модели и мультимодальность,
чат и CLI, агентные инструменты, HTTP, тесты, документация и отчёты о железе.
С чего начать — в разделе [«Помочь проекту»](#помочь-проекту), а также в
[docs/open-issues.md](docs/open-issues.md) и
[docs/extending.md](docs/extending.md). Обсудить задачу или спросить совета
можно в [чате сообщества в MAX](https://max.ru/join/thrZ7gxAAC96pGKUqR_1bMNo417DUMh7VZRB-PrJiSY). Перед PR прочитайте
[CONTRIBUTING.md](CONTRIBUTING.md): там описано, как собрать проект, что
проверить, как оформить коммит и что каждый PR проходит ревью до merge.
Корректность важнее цифр скорости.

## Лицензия

MIT — см. [LICENSE](LICENSE). Тот же дух, что у llama.cpp:
используйте, встраивайте, форкайте, поставляйте — и присылайте улучшения назад.
