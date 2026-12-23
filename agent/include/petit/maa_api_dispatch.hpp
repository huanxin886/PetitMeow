#pragma once

#include <cstdint>
#include <string>

#if defined(PETIT_HAS_MAA_SDK)
#  include <MaaAgentServer/MaaAgentServerAPI.h>
#  include <MaaFramework/MaaAPI.h>
#else
#  ifndef MAA_CALL
#    define MAA_CALL
#  endif
typedef uint8_t MaaBool;
typedef uint64_t MaaSize;
typedef int64_t MaaId;
typedef MaaId MaaCtrlId;
typedef MaaId MaaResId;
typedef MaaId MaaTaskId;
typedef MaaId MaaRecoId;
#  ifndef MaaInvalidId
#    define MaaInvalidId ((MaaId)0)
#  endif
typedef struct MaaStringBuffer MaaStringBuffer;
typedef struct MaaImageBuffer MaaImageBuffer;
typedef struct MaaImageListBuffer MaaImageListBuffer;
typedef struct MaaResource MaaResource;
typedef struct MaaController MaaController;
typedef struct MaaTasker MaaTasker;
typedef struct MaaContext MaaContext;
typedef int32_t MaaStatus;
enum {
    MaaStatus_Invalid = 0,
    MaaStatus_Pending = 1000,
    MaaStatus_Running = 2000,
    MaaStatus_Succeeded = 3000,
    MaaStatus_Failed = 4000,
};
typedef int32_t MaaOption;
typedef void* MaaOptionValue;
typedef uint64_t MaaOptionValueSize;
typedef MaaOption MaaResOption;
typedef int32_t MaaInferenceExecutionProvider;
enum {
    MaaResOption_Invalid = 0,
    MaaResOption_InferenceDevice = 1,
    MaaResOption_InferenceExecutionProvider = 2,
};
typedef struct MaaRect {
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
} MaaRect;
typedef MaaBool(MAA_CALL* MaaCustomRecognitionCallback)(
    MaaContext* context,
    MaaTaskId task_id,
    const char* node_name,
    const char* custom_recognition_name,
    const char* custom_recognition_param,
    const MaaImageBuffer* image,
    const MaaRect* roi,
    void* trans_arg,
    MaaRect* out_box,
    MaaStringBuffer* out_detail);
typedef MaaBool(MAA_CALL* MaaCustomActionCallback)(
    MaaContext* context,
    MaaTaskId task_id,
    const char* node_name,
    const char* custom_action_name,
    const char* custom_action_param,
    MaaRecoId reco_id,
    const MaaRect* box,
    void* trans_arg);
#endif

namespace petit {

/**
 * Runtime-resolved MaaFramework / MaaAgentServer C API dispatch table.
 *
 * By resolving symbols via dlopen/dlsym instead of linking libMaaFramework.so or
 * libMaaAgentServer.so at build time, a single shared library (libpetit_agent_inproc.so)
 * can serve BOTH in-process registration (against libMaaFramework.so) AND legacy CLI
 * subprocess mode (against libMaaAgentServer.so) with zero symbol conflicts and zero
 * binary duplication.
 */
struct MaaApiTable {
    // Controller
    MaaCtrlId(MAA_CALL* ControllerPostTouchDown)(MaaController*, int32_t, int32_t, int32_t, int32_t) = nullptr;
    MaaCtrlId(MAA_CALL* ControllerPostTouchMove)(MaaController*, int32_t, int32_t, int32_t, int32_t) = nullptr;
    MaaCtrlId(MAA_CALL* ControllerPostTouchUp)(MaaController*, int32_t) = nullptr;
    MaaCtrlId(MAA_CALL* ControllerPostSwipeV2)(MaaController*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) = nullptr;
    MaaCtrlId(MAA_CALL* ControllerPostClickKey)(MaaController*, int32_t) = nullptr;
    MaaCtrlId(MAA_CALL* ControllerPostInputText)(MaaController*, const char*) = nullptr;
    MaaCtrlId(MAA_CALL* ControllerPostStartApp)(MaaController*, const char*) = nullptr;
    MaaCtrlId(MAA_CALL* ControllerPostScreencap)(MaaController*) = nullptr;
    MaaStatus(MAA_CALL* ControllerWait)(const MaaController*, MaaCtrlId) = nullptr;
    MaaBool(MAA_CALL* ControllerCachedImage)(const MaaController*, MaaImageBuffer*) = nullptr;
    MaaBool(MAA_CALL* ControllerGetResolution)(const MaaController*, int32_t*, int32_t*) = nullptr;
    MaaBool(MAA_CALL* ControllerGetInfo)(const MaaController*, MaaStringBuffer*) = nullptr;

    // ImageBuffer
    MaaImageBuffer*(MAA_CALL* ImageBufferCreate)(void) = nullptr;
    void(MAA_CALL* ImageBufferDestroy)(MaaImageBuffer*) = nullptr;
    MaaBool(MAA_CALL* ImageBufferIsEmpty)(const MaaImageBuffer*) = nullptr;
    int32_t(MAA_CALL* ImageBufferWidth)(const MaaImageBuffer*) = nullptr;
    int32_t(MAA_CALL* ImageBufferHeight)(const MaaImageBuffer*) = nullptr;
    int32_t(MAA_CALL* ImageBufferChannels)(const MaaImageBuffer*) = nullptr;
    void*(MAA_CALL* ImageBufferGetRawData)(const MaaImageBuffer*) = nullptr;
    MaaBool(MAA_CALL* ImageBufferSetRawData)(MaaImageBuffer*, void*, int32_t, int32_t, int32_t) = nullptr;

    // StringBuffer
    MaaStringBuffer*(MAA_CALL* StringBufferCreate)(void) = nullptr;
    void(MAA_CALL* StringBufferDestroy)(MaaStringBuffer*) = nullptr;
    MaaBool(MAA_CALL* StringBufferIsEmpty)(const MaaStringBuffer*) = nullptr;
    const char*(MAA_CALL* StringBufferGet)(const MaaStringBuffer*) = nullptr;
    MaaSize(MAA_CALL* StringBufferSize)(const MaaStringBuffer*) = nullptr;
    MaaBool(MAA_CALL* StringBufferSet)(MaaStringBuffer*, const char*) = nullptr;

    // Context
    MaaTasker*(MAA_CALL* ContextGetTasker)(const MaaContext*) = nullptr;
    MaaRecoId(MAA_CALL* ContextRunRecognitionDirect)(MaaContext*, const char*, const char*, const MaaImageBuffer*) = nullptr;
    MaaRecoId(MAA_CALL* ContextRunRecognition)(MaaContext*, const char*, const char*, const MaaImageBuffer*) = nullptr;

    // Tasker
    MaaController*(MAA_CALL* TaskerGetController)(const MaaTasker*) = nullptr;
    MaaResource*(MAA_CALL* TaskerGetResource)(const MaaTasker*) = nullptr;
    MaaBool(MAA_CALL* TaskerGetRecognitionDetail)(
        const MaaTasker*, MaaRecoId, MaaStringBuffer*, MaaStringBuffer*,
        MaaBool*, MaaRect*, MaaStringBuffer*, MaaImageBuffer*, MaaImageListBuffer*) = nullptr;
    MaaTaskId(MAA_CALL* TaskerPostStop)(MaaTasker*) = nullptr;
    MaaBool(MAA_CALL* TaskerStopping)(const MaaTasker*) = nullptr;

    // Resource
    MaaBool(MAA_CALL* ResourceSetOption)(MaaResource*, MaaResOption, MaaOptionValue, MaaOptionValueSize) = nullptr;
    MaaBool(MAA_CALL* ResourceRegisterCustomAction)(MaaResource*, const char*, MaaCustomActionCallback, void*) = nullptr;
    MaaBool(MAA_CALL* ResourceUnregisterCustomAction)(MaaResource*, const char*) = nullptr;
    MaaBool(MAA_CALL* ResourceRegisterCustomRecognition)(MaaResource*, const char*, MaaCustomRecognitionCallback, void*) = nullptr;
    MaaBool(MAA_CALL* ResourceUnregisterCustomRecognition)(MaaResource*, const char*) = nullptr;

    // AgentServer (only populated in legacy subprocess mode)
    MaaBool(MAA_CALL* AgentServerRegisterCustomAction)(const char*, MaaCustomActionCallback, void*) = nullptr;
    MaaBool(MAA_CALL* AgentServerRegisterCustomRecognition)(const char*, MaaCustomRecognitionCallback, void*) = nullptr;
    MaaBool(MAA_CALL* AgentServerStartUp)(const char*) = nullptr;
    void(MAA_CALL* AgentServerJoin)(void) = nullptr;
    void(MAA_CALL* AgentServerShutDown)(void) = nullptr;

    bool has_common_api(std::string* missing_symbol = nullptr) const;
    bool has_inproc_api(std::string* missing_symbol = nullptr) const;
    bool has_agent_server_api(std::string* missing_symbol = nullptr) const;
};

/**
 * Resolves all in-process symbols from already-loaded (or freshly opened) libMaaFramework.so.
 */
bool load_inproc_maa_api(MaaApiTable& out, std::string& error_out);

/**
 * Resolves all subprocess symbols from libMaaAgentServer.so.
 */
bool load_agent_server_maa_api(MaaApiTable& out, std::string& error_out);

} // namespace petit
