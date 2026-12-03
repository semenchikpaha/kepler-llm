# kepler-llm

**Инференс LLM на NVIDIA Kepler (sm_30) — без CUDA toolkit, без nvcc, без Vulkan.**

Движок работает с `libcuda` напрямую и несёт собственные PTX-ядра, которые
драйвер JIT-компилирует при старте. Это небольшой читаемый C-движок для старых
GPU, которые современные стеки уже плохо поддерживают.

> English version: [README.md](README.md)

## Зачем

У старых Kepler-карт (GT 640/740M, K80, …) всё ещё есть полезная пропускная
способность памяти, но новые CUDA toolkit'ы выкинули `sm_30`, а многие движки
требуют Vulkan/Metal/CUDA 12. Этот проект оставляет такие карты рабочими:
чистый C, ручной PTX и загрузчик GGUF — с заделом под другие legacy-GPU.

Проверено на GT 740M (GK107, CC 3.0, драйвер 470), Qwen3.5-0.8B Q4_K_M:

| метрика | kepler-llm | llama.cpp Vulkan | llama.cpp CPU (4 потока) |
|---|---:|---:|---:|
| decode | **21.4 tok/s** (46.8 мс/ток) | 9.51 tok/s | 8.12 tok/s |

LM-голова (248320×1024) идёт на 22.1 ГБ/с — около 90% измеренного потолка
24.6 ГБ/с. Полный профиль: [docs/architecture.md](docs/architecture.md).

## Установка

Требуется: Linux x86-64, драйвер NVIDIA с `libcuda` (Kepler или новее),
`gcc`, `make`, `python3`. **CUDA toolkit не нужен.**

### Одной командой (сборка из исходников)

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/master/install.sh | sh
```

По умолчанию ставится в `~/.local`. Для системной установки:

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/master/install.sh | PREFIX=/usr/local sh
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

Подробности и диагностика: [INSTALL.md](INSTALL.md).

## Модель

Движок читает обычные GGUF с `general.architecture = qwen35`. Модели в
репозиторий не входят. Например, кванты Unsloth:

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
kepler chat -m models/Qwen3.5-0.8B-Q4_K_M.gguf

# один запрос, сырой промпт (без chat-шаблона)
chat -m models/Qwen3.5-0.8B-Q4_K_M.gguf --raw --greedy \
     -p "The capital of France is" -n 32

# HTTP-сервер, совместимый с Ollama/OpenAI
kepler serve -m models/Qwen3.5-0.8B-Q4_K_M.gguf --ctx 4096
```

Проверить хост и выбранный backend:

```sh
kepler doctor -m models/Qwen3.5-0.8B-Q4_K_M.gguf
kepler info   -m models/Qwen3.5-0.8B-Q4_K_M.gguf
```

## Возможности

- Гибридный forward Qwen3.5: full attention + gated delta-net (GDN).
- Кванты: Q4_0, Q4_K, Q5_K, Q6_K, Q8_0, F16/F32; типы GGUF перепаковываются
  в GPU-нативные раскладки при загрузке.
- Вся модель на GPU, только CPU или частичный оффлоад (`--n-gpu-layers N`).
- Батчевый prefill, CUDA-граф на токен, argmax LM head на устройстве.
- KV-кэш f16 / Q8_0 / Q4_0; снапшоты префикса для быстрых повторных запросов.
- Токенизатор, сэмплер, JSON-грамматика, эмбеддинги.
- HTTP: `/api/generate`, `/api/chat`, `/v1/chat/completions`, `/api/embed`,
  `/v1/embeddings` (стиль Ollama/OpenAI).
- Без CUDA toolkit и nvcc: PTX генерируется Python-скриптами и JIT-компилируется
  установленным драйвером.

## Статус

Сверено с llama.cpp на том же GGUF и промпте:

| модель | CPU cosine логитов | GPU cosine логитов | жадное продолжение |
|---|---:|---:|---|
| Qwen3.5-0.8B Q4_K_M | 0.99944 (int16: 0.99972) | 0.99970 | ` Paris.` |
| Qwen3.5-2B Q4_0 | 0.99867 | 0.99962 | ` Paris. The capital…` |

`test_matrix` 32/32, `test_fmt` — все тензоры OK. Подробности:
[docs/state.md](docs/state.md), [docs/open-issues.md](docs/open-issues.md).

## Переменные окружения

| переменная | смысл |
|---|---|
| `KLLM_CFG="Q6_K=2:4,Q4_K=4:4"` | launch-конфиг по формату (R:W) |
| `KLLM_CFG_SHAPE=off` | не применять таблицу по форме тензора |
| `KLLM_UNROLL=2` | глубина unroll по k при генерации PTX |
| `KLLM_QMOD=lu` | кэш-модификатор загрузки весов (`.lu`/`cg`/`cs`) |
| `KLLM_NOGRAPH=1` | выключить CUDA-граф |
| `KLLM_PROF=1` / `2` | время токена / послойный профиль |
| `KLLM_SM=30` | цель PTX (`35`/`50`/`61` для новых карт) |
| `KLLM_GPU_LAYERS=N` | сколько слоёв держать на GPU (`0` = только CPU) |
| `KLLM_PREFILL_B=N` | размер CPU-чанка prefill (1..4) |
| `KLLM_GBATCH=1/0` | форс GPU-батча prefill |
| `KLLM_CPU_ACCURATE=1` | точный int16-путь CPU GEMV |

## Документация

| файл | о чём |
|---|---|
| [docs/architecture.md](docs/architecture.md) | шаг декода, память, граф, профиль |
| [docs/formats.md](docs/formats.md) | форматы квантов, раскладки, бюджет байт |
| [docs/target-model.md](docs/target-model.md) | что движок берёт из GGUF |
| [docs/acceptance.md](docs/acceptance.md) | гейты корректности до замеров tok/s |
| [docs/ptx-kepler.md](docs/ptx-kepler.md) | ловушки sm_30 / PTX / драйвера 470 |
| [docs/open-issues.md](docs/open-issues.md) | известные дефекты и план |

## Участие

PR и issue приветствуются — особенно поддержка других старых GPU, новых
форматов квантования и обходов старых драйверов. Перед PR прочитайте
[CONTRIBUTING.md](CONTRIBUTING.md): корректность важнее цифр скорости.

## Лицензия

MIT — см. [LICENSE](LICENSE). Тот же дух, что у llama.cpp и Ollama:
используйте, встраивайте, форкайте, поставляйте — и присылайте улучшения назад.
