# Черновик — очередь задач

Сюда пишем то, что надо будет сделать когда-нибудь. Это не отчёт и не
спецификация: одна строка — одна задача. Детали — в `open-issues.md`,
`libkepler.md`, `state.md`. Статусы: `[ ]` не начато, `[~]` в работе,
`[x]` сделано, `[-]` решили не делать.

## P1 — следующее

- [x] **libkepler, этап 0.** `libkepler.so`/`.a`, `kepler.h`, `make lib`,
  переносимый `kepler.pc`, `make smoke` (ctypes), установка в `PREFIX`.
  Детали — `libkepler.md`.
- [x] **Публичный `kl_*` API.** `kl_model_load`/`kl_session_new`/
  `kl_generate`, `kl_status`+`kl_error`, refcount модели, дефолты опций.
  `kepler.h` теперь самодостаточен; `API_VERSION` = 2. Тесты
  `tools/smoke_lib.py` (две сессии через ctypes) и `tests/test_kl_api`
  (encode/prefill/sample/generate/reset).
- [ ] **Qwen3.8: swish-гейт.** В `attn_decode` гейт зашит как sigmoid; у
  27B в конфиге `swish`. Вынести активацию в параметр ядра и сверить с
  llama.cpp. ~20 строк.
- [x] **GGUF: точный размер тензора.** Блок-таблица вынесена в `qfmt`,
  `gguf_open` сверяет `off + blocks * bytes <= data_size` для каждого
  известного типа и отвергает нулевые размерности. `d2079ee`.
- [~] **Fuzz парсеров.** `make fuzz` (ASan/UBSan) гоняет `gguf_open`
  (5080 кейсов) и JSON-грамматику (`tools/fuzz_json`, 20k итераций,
  проверены и 200k). Осталось: цель на `j_str` в токенизаторе и ночной
  прогон с большим `KLLM_FUZZ_ITERS`.

## P2 — движок и карты

- [x] **Разрез модели и сессии (1a).** `rt_model_load`/`rt_session_new`/
  `rt_session_free`; `alloc_state`/`free_state`/`free_weights` разделяют
  веса и состояние, `qw_gpu_clone_state` даёт каждой сессии свои KV/GDN/
  scratch. Тест `tests/test_sessions` — две сессии на одной модели, точное
  совпадение, `reset` не задевает соседнюю.
- [x] **Per-session CUDA-графы.** `GpuGraphSet` переехал в `QwGpu`:
  каждый набор узлов захватывает scratch своей сессии, глобальные
  `gpu_graph_disable()/enable()` удалены. Две сессии больше не теряют
  графы; `test_sessions` под `KLLM_GRAPH_DEBUG=1` показывает по захвату
  на сессию.
- [ ] **Разрез 1b: `QwGpuState` как тип.** Убрать алиасинг полей весов и
  состояния в одной `QwGpu`, вынести состояние в отдельную структуру и
  передавать её в forward. Графы уже per-session; остаётся чистый тип и
  общий `kl_device`. Зависит от этапа 2 (`kl_device`).
- [x] **Размер состояния сессии.** `qw_gpu_state_bytes`/
  `kl_model_state_bytes` считают KV/GDN/scratch одной сессии; на 0.8B при
  ctx 512 прогноз 25.7 MB против 25.2 MB фактических (тест сверяет
  свободную VRAM до/после `kl_session_new`).
- [x] **Свой контекст у сессии.** `rt_session_new_ctx`/`kl_session_opts.n_ctx`
  дают сессии свой `max_t`: `qw_gpu_clone_state` пересчитывает `attn_ng` и
  `kv_nchunk` и аллоцирует KV/score под меньший контекст; RoPE общий.
  Сессия с ctx 256 на модели 512 проверена в `test_kl_api`.
- [~] **`kl_backend` + `kl_caps`.** `kl_device_count`/`kl_device_query`
  перечисляют все карты (SM, число SM, VRAM) без создания контекста;
  графы и свободная VRAM — для активной. Планировщик получает один снимок
  устройства (`kc_plan_budget`), резерв считается от объёма VRAM, без
  констант про 2 ГБ. Осталось: CUDA-вызовы из `gpu.c` за vtable;
  CPU-бэкенд за тем же интерфейсом; несколько `kl_device` в одном процессе.
- [x] **Kernel packs.** `make kernel-packs SM_PACKS="30 50 61 75 86"`
  пишет `kernels/sm_<N>/`; `kllm_kernels_dir()` выбирает ближайший меньший
  пакет по SM карты, `KLLM_SM_PACK` форсирует. `make lint-packs
  SM_PACKS="..."` JIT-ит каждый пакет через драйвер (нужна карта хотя бы
  с одним из SM).
- [x] **Выбор карты в процессе.** `$KLLM_DEVICE=N` выбирает CUDA-устройство
  (по умолчанию 0). `kl_device_count()` и `kl_device_query(i)` перечисляют
  все установленные карты без создания контекста; `vram_free`/`has_graphs`
  заполняются для активной, несуществующий индекс даёт `KL_ENOENT`. Один
  процесс по-прежнему ведёт одну карту: несколько `kl_device` в процессе —
  следующий шаг.
- [~] **Launch plan под карту.** Kepler-таблица (`include/launch_plan.h`)
  теперь применяется только на sm_30; на других картах — per-format
  дефолты, `KLLM_LAUNCH_PLAN=on` форсирует. Осталось: per-arch таблица
  `(fmt, M, K) -> (R,W)` + autotune мелких shape с кэшем
  `~/.cache/kepler/autotune-<gpu>-<driver>-<sm>.json`. 3–5 дней.
- [x] **Планировщик VRAM.** `reserve_mb = 0` (auto) = `clamp(5% VRAM,
  64 MB, 512 MB)`; `kc_plan_budget` принимает снимок устройства,
  `pick_il0`/`pick_core_plan` получают его один раз на загрузку вместо
  повторных `gpu_mem_info()`.
- [x] **CPU runtime dispatch.** Default `-msse4.1`; `make baseline` — SSE2,
  SIMD-функции помечены `target("sse4.1")`, `qf_host_simd()` через
  `__builtin_cpu_supports` выключает SSE4.1/SSSE3-пути без поддержки;
  `KLLM_CPU_NO_SIMD=1` форсирует скалярный путь (проверено
  `test_decode_cpu`). `make avx` — опционально, выигрыша не дал.
- [ ] **Очередь запросов.** Отмена, таймауты, честная очередь на одно
  устройство; snapshot/prefix cache на уровне модели. 3–5 дней.
- [x] **Биндинги.** `python/kepler` — ctypes-обёртка (Model/Session,
  device_info, generate), `make python-test`, входит в install/dist.
  `struct_size` в opts (API 2) даёт forward-compatible ABI. C++17 RAII —
  `include/kepler.hpp`, `tests/test_kepler_cpp` в `make test` и CI.

## P2 — инфраструктура и продукт

- [x] **Prebuilt-архив и `kepler pull`.** `make release-tarball` собирает
  `kepler-llm-linux-<arch>.tar.gz` (bin + libkepler + PTX + заголовки +
  python), release-workflow прикладывает его и `SHA256SUMS`, `install.sh`
  ставит архив и откатывается на сборку. `kepler pull` качает встроенные
  имена (`qwen3.5-0.8b/2b/4b`), `hf:owner/repo/file.gguf` и прямые URL,
  докачивает `.part`, проверяет `GGUF`, не перекачивает готовое.
- [x] **Относительные симлинки в `make install`.** `$PREFIX/bin/*` теперь
  ссылаются на `../lib/kepler-llm/bin/*`, поэтому префикс можно перенести
  и упаковать в архив без правки путей.
- [x] **CI: больше проверок.** `build.yml` собирает проект, `make lib &&
  make smoke`, гоняет CPU-only тесты (`test_sampler`, `test_jsongram`,
  `test_think`) и `make dist`. `make lint` в CI не добавлен: раннер без
  libcuda, а JIT-проверка без карты невозможна. Модельные тесты остаются
  локальными. Дальше — джоба с маленьким GGUF.
- [x] **`kepler benchmark`.** `tools/bench` (и `kepler benchmark`,
  `make benchmark ARGS=...`) грузит модель, сбрасывает сессию и печатает
  prefill/decode на 128/512/2048/4096 токенах; `--prompts`/`--gen`/`--ctx`
  урезают прогон. Таблицы README воспроизводятся этой командой.
- [x] **Ошибки: OOM и битый GGUF.** `gpu_mem_alloc` печатает размер
  запроса, сколько свободно и что уменьшить; неудача сессии называет
  буфер (KV/scratch/host) и прогноз размера. `gguf_open` пишет причину в
  `GgufFile.err` (`gguf_error()`): версия, обрыв метаданных/тензора,
  выход за data-секцию, битый alignment, нет файла. Осталось: те же
  подсказки в HTTP-ответах сервера.
- [x] **CONTRIBUTING и шаблоны.** Уже есть `CONTRIBUTING.md`, `INSTALL.md`
  и `.github/ISSUE_TEMPLATE/` (bug, hardware, feature). Предложение
  «создать их» устарело — их надо только поддерживать.

## P2 — безопасность и парсеры

- [ ] **Poll-циклы.** Проверить все ожидания: ждать установки бита, а не
  сброса; таймаут и `0xffffffff` — ошибка, а не «продолжаем». Идея из
  nvdriver #611/#481.
- [ ] **Длина буфера до записи.** Не менять состояние при ошибке, не
  смешивать состояние клиентов. Пригодится, когда появятся N сессий.
  Идея из nvdriver #251.
- [x] **Стресс `serve`.** `tests/test_serve_http.py` (`make serve-test`)
  поднимает сервер и проверяет: неизвестный путь 404, битый JSON 400,
  гигантский `Content-Length` 413, оборванное тело 400, обычная генерация
  200 и что после всего сервер жив. Slowloris тоже покрыт: байты
  дриблингом, а `KLLM_HEADER_TIMEOUT`/`KLLM_BODY_TIMEOUT` дают общий
  дедлайн, а не таймаут на чтение. Без `KLLM_MODEL` — skip. Осталось:
  экранирование имени модели с кавычками.
- [x] **Метаданные GGUF.** `alignment` — ненулевая степень двойки,
  `nd <= 4`, `nk/nt/arr_n` с проверкой переполнений. Идея nvdriver #525
  применена.
- [x] **Проверка копии в bench.** `tools/bench_bw` сверяет каждый байт
  приёмника с эталоном. Идея nvdriver #482.
- [x] **PCIe.** Проверено на ноутбуке: root port максимум 5.0 GT/s, под
  нагрузкой ссылка уходит с 2.5 на 5.0. Потолок платформы, не баг; на
  decode не влияет. nvdriver #524 не наш случай.

## P3 — позже

- [ ] **Qwen3.8: mrope.** Interleaved mrope нужен vision-башне; для
  текста 1D RoPE достаточно. Отложено.
- [ ] **27B на живой карте.** Проверить загрузку и оффлоад на машине
  с >16 ГБ VRAM; на GT 740M не влезает.
- [ ] **Второй бэкенд.** Vulkan/OpenCL/ROCm — только когда появится
  реальная карта, а не «на всякий случай».
- [ ] **MoE/QSA/n-gram/gated residual.** Только под реальную Qwen4,
  которая влезает в память.
- [ ] **UVM/pinned host.** Посмотреть nvdriver #566/#568, если появится
  offload через UVM или pinned host memory.
- [ ] **Больше тестов на картах.** CI или ручной прогон `make test` на
  sm_50/61/75/86; сейчас валидирован только sm_30.

## Сделано (чтобы не искать заново)

- [x] **libkepler этап 0.** `libkepler.so`/`.a`, `kepler.h`, `make lib`,
  `kepler.pc` (`${pcfiledir}`), `make smoke`, установка. Проверено:
  ctypes грузит реальную модель из Python, C-клиент собирается через
  `pkg-config`.
- [x] **Этап 1a: модель + сессии.** Один набор весов, у каждой сессии свои
  KV/GDN/scratch; две сессии дают точные логиты, `rt_reset` изолирован.
- [x] Аудит сервера #1–8: `db4607f`, `77f735c` (крэш `/api/chat`, bind,
  лимит тела, экранирование `model`, OOB `j_str`, таймауты, границы GGUF,
  confine `model_dir`).
- [x] `make test` после правок: 40/40, longrun 240, prefill 1509 —
  93.8 tok/s, `PREFIX XFAIL` ожидаемый.
- [x] Статья `kepler-article.ru.md` (вне репозитория).
