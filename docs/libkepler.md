# libkepler — черновик библиотеки

Статус: обсуждение. Ниже — границы, API и порядок работ; код ещё не менялся.

## Зачем

Сейчас `kepler-llm` — приложение: `tools/chat`, `tools/serve` и тесты сами
собирают `Runtime` из `runtime.h`. Этот API уже почти библиотечный
(`rt_new`, `rt_encode`, `rt_prefill`, `rt_sample`, `rt_snapshot`), но у него
две проблемы для встраивания:

1. Нет стабильной границы: заголовки `model.h`, `gpu_model.h`, `gpu.h`
   лежат рядом и тянут внутренние структуры.
2. `Runtime` — это одновременно модель и сессия. Второй чат в том же
   процессе не может переиспользовать веса.

## Что уже готово

- `include/runtime.h`: opaque `Runtime`, токенизация, prefill, сэмплер,
  snapshot/restore, chat-template, эмбеддинги.
- `include/sampler.h`: параметры и `sp_sample` без глобального состояния.
- `include/gguf.h`, `qfmt.h`: загрузка и раскладка весов.
- CPU- и GPU-путь с частичным оффлоадом, один код на оба.

## Главный разрез: модель / сессия / устройство

Сейчас `QwGpu` (`include/gpu_model.h`) держит в одной структуре:

- веса (`wqkv`, `wq`, `ffn_*`, `tok_embd`, `out_head`, нормы, rope);
- состояние последовательности (KV-кэш, `gdn_state`, `d_conv_state`);
- scratch на токен (`d_x`, `d_qkv`, `d_logits`, argmax);
- CUDA-graph и позицию.

Плюс `src/gpu.c` хранит глобальные контекст, stream, слоты графов и
`g_x`/`g_y`. Отсюда: один процесс = одна модель = одна сессия, а `serve`
держит один `g_rt` и сериализует запросы.

Для библиотеки нужно три объекта:

| объект | что внутри | время жизни |
|---|---|---|
| `kl_device` | CUcontext, stream, кэш модулей, общий scratch, mutex | процесс |
| `kl_model` | mmap GGUF, hparams, веса host/device, rope; immutable, refcount | долго, общий |
| `kl_session` | KV, GDN/conv state, история, RNG, logits, per-session scratch | один диалог |

Это не косметика: без разреза `QwGpu` нельзя открыть вторую сессию, не
скопировав все веса в VRAM (на 2 ГБ это сразу отказ).

## API (набросок)

```c
typedef enum {
    KL_OK = 0, KL_EINVAL, KL_ENOENT, KL_ENOMEM,
    KL_EGPU, KL_EIO, KL_ECTX, KL_EUNSUPPORTED
} kl_status;

typedef struct { int use_gpu, n_gpu_layers; } kl_model_opts;
typedef struct { int n_ctx, n_threads, kv_k, kv_v; } kl_session_opts;

kl_status kl_model_load(const char *path, const kl_model_opts *opt,
                        kl_model **out, kl_error *err);
void      kl_model_ref(kl_model *m);
void      kl_model_unref(kl_model *m);
size_t    kl_model_state_bytes(const kl_model *m, const kl_session_opts *o);

kl_status kl_session_new(kl_model *m, const kl_session_opts *o,
                         kl_session **out, kl_error *err);
void      kl_session_free(kl_session *s);
kl_status kl_session_reset(kl_session *s);

kl_status kl_encode(kl_model *m, const char *text, int *ids, int cap, int *n);
kl_status kl_prefill(kl_session *s, const int *ids, int n);
kl_status kl_feed(kl_session *s, int token);
kl_status kl_sample(kl_session *s, const SampleParams *p, int *token);
const float *kl_logits(kl_session *s);

// Потоковая выдача: callback получает id/кусок текста и может остановить.
typedef int (*kl_token_fn)(void *ud, int id, const char *piece, int stop);
kl_status kl_generate(kl_session *s, const int *prompt, int n,
                      const SampleParams *p, kl_token_fn fn, void *ud);
```

Правила:

- ошибка — код + `kl_error { int code; char msg[256]; }`, без глобального
  `gpu_last_error()`; `msg` можно не заполнять (`NULL`);
- `kl_model` потокобезопасен после загрузки (только refcount);
- `kl_session` — нет: один поток на сессию, снаружи mutex;
- `kl_device` сериализует запуски: на 2 SM параллельные сессии всё равно
  ждут GPU, но могут чередоваться между токенами;
- никаких `exit()`/`abort()` из библиотеки;
- `fork()` после `kl_model_load` не поддерживается (CUDA-контекст).

## Этапы

### 0. Упаковка текущего `Runtime` (1–2 дня)

Без разреза структур: `libkepler.so`/`.a`, один публичный `kepler.h`,
`make lib`, `kepler.pc`, установка в `PREFIX`. Внутри — сегодняшний
`Runtime`, с честным комментарием «одна модель и одна сессия на процесс».
Сразу даёт встраивание в один процесс и ctypes-смоук-тест.

### 1. Разрез `QwGpu` на веса и состояние (основная работа)

- вынести KV, GDN/conv state, scratch, graph в `QwGpuState`;
- `QwGpu` оставить владельцем весов и общих буферов;
- `gpu.c`: контекст/stream/слоты/`g_x,g_y` → `kl_device`, передавать
  указатель, а не брать глобалы;
- `Runtime` → `kl_model` + `kl_session`;
- тест: две сессии на одной модели, разные промпты, `reset` одной не
  меняет другую; `kl_model_state_bytes` сходится с фактическим VRAM.

Оценка: 3–5 дней аккуратной работы, потому что `QwGpu` пронизывает
`forward_gpu.c`, `gpu_prefill.c`, `gpu_decode.c`, `gpu_gdn.c`,
`gpu_attn.c`. Риск — случайно оставить общий scratch.

### 2. Планировщик и префикс-кэш

- очередь запросов на устройство, отмена, таймауты;
- snapshot/prefix cache уже есть (`rt_snapshot`), перенести на уровень
  модели: один горячий системный префикс на все сессии;
- метрики: tok/s, prompt eval, cached_tokens, VRAM;
- `tools/serve.c` становится тонким слоем над библиотекой.

### 3. Биндинги

- Python через `ctypes` (без сборки колёс) — первый потребитель;
- опционально C++ RAII-обёртка;
- ABI: `KEPLER_API_VERSION`, opaque-структуры, `struct_size` в opts;
  обещать стабильность только после этапа 1.

## Чего не делаем

- обучение, файнтюн, мульти-GPU, тензорный параллелизм;
- другие архитектуры кроме qwen35/GDN (Qwen3.8/swish — отдельно);
- стабильный ABI 1.0 до разреза модели/сессии;
- C++/Rust API как основной: C ABI достаточно для Python и Go.

## Что решить до кода

1. Кто первый потребитель: Loople (Python, нужен один процесс с моделью)
   или самостоятельный C/C++ проект?
2. Нужны ли N сессий на модель сразу, или на первом этапе хватит одной?
3. Формат поставки: `.so` + `pkg-config` или сразу Python-пакет с
   встроенным `.so`?

Лицензия позволяет: MIT, код можно линковать в закрытый проект.
