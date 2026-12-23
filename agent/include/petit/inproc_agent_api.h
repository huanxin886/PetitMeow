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
 * Legacy CLI entrypoint used by the thin libpetit_agent.so executable stub
 * (supports `--probe` and MaaAgentServer subprocess fallback).
 */
PETIT_INPROC_API int petit_agent_cli_main(int argc, char** argv);

#ifdef __cplusplus
} // extern "C"
#endif
