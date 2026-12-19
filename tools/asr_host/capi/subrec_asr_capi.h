#ifndef SUBREC_ASR_CAPI_H
#define SUBREC_ASR_CAPI_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  if defined(SUBREC_ASR_CAPI_BUILD)
#    define SUBREC_ASR_API __declspec(dllexport)
#  else
#    define SUBREC_ASR_API __declspec(dllimport)
#  endif
#  define SUBREC_ASR_CALL __cdecl
#else
#  define SUBREC_ASR_API __attribute__((visibility("default")))
#  define SUBREC_ASR_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SUBREC_ASR_CAPI_VERSION 1u

typedef int32_t subrec_asr_status;
enum {
    SUBREC_ASR_OK = 0,
    SUBREC_ASR_E_INVALID_ARGUMENT = 101,
    SUBREC_ASR_E_CANCELLED = 102,
    SUBREC_ASR_E_OUT_OF_MEMORY = 105,
    SUBREC_ASR_E_INTERNAL = 106,
    SUBREC_ASR_E_NOT_READY = 107,
    SUBREC_ASR_E_ENGINE_LOAD_FAILED = 303,
    SUBREC_ASR_E_CPU_UNSUPPORTED = 305,
    SUBREC_ASR_E_RECOGNIZE_FAILED = 306,
    SUBREC_ASR_E_VAD_LOAD_FAILED = 310,
    SUBREC_ASR_E_BUFFER_TOO_SMALL = 9001
};

typedef enum subrec_asr_result_kind {
    SUBREC_ASR_RESULT_FINAL = 0,
    SUBREC_ASR_RESULT_STREAM = 1
} subrec_asr_result_kind;

typedef struct subrec_asr_engine subrec_asr_engine;

typedef struct subrec_asr_config {
    uint32_t struct_size;
    const char *model_dir_utf8;
    const char *vad_model_utf8;
    const char *language;
    int32_t num_threads;
    float vad_threshold;
    int32_t vad_min_speech_ms, vad_min_silence_ms, vad_speech_pad_ms, vad_max_segment_ms;
    const char *stream_model_dir_utf8;
    const char *stream_kind;
    int32_t stream_rule1_ms, stream_rule2_ms, stream_rule3_ms;
} subrec_asr_config;

typedef struct subrec_asr_word {
    int64_t begin_ms, end_ms;
    uint32_t text_offset, text_length;
    float prob;
} subrec_asr_word;

typedef struct subrec_asr_result {
    uint32_t struct_size;
    int32_t kind;
    int64_t begin16k, end16k;
    int64_t utt;
    int32_t endpoint, forced_cut;
    float decode_ms;
    char language[16], emotion[32], event[32];
    char *text;
    uint32_t text_capacity, text_length;
    subrec_asr_word *words;
    uint32_t words_capacity, words_count;
    char *word_text;
    uint32_t word_text_capacity, word_text_length;
} subrec_asr_result;

typedef void (SUBREC_ASR_CALL *subrec_asr_log_fn)(int32_t level, const char *utf8, void *user);

SUBREC_ASR_API uint32_t SUBREC_ASR_CALL subrec_asr_get_api_version(void);
SUBREC_ASR_API void SUBREC_ASR_CALL subrec_asr_set_log_callback(subrec_asr_log_fn fn, void *user);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_create(
    const subrec_asr_config *config, subrec_asr_engine **out);
SUBREC_ASR_API void SUBREC_ASR_CALL subrec_asr_engine_destroy(subrec_asr_engine *engine);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_accept(
    subrec_asr_engine *engine, const float *pcm16k, size_t count, int64_t first16k);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_mark_boundary(
    subrec_asr_engine *engine, int64_t at16k);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_poll(
    subrec_asr_engine *engine, subrec_asr_result *out, int32_t *has_result);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_flush(subrec_asr_engine *engine);
SUBREC_ASR_API void SUBREC_ASR_CALL subrec_asr_engine_request_cancel(subrec_asr_engine *engine);
SUBREC_ASR_API uint32_t SUBREC_ASR_CALL subrec_asr_last_error(char *buf, uint32_t capacity);

typedef uint32_t (SUBREC_ASR_CALL *subrec_asr_get_api_version_fn)(void);
typedef void (SUBREC_ASR_CALL *subrec_asr_set_log_callback_fn)(subrec_asr_log_fn, void *);
typedef subrec_asr_status (SUBREC_ASR_CALL *subrec_asr_engine_create_fn)(const subrec_asr_config *, subrec_asr_engine **);
typedef void (SUBREC_ASR_CALL *subrec_asr_engine_destroy_fn)(subrec_asr_engine *);
typedef subrec_asr_status (SUBREC_ASR_CALL *subrec_asr_engine_accept_fn)(subrec_asr_engine *, const float *, size_t, int64_t);
typedef subrec_asr_status (SUBREC_ASR_CALL *subrec_asr_engine_mark_boundary_fn)(subrec_asr_engine *, int64_t);
typedef subrec_asr_status (SUBREC_ASR_CALL *subrec_asr_engine_poll_fn)(subrec_asr_engine *, subrec_asr_result *, int32_t *);
typedef subrec_asr_status (SUBREC_ASR_CALL *subrec_asr_engine_flush_fn)(subrec_asr_engine *);
typedef void (SUBREC_ASR_CALL *subrec_asr_engine_request_cancel_fn)(subrec_asr_engine *);
typedef uint32_t (SUBREC_ASR_CALL *subrec_asr_last_error_fn)(char *, uint32_t);

#ifdef __cplusplus
}
#endif

#endif
