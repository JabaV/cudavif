# Сборка cudavif

[README](../README.ru.md) · [CLI](CLI.ru.md) · [Архитектура](ARCHITECTURE.ru.md) · [Тестирование](TESTING.ru.md)

## Полная сборка

Для полной сборки нужны Linux x86-64, CMake ≥3.24, Ninja, C++17, CUDA Toolkit с поддержкой выбранного SM, Boost ≥1.75 с заголовками Boost.JSON, libpng, libjpeg, libwebp, `pkg-config` и `patch`. На SM120 используйте компилятор с поддержкой Blackwell. Если в системе несколько toolkit, передайте путь к нужному `nvcc` через `-DCMAKE_CUDA_COMPILER`. `AV1GPU_RECON_JOBS=1` ограничивает одновременную компиляцию больших CUDA-модулей. Пиковый расход памяти зависит от toolkit и выбранных архитектур.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DAV1GPU_ARCHIVE=ON -DAV1GPU_RECON_JOBS=1 -DCMAKE_CUDA_ARCHITECTURES=120-real
cmake --build build --target avif-archive -j2
build/archive/avif-archive --help
```

Компонент `archive-runtime` устанавливает CLI и лицензионные уведомления. Чтобы разместить результат в выбранном каталоге, выполните `cmake --install build --component archive-runtime --prefix /путь/к/каталогу`.

CMake загружает libavif 1.4.2 по закреплённому коммиту, проверяет SHA-256 и накладывает локальный патч. Для автономной сборки `FETCHCONTENT_SOURCE_DIR_ARCHIVE_AVIF` должен указывать на исходники именно этой ревизии с уже применённым патчем. Проект использует встроенную статическую сборку libavif. [Патч](cmake/libavif-1.4.2.patch) · [Лицензия libavif](LICENSE.libavif)

## Компактная сборка

Отдельно собирается компактный вариант для проверки примитивов и 12-битной ветви с фиксированными листьями. Он использует те же инструменты сборки и патч libavif. Из библиотечных зависимостей нужны CUDA, Boost.JSON и libpng. CLI собирается как `build-fixed/avif-archive` и по умолчанию выбирает `fixed8-cuda`.

```sh
cmake -S archive -B build-fixed -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CUDA_ARCHITECTURES=120-real
cmake --build build-fixed --target avif-archive archive-record-replay -j2
```
