# KeplerAI (kepler-llm)

**Русский** · [English](README.en.md)

**KeplerAI** — локальный AI-движок для старых NVIDIA GPU Kepler (`sm_30`,
включая GT 740M) и CPU. Поверх него — голосовой и агентный ассистент:
локальные LLM (GGUF: Qwen3.5, плотный Qwen3, Gemma 4), распознавание и синтез речи
(GigaAM-v4, Silero TTS), зрение (preview), документы, память, планировщик и
инструменты для рабочего стола Linux/Windows. Инференс идёт локально, без
облака; интернет нужен только веб-инструментам. CUDA toolkit, `nvcc`,
Vulkan и onnxruntime не нужны — только драйвер NVIDIA с `libcuda` (или CPU).

> **Статус: активная разработка (0.x).** Глубже всего проверены Kepler
> (`sm_30`) и несколько GGUF-квантов; API и конфиги ещё могут меняться.
> Для личных задач и экспериментов — вполне; для продакшена сначала
> прогоните свои модели и сценарии. Подробные замеры и проверки —
> в [docs/guide.ru.md](docs/guide.ru.md) и [docs/history.md](docs/history.md).

> **Нужны отчёты:** с других NVIDIA GPU и с запуска Windows-архива
> (preview). Присылайте результаты в
> [issues](https://github.com/semenchikpaha/kepler-llm/issues) или
> [чат MAX](https://max.ru/join/thrZ7gxAAC96pGKUqR_1bMNo417DUMh7VZRB-PrJiSY).

## Быстрый старт

### Linux x86-64

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
kepler pull qwen3.5-0.8b      # ~533 МБ; другие модели: kepler pull --list
kepler chat
```

Установщик берёт готовый архив из релиза или собирает из исходников.
`KEPLER_PREBUILT=0` форсирует сборку, `PREFIX=/usr/local` ставит системно.
Нужны только `curl`/`tar` для архива или компилятор C, `make` и `python3`
для сборки. Подробности, драйвер на новом ядре, обновление и диагностика —
в [INSTALL.md](INSTALL.md); пошагово для новичков —
в [docs/beginner.ru.md](docs/beginner.ru.md).

### Windows x64 (preview)

В релизах есть предварительный `kepler-llm-windows-x86_64.zip`: распакуйте
его, сохраняя `bin\`, `kernels\` и `data\`, и запустите из PowerShell:

```powershell
.\kepler-llm-windows-x86_64\bin\kepler.exe doctor
.\kepler-llm-windows-x86_64\bin\kepler.exe chat C:\models\model.gguf
```

Это preview без установщика и self-update: сборка проверяется в CI
(MinGW-w64 + Wine и нативный MSVC), но на реальных Windows-машинах ещё не
обкатана. **Пожалуйста, присылайте отчёты** (версия Windows, CPU/GPU и
драйвер, команда, полный вывод ошибки и `kepler.exe doctor`) в
[issues](https://github.com/semenchikpaha/kepler-llm/issues) или
[чат MAX](https://max.ru/join/thrZ7gxAAC96pGKUqR_1bMNo417DUMh7VZRB-PrJiSY).
Инструкция, ограничения и шаблон отчёта — в `README-WINDOWS.md` внутри
архива.

### Из исходников

```sh
git clone https://github.com/semenchikpaha/kepler-llm.git
cd kepler-llm
make -j"$(nproc)"
make install
```

## Что уже есть

- **Движок:** C/PTX-рантайм поверх `libcuda` с собственными PTX-ядрами и
  загрузчиком GGUF; Qwen3.5-0.8B/2B/4B, экспериментальный плотный Qwen3 (GPU/CPU/гибрид) и Gemma 4; GPU,
  CPU или гибридный разрез для моделей больше VRAM; кванты
  Q4_0/Q4_K/Q5_K/Q6_K/Q8_0, KV-кэш f16/Q8_0/Q6_0/Q4_0, батчевый prefill и
  CUDA-граф.
- **Ассистент:** `kepler chat` — полноэкранный TUI с режимами
  `chat`/`agent`/`plan`, вкладками, фоновыми задачами, MCP, историей и
  `/resume`; локальные инструменты для файлов, поиска, веба/браузера,
  документов, памяти, сессий, напоминаний и очереди задач.
- **Сервер:** `kepler serve` — OpenAI/Ollama-совместимый API (чат,
  эмбеддинги, аудио), пул реплик и контроль моделей; `kepler planner` /
  `daemon` — планировщик, очередь задач и дашборд.
- **Голос и зрение:** нативный TTS (Silero v5.6, запасной VITS), ASR
  (GigaAM-v4 CTC/RNN-T), VAD, hands-free с wake word и barge-in,
  preview-зрение Qwen3.5-VL и Gemma 4 — на своём ONNX-исполнителе, без
  onnxruntime и Python.
- **Рабочий стол:** Linux и Windows (Win32: окна, буфер обмена, ввод, звук,
  уведомления, яркость, скриншоты, статус плеера) под политикой доступа.
- **Платформа:** Linux x86-64 — основная; Windows-порт собирается и проходит
  тесты в CI; готовые Linux-архив и preview Windows-архив — в релизах.
- **Задел на будущее:** провайдерный шов `include/device_provider.h`
  позволяет позже добавить GPU-бэкенды AMD/Intel/Apple и другие ускорители
  без переделки ядра.

## Документация

- [INSTALL.md](INSTALL.md) — установка, обновление, диагностика.
- [docs/beginner.ru.md](docs/beginner.ru.md) — пошаговый старт для новичков:
  драйвер, модель, первый чат.
- [docs/guide.ru.md](docs/guide.ru.md) — подробное руководство: зачем проект
  и замеры, установка, модели и `kepler pull`, запуск, режимы чата, systemd,
  большие модели, все возможности, статус, переменные окружения, Python и
  C++.
- [docs/kepler-cli.md](docs/kepler-cli.md) — справочник CLI и HTTP API.
- [docs/architecture.md](docs/architecture.md),
  [docs/formats.md](docs/formats.md),
  [docs/model-manifest.md](docs/model-manifest.md),
  [docs/ptx-kepler.md](docs/ptx-kepler.md),
  [docs/libkepler.md](docs/libkepler.md) — архитектура, форматы, манифесты,
  PTX и библиотека.
- [docs/open-issues.md](docs/open-issues.md) — известные ограничения и
  планы; [docs/history.md](docs/history.md) — журнал изменений и замеры;
  [CONTRIBUTING.md](CONTRIBUTING.md) — как помочь.

## Помочь проекту

Проект открыт для любых полезных PR: новый бэкенд (AMD GPU, CPU, NPU, Mac),
модель или формат, исправление ошибки, оптимизация, улучшение чата, CLI,
API, инструментов, тестов или документации. Не нужно быть экспертом по
CUDA — присылайте то, что хочется сделать: мы разберём коммиты и прогоним
тесты, а если всё в порядке — вольём или поможем поправить и вольём.
Также очень нужны отчёты с других NVIDIA GPU и с реальных Windows-машин
(начните с `kepler doctor` и [issues](https://github.com/semenchikpaha/kepler-llm/issues)
или [чата MAX](https://max.ru/join/thrZ7gxAAC96pGKUqR_1bMNo417DUMh7VZRB-PrJiSY)).
Подробности, правила и чек-лист — в [CONTRIBUTING.md](CONTRIBUTING.md).

## Участники и лицензия

Список участников — в [CONTRIBUTORS.md](CONTRIBUTORS.md). Проект
распространяется по лицензии [MIT](LICENSE).
