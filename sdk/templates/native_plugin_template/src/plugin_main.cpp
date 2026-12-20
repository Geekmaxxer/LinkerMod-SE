// LinkerMod-SE Native C++ Plugin Starter Template
// Compiles as a 32-bit x86 DLL against ONLY <lmse/lmse_api.h>.

#include <lmse/lmse_api.h>

#include <atomic>
#include <cstdint>
#include <cstdio>

namespace {

const LmseHostApi* g_api = nullptr;
std::atomic<uint32_t> g_drawCount{0};
uint32_t g_mapLoadHandle = 0;
uint32_t g_drawHandle = 0;

void LMSE_CALL OnMapLoad(const char* mapName, void*) {
    if (g_api && g_api->Log) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "Map loaded: %s", mapName ? mapName : "<unknown>");
        g_api->Log(LMSE_LOG_INFO, "my_lmse_plugin", buf);
    }
}

void LMSE_CALL OnDraw(const LmseRenderDrawInfo* info, void*) {
    if (info && info->structSize >= sizeof(LmseRenderDrawInfo)) {
        g_drawCount.fetch_add(1u, std::memory_order_relaxed);
    }
}

void LMSE_CALL GScr_MyPluginMultiply() {
    const auto* s = g_api->script;
    const int32_t a = (s->GetNumParam(LMSE_SCRIPT_SERVER) >= 1u) ? s->GetInt(0, LMSE_SCRIPT_SERVER) : 0;
    const int32_t b = (s->GetNumParam(LMSE_SCRIPT_SERVER) >= 2u) ? s->GetInt(1, LMSE_SCRIPT_SERVER) : 0;
    s->AddInt(a * b, LMSE_SCRIPT_SERVER);
}

} // namespace

extern "C" {

LMSE_EXPORT int LMSE_CALL LMSE_PluginQuery(LmsePluginInfo* outInfo) {
    if (!outInfo || outInfo->structSize < sizeof(LmsePluginInfo)) return 0;
    outInfo->structSize  = sizeof(LmsePluginInfo);
    outInfo->apiVersion  = LMSE_API_VERSION;
    outInfo->name        = "my_lmse_plugin";
    outInfo->author      = "Your Name";
    outInfo->version     = "1.0.0";
    outInfo->description = "Starter native plugin for LinkerMod-SE";
    outInfo->flags       = LMSE_PLUGIN_FLAG_NONE;
    return 1;
}

LMSE_EXPORT int LMSE_CALL LMSE_PluginLoad(const LmseHostApi* api) {
    if (!api || api->structSize < sizeof(LmseHostApi) || api->apiVersion != LMSE_API_VERSION) return 0;
    g_api = api;

    api->Log(LMSE_LOG_INFO, "my_lmse_plugin", "Loaded cleanly");
    api->script->RegisterServerFunction("myplugin_multiply", &GScr_MyPluginMultiply);
    g_mapLoadHandle = api->events->OnMapLoad(&OnMapLoad, nullptr);
    g_drawHandle = api->render->RegisterDrawCallback(&OnDraw, nullptr);
    return 1;
}

LMSE_EXPORT void LMSE_CALL LMSE_PluginUnload(void) {
    if (g_api) {
        if (g_api->events && g_mapLoadHandle) g_api->events->Unregister(g_mapLoadHandle);
        if (g_api->render && g_drawHandle)    g_api->render->UnregisterCallback(g_drawHandle);
        g_api = nullptr;
    }
}

} // extern "C"
