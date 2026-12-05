/* Released into the public domain by Tré Dudman - 2026
 * For licensing and more info see https://github.com/Tremus/CPLUG */

// Emscripten + WebGPU (emdawnwebgpu: link with --use-port=emdawnwebgpu). The GUI draws into a <canvas>
// Graphics only so far: no input, cursor, clipboard or file dialogs yet

#include "window.h"

#include <emscripten.h>
#include <emscripten/html5.h>
#include <string.h>
#include <webgpu/webgpu.h>

// The canvas the GUI draws into. Emscripten's default shell names it "canvas"
#ifndef PW_WEB_CANVAS_SELECTOR
#define PW_WEB_CANVAS_SELECTOR "#canvas"
#endif

#ifndef PW_WEB_MAX_WINDOWS
#define PW_WEB_MAX_WINDOWS 8
#endif

// The browser picks the swapchain format from this list. RGBA8 is always allowed, so GUIs can share one pixel format
// across their framebuffers and the swapchain
#define PW_WEB_SWAPCHAIN_FORMAT WGPUTextureFormat_RGBA8Unorm

typedef struct PWWebWindow
{
    void*             plugin;
    CplugHostContext* host_ctx;
    void*             gui; // NULL until the device is ready

    WGPUSurface     surface;
    WGPUTexture     frame_texture; // Valid during pw_tick only
    WGPUTextureView frame_view;

    uint32_t width, height; // CSS pixels
    double   dpr;           // Device pixels per CSS pixel. The surface is width*dpr x height*dpr
    long     raf_id;
} PWWebWindow;

enum PWWebDeviceState
{
    PW_WEB_DEVICE_NONE,
    PW_WEB_DEVICE_PENDING,
    PW_WEB_DEVICE_READY,
    PW_WEB_DEVICE_FAILED,
};

// Requesting a device is async, so it can't happen inside cplug_createGUI. The first window starts the request, and
// every window created before it finishes waits here. One device is shared by all windows
static struct
{
    enum PWWebDeviceState state;

    WGPUInstance instance;
    WGPUAdapter  adapter;
    WGPUDevice   device;

    PWWebWindow* windows[PW_WEB_MAX_WINDOWS];
} g_pwweb;

// clang-format off
EM_JS(void, pwweb_show_error, (const char* selector, const char* msg), {
    const text   = UTF8ToString(msg);
    const canvas = document.querySelector(UTF8ToString(selector));
    const p      = document.createElement("p");
    p.textContent = text;
    if (canvas && canvas.parentNode)
        canvas.parentNode.insertBefore(p, canvas);
    else
        document.body.appendChild(p);
    console.error(text);
});
// clang-format on

static void pwweb_configure_surface(PWWebWindow* pw)
{
    const uint32_t px_width  = (uint32_t)(pw->width * pw->dpr + 0.5);
    const uint32_t px_height = (uint32_t)(pw->height * pw->dpr + 0.5);

    emscripten_set_element_css_size(PW_WEB_CANVAS_SELECTOR, pw->width, pw->height);
    emscripten_set_canvas_element_size(PW_WEB_CANVAS_SELECTOR, (int)px_width, (int)px_height);

    WGPUSurfaceConfiguration config = WGPU_SURFACE_CONFIGURATION_INIT;
    config.device                   = g_pwweb.device;
    config.format                   = PW_WEB_SWAPCHAIN_FORMAT;
    config.usage                    = WGPUTextureUsage_RenderAttachment;
    config.width                    = px_width;
    config.height                   = px_height;
    config.alphaMode                = WGPUCompositeAlphaMode_Opaque;
    config.presentMode              = WGPUPresentMode_Fifo;
    wgpuSurfaceConfigure(pw->surface, &config);
}

static bool pwweb_frame(double time, void* user)
{
    PWWebWindow* pw = user;
    PW_ASSERT(pw->gui);

    {
        // Moving the page to another monitor or zooming the browser changes the DPR. Resize the surface to match, and
        // tell the GUI so it recreates anything sized in device pixels
        const double dpr = emscripten_get_device_pixel_ratio();
        if (dpr != pw->dpr)
        {
            pw->dpr = dpr;
            pwweb_configure_surface(pw);

            PWEvent e = {
                .type             = PW_EVENT_RESIZE_UPDATE,
                .gui              = pw->gui,
                .resize.width     = pw->width,
                .resize.height    = pw->height,
                .resize.direction = PW_RESIZE_UNKNOWN,
            };
            pw_event(&e);
        }
    }

    WGPUSurfaceTexture surface_texture = WGPU_SURFACE_TEXTURE_INIT;
    wgpuSurfaceGetCurrentTexture(pw->surface, &surface_texture);
    const bool got_texture = surface_texture.status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal ||
                             surface_texture.status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal;
    if (got_texture)
    {
        pw->frame_texture = surface_texture.texture;
        pw->frame_view    = wgpuTextureCreateView(pw->frame_texture, NULL);

        pw_tick(pw->gui);

        wgpuTextureViewRelease(pw->frame_view);
        wgpuTextureRelease(pw->frame_texture);
        pw->frame_view    = NULL;
        pw->frame_texture = NULL;
    }
    // The browser presents the canvas when this callback returns. There's no wgpuSurfacePresent on the web

    pw->raf_id = emscripten_request_animation_frame(pwweb_frame, pw);
    return false;
}

static void pwweb_open_window(PWWebWindow* pw)
{
    WGPUEmscriptenSurfaceSourceCanvasHTMLSelector canvas_source = WGPU_EMSCRIPTEN_SURFACE_SOURCE_CANVAS_HTML_SELECTOR_INIT;
    canvas_source.selector = (WGPUStringView){PW_WEB_CANVAS_SELECTOR, WGPU_STRLEN};

    WGPUSurfaceDescriptor surface_desc = WGPU_SURFACE_DESCRIPTOR_INIT;
    surface_desc.nextInChain           = &canvas_source.chain;
    pw->surface                        = wgpuInstanceCreateSurface(g_pwweb.instance, &surface_desc);
    PW_ASSERT(pw->surface);

    pw->dpr = emscripten_get_device_pixel_ratio();
    pwweb_configure_surface(pw);

    pw->gui = pw_create_gui(pw->plugin, pw);
    PW_ASSERT(pw->gui);

    pw->raf_id = emscripten_request_animation_frame(pwweb_frame, pw);
}

static void pwweb_on_device_lost(
    WGPUDevice const*   device,
    WGPUDeviceLostReason reason,
    WGPUStringView       message,
    void*                userdata1,
    void*                userdata2)
{
    // Destroyed: the device was released on purpose
    if (reason == WGPUDeviceLostReason_Destroyed || reason == WGPUDeviceLostReason_CallbackCancelled)
        return;
    // TODO: re-acquire the device and recreate every GUI, as closing and reopening the editor does
    pwweb_show_error(PW_WEB_CANVAS_SELECTOR, "The graphics device was lost. Reload the page to continue.");
}

static void pwweb_on_uncaptured_error(
    WGPUDevice const* device,
    WGPUErrorType     type,
    WGPUStringView    message,
    void*             userdata1,
    void*             userdata2)
{
    emscripten_console_errorf("WebGPU error %d: %.*s", (int)type, (int)message.length, message.data);
}

static void pwweb_fail(const char* reason, WGPUStringView message)
{
    g_pwweb.state = PW_WEB_DEVICE_FAILED;
    if (message.data)
        emscripten_console_errorf("%s: %.*s", reason, (int)message.length, message.data);
    pwweb_show_error(
        PW_WEB_CANVAS_SELECTOR,
        "This browser can't run the plugin: WebGPU isn't available. Try a recent Chrome, Edge, Safari or Firefox.");
}

static void pwweb_on_device(
    WGPURequestDeviceStatus status,
    WGPUDevice              device,
    WGPUStringView          message,
    void*                   userdata1,
    void*                   userdata2)
{
    if (status != WGPURequestDeviceStatus_Success)
    {
        pwweb_fail("requestDevice failed", message);
        return;
    }
    g_pwweb.device = device;
    g_pwweb.state  = PW_WEB_DEVICE_READY;

    for (int i = 0; i < PW_WEB_MAX_WINDOWS; i++)
    {
        PWWebWindow* pw = g_pwweb.windows[i];
        if (pw && !pw->gui)
            pwweb_open_window(pw);
    }
}

static void pwweb_on_adapter(
    WGPURequestAdapterStatus status,
    WGPUAdapter              adapter,
    WGPUStringView           message,
    void*                    userdata1,
    void*                    userdata2)
{
    if (status != WGPURequestAdapterStatus_Success)
    {
        pwweb_fail("requestAdapter failed", message);
        return;
    }
    g_pwweb.adapter = adapter;

    WGPUDeviceDescriptor desc                  = WGPU_DEVICE_DESCRIPTOR_INIT;
    desc.deviceLostCallbackInfo.mode           = WGPUCallbackMode_AllowSpontaneous;
    desc.deviceLostCallbackInfo.callback       = pwweb_on_device_lost;
    desc.uncapturedErrorCallbackInfo.callback  = pwweb_on_uncaptured_error;

    WGPURequestDeviceCallbackInfo callback_info = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    callback_info.mode                          = WGPUCallbackMode_AllowSpontaneous;
    callback_info.callback                      = pwweb_on_device;
    wgpuAdapterRequestDevice(adapter, &desc, callback_info);
}

static void pwweb_request_device(void)
{
    g_pwweb.state    = PW_WEB_DEVICE_PENDING;
    g_pwweb.instance = wgpuCreateInstance(NULL);
    if (!g_pwweb.instance)
    {
        pwweb_fail("wgpuCreateInstance failed", (WGPUStringView){NULL, 0});
        return;
    }

    WGPURequestAdapterCallbackInfo callback_info = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    callback_info.mode                           = WGPUCallbackMode_AllowSpontaneous;
    callback_info.callback                       = pwweb_on_adapter;
    wgpuInstanceRequestAdapter(g_pwweb.instance, NULL, callback_info);
}

void* pw_get_wgpu_device(void* pw) { return g_pwweb.device; }
void* pw_get_wgpu_render_view(void* _pw)
{
    PWWebWindow* pw = _pw;
    return pw->frame_view;
}

void* pw_get_native_window(void* pw) { return (void*)PW_WEB_CANVAS_SELECTOR; }
void  pw_get_keyboard_focus(void* pw) {}
bool  pw_check_keyboard_focus(const void* pw) { return false; }
void  pw_release_keyboard_focus(void* pw) {}
void  pw_get_screen_size(uint32_t* width, uint32_t* height)
{
    *width  = (uint32_t)EM_ASM_INT({ return screen.width; });
    *height = (uint32_t)EM_ASM_INT({ return screen.height; });
}

// Like macOS: sizes are in CSS pixels, and the backing store is scaled by the device pixel ratio
float pw_get_content_scale_factor(void* pw) { return 1.0f; }
float pw_get_backing_scale_factor(void* _pw)
{
    PWWebWindow* pw = _pw;
    return (float)pw->dpr;
}

void pw_set_clipboard_text(void* pw, const char* text) {}
bool pw_get_clipboard_text(void* pw, char** out, size_t* len) { return false; }
void pw_free_clipboard_text(char* ptr) {}

void pw_set_mouse_cursor(void* pw, enum PWCursorType type) {}
void pw_beep() {}

void pw_drag_files(void* pw, const char* const* paths, uint32_t num_paths) {}

bool pw_choose_file(const struct PWChooseFileArgs* args) { return false; }

void* cplug_createGUI(CplugHostContext* host_ctx, void* userPlugin)
{
    int slot = -1;
    for (int i = 0; i < PW_WEB_MAX_WINDOWS && slot < 0; i++)
        if (g_pwweb.windows[i] == NULL)
            slot = i;
    if (slot < 0 || g_pwweb.state == PW_WEB_DEVICE_FAILED)
        return NULL;

    PWWebWindow* pw = PW_MALLOC(sizeof(*pw));
    memset(pw, 0, sizeof(*pw));
    pw->plugin   = userPlugin;
    pw->host_ctx = host_ctx;

    PWGetInfo info = {.type = PW_INFO_INIT_SIZE, .init_size.plugin = userPlugin};
    pw_get_info(&info);
    PW_ASSERT(info.init_size.width > 0);
    PW_ASSERT(info.init_size.height > 0);
    pw->width  = info.init_size.width;
    pw->height = info.init_size.height;

    g_pwweb.windows[slot] = pw;

    // The GUI itself is created once the device exists (pwweb_open_window)
    if (g_pwweb.state == PW_WEB_DEVICE_NONE)
        pwweb_request_device();
    else if (g_pwweb.state == PW_WEB_DEVICE_READY)
        pwweb_open_window(pw);

    return pw;
}

void cplug_destroyGUI(void* userGUI)
{
    PWWebWindow* pw = userGUI;
    for (int i = 0; i < PW_WEB_MAX_WINDOWS; i++)
        if (g_pwweb.windows[i] == pw)
            g_pwweb.windows[i] = NULL;

    if (pw->gui)
    {
        emscripten_cancel_animation_frame(pw->raf_id);
        pw_destroy_gui(pw->gui);
        wgpuSurfaceUnconfigure(pw->surface);
        wgpuSurfaceRelease(pw->surface);
    }
    PW_FREE(pw);
}

void cplug_setParent(void* userGUI, void* newParent) {}
void cplug_setVisible(void* userGUI, bool visible) {}
void cplug_setScaleFactor(void* userGUI, float scale) {}

void cplug_getSize(void* userGUI, uint32_t* width, uint32_t* height)
{
    PWWebWindow* pw = userGUI;
    *width          = pw->width;
    *height         = pw->height;
}

void cplug_checkSize(void* userGUI, uint32_t* width, uint32_t* height)
{
    PWWebWindow* pw   = userGUI;
    PWGetInfo    info = {
           .type                     = PW_INFO_CONSTRAIN_SIZE,
           .constrain_size.gui       = pw->gui,
           .constrain_size.width     = *width,
           .constrain_size.height    = *height,
           .constrain_size.direction = PW_RESIZE_UNKNOWN,
    };
    if (info.constrain_size.gui)
        pw_get_info(&info);
    *width  = info.constrain_size.width;
    *height = info.constrain_size.height;
}

bool cplug_setSize(void* userGUI, uint32_t width, uint32_t height)
{
    PWWebWindow* pw = userGUI;
    PW_ASSERT(width > 0);
    PW_ASSERT(height > 0);
    if (!pw->gui)
        return false;

    pw->width  = width;
    pw->height = height;
    pwweb_configure_surface(pw);

    PWEvent e = {
        .type             = PW_EVENT_RESIZE_UPDATE,
        .gui              = pw->gui,
        .resize.width     = width,
        .resize.height    = height,
        .resize.direction = PW_RESIZE_UNKNOWN,
    };
    pw_event(&e);
    return true;
}
