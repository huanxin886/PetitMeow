#pragma once

#include <stdint.h>

#if defined(PETIT_INPROC_AGENT_STATIC)
#  define PETIT_INPROC_API
#elif defined(_WIN32)
#  if defined(PETIT_INPROC_AGENT_EXPORTS)
#    define PETIT_INPROC_API __declspec(dllexport)
#  else
#    define PETIT_INPROC_API __declspec(dllimport)
#  endif
#else
#  define PETIT_INPROC_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * In-process agent log sink callback.
 *
 * @param line        UTF-8 single log line without trailing newline.
 * @param from_stderr Non-zero if emitted to stderr (warning/error), 0 for stdout
 *                    (including @@PETIT:* structured protocol lines).
 * @param user_data   Opaque pointer passed to petit_agent_inproc_register.
 */
typedef void (*PetitAgentLogCallback)(const char* line, int32_t from_stderr, void* user_data);

/**
 * Registers all Petit custom actions directly on an existing MaaResource* in-process,
 * completely bypassing MaaAgentClient/MaaAgentServer TCP/ZeroMQ loopback transport.
 *
 * @param maa_resource  Non-null MaaResource* handle created by libMaaFramework.so.
 * @param working_dir   Absolute path to the PI resource root directory (no chdir performed).
 * @param env_json      Optional JSON object string of key->value environment pairs
 *                      (e.g. PI_RESOURCE, PETIT_BACKEND_MODE, PETIT_SAFE_INSETS, ...).
 * @param log_cb        Optional log callback; if null, logs fall back to stdout/stderr.
 * @param user_data     Opaque context pointer forwarded to log_cb.
 * @return Opaque session handle on success, or NULL on failure.
 */
PETIT_INPROC_API void* petit_agent_inproc_register(void* maa_resource,
                                                   const char* working_dir,
                                                   const char* env_json,
                                                   PetitAgentLogCallback log_cb,
                                                   void* user_data);

/**
 * Unregisters all custom actions from the associated MaaResource* and frees the session.
 * Must be called before MaaResourceDestroy(maa_resource). Safe to call with NULL.
 */
PETIT_INPROC_API void petit_agent_inproc_unregister(void* handle);

/**
 * Signals the in-process runtime to stop ASAP (wakes sleep loops and sets should_stop).
 * Thread-safe and safe to call with NULL.
 */
PETIT_INPROC_API void petit_agent_inproc_request_stop(void* handle);

/**
 * Clears the stop flag before starting a subsequent task run on a reused session.
 * Thread-safe and safe to call with NULL.
 */
PETIT_INPROC_API void petit_agent_inproc_reset_stop(void* handle);

/**
 * Refreshes per-run tracing environment variables (PETIT_RUN_ID, PETIT_TRACE_ID, PETIT_SPAN_ID)
 * on a reused in-process session without tearing down custom actions or loaded ONNX sessions.
 * Keys omitted from env_json are explicitly cleared so stale IDs never leak across runs.
 * Thread-safe and safe to call with NULL.
 */
PETIT_INPROC_API void petit_agent_inproc_update_run_env(void* handle, const char* env_json);

/**
 * Returns the number of custom actions registered by this agent build (currently 46; covering 42 user tasks + 2 declarative pipeline leaves + aliases).
 */
PETIT_INPROC_API int32_t petit_agent_inproc_action_count(void);

/**
 * Toggles the real-time host audio stream state forwarded to knock & rhythm detectors.
 * Thread-safe; non-zero marks the audio stream active.
 */
PETIT_INPROC_API void petit_agent_inproc_set_audio_active(int32_t active);

/**
 * Feeds mono 16-bit signed PCM audio samples into the in-process knock & rhythm detectors.
 * Thread-safe; ignores invalid pointers, non-positive sample_count, or out-of-range sample rates.
 */
PETIT_INPROC_API void petit_agent_inproc_feed_audio_pcm16(const int16_t* samples,
                                                          int32_t sample_count,
                                                          int32_t sample_rate_hz);

/**
 * Callback invoked when in-process actions enter or leave an audio-consuming phase
 * (fishing knock/bite detection or rhythm audio), enabling on-demand AudioRecord start/stop.
 *
 * @param demanded  Non-zero when audio capture is needed, 0 when no active action needs audio.
 * @param user_data Opaque context pointer passed to petit_agent_inproc_set_audio_demand_callback.
 */
typedef void (*PetitAgentAudioDemandCallback)(int32_t demanded, void* user_data);

/**
 * Registers (or clears when cb is NULL) the host callback notified on audio demand transitions.
 * Thread-safe; invokes cb immediately with demanded=1 if an audio-consuming action is already active.
 */
PETIT_INPROC_API void petit_agent_inproc_set_audio_demand_callback(
    PetitAgentAudioDemandCallback cb,
    void* user_data);

/**
 * Disarms the global fishing knock/bite audio gate immediately (stops 200Hz FFT processing).
 * Thread-safe.
 */
PETIT_INPROC_API void petit_agent_inproc_disarm_knock_audio(void);

/**
 * Returns non-zero if the global fishing knock/bite audio gate is currently armed.
 * Thread-safe.
 */
PETIT_INPROC_API int32_t petit_agent_inproc_is_knock_audio_armed(void);

/**
 * Runs isolated ONNX Runtime inference benchmarks for models under models_dir
 * and returns a heap-allocated UTF-8 JSON report (ModelBenchmarkReport schema v1).
 * The caller MUST free the returned pointer via petit_agent_inproc_free_string().
 */
PETIT_INPROC_API char* petit_agent_inproc_run_onnx_benchmark(const char* models_dir,
                                                             int32_t threads,
                                                             int32_t warmup,
                                                             int32_t runs);

/**
 * Frees a heap string returned by petit_agent_inproc_* APIs. Safe to call with NULL.
 */
PETIT_INPROC_API void petit_agent_inproc_free_string(char* str);

/**
 * Legacy CLI entrypoint used by the thin libpetit_agent.so executable stub
 * (supports `--probe` and MaaAgentServer subprocess fallback).
 */
PETIT_INPROC_API int petit_agent_cli_main(int argc, char** argv);

#ifdef __cplusplus
} // extern "C"
#endif
