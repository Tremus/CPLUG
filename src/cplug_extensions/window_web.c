/* Released into the public domain by Tré Dudman - 2026
 * For licensing and more info see https://github.com/Tremus/CPLUG */

// This is a stub. It links, but creates no GUI yet
// Emscripten + WebGPU. The GUI draws into a <canvas>

#include "window.h"

void* pw_get_native_window(void* pw) { return NULL; }
void  pw_get_keyboard_focus(void* pw) {}
bool  pw_check_keyboard_focus(const void* pw) { return false; }
void  pw_release_keyboard_focus(void* pw) {}
void  pw_get_screen_size(uint32_t* width, uint32_t* height)
{
    *width  = 0;
    *height = 0;
}

float pw_get_content_scale_factor(void* pw) { return 1.0f; }
float pw_get_backing_scale_factor(void* pw) { return 1.0f; }

void pw_set_clipboard_text(void* pw, const char* text) {}
bool pw_get_clipboard_text(void* pw, char** out, size_t* len) { return false; }
void pw_free_clipboard_text(char* ptr) {}

void pw_set_mouse_cursor(void* pw, enum PWCursorType type) {}
void pw_beep() {}

void pw_drag_files(void* pw, const char* const* paths, uint32_t num_paths) {}

bool pw_choose_file(const struct PWChooseFileArgs* args) { return false; }

void* cplug_createGUI(CplugHostContext* host_ctx, void* userPlugin) { return NULL; }
void  cplug_destroyGUI(void* userGUI) {}
void  cplug_setParent(void* userGUI, void* newParent) {}
void  cplug_setVisible(void* userGUI, bool visible) {}
void  cplug_setScaleFactor(void* userGUI, float scale) {}
void  cplug_getSize(void* userGUI, uint32_t* width, uint32_t* height) {}
void  cplug_checkSize(void* userGUI, uint32_t* width, uint32_t* height) {}
bool  cplug_setSize(void* userGUI, uint32_t width, uint32_t height) { return false; }
