# kepler-llm

Инференс-движок для LLM на NVIDIA Kepler (sm_30) **без CUDA toolkit, без nvcc, без Vulkan**:
напрямую `libcuda` + собственный PTX, который JIT-компилируется драйвером при старте.

Проверено на GT 740M (GK107, CC 3.0, драйвер 470): qwen3.5-0.8B Q4_K_M, decode
**21.4 tok/s** при 46.8 мс/токен (LM head 248320×1024 идёт на 22.1 ГБ/с = 90%
потолка; профиль — `docs/architecture.md`). Для сравнения на той же машине:
llama.cpp Vulkan — 9.51 tok/s, llama.cpp CPU (4 потока) — 8.12 tok/s.
Потолок памяти, измеренный d2d, — 24.6 ГБ/с; бюджет текущей модели —
679 МБ/токен на контексте 0 (`./tools/budget`).

## Сборка и запуск

```sh
make                    # сгенерировать PTX + собрать всё
make lint               # JIT-ассемблировать каждое ядро (невалидный PTX = fail)
make test               # матрица корректности + логиты + tok/s
make dist               # self-contained tarball bin/ + kernels/ + docs/
./tools/bench_bw        # калибровка реального потолка памяти (d2d)
./tools/sweep.sh        # generate -> lint -> матрица корректности (приёмочный гейт)
```

Переменные окружения:

| переменная | смысл |
|---|---|
| `KLLM_CFG="Q6_K=2:4,Q4_K=4:4"` | per-format launch config (R:W), иначе дефолты из `src/gpu.c` |
| `KLLM_CFG_SHAPE=off` | не применять пошаговую таблицу `include/launch_plan.h` (только per-format) |
| `KLLM_UNROLL=2` | глубина unroll по k при генерации PTX (по умолчанию своя для каждого формата) |
| `KLLM_QMOD=lu` | кэш-модификатор загрузки весов (`.lu`/`cg`/`cs`); по умолчанию `lu` только для Q4_K |
| `KLLM_NOGRAPH=1` | выключить CUDA-граф (A/B накладных расходов) |
| `KLLM_PROF=1` | время токена |
| `KLLM_PROF=2` | послойная разбивка (форсирует no-graph + sync после стадий) |
| `KLLM_SM=30` | целевая архитектура при генерации PTX (35/50/61 для новых карт) |
| `KLLM_GPU_LAYERS=N` | сколько слоёв держать на GPU (остальное — CPU-префикс); `0` = только CPU |
| `KLLM_PREFILL_B=N` | размер CPU-чанка prefill (1..4, по умолчанию 4) |
| `KLLM_GBATCH=1/0` | форс GPU-батча prefill (по умолчанию Q4/Q5/Q6 — да, Q8 — нет) |
| `KLLM_PREFILL_NOBATCH=1` | пошаговый prefill (A/B и аварийный путь) |

## Документация

| файл | о чём |
|---|---|
| [docs/architecture.md](docs/architecture.md) | как устроен шаг декода, память, граф, профиль |
| [docs/formats.md](docs/formats.md) | форматы квантов, внутренние раскладки, бюджет байт, launch-конфиги |
| [docs/target-model.md](docs/target-model.md) | целевая модель с кастомным словарём, что движок берёт из GGUF |
| [docs/acceptance.md](docs/acceptance.md) | дисциплина приёмки: гейты до любых замеров tok/s |
| [docs/ptx-kepler.md](docs/ptx-kepler.md) | ловушки sm_30 / PTX / драйвера 470 |
| [docs/open-issues.md](docs/open-issues.md) | открытые дефекты и план работ |

## Статус

- CPU-эталон qwen35 совпадает с llama.cpp: cosine 0.99971, top-1 `279`, 10/10 жадных токенов.
- GPU-путь: cosine 0.99956, top-1 `279`; весь decode-шаг на устройстве, CUDA-граф на токен,
  argmax LM head тоже на устройстве (4 байта D2H вместо ~1 МБ).
- GEMV: 5 форматов × 12 конфигураций, **48/48 PASS** на текущей модели (Q4_0 требует отдельной).
- Attention (prep/decode) и 11 elementwise/GDN/argmax-ядер приняты отдельными тестами.
- Загрузчик читает arch-префикс из `general.architecture`, поддерживает untied `output.weight`,
  использует `mmap` вместо копии файла в RAM.
- Partial offload (`--n-gpu-layers`): CPU-префикс + GPU-суффикс, состояние
  передаётся через hidden state; батчевый CPU-GEMV и hybrid-prefill.
- Снапшоты префикса работают и при `il0>0` (CPU- и GPU-часть состояния).
- HTTP: `/api/generate|chat`, `/v1/chat/completions`, `logit_bias`,
  `/api/embed`, `/api/embeddings`, `/v1/embeddings`.

## Структура

```
include/   gguf, qfmt, gpu, model, forward, gpu_model, gpu_ops
src/       чтение GGUF, репак квантов, libcuda-обёртка, CPU-эталон, GPU-путь
kernels/   gen_gemv.py, gen_ops.py -> .ptx (генерируются, в git не нужны)
tests/     test_fmt, test_matrix, test_logits, test_ops, test_attn
tools/     lint_ptx, sweep.sh, bench_bw, check_quant, sweep_model, budget, ref_dump, dump_row
docs/      документация
```
