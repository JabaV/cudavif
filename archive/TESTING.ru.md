# Тестирование cudavif

[README](../README.ru.md) · [Сборка](BUILD.ru.md) · [CLI](CLI.ru.md) · [Архитектура](ARCHITECTURE.ru.md)

Для приведённого набора используйте полную сборку с `AV1GPU_TESTS=ON` и `ARCHIVE_TESTS=ON`. Перед конфигурацией добавьте в `PATH` независимые CLI `dav1d`, `aomdec`, `avifdec` и при наличии `cw.exe` из ComplianceWarden. CMake регистрирует `archive_conformance` при наличии Python 3 и всех трёх декодеров. Для вспомогательных проверок и анализаторов используются FFmpeg с libdav1d и libaom, Pillow и NumPy. Список зарегистрированных тестов показывает `ctest --test-dir build -N`.

```sh
cmake --build build --target avif-archive archive-api-test archive-record-replay av1g_fuzz avif_alpha_test rc_eval_drift_test -j2
ctest --test-dir build -R '^(archive_conformance|archive_api|fuzz_dav1d_aomdec|fuzz_lossless|avif_alpha|rc_eval_drift)$' --output-on-failure
```

Тесты читают AV1 прямо из основного и alpha item, декодируют двумя реализациями, проверяют реконструкцию, exact lossless, повторную сериализацию решений, цвет, метаданные, нечётные размеры, границу tiles, смешанный успех batch и воспроизводимость. Отдельный тест вычисляет все варианты квантования независимым эталоном и проверяет выбранные коэффициенты, EOB, D и R для warp и half-warp.

Исходная CUDA-база — av1gpu v0.13.0, коммит `177a2a78e13b`. [Результаты проверок](RESULTS.md#корректность-и-независимая-проверка) · [Лицензии и уведомления](../THIRD_PARTY_NOTICES.md) · [Исходная ревизия](https://github.com/maddog107/av1gpu/tree/177a2a78e13b1b88461e7fcab5d9925bf587546d) · [Спецификация AV1](https://aomediacodec.github.io/av1-spec/) · [Спецификация AVIF](https://aomediacodec.github.io/av1-avif/) · [libavif 1.4.2](https://github.com/AOMediaCodec/libavif/tree/c5240fc79fe5c2407e10afd35f5505ef6333ea49)
