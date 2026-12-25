# KeplerAI (kepler-llm) для Windows x64 — предварительная сборка

> **Это preview (экспериментальная сборка).** Архив собирается из тех же
> исходников, что и Linux-релиз, и проходит модельно-независимый набор
> (80 проверок) и smoke-тесты в CI под MinGW-w64 + Wine и нативный MSVC,
> но на широком парке реальных Windows-машин ещё не проверялся.
> **Пожалуйста, пришлите отчёт о запуске** — даже если всё заработало или
> что-то не запустилось (как отправить — в конце файла).

## Что внутри

```
kepler-llm-windows-x86_64/
  bin/kepler.exe          # основной CLI: chat, serve, doctor, debug, память…
  bin/chat.exe            # полноэкранный чат
  bin/serve.exe           # OpenAI-совместимый сервер
  bin/engine.exe          # резидентный движок моделей
  bin/engine_worker.exe   # воркер движка
  bin/libwinpthread-1.dll # runtime MinGW (должен лежать рядом с .exe)
  kernels/                # PTX-ядра (ищутся относительно bin/)
  data/                   # вспомогательные данные
  VERSION, LICENSE
```

Модели и голосовые/зрительные пакеты в архив не входят и скачиваются
отдельно — как и в Linux-версии. CUDA toolkit, `nvcc`, Vulkan и
onnxruntime не нужны: для GPU достаточно установленного драйвера NVIDIA
с `nvcuda.dll` (поддерживается и CPU-режим).

## Быстрый старт

1. Распакуйте zip в любой каталог, например
   `C:\Tools\kepler-llm-windows-x86_64`. Сохраняйте структуру: `bin/`,
   `kernels/` и `data/` должны лежать рядом. Установщик не нужен.
2. Проверьте запуск:

   ```powershell
   cd C:\Tools\kepler-llm-windows-x86_64
   .\bin\kepler.exe --help
   .\bin\kepler.exe doctor
   ```

3. Запустите модель (путь к GGUF — свой):

   ```powershell
   .\bin\kepler.exe chat C:\models\qwen3.5-0.8b.gguf
   .\bin\kepler.exe serve start C:\models\qwen3.5-0.8b.gguf
   ```

4. Чтобы команды были доступны из любого каталога, добавьте
   `C:\Tools\kepler-llm-windows-x86_64\bin` в `PATH` (или запускайте по
   полному пути). Данные, конфиги и кэш хранятся в `%APPDATA%\kepler` и
   `%LOCALAPPDATA%\kepler`.

## Ограничения preview

- Нет установщика и деинсталлятора: удаление = удалить папку.
- Нет self-update: `update_install` на Windows возвращает явную ошибку;
  обновляйтесь вручную, распаковывая новый архив в другую папку.
- Инструменты рабочего стола (окна, буфер обмена, ввод, звук,
  уведомления, яркость, скриншоты, статус плеера) требуют обычной сессии
  с Explorer/рабочим столом; без аудиоустройства, WMI-яркости или активной
  медиа-сессии они вернут конкретную ошибку, а не упадут.
- Часть POSIX-only интеграционных тестов в Windows-сборке пока
  пропускается (`SKIP`); fast-набор и production smoke-тесты в CI зелёные.
- Проверялись MinGW-w64 x64 и MSVC-сборка; Windows ARM64, старые 32-битные
  Windows и не-NVIDIA GPU не поддерживаются.

## Как присылать отчёты

Подойдёт даже короткий отчёт; чем больше деталей, тем быстрее починим:

1. Версия Windows (`winver`), сборка, физическая машина или VM.
2. CPU, GPU, версия драйвера NVIDIA (`nvidia-smi` при наличии),
   объём RAM/VRAM.
3. Что запускали (точная команда) и что ожидали получить; полный вывод
   и текст ошибки.
4. Вывод `.\bin\kepler.exe doctor`, а при проблемах с путями/конфигом —
   `.\bin\kepler.exe debug paths` и `.\bin\kepler.exe debug config`.
5. Для ошибок GPU/загрузки модели — повторите запуск с
   `set KLLM_KERNELS_DEBUG=1` в той же консоли и приложите вывод.
6. Для голоса, звука, уведомлений и рабочего стола — есть ли активная
   сессия с рабочим столом, аудиоустройство, поддерживается ли яркость
   через WMI.

Куда отправлять:

- GitHub Issues: https://github.com/semenchikpaha/kepler-llm/issues
  (приложите файл/лог и укажите Windows в заголовке);
- чат сообщества в MAX:
  https://max.ru/join/thrZ7gxAAC96pGKUqR_1bMNo417DUMh7VZRB-PrJiSY

---

## English (preview build)

This is a **preview x64 Windows build** (MinGW-w64). Unpack the zip preserving
`bin/`, `kernels/` and `data/`, then run `bin\kepler.exe doctor` and
`bin\kepler.exe chat C:\models\model.gguf` from PowerShell. There is no
installer or self-update yet; delete the folder to uninstall and unpack a
newer archive to update.

The build passes the model-free suite and smoke tests in CI (MinGW-w64 +
Wine) and native MSVC tests on a GitHub runner, but has not been tried on a
wide range of real Windows machines. **Please send a report** even if it
works: Windows version (`winver`), CPU, GPU and NVIDIA driver, the command
you ran, full output/error, and `bin\kepler.exe doctor` output (use
`set KLLM_KERNELS_DEBUG=1` for model/GPU load issues). Send it to GitHub
Issues (https://github.com/semenchikpaha/kepler-llm/issues) or the MAX
community chat.
