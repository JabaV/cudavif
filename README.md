# cudavif

Программный CUDA-кодировщик для пакетного архивирования изображений в AVIF. Поддерживает YUV 4:4:4, lossy и lossless. В 8- и 10-битном тракте CUDA выполняет поиск режимов, реконструкцию и энтропийное кодирование. Для 12 бит предусмотрен отдельный тракт с нативным уточнением.

## Сборка

На Linux установите CUDA Toolkit, CMake 3.24 или новее, Ninja, компилятор C++17 и зависимости из руководства. Пример для RTX 5070 Ti и других карт с SM120.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DAV1GPU_ARCHIVE=ON -DAV1GPU_RECON_JOBS=1 -DCMAKE_CUDA_ARCHITECTURES=120-real
cmake --build build --target avif-archive -j2
```

## Использование

```sh
build/archive/avif-archive --png image.png --format 444 --qindex 48 --output image.avif
build/archive/avif-archive --png image.png --lossless --verify --output image-lossless.avif
build/archive/avif-archive --manifest jobs.json --batch 64 --output-batch 512 --qindex 48
```

- [Зависимости, формат манифеста и параметры CLI](archive/README.md)
- [Сравнение с libaom и результаты профилирования cudavif](archive/RESULTS.md)
- [Эксперименты с поиском разбиений и организацией CUDA-ядер](archive/PARTITION_SEARCH.md)

## Происхождение и лицензия

Проект использует [av1gpu v0.13.0](https://github.com/maddog107/av1gpu/tree/177a2a7) как основу. [BSD-2-Clause](LICENSE) · [Уведомления о сторонних компонентах](THIRD_PARTY_NOTICES.md) · [Патентная лицензия AV1](PATENTS)
