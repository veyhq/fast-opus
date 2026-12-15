/*
 * fast_opus.h — публічне C ABI бібліотеки fast-opus.
 *
 * fast-opus — движок відтворення Opus (Ogg-контейнер + кодек Opus) на чистому
 * C11: власна реалізація Ogg-демукса, вшитий libopus, власний ресемплер і
 * платформний аудіовивід (WASAPI / CoreAudio / ALSA). Один статичний артефакт
 * під кожну ОС; споживач нічого не встановлює.
 *
 * Сумісність: усі символи мають чисте C ABI — бібліотеку споживають Rust
 * (extern "C"), C++, C#, Python (ctypes/cffi), Go (cgo), JS/WASM.
 *
 * Дисципліна стабільності: жодна публічна функція не падає на NULL або
 * пошкодженому вводі — усі повертають fo_status або невід'ємну кількість
 * семплів. Гарячий шлях аудіопотоку не алокує пам'ять і не блокується.
 */
#ifndef FAST_OPUS_H
#define FAST_OPUS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- експорт */
#if defined(_WIN32) || defined(__CYGWIN__)
#  if defined(FO_EXPORTS)
#    define FO_API __declspec(dllexport)
#  elif defined(FO_SHARED)
#    define FO_API __declspec(dllimport)
#  else
#    define FO_API
#  endif
#else
#  define FO_API __attribute__((visibility("default")))
#endif

#define FO_VERSION_MAJOR 0
#define FO_VERSION_MINOR 1
#define FO_VERSION_PATCH 0

/* ------------------------------------------------------------ статус/коди */
typedef enum fo_status {
    FO_OK             = 0,
    FO_INVALID_ARG    = -1,  /* NULL або невалідні аргументи */
    FO_OOM            = -2,  /* бракує пам'яті */
    FO_BAD_PACKET     = -3,  /* пошкоджений/неповний пакет Opus або сторінка Ogg */
    FO_UNSUPPORTED    = -4,  /* непідтримувана конфігурація */
    FO_UNDERFLOW      = -5,  /* кільце/PCM порожнє */
    FO_OVERFLOW       = -6,  /* кільце PCM повне */
    FO_DEVICE_ERROR   = -7,  /* помилка аудіопристрою */
    FO_EOF            = -8,  /* кінець потоку */
    FO_NOT_OPEN       = -9   /* операція перед open */
} fo_status;

/* --------------------------------------------------------------- алокатор */
typedef struct fo_allocator {
    void *(*alloc)(size_t size, void *user);
    void  (*free)(void *ptr, void *user);
    void   *user;
} fo_allocator;

/* ------------------------------------------------------------ формат PCM */
typedef enum fo_pcm_format {
    FO_PCM_S16   = 0, /* int16, little-endian семантично (host-order s16) */
    FO_PCM_FLOAT = 1  /* float32, -1..1 */
} fo_pcm_format;

/* ------------------------------------------------------- якість ресемплеру */
typedef enum fo_resample_quality {
    FO_RESAMPLE_FAST = 0, /* коротке окно sinc, мінімум CPU */
    FO_RESAMPLE_HQ   = 1  /* довге окно sinc (Kaiser), кращий SNR/THD */
} fo_resample_quality;

/* ----------------------------------------------------- конфігурація рушія */
typedef struct fo_config {
    fo_allocator      allocator;        /* нульові вказівники = malloc/free */
    uint32_t          channels;         /* 1 або 2; 0 = 2 (стерео) */
    fo_pcm_format     format;           /* вихідний PCM: S16 чи float */
    fo_resample_quality quality;        /* якість ресемплера */
    uint32_t          ring_frames;      /* місткість кільця у фреймах; 0 = 48000 (1 с) */
    uint32_t          target_sample_rate; /* 0 = 48000; інакше ресемплювати сюди */
    uint32_t          flags;            /* FO_FLAG_* */
} fo_config;

enum {
    FO_FLAG_NONE        = 0u,
    FO_FLAG_EXCLUSIVE   = 1u << 0, /* WASAPI exclusive (лише Windows) */
    FO_FLAG_DECODE_THREAD = 1u << 1 /* окремий потік декодера в плеєрі */
};

/* ------------------------------------------------------------- статистики */
typedef struct fo_stats {
    uint64_t packets_decoded;
    uint64_t packets_dropped;
    uint64_t plc_frames;      /* кадрів синтезовано через PLC */
    uint64_t underrun_events; /* скільки разів аудіопотік бачив порожнє кільце */
    uint64_t frames_output;   /* фреймів (на канал) віддано на вивід */
    uint64_t samples_dropped; /* семплів скинуто при переповненні кільця */
} fo_stats;

/* ---------------------------------------------------------------- події */
typedef enum fo_event {
    FO_EVENT_EOF        = 0, /* потік закінчився */
    FO_EVENT_STATE      = 1, /* змінився стан плеєра */
    FO_EVENT_UNDERRUN   = 2, /* аудіо-потік зіткнувся з порожнім кільцем */
    FO_EVENT_DEVICE_LOST= 3  /* пристрій втрачено (Windows device change) */
} fo_event;

typedef void (*fo_event_fn)(void *user, fo_event ev, const fo_stats *stats);

/* =================================================================== API == */

/* ------------------------------------------------------------- життєвий цикл */
/*
 * Створення движка (C ABI): handle непрозорий, звільнення — fo_destroy.
 *     void *eng; fo_create(&eng, &cfg);  ...  fo_destroy(eng);
 * cfg_in може бути NULL (дефолти: стерео, s16, 48 кГц, кільце 1 с).
 */
FO_API fo_status fo_create(void **handle_out, const fo_config *cfg_in);
FO_API void      fo_destroy(void *engine_handle);

/* ---------------------------------------------------------- низький рівень */
/*
 * Прийняти один Opus-пакет (без Ogg-обгортки). Декодувати в кільце.
 * Повертає FO_OK, або FO_BAD_PACKET якщо пакет пошкоджений (стан не зіпсовано).
 */
FO_API fo_status fo_push_opus_packet(void *engine_handle,
                                     const uint8_t *data, size_t len);

/* Синтезувати один кадр тиші/PLC (CBR/втрачений пакет) у кільце. */
FO_API fo_status fo_decode_plc(void *engine_handle, uint32_t frame_size);

/*
 * Прочитати PCM з кільця (після ресемплу, у форматі конфіга).
 * Повертає кількість фреймів (на канал), або FO_UNDERFLOW/FO_NOT_OPEN.
 * data може бути NULL — тоді лише повертає доступну кількість.
 */
FO_API int64_t fo_read_pcm(void *engine_handle, void *data, size_t max_frames);

/* Статистика та позиція (секунди від старту потоку; -1 якщо невідомо). */
FO_API fo_status fo_get_stats(void *engine_handle, fo_stats *out);
FO_API double    fo_get_position_seconds(void *engine_handle);
FO_API double    fo_get_duration_seconds(void *engine_handle);

/* --------------------------------------------------------------- high-level */
/*
 * Відкрити джерело: файл шляху або пам'ять. Для портованості ядра також є
 * callback-вариант нижче; fopen-ів тут лише шляховий.
 * Після open можна push/pull або play.
 */
FO_API fo_status fo_open_file(void *engine_handle, const char *path);
FO_API fo_status fo_open_memory(void *engine_handle,
                                const uint8_t *data, size_t len);

/* Поставити файл у чергу gapless-відтворення: після природного EOF
   поточного джерела движок сам відкриє наступне без паузи рендеру.
   Пуш- і pull-API чергу не використовують. Повертає FO_OK/FO_NOT_OPEN. */
FO_API fo_status fo_enqueue_file(void *engine_handle, const char *path);

/* Джерело через callback читання (для мережі/архівів/вбудованих систем). */
typedef int64_t (*fo_read_fn)(void *user, uint8_t *buf, size_t len);
typedef int64_t (*fo_seek_fn)(void *user, int64_t offset, int whence);
typedef void    (*fo_close_fn)(void *user);

typedef struct fo_source {
    void       *user;
    fo_read_fn  read;
    fo_seek_fn  seek;       /* може бути NULL (no-seek джерело) */
    fo_close_fn close;
} fo_source;

FO_API fo_status fo_open_source(void *engine_handle, const fo_source *src);
FO_API fo_status fo_close_source(void *engine_handle);

/* -------------------------------------------------------------- трансопрт */
typedef enum fo_player_state {
    FO_STATE_STOPPED = 0,
    FO_STATE_PLAYING = 1,
    FO_STATE_PAUSED  = 2,
    FO_STATE_SEEKING = 3,
    FO_STATE_ENDED   = 4
} fo_player_state;

FO_API fo_status fo_play(void *engine_handle);
FO_API fo_status fo_pause(void *engine_handle);
FO_API fo_status fo_resume(void *engine_handle);
FO_API fo_status fo_stop(void *engine_handle);
FO_API fo_status fo_seek_seconds(void *engine_handle, double seconds);
FO_API fo_player_state fo_get_state(void *engine_handle);

/* Гучність лінійна 0..1 (gain застосовується в PCM-шляху до кільця). */
FO_API fo_status fo_set_volume(void *engine_handle, float volume);
FO_API float     fo_get_volume(void *engine_handle);

/* Колбек подій (EOF/state/underrun/device). NULL — вимкнути. */
FO_API fo_status fo_set_event_callback(void *engine_handle,
                                       fo_event_fn fn, void *user);

/* Версія бібліотеки: major<<16 | minor<<8 | patch. */
FO_API uint32_t fo_version(void);

/* ---------------------------------------------------------- пристрої -- */
/*
 * Опис одного render-пристрою платформи. `id` — стабільний у межах
 * запуску процесу рядок бекенду (WASAPI endpoint id, ALSA name,
 * CoreAudio device UID тощо); порожній id у fo_output_desc означає
 * «default». Перелік не є живим: пристрої, підключені після виклику,
 * не зʼявляються без повторного виклику.
 */
typedef struct fo_device_info {
    char     id[128];       /* стабільний ідентифікатор для відкриття */
    char     name[128];     /* дружнє імʼя для людини */
    uint32_t channels;      /* максимум каналів (0 = невідомо) */
    uint32_t sample_rate;   /* рідна частота (0 = невідомо) */
    int      is_default;    /* 1 = системний пристрій виводу за замовчуванням */
} fo_device_info;

/* Перелічити render-пристрої поточної платформи.
   Записує до `cap` записів; повертає кількість ЗАПИСАНИХ (не знайдено).
   devs=NULL або cap=0 — лише підрахунок доступних (backends без переліку
   повертають 0). Николи не падає. */
FO_API uint32_t fo_list_devices(fo_device_info *devs, uint32_t cap);

/* Метадані OpusTags відкритого джерела (vendor + коментарі KEY=VALUE).
   Повертає FO_OK і заповнює out (рядки належать движку до наступного
   open/close), FO_NOT_OPEN якщо теги ще не прочитано. */
typedef struct fo_tags {
    char vendor[128];
    char title[256];
    char artist[256];
    char album[256];
    char date[32];
    double replay_gain_db;   /* R128_TRACK_GAIN/REPLAYGAIN_TRACK_GAIN, NAN якщо відсутній */
    uint32_t comment_count;
    /* Довільні коментарі KEY=VALUE понад відомі поля (перші FO_MAX_CUSTOM).
       Ключі нормалізуються в ASCII upper-case при записі; читання зберігає
       як є у файлі. Пропущені понад ліміт не губляться при записі, якщо
       користувач передав їх у fo_tags_write_* через custom_count. */
    struct { char key[64]; char value[256]; } custom[16];
    uint32_t custom_count;
} fo_tags;
FO_API fo_status fo_get_tags(void *engine_handle, fo_tags *out);

#define FO_MAX_CUSTOM_TAGS 16

/* Записати ГОТОВИЙ OpusTags-пакет у файл напряму (для великих значень
   на кшталт LYRICS/TTML, що не влазять у fo_tags.custom[].value):
   та сама семантика заміни/вставки, що й fo_tags_write_file. */
FO_API fo_status fo_tags_write_packet_file(const char *path, const uint8_t *pkt, size_t len);

/* Записати теги у файл .opus: якщо OpusTags відсутній — вставляє після
   OpusHead-сторінки; якщо є — замінює його вміст (інші сторінки і їхні
   CRC/granule не чіпляються, serial/seq лишаються коректними, бо нова
   OpusTags-сторінка успадковує granule старої або займає seq старої).
   Порожні поля (title[0]==0 тощо) пропускаються; vendor порожній →
   "fast-opus". replay_gain_db==NAN — поле не пишеться, інакше пишеться
   R128_TRACK_GAIN у Q7.8. custom[i] пишуться як KEY=value.
   Файл переписується цілком (temp + rename для атомарності на write-шляху
   через fopen "wb" напряму — для локальних файлів прийнятно).
   Повертає FO_OK, FO_INVALID_ARG, FO_NOT_OPEN, FO_OOM, FO_UNSUPPORTED
   (файл не Opus/Ogg або OpusHead не знайдено). */
FO_API fo_status fo_tags_write_file(const char *path, const fo_tags *tags);

/* Прочитати теги з файлу напряму (без створення движка): FO_OK + out,
   або FO_NOT_OPEN/FO_BAD_PACKET якщо OpusTags відсутній/битий. */
FO_API fo_status fo_tags_read_file(const char *path, fo_tags *out);

/* ---------------------------------------------------------- тексти/TTML */
/*
 * Нативна підтримка текстів пісень у форматі TTML (Timed Text Markup
 * Language, W3C) всередині OpusTags як VALUE ключа LYRICS/TTML (повний
 * XML TTML як UTF-8 рядок). Формат обміну з хостами (vey тощо):
 *   - читання: fo_lyrics_read_file парсить TTML у рядки з таймкодами;
 *   - запис: fo_lyrics_write_file кладе TTML XML у OpusTags/LYRICS
 *     і/або генерує його зі структури рядків.
 * Окремий TTML-файл поруч із аудіо (sidecar) теж підтримується:
 * fo_ttml_read_file / fo_ttml_write_file працюють із чистим TTML XML.
 */
typedef struct fo_lyric_line {
    double begin_s;        /* початок рядка, секунди від старту треку */
    double end_s;          /* кінець рядка (0 = не заданий) */
    char   text[512];      /* текст рядка (UTF-8, без розмітки) */
    int    is_background;  /* 1 = бек-вокал/дубль (role=bgi) */
} fo_lyric_line;

#define FO_MAX_LYRIC_LINES 4096

typedef struct fo_lyrics {
    fo_lyric_line lines[FO_MAX_LYRIC_LINES];
    uint32_t      count;
    char          title[256];   /* з TTML metadata/title, якщо є */
    char          lang[16];     /* xml:lang кореня TTML, якщо є */
} fo_lyrics;

/* Парсинг TTML XML (UTF-8, нуль-термінований) у структуру рядків. */
FO_API fo_status fo_ttml_parse(const char *xml, fo_lyrics *out);
/* Генерація TTML XML із структури; out_* виділяє через allocator хоста
   (NULL-алокатор = malloc; звільняти тим самим free/use-allocator). */
FO_API fo_status fo_ttml_build(const fo_lyrics *in, char **out_xml,
                               const fo_allocator *alloc);
/* Читання sidecar TTML-файлу (<audio>.ttml або довільний шлях). */
FO_API fo_status fo_ttml_read_file(const char *path, fo_lyrics *out);
FO_API fo_status fo_ttml_write_file(const char *path, const fo_lyrics *in);

/* Тексти, вшиті в OpusTags файлу (ключ LYRICS). */
FO_API fo_status fo_lyrics_read_file(const char *opus_path, fo_lyrics *out);
/* Записати TTML як LYRICS у OpusTags файлу (інші теги зберігаються). */
FO_API fo_status fo_lyrics_write_file(const char *opus_path, const fo_lyrics *in);
/* Тексти відкритого движком джерела (після pull перших пакетів). */
FO_API fo_status fo_get_lyrics(void *engine_handle, fo_lyrics *out);

/* -------------------------------------------------- виявлення платформи */
/*
 * Вид аудіобекенду, підібраного під поточну платформу під час збірки.
 * Хост може запитати ДО створення движка, щоб, напр., на Web поставити
 * float-конфіг (WebAudio завжди float32) або на Android — вдвічі менший
 * ring для низької латентності.
 */
typedef enum fo_platform_kind {
    FO_PLATFORM_NONE      = 0, /* непідтримувана платформа */
    FO_PLATFORM_WASAPI    = 1, /* Windows */
    FO_PLATFORM_ALSA      = 2, /* Linux */
    FO_PLATFORM_COREAUDIO = 3, /* macOS (без iOS) */
    FO_PLATFORM_AAUDIO    = 4, /* Android */
    FO_PLATFORM_WEB       = 5  /* Web / Emscripten */
} fo_platform_kind;

FO_API fo_platform_kind fo_platform(void);
/* "wasapi"/"alsa"/"coreaudio"/"aaudio"/"web"/"none" */
FO_API const char *fo_platform_name(void);

#ifdef __cplusplus
}
#endif

#endif /* FAST_OPUS_H */
