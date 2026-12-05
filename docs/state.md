# Состояние проекта и передача контекста (2026-12-03)

Краткая точка входа после сброса контекста. Читать вместе с
`docs/open-issues.md` (план и P1) и `docs/formats.md` (тупики GEMV).

## 0. Статус сборки (2026-12-03)

- Проект помечен как **экспериментальный**: работает и проверен, но API и
  поддержка моделей могут меняться; в глубину проверено одно семейство GPU.
- Эталонное окружение: Ubuntu 26.04.1 LTS, mainline-ядро
  `7.2.6-070206-generic`, кастомная DKMS-сборка NVIDIA `470.256.02`, GCC 15.2,
  Core i3-3217U + GT 740M 2 ГБ, 8 ГБ RAM.
- `make` — чисто, `make lint` — 151/151, `make test` — зелёный,
  `test_matrix` 32/32, `test_fmt` на 0.8B — все тензоры OK.
- Исправлены три структурных дефекта (подробности — `history.md`,
  запись «GDN beta/alpha, растяжка Q5_K и масштаб Q8_0»):
  1. Q5_K при repack писал блоки с шагом 16 вместо 32 байт;
  2. строки `ssm_beta_alpha` читались как `(alpha, beta)`, а не `(beta, alpha)`;
  3. int8-ветка Q8_0 теряла масштаб активации (`g_x8s[b]`).
- Паритет с llama.cpp на 0.8B и 2B (один и тот же GGUF и промпт):

  | модель | CPU cosine | GPU cosine | жадный текст |
  |---|---|---|---|
  | 0.8B Q4_K_M | 0.99944 (int16: 0.99972) | 0.99970 | ` Paris.` |
  | 2B Q4_0 | 0.99867 | 0.99962 | ` Paris. The capital…` |

  Это остаточное квантование активаций, не структурный баг.
- CPU и GPU дают **читаемый** текст; побайтового совпадения greedy на
  длинных ответах нет из-за разных порядков округления в квантованных
  ядрах (cosine 0.9996+). Для сравнения корректности использовать
  `tests/test_logits`, а не равенство строк.
- Установка: `./install.sh` (или `make && make install`), модели в
  `~/models`, запуск `kepler chat <model.gguf>`. Лицензия MIT, документация
  на английском (`README.md`) и русском (`README.ru.md`).
- `kepler chat` и HTTP API проверены на одних промптах: выход совпадает
  побайтово при `temperature=0`. Замеры (ctx 2048, короткие промпты):
  0.8B GPU — prefill 38.1 / decode 19.3 tok/s в CLI и 32.1 / 19.5 через
  `/api/chat`; 2B — 15.1 / 10.2; CPU — 5.1 / 6.7. Подробности в `history.md`.
- Исправлено после проверки: пустая строка больше не выходит из REPL,
  `-n 0` генерирует до EOS/контекста, one-shot возвращает 1 при ошибке,
  `--raw --think` не даёт пустой ответ, streaming-клиент при обрыве
  останавливает генерацию, сервер не выходит из accept-loop из-за ошибки
  клиента. В лог добавлены method/path/статус/время.
- Ограничение: HTTP-сервер однопоточный — на время генерации параллельные
  запросы ждут в backlog.
- Открыто: DM/27B-универсализация (GDN 48/16, swish-гейт) — см.
  `open-issues.md`; качество raw-чата на 0.8B теперь соответствует
  llama.cpp на проверенных промптах.

## 1. Зелёный baseline

- Модель: `~/models/Qwen3.5-0.8B-MTP-Q4_K_M.gguf` (arch `qwen35`, tied Q6_K).
- Сборка: `make -s` (генерация PTX + все бинари), `make lint` — 116/116.
- Приёмка: `./tools/sweep.sh` → матрица 48/48 и 60/60, `tests/test_ops`,
  `tests/test_attn` OK; `tests/test_logits` cosine 0.99956425, top-1 `279`.
- Скорость baseline: **46.8 мс/токен, 21.3–21.4 tok/s** (профиль:
  proj_gemv 27.2, head 13.1, ffn_down 5.0, gdn_ops 1.5, attn_add 0.3 мс).
- Правило: цифры скорости не публикуются, пока корректность красная.

## 1.4 Per-shape launch-конфиг — ГОТОВО (таблицей)

- `include/launch_plan.h` — таблица `(fmt, M, K) -> R,W`; `gpu_apply_launch_plan()`
  (`src/gpu.c`) загружает её в правила `ShapeRule` при `qw_gpu_new`, до первого
  forward. `KLLM_CFG_SHAPE=off` отключает, `KLLM_DBG_CFG=1` печатает, сколько
  правил стоит.
- Почему не автомат при загрузке: чтобы время конфиг, надо загрузить его PTX-
  модуль. `sweep_model` показывает, что модуль головы (248320×1024) — ~60 МБ кода
  на sm_30 (=8 КБ SASS на 1 КБ весов у этих ядер), а на 2 ГБ уже три «больших»
  набора не влезают: `cuModuleLoadData` начинает возвращать 700, и заодно ломается
  граф-капчер (падение в eager). Автоподбор каждого кандидата стирая модуль после
  замера тоже не работает: подмена/cuModuleUnload в живом контексте остаётся
  подозрительной, а результат всё равно был равен дефолту.
- Что даёт таблица (замеры `KLLM_SWEEP_ALL=1 ./tools/sweep_model`):
  Q6_K 248320×1024 → 4:4 (12.96 мс; 4:8 13.32, 8:4 13.48), Q6_K 1024×3584 → 8:4
  (0.201 против 0.205), Q6_K 512×1024 → 8:2 (0.034 против 0.040). Остальные формы
  4:4 уже дефолт. Итог на токен — в пределах шума (47 мс/токен, как baseline),
  но Q6_K-путь головы и мелких матриц теперь зафиксирован замером, а не догадкой.
- `tests/test_matrix`/`test_gemv_b` синхронизированы с составом `CONFIGS`
  (W=8 убран из сборки), `make test`: матрица 32/32, snapshot/prefill/ops/attn
  зелёные, `make lint` 116/116.
- `include/clocksub.h` (`kllm_now_ms`/`kllm_dt_ms`): CLOCK_MONOTONIC на этом ядре
  per-thread, разница двух проб могла быть отрицательной → «0.000 мс» лучший
  конфиг. Теперь везде считается дельта с клампом.

## 1.3 JSON-грамматика и OpenAI API — ГОТОВО

- `src/jsongram.c` + `include/jsongram.h`: байтовый инкрементальный
  распознаватель JSON (строки, escape, `\uXXXX`, числа, литералы,
  вложенность до 32). `jgram_complete` считает завершённый top-level number
  (у него нет закрывающего байта). `jgram_reset_object` разрешает корнем
  только объект/массив.
- Маска (`tools/serve.c`): словарь раскладывается по первому байту, для строк
  заранее считается `safe` (нет `"`, `\`, control) — внутри строки набор
  разрешённых токенов не меняется, поэтому маска не пересчитывается.
  Завершённый документ → разрешён только EOG (без хвостовых пробелов).
- Замер: 26 токенов 1.35 с с грамматикой против ~1.25 с без (~3–4 мс/токен).
- API: `format:"json"` в `/api/generate|chat`, `response_format` типа
  `json_object` в `/v1/chat/completions`; схемы → 400. Добавлены
  `GET /v1/models`, `POST /v1/chat/completions` (SSE + non-stream, `usage`).
- Починен старый баг конверта: в non-stream `/api/generate` и в каждом
  ndjson-чанке не закрывалась кавычка строки `response` — ответ был
  невалидным JSON для любого клиента, который его парсит.
- Приёмка `tests/test_jsongram`: 19 валидных, 21 синтаксически битый,
  14 незавершённых префиксов, object-root режим. Всё в `make test`.

### 1.3.1 logit_bias — ГОТОВО

- `SampleParams` получил разреженный аддитивный bias (`bias_ids/​bias_vals/​n_bias`).
  Он применяется в `sp_sample_allow` до выбора кандидатов (и в greedy-, и в
  вероятностном пути), поэтому большой плюс может поднять токен в top-k,
  а не потеряться за окном. Чужие id игнорируются, входные логиты не
  меняются.
- `tools/serve.c`: разбор `logit_bias` в `/api/generate`, `/api/chat`,
  `/v1/chat/completions`; числовые ключи — id токена, текстовые —
  кодируются токенизатором (все полученные id). Ищется в `options` и на
  верхнем уровне (OpenAI-стиль). `SP_MAX_BIAS=256`.
- Важно: при `temperature<=0` сервер раньше шёл через `rt_greedy` в обход
  `SampleParams`; теперь greedy-путь с непустым bias идёт через
  `sp_sample`, иначе bias молча терялся.
- Приёмка: `tests/test_sampler` +3 проверки (переворот greedy, удержание
  в окне, чужой id); живой curl: без bias « a city in», с
  `{"11751":100}` (« Paris») → « Paris Paris Paris».

### 1.3.2 Embeddings — ГОТОВО

- `rt_embed(rt, ids, n, out, cap)` (`include/runtime.h`): прогоняет весь стек,
  берёт последний hidden-слой каждого токена, применяет `output_norm`,
  mean-pool по токенам и L2-нормализацию. Сбрасывает состояние runtime.
  Вход ограничен 4096 токенами (буфер hidden-состояний).
- GPU-путь не гоняет LM head: `qw_forward_gpu_hidden_batch` (полный GPU) и
  `qw_forward_gpu_suffix_hidden_batch` (hybrid) копируют `BB.x` после
  последнего слоя; CPU-префикс переиспользует `qw_forward_cpu_part_batch`.
- HTTP (`tools/serve.c`): `/api/embed` (Ollama, `input` строка или массив),
  legacy `/api/embeddings` (`prompt`), OpenAI `/v1/embeddings`; числовой
  формат `%.7g`, нечисловые значения заменяются нулём. `tools/engine.c`
  проксирует `/v1/embeddings` туда же.
- Приёмка `tests/test_embed` (в `make test`): CPU vs GPU cos 0.99876,
  hybrid 12/24 cos 0.99971, норма 1.0; живой curl всех трёх эндпоинтов
  возвращает по 1024 float.

## 1.2 Batched prefill — ГОТОВО (плитка 64×64×32, B=64)

- `qw_forward_gpu_prefill_batch` в `src/gpu_prefill.c`: чанк до 64 токенов,
  проекции — плиточный GEMM для q4k/q5k/q6k, остальное по токенам в порядке
  позиций. `rt_prefill` кормит промпт, последний токен идёт через LM head.
  `KLLM_PREFILL_NOBATCH=1` — пошаговый fallback.
- Замер 0.8B, 600 токенов: 21855 мс поштучно → 19659 мс чанками
  (27.45 → 30.52 tok/s). Внутри чанка proj_gemv 66%, gdn_ops 20%,
  ffn_down 13%.
- B=4 в регистровом варианте пробовали: генерённые `gemv_b4_*` (R*B≤16,
  2 цепи аккумуляторов) дают per-token хуже B=2 на реальных размерностях
  (регистры/occupancy). B=2 остаётся шириной для decode-подобных путей и
  запасным вариантом; prefill теперь идёт через shared-memory ядра.
- Тюнинг B=2 (0.8B, 529 токенов, тот же стенд): 29.53 → **31.56 tok/s**
  (+6.9%). Для q4k лучший вариант — `R=4 W=4`, две цепи аккумуляторов
  (`NACC=2`) и `UNROLL=1`; четыре цепи при B=2,R=4 уходят в local memory.
  Для q5k наоборот: `UNROLL=3` обязателен (0.157 мс против 0.189 при
  `UNROLL=1`), `NACC` роли не играет. Генератор теперь выбирает это по
  формату.
- Почему B>2 не спасает в регистрах: драйвер/`ptxas` на этой карте режет
  любое ядро до **63 регистров на поток**. Проверено синтетическим ядром со
  120 живыми `f32`: всё равно `regs=63`. Ни `.maxnreg`, ни `.maxntid`, ни
  `cuModuleLoadDataEx` с `CU_JIT_MAX_REGISTERS=255` это не меняют. Поэтому
  B=4/B=8 на регистровом ядре просто выливают аккумуляторы и x в local
  memory (`lmem` растёт с B: 32→80→504 байт) и проигрывают B=2.

### 1.2.1 Shared-memory тайл для B≥3 — ГОТОВО

- `kernels/gen_gemm_smem.py` — отдельный генератор для q4k/q5k/q6k. На чанк
  K/256 значения x всех B токенов один раз раскладываются кооперативно в
  `xs[j][b][lane]` в shared memory; каждый FMA читает операнд через
  `ld.shared` вместо регистра. В регистрах остаются только B*R
  аккумуляторов, поэтому 63-регистровая стена больше не ограничивает B.
  Раскладка `[j][b][lane]` даёт 32 подряд идущих float на фиксированных
  `j,b` — конфликтов банков нет.
- Сигнатура и раскладка выхода совпадают с `gemv_b*`, поэтому `gpu.c`
  подставляет smem-ядро для B≥3, а файлы `gemv_b2_*` остаются регистровыми.
  `g_Rs/g_Ws` = `R=2 W=32` для q4k/q5k/q6k; если файла нет, `get_fnb`
  возвращается к регистровому имени, а `gpu_gemv_b_dev` — к построчным
  запускам, так что модель без smem-ядер остаётся корректной.
- Микробенч q4k `ffn_gate` (R2W32): B=6 — 0.109 мс/ток против 0.166 у
  лучшего регистрового B=2; `wqkv` — 0.187 против 0.319. q6k `wqkv` при
  B=8/R2W32 — 0.201 против 0.358 у B=2. q5k почти не меняется (0.094–0.10).
  B=6 держит `lmem=8` байт/поток, B=7 — 32, B=8 — 40.
- B=7 оказался лучше B=6 в end-to-end при почти том же lmem: 529 токенов —
  **41.4 tok/s** (40.63 у B=6), 925 — 40.5 (39.8 у B=6), 4B/40 токенов —
  2.74 (2.41 у B=6). Поэтому `BB_CAP 7`.
- Проверена и отвергнута попытка держать две shared-загрузки в полёте с
  разными регистрами-приёмниками: выигрыш в микробенче был только у
  варианта, где вторая загрузка затирала `%f126` (там живёт `TW1`), то есть
  результат был неверным. Тест `test_embed` это поймал (cos 0.002 вместо
  0.999). С корректным `%f123` выигрыша нет: 41.33 против 41.37 у базового
  B=7. Вывод: латентность shared уже спрятана шириной батча, и добавлять
  ILP ценой регистров смысла нет.
- End-to-end 0.8B, 529 токенов, один и тот же стенд (`KLLM_GBATCH_B`):
  B=2 — 31.6, B=4 — 33.9, B=6 — 40.6, B=7 — **41.4 tok/s**. Это +31% к
  прежним 31.6 при неизменном decode; на 925 токенах — 40.5 против 25.8 у
  пошагового пути. `KLLM_GBATCH_B=N` ограничивает ширину GPU-батча для
  A/B; `KLLM_PREFILL_NOBATCH=1` по-прежнему включает пошаговый путь.
- Приёмка: `tests/test_gemv_b` B=6 (q4k/q5k/q6k vs single-row) — cos в
  пределах 1.4e-7…3.1e-7, `vs_cpu` 7e-6…1e-5; `test_prefill_hyb` — все
  полные длины `cos=1.0`, старый prefix-fail (il0=12) не изменился;
  `make lint` — 148 ядер, 0 ошибок (позже плитка добавила ещё 3, всего 151).

### 1.2.1a Батч GDN/attention-операций — ГОТОВО

- После smem-плитки профиль сместился: proj_gemv 49%, gdn_ops 38%,
  ffn_down 11%. Узкое место — не арифметика, а число запусков: на каждый
  токен чанка приходилось пять отдельных ядер (`conv_silu`, `gdn_prep`,
  два `l2norm`, `gdn`, `gated_rmsnorm`), каждое с полным sync-хвостом.
- Теперь на чанк — по одному запуску. `conv_silu` и `gdn` крутят цикл по
  токенам внутри ядра: состояние свёртки и рекуррентное состояние GDN
  обновляются строго по порядку позиций, поэтому результат совпадает с
  пошаговым побитово. `gdn_prep`, `l2norm_heads`, `gated_rmsnorm` не
  stateful и берут токен из `%ctaid.y`, буферы — из `stride`-параметров.
- Публичные обёртки (`gpu_ops_*`) остались с прежней сигнатурой и вызывают
  `_n`-вариант с `ntok=1, stride=0`; пошаговый decode не меняется.
- Эффект: 529 токенов 38.1 → **39.0 tok/s**, 925 — 36.8 → 37.6, B=2 —
  31.6 → 32.0. На 4B (40 токенов) — 2.38 tok/s без регрессий.
- Состояние GDN тоже переехало в регистры: токены чанка и так идут в одном
  потоке по порядку, поэтому строка состояния (KD float на warp) грузится
  один раз до цикла и пишется один раз после, а не на каждый токен. Это
  убрало 5/6 трафика состояния: микробенч 6 токенов 1.50 → 1.09 мс, prefill
  **41.4 tok/s** на 529 и 40.5 на 925. `test_prefill_hyb` — снова `cos=1.0`,
  стенд батч-vs-последовательные запуски — побитово.
- Адресация shared-плитки теперь `xs + 4*lane + imm` (один базовый регистр):
  микробенч q4k `ffn_gate` B=6 0.125 → 0.109 мс/ток, q5k `ssm_out` 0.091 →
  0.077. End-to-end это не изменило — целочисленная работа была спрятана за
  латентностью памяти, но инструкций меньше и регрессий нет.
- Приёмка: отдельный стенд сравнивает батч с N последовательными
  однотокенными запусками — `conv out/hist`, `gdn_prep`, `l2norm`,
  `gated_rmsnorm`, `gdn out/state` совпадают с точностью 0.0;
  `test_prefill_hyb` — снова все полные длины `cos=1.0`.

- Приёмка `tests/test_prefill_b` (5…201 токенов): cos ≥ 0.999999, top-1
  совпадает на всех длинах.
- Q8_0 использует `R=8`, поэтому batch-ядро — `gemv_b2_q8_R8W4.ptx`
  (`BCONFIGS` должен содержать `8:4`; при `B*R>8` генератор включает
  свёрнутый 2-цепочечный план аккумуляторов). На v64 (почти весь Q8_0)
  этого файла не было: `launch_b` молча возвращал ошибку, `BB.q/k/v`
  оставались нулями, и промпт уходил в KV как мусор — генерация выдавала
  `!!!!`. Теперь `gpu_gemv_b_dev` при отсутствии batch-ядра падает обратно
  на B построчных `gpu_gemv_dev` с предупреждением, а не в нули.
  Проверка на v64: `test_prefill_b` длины 5…201 — `cos=1.0, maxdiff=0.0`
  (batch и `KLLM_PREFILL_NOBATCH` совпадают побитово). Это дефект общего
  B=2-пути, не `mat_split`/`upf_ba_split`.
- Регресс: `tests/test_gemv_b` теперь входит в `make test` и проверяет
  существование `gemv_b2_q8_R8W4.ptx` независимо от тензоров модели
  (раньше отсутствие файла проходило как `skipped`, а сам тест в `make test`
  не запускался).
- Важно: батчинг даёт лишь ~1.1x на весь токен (attention и GDN остаются
  последовательными), поэтому спекулятивный decode по схеме MTP на этой
  карте не окупается: verify 2 токенов ≈ 0.9 стоимости двух обычных, плюс
  draft-проход с LM head. Решено не включать MTP.

### 1.2.1b Плиточный GEMM 64×64×32 — ГОТОВО

- `kernels/gemm_tile/` — отдельный пакет: `kernel.py` (геометрия и emit),
  `fmt_q4k.py` / `fmt_q5k.py` / `fmt_q6k.py` (только распаковка своего
  формата в shared), `ptx.py` (мелкий эмиттер и `decode_half`). CLI —
  `kernels/gen_gemm_tile.py <fmt> <out.ptx> [sm]`, `--list`.
- Один блок считает плитку 64 ряда весов × 64 токена за K-стадию 32
  значения: веса деквантуются в shared один раз и переиспользуются всеми
  колонками, активации грузятся один раз и переиспользуются всеми рядами.
  На поток — микротайл 4×4 (256 потоков), поэтому FMA стоит 0.5 `ld.shared`
  вместо одной. Один блок на SM.
- Shared-загрузки плитки векторизованы: строки весов/активаций выровнены
  (`WPAD=BK+2`, `XPAD=BN+2`, `.align 16`) и читаются `ld.shared.v2.f32` по
  2 K-шага за инструкцию. `regs=56`, `smem=17152`, результаты бит-в-бит
  совпали со скалярной версией; +1.5% к скорости.
- (scale,min) пакуются в один u32 на 32 значения ещё в `gpu_upload`
  (`sc | mn<<16`), плиточное ядро читает готовый u32 из `s_ptr`; отдельный
  декод масштабов в горячем цикле не нужен.
- `gemv_chunk` (`src/gpu_prefill.c`) для форматов с плиткой всегда запускает
  B=64 на весь `BB_CAP`, включая короткий хвост; для форматов без плитки
  остаётся нарезка по 7 со сдвигом указателей. `KLLM_GBATCH_B` по-прежнему
  ограничивает ширину для A/B.
- Замер (0.8B Q4_K_M, один и тот же стенд, лучшее из трёх): 529 токенов
  **41.4 → 58.0 tok/s**, 925 — **40.5 → 56.2**. Декант слоя в FP16-буфер
  как альтернатива отвергнут ранее: на ubatch 64 это ~31% трафика при
  24.6 ГБ/с.
- Профиль показал, что после плитки главным становится attention: на каждый
  токен чанка шёл отдельный запуск split-K decode (part + merge), а сам скан
  KV — 55–60% времени. Два исправления:
  - `gdn` scan (q8 KV-путь) переведён с `mul+add` на `fma.rn.f32`, а загрузки
    q/k/v — на `ld.global.v4.f32` / `st.global.v4.f32`;
  - prefill больше не декодирует по токену: `attn_decode_q8` получил
    `pos0/qstride/scstride/ostride`, grid.y — номер строки, `attn_ng` строк
    идут одним запуском (score-scratch ограничен 8 МБ). Сначала пишутся все
    KV-строки чанка, затем одним запуском читаются причинные префиксы.
    Короткие чанки (`nb < kv_nchunk`) остаются на split-K, где параллелизма
    больше.
- Итог: 529 токенов **58.0 → 85.0 tok/s**, 925 — **56.2 → 81.1**. Это уже
  выше 70 tok/s Vulkan-бэкенда llama.cpp при том же ctx≈2048.
- Найден и исправлен баг плитки: compute читал веса по абсолютному ряду
  `%r4` вместо локального `%r2` (`mad %r40, %r2, 132`), из-за чего блоки
  >0 уходили за пределы shared-плитки и роняли ядро. После фикса
  `test_gemv_b <model> 64` — 3 конфига, 0 ошибок, Q4_K/Q5_K/Q6_K `vs_cpu`
  6.7e-6 / 8.3e-6 / 1.05e-5; `test_prefill_b` 17/64/130 — cos ≥ 0.999996;
  `test_prefill_hyb` — все полные длины `cos=1.0`.
- Модульность forward-пути: `src/forward_gpu.c` теперь только публичные
  входы и профиль, `gpu_decode.c` — однотокенный граф, `gpu_prefill.c` —
  чанки и scratch, `gpu_gdn.c` / `gpu_attn.c` — две ветки слоя, общие для
  decode и prefill; общий заголовок `src/forward_gpu_internal.h`.
- Целевой `sm_` больше не захардкожен: `tools/detect_sm.py` через
  ctypes/libcuda читает major/minor (`cuDeviceGetAttribute`), Makefile
  подставляет результат в `SM`, `KLLM_SM=...` имеет приоритет, при
  отсутствии драйвера — `30`.

### 1.2.2 Батч на CPU и hybrid prefill — ГОТОВО

- `qf_gemv_cpu_b` (`src/qfmt.c`): B строк активаций за один проход по весам.
  Блок весов читается/распаковывается один раз на B токенов; каждая строка
  квантуется в int8 (`quant8_row`) и считается `row_dot8_b`. Пул потоков
  делит строки выхода так же, как одиночный путь (поле `B` в пуле). Точный
  int16-эталон остаётся `qf_gemv_cpu_ref`; `qf_gemv_cpu` не тронут.
- `tests/test_gemv_cpu_b`: на реальных Q4_K/Q5_K/Q6_K/Q8_0/F32 тензорах
  батч совпадает с B независимыми `qf_gemv_cpu` (rel = 0.0, побитово);
  микробенч на тензор даёт 1.0–1.2x (веса — тот же bandwidth-потолок),
  основной выигрыш — конец-в-конец (ниже). Тест в `make test`.
- `qw_forward_cpu_part_batch` (`src/forward_cpu.c`): проекции префиксных
  слоёв считаются батчем, а последовательные части (conv-кольцо, delta-net
  scan, KV append/attention) идут по токенам в порядке позиций, поэтому
  состояние идентично B=1. Отдельный тест на 16 токенах, il0=12: rel=0.0.
- `BB_CAP` теперь 7 (см. §1.2.1). Q8 B=4 требует R*B>16 (292 регистра на
  sm_30), поэтому Q8 B=4 собран как `gemv_b4_q8_R4W4.ptx`; B=3/5/6 для Q8
  не генерятся и штатно падают на построчные запуски. `launch_b` помнит
  фактический tile (`g_Rb/g_Wb`), а не только дефолтный `g_R` (Q8 = 8).
- `rt_prefill` использует батч и в hybrid-, и в чисто-CPU-пути; чанк
  `KLLM_PREFILL_B=1..4` (по умолчанию 4), аварийный пошаговый —
  `KLLM_CPU_PART_NOBATCH=1` + `KLLM_PREFILL_NOBATCH=1`.
- Замер prefill (промпт ~110 токенов, A/B, 2 прогона):

  | путь | батч | поштучно | |
  |---|---|---|---|
  | f32 20/24 hybrid | 13.0 tok/s | 7.5 | ×1.73 |
  | v64 12/24 hybrid | 21.9 | 13.1 | ×1.67 |
  | v64 полный CPU | 11.1 | 8.8 | ×1.26 |
  | v64 полный GPU | 25.2 | 26.8 | B=2 чуть медленнее no-batch на коротком промпте |

  Генерация greedy побитово совпадает с пошаговым путём на f32 20/24 и
  v64 12/24 (md5 ответа), `test_prefill_b`/`test_offload` зелёные.
- Hybrid-снапшоты: `RtSnap` хранит отдельно состояние GPU-suffix и
  CPU-префикса (`crec`/`ckv`, через `qw_state_layer_bytes`/
  `qw_state_copy_out/in`, не заглядывая в layout `QwState`). `rt_snapshot`
  больше не отключается при `il0>0`; `rt_restore` сверяет `snap->il0` с
  текущим. `KLLM_GPU_LAYERS=12 ./tests/test_snapshot` на 0.8B и v64:
  3 длины, 0 падений (restore pos и cos в норме).

### 1.2.3 mmap-загрузчик — ГОТОВО

- `gguf_open` больше не копирует файл в `malloc`: `open`+`mmap(PROT_READ,
  MAP_PRIVATE)`, `gguf_close` делает `munmap` (при неудаче mmap —
  прежний `fread`-fallback). Веса и метаданные читаются из отображения;
  ядро может вытеснять чистые страницы под давлением, а пик RAM не
  удваивается на больших f32-моделях.
- `GgufFile.mmapped` отличает mmap от malloc в `gguf_close`.
- Проверка: `test_fmt` на 0.8B (все 32 тензора OK), `make test` зелёный,
  `make lint` 130/130.

- Формат-зависимый GPU-батч: Q4/Q5/Q6 (R=4) выигрывают от B=2, а Q8
  (R=8, B*R=16 сворачивает аккумуляторы) на полном GPU медленнее поштучного.
  `gpu_batch_profitable()` смотрит на доминирующий формат FFN и отключает
  батч для Q8-моделей (`KLLM_GBATCH=1/0` — форс). Hybrid-суффикс батчится
  всегда: поштучный suffix на 12 слоях даёт 13.5 против 23.7 tok/s.
  Замер: 0.8B полный GPU 32.0 (батч) vs 28.2; v64 полный 26.1 (поштучно)
  vs 24.9 (батч); v64 12/24 hybrid 23.7 vs 16.7 без GPU-батча.

### 1.2.4 Упаковка — ГОТОВО

- `make dist` собирает self-contained tarball `kepler-llm-YYYYMMDD.tar.gz`:
  `bin/{kepler,chat,serve,engine,tokenize}` + `kernels/*.ptx` + `docs/` +
  `README.md`. Раскладка `bin/../kernels` совпадает с поиском
  `kllm_kernels_dir`, поэтому распакованный архив работает без сборки.
- Проверено: распакованный `bin/kepler info` и `bin/chat --greedy` на 0.8B
  идут через GPU (kernels найдены), tar ≈1.7 МБ.
- `make install` по-прежнему ставит симлинк `~/.local/bin/kepler`
  (`/proc/self/exe` разрешается в реальный бинарь, `../kernels` на месте).

### 1.2.5 Qwen3.5-4B: GDN rep=2 и hybrid-suffix — ГОТОВО

- `ssm_beta_alpha` при `ssm_n_group < ssm_dt_rank` (4B: 16 key / 32 value
  heads, `rep=2`) читались с группировкой по key-head. Layout строк
  `[b0,a0,b1,a1,...]`, поэтому `beta[v]=ba[2v]`, `alpha[v]=ba[2v+1]`
  (`src/forward_cpu.c`). До правки CPU-форвард 4B давал cos≈0.76 к llama.cpp.
- Key-head для value-head считается как `v_head % nkgroup` (порядок ggml),
  а не `v_head / rep`; исправлено в CPU и в GDN PTX-ядре
  (`kernels/gen_ops.py`, `rem.u32`).
- Per-token attention scratch: `wq` пишет q+gate = `2*H*D` значений. На 4B
  это ровно `CD=8192`, а K/V дописывались сразу за ним — за пределами
  `d_qkv`, в `d_z`. Пока не хватало слоёв/контекста, затирание было
  безобидным; на 14 слоях и части ctx оно давало мусор. K/V вынесены в
  отдельные `d_k`/`d_v` (`src/forward_gpu.c`, `src/gpu_model.c`).
- В f16/q8 decode строка score-буфера индексировалась номером варпа, а не
  головы; при `n_head>8` два блока писали в одни строки. Заменено на
  глобальный номер головы (`%r10`).
- Проверка: CPU-форвард 4B совпал с llama.cpp (`test_logits` cos=0.99932),
  hybrid 4B на ctx 448/480 даёт те же logits, что и полный CPU (cos≈0.995,
  top-1 совпадает), `chat` печатает ` Paris.`. `test_offload` на 0.8B
  зелёный; на 4B top-1 на случайных токенах иногда расходится при
  cos≈0.995 — это накопление округлений CPU-префикса, не структурный баг.
- Батч шире B=2 по-прежнему не выигрывает: на 0.8B B=4 даёт 13–20 tok/s
  (лучший вариант R=2/W=4) против 29.4 у B=2; B=2 R/W-перебор тоже не
  улучшает (R4W4 — лучший).

### 1.2.6 Приоритетный офлоад: attention на GPU, FFN по остатку — ГОТОВО

- Когда модель не влезает в VRAM целиком, `rt_new` больше не переходит
  сразу к непрерывному суффиксу слоёв. Сначала считается «приоритетная»
  раскладка: attention/GDN/norm каждого слоя (плюс его KV/state) остаются
  на GPU, а FFN-матрицы кладутся по остатку VRAM. FFN слоёв, для которых
  места не хватило, досчитывает CPU.
- Точные байты берутся из `qw_gpu_layer_core_bytes`/`qw_gpu_layer_ffn_bytes`
  (та же раскладка, что у `gpu_upload`), а не из среднего по GGUF.
- CPU-FFN работает на уже посчитанном residual: hidden state скачивается,
  пост-attention RMSNorm и три GEMV идут на хосте, результат уходит назад
  в `d_x`. Графы CUDA при этом отключаются (внутри цепочки появляются
  host-round-trip). Батчевый prefill в таком режиме откатывается на
  пошаговый путь, чтобы не смешивать батч с CPU-слоями.
- Планировщик сравнивает два варианта по объёму весов, остающихся на
  хосте, и выбирает суффикс, если приоритетная раскладка не даёт хотя бы
  10% выигрыша. На 4B при ctx 448: core=1530 MB против suffix=1545 MB,
  поэтому остаётся проверенный суффикс (14 слоёв на GPU, 2.3 tok/s);
  приоритетный вариант без FFN дал бы 1.8 tok/s.
- Замер на 2B при ctx 131072: приоритетная раскладка держит все 24 слоя
  attention на GPU и 13/24 FFN, decode 7.0 tok/s (чтение 7.2), тогда как
  суффикс из 18 слоёв даёт 7.1 decode и 10.0 чтения. То есть режим имеет
  смысл там, где важнее сохранить запрошенный контекст и не отдавать
  attention на CPU; на коротком ctx суффикс остаётся быстрее.
- Корректность: на 0.8B при половине FFN на CPU cos к полному CPU
  0.9985 против 0.9987 у полностью GPU-пути (разница — округления
  CPU-GEMV, top-1 совпадает). `make test` на 0.8B зелёный.
- `KLLM_GPU_CORE_OFF=1` выключает приоритетную раскладку, `KLLM_DBG_PLAN=1`
  печатает байты обоих вариантов.

## 1.1 KV-кэш: q8/q4 + split-K — ГОТОВО

- Ядра: `attn_prep_q8`, `attn_decode_q8`, `attn_decode_part_q8` (split-K),
  `attn_merge_q8` в `kernels/ops.ptx`. f16-путь (`attn_prep`/`attn_decode`)
  остаётся.
- Выбор: `kv_k`/`kv_v` (`f16|q8_0|q4_0`, K не ниже q8) в конфиге или
  `KLLM_KV_K`/`KLLM_KV_V` (0/1/2). `KLLM_KV_NOSPLIT=1` — аварийный
  последовательный путь.
- Split-K: блок = 128 ключей × 8 голов, частичные `(m,l,out)` в
  `d_apart`/`d_aml`, затем online-merge. 40k: ~19.7 мс/слой против ~1.6 с
  последовательно (~5x). 512 ключей пробовали — хуже (shared 16 КБ, 3 блока/SM).
- Найдены и исправлены три бага split-K:
  1. merge складывал уже нормированные частичные без веса `l` — хвостовой
     чанк из 1 токена получал вес ~chunk раз больше нужного;
  2. в V-цикле q8-веса умножались на `vscale` по локальному индексу вместо
     абсолютного `t0+t` — ломались все чанки кроме нулевого;
  3. в `attn_prep_q8` не было `bar.sync` между записью per-block scale и
     циклом упаковки q4 V, который перечитывает эти scale из global:
     поток `t` читал scale блока `t/16`, записанный другим варпом, и
     получал scale предыдущего токена. Из-за гонки q4 V выдавал мусор
     (~cos −0.09 при чанках), а `KLLM_PREFILL_NOBATCH`/`KLLM_KV_NOSPLIT`
     маскировали симптом. После барьера q4 проходит `test_snapshot`
     (A/B cos 1.0, ref/A 1.0) и одиночные prefill-пути.
- Раскладка — не 34-байтовые блоки, а отдельные массивы:
  `kc[pos*nkv*hd + kvh*hd + i]` (s8), `ks[pos*nkv + kvh]` (f32);
  q8 V — как `kc`, q4 V — `u8[pos*(nkv*hd/2) + kvh*(hd/2) + i/2]`,
  а `vs` для q4 — отдельный f32 на каждый 32-блочный блок:
  `vs[(t*nkv + kvh)*nb + block]`, `nb = hd/32`. Так тест и CPU-эталон
  квантуют по 32 значения, `kernel/q4-limit = 1.000000`.
- Ещё исправлено в non-split `attn_decode_q8`: цикл K писал смещение в
  `%rd8`, который держит базу V-кэша (V-ветка получала адрес-смещение →
  `700`); и база `ks` уже содержала `kvh*4`, а индекс добавлял `kvh`
  повторно. Оба бага видны только на `KLLM_NOSPLIT`/`KLLM_KV_NOSPLIT`.
- f16-путь: `G->d_scores` не выделялся с тех пор, как q8-decode перестал
  его использовать, но `attn_decode` пишет туда строку на голову. На
  реальном прогоне это давало `CUDA_ERROR_ILLEGAL_ADDRESS` (700) уже на
  prefill; буфер `n_head*max_t*4` снова выделяется в `gpu_model.c`.
- Приёмка `tests/test_attn_q8` (длины 1…40960): q8/f16 ≥ 0.9998,
  q4/f16 ≈ 0.9975, kernel/q4-limit ≥ 0.9998. Порог в тесте 0.9998.
  Замер на 40960: q8/f16 = 0.999993, q4/f16 = 0.997704.
- Квантованный KV дискретен: изменение f32 K/V на 1e-7 может перейти
  границу int8-округления, поэтому результаты двух разбиений prefill на
  вызовы расходятся сильнее, чем f16. `test_snapshot`/`test_prefill_b`
  теперь выбирают порог по формату KV (`f16` строгий, `q8`/`q4`
  мягче); точность восстановления снапшота (A/B) как и раньше обязана
  быть 1.0. `make test` идёт на дефолтном q8/q8 и зелёный.
- Приёмка `tests/test_attn_q8` (длины 1…40960): q8/f16 ≥ 0.9998,
  q4/f16 ≈ 0.9975, kernel/q4-limit ≥ 0.9998. Порог в тесте 0.9998.
- VRAM 0.8B ctx 40960: f16 1157 МБ / свободно 46; q8/q8 921/282; q8/q4 874/329.
- **q4 V — честные 4 бита**: SNR ≈ 19.7 дБ на реальных V, cos q4/f16
  ≈ 0.9975 на длинах 511…2048. После фикса барьера генерация читаемая,
  но запас точности меньше, чем у q8, поэтому дефолт — q8/q8;
  q4 — явная опция ради ~47 МБ на 40k. На реальном entity-промпте
  (414 токенов) logits q8/q4: cos 0.9935, top-1 совпадает.

## 1.4 Кэш префикса: снапшоты состояния — ГОТОВО

- API (`include/runtime.h`, `src/runtime.c`): `rt_lcp` (длина общего
  префикса с живой историей), `rt_snapshot` (снять состояние),
  `rt_snapshot_match` (сколько токенов промпта покрывает снапшот),
  `rt_restore` (восстановить и продолжить prefill с `len`).
- Снапшот = KV-строки `[0,P)` каждого full-слоя (token-major, с учётом
  f16/q8/q4 V) + матрица GDN и conv-ring каждого рекуррентного слоя +
  история токенов. Всё в host RAM: ~19.3 МБ рекуррентного состояния плюс
  ~12.3 КБ/токен для q8/q8; H=800 — около 29 МБ.
- `tools/serve.c`: `SNAP_MAX 4`, `SNAP_MIN 8`, LRU. Если снапшот matching —
  `rt_restore`, иначе prefill идёт с нуля; на второй строке prefill
  останавливается на `lcp`, чтобы снять снапшот, дальше строки стартуют
  с него. Снапшоты освобождаются при выходе.
- Цена: save 29–30.5 мс, restore 9.4–11.4 мс.
- Замеры `/tmp/opencode/sbench` (H=800, T=120, q8/q8): холодный запрос
  30.4 с → 4.04 с с снапшотом, **7.4–7.5x**. Живой HTTP (промпт 532
  токена, шапка ~512): prefill 17.5 с → 0.62–0.72 с; greedy-выход
  cold и restore совпадает побайтно (`r2==r3`, `r4==r5`), cos ≈ 1.0.
- Приёмка `tests/test_snapshot` (H=24/80/200, T=17): cold vs restore,
  cos A/B = 1.0, top-1 совпадает; проверяется и `rt_lcp`/`rt_snapshot_match`.
  ref/A и ref/B сравнивают один длинный prefill с двумя короткими, поэтому
  для f16 порог 0.999999, а для квантованного KV — 0.9999 (дискретность
  int8; на q8 сейчас 0.99996…0.99999, на q4 1.0). Тест входит в `make test`.
- Реальность `loople-entity`: промпт ~683–888 токенов, но медианный LCP
  соседних строк ~69 символов (~27 токенов). На таком общем хвосте
  выигрыша нет (~1.0x); 3–5x появляется только с большой общей шапкой
  (system prompt + few-shot), а не с текущим «Ты редактор новостей.».

## 2. Сделано в этой сессии: токенизатор — ГОТОВ

Подробности — `docs/tokenizer.md`. Итог:

- `src/tokenizer.c`, `include/tokenizer.h`, `tools/tokenize.c`.
- `tools/gen_unicode.py` воспроизводит `include/unicode_flags.h`
  (Unicode 16.0.0, 1517 диапазонов; значащие биты 1/2/4/8 совпадают
  с проверенной таблицей, бит 16 — информационный).
- Паритет с `llama-tokenize`: **45/45 кейсов точно**, полный корпус
  (`--rawfile`) 263/263 id. Включает ru/en/CJK/код/emoji/спецтокены.
- Исправленные баги:
  1. `decode_bl` не завершал строку NUL → хэш и `tok_id` читали мусор
     (отсюда «229k merges skipped» и меняющееся число между сборками).
  2. `gguf_u32()` возвращает 0 при успехе, а не 1 → eos был `-1`.
     Теперь eos=248046, bos=-1, add_bos=0.
  3. После фиксов merges не пропускаются (0 skipped).
- `tools/tokenize`: `--ids`, `--file` (построчно, ids в строку),
  `--rawfile` (весь файл, ids в JSON-массиве), печать eos/bos/unk/vocab.

### Важно про оракул

`llama-tokenize` по умолчанию **раскрывает escape-последовательности**
входа (`\n` → перевод строки, `\\` → `\`). Для сверки токенизатора
использовать `--no-escape`, иначе будут ложные расхождения на литеральных
`\n`/`\\`.

## 3. Следующий слой: сэмплер → runtime → CLI → HTTP

Слой реализован: `src/sampler.c` (+`tests/test_sampler`), `src/runtime.c`,
`tools/chat`, `tools/serve`. Ниже — спецификация, оставленная как справка.

Статус приёмки:
- sampler: 10/10 проверок (greedy=argmax, penalty, top-k/p, min-p,
  softmax 3:1, детерминизм, NaN/пустой вход).
- runtime: greedy GPU и CPU дали одинаковые 31 id на
  `"Hello, world! Привет, мир! 123"`, стоп по eos=248046.
- chat CLI: `--greedy/--temp/--think/--sys/--raw/--stats/--ids`, GPU ~49 мс/ток.
- serve (порт по умолчанию 11435): `/api/version`, `/api/tags`, `/api/ps`,
  `/api/generate`, `/api/chat`; stream и non-stream проверены. 11434 на
  машине занят другим Ollama, поэтому дефолт смещён на 11435.
- Prefix cache MVP: `rt_reusable_prefix` + serve не делает `rt_reset` в
  начале запроса, если промпт продолжает живое состояние. Ответ содержит
  `cached_tokens`; для независимых строк нужны checkpoint'ы GDN.
- CPU-путь многопоточный (`qf_gemv_cpu` pool, `KLLM_THREADS`, config
  `threads`): 1→4 потока дают ~2× на 0.8B CPU.
- 2B Q4_0: `ssm_alpha/ssm_beta` лежат квантованными — GPU-путь теперь
  де-квантизует их (`upf_tensor`), модель снова на GPU (~10.6 tok/s).
- `kepler stop` будит генерацию: serve проверяет `g_done` в prefill/decode,
  движок убивает ребёнка через 3 с, `kepler` подчищает осиротевшие процессы.
- `kepler info|ps|list --json`.
- `tools/engine` (`kepler start`): резидентный фронт на стабильном порту,
  грузит модель по имени из запроса через `tools/serve`, одна модель за
  раз, выгрузка по простою. `/api/tags|ps|version` отвечает без загрузки.

### 3.1 Новые файлы

```text
include/sampler.h   src/sampler.c
include/runtime.h   src/runtime.c
tools/chat.c        tools/serve.c
```

Makefile: добавить `src/sampler.c src/runtime.c` в `SRC_MODEL`,
`tools/chat tools/serve` в `BINS` (+ правила линковки с
`$(OBJ_MODEL) $(OBJ_CORE)`).

### 3.2 Сэмплер

```c
typedef struct {
    float temp;            // <= 0 => greedy (argmax после penalty)
    int   top_k;           // <= 0 => окно max(top_k,1024)
    float top_p;           // <= 0 или >= 1 => выключен
    float min_p;           // 0 => выключен
    float repeat_penalty;  // 1.0 => выключен
    int   repeat_last;     // окно истории, 64
    uint64_t seed;
} SampleParams;
void sp_defaults(SampleParams *p);
int  sp_sample(float *logits, int n, const int *hist, int n_hist,
               const SampleParams *p, uint64_t *rng);
```

Алгоритм (проверенная схема):

1. repetition penalty по последним `repeat_last` уникальным токенам:
   `v>0 ? v/penalty : v*penalty`.
2. Кандидаты — min-heap размера `cap = max(top_k, 1024, 256)` (не сортировать
   весь словарь 248k: qsort = ~20 мс/токен).
3. `temp<=0` → argmax (после penalty).
4. Иначе сортировка кандидатов по убыванию, softmax `exp((v-max)/temp)`.
5. `top_k`: обрезать до k; `min_p`: порог `min_p * p_max`;
   `top_p`: накопить до `top_p * total` включительно.
6. Ренормировка + выбор по `rng_f32 * sum`.
7. RNG — splitmix64 (детерминированный seed).

Замечание: температура не меняет top_p/min_p (отношения вероятностей
инвариантны), порядок применения не критичен.

### 3.3 Runtime

```c
typedef struct Runtime Runtime;
typedef struct { const char *role, *content; } ChatMsg;

Runtime *rt_new(const char *model_path, int n_ctx);   // n_ctx<=1 => auto/8192
void     rt_free(Runtime *rt);
int      rt_n_ctx(Runtime*); int rt_n_vocab(Runtime*); int rt_pos(Runtime*);
int      rt_gpu_active(Runtime*);
int      rt_eos(Runtime*);  int rt_is_eog(Runtime*, int id);
int      rt_encode(Runtime*, const char *text, int *ids, int max); // parse_special=1
int      rt_piece(Runtime*, int id, char *buf, int cap);
void     rt_reset(Runtime*);
int      rt_feed(Runtime*, int token);        // forward + push в историю
const float *rt_logits(Runtime*);
int      rt_sample(Runtime*, const SampleParams*);
int      rt_greedy(Runtime*);
int      rt_chat_prompt(Runtime*, const ChatMsg *msgs, int n,
                        char *out, size_t cap, int think);
```

Реализация:

- `gguf_open` → `tok_load` → `gguf_close` (токенизатор копирует строки).
- `qw_load(&rt->m, path)`, `qw_state_new(&rt->m, n_ctx)`,
  `qw_gpu_new(&rt->m, n_ctx)`. Если GPU вернул NULL — продолжить на CPU
  (`qw_forward`) и показать предупреждение; `rt_gpu_active()` = 0.
- `rt_feed`: `qw_forward_gpu(...)` (или `qw_forward` на CPU), затем
  `hist[n_hist++] = token; pos++`. Границы: `pos >= n_ctx` → -1.
- `rt_reset` — нужны новые функции (сейчас их нет):
  - `qw_state_reset(QwState*, const QwModel*)` в `forward_cpu.c`:
    `memset` всех `conv[il]` и `gdn[il]`, `n_past = 0`;
  - `qw_gpu_reset(QwGpu*, const QwModel*)` в `gpu_model.c`: занулить
    `g->gdn_state[il]` (`VH*KD*KD*4`) и `G->d_conv_state`
    (`(kernel-1)*CD*4`) через временный zero-буфер + `gpu_mem_h2d`.
  - Объявить оба в `include/forward.h` / `include/gpu_model.h`.
  - `rt_reset` вызывает оба + `pos=n_hist=0`.

### 3.4 Chat template (точные строки из GGUF)

Без tools и без картинок:

```text
<|im_start|>system\n{content}<|im_end|>\n        # если system есть
<|im_start|>user\n{content}<|im_end|>\n
<|im_start|>assistant\n{content}<|im_end|>\n      # прошлые ответы
<|im_start|>assistant\n                          # generation prompt
```

После generation prompt:
- `think=1`: `<think>\n`
- `think=0`: `<think>\n\n</think>\n\n`

EOS модели = 248046 (`<|im_end|>`), add_bos=0 — BOS не добавлять.
Спецтокены в промпте кодировать с `parse_special=1`.

### 3.5 CLI `tools/chat`

Флаги: `-p/--prompt`, `--sys`, `--raw` (без шаблона), `--think`,
`--greedy`, `--temp`, `--top-k`, `--top-p`, `--min-p`, `--repeat-penalty`,
`--repeat-last`, `--seed`, `-n/--n-predict` (default **1024**), `--ctx`
(default 8192, `auto` = fit VRAM), `--stats`, `--no-stats`, `--repl`.

Без `-p` на TTY (или с `--repl`) — интерактивный REPL в стиле Ollama.
Состояние KV не пересобирается: каждый следующий ход докидывает только
`\n<|im_start|>user\n...<|im_end|>\n<|im_start|>assistant\n{think}`,
поэтому prefill на 2-м ходу маленький. `/sys` и `/reset` сбрасывают контекст.

Слэш-команды: `/n`, `/temp`, `/topk`, `/topp`, `/minp`, `/repeat`,
`/repeat-n`, `/seed`, `/think on|off`, `/greedy on|off`, `/raw on|off`,
`/sys <text>`, `/reset`, `/stats on|off`, `/help`, `/exit`.

После каждого ответа в stderr:
`[stats] read: N tok / ms (tok/s) | decode: M tok / ms (tok/s) |
 cache: pos/ctx (%, MB) | total s` + время первого токена и backend.
Размер кеша — `rt_kv_bytes_per_token()` (K+V только в full-attention слоях).

### 3.6 HTTP `tools/serve` (Ollama-совместимый минимум)

Эндпоинты:

- `GET /api/version` → `{"version":"0.0.1"}`
- `GET /api/tags` → список моделей (имя из env/аргумента)
- `GET /api/ps` → пустой/текущая модель
- `POST /api/generate` → `{model,prompt,system,stream,think,options,raw}`
- `POST /api/chat` → `{model,messages:[{role,content}],stream,think,options}`
- `GET /v1/models` → OpenAI-список моделей
- `POST /v1/chat/completions` → OpenAI chat (SSE при `stream:true`), поля
  `max_tokens`, `response_format:{"type":"json_object"}`, `stop`
- `format:"json"` в `/api/generate|chat` — принудительный валидный JSON

`options`: `temperature`, `top_k`, `top_p`, `min_p`, `repeat_penalty`,
`repeat_last_n`, `seed`, `num_predict`, `stop`, `num_ctx`.

Ответ (stream=true) — NDJSON по строке на чанк:

```json
{"model":"...","created_at":"...","response":"текст","done":false}
{"model":"...","created_at":"...","response":"","done":true,
 "done_reason":"stop","eval_count":N,"eval_duration":ns,
 "prompt_eval_count":M,"prompt_eval_duration":ns}
```

`stream=false` — один JSON с полным `response`. `/api/chat` дополнительно
отдаёт `message:{role:"assistant",content:"..."}`.
Остановка: EOS, `num_predict`, заполнение `n_ctx`, любая строка из `stop`.
JSON-парсер — минимальный (одно поле за раз; без внешних зависимостей),
экранирование строк обязательно.

Порядок работ: sampler → runtime (+reset) → `tools/chat` → HTTP.
Приёмка каждого шага: greedy-последовательность совпадает с CPU-эталоном
на 32–64 токенах, затем sampling smoke, затем tok/s.


### 3.7 Конфиг, планировщик памяти и CLI `kepler`

`src/config.c` (`include/config.h`) — парсер `kepler.conf` и планировщик
VRAM. Читает только заголовок GGUF: weights = `file - data_start`, KV =
`2*n_attn*n_head_kv*head_dim*ctx*kv_elem`, state (recurrent + conv),
scratch, reserve; сравнивает с `cuMemGetInfo` (`gpu_mem_info` в `gpu.c`).
Архитектуры кроме qwen35 помечаются как неподдерживаемые.

`tools/kepler` — одна команда: `list | info | run | chat | ps | stop |
config`. `run` на TTY показывает меню моделей, поднимает `tools/serve`
на свободном порту, пишет `~/.local/share/kepler/runs/<name>.json/.log`.
`stop <name|all>` — SIGTERM, через 3 с SIGKILL. `chat` — exec в `tools/chat`.
`make install` ставит симлинк `~/.local/bin/kepler`; PTX-каталог
резолвится от `/proc/self/exe`, так что запуск из любого cwd работает.

Приоритет настроек: CLI-флаги > `KLLM_*` env > `kepler.conf`
(`$KEPLER_CONFIG`, `./kepler.conf`, `~/.config/kepler/kepler.conf`).

Подробности и roadmap (офлоад, flash attention, сжатие KV, аудио/фото,
классификатор): `docs/kepler-cli.md`.

Ограничение: повторный `rt_new` в том же процессе ломает GPU-путь
(второй CUDA-контекст). Поэтому `/model` и `/ctx` в чате делают `execv`
себя же с новыми аргументами; stdin переведён в `_IONBF`, чтобы буфер
ввода не терялся при exec.

## 4. Грабли, которые уже стоили времени

- `llama-tokenize` и `common_params` раскрывают `\n`/`\\` в промпте:
  для сверки только `--no-escape`.
- `gguf_u32(g,key,&v)`: успех = 0 (не 1). Ловушка для всех новых ключей.
- Строки, которые хэшируются как C-строки, обязаны быть NUL-terminated.
- `K_M` модель: Q4_K 209.4 МБ (32.7%), Q5_K 40.5 (6.3%), Q6_K 388.7 (60.7%);
  Q8_0 в этой модели нет. Вес head/tok_embd 272.8 МБ — обычно Q6_K (tied).
- Резидентная память: weights 640.5 МБ + GDN state 36.0 + conv ring 2.5 +
  KV 23.4 МБ/1k в f16 (~11.7 МБ/1k в q8_0); при ctx 8192 с q8_0 ≈ 773 МБ.
  На GT 740M (2 ГБ) влезает с большим запасом; `n_ctx` по умолчанию 8192,
  `auto` — максимальный контекст под свободную VRAM с резервом и 5% запасом.
- B=2: Q6_K 1.55–1.63×, Q5_K ~1.68×, Q4_K 1.0×; B=4 хуже.
  Полезен для параллельных запросов и prefill, не для одиночного decode.
- MTP отложен: окупается при acceptance ≥ ~28–58%; стоп-критерий < 50%.
- Kepler-ловушки PTX — `docs/ptx-kepler.md` (cvt.f32.f16 = 218,
  субнормали fp16 — данные, shfl.sync маска, `.extern .shared` и т.д.).

## 1.5 Чат: обычный диалог и режим мышления (think)

### Сделано (2026-12-02)

- `rt_chat_prompt` (`src/runtime.c`): открывающий think-тег теперь пишется
  целиком (`\x3cthink\x3e`), как в GGUF-шаблоне модели. Раньше не хватало
  закрывающей скобки, модель дорисовывала её и выдавала битую последовательность
  тегов + короткий ответ.
- `think=false` (по умолчанию): шаблон даёт пустой блок
  `\x3cthink\x3e\n\n\x3c/think\x3e\n\n`, модель отвечает сразу. Проверено в
  `tools/chat`: обычный диалог чистый, тегов в ответе нет.
- `tools/serve.c`: каркас разделения рассуждения и ответа — `ThinkSplit`,
  `think_feed`, `sink_think`/`sink_content`, `split_think`; `ndjson_chunk`
  умеет поля `content` и `thinking` (Ollama-совместимо) в стриме и без него.
- При `think=true` задумано: всё до закрывающего think-тега идёт в `thinking`,
  всё после — в `content`. OpenAI-совместимый чат поле `thinking` не получает.
- `make -s`, `make test`, `lint_ptx` — зелёные.

### Доработка (2026-12-02): think-разделение — ГОТОВО

- `src/think.c` / `include/think.h`: `think_is_open`, `think_is_close`
  (7/8 байт), `think_split_final_ex`, `think_strip_history`. В C-коде теги
  только hex-экранированием.
- `think_feed` в `tools/serve.c`: мёртвая проверка `len == 9` и дубли
  комментариев убраны; стрим режет рассуждение и ответ по 8-байтному
  закрывающему тегу.
- Non-stream: `split_think(resp, think, ...)`. При `think=true` без
  закрывающего тега весь текст считается рассуждением, `content` пуст —
  так же, как в стриме. Открывающий тег, если попал в сгенерированный
  текст, из `thinking` вырезается.
- `rt_chat_prompt`: рассуждение вычищается только у assistant-сообщений
  (`think_strip_history`), текст user не трогается.
- `tools/chat.c`: при `think=true` рассуждение идёт в stderr; в stdout и в
  историю попадает только финальный ответ.
- Приёмка: `tests/test_think` — 18/18 (длины тегов, сплит с тегами, без
  тегов, assume_open, два блока в истории, незакрытый блок, NULL).
  `make -s` и полный `make test` — зелёные.

### Итог (реализовано)

- Все пункты §1.5 закрыты: общий модуль `src/think.c` + `include/think.h`
  (теги только hex-экранированием), длина закрывающего токена исправлена на 8,
  `split_think` delegates в `think_split_final`.
- `rt_chat_prompt` обрезает рассуждение в истории (`think_strip_history`):
  остаётся текст после последнего закрывающего тега; при незакрытом теге
  отбрасывается весь хвост.
- `tools/chat.c` отделяет рассуждение: при `think=true` оно уходит в stderr,
  в stdout и в историю попадает только финальный ответ.
- `tools/serve.c`: `content`/`thinking` разделяются в стриме и без стрима;
  OpenAI-совместимый чат по-прежнему получает только `content`.
- Fallback зафиксирован: если закрывающий тег не появился, весь текст считается
  ответом (`thinking` пуст).
- Новый тест `tests/test_think` (теги, split, история) входит в `make test`.
  `make -s`, `make test`, `lint_ptx` — зелёные. Чат без think даёт чистый ответ;
  с think в stdout только ответ, рассуждение в stderr.

## 1.7 Большой контекст, диагностика и сравнение с Ollama (2026-12-02)

### Контекст модели и auto-fit

- `src/model.c` читает `qwen35.context_length` в `QwHparams.ctx_train`
  (у v64 и 0.8B — 262144). `rt_new` клампит запрошенный `n_ctx` по нему.
- `src/config.c` (`KcPlan`) теперь отдаёт `ctx_train` и `ctx_max_fit` —
  максимальный ctx, который влезает в свободную VRAM. `kepler info`
  печатает обе строки (`model: context_length …`, `fit: max ctx …`).
- Найден и исправлен двойной учёт K/V в планировщике: было
  `per = 2*n_full*kvh*ctx` и затем `*(kb+vb)`, то есть K и V считались
  дважды. Из-за этого max ctx занижался вдвое, а `kepler info` показывал
  24.4 МБ KV на 2048 вместо реальных 12.2 МБ. Теперь
  `kv_bytes = per*kb + per*vb` при `per = n_full*kvh*ctx`.
- `rt_kv_bytes_per_token` учитывает формат KV (`KLLM_KV_K/V`), а не всегда
  считает f16.
- Если запрошенный ctx не влезает, `rt_new` больше не падает в CPU:
  он пересчитывает `ctx_max_fit` (с 5% запасом, до 5 попыток) и поднимает
  GPU с уменьшенным ctx, печатая `ctx N does not fit VRAM; using M on GPU`.
  `kepler run/chat` делает то же до запуска (`--ctx` урезается заранее).
- Замер v64 (q8 KV, GT 740M 2 ГБ): `ctx 262144` → 173852 на GPU;
  `ctx 200000` поднимается как есть; `ctx 8192` prefill побитово совпадает
  с sequential (`test_prefill_b`, `cos=1.0`, `maxdiff=0.0`).

### `kepler doctor`

Новая команда (алиас `diag`): ядра CPU и число потоков CPU-пути
(`KLLM_THREADS`); RAM; GPU/VRAM; веса/слои; `context_length`; `ctx_max_fit`;
KV в КБ/токен и МБ на выбранный ctx; разбивка VRAM; прогноз backend
(GPU / GPU+CPU partial / CPU / GPU с auto-fit) и явные WARN. Пример:
`kepler doctor <model> --ctx 262144 [--n-gpu-layers N]`.

### Частичный оффлоад GPU+CPU

Раньше движок был «всё или ничего»: если модель+KV не влезала в VRAM,
`rt_new` падал в однопоточный CPU. Теперь есть слой-разрез:

- `qw_gpu_new_layers(m, ctx, il0)` держит на GPU только суффикс слоёв
  `[il0, n_layer)`; `QwGpu.il0` — первый GPU-слой.
- `qw_forward_cpu_part()` прогоняет первые `il0` слоёв на CPU и отдаёт
  hidden state; `qw_forward_gpu_suffix{,_prefill,_greedy}()` принимают его
  по H2D и доделывают суффикс + LM head. `qw_forward_cpu_part` больше не
  нормирует и не считает head, иначе состояния двух путей разошлись бы.
- `rt_feed`/`rt_prefill` выбирают путь по `rt->g && rt->il0`; снапшоты
  (reusable prefix) для partial отключены — состояние CPU-слоёв в них не
  попадает.
- CLI: `--n-gpu-layers/-ngl N` у `kepler chat/run/doctor/info`, `chat`,
  env `KLLM_GPU_LAYERS`. `0` = CPU, `>= n_layer` = весь GPU, `-1` (дефолт) =
  сначала весь GPU, иначе авто-суффикс.
- Авто-подбор (`pick_il0`) считает по планировщику, но резерв для partial
  урезан до 48 МБ: полный `reserve_mb=256` съедал 4 слоя. На f32-модели
  2.2 ГБ: было 16 слоёв (5.4 tok/s), стало 20 (6.9 tok/s). Если реальная
  аллокация всё же не влезает, `rt_new` увеличивает `il0` по одному.
- F32/f16-веса теперь тоже едут на GPU: `kernels/gen_gemv_f32.py`
  (плотный dot по 128 float/итерацию), `gemv_f32_R*W*.ptx`, ветка
  `QF_F32` в `gpu_upload`. Раньше f32-модель молча уходила в CPU.
- Проверка: v64 q8 full GPU / `--n-gpu-layers 12` / CPU дают побайтово
  одинаковый greedy-текст (md5 совпал); f32 full/partial/CPU — тоже.
  `tests/test_offload` (в `make test`) гоняет 16 токенов CPU-эталоном и
  сплитом `il0=n_layer/2`, требует top-токен тот же и cosine ≥ 0.995
  (0.8B Q4_K_M 0.9985, v64 q8 0.9998).
- CUDA-графы требуют заметной VRAM. Если `gpu_capture_end` не смог
  инстанцировать граф, шаг теперь доигрывается eager-путём
  (`capture: ...; running eagerly`), а не `exit(1)`. Это позволяет вручную
  поставить 21/24 слоя f32-модели: 7.3 tok/s против 7.0 на 20 слоях
  (1982 МБ занято, свободно ~20 МБ). Авто-выбор оставляет 20 слоёв ради
  запаса под больший ctx.

### CPU GEMV: fused dot + SIMD (SSE4.1/SSSE3)

Было три проблемы подряд:

1. `qf_gemv_cpu` деквантовал каждую строку в float-буфер и только потом
   делал dot. Заменено на fused `row_dot_fused` (деквант+dot в одном
   проходе): 0.4 → 1.4 tok/s (4 потока), ×3.5.
2. `qf_half2float` вызывался на каждый 32-блочный scale (десятки миллионов
   раз за токен). Добавлен fp32-кэш scale-массивов (`scf`/`mnf`, строятся
   один раз на тензор) — 1.4 → 2.4 tok/s.
3. Чистый int16-SIMD путь (`_mm_madd_epi16`, 8 MAC/инструкция) недостаточно
   быстрый. Добавлен int8-путь на `_mm_maddubs_epi16` (16 MAC/инструкция):
   x квантуется в int8 на 32-блок, знаковые форматы (Q6_K/Q8_0) идут через
   `abs`/`sign` (без переполнения int16), строка копит float-вектор и
   горизонтально суммируется один раз в конце.

Итог на 0.8B Q4_K_M (i3-3217U, 2 физ. ядра / 4 HT): CPU decode
**0.4 → 6.8 tok/s** (4 потока, ×17), 0.2 → 4.7 tok/s (1 поток).
`KLLM_CPU_ACCURATE=1` включает точный int16-путь; тесты используют
`qf_gemv_cpu_ref` (тот же int16-эталон), поэтому GPU-проверки не ослабли.

Ещё +15% дала сборка с `-msse4.1 -mavx` (Makefile `ARCHFLAGS`): без неё
GCC держал `target("sse4.1")`-хелперы вне inline, и на каждый 32-блочный
шаг приходился вызов. Инструкции на 16 токенов: 34.3e9 → 27.8e9. Intel
Ivy Bridge не имеет AVX2/FMA, поэтому дальше расширять целочисленный
`maddubs` некуда; 256-битная упаковка двух блоков (AVX) выигрыша не дала.
Остаток отставания от Ollama CPU (10.1) — ~1.5×; на этой карте GPU-путь
всё равно быстрее (см. ниже), а CPU пригоден для интерактива.

### Сравнение с Ollama и llama.cpp (одна модель Q4_K_M, KV q8, ctx 2048, прогрев)

| метрика | kepler | Ollama | llama.cpp Vulkan `-b 128 -ub 64` |
|---|---|---|---|
| GPU decode, короткий ctx | 19.8 tok/s | 10.66 | 9.4–9.6 |
| GPU decode, ctx ~1k | 16.2 tok/s | 9.64 | 9.4 |
| GPU prefill ~1000 токенов | 28.4 tok/s | 7.0 | **61.4** |
| CPU decode (4 потока) | 6.8 tok/s | 10.1 | 8.1 |
| f32 2.2 ГБ, partial 20/24 | 6.9 tok/s | 5.5 | — |

Вывод: kepler быстрее Ollama на GPU по decode в 1.7–1.9x, а по prefill —
только против дефолтного `ubatch 512` (7.0). Вручную настроенный llama.cpp
(`-ub 64`) читает вдвое быстрее kepler (61.4 против 28.4), но генерирует
всё так же ~9.5 tok/s. То есть выигрыш движка — генерация ~2× при любом
конфиге; чтение упирается в B=2 prefill и является следующим шагом.

CPU-путь после fused dot + SSE4.1/SSSE3 int8 и `-msse4.1 -mavx`
подтянулся с ×0.04 до ×0.67 от Ollama (0.4 → 6.8 tok/s). На плотной
f32-модели, которая не влезает в 2 ГБ, частичный оффлоад даёт ×1.25 к
Ollama; авто-выбор ставит на GPU 20 из 24 слоёв (16 давали ×0.98).

## 1.6 Два бага в чате: ChatML и дефолты сэмплера (2026-12-03)

**Баг 1.** `rt_chat_prompt` писал специальные токены через
`"\x3c|im_start\x3e"`. В C `\x3e` — ровно два hex-символа, так что получалось
`<|im_start>` (без `|`), а жадный разбор `\x3c|im_start` схлопывался до `<`.
Модель видела битый ChatML; BPE при этом не давал OOV, поэтому сломанный
промпт тихо доезжал до модели. Симптомы: «сплошной текст», повторы и ответы
не по вопросу. Теперь пишется `"<|im_start|>"`, `"<|im_end|>"` и
`"<|im_start|>assistant\n"`; `dumpprompt` подтверждает 81 байт для «привет».

**Баг 2.** `sp_defaults` ставил `repeat_penalty = 1.1`, а llama.cpp/Ollama
дают 1.0. На сыром промпте `The capital of France is` llama.cpp выдаёт
` Paris.`, а мы с 1.1 — `the capital of the country of…`. Теперь дефолт 1.0
(`src/sampler.c`, `src/config.c`); 1.1 доступен флагом.

Побочно: в `tools/chat.c` строка `--raw` была склеена с `--repl` — исправлено.
И проверили, что все отличия batch/nobatch, GPU/CPU, split-K бит-в-бит
совпадают (селективный `--greedy` в chat слишком чувствителен — `--temp 0.01`
дал ту же ветку выводов).

Открытый вопрос: standalone `--raw` на v64 всё ещё расходится с Ollama на
части промптов (`2+2=` → `1…`). Не батч и не offload; подозрение на rope/
nextn-хед, разбирать отдельно.
