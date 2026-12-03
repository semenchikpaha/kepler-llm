# Токенизатор (GPT-2 BPE из GGUF, pre=qwen35)

Статус: **готов и сверен с llama.cpp** (45/45 кейсов и полный корпус
263/263 id). Ниже — как устроен и как проверять.

## Файлы

- `include/tokenizer.h` — API (`tok_load`, `tok_encode`, `tok_piece`,
  `tok_id`, `tok_is_eog`, eos/bos/unk/add_bos/n_vocab).
- `src/tokenizer.c` — загрузка из GGUF, byte-level ↔ unicode, merge-таблица,
  BPE, порт `unicode_regex_split_custom_qwen35`.
- `include/unicode_flags.h` — сгенерированные диапазоны категорий.
- `tools/gen_unicode.py` — генератор таблицы.
- `tools/tokenize.c` — CLI для отладки/сверки.

## Что читается из GGUF

`tokenizer.ggml.model` (должно быть `gpt2`), `tokenizer.ggml.pre`
(`qwen35` → свой pre-tokenizer), `tokenizer.ggml.tokens`,
`tokenizer.ggml.merges`, `tokenizer.ggml.token_type`,
`tokenizer.ggml.eos_token_id` / `bos` / `unknown` / `padding`,
`tokenizer.ggml.add_bos_token`.

Ключевая ловушка: **`gguf_u32(g, key, &v)` возвращает 0 при успехе**.
Если проверять `if (gguf_u32(...))`, eos/bos молча становятся `-1`.
В этой модели: eos=248046 (`<|im_end|>`), bos=-1, unk=-1, add_bos=0,
vocab=248320.

## Byte-level отображение

- Таблица `b2u[256]` / обратная `u2b` — стандартный GPT-2 byte↔unicode
  (`Ġ`=пробел, `Ċ`=перевод строки и т.д.). Для скорости обратное
  отображение — плоский массив по codepoint'ам.
- `decode_bl` собирает байты строки в `char*` и **обязан** ставить `b[o]=0`:
  эти же буферы хэшируются как C-строки при загрузке merges. Без NUL
  получались «пропущенные mergers» (229k из 247k) и нестабильный результат
  между сборками.

## Pre-tokenizer

Порт `unicode_regex_split_custom_qwen35` из llama.cpp
(`src/unicode.cpp`), регулярка:

```text
(?:'[sS]|'[tT]|'[rR][eE]|'[vV][eE]|'[mM]|'[lL][lL]|'[dD])
| [^\r\n\p{L}\p{N}]?[\p{L}\p{M}]+
| \p{N}
| ?[^\s\p{L}\p{M}\p{N}]+[\r\n]*
| \s*[\r\n]+
| \s+(?!\S)
| \s+
```

`unicode_flags.h` даёт биты: 1=L*, 2=M*, 4=N*, 8=whitespace, 16=defined.
Сплиттер использует 1/2/4/8; бит 16 информационный (поэтому расхождения
в нём безопасны).

Генерация таблицы:

```sh
python3 tools/gen_unicode.py include/unicode_flags.h
```

Скрипт использует Unicode из текущего Python (16.0.0). Whitespace берётся
по свойству Unicode White_Space, а не `str.isspace()`: последний относит
U+001C..U+001F к пробельным, а таблица llama.cpp — нет. Значащие биты
(1/2/4/8) полностью совпадают с проверенной таблицей; после регенерации
паритет 45/45 сохранён.

## BPE

- `mtab` — открытая адресация, ключ `(left<<32)|right`. Хранится `key+1`,
  поэтому 0 означает пустой слот, и поиск сравнивает `== key+1`.
- Ранжирование merges — порядок в GGUF; на каждом шаге выбирается
  минимальный ранг (линейный проход по символам куска, куски короткие).
- Символ без единичного байтового токена → `unk`; если `unk < 0` — ошибка.
- `tok_encode` сначала режет по спецтокенам (`parse_special`) на
  `<|im_start|>` и т.п., затем каждый обычный кусок — через pre-split + BPE.

## Сверка с оракулом

```sh
# один промпт
llama-tokenize -m M.gguf -p "$TEXT" --ids --no-bos --no-escape
./tools/tokenize M.gguf --ids "$TEXT"

# файл целиком (JSON-массив id)
llama-tokenize -m M.gguf -f corpus.txt --ids --no-bos --no-escape | tail -1
./tools/tokenize M.gguf --rawfile corpus.txt
```

Результат: 45/45 построчных кейсов, 263/263 id на корпусе
(ru/en/CJK/код/emoji/`\n`/`\t`/`\\`/спецтокены).

**Важно:** `llama-tokenize` по умолчанию раскрывает escape-последовательности
промпта (`\n` → real newline, `\\` → `\`). Без `--no-escape` литеральные
`\n` в тексте дают ложные расхождения (1639 vs 198) — это не баг
токенизатора.

## Ограничения / что учесть дальше

- Нет byte-fallback: для байтов вне словаря используется `unk`
  (в qwen35 все 256 байт есть, так что на практике не проявляется).
- `tok_piece` возвращает сырые байты; спецтокены (`<|im_start|>`)
  печатать в чат нельзя — фильтровать по `tok_is_eog`/token_type.
- Токенизатор не хранит исходный GGUF: все нужные строки копируются,
  `gguf_close` можно вызывать сразу после `tok_load`.
