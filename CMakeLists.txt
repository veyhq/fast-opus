cmake_minimum_required(VERSION 3.20)
project(fast-opus VERSION 0.1.0 LANGUAGES C)

# Чистий C11 скрізь: MSVC -> C11, GCC/Clang -> -std=c11. Без розширень мови,
# щоб одна кодова база компілювалася на Windows/Linux/macOS без правок.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
# MSVC: /std:c11 без /Zc:__STDC__ лишає __STDC_NO_ATOMICS__ (жорстка помилка
# vcruntime_c11_stdatomic.h). Глобально і ДО add_library, інакше прапори
# не застосовуються до цілей нижче.
if(MSVC)
  add_compile_options(/std:c11 /Zc:__STDC__)
endif()

option(FASTOPUS_SHARED "Будувати спільну бібліотеку (.dll/.so/.dylib) замість статичної" OFF)
option(FASTOPUS_WASAPI_DEBUG "Діагностичний лог HRESULT WASAPI у stderr" OFF)
option(FASTOPUS_EXAMPLES "Приклади play/opus2wav" ON)
option(FASTOPUS_TESTS "Юніт-тести CTest" ON)
option(FASTOPUS_STATIC_RUNTIME "Статичний CRT (MSVC /MT) для повної портативності" OFF)
option(FASTOPUS_NATIVE "Оптимізувати під поточний CPU (-march=native / /arch:AVX2); артефакт непереносимий" OFF)
option(FASTOPUS_LTO "Міжмодульна оптимізація (LTO) для opus+fastopus" ON)
option(FASTOPUS_DECODE_ONLY "Пропускати encoder-only TU libopus (менший бінарь; тести з енкодером вимикаються)" OFF)

# ---------------------------------------------------------------- libopus ---
# Вендорений libopus 1.5.2 збираємо статично і вшиваємо в libfastopus:
# користувач бібліотеки нічого не встановлює, на кожній ОС — один артефакт.
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS        OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_TESTING         OFF CACHE BOOL "" FORCE)
set(OPUS_CUSTOM_MODES          OFF CACHE BOOL "" FORCE)
set(OPUS_FIXED_POINT           OFF CACHE BOOL "" FORCE)
set(OPUS_ENABLE_FLOAT_API      ON  CACHE BOOL "" FORCE)
set(OPUS_FLOAT_APPROX          OFF CACHE BOOL "" FORCE)
set(OPUS_DRED                  OFF CACHE BOOL "" FORCE)
set(OPUS_OSCE                  OFF CACHE BOOL "" FORCE)
# HARDENING додає ~20 перевірок стану на кожен кадр CELT без впливу на вихід;
# для продакшн-збірки вимикаємо (ASAN/fuzz збірки можуть увімкнути вручну).
set(OPUS_HARDENING             OFF CACHE BOOL "" FORCE)
# Закріпити stack-scratch режим: NONTHREADSAFE_PSEUDOSTACK не є
# потокобезпечним за замовчуванням у старих конфігах; MSVC — alloca,
# POSIX — variable-length arrays. Гард нижче після add_subdirectory.
if(MSVC)
  set(OPUS_USE_ALLOCA ON CACHE BOOL "" FORCE)
elseif(NOT EMSCRIPTEN)
  set(OPUS_VAR_ARRAYS ON CACHE BOOL "" FORCE)
endif()
if(FASTOPUS_NATIVE)
  # Не покладатися лише на RTCD: прес'мимо SSE4.1/AVX2 напряму в libopus.
  set(OPUS_X86_PRESUME_SSE     ON  CACHE BOOL "" FORCE)
  set(OPUS_X86_PRESUME_SSE2    ON  CACHE BOOL "" FORCE)
  set(OPUS_X86_PRESUME_SSE4_1  ON  CACHE BOOL "" FORCE)
  set(OPUS_X86_PRESUME_AVX     ON  CACHE BOOL "" FORCE)
endif()
add_subdirectory(third_party/opus opus-build)
# libopus сам створює ціль `opus` і alias `Opus::opus` — повторно не створюємо.

if(OPUS_NONTHREADSAFE_PSEUDOSTACK)
  message(FATAL_ERROR "fast-opus: OPUS_NONTHREADSAFE_PSEUDOSTACK увімкнено в libopus — "
                      "непотокобезпечно для decode-thread/мульти-екземплярів; "
                      "потрібен VAR_ARRAYS або USE_ALLOCA (уже виставлено вище)")
endif()
message(STATUS "fast-opus: opus stack scratch = "
  "$<IF:$<BOOL:${OPUS_USE_ALLOCA}>,alloca,$<IF:$<BOOL:${OPUS_VAR_ARRAYS}>,vararrays,default>>")

# Decode-only варіант: вирізати encoder-only TU із цілі opus (менший артефакт,
# менше коду в памʼяті). Тести/приклади з енкодером при цьому не збираються.
if(FASTOPUS_DECODE_ONLY)
  get_target_property(_opus_srcs opus SOURCES)
  set(_enc_only
    "src/opus_encoder.c" "src/opus_multistream_encoder.c" "src/repacketizer.c")
  foreach(_f IN LISTS _enc_only)
    list(REMOVE_ITEM _opus_srcs "${_f}")
  endforeach()
  set_target_properties(opus PROPERTIES SOURCES "${_opus_srcs}")
  set(FASTOPUS_TESTS OFF CACHE BOOL "" FORCE)
  set(FASTOPUS_EXAMPLES OFF CACHE BOOL "" FORCE)
  message(STATUS "fast-opus: DECODE_ONLY — encoder TU вирізано, тести/приклади вимкнено")
endif()

# ------------------------------------------------------- оптимізація opus ---
# Сорци libopus НЕ патчимо (ризик коректності/сумісності вищий за виграш);
# швидкість дають прапорці компілятора цілі `opus`. Release-конфіг MSVC і
# так /O2, але форс на ціль гарантує оптимізацію й у Debug-збірках тестів
# для бенчмарків, а POSIX-цілі без -O3 лишаються на дефолті CMake.
if(MSVC)
  target_compile_options(opus PRIVATE /O2)
  if(FASTOPUS_NATIVE)
    target_compile_options(opus PRIVATE /arch:AVX2)
  endif()
else()
  target_compile_options(opus PRIVATE -O3)
  if(FASTOPUS_NATIVE AND NOT EMSCRIPTEN AND NOT ANDROID)
    target_compile_options(opus PRIVATE -march=native)
  endif()
  if(FASTOPUS_LTO)
    target_compile_options(opus PRIVATE -flto)
    target_link_options(opus PRIVATE -flto)
  endif()
endif()
if(MSVC AND FASTOPUS_LTO)
  target_compile_options(opus PRIVATE /GL)
  target_link_options(opus PRIVATE /LTCG)
endif()

# --------------------------------------------------------------- fastopus ---
if(FASTOPUS_SHARED)
  set(_ftype SHARED)
else()
  set(_ftype STATIC)
endif()
add_library(fastopus ${_ftype}
  src/fast_opus.c
  src/decoder.c
  src/tags_io.c
  src/ttml.c
  src/ogg_demux.c
  src/ring_buffer.c
  src/resampler.c
  src/engine.c
  src/thread_compat.c
)

# Платформний аудіовивід: один бекенд на ОС. Виявлення — тут, робоче
# визначення платформи дублюється в output.h (FO_PLATFORM_*), щоб код і
# збірка не розходилися. iOS не підтримується.
if(WIN32)
  target_sources(fastopus PRIVATE src/output/output_wasapi.c src/output/wasapi_guids.c)
  target_link_libraries(fastopus PRIVATE ole32 avrt winmm)
  if(FASTOPUS_WASAPI_DEBUG)
    target_compile_definitions(fastopus PRIVATE FO_WASAPI_DEBUG=1)
  endif()
elseif(ANDROID)
  target_sources(fastopus PRIVATE src/output/output_aaudio.c)
  target_link_libraries(fastopus PRIVATE aaudio)
elseif(EMSCRIPTEN)
  target_sources(fastopus PRIVATE src/output/output_web.c)
  target_link_options(fastopus PRIVATE
    "SHELL:-sEXPORTED_FUNCTIONS=[_fo_web_pull,_malloc,_free]")
elseif(APPLE)
  if(IOS)
    message(FATAL_ERROR "fast-opus: iOS не підтримується (хости: Windows/Linux/macOS/Android/Web)")
  endif()
  target_sources(fastopus PRIVATE src/output/output_coreaudio.c)
  target_link_libraries(fastopus PRIVATE
    "-framework CoreAudio" "-framework AudioToolbox" "-framework CoreFoundation")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_sources(fastopus PRIVATE src/output/output_alsa.c)
  target_link_libraries(fastopus PRIVATE asound)
else()
  message(FATAL_ERROR "fast-opus: непідтримувана платформа '${CMAKE_SYSTEM_NAME}' "
                      "(потрібні Windows, Linux, macOS, Android або Web/Emscripten)")
endif()

target_include_directories(fastopus PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(fastopus PUBLIC Opus::opus)

# Попередження як помилки: чиста дисципліна C11 без прихованих баґів.
if(MSVC)
  target_compile_options(fastopus PRIVATE /O2 /W4 /WX /permissive-)
  if(FASTOPUS_NATIVE)
    target_compile_options(fastopus PRIVATE /arch:AVX2)
  endif()
  if(FASTOPUS_LTO)
    target_compile_options(fastopus PRIVATE /GL)
    target_link_options(fastopus PRIVATE /LTCG)
  endif()
  if(FASTOPUS_STATIC_RUNTIME)
    set_property(TARGET fastopus PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
  endif()
  # dllexport/dllimport для shared на Windows.
  if(FASTOPUS_SHARED)
    target_compile_definitions(fastopus PRIVATE FO_EXPORTS)
  endif()
else()
  target_compile_options(fastopus PRIVATE -O3 -Wall -Wextra -Werror -Wpedantic)
  # glibc: без цих макросів -std=c11 ховає timespec/pthread і alsa/global.h
  # перевизначає struct timespec (перша реальна Linux-збірка через WSL).
  target_compile_definitions(fastopus PRIVATE _DEFAULT_SOURCE _POSIX_C_SOURCE=200809L)
  if(FASTOPUS_NATIVE AND NOT EMSCRIPTEN AND NOT ANDROID)
    target_compile_options(fastopus PRIVATE -march=native)
  endif()
  if(FASTOPUS_LTO)
    target_compile_options(fastopus PRIVATE -flto)
    target_link_options(fastopus PRIVATE -flto)
  endif()
endif()

set_target_properties(fastopus PROPERTIES
  OUTPUT_NAME fastopus
  POSITION_INDEPENDENT_CODE ON
  C_STANDARD 11)
# libopus всередині статичної fastopus не повинен витікати як окремий артефакт
# під час встановлення: встановлюємо лише fastopus.
install(TARGETS fastopus
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
  INCLUDES DESTINATION include)

install(FILES include/fast_opus.h DESTINATION include)
# Без install(EXPORT): статична fastopus лінкує вшитий `opus`, і експорт
# ламається на opus-цілі, якої немає в наборі. Споживачі вбудовують via add_subdirectory.

# ------------------------------------------------------------------ tests ---
if(FASTOPUS_TESTS)
  enable_testing()
  foreach(t test_ogg test_decoder test_ring test_resampler test_engine test_tags test_ttml)
    add_executable(${t} tests/${t}.c)
    target_link_libraries(${t} PRIVATE fastopus)
    add_test(NAME ${t} COMMAND ${t})
  endforeach()
endif()

# --------------------------------------------------------------- examples ---
if(FASTOPUS_EXAMPLES)
  foreach(ex play opus2wav)
    add_executable(${ex} examples/${ex}.c)
    target_link_libraries(${ex} PRIVATE fastopus)
  endforeach()
endif()
