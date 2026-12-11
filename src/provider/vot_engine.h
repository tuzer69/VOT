/* Граница между программой VOT и движком перевода: версионированный C ABI.
 *
 * Движок знает протокол сервиса VOT той версии SDK, с которой он сверён: формат сообщений, подпись,
 * служебную сессию и трактовку ответов. Программа владеет очередью, сетью, общим ограничителем частоты
 * и доступом к аккаунту: движок получает их через vot_host и токенов не видит.
 *
 * Правила совместимости: каждая структура начинается с поля size, которое заполняет создавшая её сторона.
 * Новые поля добавляются только в конец. Строки — UTF-8 с завершающим нулём. Исключения границу не пересекают.
 */
#ifndef VOT_ENGINE_H
#define VOT_ENGINE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#if defined(VOT_ENGINE_BUILD)
#define VOT_ENGINE_API __declspec(dllexport)
#else
#define VOT_ENGINE_API __declspec(dllimport)
#endif
#else
#define VOT_ENGINE_API __attribute__((visibility("default")))
#endif

#define VOT_ENGINE_ABI_VERSION 1u

typedef struct vot_engine vot_engine;

/* Возможности движка сверх первой версии интерфейса (поле features). */
#define VOT_ENGINE_FEATURE_TARGET_LANGUAGE 1u /* понимает vot_translate_request.target_language */

typedef struct vot_engine_info {
  uint32_t size;
  uint32_t abi_version;
  const char* engine_version; /* версия этого модуля */
  const char* sdk_version;    /* версия @vot.js/core, с которой сверен протокол */
  uint32_t features;          /* с версии движка 1.1: набор VOT_ENGINE_FEATURE_*; у более старых поля нет */
} vot_engine_info;

typedef struct vot_http_request {
  uint32_t size;
  const char* url;
  const char* const* header_names;
  const char* const* header_values;
  uint32_t header_count;
  const uint8_t* body;
  uint32_t body_size;
  int32_t with_account; /* 1 — программа добавляет к запросу доступ аккаунта партии */
} vot_http_request;

/* Ответ заполняет программа: код и Retry-After в полях, тело — вызовами write. */
typedef struct vot_http_reply {
  uint32_t size;
  int32_t status;
  int32_t retry_after_seconds; /* -1, если заголовка не было */
  void* sink;
  void (*write)(void* sink, const uint8_t* data, uint32_t size);
  void (*fail)(void* sink, const char* message); /* причина, по которой запрос не выполнен */
} vot_http_reply;

enum {
  VOT_HOST_OK = 0,
  VOT_HOST_NETWORK = 1, /* запрос не дошёл или ответ не получен */
  VOT_HOST_ABORT = 2    /* программа прерывает шаг: остановка партии, ожидание входа */
};

typedef struct vot_host {
  uint32_t size;
  void* context;
  int32_t (*http_post)(void* context, const vot_http_request* request, vot_http_reply* reply);
  int64_t (*now)(void* context);                                     /* секунды UTC */
  int32_t (*random)(void* context, uint8_t* out, uint32_t count);    /* 0 — успех */
} vot_host;

typedef struct vot_translate_request {
  uint32_t size;
  const char* url;             /* временная ссылка на подготовленную часть */
  double duration_seconds;
  const char* source_language; /* двухбуквенный код */
  int32_t live_voice;          /* 1 — Live Voice, 0 — обычная озвучка */
  const char* target_language; /* с версии движка 1.1: язык озвучки (ru, en, kk); NULL или нет поля — русский */
} vot_translate_request;

enum {
  VOT_STEP_WAITING = 1,            /* сервис обрабатывает часть; повторить через remaining_seconds */
  VOT_STEP_FINISHED = 2,           /* audio_url готова; live_confirmed сообщает подтверждение режима */
  VOT_STEP_LOGIN_REQUIRED = 3,     /* сервис требует входа в аккаунт */
  VOT_STEP_RATE_LIMITED = 4,       /* ограничение частоты; retry_after_seconds или -1 */
  VOT_STEP_TRANSIENT = 5,          /* временная ошибка сети или сервиса; шаг можно повторить */
  VOT_STEP_FAILED = 6,             /* сервис отказал в переводе; message содержит его ответ */
  VOT_STEP_LIVE_NOT_CONFIRMED = 7, /* готовая дорожка не подтверждена как Live Voice */
  VOT_STEP_ABORTED = 8             /* шаг прервала программа */
};

typedef struct vot_translate_result {
  uint32_t size;
  int32_t kind;
  int32_t remaining_seconds;
  int32_t retry_after_seconds;
  int32_t live_confirmed;
  int32_t service_status; /* код состояния из ответа сервиса или -1 */
  char audio_url[4096];
  char translation_id[64];
  char message[512];
} vot_translate_result;

VOT_ENGINE_API const vot_engine_info* vot_engine_get_info(void);
VOT_ENGINE_API vot_engine* vot_engine_create(const vot_host* host);
VOT_ENGINE_API void vot_engine_destroy(vot_engine* engine);
/* Один шаг перевода части: при необходимости создаёт служебную сессию, отправляет запрос и трактует ответ.
 * Возвращает 0, если result заполнен. Потокобезопасна: одну сессию одновременно создаёт один поток. */
VOT_ENGINE_API int32_t vot_engine_translate(vot_engine* engine, const vot_translate_request* request,
                                            vot_translate_result* result);

#ifdef __cplusplus
}
#endif

#endif
