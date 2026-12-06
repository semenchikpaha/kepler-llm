# Черновик — очередь задач

Сюда пишем то, что надо будет сделать когда-нибудь. Это не отчёт и не
спецификация: одна строка — одна задача. Детали — в `open-issues.md`,
`libkepler.md`, `state.md`. Статусы: `[ ]` не начато, `[~]` в работе,
`[x]` сделано, `[-]` решили не делать.

## P1 — следующее

- [x] **libkepler, этап 0.** `libkepler.so`/`.a`, `kepler.h`, `make lib`,
  переносимый `kepler.pc`, `make smoke` (ctypes), установка в `PREFIX`.
  Внутри — текущий `Runtime`: одна модель и одна сессия на процесс.
  Детали — `libkepler.md`.
- [ ] **Qwen3.8: swish-гейт.** В `attn_decode` гейт зашит как sigmoid; у
  27B в конфиге `swish`. Вынести активацию в параметр ядра и сверить с
  llama.cpp. ~20 строк.
- [x] **GGUF: точный размер тензора.** Блок-таблица вынесена в `qfmt`,
  `gguf_open` сверяет `off + blocks * bytes <= data_size` для каждого
  известного типа и отвергает нулевые размерности. `d2079ee`.
- [~] **Fuzz парсеров.** `make fuzz` (ASan/UBSan) уже гоняет `gguf_open`
  на усечениях и мутациях. Осталось: цели на `j_str` и JSON-грамматику,
  ночной прогон с большим `KLLM_FUZZ_ITERS`.

## P2 — движок и карты

- [ ] **Разрез `QwGpu`.** Вынести KV, GDN/conv state, scratch и graph в
  `QwGpuState`; `Runtime` → `kl_model` + `kl_session`. 3–5 дней.
- [ ] **`kl_backend` + `kl_caps`.** CUDA-вызовы из `gpu.c` за vtable;
  CPU-бэкенд за тем же интерфейсом; `kl_caps` из
  `cuDeviceGetAttribute`/`cuMemGetInfo`, без констант про 2 ГБ. 2–3 дня.
- [ ] **Kernel packs.** `SM_PACKS ?= 30 50 61 75 86`, генерация в
  `kernels/sm_<N>/`, выбор по `kl_caps.sm`, иначе ближайший меньший.
  2–4 дня.
- [ ] **Launch plan под карту.** Per-arch таблица `(fmt, M, K) -> (R,W)` +
  autotune мелких shape с кэшем
  `~/.cache/kepler/autotune-<gpu>-<driver>-<sm>.json`. 3–5 дней.
- [ ] **Планировщик VRAM.** `reserve_mb = clamp(5% VRAM, 64 MB, 512 MB)`;
  `pick_il0`/`pick_core_plan` берут `kl_caps`, а не глобальный
  `gpu_mem_info()`.
- [ ] **CPU runtime dispatch.** Baseline SSE2 + `target_clones` (или
  отдельные объекты) вместо обязательного `-mavx`; иначе бинарник падает
  на старых CPU.
- [ ] **Очередь запросов.** Отмена, таймауты, честная очередь на одно
  устройство; snapshot/prefix cache на уровне модели. 3–5 дней.
- [ ] **Биндинги.** Python через `ctypes`, опционально C++ RAII;
  `KEPLER_API_VERSION`, `struct_size` в opts. После разреза.

## P2 — инфраструктура и продукт

- [ ] **CI: больше проверок.** `build.yml` уже собирает проект и дёргает
  `--help`, но не гоняет тесты. Добавить CPU-only тесты без модели
  (`test_jsongram`, `test_think`, `test_sampler`, `test_config`, если есть),
  `make dist`, и попытку `make lint` (если в раннере есть libcuda; иначе
  пропускать с явным сообщением). Модельные тесты в CI — только с
  маленьким GGUF, отдельной джобой.
- [ ] **`kepler benchmark`.** Подкоманда: гоняет модель на промптах
  128/512/2048/4096 и печатает таблицу prefill/decode, совпадающую с
  README. Сейчас это только `tests/bench_prefill` и `tools/sweep_model`
  руками; одной команды для внешнего человека нет.
- [ ] **Ошибки: OOM и битый GGUF.** `runtime: out of memory` ничего не
  объясняет. Показывать, чего не хватило (веса/KV/scratch), сколько
  свободно и что сделать (`--ctx`, `-ngl`, другая модель). То же для
  `cuMemAlloc` в `gpu.c` и для `gguf_open`.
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
- [ ] **Стресс `serve`.** Slowloris, гигантский `Content-Length`, битый
  JSON, `model` с кавычками — оформить в скрипт/тест, а не разовую
  проверку руками.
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
- [x] Аудит сервера #1–8: `db4607f`, `77f735c` (крэш `/api/chat`, bind,
  лимит тела, экранирование `model`, OOB `j_str`, таймауты, границы GGUF,
  confine `model_dir`).
- [x] `make test` после правок: 40/40, longrun 240, prefill 1509 —
  93.8 tok/s, `PREFIX XFAIL` ожидаемый.
- [x] Статья `kepler-article.ru.md` (вне репозитория).
