# kepler-llm

[English](README.md) · **Русский**

**Инференс LLM на NVIDIA Kepler (sm_30) — без CUDA toolkit, без nvcc, без Vulkan.**

Движок работает с `libcuda` напрямую и несёт собственные PTX-ядра, которые
драйвер JIT-компилирует при старте. Это небольшой читаемый C-движок для старых
GPU, которые современные стеки уже плохо поддерживают.

> Документация есть на двух языках: **русский** (этот файл) и **английский**
> ([README.md](README.md)).
>
> **English documentation:** [README.md](README.md) — this is the Russian
> README; the English version is one click away.
>
> **Впервые запускаете LLM?** Пошаговая инструкция для новичков, без опыта
> Linux и программирования: [docs/beginner.ru.md](docs/beginner.ru.md).

> **Статус: эксперимент.** Это рабочий движок, а не готовый продукт. Forward
> pass сверен с llama.cpp, тесты на эталонной машине зелёные, но API и
> поддержка моделей могут меняться, а в глубину проверено только одно
> семейство GPU. Относитесь к проекту как к серьёзному эксперименту: делайте
> бэкапы и проверяйте важные ответы.

## Зачем

У старых Kepler-карт (GT 640/740M, K80, …) всё ещё есть полезная пропускная
способность памяти, но новые CUDA toolkit'ы выкинули `sm_30`, а многие движки
требуют Vulkan/Metal/CUDA 12. Этот проект оставляет такие карты рабочими:
чистый C, ручной PTX и загрузчик GGUF — с заделом под другие legacy-GPU.

Всё началось со старого ноутбука и упрямого вопроса: почему GT 740M с 2 ГБ
должна быть бесполезна для локальных LLM? Современные стеки либо не видели
карту, либо еле ползли через Vulkan — поэтому runtime пришлось собирать заново
поверх `libcuda`, PTX и замеров. Движок сделан человеком вместе с ИИ-агентом:
каждое ядро сверялось с эталоном, а не с ощущением «вроде работает».

Движок умеет запускать модели **больше VRAM**. Если модель не влезает целиком,
на GPU остаётся максимальный суффикс слоёв, который помещается, а префикс
считается на CPU. LM-голова тоже остаётся на GPU, поэтому hidden state едет
через PCIe один раз за токен.

Эталонная машина — ноутбук 2012 года: Intel Core i3-3217U (Ivy Bridge,
2 физ. ядра / 4 HT, SSE4.1 + AVX, **без AVX2/FMA**), 8 ГБ RAM и GeForce
GT 740M (GK107, 2 ГБ). На ней стоят Ubuntu 26.04.1 LTS, mainline-ядро
`7.2.6-070206-generic` и кастомная DKMS-сборка драйвера NVIDIA `470.256.02`
(штатный пакет 470 это ядро уже не знает), GCC 15.2. Сборка по умолчанию
рассчитана ровно на эту базу: SSE4.1+AVX на хосте и PTX `sm_30` на GPU.
AVX2 и `sm_35` не требуются; для новых карт цель меняется через `KLLM_SM`.

Проверено на этой машине с Qwen3.5-0.8B Q4_K_M:

| метрика | kepler-llm | llama.cpp Vulkan | llama.cpp CPU (4 потока) |
|---|---:|---:|---:|
| decode (ctx≈0, граф) | **21.4 tok/s** (46.8 мс/ток) | 9.51 tok/s | 8.12 tok/s |
| prefill, ~1k токенов | 28.4 tok/s | 7.0 tok/s | — |

21.4 tok/s — это потолок декода на почти нулевом контексте с включённым
CUDA-графом. Реальный чат на контексте 2048 даёт 19.3–19.7 tok/s, см. таблицу
ниже.

Qwen3.5-2B Q4_0 целиком влезает в те же 2 ГБ и выдаёт **10.3 tok/s**.
LM-голова (248320×1024) идёт на 22.1 ГБ/с — около 90% измеренного потолка
24.6 ГБ/с. Полный профиль: [docs/architecture.md](docs/architecture.md).

Чат и HTTP API, жадная генерация, короткие промпты, контекст 2048:

| путь | модель | prefill | decode |
|---|---|---:|---:|
| `kepler chat` | 0.8B Q4_K_M | 31.6 tok/s | 19.3 tok/s |
| `/api/chat` | 0.8B Q4_K_M | 32.1 tok/s | 19.5 tok/s |
| `/api/generate` (raw) | 0.8B Q4_K_M | 30.2 tok/s | 19.7 tok/s |
| `kepler chat` | 2B Q4_0 | 15.1 tok/s | 10.2 tok/s |
| `/api/generate` (raw) | 2B Q4_0 | 14.4 tok/s | 10.4 tok/s |
| `kepler chat` (CPU) | 0.8B Q4_K_M | 5.1 tok/s | 6.7 tok/s |

CLI и API выдают одинаковый текст при том же промпте, seed и температуре
(сверено побайтово на жадных промптах). Если клиент закрывает streaming-ответ,
генерация останавливается и не блокирует следующий запрос.

## Установка

Требуется: Linux x86-64, драйвер NVIDIA с `libcuda` (Kepler или новее),
`gcc`, `make`, `python3`. **CUDA toolkit не нужен.**

Сборка хоста по умолчанию использует SSE4.1 + AVX (уровень Ivy Bridge).
Минимум — SSE4.1; если в CPU есть SSE4.1, но нет AVX, собирайте так:
`make ARCHFLAGS="-msse4.1"`. PTX по умолчанию целится в `sm_30`; для новой
карты собирайте с `make SM=61` (или `KLLM_SM=61 make`).

### Одной командой (сборка из исходников)

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
```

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
serve -m models/Qwen3.5-0.8B-Q4_K_M.gguf --ctx 4096
```

Проверить хост и выбранный backend:

```sh
kepler doctor -m models/Qwen3.5-0.8B-Q4_K_M.gguf
kepler info   -m models/Qwen3.5-0.8B-Q4_K_M.gguf
```

Контекст по умолчанию — **8192 токена**, KV-кэш `q8_0`, flash attention
включён. На 2 ГБ это оставляет большой запас. Если хочется занять под контекст
всю свободную VRAM, есть `--ctx auto` (или `ctx = auto` в конфиге): движок
берёт максимальный контекст, который влезает после весов, state и резерва
`reserve_mb`, и оставляет ещё 5% на фрагментацию аллокатора:

```sh
kepler chat model.gguf --ctx auto
```

### systemd user service

Необязательный юнит
[`contrib/kepler-serve.service`](contrib/kepler-serve.service) запускает
установленный бинарь `serve` при входе и перезапускает его после сбоя.
Скопируйте юнит в каталог пользовательских юнитов, замените `CHANGE_ME.gguf`
на путь к модели и при необходимости поменяйте `--port` (и `--ctx`) в
`ExecStart`:

```sh
mkdir -p ~/.config/systemd/user
cp contrib/kepler-serve.service ~/.config/systemd/user/
${EDITOR:-vi} ~/.config/systemd/user/kepler-serve.service
systemctl --user daemon-reload
systemctl --user enable --now kepler-serve
```

Чтобы сервис поднимался после перезагрузки, даже когда вы не вошли в систему,
один раз включите lingering:

```sh
loginctl enable-linger "$USER"
```

В примере используется `--port 11434`, поэтому API доступен по
`http://127.0.0.1:11434`. Если на этой машине уже слушает Ollama, выберите
другой порт (например, `11435` — дефолт kepler) или сначала остановите
Ollama. Статус и логи:
`systemctl --user status kepler-serve`,
`journalctl --user -u kepler-serve -f`.

`serve` слушает все интерфейсы (`INADDR_ANY`), а не только loopback. Если
машина не в доверенной сети, ограничьте порт файрволом.

## Модели больше VRAM

Если модель влезает, весь forward идёт на GPU. Если нет — движок сам оставляет
на GPU максимальный суффикс слоёв, который помещается, а префикс считает на
CPU. Флаги не нужны:

```sh
kepler run model.gguf

# или зафиксировать разрез: последние N слоёв на GPU
kepler run model.gguf --n-gpu-layers 20
```

LM-голова остаётся на GPU, поэтому hidden state пересекает PCIe один раз за
токен. На GT 740M с 2 ГБ модель f32 на 2.2 ГБ идёт с 20/24 слоями на GPU со
скоростью 6.9 tok/s (Ollama на этой же машине — 5.5 tok/s).

## Возможности

- Гибридный forward Qwen3.5: full attention + gated delta-net (GDN).
- Кванты: Q4_0, Q4_K, Q5_K, Q6_K, Q8_0, F16/F32; типы GGUF перепаковываются
  в GPU-нативные раскладки при загрузке.
- Вся модель на GPU, только CPU или автоматический разрез GPU+CPU для моделей
  больше VRAM (`--n-gpu-layers N` фиксирует разрез).
- Батчевый prefill, CUDA-граф на токен, argmax LM head на устройстве.
- KV-кэш f16 / Q8_0 / Q4_0; снапшоты префикса для быстрых повторных запросов.
- Токенизатор, сэмплер, JSON-грамматика, эмбеддинги.
- HTTP: `/api/generate`, `/api/chat`, `/v1/chat/completions`, `/api/embed`,
  `/v1/embeddings` (стиль Ollama/OpenAI).
- Без CUDA toolkit и nvcc: PTX генерируется Python-скриптами и JIT-компилируется
  установленным драйвером.

## Статус

**Эксперимент.** Цифры ниже настоящие, но получены на одной машине (и одном
семействе GPU). Возможны шероховатости: делайте бэкапы и не полагайтесь на
движок там, где ошибка дорого стоит.

Сверено с llama.cpp на том же GGUF и промпте:

| модель | CPU cosine логитов | GPU cosine логитов | жадное продолжение |
|---|---:|---:|---|
| Qwen3.5-0.8B Q4_K_M | 0.99944 (int16: 0.99972) | 0.99970 | ` Paris.` |
| Qwen3.5-2B Q4_0 | 0.99867 | 0.99962 | ` Paris. The capital…` |

`test_matrix` 32/32, `test_fmt` — все тензоры OK. Подробности:
[docs/state.md](docs/state.md), [docs/open-issues.md](docs/open-issues.md).

## Совместимость с железом

Эталон — GT 740M (GK107, `sm_30`, драйвер 470). Движок не привязан к этому
чипу: `KLLM_SM` выбирает цель PTX при сборке, без изменения C-кода. `35` —
Tesla K80, `50` — GTX 750 Ti, `52` — GTX 960, `61` — GTX 1060 / 1080 Ti /
P102-100 / P106, `75`/`86` — более новые карты (с более новым драйвером).
На реальном железе здесь регулярно проверяется только `sm_30`; отчёты с
других карт очень приветствуются.

## Переменные окружения

| переменная | смысл |
|---|---|
| `KLLM_CFG="Q6_K=2:4,Q4_K=4:4"` | launch-конфиг по формату (R:W) |
| `KLLM_CFG_SHAPE=off` | не применять таблицу по форме тензора |
| `KLLM_UNROLL=2` | глубина unroll по k при генерации PTX |
| `KLLM_QMOD=lu` | кэш-модификатор загрузки весов (`.lu`/`cg`/`cs`) |
| `KLLM_NOGRAPH=1` | выключить CUDA-граф |
| `KLLM_PROF=1` / `2` | время токена / послойный профиль |
| `KLLM_SM=30` | цель PTX при сборке (`35`/`50`/`52`/`61`/`75`/`86`) |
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

MIT — см. [LICENSE](LICENSE). Тот же дух, что у llama.cpp:
используйте, встраивайте, форкайте, поставляйте — и присылайте улучшения назад.
