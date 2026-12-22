#include "petit/maa_api_dispatch.hpp"

#include <mutex>

#if !defined(_WIN32)
#  include <dlfcn.h>
#endif

namespace petit {

namespace {

#if !defined(_WIN32)
template <typename FnPtr>
bool load_sym(void* handle, const char* name, FnPtr& out, std::string& error_out) {
    (void)dlerror();
    void* raw = dlsym(handle, name);
    if (!raw) {
        const char* dlerr = dlerror();
        error_out = std::string("dlsym 缺少符号: ") + name;
        if (dlerr && dlerr[0] != '\0') {
            error_out += " (";
            error_out += dlerr;
            error_out += ")";
        }
        return false;
    }
    out = reinterpret_cast<FnPtr>(raw);
    return true;
}

bool load_common_syms(void* handle, MaaApiTable& t, std::string& err) {
    return load_sym(handle, "MaaControllerPostTouchDown", t.ControllerPostTouchDown, err) &&
           load_sym(handle, "MaaControllerPostTouchMove", t.ControllerPostTouchMove, err) &&
           load_sym(handle, "MaaControllerPostTouchUp", t.ControllerPostTouchUp, err) &&
           load_sym(handle, "MaaControllerPostSwipeV2", t.ControllerPostSwipeV2, err) &&
           load_sym(handle, "MaaControllerPostClickKey", t.ControllerPostClickKey, err) &&
           load_sym(handle, "MaaControllerPostInputText", t.ControllerPostInputText, err) &&
           load_sym(handle, "MaaControllerPostStartApp", t.ControllerPostStartApp, err) &&
           load_sym(handle, "MaaControllerPostScreencap", t.ControllerPostScreencap, err) &&
           load_sym(handle, "MaaControllerWait", t.ControllerWait, err) &&
           load_sym(handle, "MaaControllerCachedImage", t.ControllerCachedImage, err) &&
           load_sym(handle, "MaaControllerGetResolution", t.ControllerGetResolution, err) &&
           load_sym(handle, "MaaImageBufferCreate", t.ImageBufferCreate, err) &&
           load_sym(handle, "MaaImageBufferDestroy", t.ImageBufferDestroy, err) &&
           load_sym(handle, "MaaImageBufferIsEmpty", t.ImageBufferIsEmpty, err) &&
           load_sym(handle, "MaaImageBufferWidth", t.ImageBufferWidth, err) &&
           load_sym(handle, "MaaImageBufferHeight", t.ImageBufferHeight, err) &&
           load_sym(handle, "MaaImageBufferChannels", t.ImageBufferChannels, err) &&
           load_sym(handle, "MaaImageBufferGetRawData", t.ImageBufferGetRawData, err) &&
           load_sym(handle, "MaaImageBufferSetRawData", t.ImageBufferSetRawData, err) &&
           load_sym(handle, "MaaStringBufferCreate", t.StringBufferCreate, err) &&
           load_sym(handle, "MaaStringBufferDestroy", t.StringBufferDestroy, err) &&
           load_sym(handle, "MaaStringBufferIsEmpty", t.StringBufferIsEmpty, err) &&
           load_sym(handle, "MaaStringBufferGet", t.StringBufferGet, err) &&
           load_sym(handle, "MaaStringBufferSize", t.StringBufferSize, err) &&
           load_sym(handle, "MaaStringBufferSet", t.StringBufferSet, err) &&
           load_sym(handle, "MaaContextGetTasker", t.ContextGetTasker, err) &&
           load_sym(handle, "MaaContextRunRecognitionDirect", t.ContextRunRecognitionDirect, err) &&
           load_sym(handle, "MaaContextRunRecognition", t.ContextRunRecognition, err) &&
           load_sym(handle, "MaaTaskerGetController", t.TaskerGetController, err) &&
           load_sym(handle, "MaaTaskerGetResource", t.TaskerGetResource, err) &&
           load_sym(handle, "MaaTaskerGetRecognitionDetail", t.TaskerGetRecognitionDetail, err) &&
           load_sym(handle, "MaaTaskerPostStop", t.TaskerPostStop, err) &&
           load_sym(handle, "MaaTaskerStopping", t.TaskerStopping, err) &&
           load_sym(handle, "MaaResourceSetOption", t.ResourceSetOption, err) &&
           ([&]() {
               std::string ignored;
               (void)load_sym(handle, "MaaControllerGetInfo", t.ControllerGetInfo, ignored);
               return true;
           }());
}
#endif

} // namespace

bool MaaApiTable::has_common_api(std::string* missing_symbol) const {
    auto check = [&](bool present, const char* name) -> bool {
        if (!present && missing_symbol != nullptr) {
            *missing_symbol = name;
        }
        return present;
    };
    return check(ControllerPostTouchDown != nullptr, "MaaControllerPostTouchDown") &&
           check(ControllerPostTouchMove != nullptr, "MaaControllerPostTouchMove") &&
           check(ControllerPostTouchUp != nullptr, "MaaControllerPostTouchUp") &&
           check(ControllerPostSwipeV2 != nullptr, "MaaControllerPostSwipeV2") &&
           check(ControllerPostClickKey != nullptr, "MaaControllerPostClickKey") &&
           check(ControllerPostInputText != nullptr, "MaaControllerPostInputText") &&
           check(ControllerPostStartApp != nullptr, "MaaControllerPostStartApp") &&
           check(ControllerPostScreencap != nullptr, "MaaControllerPostScreencap") &&
           check(ControllerWait != nullptr, "MaaControllerWait") &&
           check(ControllerCachedImage != nullptr, "MaaControllerCachedImage") &&
           check(ControllerGetResolution != nullptr, "MaaControllerGetResolution") &&
           check(ImageBufferCreate != nullptr, "MaaImageBufferCreate") &&
           check(ImageBufferDestroy != nullptr, "MaaImageBufferDestroy") &&
           check(ImageBufferIsEmpty != nullptr, "MaaImageBufferIsEmpty") &&
           check(ImageBufferWidth != nullptr, "MaaImageBufferWidth") &&
           check(ImageBufferHeight != nullptr, "MaaImageBufferHeight") &&
           check(ImageBufferChannels != nullptr, "MaaImageBufferChannels") &&
           check(ImageBufferGetRawData != nullptr, "MaaImageBufferGetRawData") &&
           check(ImageBufferSetRawData != nullptr, "MaaImageBufferSetRawData") &&
           check(StringBufferCreate != nullptr, "MaaStringBufferCreate") &&
           check(StringBufferDestroy != nullptr, "MaaStringBufferDestroy") &&
           check(StringBufferIsEmpty != nullptr, "MaaStringBufferIsEmpty") &&
           check(StringBufferGet != nullptr, "MaaStringBufferGet") &&
           check(StringBufferSize != nullptr, "MaaStringBufferSize") &&
           check(StringBufferSet != nullptr, "MaaStringBufferSet") &&
           check(ContextGetTasker != nullptr, "MaaContextGetTasker") &&
           check(ContextRunRecognitionDirect != nullptr, "MaaContextRunRecognitionDirect") &&
           check(ContextRunRecognition != nullptr, "MaaContextRunRecognition") &&
           check(TaskerGetController != nullptr, "MaaTaskerGetController") &&
           check(TaskerGetResource != nullptr, "MaaTaskerGetResource") &&
           check(TaskerGetRecognitionDetail != nullptr, "MaaTaskerGetRecognitionDetail") &&
           check(TaskerPostStop != nullptr, "MaaTaskerPostStop") &&
           check(TaskerStopping != nullptr, "MaaTaskerStopping") &&
           check(ResourceSetOption != nullptr, "MaaResourceSetOption");
}

bool MaaApiTable::has_inproc_api(std::string* missing_symbol) const {
    if (!has_common_api(missing_symbol)) return false;
    if (ResourceRegisterCustomAction == nullptr) {
        if (missing_symbol) *missing_symbol = "MaaResourceRegisterCustomAction";
        return false;
    }
    if (ResourceUnregisterCustomAction == nullptr) {
        if (missing_symbol) *missing_symbol = "MaaResourceUnregisterCustomAction";
        return false;
    }
    if (ResourceRegisterCustomRecognition == nullptr) {
        if (missing_symbol) *missing_symbol = "MaaResourceRegisterCustomRecognition";
        return false;
    }
    if (ResourceUnregisterCustomRecognition == nullptr) {
        if (missing_symbol) *missing_symbol = "MaaResourceUnregisterCustomRecognition";
        return false;
    }
    return true;
}

bool MaaApiTable::has_agent_server_api(std::string* missing_symbol) const {
    if (!has_common_api(missing_symbol)) return false;
    if (AgentServerRegisterCustomAction == nullptr) {
        if (missing_symbol) *missing_symbol = "MaaAgentServerRegisterCustomAction";
        return false;
    }
    if (AgentServerRegisterCustomRecognition == nullptr) {
        if (missing_symbol) *missing_symbol = "MaaAgentServerRegisterCustomRecognition";
        return false;
    }
    if (AgentServerStartUp == nullptr) {
        if (missing_symbol) *missing_symbol = "MaaAgentServerStartUp";
        return false;
    }
    if (AgentServerJoin == nullptr) {
        if (missing_symbol) *missing_symbol = "MaaAgentServerJoin";
        return false;
    }
    if (AgentServerShutDown == nullptr) {
        if (missing_symbol) *missing_symbol = "MaaAgentServerShutDown";
        return false;
    }
    return true;
}

bool load_inproc_maa_api(MaaApiTable& out, std::string& error_out) {
    out = MaaApiTable{};
#if defined(_WIN32)
    error_out = "dlopen(libMaaFramework.so) 仅支持 POSIX/Android";
    return false;
#else
    static std::mutex s_cache_mutex;
    static bool s_cached = false;
    static MaaApiTable s_table{};
    std::lock_guard<std::mutex> lk(s_cache_mutex);
    if (s_cached) {
        out = s_table;
        return true;
    }

    void* handle = dlopen("libMaaFramework.so", RTLD_NOW | RTLD_NOLOAD);
    if (!handle) {
        handle = dlopen("libMaaFramework.so", RTLD_NOW);
    }
    if (!handle) {
        const char* dlerr = dlerror();
        error_out = std::string("dlopen(libMaaFramework.so) 失败: ") + (dlerr ? dlerr : "unknown");
        return false;
    }
    MaaApiTable loaded{};
    if (!load_common_syms(handle, loaded, error_out)) {
        return false;
    }
    if (!load_sym(handle, "MaaResourceRegisterCustomAction", loaded.ResourceRegisterCustomAction, error_out) ||
        !load_sym(handle, "MaaResourceUnregisterCustomAction", loaded.ResourceUnregisterCustomAction, error_out) ||
        !load_sym(handle, "MaaResourceRegisterCustomRecognition", loaded.ResourceRegisterCustomRecognition, error_out) ||
        !load_sym(handle, "MaaResourceUnregisterCustomRecognition", loaded.ResourceUnregisterCustomRecognition, error_out)) {
        return false;
    }
    s_table = loaded;
    s_cached = true;
    out = loaded;
    return true;
#endif
}

bool load_agent_server_maa_api(MaaApiTable& out, std::string& error_out) {
    out = MaaApiTable{};
#if defined(_WIN32)
    error_out = "dlopen(libMaaAgentServer.so) 仅支持 POSIX/Android";
    return false;
#else
    void* handle = dlopen("libMaaAgentServer.so", RTLD_NOW);
    if (!handle) {
        const char* dlerr = dlerror();
        error_out = std::string("dlopen(libMaaAgentServer.so) 失败: ") + (dlerr ? dlerr : "unknown");
        return false;
    }
    if (!load_common_syms(handle, out, error_out)) {
        return false;
    }
    if (!load_sym(handle, "MaaAgentServerRegisterCustomAction", out.AgentServerRegisterCustomAction, error_out) ||
        !load_sym(handle, "MaaAgentServerRegisterCustomRecognition", out.AgentServerRegisterCustomRecognition, error_out) ||
        !load_sym(handle, "MaaAgentServerStartUp", out.AgentServerStartUp, error_out) ||
        !load_sym(handle, "MaaAgentServerJoin", out.AgentServerJoin, error_out) ||
        !load_sym(handle, "MaaAgentServerShutDown", out.AgentServerShutDown, error_out)) {
        return false;
    }
    return true;
#endif
}

} // namespace petit
