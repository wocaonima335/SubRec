#ifndef SUBREC_ASR_CAPI_H
#define SUBREC_ASR_CAPI_H

/* subrec_asr_engine.dll 的纯 C ABI（OBS 对齐版）。
 * - DLL 用 MSVC x64 /MT 构建，MinGW 主程序只依赖本头。跨 CRT 谁分配谁释放：
 *   句柄只由 DLL 的 subrec_asr_engine_destroy 释放；结果拷入调用方缓冲。
 *   配置字符串与 PCM 只在调用期间借用；不传 C++ 对象、FILE *，不依赖 errno。
 * - config、result 由调用方填写 struct_size = sizeof(对应结构)，字段只追加。
 * - 每个导出在 DLL 内捕获 C++ 异常，不跨边界抛出。返回状态的入口将 bad_alloc 转为 105，其他异常转为 106。
 * - 同一 engine 的 accept/mark_boundary/poll/flush 由单一工作线程串行调用；
 *   request_cancel、get_api_version、last_error 可在任意线程调用，错误信息为线程局部。
 * - 状态码与 subtitle::ErrorCode 数值一致，9xxx 为本 ABI 专用。
 */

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
    SUBREC_ASR_E_BUFFER_TOO_SMALL = 9001  /* 结果未出队，按所需长度和元素个数扩容后重试 */
};

typedef enum subrec_asr_result_kind {
    SUBREC_ASR_RESULT_FINAL = 0,
    SUBREC_ASR_RESULT_STREAM = 1
} subrec_asr_result_kind;

typedef struct subrec_asr_engine subrec_asr_engine;  /* 不透明句柄 */

typedef struct subrec_asr_config {
    uint32_t struct_size;
    const char *model_dir_utf8;          /* SenseVoice 模型目录 */
    const char *vad_model_utf8;          /* 全路径；NULL 或空串取引擎 DLL 同目录的 silero_vad.onnx */
    const char *language;                /* "zh"、"auto" 等 */
    int32_t num_threads;                 /* 只用于识别模型；0 = 1 */
    float vad_threshold;
    int32_t vad_min_speech_ms, vad_min_silence_ms, vad_speech_pad_ms, vad_max_segment_ms;
    const char *stream_model_dir_utf8;   /* NULL 或空串关闭流式草稿 */
    const char *stream_kind;             /* "paraformer"、"zipformer2-ctc"、"transducer"；"rolling" 用定稿模型出草稿，不需要 stream_model_dir */
    int32_t stream_rule1_ms, stream_rule2_ms, stream_rule3_ms;
} subrec_asr_config;

typedef struct subrec_asr_word {
    int64_t begin_ms, end_ms;            /* 录制时间轴绝对毫秒 */
    uint32_t text_offset, text_length;   /* 在 word_text 中的字节偏移与长度 */
    float prob;                          /* 负值表示未提供 */
} subrec_asr_word;

/* text、word_text 容量和长度按 UTF-8 字节计，不含结尾 0，按长度读取；words 按元素计。
 * 三个缓冲均由调用方提供，容量为 0 时对应指针可为 NULL。 */
typedef struct subrec_asr_result {
    uint32_t struct_size;
    int32_t kind;                        /* subrec_asr_result_kind */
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

/* 返回 SUBREC_ASR_CAPI_VERSION，与 legacy IPC 协议版本无关。 */
SUBREC_ASR_API uint32_t SUBREC_ASR_CALL subrec_asr_get_api_version(void);
/* 设置全局同步日志回调，fn 为 NULL 时注销。回调须快速返回、不得抛异常；user 须活到在途回调结束。 */
SUBREC_ASR_API void SUBREC_ASR_CALL subrec_asr_set_log_callback(subrec_asr_log_fn fn, void *user);
/* 加载 VAD、定稿和可选草稿模型。成功时写入句柄，失败时将有效的 *out 置 NULL。 */
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_create(
    const subrec_asr_config *config, subrec_asr_engine **out);
/* 在同一句柄的所有调用结束后释放它；传入 NULL 无操作。 */
SUBREC_ASR_API void SUBREC_ASR_CALL subrec_asr_engine_destroy(subrec_asr_engine *engine);
/* 从 first16k 起送入 count 个连续的 16 kHz 单声道 float 样本。 */
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_accept(
    subrec_asr_engine *engine, const float *pcm16k, size_t count, int64_t first16k);
/* 在时间轴跳变前强制封口，后续送样不得早于 at16k。 */
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_mark_boundary(
    subrec_asr_engine *engine, int64_t at16k);
/* 非阻塞。成功时 *has_result = 1 表示已填充 out 并出队一条，0 表示暂无结果；9001 时保留队首。 */
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_poll(
    subrec_asr_engine *engine, subrec_asr_result *out, int32_t *has_result);
/* 结束送样并将剩余结果入队，随后用 poll 取出。 */
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_flush(subrec_asr_engine *engine);
/* 只置原子标志，任意线程，不阻塞、不回调、不抛异常；不得与 destroy 并发。 */
SUBREC_ASR_API void SUBREC_ASR_CALL subrec_asr_engine_request_cancel(subrec_asr_engine *engine);
/* 复制当前线程最近的错误，返回所需字节数（含结尾 0）；buf 可为 NULL，容量不足时截断。 */
SUBREC_ASR_API uint32_t SUBREC_ASR_CALL subrec_asr_last_error(char *buf, uint32_t capacity);

/* 供 GetProcAddress / dlsym 使用的同签名函数指针类型。 */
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
