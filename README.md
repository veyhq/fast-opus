# fast-opus

Аудіодвижок для Opus (Ogg-контейнер + кодек Opus) на **чистому C11** —
без залежностей від C++ рантайму, із передбачуваним C ABI для всіх споживачів
(Rust, C++, C#, Python, Go, WASM).

**Пріоритети втілено в дизайні:** максимальна сумісність (один статичний
артефакт під кожну ОС, libopus вшитий усередину), швидкість (lock-free SPSC
кільце, нуль алокацій і блокувань у гарячому шляху потоку рендеру, `-O3`+LTO),
стабільність (усі публічні функції повертають коди помилок, брудний ввід —
лише `FO_BAD_PACKET`, ніколи краш), повний контроль (інсталюваний алокатор,
push/pull API, конфіг латентності/якості/ exclusive-режиму, статистика).

## Архітектура

```
fo_open_file/memory/source
        │
        ▼
  Ogg-демукс (власний парсер, CRC-32 Ogg, resync на битих сторінках)
        │
        ▼
  OpusHead → декодер (вшитий libopus 1.5.2, float32/s16, PLC/FEC, gain)
        │
        ▼
  ресемплер (windowed-sinc, Kaiser; режими HQ/fast) ──► 48k → частота пристрою

        │
        ▼
  lock-free кільце PCM ──► supply ──► WASAPI (Windows) / CoreAudio (macOS) / ALSA (Linux)
```

- **Публічний API** — `include/fast_opus.h`: два рівні.
  - Низький: `fo_push_opus_packet` / `fo_decode_plc` / `fo_read_pcm` — без потоків.
  - Плеєр: `fo_create` → `fo_open_*` → `fo_play/pause/resume/stop/seek_seconds`,
    `fo_set_volume`, `fo_get_position/duration/state`, події через колбек.
- **Сканування тривалості/seek** — `fo_demux_scan_duration`: читає лише
  заголовки сторінок (granule), без декодування; seek знаходить першу
  сторінку з `granule ≥ ціль`, скидає декодер кільце й рестартить звідти.
- **Атоміки** — `src/atomics.h`: на MSVC (C11 `<stdatomic.h>` неповноцінний —
  лишає `__STDC_NO_ATOMICS__`) через Windows Interlocked; на POSIX — нативні
  C11 `memory_order`. Семантика достатня для SPSC і статистики.

## Збірка

Вимоги: CMake ≥ 3.20, компілятор C11 (MSVC 2022 / GCC / Clang), Ninja або Make.
libopus 1.5.2 лежить у `third_party/opus/` і збирається статично в `fastopus`
— жодних зовнішніх пакетів.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release
```

Опції CMake: `FASTOPUS_SHARED` (спільна бібліотека), `FASTOPUS_EXAMPLES`,
`FASTOPUS_TESTS`, `FASTOPUS_STATIC_RUNTIME` (MSVC `/MT`).

Приклади:

```powershell
.\build\Release\opus2wav.exe input.opus output.wav   # еталонний декодер-тест
.\build\Release\play.exe input.opus                  # на аудіопристрій
```

## Тести (5/5 зелені на MSVC Release)

- `test_ogg` — CRC (включно із сегтаблицею), resync після битої сторінки і
  сміття на вході, OpusHead.
- `test_decoder` — encode(libopus)→decode нашою обгорткою, PLC, битий пакет;
  кореляція сигналу з урахуванням енкодерної затримки.
- `test_ring` — SPSC кільце: wrap, переповнення/недовантаження, drop/clear.
- `test_resampler` — паспортний режим, 48k→44.1k HQ (SNR Goertzel), TPDF-dither.
- `test_engine` — push/pull на синтетичному Ogg-стрімі, duration із скана,
  seek, безпечність на NULL.

## Інтеграція з `vey` (Rust)

Бібліотека споживається через чисте C ABI — у Rust достатньо
`extern "C" { fn fo_create(...) }` і лінкування статичного `fastopus.lib`;
жодних C++ символів чи рантайм-залежностей (на Windows линкується разом
із системними `ole32`/`avrt`, що вже є у стандартному оточенні).
