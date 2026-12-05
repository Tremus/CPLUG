/* Released into the public domain by Tré Dudman - 2026
 * For licensing and more info see https://github.com/Tremus/CPLUG */

// Creates the plugin and its GUI. No audio yet
// Emscripten. The page's main thread runs the GUI; audio will run in an AudioWorklet

#include <cplug.h>
#include <stdio.h>

static struct
{
    void* plugin;
    void* gui;
} g_app;

void Cplug_HostContext_SendParamEvent(CplugHostContext* ctx, const CplugEvent* e) {}
void Cplug_HostContext_Rescan(CplugHostContext* ctx, uint32_t flags) {}
bool Cplug_HostContext_GetHostName(CplugHostContext* ctx, char* buf, size_t buflen)
{
    snprintf(buf, buflen, "CPLUG Standalone Web");
    return true;
}
// A page can't resize the browser window, and the canvas size belongs to the GUI, so there's nothing to request.
// Always refuses. GUIs should hide their resize controls on the web
bool Cplug_HostContext_RequestResize(CplugHostContext* ctx, uint32_t width, uint32_t height) { return false; }
bool Cplug_HostContext_RegisterTimer(CplugHostContext* ctx, uint32_t periodMs, uint32_t* timerId) { return false; }
void Cplug_HostContext_UnregisterTimer(CplugHostContext* ctx, uint32_t timerId) {}
bool Cplug_HostContext_RegisterFd(CplugHostContext* ctx, int fd, uint32_t flags) { return false; }
void Cplug_HostContext_UnregisterFd(CplugHostContext* ctx, int fd) {}

int main(int argc, char** argv)
{
    static CplugHostContext host = {
        .type            = CPLUG_PLUGIN_IS_STANDALONE,
        .sendParamEvent  = Cplug_HostContext_SendParamEvent,
        .rescan          = Cplug_HostContext_Rescan,
        .getHostName     = Cplug_HostContext_GetHostName,
        .requestResize   = Cplug_HostContext_RequestResize,
        .registerTimer   = Cplug_HostContext_RegisterTimer,
        .unregisterTimer = Cplug_HostContext_UnregisterTimer,
        .registerFd      = Cplug_HostContext_RegisterFd,
        .unregisterFd    = Cplug_HostContext_UnregisterFd,
    };

    cplug_libraryLoad();
    g_app.plugin = cplug_createPlugin(&host);
    if (g_app.plugin)
    {
        // Returns at once. The window requests a WebGPU device, and creates the GUI when the device arrives
        g_app.gui = cplug_createGUI(&host, g_app.plugin);
    }
    // Returning from main keeps the runtime alive (EXIT_RUNTIME is off), so the plugin lives as long as the page
    return g_app.plugin ? 0 : 1;
}
