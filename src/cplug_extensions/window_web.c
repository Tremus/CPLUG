/* Released into the public domain by Tré Dudman - 2026
 * For licensing and more info see https://github.com/Tremus/CPLUG */

// Emscripten + WebGPU (emdawnwebgpu: link with --use-port=emdawnwebgpu). The GUI draws into a <canvas>
// Mouse, wheel, keyboard, focus, cursor, clipboard and open file dialogs work. Save and folder dialogs don't exist

#include "window.h"

#include <emscripten.h>
#include <emscripten/html5.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <webgpu/webgpu.h>

// The canvas the GUI draws into. Emscripten's default shell names it "canvas"
#ifndef PW_WEB_CANVAS_SELECTOR
#define PW_WEB_CANVAS_SELECTOR "#canvas"
#endif

#ifndef PW_WEB_MAX_WINDOWS
#define PW_WEB_MAX_WINDOWS 32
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

    bool     mouse_inside; // Mouse is over the canvas
    uint32_t buttons_down; // PW_MOD_XXX_BUTTON pressed on the canvas. The canvas holds pointer capture while any are
    uint32_t paste_mods;   // Modifiers of the last Ctrl/Cmd+V. Its key down is sent from the paste event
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

    bool is_mac; // Cmd is the platform ctrl key

    // Reading the clipboard is async and asks permission, so the last pasted or copied text is kept here instead.
    // PW_MALLOC'd, or NULL
    char* clipboard;

    // The open file dialog in progress. Only one at a time
    pw_choose_file_callback choose_file_callback;
    void*                   choose_file_data;
    uint32_t                choose_file_count; // Names the folder each pick is copied into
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

    pw_tick(pw->gui);

    if (pw->frame_view)
    {
        wgpuTextureViewRelease(pw->frame_view);
        pw->frame_view = NULL;
    }
    if (pw->frame_texture)
    {
        wgpuTextureRelease(pw->frame_texture);
        pw->frame_texture = NULL;
    }
    // The browser presents the canvas when this callback returns. There's no wgpuSurfacePresent on the web

    pw->raf_id = emscripten_request_animation_frame(pwweb_frame, pw);
    return false;
}

// Pointer Events with pointer capture, like SetCapture on Windows. Scopes all mouse events to our canvas while a button
// is held. Other elements on the page get no hover until the button is released.
// Mouse, pen and the first touch all arrive here. Extra touches are ignored
// event_type: 0 down, 1 up, 2 move, 3 enter, 4 leave, 5 lost. button: 0 left, 1 middle, 2 right, -1 none
// Lost means the pointerup may never come: capture was taken away, the window lost focus or the page was hidden (eg.
// a click opened a new tab)
// clang-format off
EM_JS(void, pwweb_set_pointer_listeners, (const char* selector, void* pw, int on), {
    const canvas = document.querySelector(UTF8ToString(selector));
    if (canvas.pwwebPointer)
    {
        for (const [ name, fn ] of canvas.pwwebPointer)
            canvas.removeEventListener(name, fn);
        canvas.pwwebPointer = null;
    }
    if (canvas.pwwebLost)
    {
        canvas.removeEventListener("lostpointercapture", canvas.pwwebLost);
        window.removeEventListener("blur", canvas.pwwebLost);
        document.removeEventListener("visibilitychange", canvas.pwwebLost);
        canvas.pwwebLost = null;
    }
    if (!on)
        return;

    const send = (type, e, button) => {
        const r    = canvas.getBoundingClientRect();
        _pwweb_on_pointer(
            pw, type, e.clientX - r.left, e.clientY - r.top, button, e.buttons,
            e.ctrlKey, e.shiftKey, e.altKey, e.metaKey, e.timeStamp);
    };
    // MouseEvent.button index → MouseEvent.buttons bit
    const button_bit = [ 1, 4, 2 ];

    const listeners = [
        [
            "pointerdown",
            (e) => {
                if (!e.isPrimary)
                    return;
                canvas.setPointerCapture(e.pointerId);
                // Stops the compatibility mouse events, so no text selection or middle click autoscroll
                e.preventDefault();
                send(0, e, e.button);
            }
        ],
        [
            "pointermove",
            (e) => {
                if (!e.isPrimary)
                    return;
                // Pressing or releasing a second button while one is held is a move with e.button set
                if (e.button >= 0 && e.button <= 2)
                    send((e.buttons & button_bit[e.button]) ? 0 : 1, e, e.button);
                else
                    send(2, e, -1);
            }
        ],
        [ "pointerup", (e) => { if (e.isPrimary) send(1, e, e.button); } ],
        // The browser took the pointer (eg. a touch turned into a scroll). Release every button
        [ "pointercancel", (e) => { if (e.isPrimary) send(1, e, -1); } ],
        [ "pointerenter", (e) => { if (e.isPrimary) send(3, e, -1); } ],
        [ "pointerleave", (e) => { if (e.isPrimary) send(4, e, -1); } ],
    ];
    for (const [ name, fn ] of listeners)
        canvas.addEventListener(name, fn);
    canvas.pwwebPointer = listeners;

    // Does nothing unless a button is still held. After a normal pointerup there's nothing left to release
    canvas.pwwebLost = () => _pwweb_on_pointer(pw, 5, -1, -1, -1, 0, false, false, false, false, performance.now());
    canvas.addEventListener("lostpointercapture", canvas.pwwebLost);
    window.addEventListener("blur", canvas.pwwebLost);
    document.addEventListener("visibilitychange", canvas.pwwebLost);
});
// Focusable, so it receives key events. No context menu, so right clicks reach the GUI
EM_JS(void, pwweb_init_canvas, (const char* selector), {
    const canvas = document.querySelector(UTF8ToString(selector));
    canvas.tabIndex = 0;
    canvas.style.outline = "none";
    // Touches go to the GUI instead of scrolling or zooming the page
    canvas.style.touchAction = "none";
    if (!canvas.pwwebNoContextMenu)
    {
        canvas.pwwebNoContextMenu = true;
        canvas.addEventListener("contextmenu", (e) => e.preventDefault());
    }
});
EM_JS(int, pwweb_is_mac, (void), { return navigator.platform.indexOf("Mac") >= 0 ? 1 : 0; });
EM_JS(void, pwweb_focus_canvas, (const char* selector, int focus), {
    const canvas = document.querySelector(UTF8ToString(selector));
    if (focus)
        canvas.focus({preventScroll : true});
    else
        canvas.blur();
});
EM_JS(int, pwweb_canvas_has_focus, (const char* selector), {
    return document.activeElement === document.querySelector(UTF8ToString(selector)) ? 1 : 0;
});
EM_JS(void, pwweb_set_cursor, (const char* selector, const char* cursor), {
    document.querySelector(UTF8ToString(selector)).style.cursor = UTF8ToString(cursor);
});
// clang-format on

static uint32_t pwweb_build_key_modifiers(bool ctrl, bool shift, bool alt, bool meta)
{
    uint32_t mods = 0;
    // On a Mac, Cmd is the platform ctrl key (PW_MOD_PLATFORM_KEY_CTRL == PW_MOD_KEY_CTRL on web), and Control is
    // passed on as PW_MOD_KEY_CMD so it isn't lost
    if (g_pwweb.is_mac)
    {
        if (meta)
            mods |= PW_MOD_KEY_CTRL;
        if (ctrl)
            mods |= PW_MOD_KEY_CMD;
    }
    else if (ctrl)
        mods |= PW_MOD_KEY_CTRL;
    if (shift)
        mods |= PW_MOD_KEY_SHIFT;
    if (alt)
        mods |= PW_MOD_KEY_ALT;
    return mods;
}

static uint32_t pwweb_mouse_modifiers(const EmscriptenMouseEvent* me)
{
    uint32_t mods = pwweb_build_key_modifiers(me->ctrlKey, me->shiftKey, me->altKey, me->metaKey);
    // MouseEvent.buttons: 1 left, 2 right, 4 middle. Same bits as PW_MOD_XXX_BUTTON
    mods |= (uint32_t)me->buttons & (PW_MOD_LEFT_BUTTON | PW_MOD_RIGHT_BUTTON | PW_MOD_MIDDLE_BUTTON);
    return mods;
}

// PointerEvent.buttons is passed straight through as PW_MOD_XXX_BUTTON
_Static_assert(PW_MOD_LEFT_BUTTON == 1 && PW_MOD_RIGHT_BUTTON == 2 && PW_MOD_MIDDLE_BUTTON == 4, "DOM buttons bits");

// Called from the pointer listeners in pwweb_set_pointer_listeners
EMSCRIPTEN_KEEPALIVE void pwweb_on_pointer(
    PWWebWindow* pw,
    int          event_type,
    double       x,
    double       y,
    int          button,
    int          buttons,
    bool         ctrl,
    bool         shift,
    bool         alt,
    bool         meta,
    double       ms)
{
    if (!pw->gui)
        return;

    const uint32_t button_mask  = PW_MOD_LEFT_BUTTON | PW_MOD_RIGHT_BUTTON | PW_MOD_MIDDLE_BUTTON;
    uint32_t       mods         = pwweb_build_key_modifiers(ctrl, shift, alt, meta);
    mods                       |= (uint32_t)buttons & button_mask;

    PWEvent e = {
        .gui                            = pw->gui,
        .mouse.x                        = (float)x,
        .mouse.y                        = (float)y,
        .mouse.modifiers                = mods,
        .mouse.time_ms                  = (uint32_t)ms,
        .mouse.double_click_interval_ms = 500, // Browsers don't expose the OS setting. 500ms is the Windows default
    };

    // PointerEvent.button: 0 left, 1 middle, 2 right. -1 on release means every held button (pointercancel)
    uint32_t released = 0;
    if (event_type == 0 || event_type == 1)
    {
        uint32_t bit = 0;
        if (button == 0)
            bit = PW_MOD_LEFT_BUTTON;
        else if (button == 1)
            bit = PW_MOD_MIDDLE_BUTTON;
        else if (button == 2)
            bit = PW_MOD_RIGHT_BUTTON;
        else if (event_type == 1)
            bit = pw->buttons_down;

        if (event_type == 0 && bit)
        {
            pw->buttons_down  |= bit;
            e.mouse.modifiers |= bit;
            e.type             = bit == PW_MOD_LEFT_BUTTON    ? PW_EVENT_MOUSE_LEFT_DOWN
                                 : bit == PW_MOD_RIGHT_BUTTON ? PW_EVENT_MOUSE_RIGHT_DOWN
                                                              : PW_EVENT_MOUSE_MIDDLE_DOWN;
            pwweb_focus_canvas(PW_WEB_CANVAS_SELECTOR, 1); // preventDefault on pointerdown stops the browser doing it
            pw_event(&e);
        }
        if (event_type == 1)
            released = bit & pw->buttons_down;
    }
    else if (event_type == 2)
    {
        e.type = PW_EVENT_MOUSE_MOVE;
        pw_event(&e);
    }
    else if (event_type == 5)
    {
        released = pw->buttons_down;
    }
    else if (event_type == 3 && !pw->mouse_inside)
    {
        e.type           = PW_EVENT_MOUSE_ENTER;
        pw->mouse_inside = true;
        pw_event(&e);
    }

    // One up event per released button
    const uint32_t order[] = {PW_MOD_LEFT_BUTTON, PW_MOD_RIGHT_BUTTON, PW_MOD_MIDDLE_BUTTON};
    for (int i = 0; i < 3; i++)
    {
        const uint32_t bit = order[i];
        if ((released & bit) == 0)
            continue;
        pw->buttons_down  &= ~bit;
        e.mouse.modifiers &= ~bit;
        e.type             = bit == PW_MOD_LEFT_BUTTON    ? PW_EVENT_MOUSE_LEFT_UP
                             : bit == PW_MOD_RIGHT_BUTTON ? PW_EVENT_MOUSE_RIGHT_UP
                                                          : PW_EVENT_MOUSE_MIDDLE_UP;
        pw_event(&e);
    }

    // Capture holds back pointerleave until the release. Browsers differ on whether it comes straight after the
    // release or on the next move, so a release outside the canvas sends the exit itself. GUIs treat an exit as
    // losing the mouse and cancel any drag, so never send one while a button is down
    const bool is_inside = x >= 0 && y >= 0 && x < (double)pw->width && y < (double)pw->height;
    const bool exited    = event_type == 4 || (event_type == 1 && !is_inside) || (event_type == 5 && released);
    if (exited && pw->mouse_inside && !pw->buttons_down)
    {
        e.type           = PW_EVENT_MOUSE_EXIT;
        pw->mouse_inside = false;
        pw_event(&e);
    }
}

static bool pwweb_on_wheel(int event_type, const EmscriptenWheelEvent* we, void* user)
{
    PWWebWindow* pw = user;
    if (!pw->gui)
        return false;

    // Windows' WM_MOUSEWHEEL units: 120 per notch, positive is away from the user. DOM deltas are positive down/right.
    // A notch is ~100px in pixel mode (Chrome, Safari), 3 lines in line mode (Firefox).
    // Touchpads also arrive in pixel mode, and the browser doesn't say which device sent the event
    double scale = 1.2;
    if (we->deltaMode == DOM_DELTA_LINE)
        scale = 40;
    else if (we->deltaMode == DOM_DELTA_PAGE)
        scale = 120;

    PWEvent e = {
        .type                           = PW_EVENT_MOUSE_WHEEL,
        .gui                            = pw->gui,
        .mouse.x                        = (float)(-we->deltaX * scale),
        .mouse.y                        = (float)(-we->deltaY * scale),
        .mouse.modifiers                = pwweb_mouse_modifiers(&we->mouse),
        .mouse.time_ms                  = (uint32_t)we->mouse.timestamp,
        .mouse.double_click_interval_ms = 500,
    };
    pw_event(&e);
    // Stop the page scrolling (or zooming, on ctrl+wheel and trackpad pinch) under the canvas
    return true;
}

static bool pwweb_on_key(int event_type, const EmscriptenKeyboardEvent* ke, void* user)
{
    PWWebWindow* pw = user;
    if (!pw->gui)
        return false;

    const uint32_t mods = pwweb_build_key_modifiers(ke->ctrlKey, ke->shiftKey, ke->altKey, ke->metaKey) |
                          (ke->repeat ? PW_MOD_KEY_REPEAT : 0);

    // KeyboardEvent.keyCode is the Windows VK code, except for a few punctuation keys in Firefox
    uint32_t key = ke->keyCode;
    if (key == 59)
        key = PW_KEY_OEM_1;
    else if (key == 61)
        key = PW_KEY_PLUS;
    else if (key == 173)
        key = PW_KEY_MINUS;

    // Ctrl/Cmd+V fires keydown before paste, so the clipboard text isn't known yet. The key down is sent from the paste
    // event instead (pwweb_on_paste), once the text is cached
    const bool platform_shortcut = ke->ctrlKey || ke->metaKey;
    if (event_type == EMSCRIPTEN_EVENT_KEYDOWN && platform_shortcut && key == PW_KEY_V)
    {
        pw->paste_mods = mods;
        return false;
    }

    PWEvent e = {
        .type            = event_type == EMSCRIPTEN_EVENT_KEYDOWN ? PW_EVENT_KEY_DOWN : PW_EVENT_KEY_UP,
        .gui             = pw->gui,
        .key.virtual_key = (enum PWVirtualKey)key,
        .key.modifiers   = mods,
    };
    bool consumed = pw_event(&e);

    // KeyboardEvent.key is the produced character when it's one code point, and a name ("Enter", "ArrowLeft") when
    // it isn't. Shortcuts with ctrl or cmd aren't text, as on the desktop
    if (event_type == EMSCRIPTEN_EVENT_KEYDOWN && !platform_shortcut)
    {
        const unsigned char* k   = (const unsigned char*)ke->key;
        int                  len = 0;
        if (k[0] < 0x80)
            len = 1;
        else if ((k[0] & 0xE0) == 0xC0)
            len = 2;
        else if ((k[0] & 0xF0) == 0xE0)
            len = 3;
        else if ((k[0] & 0xF8) == 0xF0)
            len = 4;

        const bool single_char = k[0] >= 0x20 && k[0] != 0x7F && len > 0 && k[len] == 0;
        if (single_char)
        {
            // UTF-8 bytes packed into the int, as on Windows and macOS
            PWEvent te = {
                .type           = PW_EVENT_TEXT,
                .gui            = pw->gui,
                .text.modifiers = mods,
            };
            memcpy(&te.text.codepoint, k, len);
            bool text_consumed  = pw_event(&te);
            consumed           |= text_consumed;
        }
    }

    // Leave copy, cut and paste to the browser so its clipboard events still fire
    if (platform_shortcut && (key == PW_KEY_C || key == PW_KEY_V || key == PW_KEY_X))
        return false;
    return consumed;
}

static bool pwweb_on_blur(int event_type, const EmscriptenFocusEvent* fe, void* user)
{
    PWWebWindow* pw = user;
    if (!pw->gui)
        return false;

    PWEvent e = {.type = PW_EVENT_KEY_FOCUS_LOST, .gui = pw->gui};
    pw_event(&e);
    return false;
}

// Called from the paste listener. text was malloc'd by stringToNewUTF8. PW_MALLOC may be another allocator, so copy it
EMSCRIPTEN_KEEPALIVE void pwweb_on_paste(PWWebWindow* pw, char* text)
{
    const size_t len = strlen(text);
    char*        cpy = PW_MALLOC(len + 1);
    memcpy(cpy, text, len + 1);
    free(text);
    if (g_pwweb.clipboard)
        PW_FREE(g_pwweb.clipboard);
    g_pwweb.clipboard = cpy;

    if (!pw->gui)
        return;
    PWEvent e = {
        .type            = PW_EVENT_KEY_DOWN,
        .gui             = pw->gui,
        .key.virtual_key = PW_KEY_V,
        .key.modifiers   = pw->paste_mods ? pw->paste_mods : PW_MOD_PLATFORM_KEY_CTRL,
    };
    pw_event(&e);
}

// The paste event also fires for the browser's Edit menu, where there was no keydown. Either way the GUI gets Ctrl+V
// clang-format off
EM_JS_DEPS(pwweb_paste_deps, "$stringToNewUTF8");
EM_JS(void, pwweb_set_paste_listener, (const char* selector, void* pw, int on), {
    const canvas = document.querySelector(UTF8ToString(selector));
    if (canvas.pwwebPaste)
    {
        canvas.removeEventListener("paste", canvas.pwwebPaste);
        canvas.pwwebPaste = null;
    }
    if (!on)
        return;
    canvas.pwwebPaste = (e) => {
        e.preventDefault();
        const text = e.clipboardData ? e.clipboardData.getData("text/plain") : "";
        _pwweb_on_paste(pw, stringToNewUTF8(text));
    };
    canvas.addEventListener("paste", canvas.pwwebPaste);
});
// clang-format on

static void pwweb_set_input_callbacks(PWWebWindow* pw, bool on)
{
    const char* canvas = PW_WEB_CANVAS_SELECTOR;
    void*       user   = on ? pw : NULL;

    pwweb_set_pointer_listeners(canvas, pw, on);

    emscripten_set_wheel_callback(canvas, user, false, on ? pwweb_on_wheel : NULL);

    em_key_callback_func key = on ? pwweb_on_key : NULL;
    emscripten_set_keydown_callback(canvas, user, false, key);
    emscripten_set_keyup_callback(canvas, user, false, key);

    emscripten_set_blur_callback(canvas, user, false, on ? pwweb_on_blur : NULL);

    pwweb_set_paste_listener(canvas, pw, on);
}

static void pwweb_open_window(PWWebWindow* pw)
{
    WGPUEmscriptenSurfaceSourceCanvasHTMLSelector canvas_source =
        WGPU_EMSCRIPTEN_SURFACE_SOURCE_CANVAS_HTML_SELECTOR_INIT;
    canvas_source.selector = (WGPUStringView){PW_WEB_CANVAS_SELECTOR, WGPU_STRLEN};

    WGPUSurfaceDescriptor surface_desc = WGPU_SURFACE_DESCRIPTOR_INIT;
    surface_desc.nextInChain           = &canvas_source.chain;
    pw->surface                        = wgpuInstanceCreateSurface(g_pwweb.instance, &surface_desc);
    PW_ASSERT(pw->surface);

    pw->dpr = emscripten_get_device_pixel_ratio();
    pwweb_configure_surface(pw);

    pw->gui = pw_create_gui(pw->plugin, pw);
    PW_ASSERT(pw->gui);

    pwweb_init_canvas(PW_WEB_CANVAS_SELECTOR);
    pwweb_set_input_callbacks(pw, true);

    pw->raf_id = emscripten_request_animation_frame(pwweb_frame, pw);
}

static void pwweb_on_device_lost(
    WGPUDevice const*    device,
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

    WGPUDeviceDescriptor desc                 = WGPU_DEVICE_DESCRIPTOR_INIT;
    desc.deviceLostCallbackInfo.mode          = WGPUCallbackMode_AllowSpontaneous;
    desc.deviceLostCallbackInfo.callback      = pwweb_on_device_lost;
    desc.uncapturedErrorCallbackInfo.callback = pwweb_on_uncaptured_error;

    WGPURequestDeviceCallbackInfo callback_info = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    callback_info.mode                          = WGPUCallbackMode_AllowSpontaneous;
    callback_info.callback                      = pwweb_on_device;
    wgpuAdapterRequestDevice(adapter, &desc, callback_info);
}

static void pwweb_request_device(void)
{
    g_pwweb.state    = PW_WEB_DEVICE_PENDING;
    g_pwweb.is_mac   = pwweb_is_mac();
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

void pw_acquire_backbuffer(void* _pw)
{
    PWWebWindow* pw = _pw;
    if (pw->frame_view)
        return;

    WGPUSurfaceTexture surface_texture = WGPU_SURFACE_TEXTURE_INIT;
    wgpuSurfaceGetCurrentTexture(pw->surface, &surface_texture);
    if (surface_texture.status == WGPUSurfaceGetCurrentTextureStatus_Outdated)
    {
        pwweb_configure_surface(pw);
        WGPUSurfaceTexture retry_texture = WGPU_SURFACE_TEXTURE_INIT;
        wgpuSurfaceGetCurrentTexture(pw->surface, &retry_texture);
        surface_texture = retry_texture;
    }
    const bool got_texture = surface_texture.status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal ||
                             surface_texture.status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal;
    // Anything else means the device or context is lost
    PW_ASSERT(got_texture);
    (void)got_texture;

    pw->frame_texture = surface_texture.texture;
    pw->frame_view    = wgpuTextureCreateView(pw->frame_texture, NULL);
}
void  pw_get_keyboard_focus(void* pw) { pwweb_focus_canvas(PW_WEB_CANVAS_SELECTOR, 1); }
bool  pw_check_keyboard_focus(const void* pw) { return pwweb_canvas_has_focus(PW_WEB_CANVAS_SELECTOR) != 0; }
void  pw_release_keyboard_focus(void* pw) { pwweb_focus_canvas(PW_WEB_CANVAS_SELECTOR, 0); }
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

// clang-format off
// Needs a secure context, and transient user activation in some browsers. Copies happen in key and mouse handlers, so
// they have it. A failed write still leaves the text in g_pwweb.clipboard, so copy and paste within the GUI work
EM_JS(void, pwweb_write_clipboard, (const char* text), {
    const str = UTF8ToString(text);
    if (navigator.clipboard && navigator.clipboard.writeText)
        navigator.clipboard.writeText(str).catch((err) => console.warn("Clipboard write failed:", err));
});
// clang-format on

void pw_set_clipboard_text(void* pw, const char* text)
{
    const size_t len = strlen(text);
    char*        cpy = PW_MALLOC(len + 1);
    memcpy(cpy, text, len + 1);
    if (g_pwweb.clipboard)
        PW_FREE(g_pwweb.clipboard);
    g_pwweb.clipboard = cpy;

    pwweb_write_clipboard(text);
}

// The text from the last paste event or pw_set_clipboard_text. Ctrl/Cmd+V always reads fresh text, because its key
// down is sent after the paste event
bool pw_get_clipboard_text(void* pw, char** out, size_t* len)
{
    *out = NULL;
    *len = 0;
    if (!g_pwweb.clipboard)
        return false;

    const size_t n   = strlen(g_pwweb.clipboard);
    char*        cpy = PW_MALLOC(n + 1);
    memcpy(cpy, g_pwweb.clipboard, n + 1);
    *out = cpy;
    *len = n;
    return true;
}
void pw_free_clipboard_text(char* ptr) { PW_FREE(ptr); }

void pw_set_mouse_cursor(void* pw, enum PWCursorType type)
{
    // CSS cursor names
    static const char* const names[] = {
        [PW_CURSOR_ARROW]          = "default",
        [PW_CURSOR_IBEAM]          = "text",
        [PW_CURSOR_NO]             = "not-allowed",
        [PW_CURSOR_CROSS]          = "crosshair",
        [PW_CURSOR_ARROW_DRAG]     = "copy",
        [PW_CURSOR_HAND_POINT]     = "pointer",
        [PW_CURSOR_HAND_DRAGGABLE] = "grab",
        [PW_CURSOR_HAND_DRAGGING]  = "grabbing",
        [PW_CURSOR_RESIZE_WE]      = "ew-resize",
        [PW_CURSOR_RESIZE_NS]      = "ns-resize",
        [PW_CURSOR_RESIZE_NESW]    = "nesw-resize",
        [PW_CURSOR_RESIZE_NWSE]    = "nwse-resize",
    };
    const char* name = "default";
    if ((unsigned)type < sizeof(names) / sizeof(names[0]) && names[type])
        name = names[type];
    pwweb_set_cursor(PW_WEB_CANVAS_SELECTOR, name);
}
void pw_beep() {}

void pw_drag_files(void* pw, const char* const* paths, uint32_t num_paths) {}

// Called once the chosen files are in MEMFS. paths holds num_paths \0 terminated paths back to back, malloc'd by
// pwweb_open_file_input, or is NULL if the user cancelled
EMSCRIPTEN_KEEPALIVE void pwweb_on_files_chosen(char* paths, int num_paths)
{
    pw_choose_file_callback callback = g_pwweb.choose_file_callback;
    void*                   data     = g_pwweb.choose_file_data;
    g_pwweb.choose_file_callback     = NULL;
    g_pwweb.choose_file_data         = NULL;
    if (!callback)
    {
        free(paths);
        return;
    }

    if (paths == NULL || num_paths <= 0)
    {
        callback(data, NULL, 0);
        free(paths);
        return;
    }

    const char** list = PW_MALLOC(sizeof(*list) * (size_t)num_paths);
    const char*  it   = paths;
    for (int i = 0; i < num_paths; i++)
    {
        list[i]  = it;
        it      += strlen(it) + 1;
    }
    callback(data, list, (uint32_t)num_paths);
    PW_FREE(list);
    free(paths);
}

// <input type="file"> → MEMFS. Each pick gets its own folder, so files with the same name never replace each other
// and paths stay valid for the rest of the session. Must run during a user gesture, which pw_choose_file callers are.
// The cancel event exists in every browser with WebGPU
// clang-format off
EM_JS_DEPS(pwweb_file_input_deps, "$stringToNewUTF8,$FS");
EM_JS(void, pwweb_open_file_input, (const char* accept, int multiple, const char* folder), {
    const input    = document.createElement("input");
    input.type     = "file";
    input.accept   = UTF8ToString(accept);
    input.multiple = multiple != 0;
    const dir      = UTF8ToString(folder);

    input.addEventListener("cancel", () => _pwweb_on_files_chosen(0, 0));
    input.addEventListener("change", async () => {
        const paths = [];
        try
        {
            FS.mkdirTree(dir);
            for (const file of input.files)
            {
                const data = new Uint8Array(await file.arrayBuffer());
                const path = dir + "/" + file.name;
                FS.writeFile(path, data);
                paths.push(path);
            }
        }
        catch (err)
        {
            console.error("Loading the chosen file failed:", err);
        }
        if (paths.length == 0)
        {
            _pwweb_on_files_chosen(0, 0);
            return;
        }
        // \0 separated, plus the final terminator
        // stringToNewUTF8 encodes each \0 as a 0 byte
        _pwweb_on_files_chosen(stringToNewUTF8(paths.join("\0")), paths.length);
    });
    input.click();
});
// clang-format on

bool pw_choose_file(const struct PWChooseFileArgs* args)
{
    PW_ASSERT(args->callback);
    // Browsers have no save dialog, and folder picking can't give us real paths. Callers never ask for either on web
    if (args->is_save || args->is_folder)
        return false;
    // A dialog is already open. Its cancel or change event hasn't come back yet
    if (g_pwweb.choose_file_callback)
        return false;

    // accept=".json,.wav"
    char accept[512] = {0};
    {
        size_t n = 0;
        for (uint32_t i = 0; i < args->num_extensions; i++)
        {
            const char*  ext = args->extension_types[i];
            const size_t len = strlen(ext);
            if (n + len + 2 >= sizeof(accept))
                break;
            if (n)
                accept[n++] = ',';
            accept[n++] = '.';
            memcpy(accept + n, ext, len);
            n += len;
        }
        accept[n] = 0;
    }

    char folder[64];
    snprintf(folder, sizeof(folder), "/tmp/pw_choose_file/%u", g_pwweb.choose_file_count);
    g_pwweb.choose_file_count++;

    g_pwweb.choose_file_callback = args->callback;
    g_pwweb.choose_file_data     = args->callback_data;
    pwweb_open_file_input(accept, args->multiselect, folder);
    return true;
}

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
        pwweb_set_input_callbacks(pw, false);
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
