/* Released into the public domain by Tré Dudman - 2025
 * For licensing and more info see https://github.com/Tremus/CPLUG */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define CINTERFACE
#define COBJMACROS

#include <Windows.h>

#include <commdlg.h>
#include <ole2.h>
#include <shellapi.h>
#include <stdio.h>

#include <Shlobj_core.h>
#include <Shlwapi.h>

#include <directmanipulation.h>

#ifdef PW_DX11
#include <d3d11.h>
#include <dxgi1_2.h>

// Requires WIN32_LEAN_AND_MEAN not defined
#include <d3dkmthk.h>
#include <winnt.h>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxguid.lib")

#define PW_DX11_RELEASE(ptr)                                                                                           \
    if (ptr)                                                                                                           \
    {                                                                                                                  \
        ptr->lpVtbl->Release(ptr);                                                                                     \
        ptr = NULL;                                                                                                    \
    }
#endif

#include <cplug.h>
#include <cplug_extensions/window.h>

#if !defined(GET_X_LPARAM) && !defined(GET_Y_LPARAM)
#define GET_X_LPARAM(lp) ((int)(short)LOWORD(lp))
#define GET_Y_LPARAM(lp) ((int)(short)HIWORD(lp))
#endif

#define PW_TIMER_ID 1
// https://learn.microsoft.com/en-us/windows/win32/winmsg/wm-user
#define WM_VBLANK               (WM_USER + 1)
#define WM_CHOOSE_FILE_CALLBACK (WM_USER + 2)

// This is required by a hack to tag our window within a Hook Proc
static UINT_PTR PW_UNIQUE_INT_ID = 0;

// clang-format off
static const GUID PW_CLSID_DirectManipulationManager             = {0x54e211b6, 0x3650, 0x4f75, {0x83, 0x34, 0xfa, 0x35, 0x95, 0x98, 0xe1, 0xc5}};
static const GUID PW_IID_IDirectManipulationManager              = {0xfbf5d3b4, 0x70c7, 0x4163, {0x93, 0x22, 0x5a, 0x6f, 0x66, 0x0d, 0x6f, 0xbc}};
static const GUID PW_IID_IDirectManipulationUpdateManager        = {0xb0ae62fd, 0xbe34, 0x46e7, {0x9c, 0xaa, 0xd3, 0x61, 0xfa, 0xcb, 0xb9, 0xcc}};
static const GUID PW_IID_IDirectManipulationViewport             = {0x28b85a3d, 0x60a0, 0x48bd, {0x9b, 0xa1, 0x5c, 0xe8, 0xd9, 0xea, 0x3a, 0x6d}};
static const GUID PW_IID_IDirectManipulationViewportEventHandler = {0x952121da, 0xd69f, 0x45f9, {0xb0, 0xf9, 0xf2, 0x39, 0x44, 0x32, 0x1a, 0x6d}};
// clang-format on

// https://learn.microsoft.com/en-us/previous-versions/windows/desktop/inputmsg/dm-pointerhittest
#ifndef DM_POINTERHITTEST
#define DM_POINTERHITTEST 0x0250
#endif
#ifndef GET_POINTERID_WPARAM
#define GET_POINTERID_WPARAM(wParam) (LOWORD(wParam))
#endif
// PT_TOUCHPAD, Windows 8.1+
// https://learn.microsoft.com/en-us/windows/win32/api/winuser/ne-winuser-tagpointer_input_type
#define PW_PT_TOUCHPAD 5

// Arbitrary. Content transforms are measured in viewport units, which we treat as pixels
#define PW_DM_VIEWPORT_SIZE 1000

// Windows 8+. Loaded at runtime so we can still load on older versions
// https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getpointertype
static BOOL(WINAPI* PW_GetPointerType)(UINT32 pointerId, DWORD* pointerType) = NULL;

// Direct Manipulation reports pans & pinches as a single transform. Each gesture is sent as one or the other
enum PWDMGesture
{
    PW_DM_GESTURE_NONE,
    PW_DM_GESTURE_PAN,
    PW_DM_GESTURE_PINCH,
};

typedef struct CplugWindow
{
    void* gui;
    void* plugin;

    CplugHostContext* host_ctx;

    WCHAR ClassName[48];
    HWND  hwnd;
    HHOOK hGetMessageHook;
    HHOOK hCallWndHook;
    HWND  hPrevKeyboardFocus;

    HCURSOR hCursorClosedHand;
    HCURSOR hCursorOpenHand;

    // Windows has no WM_MOUSEMOVE event, so we have to do this.
    BOOL MouseIsOver;

    // BOOL IsResizingFromCornerOrEdge;
    PWResizeDirection ResizeDirection;

    float content_scale_factor;

    OSVERSIONINFOEXW OsVersionInfo;

    struct
    {
        IDropTargetVtbl* lpVtbl;
        IDropTargetVtbl  Vtbl;
        volatile LONG    RefCount;

        UINT   NumPaths;   // Out
        char** pFilePaths; // Out
    } DropTarget;

    struct
    {
        IDropSourceVtbl* lpVtbl;
        IDropSourceVtbl  Vtbl;
        volatile LONG    RefCount;
    } DropSource;

    // https://learn.microsoft.com/en-us/windows/win32/api/_directmanipulation/
    struct
    {
        IDirectManipulationViewportEventHandlerVtbl* lpVtbl;
        IDirectManipulationViewportEventHandlerVtbl  Vtbl;
        volatile LONG                                RefCount;

        IDirectManipulationManager*       pManager;
        IDirectManipulationUpdateManager* pUpdateManager;
        IDirectManipulationViewport*      pViewport;
        DWORD                             HandlerCookie;

        enum PWDMGesture Gesture;
        // Set while ZoomToRect() returns the content to identity after a gesture. Updates it causes aren't sent
        BOOL Resetting;
        // Last content transform
        float LastScale;
        float LastX;
        float LastY;
    } DirectManipulation;

#ifdef PW_DX11
    BOOL IsWindows10OrGreater;
    BOOL WindowMoved;

    BOOL   VBlankThreadShouldExit;
    HANDLE hVBlankThread;

    volatile LONG   TickPending;   // Set by vblank thread when posting WM_VBLANK, cleared by main thread
    volatile LONG64 TickPostedQPC; // Written by vblank thread
    volatile LONG64 TickCostQPC;   // Written by main thread. Time from WM_VBLANK being posted to Present returning

    D3D_DRIVER_TYPE   DriverType;
    D3D_FEATURE_LEVEL FeatureLevel;

    HMONITOR LastMonitor;

    UINT                  NextWidth;
    UINT                  NextHeight;
    DXGI_SWAP_CHAIN_DESC1 SwapChainDesc1;
    DXGI_MODE_DESC        ModeDesc;
    IDXGISwapChain1*      pSwapchain1;
    ID3D11Device*         pDevice;
    ID3D11DeviceContext*  pDeviceContext;

    ID3D11Texture2D*        pRenderTarget;
    ID3D11RenderTargetView* pRenderTargetView;
    ID3D11Texture2D*        pDepthStencil;
    ID3D11DepthStencilView* pDepthStencilView;

    IDXGIFactory2* pFactory2;

    // Set by pw_acquire_backbuffer, cleared before each pw_tick
    BOOL BackbufferAcquired;
    // The last Present didn't return S_OK. The frame is still in the backbuffer, so it's retried next tick
    BOOL PresentPending;
#endif

    struct
    {
        UINT   NumPaths;   // Out
        char** pFilePaths; // Out

        void*                   callback_data; // In
        pw_choose_file_callback callback;      // In

        bool IsSave;      // In
        bool IsFolder;    // In
        bool Mutliselect; // In

        UINT               NumTypes;   // In
        COMDLG_FILTERSPEC* pFileTypes; // In

        WCHAR* pTitle;  // In
        WCHAR* pFolder; // In
        WCHAR* pName;   // In

        HANDLE hThread;
    } ChooseFile;
} CplugWindow;

// Centralise all NULL checks, just in case we get weird DAW behaviour...
bool PWSendEvent(const PWEvent* e)
{
    bool consumed = false;
    if (e->gui)
        consumed = pw_event(e);
    return consumed;
}

LPSTR PWMakeUTF8String(PWCHAR utf16)
{
    LPSTR utf8 = NULL;
    int   num  = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, utf16, -1, NULL, 0, 0, 0);

    utf8 = PW_MALLOC((num + 1));
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, utf16, -1, utf8, num, 0, 0);
    utf8[num] = 0;
    return utf8;
}

void PWFreeChooseFile(CplugWindow* pw)
{
    if (pw->ChooseFile.pFilePaths)
    {
        for (int i = 0; i < pw->ChooseFile.NumPaths; i++)
        {
            if (pw->ChooseFile.pFilePaths[i])
            {
                PW_FREE(pw->ChooseFile.pFilePaths[i]);
            }
        }
        PW_FREE(pw->ChooseFile.pFilePaths);
        pw->ChooseFile.pFilePaths = NULL;
    }
    if (pw->ChooseFile.pFileTypes)
    {
        for (int i = 0; i < pw->ChooseFile.NumTypes; i++)
        {
            COMDLG_FILTERSPEC* pFilterSpec = &pw->ChooseFile.pFileTypes[i];
            if (pFilterSpec->pszName)
            {
                PW_FREE((LPWSTR)pFilterSpec->pszName);
            }
            if (pFilterSpec->pszSpec)
            {
                PW_FREE((LPWSTR)pFilterSpec->pszSpec);
            }
        }

        PW_FREE(pw->ChooseFile.pFileTypes);
        pw->ChooseFile.pFileTypes = NULL;
    }
    if (pw->ChooseFile.pTitle)
    {
        PW_FREE(pw->ChooseFile.pTitle);
        pw->ChooseFile.pTitle = NULL;
    }
    if (pw->ChooseFile.pFolder)
    {
        PW_FREE(pw->ChooseFile.pFolder);
        pw->ChooseFile.pFolder = NULL;
    }
    if (pw->ChooseFile.pName)
    {
        PW_FREE(pw->ChooseFile.pName);
        pw->ChooseFile.pName = NULL;
    }
}

void PWFreeDropTarget(CplugWindow* pw)
{
    if (pw->DropTarget.pFilePaths)
    {
        PW_FREE(pw->DropTarget.pFilePaths);
        pw->DropTarget.NumPaths   = 0;
        pw->DropTarget.pFilePaths = NULL;
    }
}

static inline CplugWindow* PWDropTargetShiftPtr(IDropTarget* pDropTarget)
{
    CplugWindow* pw = (CplugWindow*)((char*)pDropTarget - offsetof(CplugWindow, DropTarget));
    return pw;
}

// https://learn.microsoft.com/en-us/windows/win32/com/component-object-model--com--portal
HRESULT STDMETHODCALLTYPE PWDropTarget_QueryInterface(IDropTarget* This, REFIID riid, void** ppvObject)
{
    // cplug_log("PWDropTarget_QueryInterface => %p %p %p", This, riid, ppvObject);
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE PWDropTarget_AddRef(IDropTarget* This)
{
    // cplug_log("PWDropTarget_AddRef => %p", This);
    // NOTE: called after RegisterDragDrop()
    CplugWindow* pw = PWDropTargetShiftPtr(This);
    // https://learn.microsoft.com/en-us/windows/win32/api/winnt/nf-winnt-_inlineinterlockedadd
    return _InlineInterlockedAdd(&pw->DropTarget.RefCount, 1);
}

ULONG STDMETHODCALLTYPE PWDropTarget_Release(IDropTarget* This)
{
    // cplug_log("PWDropTarget_Release => %p", This);
    // NOTE: Should be called after RevokeDragDrop(), that's what the docs say, but my testing shows it doesn't get
    // called if you first clicked the windows X close button.
    CplugWindow* pw = PWDropTargetShiftPtr(This);
    // https://learn.microsoft.com/en-us/windows/win32/api/winnt/nf-winnt-_inlineinterlockedadd
    return _InlineInterlockedAdd(&pw->DropTarget.RefCount, -1);
}

// https://learn.microsoft.com/en-us/windows/win32/api/oleidl/nf-oleidl-idroptarget-dragenter
// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nn-objidl-idataobject
HRESULT STDMETHODCALLTYPE
PWDropTarget_DragEnter(IDropTarget* This, IDataObject* pDataObj, DWORD grfKeyState, POINTL pt, DWORD* pdwEffect)
{
    // cplug_log("PWDropTarget_DragEnter => %p %p %ld %ld %ld %p", This, pDataObj, grfKeyState, pt.x, pt.y, pdwEffect);
    CplugWindow* pw = PWDropTargetShiftPtr(This);

    FORMATETC Format   = {0};
    STGMEDIUM medium   = {0};
    HDROP     hDrop    = NULL;
    UINT      NumPaths = 0;
    HRESULT   hr       = S_OK;

    PW_ASSERT(pw->DropTarget.NumPaths == 0);
    PW_ASSERT(pw->DropTarget.pFilePaths == NULL);

    // Check metadata of dragged object to make sure its a file and not something else

    // https://learn.microsoft.com/en-us/windows/win32/api/objidl/ns-objidl-formatetc
    // https://learn.microsoft.com/en-us/windows/win32/dataxchg/clipboard-formats
    // https://learn.microsoft.com/en-us/windows/win32/shell/clipboard#cf_hdrop
    // Format.cfFormat = CF_TEXT;
    Format.cfFormat = CF_HDROP;
    Format.ptd      = NULL;
    Format.dwAspect = DVASPECT_CONTENT;
    Format.lindex   = -1;
    Format.tymed    = TYMED_HGLOBAL;

    // https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-idataobject-querygetdata
    hr = pDataObj->lpVtbl->QueryGetData(pDataObj, &Format);
    PW_ASSERT(SUCCEEDED(hr));
    if (FAILED(hr))
        goto error;

    // https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-idataobject-getdata
    hr = pDataObj->lpVtbl->GetData(pDataObj, &Format, &medium);
    PW_ASSERT(SUCCEEDED(hr));
    if (FAILED(hr))
        goto error;

    hDrop = GlobalLock(medium.hGlobal);

    // https://learn.microsoft.com/en-us/windows/win32/api/shellapi/nf-shellapi-dragqueryfilew
    NumPaths = DragQueryFileW(hDrop, 0xffffffff, NULL, 0);
    if (NumPaths)
    {
        // Rather than bother with several small mallocs, we'll just pool everything
        const SIZE_T PathArrSize = NumPaths * sizeof(char*);
        const SIZE_T Stride      = MAX_PATH * 2;
        const SIZE_T AllocSize   = PathArrSize + NumPaths * Stride;

        char** PathArr = PW_MALLOC(AllocSize);
        char*  Path    = (char*)(PathArr + NumPaths);
        memset(PathArr, 0, AllocSize);

        for (UINT i = 0; i < NumPaths; i++)
        {
            WCHAR WPath[MAX_PATH];
            int   numchars = (int)DragQueryFileW(hDrop, i, WPath, ARRAYSIZE(WPath));
            PW_ASSERT(numchars);

            if (!numchars)
                break;

            // https://learn.microsoft.com/en-us/windows/win32/api/stringapiset/nf-stringapiset-widechartomultibyte
            numchars = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, WPath, numchars, Path, Stride - 1, 0, 0);
            if (numchars <= 0)
                break;

            PathArr[i] = Path;
            pw->DropTarget.NumPaths++;
            Path += Stride;
        }
        pw->DropTarget.pFilePaths = PathArr;
    }

    // if (medium.pUnkForRelease == NULL)
    //     GlobalFree(medium.hGlobal);
    // else
    //     medium.pUnkForRelease->lpVtbl->Release(medium.pUnkForRelease);

    if (medium.hGlobal)
        GlobalUnlock(medium.hGlobal);

    if (pw->DropTarget.pFilePaths)
    {
        // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-screentoclient
        POINT Point = {pt.x, pt.y};
        ScreenToClient(pw->hwnd, &Point);

        PWEvent event = {
            .type           = PW_EVENT_FILE_ENTER,
            .gui            = pw->gui,
            .file.x         = Point.x,
            .file.y         = Point.y,
            .file.paths     = (const char* const*)pw->DropTarget.pFilePaths,
            .file.num_paths = pw->DropTarget.NumPaths,
        };

        bool interested = PWSendEvent(&event);

        // If user is not interested, they will not receive any file drag move or exit events
        // Cleanup is required
        if (!interested)
            PWFreeDropTarget(pw);

        *pdwEffect = interested ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return interested ? 0 : -1;
    }

error:
    *pdwEffect = DROPEFFECT_NONE;
    return E_UNEXPECTED;
}

// https://learn.microsoft.com/en-us/windows/win32/api/oleidl/nf-oleidl-idroptarget-dragover
HRESULT STDMETHODCALLTYPE PWDropTarget_DragOver(IDropTarget* This, DWORD grfKeyState, POINTL pt, DWORD* pdwEffect)
{
    // cplug_log("PWDropTarget_DragOver => %p %ld %ld %ld %p", This, grfKeyState, pt.x, pt.y, pdwEffect);
    CplugWindow* pw = PWDropTargetShiftPtr(This);
    PW_ASSERT(pw->DropTarget.NumPaths);
    PW_ASSERT(pw->DropTarget.pFilePaths);

    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-screentoclient
    POINT Point = {pt.x, pt.y};
    ScreenToClient(pw->hwnd, &Point);

    PWEvent event = {
        .type           = PW_EVENT_FILE_MOVE,
        .gui            = pw->gui,
        .file.x         = Point.x,
        .file.y         = Point.y,
        .file.paths     = (const char* const*)pw->DropTarget.pFilePaths,
        .file.num_paths = pw->DropTarget.NumPaths,
    };
    bool ok = PWSendEvent(&event);

    // Shows a legacy copy cursor, else IDC_NO
    // NOTE: if you created your HWND with the WS_EX_ACCEPTFILES style, File Explorer only shows the legacy copy cursor
    *pdwEffect = ok ? DROPEFFECT_COPY : DROPEFFECT_NONE;

    return S_OK;
}

// https://learn.microsoft.com/en-us/windows/win32/api/oleidl/nf-oleidl-idroptarget-dragleave
HRESULT STDMETHODCALLTYPE PWDropTarget_DragLeave(IDropTarget* This)
{
    // cplug_log("PWDropTarget_DragLeave => %p", This);
    CplugWindow* pw = PWDropTargetShiftPtr(This);
    PW_ASSERT(pw->DropTarget.NumPaths);
    PW_ASSERT(pw->DropTarget.pFilePaths);

    PWEvent event = {
        .type = PW_EVENT_FILE_EXIT,
        .gui  = pw->gui,
    };
    PWSendEvent(&event);

    PWFreeDropTarget(pw);
    return 0;
}

// https://learn.microsoft.com/en-us/windows/win32/api/oleidl/nf-oleidl-idroptarget-drop
HRESULT STDMETHODCALLTYPE
PWDropTarget_Drop(IDropTarget* This, IDataObject* pDataObj, DWORD grfKeyState, POINTL pt, DWORD* pdwEffect)
{
    // cplug_log("PWDropTarget_Drop => %p %p %ld %ld %ld %p", This, pDataObj, grfKeyState, pt.x, pt.y, pdwEffect);
    CplugWindow* pw = PWDropTargetShiftPtr(This);
    PW_ASSERT(pw->DropTarget.NumPaths);
    PW_ASSERT(pw->DropTarget.pFilePaths);

    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-screentoclient
    POINT Point = {pt.x, pt.y};
    ScreenToClient(pw->hwnd, &Point);

    PWEvent event = {
        .type           = PW_EVENT_FILE_DROP,
        .gui            = pw->gui,
        .file.x         = Point.x,
        .file.y         = Point.y,
        .file.num_paths = pw->DropTarget.NumPaths,
        .file.paths     = (const char* const*)pw->DropTarget.pFilePaths,
    };
    bool ok = PWSendEvent(&event);

    PWFreeDropTarget(pw);
    return ok ? 0 : -1;
}

typedef struct PWDropSource
{
    IDropSourceVtbl* lpVtbl;
    IDropSourceVtbl  Vtbl;
    volatile LONG    RefCount;
} PWDropSource;

static inline CplugWindow* PWDropSourceShiftPtr(IDropSource* pDropSource)
{
    CplugWindow* pw = (CplugWindow*)((char*)pDropSource - offsetof(CplugWindow, DropSource));
    return pw;
}

HRESULT STDMETHODCALLTYPE PWDropSource_QueryInterface(IDropSource* This, REFIID riid, void** ppvObject)
{
    // cplug_log("PWDropSource_QueryInterface => %p %p %p", This, riid, ppvObject);
    if (0 == memcmp(riid, &IID_IDropSource, sizeof(*riid)) || 0 == memcmp(riid, &IID_IUnknown, sizeof(*riid)))
    {
        This->lpVtbl->AddRef(This);
        *ppvObject = This;
        return S_OK;
    }
    *ppvObject = NULL;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE PWDropSource_AddRef(IDropSource* This)
{
    // cplug_log("PWDropSource_Release => %p", This);
    CplugWindow* pw = PWDropSourceShiftPtr(This);
    return _InlineInterlockedAdd(&pw->DropSource.RefCount, 1);
}

ULONG STDMETHODCALLTYPE PWDropSource_Release(IDropSource* This)
{
    // cplug_log("PWDropSource_Release => %p", This);
    CplugWindow* pw = PWDropSourceShiftPtr(This);
    return _InlineInterlockedAdd(&pw->DropSource.RefCount, -1);
}

// https://learn.microsoft.com/en-us/windows/win32/api/oleidl/nf-oleidl-idropsource-querycontinuedrag
HRESULT STDMETHODCALLTYPE
PWDropSource_QueryContinueDrag(IDropSource* This, _In_ BOOL fEscapePressed, _In_ DWORD grfKeyState)
{
    // cplug_log("PWDropSource_QueryContinueDrag => %p %d %lu", This, fEscapePressed, grfKeyState);
    if (fEscapePressed)
        return DRAGDROP_S_CANCEL;

    if ((grfKeyState & MK_LBUTTON) == 0)
        return DRAGDROP_S_DROP;

    return S_OK;
}

// https://learn.microsoft.com/en-us/windows/win32/api/oleidl/nf-oleidl-idropsource-givefeedback
HRESULT STDMETHODCALLTYPE PWDropSource_GiveFeedback(IDropSource* This, _In_ DWORD dwEffect)
{
    // cplug_log("PWDropSource_GiveFeedback => %p %lu", This, dwEffect);
    return DRAGDROP_S_USEDEFAULTCURSORS;
}

void pw_set_mouse_cursor(void* _pw, enum PWCursorType type)
{
    // cplug_log("pw_set_mouse_cursor => %p %u", _pw, type);
    CplugWindow* pw = _pw;

    HCURSOR cursor = NULL;
    // https://learn.microsoft.com/en-us/windows/win32/menurc/about-cursors
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-loadcursorw
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setcursor
    // https://learn.microsoft.com/en-us/windows/win32/api/libloaderapi/nf-libloaderapi-loadlibraryw
    // https://learn.microsoft.com/en-us/windows/win32/api/libloaderapi/nf-libloaderapi-freelibrary
    switch (type)
    {
    case PW_CURSOR_ARROW:
        cursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        break;
    case PW_CURSOR_IBEAM:
        cursor = LoadCursorW(NULL, (LPCWSTR)IDC_IBEAM);
        break;
    case PW_CURSOR_NO:
    {
        HMODULE ole32 = LoadLibraryW(L"ole32.dll");
        cursor        = LoadCursorW(ole32, MAKEINTRESOURCEW(1));
        PW_ASSERT(cursor != NULL);
        FreeLibrary(ole32);
        break;
    }
    case PW_CURSOR_CROSS:
        cursor = LoadCursorW(NULL, (LPCWSTR)IDC_CROSS);
        break;

    case PW_CURSOR_ARROW_DRAG:
    {
        // https://stackoverflow.com/questions/49485890/using-the-windows-drag-copy-cursor
        HMODULE ole32 = LoadLibraryW(L"ole32.dll");
        cursor        = LoadCursorW(ole32, MAKEINTRESOURCEW(2));
        PW_ASSERT(cursor != NULL);
        FreeLibrary(ole32);
        break;
    }
    case PW_CURSOR_HAND_POINT:
        cursor = LoadCursorW(NULL, (LPCWSTR)IDC_HAND);
        break;
    case PW_CURSOR_HAND_DRAGGABLE:
    {
        // GCC blows its lid if you delcare a variable right before a case label
        // clang-format off
        ; static const uint8_t OPEN_HAND_AND_MASK[] = {
            0xFE, 0x7F, 0xE4, 0x0F, 0xC0, 0x07, 0xC0, 0x05,
            0xE0, 0x00, 0xE0, 0x00, 0x90, 0x00, 0x00, 0x00,
            0x00, 0x01, 0x80, 0x01, 0xC0, 0x01, 0xC0, 0x03,
            0xE0, 0x03, 0xF0, 0x07, 0xF8, 0x07, 0xF8, 0x07,
        };
        static const uint8_t OPEN_HAND_XOR_MASK[] = {
            0x00, 0x00, 0x01, 0x80, 0x19, 0xB0, 0x19, 0xB0,
            0x0D, 0xB2, 0x0D, 0xB6, 0x07, 0xF6, 0x67, 0xFE,
            0x77, 0xFC, 0x63, 0xFC, 0x3F, 0xFC, 0x1F, 0xF8,
            0x0F, 0xF8, 0x07, 0xF0, 0x03, 0xF0, 0x03, 0xF0,
        };
        _Static_assert(sizeof(OPEN_HAND_AND_MASK) == 32, "");
        _Static_assert(sizeof(OPEN_HAND_XOR_MASK) == 32, "");
        // clang-format on

        if (pw->hCursorOpenHand == NULL)
            pw->hCursorOpenHand = CreateCursor(NULL, 8, 8, 16, 16, OPEN_HAND_AND_MASK, OPEN_HAND_XOR_MASK);
        cursor = pw->hCursorOpenHand;
        break;
    }
    case PW_CURSOR_HAND_DRAGGING:
    {
        ; // clang-format off
        static const uint8_t CLOSED_HAND_AND_MASK[] = {
            0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xF2, 0x4F,
            0xE0, 0x03, 0xE0, 0x01, 0xF0, 0x01, 0xE0, 0x01,
            0xC0, 0x01, 0xC0, 0x03, 0xE0, 0x03, 0xF0, 0x07,
            0xF8, 0x07, 0xF8, 0x07, 0xFF, 0xFF, 0xFF, 0xFF,
        };
        static const uint8_t CLOSED_HAND_XOR_MASK[] = {
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x0D, 0xB0, 0x0F, 0xF4, 0x07, 0xFC, 0x07, 0xFC,
            0x1F, 0xFC, 0x1F, 0xFC, 0x0F, 0xF8, 0x07, 0xF0,
            0x03, 0xF0, 0x03, 0xF0, 0x00, 0x00, 0x00, 0x00,
        };
        _Static_assert(sizeof(CLOSED_HAND_AND_MASK) == 32, "");
        _Static_assert(sizeof(CLOSED_HAND_XOR_MASK) == 32, "");
        // clang-format on

        if (pw->hCursorClosedHand == NULL)
            pw->hCursorClosedHand = CreateCursor(NULL, 8, 8, 16, 16, CLOSED_HAND_AND_MASK, CLOSED_HAND_XOR_MASK);
        cursor = pw->hCursorClosedHand;
        break;
    }

    case PW_CURSOR_RESIZE_WE:
        cursor = LoadCursorW(NULL, (LPCWSTR)IDC_SIZEWE);
        break;
    case PW_CURSOR_RESIZE_NS:
        cursor = LoadCursorW(NULL, (LPCWSTR)IDC_SIZENS);
        break;
    case PW_CURSOR_RESIZE_NESW:
        cursor = LoadCursorW(NULL, (LPCWSTR)IDC_SIZENESW);
        break;
    case PW_CURSOR_RESIZE_NWSE:
        cursor = LoadCursorW(NULL, (LPCWSTR)IDC_SIZENWSE);
        break;
    }

    SetCursor(cursor);
}

// https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-messagebeep
void pw_beep() { MessageBeep(MB_OK); }

PWEvent PWTranslateMouseEvent(CplugWindow* pw, WPARAM wParam, LPARAM lParam)
{
    PWEvent e = {
        .gui                            = pw->gui,
        .mouse.x                        = GET_X_LPARAM(lParam),
        .mouse.y                        = GET_Y_LPARAM(lParam),
        .mouse.modifiers                = 0,
        .mouse.time_ms                  = GetMessageTime(),
        .mouse.double_click_interval_ms = GetDoubleClickTime(),
    };
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-mousemove
    if (wParam & MK_CONTROL)
        e.mouse.modifiers |= PW_MOD_KEY_CTRL;
    if (wParam & MK_LBUTTON)
        e.mouse.modifiers |= PW_MOD_LEFT_BUTTON;
    if (wParam & MK_MBUTTON)
        e.mouse.modifiers |= PW_MOD_MIDDLE_BUTTON;
    if (wParam & MK_RBUTTON)
        e.mouse.modifiers |= PW_MOD_RIGHT_BUTTON;
    if (wParam & MK_SHIFT)
        e.mouse.modifiers |= PW_MOD_KEY_SHIFT;
    if (wParam & MK_CONTROL)
        e.mouse.modifiers |= PW_MOD_KEY_CTRL;
    // if (GetAsyncKeyState(VK_MENU) & 0x8000)
    if (GetKeyState(VK_MENU) & 0x8000)
        e.mouse.modifiers |= PW_MOD_KEY_ALT;

    return e;
}

uint32_t PWGetKeyModifiers()
{
    uint32_t modifiers = 0;
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getkeystate
    if (GetKeyState(VK_LBUTTON) & 0x8000)
        modifiers |= PW_MOD_LEFT_BUTTON;
    if (GetKeyState(VK_RBUTTON) & 0x8000)
        modifiers |= PW_MOD_RIGHT_BUTTON;
    if (GetKeyState(VK_MBUTTON) & 0x8000)
        modifiers |= PW_MOD_MIDDLE_BUTTON;
    if (GetKeyState(VK_SHIFT) & 0x8000)
        modifiers |= PW_MOD_KEY_SHIFT;
    if (GetKeyState(VK_CONTROL) & 0x8000)
        modifiers |= PW_MOD_KEY_CTRL;
    if (GetKeyState(VK_MENU) & 0x8000)
        modifiers |= PW_MOD_KEY_ALT;
    return modifiers;
}

// Direct Manipulation
// Once a touchpad contact is handed to Direct Manipulation, Windows stops sending WM_MOUSEWHEEL for it, so two finger
// pans are handled here too and sent as PW_EVENT_MOUSE_TOUCHPAD_XXX events, like macOS.
// Based on Chromium's DirectManipulationHelper
// https://learn.microsoft.com/en-us/windows/win32/directmanipulation/direct-manipulation-portal

// https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getrawinputdevicelist
// Plenty of old budget laptops won't actually support DirectManipulation, even though many of the DirectManipulation
// APIs will return S_OK on init. Old drivers like Elan or Synaptics (I've only tested this on a laptop with Synaptics
// dirvers) turn gestures into WM_MOUSEWHEEL events. Two finger scrolling changes the wParam y offset, and pinch zoom
// will sneakily set the ctrl modifer, which in most apps is the convention for zoom with a mouse wheel. It's janky.
static BOOL PWHasPrecisionTouchpad()
{
    RAWINPUTDEVICELIST List[64] = {0};
    UINT               Num      = ARRAYSIZE(List);
    UINT               Count    = GetRawInputDeviceList(List, &Num, sizeof(RAWINPUTDEVICELIST));
    if (Count == (UINT)-1)
        return FALSE;

    for (UINT i = 0; i < Count; i++)
    {
        if (List[i].dwType != RIM_TYPEHID)
            continue;
        RID_DEVICE_INFO Info = {.cbSize = sizeof(Info)};
        UINT            Size = sizeof(Info);
        if (GetRawInputDeviceInfoW(List[i].hDevice, RIDI_DEVICEINFO, &Info, &Size) == (UINT)-1)
            continue;
        if (Info.hid.usUsagePage == 0x0D && Info.hid.usUsage == 0x05)
            return TRUE;
    }
    return FALSE;
}

static inline CplugWindow* PWDMShiftPtr(IDirectManipulationViewportEventHandler* pHandler)
{
    CplugWindow* pw = (CplugWindow*)((char*)pHandler - offsetof(CplugWindow, DirectManipulation));
    return pw;
}

static BOOL PWDMIsIdentity(float Scale, float X, float Y)
{
    const float Epsilon = 1e-3f;
    return Scale > 1 - Epsilon && Scale < 1 + Epsilon && X > -Epsilon && X < Epsilon && Y > -Epsilon && Y < Epsilon;
}

// For magnify events, x & y are the cursor position. For touchpad events, they are deltas
static void PWDMSendEvent(CplugWindow* pw, enum PWEventType Type, float X, float Y, float Magnification)
{
    PWEvent e = {
        .type                           = Type,
        .gui                            = pw->gui,
        .mouse.x                        = X,
        .mouse.y                        = Y,
        .mouse.modifiers                = PWGetKeyModifiers(),
        .mouse.time_ms                  = GetMessageTime(),
        .mouse.double_click_interval_ms = GetDoubleClickTime(),
        .mouse.magnification            = Magnification,
    };
    PWSendEvent(&e);
}

static void PWDMSendMagnifyEvent(CplugWindow* pw, enum PWEventType Type, float Magnification)
{
    POINT Cursor = {0};
    GetCursorPos(&Cursor);
    ScreenToClient(pw->hwnd, &Cursor);
    PWDMSendEvent(pw, Type, Cursor.x, Cursor.y, Magnification);
}

static void PWDMEndGesture(CplugWindow* pw)
{
    if (pw->DirectManipulation.Gesture == PW_DM_GESTURE_PAN)
        PWDMSendEvent(pw, PW_EVENT_MOUSE_TOUCHPAD_END, 0, 0, 0);
    if (pw->DirectManipulation.Gesture == PW_DM_GESTURE_PINCH)
        PWDMSendMagnifyEvent(pw, PW_EVENT_MOUSE_MAGNIFY_END, 0);
    pw->DirectManipulation.Gesture = PW_DM_GESTURE_NONE;
}

HRESULT STDMETHODCALLTYPE
PWDirectManipulation_QueryInterface(IDirectManipulationViewportEventHandler* This, REFIID riid, void** ppvObject)
{
    if (0 == memcmp(riid, &PW_IID_IDirectManipulationViewportEventHandler, sizeof(*riid)) ||
        0 == memcmp(riid, &IID_IUnknown, sizeof(*riid)))
    {
        This->lpVtbl->AddRef(This);
        *ppvObject = This;
        return S_OK;
    }
    *ppvObject = NULL;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE PWDirectManipulation_AddRef(IDirectManipulationViewportEventHandler* This)
{
    CplugWindow* pw = PWDMShiftPtr(This);
    return _InlineInterlockedAdd(&pw->DirectManipulation.RefCount, 1);
}

ULONG STDMETHODCALLTYPE PWDirectManipulation_Release(IDirectManipulationViewportEventHandler* This)
{
    CplugWindow* pw = PWDMShiftPtr(This);
    return _InlineInterlockedAdd(&pw->DirectManipulation.RefCount, -1);
}

// https://learn.microsoft.com/en-us/windows/win32/api/directmanipulation/nf-directmanipulation-idirectmanipulationviewporteventhandler-onviewportstatuschanged
HRESULT STDMETHODCALLTYPE PWDirectManipulation_OnViewportStatusChanged(
    IDirectManipulationViewportEventHandler* This,
    IDirectManipulationViewport*             viewport,
    DIRECTMANIPULATION_STATUS                current,
    DIRECTMANIPULATION_STATUS                previous)
{
    CplugWindow* pw = PWDMShiftPtr(This);
    if (current == previous || current == DIRECTMANIPULATION_RUNNING || current == DIRECTMANIPULATION_INERTIA)
        return S_OK;

    // Fingers lifted & any inertia has finished, or the viewport was disabled
    PWDMEndGesture(pw);

    // Return the content to identity, so the transform doesn't drift or hit zoom limits over many gestures.
    // Updates this causes are ignored until the content reaches identity. See PWDirectManipulation_OnContentUpdated()
    const BOOL IsIdentity =
        PWDMIsIdentity(pw->DirectManipulation.LastScale, pw->DirectManipulation.LastX, pw->DirectManipulation.LastY);
    if (current == DIRECTMANIPULATION_READY && !IsIdentity && !pw->DirectManipulation.Resetting)
    {
        pw->DirectManipulation.Resetting = TRUE;
        // https://learn.microsoft.com/en-us/windows/win32/api/directmanipulation/nf-directmanipulation-idirectmanipulationviewport-zoomtorect
        HRESULT hr = viewport->lpVtbl->ZoomToRect(viewport, 0, 0, PW_DM_VIEWPORT_SIZE, PW_DM_VIEWPORT_SIZE, FALSE);
        PW_ASSERT(SUCCEEDED(hr));
        if (FAILED(hr))
            pw->DirectManipulation.Resetting = FALSE;
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE PWDirectManipulation_OnViewportUpdated(
    IDirectManipulationViewportEventHandler* This,
    IDirectManipulationViewport*             viewport)
{
    return S_OK;
}

// https://learn.microsoft.com/en-us/windows/win32/api/directmanipulation/nf-directmanipulation-idirectmanipulationviewporteventhandler-oncontentupdated
HRESULT STDMETHODCALLTYPE PWDirectManipulation_OnContentUpdated(
    IDirectManipulationViewportEventHandler* This,
    IDirectManipulationViewport*             viewport,
    IDirectManipulationContent*              content)
{
    CplugWindow* pw = PWDMShiftPtr(This);

    // [scale x, rotation, rotation, scale y, translation x, translation y]
    // https://learn.microsoft.com/en-us/windows/win32/api/directmanipulation/nf-directmanipulation-idirectmanipulationcontent-getcontenttransform
    float   Matrix[6] = {0};
    HRESULT hr        = content->lpVtbl->GetContentTransform(content, Matrix, ARRAYSIZE(Matrix));
    PW_ASSERT(SUCCEEDED(hr));
    if (FAILED(hr))
        return hr;

    const float Scale = Matrix[0];
    const float X     = Matrix[4];
    const float Y     = Matrix[5];

    // Same as macOS: scale *= 1 + magnification
    const float Magnification = Scale / pw->DirectManipulation.LastScale - 1;
    const float DeltaX        = X - pw->DirectManipulation.LastX;
    const float DeltaY        = Y - pw->DirectManipulation.LastY;

    pw->DirectManipulation.LastScale = Scale;
    pw->DirectManipulation.LastX     = X;
    pw->DirectManipulation.LastY     = Y;

    if (pw->DirectManipulation.Resetting)
    {
        if (PWDMIsIdentity(Scale, X, Y))
            pw->DirectManipulation.Resetting = FALSE;
        return S_OK;
    }

    // A pan may turn into a pinch, but not the other way around. A pinch also translates the content to keep it
    // centred between the fingers, which we ignore
    const BOOL IsScaling = Magnification > 1e-4f || Magnification < -1e-4f;
    if (IsScaling && pw->DirectManipulation.Gesture != PW_DM_GESTURE_PINCH)
    {
        PWDMEndGesture(pw);
        pw->DirectManipulation.Gesture = PW_DM_GESTURE_PINCH;
        PWDMSendMagnifyEvent(pw, PW_EVENT_MOUSE_MAGNIFY_BEGIN, Magnification);
    }
    else if (IsScaling)
    {
        PWDMSendMagnifyEvent(pw, PW_EVENT_MOUSE_MAGNIFY_UPDATE, Magnification);
    }
    else if (pw->DirectManipulation.Gesture != PW_DM_GESTURE_PINCH && (DeltaX != 0 || DeltaY != 0))
    {
        enum PWEventType Type = PW_EVENT_MOUSE_TOUCHPAD_MOVE;
        if (pw->DirectManipulation.Gesture == PW_DM_GESTURE_NONE)
            Type = PW_EVENT_MOUSE_TOUCHPAD_BEGIN;
        pw->DirectManipulation.Gesture = PW_DM_GESTURE_PAN;
        PWDMSendEvent(pw, Type, DeltaX, DeltaY, 0);
    }
    return S_OK;
}

void PWDMUninit(CplugWindow* pw, HWND hwnd)
{
    if (pw->DirectManipulation.pViewport)
    {
        IDirectManipulationViewport* pViewport = pw->DirectManipulation.pViewport;
        pViewport->lpVtbl->Stop(pViewport);
        if (pw->DirectManipulation.HandlerCookie)
            pViewport->lpVtbl->RemoveEventHandler(pViewport, pw->DirectManipulation.HandlerCookie);
        pViewport->lpVtbl->Abandon(pViewport);
        pViewport->lpVtbl->Release(pViewport);
        pw->DirectManipulation.pViewport     = NULL;
        pw->DirectManipulation.HandlerCookie = 0;
    }
    if (pw->DirectManipulation.pUpdateManager)
    {
        pw->DirectManipulation.pUpdateManager->lpVtbl->Release(pw->DirectManipulation.pUpdateManager);
        pw->DirectManipulation.pUpdateManager = NULL;
    }
    if (pw->DirectManipulation.pManager)
    {
        pw->DirectManipulation.pManager->lpVtbl->Deactivate(pw->DirectManipulation.pManager, hwnd);
        pw->DirectManipulation.pManager->lpVtbl->Release(pw->DirectManipulation.pManager);
        pw->DirectManipulation.pManager = NULL;
    }
}

// Requires COM to be initialised on this thread
void PWDMInit(CplugWindow* pw)
{
    cplug_log("DM: precision touchpad present = %s", PWHasPrecisionTouchpad() ? "TRUE" : "FALSE");

    pw->DirectManipulation.lpVtbl                       = &pw->DirectManipulation.Vtbl;
    pw->DirectManipulation.Vtbl.QueryInterface          = PWDirectManipulation_QueryInterface;
    pw->DirectManipulation.Vtbl.AddRef                  = PWDirectManipulation_AddRef;
    pw->DirectManipulation.Vtbl.Release                 = PWDirectManipulation_Release;
    pw->DirectManipulation.Vtbl.OnViewportStatusChanged = PWDirectManipulation_OnViewportStatusChanged;
    pw->DirectManipulation.Vtbl.OnViewportUpdated       = PWDirectManipulation_OnViewportUpdated;
    pw->DirectManipulation.Vtbl.OnContentUpdated        = PWDirectManipulation_OnContentUpdated;
    pw->DirectManipulation.RefCount                     = 1;
    pw->DirectManipulation.LastScale                    = 1;

    const BOOL IsWindows8OrGreater = pw->OsVersionInfo.dwMajorVersion > 6 ||
                                     (pw->OsVersionInfo.dwMajorVersion == 6 && pw->OsVersionInfo.dwMinorVersion >= 2);
    if (!IsWindows8OrGreater)
        return;

    if (PW_GetPointerType == NULL)
        *(FARPROC*)&PW_GetPointerType = GetProcAddress(GetModuleHandleW(L"user32"), "GetPointerType");
    if (PW_GetPointerType == NULL)
        return;

    // https://learn.microsoft.com/en-us/windows/win32/api/directmanipulation/nn-directmanipulation-idirectmanipulationmanager
    HRESULT hr = CoCreateInstance(
        &PW_CLSID_DirectManipulationManager,
        NULL,
        CLSCTX_INPROC_SERVER,
        &PW_IID_IDirectManipulationManager,
        (void**)&pw->DirectManipulation.pManager);
    IDirectManipulationManager* pManager = pw->DirectManipulation.pManager;

    if (SUCCEEDED(hr))
        hr = pManager->lpVtbl->GetUpdateManager(
            pManager,
            &PW_IID_IDirectManipulationUpdateManager,
            (void**)&pw->DirectManipulation.pUpdateManager);
    if (SUCCEEDED(hr))
        hr = pManager->lpVtbl->CreateViewport(
            pManager,
            NULL,
            pw->hwnd,
            &PW_IID_IDirectManipulationViewport,
            (void**)&pw->DirectManipulation.pViewport);

    IDirectManipulationViewport* pViewport = pw->DirectManipulation.pViewport;
    if (SUCCEEDED(hr))
    {
        // Pinch is configured without inertia, so the zoom stops as soon as your fingers do, like macOS
        // https://learn.microsoft.com/en-us/windows/win32/api/directmanipulation/ne-directmanipulation-directmanipulation_configuration
        const DIRECTMANIPULATION_CONFIGURATION Config =
            DIRECTMANIPULATION_CONFIGURATION_INTERACTION | DIRECTMANIPULATION_CONFIGURATION_TRANSLATION_X |
            DIRECTMANIPULATION_CONFIGURATION_TRANSLATION_Y | DIRECTMANIPULATION_CONFIGURATION_TRANSLATION_INERTIA |
            DIRECTMANIPULATION_CONFIGURATION_SCALING;
        hr = pViewport->lpVtbl->ActivateConfiguration(pViewport, Config);
    }
    // We call Update() ourselves every tick. See WM_TIMER
    if (SUCCEEDED(hr))
        hr = pViewport->lpVtbl->SetViewportOptions(pViewport, DIRECTMANIPULATION_VIEWPORT_OPTIONS_MANUALUPDATE);
    if (SUCCEEDED(hr))
        hr = pViewport->lpVtbl->AddEventHandler(
            pViewport,
            pw->hwnd,
            (IDirectManipulationViewportEventHandler*)&pw->DirectManipulation,
            &pw->DirectManipulation.HandlerCookie);
    if (SUCCEEDED(hr))
    {
        RECT Rect = {0, 0, PW_DM_VIEWPORT_SIZE, PW_DM_VIEWPORT_SIZE};
        hr        = pViewport->lpVtbl->SetViewportRect(pViewport, &Rect);
    }
    if (SUCCEEDED(hr))
        hr = pManager->lpVtbl->Activate(pManager, pw->hwnd);
    if (SUCCEEDED(hr))
        hr = pViewport->lpVtbl->Enable(pViewport);

    PW_ASSERT(SUCCEEDED(hr));
    if (FAILED(hr))
        PWDMUninit(pw, pw->hwnd);
}

void pw_set_clipboard_text(void* _pw, const char* text)
{
    // cplug_log("pw_set_clipboard_text => %p %p %p", _pw, text);
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-openclipboard
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-closeclipboard
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-emptyclipboard
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setclipboarddata
    CplugWindow* pw = _pw;
    // https://devblogs.microsoft.com/oldnewthing/20210526-00/?p=105252
    BOOL ok = OpenClipboard(pw->hwnd);
    PW_ASSERT(ok);
    if (!ok)
        return;

    ok = EmptyClipboard();
    PW_ASSERT(ok);
    if (!ok)
    {
        CloseClipboard();
        return;
    }

    // https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-globalalloc
    // https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-globallock
    // https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-globalunlock
    // https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-globalfree
    // https://learn.microsoft.com/en-us/windows/win32/api/stringapiset/nf-stringapiset-multibytetowidechar
    int     utf16_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, NULL, 0);
    HGLOBAL hMem      = GlobalAlloc(GMEM_MOVEABLE, sizeof(WCHAR) * (utf16_len + 1));
    if (hMem == NULL)
    {
        CloseClipboard();
        return;
    }
    WCHAR* utf16 = GlobalLock(hMem);
    if (utf16 == NULL)
    {
        CloseClipboard();
        GlobalFree(hMem);
        return;
    }

    MultiByteToWideChar(CP_UTF8, 0, text, -1, utf16, utf16_len);
    utf16[utf16_len] = 0;
    GlobalUnlock(hMem);
    SetClipboardData(CF_UNICODETEXT, utf16);
    CloseClipboard();
}

bool pw_get_clipboard_text(void* _pw, char** ptext, size_t* len)
{
    // cplug_log("pw_get_clipboard_text => %p %p %p", _pw, ptext, len);
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-openclipboard
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-closeclipboard
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getclipboarddata
    // https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-globallock
    // https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-globalunlock
    // https://learn.microsoft.com/en-us/windows/win32/api/stringapiset/nf-stringapiset-widechartomultibyte

    CplugWindow* pw = _pw;

    BOOL    ClipboardOpen     = 0;
    HGLOBAL hGlobalData       = NULL;
    WCHAR*  ClipboardContents = NULL;
    char*   out               = NULL;
    size_t  outlen            = 0;

    *ptext = NULL;
    *len   = 0;

    ClipboardOpen = OpenClipboard(pw->hwnd);
    if (ClipboardOpen == FALSE) // Clipboard may be empty. eg. PC has started up, nothing copied to clipboard yet
        goto cleanup;

    hGlobalData = GetClipboardData(CF_UNICODETEXT);
    if (hGlobalData == NULL)
        goto cleanup;

    ClipboardContents = (WCHAR*)GlobalLock(hGlobalData);
    if (ClipboardContents == NULL)
        goto cleanup;

    outlen = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, ClipboardContents, -1, NULL, 0, NULL, NULL);
    PW_ASSERT(outlen);
    out = PW_MALLOC((outlen + 1));
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, ClipboardContents, -1, out, outlen, NULL, NULL);
    out[outlen] = 0;

    *ptext = out;
    *len   = outlen;

cleanup:
    if (ClipboardContents)
        GlobalUnlock(hGlobalData);
    if (ClipboardOpen)
        CloseClipboard();

    return out != NULL;
}

void pw_free_clipboard_text(char* ptr)
{
    // cplug_log("pw_free_clipboard_text => %p %p", ptr);
    PW_ASSERT(ptr != NULL);
    PW_FREE(ptr);
}

void pw_get_screen_size(uint32_t* width, uint32_t* height)
{
    // cplug_log("pw_get_screen_size => %p %p", width, height);
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getwindowrect
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getdesktopwindow
    RECT Rect;
    HWND Desktop = GetDesktopWindow();
    GetWindowRect(Desktop, &Rect);
    *width  = Rect.right - Rect.left;
    *height = Rect.bottom - Rect.top;
}

float pw_get_content_scale_factor(void* _pw)
{
    // cplug_log("pw_get_content_scale_factor => %p", _pw);
    CplugWindow* pw = _pw;
    return pw->content_scale_factor;
}
float pw_get_backing_scale_factor(void* _pw) { return 1.0f; }

void* pw_get_native_window(void* _pw)
{
    // cplug_log("pw_get_native_window => %p", _pw);
    CplugWindow* pw = _pw;
    return pw->hwnd;
}

void pw_acquire_backbuffer(void* _pw)
{
#ifdef PW_DX11
    CplugWindow* pw        = _pw;
    pw->BackbufferAcquired = TRUE;
#endif
}

#ifdef PW_DX11
void* pw_get_dx11_device(void* _pw)
{
    // cplug_log("pw_get_dx11_device => %p", _pw);
    CplugWindow* pw = _pw;
    return pw->pDevice;
}

void* pw_get_dx11_device_context(void* _pw)
{
    // cplug_log("pw_get_dx11_device_context => %p", _pw);
    CplugWindow* pw = _pw;
    return pw->pDeviceContext;
}
void* pw_get_dx11_render_target_view(void* _pw)
{
    // cplug_log("pw_get_dx11_render_target_view => %p", _pw);
    CplugWindow* pw = _pw;
    HRESULT      hr = 0;

    if (pw->pSwapchain1 != NULL && pw->pRenderTarget == NULL)
    {
        hr = pw->pSwapchain1->lpVtbl->GetBuffer(pw->pSwapchain1, 0, &IID_ID3D11Texture2D, (void**)&pw->pRenderTarget);
        PW_ASSERT(SUCCEEDED(hr));
        PW_ASSERT(pw->pRenderTarget);
    }
    if (pw->pRenderTarget != NULL && pw->pRenderTargetView == NULL)
    {
        D3D11_RENDER_TARGET_VIEW_DESC ViewDesc;
        memset(&ViewDesc, 0, sizeof(ViewDesc));
        ViewDesc.Format = pw->SwapChainDesc1.Format;
        ViewDesc.ViewDimension =
            (pw->SwapChainDesc1.SampleDesc.Count > 1) ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;

        hr = pw->pDevice->lpVtbl->CreateRenderTargetView(
            pw->pDevice,
            (ID3D11Resource*)pw->pRenderTarget,
            &ViewDesc,
            &pw->pRenderTargetView);
        PW_ASSERT(SUCCEEDED(hr));
        PW_ASSERT(pw->pRenderTargetView);
    }
    return pw->pRenderTargetView;
}
void* pw_get_dx11_depth_stencil_view(void* _pw)
{
    // cplug_log("pw_get_dx11_depth_stencil_view => %p", _pw);
    CplugWindow* pw = _pw;
    HRESULT      hr = 0;

    if (pw->pDevice != NULL && pw->pDepthStencil == NULL)
    {
        D3D11_TEXTURE2D_DESC DepthStencilDesc;
        memset(&DepthStencilDesc, 0, sizeof(DepthStencilDesc));
        DepthStencilDesc.ArraySize          = 1;
        DepthStencilDesc.BindFlags          = D3D11_BIND_DEPTH_STENCIL;
        DepthStencilDesc.Format             = DXGI_FORMAT_D24_UNORM_S8_UINT;
        DepthStencilDesc.Width              = pw->SwapChainDesc1.Width;
        DepthStencilDesc.Height             = pw->SwapChainDesc1.Height;
        DepthStencilDesc.MipLevels          = 1;
        DepthStencilDesc.SampleDesc.Count   = pw->SwapChainDesc1.SampleDesc.Count;
        DepthStencilDesc.SampleDesc.Quality = pw->SwapChainDesc1.SampleDesc.Quality;

        hr = pw->pDevice->lpVtbl->CreateTexture2D(pw->pDevice, &DepthStencilDesc, NULL, &pw->pDepthStencil);
        PW_ASSERT(SUCCEEDED(hr));
        PW_ASSERT(pw->pDepthStencil);
    }
    if (pw->pDepthStencil != NULL && pw->pDepthStencilView == NULL)
    {
        D3D11_DEPTH_STENCIL_VIEW_DESC DepthViewDesc;
        memset(&DepthViewDesc, 0, sizeof(DepthViewDesc));
        DepthViewDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        DepthViewDesc.ViewDimension =
            (pw->SwapChainDesc1.SampleDesc.Count > 1) ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
        hr = pw->pDevice->lpVtbl->CreateDepthStencilView(
            pw->pDevice,
            (ID3D11Resource*)pw->pDepthStencil,
            &DepthViewDesc,
            &pw->pDepthStencilView);
        PW_ASSERT(SUCCEEDED(hr));
        PW_ASSERT(pw->pDepthStencilView);
    }
    return pw->pDepthStencilView;
}

// https://stackoverflow.com/questions/15583294/how-to-get-current-display-mode-resolution-refresh-rate-of-a-monitor-output-i
DWORD pw_get_monitor_display_frequency(HMONITOR monitor)
{
    DWORD DisplayFrequency = 60; // Default
    if (monitor)
    {
        // https://stackoverflow.com/questions/15583294/how-to-get-current-display-mode-resolution-refresh-rate-of-a-monitor-output-i
        // DXGI_OUTPUT_DESC OutputDesc;
        MONITORINFOEXW MonitorInfo;
        DEVMODE        DevMode;

        DevMode.dmSize        = sizeof(DEVMODE);
        DevMode.dmDriverExtra = 0;
        MonitorInfo.cbSize    = sizeof(MONITORINFOEX);

        // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getmonitorinfow
        BOOL ok = GetMonitorInfoW(monitor, (LPMONITORINFO)&MonitorInfo);
        PW_ASSERT(ok);

        // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-enumdisplaysettingsw
        ok = EnumDisplaySettingsW(MonitorInfo.szDevice, ENUM_CURRENT_SETTINGS, &DevMode);
        PW_ASSERT(ok);

        DisplayFrequency = DevMode.dmDisplayFrequency;

        // Makes any 144/288 fps monitor refresh at 72 fps
        // High refresh rates look great in games, but will often be wasted in audio software.
        // Metering of live audio benefits from high refresh rates, but it depends on new audio data
        // Consider common audio settings of sample rate = 48k & block size = 512 samples
        // With these settings, new audio can only be sent to the gui at a rate of 93.75/s (48000 / 512)
        // Also we lazily render on the main thread and we don't want to hog it too much.
        while (DisplayFrequency >= 100)
        {
            DisplayFrequency /= 2;
        }
    }
    return DisplayFrequency;
}

void _pw_close_vblank_adapter(D3DKMT_WAITFORVERTICALBLANKEVENT* pWait)
{
    if (pWait->hAdapter)
    {
        D3DKMT_CLOSEADAPTER Close = {pWait->hAdapter};
        D3DKMTCloseAdapter(&Close);
    }
    memset(pWait, 0, sizeof(*pWait));
}

DWORD pw_vblank_thread(_In_ LPVOID lpParameter)
{
    // Worth a read
    // https://stackoverflow.com/questions/49244480/correct-way-to-wait-for-vblank-on-windows-10-in-windowed-mode
    // https://armageddongames.net/archive/index.php/t-96793.html
    // https://learn.microsoft.com/en-au/windows/win32/api/dxgi/nf-dxgi-idxgioutput-waitforvblank

    CplugWindow* pw = lpParameter;

    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getmonitorinfow
    // NOTE: CreateDCW() is better for multi-window
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getdc
    // https://learn.microsoft.com/en-us/windows/win32/api/wingdi/nf-wingdi-createdcw
    // https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmthk/nf-d3dkmthk-d3dkmtopenadapterfromhdc
    // https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmthk/nf-d3dkmthk-d3dkmtwaitforverticalblankevent
    // https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmthk/nf-d3dkmthk-d3dkmtcloseadapter

    D3DKMT_WAITFORVERTICALBLANKEVENT Wait = {0};

    while (pw->VBlankThreadShouldExit == FALSE)
    {
        if (Wait.hAdapter == 0)
        {
            HMONITOR       hMonitor = MonitorFromWindow(pw->hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFOEXW Info     = {0};
            Info.cbSize             = sizeof(MONITORINFOEXW);
            BOOL ok                 = GetMonitorInfoW(hMonitor, (LPMONITORINFO)&Info);

            if (ok)
            {
                HDC                       hDc    = CreateDCW(NULL, Info.szDevice, NULL, NULL);
                D3DKMT_OPENADAPTERFROMHDC Open   = {.hDc = hDc};
                NTSTATUS                  Status = D3DKMTOpenAdapterFromHdc(&Open);
                PW_ASSERT(Status != STATUS_INVALID_PARAMETER);

                if (SUCCEEDED(Status))
                {
                    Wait.hAdapter = Open.hAdapter;
                    // TODO? Docs say this will save power with OpenGL. We aren't using that, maybe we should anyway?
                    // Lets hope we don't need to loop through monitors
                    Wait.hDevice       = 0;
                    Wait.VidPnSourceId = Open.VidPnSourceId;
                }

                DeleteDC(hDc);
            }
        }

        if (Wait.hAdapter)
        {
            NTSTATUS Status = D3DKMTWaitForVerticalBlankEvent(&Wait);
            PW_ASSERT(Status != STATUS_INVALID_PARAMETER);
            BOOL ok = SUCCEEDED(Status);
            // PW_ASSERT(ok);

#ifndef STATUS_DEVICE_REMOVED
#define STATUS_DEVICE_REMOVED ((NTSTATUS)0xC00002B6L)
#endif
            if (ok == FALSE) // May be STATUS_DEVICE_REMOVED error
            {
                _pw_close_vblank_adapter(&Wait);
            }
        }
        if (Wait.hAdapter == 0)
        {
            Sleep(10); // Fallback draw interval
        }
        PostMessageW(pw->hwnd, WM_VBLANK, 0, 0);
    }
    _pw_close_vblank_adapter(&Wait);
    return 0;
}

IDXGIOutput* _pw_find_dxgioutput(HMONITOR hMonitor, IDXGIFactory2* pFactory2)
{
    IDXGIOutput* pOutput = NULL;
    if (hMonitor != NULL && pFactory2 != NULL)
    {
        IDXGIAdapter* pAdapter_It = NULL;
        for (int i = 0;
             pOutput == NULL && pFactory2->lpVtbl->EnumAdapters(pFactory2, i, &pAdapter_It) != DXGI_ERROR_NOT_FOUND;
             i++)
        {
            IDXGIOutput* pOutput_It = NULL;
            for (int j = 0; pOutput == NULL &&
                            pAdapter_It->lpVtbl->EnumOutputs(pAdapter_It, j, &pOutput_It) != DXGI_ERROR_NOT_FOUND;
                 j++)
            {
                DXGI_OUTPUT_DESC Desc = {0};
                pOutput_It->lpVtbl->GetDesc(pOutput_It, &Desc);
                if (Desc.Monitor == hMonitor) // match
                {
                    pOutput = pOutput_It;
                    pOutput_It->lpVtbl->AddRef(pOutput_It);
                }
                PW_DX11_RELEASE(pOutput_It)
            }

            PW_DX11_RELEASE(pAdapter_It)
        }
    }
    return pOutput;
}

DWORD pw_vblank_thread2(_In_ LPVOID lpParameter)
{
    CplugWindow* pw = lpParameter;

    // https://learn.microsoft.com/en-us/windows/win32/procthread/scheduling-priorities
    // https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-setthreadpriority
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    HMONITOR     hMonitor = NULL;
    IDXGIOutput* pOutput  = NULL;

    // Ticking immediately after the vblank is the worst time to sample input. DWM has just latched its frame, so
    // whatever we present now waits ~1 refresh for the next composition, and input arriving during that refresh waits
    // for the frame after. Instead we sleep until just before the next vblank, leaving enough time for the main thread
    // to receive WM_VBLANK, tick and present.
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    // https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-createwaitabletimerexw
    // High resolution timers require Windows 10 1803. Without one we don't delay (post straight after the vblank)
    HANDLE hTimer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    LARGE_INTEGER QPF;
    QueryPerformanceFrequency(&QPF);
    const LONG64 MarginQPC        = QPF.QuadPart * 2 / 1000; // Slack for GPU work & DWM latching. Tune to taste
    LONG64       LastVBlankQPC    = 0;
    LONG64       RefreshPeriodQPC = 0;

    while (pw->VBlankThreadShouldExit == FALSE)
    {
        if (hMonitor != pw->LastMonitor)
        {
            hMonitor = pw->LastMonitor;
            if (pOutput != NULL)
            {
                PW_DX11_RELEASE(pOutput)
            }
            pOutput = _pw_find_dxgioutput(hMonitor, pw->pFactory2);

            LastVBlankQPC    = 0;
            RefreshPeriodQPC = 0;
        }

        if (pOutput)
        {
            pOutput->lpVtbl->WaitForVBlank(pOutput);

            LARGE_INTEGER Now;
            QueryPerformanceCounter(&Now);

            // WARNING: Mostly AI documentation, with a few of my own notes added
            // All times here are in QPC ticks. QPF.QuadPart = ticks per second, so QPF.QuadPart / N = 1/N seconds.
            //
            // 1. Estimate the refresh period
            //
            // Delta is the time between this vblank and the previous one. Usually that's one refresh period, plus a
            // little jitter from thread wakeup. Sometimes it isn't:
            //   - We may have missed a vblank (thread not scheduled in time, or we overslept), making Delta 2x, 3x...
            //     Note that oversleeping is out of our control, as it's closely tied to how the OS manages power usage,
            //     and it can change between OS updates
            //   - Our first estimate may itself have been one of those long gaps, or the monitor's refresh rate changed
            //
            // So we sort each Delta into one of these bands (E = current estimate of the refresh period):
            //
            //   Delta <= 2ms or >= 50ms   Outside any real display's range (500Hz - 20Hz). Ignore
            //   No estimate yet (E = 0)   Use Delta as the first estimate
            //   Delta < 3/4 E             Our estimate must be too long, since vblanks can't come early. Replace it
            //   3/4 E <= Delta < 5/4 E    Normal jitter. Nudge the estimate 1/8 of the way towards Delta. This is an
            //                             exponential moving average, which settles within ~8-16 frames
            //   Delta >= 5/4 E            Probably a missed vblank. Ignore
            //
            // Any constant delay between the real vblank and our thread waking cancels out in the subtraction, so it
            // doesn't affect the period (it does shift the post time slightly later, which MarginQPC absorbs).
            LONG64 Delta = Now.QuadPart - LastVBlankQPC;
            if ((LastVBlankQPC != 0) && (Delta > (QPF.QuadPart / 500)) && (Delta < (QPF.QuadPart / 20)))
            {
                if ((RefreshPeriodQPC == 0) || (Delta < ((RefreshPeriodQPC * 3) / 4)))
                    RefreshPeriodQPC = Delta;
                else if (Delta < ((RefreshPeriodQPC * 5) / 4))
                    RefreshPeriodQPC += ((Delta - RefreshPeriodQPC) / 8);
            }
            LastVBlankQPC = Now.QuadPart;

            // 2. Sleep until just before the next vblank
            //
            // Now is (roughly) vblank N, so vblank N+1 is at Now + RefreshPeriodQPC. We want the main thread's Present
            // to finish MarginQPC before N+1, and TickCostQPC is how long it takes from posting WM_VBLANK until Present
            // returns. Working backwards from N+1 gives the time to post:
            //
            //   Now                                  post                                    N+1
            //    |------------- WaitQPC --------------|------ TickCostQPC ------|- MarginQPC -|
            //    |<------------------------------- RefreshPeriodQPC ------------------------->|
            //
            //   WaitQPC = RefreshPeriodQPC - TickCostQPC - MarginQPC
            //
            // If WaitQPC is under 0.5ms (QPF / 2000), including negative when the tick takes longer than a frame, we
            // post immediately. A sleep that short isn't worth it, and oversleeping would miss vblank N+1.
            //
            // SetWaitableTimer takes 100ns units (10,000,000 per second), so ticks -> 100ns = ticks * 10^7 / QPF.
            // A negative due time means "relative to now" instead of an absolute time.
            LONG64 WaitQPC = RefreshPeriodQPC - pw->TickCostQPC - MarginQPC;
            if (hTimer && RefreshPeriodQPC != 0 && WaitQPC > QPF.QuadPart / 2000)
            {
                // https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-setwaitabletimer
                LARGE_INTEGER DueTime;
                DueTime.QuadPart = -(WaitQPC * 10000000 / QPF.QuadPart);
                if (SetWaitableTimer(hTimer, &DueTime, 0, NULL, NULL, FALSE))
                    WaitForSingleObject(hTimer, INFINITE);
            }
        }
        else
        {
            DWORD dwMilliseconds = 16; // Naive fallback

            if (pw->ModeDesc.RefreshRate.Numerator && pw->ModeDesc.RefreshRate.Denominator) // May be 0?
            {
                double RefreshRate =
                    (double)pw->ModeDesc.RefreshRate.Numerator / (double)pw->ModeDesc.RefreshRate.Denominator;
                dwMilliseconds  = (DWORD)(1000 / RefreshRate);
                dwMilliseconds += 0;
            }
            Sleep(dwMilliseconds);
        }

        // Only allow one WM_VBLANK in the queue. If the main thread is busy, a backlog of posted messages would be
        // handled ahead of the input messages behind them, adding a frame of latency each.
        if (InterlockedExchange(&pw->TickPending, 1) == 0)
        {
            LARGE_INTEGER Now;
            QueryPerformanceCounter(&Now);
            pw->TickPostedQPC = Now.QuadPart;
            PostMessageW(pw->hwnd, WM_VBLANK, 0, 0);
        }
    }

    if (hTimer)
        CloseHandle(hTimer);
    PW_DX11_RELEASE(pOutput)

    return 0;
}

#endif

void pw_uninit(CplugWindow* pw, HWND hwnd)
{
    // cplug_log("%s => %p %p", __FUNCTION__, pw, hwnd);
    if (hwnd == NULL)
        return;

    PW_ASSERT(IsWindow(hwnd));
    cplug_setParent(pw, NULL); // If still attached to a parent, stop any vsync threads & Timers

    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-unhookwindowshookex
    if (pw->hGetMessageHook)
    {
        BOOL ok = UnhookWindowsHookEx(pw->hGetMessageHook);
        PW_ASSERT(ok);
        pw->hGetMessageHook = NULL;
    }
    if (pw->hCallWndHook)
    {
        BOOL ok = UnhookWindowsHookEx(pw->hCallWndHook);
        PW_ASSERT(ok);
        pw->hCallWndHook = NULL;
    }

    // Before destroying the GUI. Stopping the viewport may end a gesture & send events
    PWDMUninit(pw, hwnd);

    HWND PrevValue = pw->hwnd;
    pw->hwnd       = hwnd; // just in case this is needed within pw_destroy_gui()
    pw_destroy_gui(pw->gui);
    pw->hwnd = PrevValue;
    pw->gui  = NULL;

    // https://learn.microsoft.com/en-us/windows/win32/api/ole2/nf-ole2-revokedragdrop
    // https://learn.microsoft.com/en-us/windows/win32/api/ole2/nf-ole2-oleuninitialize
    // NOTE: if the host has rudely called DestroyWindow on your child window before calling clap_plugin_gui_t::destroy
    // or IPlugView::release, Windows appears to unregister drag & drop
    HRESULT result = RevokeDragDrop(hwnd);
    PW_ASSERT(result == S_OK || result == DRAGDROP_E_NOTREGISTERED);

#ifdef PW_DX11
    PW_DX11_RELEASE(pw->pRenderTarget)
    PW_DX11_RELEASE(pw->pRenderTargetView)
    PW_DX11_RELEASE(pw->pDepthStencil)
    PW_DX11_RELEASE(pw->pDepthStencilView)
    PW_DX11_RELEASE(pw->pSwapchain1)
    PW_DX11_RELEASE(pw->pDeviceContext)
    PW_DX11_RELEASE(pw->pDevice)
    PW_DX11_RELEASE(pw->pFactory2)
#endif
}

// https://learn.microsoft.com/en-us/windows/win32/api/winuser/nc-winuser-wndproc
LRESULT CALLBACK PWWndProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    // cplug_log("PWWndProc => %p %u %llu %lld", hwnd, uMsg, wParam, lParam);
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getwindowlongptrw
    // NOTE: Might be NULL during initialisation
    CplugWindow* pw = (void*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    switch (uMsg)
    {
    case WM_PAINT:
        break;
    // NOTE: some DAWs will rudely call DestroyWindow on your hwnd before calling cplug_destroyGUI
    // (inside clap_plugin_gui_t::destroy and IPlugView::release)
    case WM_DESTROY:
    {
        pw->hwnd = NULL;
        pw_uninit(pw, hwnd);
        break;
    }
    // https://learn.microsoft.com/en-us/windows/win32/winmsg/wm-move
    case WM_MOVE:
#if PW_DX11
        if (pw) // May be NULL. WM_MOVE Gets sent before we set PWWndProc
            pw->WindowMoved = TRUE;
        return 0;
#endif
        break;
    case WM_SETCURSOR:
        return 0;
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-killfocus
    case WM_KILLFOCUS:
        // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-unhookwindowshookex
        if (pw->hGetMessageHook)
            UnhookWindowsHookEx(pw->hGetMessageHook);
        pw->hGetMessageHook    = NULL;
        pw->hPrevKeyboardFocus = NULL;
        PWSendEvent(&(PWEvent){.type = PW_EVENT_KEY_FOCUS_LOST, .gui = pw->gui});
        return 0;
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-lbuttondown
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-mbuttondown
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-rbuttondown
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
    {
        // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setcapture
        SetCapture(hwnd);
        PWEvent e = PWTranslateMouseEvent(pw, wParam, lParam);
        if (uMsg == WM_LBUTTONDOWN)
            e.type = PW_EVENT_MOUSE_LEFT_DOWN;
        if (uMsg == WM_MBUTTONDOWN)
            e.type = PW_EVENT_MOUSE_MIDDLE_DOWN;
        if (uMsg == WM_RBUTTONDOWN)
            e.type = PW_EVENT_MOUSE_RIGHT_DOWN;
        PWSendEvent(&e);
        return 0;
    }
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-lbuttonup
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-mbuttonup
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-rbuttonup
    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
    case WM_RBUTTONUP:
    {
        // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-releasecapture
        ReleaseCapture();
        PWEvent e = PWTranslateMouseEvent(pw, wParam, lParam);

        if (uMsg == WM_LBUTTONUP)
            e.type = PW_EVENT_MOUSE_LEFT_UP;
        if (uMsg == WM_MBUTTONUP)
            e.type = PW_EVENT_MOUSE_MIDDLE_UP;
        if (uMsg == WM_RBUTTONUP)
            e.type = PW_EVENT_MOUSE_RIGHT_UP;
        PWSendEvent(&e);
        return 0;
    }
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-mousemove
    case WM_MOUSEMOVE:
    {
        // https://learn.microsoft.com/en-us/windows/win32/api/winuser/ns-winuser-trackmouseevent
        TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, HOVER_DEFAULT};
        TrackMouseEvent(&tme);

        PWEvent e = PWTranslateMouseEvent(pw, wParam, lParam);
        // Windows has no WM_MOUSEMOVE event, so we have to do this.
        if (pw->MouseIsOver)
        {
            e.type = PW_EVENT_MOUSE_MOVE;
        }
        else
        {
            e.type = PW_EVENT_MOUSE_ENTER;

            pw->MouseIsOver = TRUE;
            SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
        }
        PWSendEvent(&e);

        return 0;
    }
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-mousewheel
    case WM_MOUSEWHEEL:
    {
        PWEvent e = PWTranslateMouseEvent(pw, wParam, lParam);
        e.type    = PW_EVENT_MOUSE_WHEEL;
        e.mouse.x = 0;
        e.mouse.y = GET_WHEEL_DELTA_WPARAM(wParam);
        PWSendEvent(&e);
        // cplug_log("WM_MOUSEWHEEL: %f %f 0x%x", e.mouse.x, e.mouse.y, e.mouse.modifiers);
        return 0;
    }
    // Sent when a touch screen or touchpad contact first lands on our window, while Direct Manipulation is active
    // https://learn.microsoft.com/en-us/previous-versions/windows/desktop/inputmsg/dm-pointerhittest
    case DM_POINTERHITTEST:
    {
        // Only take precision touchpad contacts. Touch screens & pens keep their default behaviour
        const UINT32 PointerId   = GET_POINTERID_WPARAM(wParam);
        DWORD        PointerType = 0;
        if (pw && pw->DirectManipulation.pViewport && PW_GetPointerType(PointerId, &PointerType) &&
            PointerType == PW_PT_TOUCHPAD)
        {
            IDirectManipulationViewport* pViewport = pw->DirectManipulation.pViewport;
            HRESULT                      hr        = pViewport->lpVtbl->SetContact(pViewport, PointerId);
            PW_ASSERT(SUCCEEDED(hr));
            return 0;
        }
        break;
    }
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-mouseleave
    case WM_MOUSELEAVE:
    {
        pw->MouseIsOver = FALSE;

        PWEvent e = {0};
        e.type    = PW_EVENT_MOUSE_EXIT;
        e.gui     = pw->gui;
        PWSendEvent(&e);
        return 0;
    }
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-char
    case WM_CHAR:
    {
        PWEvent e        = {0};
        e.type           = PW_EVENT_TEXT;
        e.gui            = pw->gui;
        e.text.modifiers = PWGetKeyModifiers();

        LPCWCH utf16 = (LPCWCH)&wParam;
        LPSTR  utf8  = (LPSTR)&e.text.codepoint;

        // https://learn.microsoft.com/en-us/windows/win32/api/stringapiset/nf-stringapiset-widechartomultibyte
        int num = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, utf16, -1, utf8, sizeof(e.text.codepoint), 0, 0);
        PW_ASSERT(num);

        if (e.text.codepoint == 127) // DEL ASCII. Not considered text
            return 0;

        PWSendEvent(&e);
        return 0;
    }
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-syskeydown
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-syskeyup
    case WM_SYSKEYDOWN: // Required when apps use the ALT key
    case WM_SYSKEYUP:
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-keydown
    // https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-keyup
    case WM_KEYDOWN:
    case WM_KEYUP:
    {
        // https://learn.microsoft.com/en-us/windows/win32/inputdev/about-keyboard-input#keystroke-message-flags
        // https://learn.microsoft.com/en-us/windows/win32/inputdev/virtual-key-codes
        WORD keyFlags      = HIWORD(lParam);
        BOOL KeyIsReleased = (keyFlags & KF_UP) == KF_UP;

        PWEvent e = {
            .type            = KeyIsReleased ? PW_EVENT_KEY_UP : PW_EVENT_KEY_DOWN,
            .gui             = pw->gui,
            .key.virtual_key = wParam,
            .key.modifiers   = PWGetKeyModifiers(),
        };

        BOOL KeyRepeated = (keyFlags & KF_REPEAT) == KF_REPEAT;
        // Note: if the key was held down and "repeated", Windows will still set this flag on a key up event.
        if (KeyRepeated)
            e.key.modifiers |= PW_MOD_KEY_REPEAT;

        PWSendEvent(&e);
        return 0;
    }
    case WM_CHOOSE_FILE_CALLBACK:
    {
        if (pw->ChooseFile.callback)
            pw->ChooseFile.callback(
                pw->ChooseFile.callback_data,
                (const char* const*)pw->ChooseFile.pFilePaths,
                pw->ChooseFile.NumPaths);

        if (pw->ChooseFile.hThread)
        {
            WaitForSingleObject(pw->ChooseFile.hThread, INFINITE);
            CloseHandle(pw->ChooseFile.hThread);
            pw->ChooseFile.hThread = NULL;
        }

        PWFreeChooseFile(pw);
        break;
    }
    // https://learn.microsoft.com/en-us/windows/win32/winmsg/wm-timer
    case WM_TIMER:
    case WM_VBLANK:
    {
        PW_ASSERT(pw->gui != NULL);
        if (pw->gui == NULL)
            return 0;
#ifdef PW_DX11
        InterlockedExchange(&pw->TickPending, 0);
#endif
        // Process penging mouse messages, so we get up to date mouse positions this frame
        // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-peekmessagew
        {
            MSG Msg;
            while (PeekMessageW(&Msg, hwnd, WM_MOUSEFIRST, WM_MOUSELAST, PM_REMOVE))
                DispatchMessageW(&Msg);
        }
        // Runs Direct Manipulation's callbacks, which send touchpad & magnify events
        // https://learn.microsoft.com/en-us/windows/win32/api/directmanipulation/nf-directmanipulation-idirectmanipulationupdatemanager-update
        if (pw->DirectManipulation.pUpdateManager)
        {
            HRESULT hr =
                pw->DirectManipulation.pUpdateManager->lpVtbl->Update(pw->DirectManipulation.pUpdateManager, NULL);
            PW_ASSERT(SUCCEEDED(hr));
        }
#ifdef PW_DX11
        BOOL ShouldResizeBuffers = FALSE;
        BOOL ShouldResizeTarget  = FALSE;

        // Check if the window has moved to a new monitor...
        if (pw->WindowMoved)
        {
            pw->WindowMoved = FALSE;

            // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-monitorfromwindow
            // https://stackoverflow.com/questions/65677032/is-there-a-notification-when-a-window-is-moved-to-another-monitor
            HMONITOR CurrentMonitor = MonitorFromWindow(pw->hwnd, MONITOR_DEFAULTTONEAREST);
            if (CurrentMonitor != pw->LastMonitor)
            {
                pw->LastMonitor = CurrentMonitor;

                DWORD NewDisplayFrequency = pw_get_monitor_display_frequency(CurrentMonitor);
                if (NewDisplayFrequency != pw->ModeDesc.RefreshRate.Numerator)
                {
                    pw->ModeDesc.RefreshRate.Numerator = NewDisplayFrequency;

                    ShouldResizeTarget = TRUE;
                }
            }
        }
        PW_ASSERT(pw->NextWidth != 0);
        PW_ASSERT(pw->NextHeight != 0);
        if (pw->NextWidth != pw->SwapChainDesc1.Width || pw->NextHeight != pw->SwapChainDesc1.Height)
        {
            PW_DX11_RELEASE(pw->pRenderTarget)
            PW_DX11_RELEASE(pw->pRenderTargetView)
            PW_DX11_RELEASE(pw->pDepthStencil)
            PW_DX11_RELEASE(pw->pDepthStencilView)

            pw->SwapChainDesc1.Width  = pw->NextWidth;
            pw->SwapChainDesc1.Height = pw->NextHeight;
            pw->ModeDesc.Width        = pw->NextWidth;
            pw->ModeDesc.Height       = pw->NextHeight;

            ShouldResizeBuffers = TRUE;
            ShouldResizeTarget  = TRUE;
        }

        if (pw->pSwapchain1)
        {
            if (ShouldResizeBuffers)
            {
                HRESULT hr = pw->pSwapchain1->lpVtbl->ResizeBuffers(
                    pw->pSwapchain1,
                    pw->SwapChainDesc1.BufferCount,
                    pw->SwapChainDesc1.Width,
                    pw->SwapChainDesc1.Height,
                    pw->SwapChainDesc1.Format,
                    0);
                PW_ASSERT(SUCCEEDED(hr));
            }

            // https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-resizetarget
            if (ShouldResizeTarget)
            {
                HRESULT hr = pw->pSwapchain1->lpVtbl->ResizeTarget(pw->pSwapchain1, &pw->ModeDesc);
                PW_ASSERT(SUCCEEDED(hr));
            }
        }
        pw->BackbufferAcquired = FALSE;
#endif

        pw_tick(pw->gui);

#ifdef PW_DX11
        if (pw->pSwapchain1)
        {
            // Present if the app drew this tick, or a frame it drew earlier hasn't gone through yet
            BOOL ShouldPresent = pw->BackbufferAcquired || pw->PresentPending;
            if (ShouldPresent)
            {
                // https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-present
                // https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgiswapchain1-present1
                UINT    Flags = DXGI_PRESENT_DO_NOT_WAIT; // Never block the UI/main thread!
                HRESULT hr    = pw->pSwapchain1->lpVtbl->Present(pw->pSwapchain1, 0, Flags);
                PW_ASSERT(hr == S_OK || hr == DXGI_STATUS_OCCLUDED || hr == DXGI_ERROR_WAS_STILL_DRAWING);

                // The frame is still in the backbuffer, so a present that didn't go through is retried next tick
                pw->PresentPending = hr != S_OK;
            }

            // Tell the vblank thread how early it needs to post WM_VBLANK. This includes time spent waiting in the
            // message queue, which depends on how busy the host keeps the main thread.
            // Tracks recent peaks, decaying slowly so a single slow frame doesn't leave us rendering early for long
            if (pw->TickPostedQPC != 0)
            {
                LONG64        CostDecay = 4;
                LARGE_INTEGER Now;
                QueryPerformanceCounter(&Now);
                LONG64 Cost     = Now.QuadPart - pw->TickPostedQPC;
                LONG64 Prev     = pw->TickCostQPC - (pw->TickCostQPC / CostDecay);
                pw->TickCostQPC = Cost > Prev ? Cost : Prev;
            }
        }
#endif
        return 0;
    }
    default:
        break;
    }

    return DefWindowProcW(hwnd, uMsg, wParam, lParam);
}

// https://learn.microsoft.com/en-us/previous-versions/windows/desktop/legacy/ms644981(v=vs.85)
LRESULT CALLBACK PWGetMsgProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    // cplug_log("PWGetMsgProc => %d %llu %lld", nCode, wParam, lParam);
    MSG* msg = (MSG*)lParam;

    // Check application is trying to dequeue a message
    if (nCode == HC_ACTION && wParam == PM_REMOVE)
    {
        BOOL IsKeyEvent = msg->message == WM_KEYDOWN | msg->message == WM_KEYUP | msg->message == WM_CHAR;
        if (IsKeyEvent && GetWindowLongPtrW(msg->hwnd, GWLP_ID) == PW_UNIQUE_INT_ID)
        {
            PWWndProc(msg->hwnd, msg->message, msg->wParam, msg->lParam);

            // Calling TranslateMessage here immediately triggers this GetMsgProc callback
            // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-translatemessage#remarks
            TranslateMessage(msg);

            // JUCE use this to remove duplicate WM_CHAR messages in the queue.
            // REUK mentioned on Discord that Japanese characters have this problem
            MSG NextMsg;
            memset(&NextMsg, 0, sizeof(NextMsg));
            PeekMessageW(&NextMsg, msg->hwnd, WM_CHAR, WM_DEADCHAR, PM_REMOVE);

            // Overwite the message so nasty hosts like Reaper & Ableton can't consume it eg. the spacebar
            // https://forum.cockos.com/showthread.php?t=236843
            memset(msg, 0, sizeof(*msg));
            msg->message = WM_USER;

            return 1;
        }
    }

    return 0;
}

// https://learn.microsoft.com/en-us/previous-versions/windows/desktop/legacy/ms633493(v=vs.85)
BOOL PWFindWindow_EnumChildProc(HWND hwnd, LPARAM UserData)
{
    BOOL IsOurWindow = GetWindowLongPtrW(hwnd, GWLP_ID) == PW_UNIQUE_INT_ID;
    if (IsOurWindow)
    {
        CplugWindow*  pw  = (void*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        CplugWindow** ppw = (CplugWindow**)UserData;
        *ppw              = pw;
    }
    return !IsOurWindow;
}

CplugWindow* PWFindWindow(HWND hwnd)
{
    CplugWindow* pw = NULL;
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-enumchildwindows
    EnumChildWindows(hwnd, PWFindWindow_EnumChildProc, (LPARAM)&pw);
    return pw;
}

// https://learn.microsoft.com/en-us/windows/win32/winmsg/callwndproc
LRESULT CALLBACK PWCallWndProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    // cplug_log("PWCallWndProc => %d %llu %lld", nCode, wParam, lParam);
    if (nCode == HC_ACTION)
    {
        CWPSTRUCT* cwp = (CWPSTRUCT*)lParam;

        // https://learn.microsoft.com/en-us/windows/win32/winmsg/wm-entersizemove
        // https://learn.microsoft.com/en-us/windows/win32/winmsg/wm-exitsizemove
        // https://learn.microsoft.com/en-us/windows/win32/winmsg/wm-sizing
        if (cwp->message == WM_ENTERSIZEMOVE || cwp->message == WM_EXITSIZEMOVE || cwp->message == WM_SIZING)
        {
            CplugWindow* pw = PWFindWindow(cwp->hwnd);
            if (pw)
            {
                if (cwp->message == WM_SIZING)
                {
                    // I've spotted Windows 11 sending cwp->wParam == 9, which is undocumented and possibly a bug
                    if (cwp->wParam > PW_RESIZE_UNKNOWN && cwp->wParam <= PW_RESIZE_BOTTOMRIGHT)
                        pw->ResizeDirection = cwp->wParam;
                    else
                        pw->ResizeDirection = PW_RESIZE_UNKNOWN;
                }
                if (cwp->message == WM_ENTERSIZEMOVE)
                {
                    PWEvent event = {.type = PW_EVENT_RESIZE_BEGIN, .gui = pw->gui};
                    PWSendEvent(&event);
                }
                if (cwp->message == WM_EXITSIZEMOVE)
                {
                    PWEvent event = {.type = PW_EVENT_RESIZE_END, .gui = pw->gui};
                    PWSendEvent(&event);
                    pw->ResizeDirection = PW_RESIZE_UNKNOWN;
                }
            }
        }
    }
    return 0;
}

void pw_get_keyboard_focus(void* _pw)
{
    // cplug_log("pw_get_keyboard_focus => %p", _pw);
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setfocus
    // https://learn.microsoft.com/en-us/windows/win32/api/libloaderapi/nf-libloaderapi-getmodulehandleexw
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setwindowshookexw
    CplugWindow* pw = _pw;
    if (pw->hPrevKeyboardFocus == NULL)
        pw->hPrevKeyboardFocus = SetFocus(pw->hwnd);

    if (pw->host_ctx->type != CPLUG_PLUGIN_IS_STANDALONE)
    {
        // This is a hack to deal with DAWs that use questionable win32 tricks
        // https://forum.juce.com/t/vst-plugin-isnt-getting-keystrokes/1633/71
        PW_ASSERT(pw->hGetMessageHook == NULL);
        if (pw->hGetMessageHook == NULL)
        {
            DWORD Flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
            static HMODULE hModule = NULL;
            if (hModule == NULL)
            {
                BOOL ok = GetModuleHandleExW(Flags, (LPCWSTR)&hModule, &hModule);
                PW_ASSERT(ok);
            }
            if (hModule)
                pw->hGetMessageHook = SetWindowsHookExW(WH_GETMESSAGE, PWGetMsgProc, hModule, 0);
        }
        PW_ASSERT(pw->hGetMessageHook != NULL);
    }
}

bool pw_check_keyboard_focus(const void* _pw)
{
    // cplug_log("pw_check_keyboard_focus => %p", _pw);
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getfocus
    const CplugWindow* pw = _pw;
    return GetFocus() == pw->hwnd;
}

void pw_release_keyboard_focus(void* _pw)
{
    // cplug_log("pw_release_keyboard_focus => %p", _pw);
    CplugWindow* pw = _pw;

    if (pw->host_ctx->type != CPLUG_PLUGIN_IS_STANDALONE)
    {
        PW_ASSERT(pw->hGetMessageHook != NULL);
        if (pw->hGetMessageHook)
        {
            UnhookWindowsHookEx(pw->hGetMessageHook);
            pw->hGetMessageHook = NULL;
        }
    }

    if (pw->hPrevKeyboardFocus)
    {
        SetFocus(pw->hPrevKeyboardFocus);
        pw->hPrevKeyboardFocus = NULL;
    }
}

typedef struct PWEnumFORMATETC
{
    struct IEnumFORMATETCVtbl* lpVtbl;
    struct IEnumFORMATETCVtbl  Vtbl;
    volatile LONG              RefCount;

    ULONG Index;
} PWEnumFORMATETC;

HRESULT STDMETHODCALLTYPE
PWEnumFORMATETC_QueryInterface(IEnumFORMATETC* This, REFIID riid, _COM_Outptr_ void** ppvObject)
{
    // cplug_log("PWEnumFORMATETC_QueryInterface => %p %p %p", This, riid, ppvObject);
    if (0 == memcmp(riid, &IID_IEnumFORMATETC, sizeof(*riid)) || 0 == memcmp(riid, &IID_IUnknown, sizeof(*riid)))
    {
        *ppvObject = This;
        This->lpVtbl->AddRef(This);
        return S_OK;
    }
    *ppvObject = NULL;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE PWEnumFORMATETC_AddRef(IEnumFORMATETC* This)
{
    // cplug_log("PWEnumFORMATETC_AddRef => %p", This);
    PWEnumFORMATETC* obj = (PWEnumFORMATETC*)This;
    return _InlineInterlockedAdd(&obj->RefCount, 1);
}

ULONG STDMETHODCALLTYPE PWEnumFORMATETC_Release(IEnumFORMATETC* This)
{
    // cplug_log("PWEnumFORMATETC_Release => %p", This);
    PWEnumFORMATETC* obj       = (PWEnumFORMATETC*)This;
    LONG             NextCount = _InlineInterlockedAdd(&obj->RefCount, -1);
    if (NextCount == 0)
    {
        PW_FREE(obj);
    }
    return NextCount;
}

// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-ienumformatetc-clone
HRESULT PWEnumFORMATETC_Clone(IEnumFORMATETC* This, __RPC__out IEnumFORMATETC** ppenum)
{
    // cplug_log("PWEnumFORMATETC_Clone => %p %p", This, ppenum);
    PWEnumFORMATETC* obj    = (PWEnumFORMATETC*)This;
    PWEnumFORMATETC* newobj = PW_MALLOC(sizeof(*obj));

    memcpy(newobj, obj, sizeof(*obj));
    newobj->RefCount = 1;

    *ppenum = (IEnumFORMATETC*)newobj;
    return S_OK;
}

// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-ienumformatetc-next
HRESULT PWEnumFORMATETC_Next(
    IEnumFORMATETC*       This,
    __RPC__in ULONG       NumItems,
    __RPC__out FORMATETC* pItems,
    __RPC__inout ULONG*   pNumItemsFetched)
{
    // cplug_log("PWEnumFORMATETC_Next => %p %lu %p %p", This, NumItems, pItems, pNumItemsFetched);
    PWEnumFORMATETC* obj = (PWEnumFORMATETC*)This;
    if (NumItems != 1 || obj->Index != 0)
        return S_FALSE;

    pItems->cfFormat = CF_HDROP;
    pItems->ptd      = NULL;
    pItems->dwAspect = DVASPECT_CONTENT;
    pItems->lindex   = -1;
    pItems->tymed    = TYMED_HGLOBAL;
    obj->Index++;

    // Docs say this may be null of NumItems (celt) is 1, which is all we accept
    if (pNumItemsFetched)
        *pNumItemsFetched = 1;

    return S_OK;
}

// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-ienumformatetc-reset
HRESULT PWEnumFORMATETC_Reset(IEnumFORMATETC* This)
{
    // cplug_log("PWEnumFORMATETC_Reset => %p", This);
    PWEnumFORMATETC* obj = (PWEnumFORMATETC*)This;
    obj->Index           = 0;
    return S_OK;
}

// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-ienumformatetc-skip
HRESULT PWEnumFORMATETC_Skip(IEnumFORMATETC* This, __RPC__in ULONG celt)
{
    // cplug_log("PWEnumFORMATETC_Skip => %p %lu", This, celt);
    // We only support 1 value. Skipping impossible
    return S_FALSE;
}

typedef struct PWDraggedFiles
{
    struct IDataObjectVtbl* lpVtbl;
    struct IDataObjectVtbl  Vtbl;
    volatile LONG           RefCount;

    HGLOBAL hMem;
} PWDraggedFiles;

HRESULT STDMETHODCALLTYPE PWDraggedFiles_QueryInterface(IDataObject* This, REFIID riid, _COM_Outptr_ void** ppvObject)
{
    // cplug_log("PWDraggedFiles_QueryInterface => %p %p %p", This, riid, ppvObject);
    if (0 == memcmp(riid, &IID_IDataObject, sizeof(*riid)) || 0 == memcmp(riid, &IID_IUnknown, sizeof(*riid)))
    {
        *ppvObject = This;
        This->lpVtbl->AddRef(This);
        return S_OK;
    }
    *ppvObject = NULL;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE PWDraggedFiles_AddRef(IDataObject* This)
{
    // cplug_log("PWDraggedFiles_AddRef => %p", This);
    PWDraggedFiles* obj = (PWDraggedFiles*)This;
    return _InlineInterlockedAdd(&obj->RefCount, 1);
}

ULONG STDMETHODCALLTYPE PWDraggedFiles_Release(IDataObject* This)
{
    // cplug_log("PWDraggedFiles_Release => %p", This);
    PWDraggedFiles* obj       = (PWDraggedFiles*)This;
    LONG            NextCount = _InlineInterlockedAdd(&obj->RefCount, -1);
    if (NextCount == 0)
    {
        if (obj->hMem)
            GlobalFree(obj->hMem);

        PW_FREE(obj);
    }
    return NextCount;
}

// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-idataobject-getdata
HRESULT STDMETHODCALLTYPE
PWDraggedFiles_GetData(IDataObject* This, _In_ FORMATETC* pformatetcIn, _Out_ STGMEDIUM* pmedium)
{
    // cplug_log("PWDraggedFiles_GetData => %p %p %p", This, pformatetcIn, pmedium);
    BOOL ok = pformatetcIn->cfFormat == CF_HDROP && (pformatetcIn->dwAspect & DVASPECT_CONTENT) &&
              (pformatetcIn->tymed & TYMED_HGLOBAL);
    if (!ok)
        return DV_E_FORMATETC;

    pmedium->tymed          = TYMED_HGLOBAL;
    pmedium->pUnkForRelease = 0;

    PWDraggedFiles* obj = (PWDraggedFiles*)This;

    SIZE_T Size = GlobalSize(obj->hMem);
    void*  Src  = GlobalLock(obj->hMem);
    void*  Dst  = NULL;
    if (Src)
    {
        Dst = GlobalAlloc(GMEM_FIXED, Size);
        if (Dst)
        {
            memcpy(Dst, Src, Size);
            pmedium->hGlobal = Dst;
        }
        GlobalUnlock(obj->hMem);
    }

    return Dst ? S_OK : ENOMEM;
}

// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-idataobject-getdatahere
HRESULT STDMETHODCALLTYPE PWDraggedFiles_GetDataHere(IDataObject* This, FORMATETC* pformatetc, STGMEDIUM* pmedium)
{
    // cplug_log("PWDraggedFiles_GetDataHere => %p %p %p", This, pformatetc, pmedium);
    return E_NOTIMPL;
}

// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-idataobject-querygetdata
HRESULT STDMETHODCALLTYPE PWDraggedFiles_QueryGetData(IDataObject* This, FORMATETC* pformatetc)
{
    // cplug_log("PWDraggedFiles_QueryGetData => %p %p", This, pformatetc);
    BOOL ok = pformatetc->cfFormat == CF_HDROP && (pformatetc->dwAspect & DVASPECT_CONTENT) &&
              (pformatetc->tymed & TYMED_HGLOBAL);
    return ok ? S_OK : DV_E_FORMATETC;
}

// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-idataobject-getcanonicalformatetc
HRESULT STDMETHODCALLTYPE
PWDraggedFiles_GetCanonicalFormatEtc(IDataObject* This, FORMATETC* pformatectIn, FORMATETC* pformatetcOut)
{
    // cplug_log("PWDraggedFiles_GetCanonicalFormatEtc => %p %p %p", This, pformatectIn, pformatetcOut);
    pformatetcOut->ptd = NULL;
    return E_NOTIMPL;
}

// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-idataobject-setdata
HRESULT STDMETHODCALLTYPE
PWDraggedFiles_SetData(IDataObject* This, FORMATETC* pformatetc, STGMEDIUM* pmedium, BOOL fRelease)
{
    // cplug_log("PWDraggedFiles_SetData => %p %p %p %d", This, pformatetc, pmedium, fRelease);
    return E_NOTIMPL;
}

// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-idataobject-enumformatetc
HRESULT STDMETHODCALLTYPE
PWDraggedFiles_EnumFormatEtc(IDataObject* This, DWORD dwDirection, IEnumFORMATETC** ppenumFormatEtc)
{
    // cplug_log("PWDraggedFiles_EnumFormatEtc => %p %lu %p", This, dwDirection, ppenumFormatEtc);
    if (dwDirection == DATADIR_GET)
    {
        // https://learn.microsoft.com/en-us/windows/win32/api/objidl/nn-objidl-ienumformatetc
        // Most apps like File Explorer, Abelton Live 12, Bitwig 5, Reaper, and likely many more all don't seem to care
        // if you if you don't implement this method. FL Studio is the only app I've found that requires it.
        PWEnumFORMATETC* fmt     = PW_MALLOC(sizeof(PWEnumFORMATETC));
        fmt->lpVtbl              = &fmt->Vtbl;
        fmt->Vtbl.QueryInterface = PWEnumFORMATETC_QueryInterface;
        fmt->Vtbl.AddRef         = PWEnumFORMATETC_AddRef;
        fmt->Vtbl.Release        = PWEnumFORMATETC_Release;
        fmt->Vtbl.Clone          = PWEnumFORMATETC_Clone;
        fmt->Vtbl.Next           = PWEnumFORMATETC_Next;
        fmt->Vtbl.Reset          = PWEnumFORMATETC_Reset;
        fmt->Vtbl.Skip           = PWEnumFORMATETC_Skip;
        fmt->RefCount            = 1;

        *ppenumFormatEtc = (IEnumFORMATETC*)&fmt->lpVtbl;
        return S_OK;
    }
    *ppenumFormatEtc = NULL;
    return E_NOTIMPL;
}

// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-idataobject-dadvise
HRESULT STDMETHODCALLTYPE PWDraggedFiles_DAdvise(
    IDataObject* This,
    FORMATETC*   pformatetc,
    DWORD        advf,
    IAdviseSink* pAdvSink,
    DWORD*       pdwConnection)
{
    // cplug_log("PWDraggedFiles_DAdvise => %p %p %lu %p %p", This, pformatetc, advf, pAdvSink, pdwConnection);
    return OLE_E_ADVISENOTSUPPORTED;
}

// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-idataobject-dunadvise
HRESULT STDMETHODCALLTYPE PWDraggedFiles_DUnadvise(IDataObject* This, DWORD dwConnection)
{
    // cplug_log("PWDraggedFiles_DUnadvise => %p %lu", This, dwConnection);
    return OLE_E_ADVISENOTSUPPORTED;
}

// https://learn.microsoft.com/en-us/windows/win32/api/objidl/nf-objidl-idataobject-enumdadvise
HRESULT STDMETHODCALLTYPE PWDraggedFiles_EnumDAdvise(IDataObject* This, IEnumSTATDATA** ppenumAdvise)
{
    // cplug_log("PWDraggedFiles_EnumDAdvise => %p %p", This, ppenumAdvise);
    return OLE_E_ADVISENOTSUPPORTED;
}

void pw_drag_files(void* _pw, const char* const* paths, uint32_t num_paths)
{
    // cplug_log("pw_drag_files => %p %p %u", _pw, paths, num_paths);
    // https://devblogs.microsoft.com/oldnewthing/20041206-00/?p=37133
    // https://learn.microsoft.com/en-us/windows/win32/api/ole2/nf-ole2-dodragdrop
    // https://learn.microsoft.com/en-us/windows/win32/com/dropeffect-constants
    // https://www.catch22.net/tuts/ole/
    // https://www.codeproject.com/Articles/840/How-to-Implement-Drag-and-Drop-Between-Your-Progra

    CplugWindow* pw = _pw;

    PW_ASSERT(paths);
    PW_ASSERT(num_paths);

    // This is a pretty hacky data structure
    // https://learn.microsoft.com/en-us/windows/win32/api/shlobj_core/ns-shlobj_core-dropfiles
    // Calc required WCHARs for double null terminated array of paths
    UINT NumChars = 2;
    for (uint32_t i = 0; i < num_paths; i++)
    {
        // MultiByteToWideChar returns a count including the null terminating byte
        int num = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, paths[i], -1, NULL, 0);
        PW_ASSERT(num);
        NumChars += num;
    }

    HGLOBAL hMem = GlobalAlloc(GHND | GMEM_SHARE, sizeof(DROPFILES) + NumChars * sizeof(WCHAR));
    PW_ASSERT(hMem);
    if (hMem)
    {
        DROPFILES* pDrop = GlobalLock(hMem);
        PW_ASSERT(pDrop);
        if (pDrop)
        {
            pDrop->pFiles = sizeof(DROPFILES);
            pDrop->fWide  = TRUE;

            WCHAR* Path = (WCHAR*)(pDrop + 1);
            for (uint32_t i = 0; i < num_paths; i++)
            {
                // We lie about the true capacity of Path. We've already calculated & reserved enough capacity
                int stride = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, paths[i], -1, Path, MAX_PATH);

                Path += stride;
            }

            GlobalUnlock(hMem);
        }
        else
        {
            GlobalFree(hMem);
            hMem = NULL;
        }
    }

    if (hMem)
    {
        PWDraggedFiles* obj = PW_MALLOC(sizeof(PWDraggedFiles));

        obj->lpVtbl                     = &obj->Vtbl;
        obj->Vtbl.QueryInterface        = PWDraggedFiles_QueryInterface;
        obj->Vtbl.AddRef                = PWDraggedFiles_AddRef;
        obj->Vtbl.Release               = PWDraggedFiles_Release;
        obj->Vtbl.GetData               = PWDraggedFiles_GetData;
        obj->Vtbl.GetDataHere           = PWDraggedFiles_GetDataHere;
        obj->Vtbl.QueryGetData          = PWDraggedFiles_QueryGetData;
        obj->Vtbl.GetCanonicalFormatEtc = PWDraggedFiles_GetCanonicalFormatEtc;
        obj->Vtbl.SetData               = PWDraggedFiles_SetData;
        obj->Vtbl.EnumFormatEtc         = PWDraggedFiles_EnumFormatEtc;
        obj->Vtbl.DAdvise               = PWDraggedFiles_DAdvise;
        obj->Vtbl.DUnadvise             = PWDraggedFiles_DUnadvise;
        obj->Vtbl.EnumDAdvise           = PWDraggedFiles_EnumDAdvise;
        obj->RefCount                   = 1;
        obj->hMem                       = hMem;

        DWORD OKEffects = DROPEFFECT_COPY; // TODO: support move
        // DWORD OKEffects = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        DWORD Effect = 0;
        ULONG hr     = DoDragDrop((IDataObject*)obj, (IDropSource*)&pw->DropSource, OKEffects, &Effect);

        PW_ASSERT((hr == DRAGDROP_S_DROP || hr == DRAGDROP_S_CANCEL));
        obj->lpVtbl->Release((IDataObject*)obj);
    }
}

void* cplug_createGUI(CplugHostContext* host_ctx, void* userPlugin)
{
    // cplug_log("cplug_createGUI => %p", userPlugin);
    CplugWindow* pw = (void*)PW_MALLOC(sizeof(CplugWindow));
    memset(pw, 0, sizeof(*pw));
    pw->plugin   = userPlugin;
    pw->host_ctx = host_ctx;

    pw->DropTarget.lpVtbl              = &pw->DropTarget.Vtbl;
    pw->DropTarget.Vtbl.QueryInterface = PWDropTarget_QueryInterface;
    pw->DropTarget.Vtbl.AddRef         = PWDropTarget_AddRef;
    pw->DropTarget.Vtbl.Release        = PWDropTarget_Release;
    pw->DropTarget.Vtbl.DragEnter      = PWDropTarget_DragEnter;
    pw->DropTarget.Vtbl.DragOver       = PWDropTarget_DragOver;
    pw->DropTarget.Vtbl.DragLeave      = PWDropTarget_DragLeave;
    pw->DropTarget.Vtbl.Drop           = PWDropTarget_Drop;
    pw->DropTarget.RefCount            = 1;

    pw->DropSource.lpVtbl                 = &pw->DropSource.Vtbl;
    pw->DropSource.Vtbl.QueryInterface    = PWDropSource_QueryInterface;
    pw->DropSource.Vtbl.AddRef            = PWDropSource_AddRef;
    pw->DropSource.Vtbl.Release           = PWDropSource_Release;
    pw->DropSource.Vtbl.QueryContinueDrag = PWDropSource_QueryContinueDrag;
    pw->DropSource.Vtbl.GiveFeedback      = PWDropSource_GiveFeedback;
    pw->DropSource.RefCount               = 1;

    // https://stackoverflow.com/questions/29944745/get-osversion-in-windows-using-c
    // https://stackoverflow.com/questions/71250924/how-to-get-osversioninfo-for-windows-11
    // https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/ns-wdm-_osversioninfoexw
    pw->OsVersionInfo.dwOSVersionInfoSize = sizeof(pw->OsVersionInfo);

    static HRESULT(__stdcall * RtlGetVersion)(OSVERSIONINFOEXW*);
    *(FARPROC*)&RtlGetVersion = GetProcAddress(GetModuleHandleW(L"ntdll"), "RtlGetVersion");
    if (RtlGetVersion != NULL)
        RtlGetVersion(&pw->OsVersionInfo);

    // https://stackoverflow.com/questions/1695288/getting-the-current-time-in-milliseconds-from-the-system-clock-in-windows#1695332
    UINT64   EpochTimeMs = 0;
    FILETIME filetime;
    GetSystemTimeAsFileTime(&filetime);
    EpochTimeMs = (UINT64)filetime.dwLowDateTime + ((UINT64)(filetime.dwHighDateTime) << 32LL);
    EpochTimeMs = EpochTimeMs / 10000;             // convert units 100 nanosecods > ms
    EpochTimeMs = EpochTimeMs - 11644473600000ULL; // convert date from Jan 1, 1601 to Jan 1 1970.

    swprintf_s(pw->ClassName, ARRAYSIZE(pw->ClassName), L"%ls-%llx", TEXT(CPLUG_PLUGIN_NAME), EpochTimeMs);

    WNDCLASSEXW wc   = {0};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_OWNDC;
    wc.lpfnWndProc   = PWWndProc;
    wc.hIcon         = LoadIconW(NULL, IDI_APPLICATION);
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hInstance     = GetModuleHandleW(NULL);
    wc.lpszClassName = pw->ClassName;

    ATOM ok = RegisterClassExW(&wc);
    PW_ASSERT(ok != 0);

    PWGetInfo Info = {.type = PW_INFO_INIT_SIZE, .init_size.plugin = userPlugin};
    pw_get_info(&Info);
    PW_ASSERT(Info.init_size.width > 0);
    PW_ASSERT(Info.init_size.height > 0);

    // WARNING: the WS_EX_ACCEPTFILES style conflicts with IDropTarget. Don't use it!
    pw->hwnd = CreateWindowExW(
        0,
        pw->ClassName,
        TEXT(CPLUG_PLUGIN_NAME),
        WS_CHILD | WS_CLIPSIBLINGS,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        Info.init_size.width,
        Info.init_size.height,
        GetDesktopWindow(),
        NULL,
        wc.hInstance,
        NULL);
    PW_ASSERT(pw->hwnd != NULL);

    SetWindowLongPtrW(pw->hwnd, GWLP_USERDATA, (LONG_PTR)pw);

    // When using Hooks, HWNDs could belong to anyone else in the same process, such as the hosts window.
    // This trick tags the HWND as one of our own.
    if (PW_UNIQUE_INT_ID == 0)
        PW_UNIQUE_INT_ID = EpochTimeMs;
    SetWindowLongPtrW(pw->hwnd, GWLP_ID, PW_UNIQUE_INT_ID);

    // NOTE: Ableton and FL Studio have options to allow users to disable DPI scaling, which causes the DAW to stop
    // calling cplug_setScaleFactor()
    // In Ableton this is "Auto scale on", which is on by default and DPI "unaware". Right click on plugin instances
    // to find this option
    // In FL Studio, load a plugin, go to the setting in the window wrapper and toggle "DPI aware"
    // Bug to be aware of: https://anukari.com/blog/devlog/lions-tigers-and-high-dpi-oh-my
    pw->content_scale_factor = 1.0f;

    // https://learn.microsoft.com/en-us/windows/win32/api/ole2/nf-ole2-oleinitialize
    // https://learn.microsoft.com/en-us/windows/win32/api/ole2/nf-ole2-registerdragdrop
    HRESULT hr = OleInitialize(NULL);
    PW_ASSERT(SUCCEEDED(hr));
    hr = RegisterDragDrop(pw->hwnd, (IDropTarget*)&pw->DropTarget);
    PW_ASSERT(SUCCEEDED(hr));

    PWDMInit(pw);

#ifdef PW_DX11
    pw->NextWidth  = Info.init_size.width;
    pw->NextHeight = Info.init_size.height;

    pw->LastMonitor = MonitorFromWindow(pw->hwnd, MONITOR_DEFAULTTONEAREST);
    if (pw->LastMonitor == NULL)
        pw->LastMonitor = MonitorFromWindow(pw->hwnd, MONITOR_DEFAULTTOPRIMARY);

    DWORD DisplayFrequency = pw_get_monitor_display_frequency(pw->LastMonitor);

    pw->IsWindows10OrGreater = pw->OsVersionInfo.dwMajorVersion >= 10;
    // https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/ns-dxgi1_2-dxgi_swap_chain_desc1
    // https://learn.microsoft.com/en-us/windows/win32/api/dxgi/ne-dxgi-dxgi_swap_chain_flag
    DXGI_SWAP_CHAIN_DESC1* pSwapDesc = &pw->SwapChainDesc1;
    pSwapDesc->Width                 = pw->NextWidth;
    pSwapDesc->Height                = pw->NextHeight;
    pSwapDesc->Format                = DXGI_FORMAT_B8G8R8A8_UNORM;
    // Defaults to stretch, but that looks bad when resizing.
    // https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/ne-dxgi1_2-dxgi_scaling
    // Flip discard is the recommended setting for optimal performance. IIRC it helps to remove any waiting for the
    // backbuffer to become available. This was introduced in Windows 10.
    // NOTE: users of Windows 10 & 11 may run DAWs in 'Compatability mode', which may run your app like you're using
    // Windows 8, 7, or Vista. Be cautious
    if (pw->IsWindows10OrGreater)
    {
        pSwapDesc->BufferCount = 2;
        pSwapDesc->SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        pSwapDesc->Scaling     = DXGI_SCALING_NONE;
    }
    else
    {
        pSwapDesc->BufferCount = 1;
        pSwapDesc->SwapEffect  = DXGI_SWAP_EFFECT_DISCARD;
        pSwapDesc->Scaling     = DXGI_SCALING_STRETCH;
    }
    pSwapDesc->SampleDesc.Count   = 1;
    pSwapDesc->SampleDesc.Quality = 0;
    pSwapDesc->BufferUsage        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    // pSwapDesc->Flags              = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT; // requires IDXGISwapChain2

    pw->ModeDesc.Width                   = pSwapDesc->Width;
    pw->ModeDesc.Height                  = pSwapDesc->Height;
    pw->ModeDesc.RefreshRate.Numerator   = DisplayFrequency;
    pw->ModeDesc.RefreshRate.Denominator = 1;
    pw->ModeDesc.Format                  = pSwapDesc->Format;

    // https://learn.microsoft.com/en-us/windows/win32/api/d3dcommon/ne-d3dcommon-d3d_driver_type
    static const D3D_DRIVER_TYPE DriverTypes[] = {
        D3D_DRIVER_TYPE_HARDWARE,
        D3D_DRIVER_TYPE_WARP,
        D3D_DRIVER_TYPE_SOFTWARE,
        // D3D_DRIVER_TYPE_REFERENCE,
    };
    D3D_DRIVER_TYPE DriverType;

    UINT Flags = D3D11_CREATE_DEVICE_SINGLETHREADED | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifndef NDEBUG
    Flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    for (int i = 0; i < ARRAYSIZE(DriverTypes); i++)
    {
        // Note: Feature level 11.1 offers more UAV slots, which you will probably want. Personally I've run into errors
        // compiling compute shaders when running at feature level 11.0
        // https://en.wikipedia.org/wiki/Feature_levels_in_Direct3D
        // If you require 11.1, these will be your minimum hardware requirements:
        // https://en.wikipedia.org/wiki/GeForce_GTX_900_series (2014)
        // https://en.wikipedia.org/wiki/Radeon_HD_8000_series (2013)
        // https://en.wikipedia.org/wiki/Intel_Graphics_Technology (Haswell CPU with integrated graphics, 2014)
        // https://en.wikipedia.org/wiki/AMD_APU (Jaguar APU, 2013)
        static const D3D_FEATURE_LEVEL levelAttempts[] = {
            D3D_FEATURE_LEVEL_12_1, // Direct3D 12.1 SM 6
            D3D_FEATURE_LEVEL_12_0, // Direct3D 12.0 SM 5.1
            D3D_FEATURE_LEVEL_11_1, // Direct3D 11.1 SM 5
            D3D_FEATURE_LEVEL_11_0, // Direct3D 11.0 SM 5
            D3D_FEATURE_LEVEL_10_1, // Direct3D 10.1 SM 4
            D3D_FEATURE_LEVEL_10_0, // Direct3D 10.0 SM 4
            D3D_FEATURE_LEVEL_9_3,  // Direct3D 9.3  SM 3
            D3D_FEATURE_LEVEL_9_2,  // Direct3D 9.2  SM 2
        };

        hr = D3D11CreateDevice(
            NULL,
            DriverTypes[i],
            NULL,
            Flags,
            levelAttempts,
            ARRAYSIZE(levelAttempts),
            D3D11_SDK_VERSION,
            &pw->pDevice,
            &pw->FeatureLevel,
            &pw->pDeviceContext);

        if (SUCCEEDED(hr))
        {
            pw->DriverType = DriverTypes[i];
            // cplug_log(
            //     "DX11 Driver type: %d, Feature level: %d.%d",
            //     pw->DriverType,
            //     ((pw->FeatureLevel >> 12) & 0xf),
            //     ((pw->FeatureLevel >> 8) & 0xf));
            break;
        }
    }
    PW_ASSERT(pw->pDevice);
    PW_ASSERT(pw->pDeviceContext);

    // Create factory
    {
        IDXGIAdapter* pAdapter     = NULL;
        IDXGIDevice1* pDXGIDevice1 = NULL;

        if (pw->pDevice)
        {
            hr = pw->pDevice->lpVtbl->QueryInterface(pw->pDevice, &IID_IDXGIDevice1, (void**)&pDXGIDevice1);
            PW_ASSERT(SUCCEEDED(hr));
            PW_ASSERT(pDXGIDevice1);
        }

        if (pDXGIDevice1)
        {
            // Prevent frame buffer queues
            hr = pDXGIDevice1->lpVtbl->SetMaximumFrameLatency(pDXGIDevice1, 1);
            PW_ASSERT(SUCCEEDED(hr));

            hr = pDXGIDevice1->lpVtbl->GetAdapter(pDXGIDevice1, &pAdapter);
            PW_ASSERT(SUCCEEDED(hr));
            PW_ASSERT(pAdapter);
        }

        if (pAdapter)
        {
            hr = pAdapter->lpVtbl->GetParent(pAdapter, &IID_IDXGIFactory2, (void**)&pw->pFactory2);
            PW_ASSERT(SUCCEEDED(hr));
            PW_ASSERT(pw->pFactory2);
        }
        PW_DX11_RELEASE(pAdapter)
        PW_DX11_RELEASE(pDXGIDevice1)
    }

    if (pw->pDevice && pw->pFactory2)
    {
        hr = pw->pFactory2->lpVtbl->CreateSwapChainForHwnd(
            pw->pFactory2,
            (IUnknown*)pw->pDevice,
            pw->hwnd,
            &pw->SwapChainDesc1,
            NULL,
            NULL,
            &pw->pSwapchain1);
        PW_ASSERT(SUCCEEDED(hr));
        PW_ASSERT(pw->pSwapchain1);
    }

    PW_ASSERT(pw->LastMonitor);
    PW_ASSERT(pw->pFactory2);
    PW_ASSERT(pw->pSwapchain1);
#endif

    pw->gui = pw_create_gui(pw->plugin, pw);
    PW_ASSERT(pw->gui);

    return pw;
}

void cplug_destroyGUI(void* userGUI)
{
    // cplug_log("cplug_destroyGUI => %p", userGUI);
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-iswindow
    CplugWindow* pw = userGUI;

    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-destroywindow
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-unregisterclassw
    BOOL ok = FALSE;
    if (pw->hwnd)
    {
        ok = DestroyWindow(pw->hwnd); // should call pw_uninit()
        PW_ASSERT(ok);
        PW_ASSERT(pw->hwnd == NULL);
    }
    ok = UnregisterClassW(pw->ClassName, NULL);
    PW_ASSERT(ok);

    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-destroycursor
    if (pw->hCursorClosedHand)
    {
        ok = DestroyCursor(pw->hCursorClosedHand);
        PW_ASSERT(ok);
    }
    if (pw->hCursorOpenHand)
    {
        ok = DestroyCursor(pw->hCursorOpenHand);
        PW_ASSERT(ok);
    }

    PW_FREE(pw);
}

void cplug_setParent(void* userGUI, void* newParent)
{
    // cplug_log("cplug_setParent => %p %p", userGUI, newParent);
    CplugWindow* pw = userGUI;

    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getparent
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setparent
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-settimer
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-killtimer
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-defwindowprocw
    HWND oldParent = NULL;
    if (pw->hwnd)
        oldParent = GetParent(pw->hwnd);
    if (oldParent)
    {
#ifdef PW_DX11
        // Blocking
        pw->VBlankThreadShouldExit = TRUE;
        if (pw->hVBlankThread)
        {
            WaitForSingleObject(pw->hVBlankThread, INFINITE);
            CloseHandle(pw->hVBlankThread);
        }
        pw->VBlankThreadShouldExit = FALSE;
        pw->hVBlankThread          = 0;
        pw->hVBlankThread          = NULL;
#else
        KillTimer(pw->hwnd, PW_TIMER_ID);
#endif
        SetParent(pw->hwnd, NULL);
    }

    if (newParent)
    {
        SetParent(pw->hwnd, (HWND)newParent);

#ifdef PW_DX11
        pw->WindowMoved = TRUE;
        pw->TickPending = 0;
        if (pw->hVBlankThread == NULL)
            pw->hVBlankThread = CreateThread(0, 0, pw_vblank_thread2, pw, 0, 0);
#else
        SetTimer(pw->hwnd, PW_TIMER_ID, 10, NULL);
#endif
        if (pw->hCallWndHook == NULL)
        {
            // https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-getcurrentprocessid
            // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getwindowthreadprocessid
            DWORD pid = GetCurrentProcessId();
            DWORD tid = GetWindowThreadProcessId(newParent, &pid);

            HMODULE module   = GetModuleHandleW(NULL);
            pw->hCallWndHook = SetWindowsHookExW(WH_CALLWNDPROC, PWCallWndProc, module, tid);
            PW_ASSERT(pw->hCallWndHook);
        }
    }
}

void cplug_setVisible(void* userGUI, bool visible)
{
    // cplug_log("cplug_setVisible => %p %llu", userGUI, visible);
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-showwindow
    CplugWindow* pw = userGUI;
    if (pw->hwnd)
        ShowWindow(pw->hwnd, visible ? SW_SHOW : SW_HIDE);
}

void cplug_setScaleFactor(void* userGUI, float scale)
{
    // cplug_log("cplug_setScaleFactor => %p %f", userGUI, scale);
    CplugWindow* pw          = userGUI;
    pw->content_scale_factor = scale;

    PWEvent e = {
        .type                 = PW_EVENT_CONTENT_SCALE_FACTOR_CHANGED,
        .gui                  = pw->gui,
        .content_scale_factor = scale,
    };
    PWSendEvent(&e);
}

void cplug_getSize(void* userGUI, uint32_t* width, uint32_t* height)
{
    // cplug_log("cplug_getSize => %p %p %p", userGUI, width, height);
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-getwindowrect
    CplugWindow* pw = userGUI;
    if (pw->hwnd)
    {
        RECT rect;
        GetWindowRect(pw->hwnd, &rect);
        *width  = rect.right - rect.left;
        *height = rect.bottom - rect.top;
    }
}

void cplug_checkSize(void* userGUI, uint32_t* width, uint32_t* height)
{
    // cplug_log("cplug_checkSize => %p %p %p", userGUI, width, height);
    CplugWindow* pw   = (CplugWindow*)userGUI;
    PWGetInfo    Info = {
           .type                     = PW_INFO_CONSTRAIN_SIZE,
           .constrain_size.gui       = pw->gui,
           .constrain_size.width     = *width,
           .constrain_size.height    = *height,
           .constrain_size.direction = pw->ResizeDirection,
    };
    if (Info.constrain_size.gui)
        pw_get_info(&Info);
    *width  = Info.constrain_size.width;
    *height = Info.constrain_size.height;
}

bool cplug_setSize(void* userGUI, uint32_t width, uint32_t height)
{
    // cplug_log("cplug_setSize => %p %u %u", userGUI, width, height);
    CplugWindow* pw = userGUI;
    PW_ASSERT(width > 0);
    PW_ASSERT(height > 0);
    if (!pw->hwnd)
        return false;

#ifdef PW_DX11
    pw->NextWidth  = width;
    pw->NextHeight = height;
#endif

    PWSendEvent(&(PWEvent){
        .type             = PW_EVENT_RESIZE_UPDATE,
        .gui              = pw->gui,
        .resize.width     = width,
        .resize.height    = height,
        .resize.direction = pw->ResizeDirection,
    });
    // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setwindowpos
    const UINT uFlags = SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOZORDER | SWP_NOMOVE;
    return SetWindowPos(pw->hwnd, HWND_TOP, 0, 0, width, height, uFlags);
}

DWORD PWChooseFileThread(_In_ LPVOID lpParameter)
{
    // cplug_log("PWChooseFileThread => %p %p %p", lpParameter);
    CplugWindow* pw = lpParameter;

    HRESULT               hr        = 0;
    FILEOPENDIALOGOPTIONS options   = 0;
    IFileDialog*          pfd       = NULL;
    IShellItem*           psiFolder = NULL;
    const IID* const      clsid     = pw->ChooseFile.IsSave ? &CLSID_FileSaveDialog : &CLSID_FileOpenDialog;
    const IID* const      iid       = pw->ChooseFile.IsSave ? &IID_IFileSaveDialog : &IID_IFileOpenDialog;

    // https://learn.microsoft.com/en-us/windows/win32/shell/common-file-dialog

    hr = CoInitializeEx(NULL, 0);
    PW_ASSERT(hr == S_OK);
    if (hr)
        goto error;

    hr = CoCreateInstance(clsid, NULL, CLSCTX_INPROC, iid, (void**)&pfd);
    PW_ASSERT(hr == S_OK);
    if (hr)
        goto error;

    if (pw->ChooseFile.pFolder)
    {
        // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-shcreateitemfromparsingname
        hr = SHCreateItemFromParsingName(pw->ChooseFile.pFolder, NULL, &IID_IShellItem, (void**)&psiFolder);
        PW_ASSERT(hr == S_OK);
        if (hr)
            goto error;

        // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifiledialog-setfolder
        pfd->lpVtbl->SetFolder(pfd, psiFolder);
    }

    // Set the options on the dialog.
    // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifiledialog-getoptions
    // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifiledialog-setoptions
    // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/ne-shobjidl_core-_fileopendialogoptions

    // Apprently there's no way to choose both files & folders using the newer IFileDialog API
    // https://stackoverflow.com/questions/8269696/how-to-use-ifiledialog-with-fos-pickfolder-while-still-displaying-file-names-in
    // Apprently you can use the older API SHBrowseForFolder, but that looks shabby and with worse UX
    // ie. the old API is not great for commercial products
    hr = pfd->lpVtbl->GetOptions(pfd, &options);
    PW_ASSERT(hr == S_OK);
    if (hr)
        goto error;

    if (pw->ChooseFile.Mutliselect)
        options |= FOS_ALLOWMULTISELECT;
    if (pw->ChooseFile.IsFolder)
        options |= FOS_PICKFOLDERS;
    hr = pfd->lpVtbl->SetOptions(pfd, options);
    PW_ASSERT(hr == S_OK);
    if (hr)
        goto error;

    if (pw->ChooseFile.NumTypes)
    {
        // Set default extension. We will use the first extension in the array.
        // Converts string from a format like this L"*.jpg;*.jpeg" to this L"jpg"
        WCHAR   ext[64] = {0};
        LPCWSTR wc      = pw->ChooseFile.pFileTypes->pszSpec;
        LPCWSTR wc_end;
        while (*wc == '*' || *wc == '.')
            wc++;
        wc_end = wc;
        while (*wc_end != 0 && *wc_end != ';')
            wc_end++;
        _snwprintf(ext, ARRAYSIZE(ext), L"%.*ls", (wc_end - wc), wc);

        // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifiledialog-setfiletypes
        hr = pfd->lpVtbl->SetFileTypes(pfd, pw->ChooseFile.NumTypes, pw->ChooseFile.pFileTypes);
        PW_ASSERT(hr == S_OK);
        if (hr)
            goto error;

        // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifiledialog-setfiletypeindex
        hr = pfd->lpVtbl->SetFileTypeIndex(pfd, 1);
        PW_ASSERT(hr == S_OK);
        if (hr)
            goto error;

        // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifiledialog-setdefaultextension
        hr = pfd->lpVtbl->SetDefaultExtension(pfd, ext);
        PW_ASSERT(hr == S_OK);
        if (hr)
            goto error;
    }

    if (pw->ChooseFile.pName)
    {
        pfd->lpVtbl->SetFileName(pfd, pw->ChooseFile.pName);
        PW_ASSERT(hr == S_OK);
        if (hr)
            goto error;
    }

    // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-imodalwindow-show
    hr = pfd->lpVtbl->Show(pfd, NULL);
    if (hr) // hr = non zero if user cancelled
        goto error;

    if (pw->ChooseFile.Mutliselect)
    {
        // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifileopendialog-getresults
        // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nn-shobjidl_core-ishellitemarray
        IFileOpenDialog* pod      = (IFileOpenDialog*)pfd;
        IShellItemArray* penum    = NULL;
        DWORD            NumItems = 0;
        DWORD            i        = 0;

        hr = pod->lpVtbl->GetResults(pod, &penum);
        PW_ASSERT(hr == S_OK);
        if (penum)
            penum->lpVtbl->GetCount(penum, &NumItems);

        if (NumItems)
        {
            SIZE_T AllocSize          = sizeof(char*) * NumItems;
            pw->ChooseFile.pFilePaths = PW_MALLOC(AllocSize);
            ZeroMemory(pw->ChooseFile.pFilePaths, AllocSize);
        }

        for (; i < NumItems; i++)
        {
            IShellItem* psi = NULL;

            hr = penum->lpVtbl->GetItemAt(penum, i, &psi);
            PW_ASSERT(hr == S_OK);
            if (psi)
            {
                PWSTR pszFilePath = NULL;

                hr = psi->lpVtbl->GetDisplayName(psi, SIGDN_FILESYSPATH, &pszFilePath);
                PW_ASSERT(hr == S_OK);
                if (pszFilePath)
                {
                    pw->ChooseFile.pFilePaths[i] = PWMakeUTF8String(pszFilePath);
                    pw->ChooseFile.NumPaths++;
                }

                psi->lpVtbl->Release(psi);
            }
        }

        if (penum)
            penum->lpVtbl->Release(penum);
    }
    else
    {
        IShellItem* psiResult   = NULL;
        PWSTR       pszFilePath = NULL;

        // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifiledialog-getresult
        hr = pfd->lpVtbl->GetResult(pfd, &psiResult);
        PW_ASSERT(hr == S_OK);

        // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-ishellitem-getdisplayname
        if (psiResult)
            hr = psiResult->lpVtbl->GetDisplayName(psiResult, SIGDN_FILESYSPATH, &pszFilePath);
        PW_ASSERT(hr == S_OK);

        if (pszFilePath)
        {
            pw->ChooseFile.NumPaths      = 1;
            pw->ChooseFile.pFilePaths    = PW_MALLOC(sizeof(char*));
            pw->ChooseFile.pFilePaths[0] = PWMakeUTF8String(pszFilePath);
            CoTaskMemFree(pszFilePath);
        }
        if (psiResult)
            psiResult->lpVtbl->Release(psiResult);
    }

error:
    if (psiFolder)
        psiFolder->lpVtbl->Release(psiFolder);
    if (pfd)
        pfd->lpVtbl->Release(pfd);

    CoUninitialize();

    // Handle callback on main thread
    PostMessageW(pw->hwnd, WM_CHOOSE_FILE_CALLBACK, 0, 0);

    return hr;
}

bool pw_choose_file(const PWChooseFileArgs* args)
{
    // cplug_log("pw_choose_file => %p", args);
    CplugWindow* pw  = args->pw;
    int          num = 0;
    PW_ASSERT(pw->ChooseFile.hThread == NULL); // Is thread running?

    // Test valid combinations of arguments
    PW_ASSERT(args->pw);
    PW_ASSERT(args->callback);
    PW_ASSERT((args->is_folder ? (args->is_save == false) : true));
    PW_ASSERT((args->is_folder ? (args->num_extensions == 0) : true));
    PW_ASSERT(args->multiselect ? (args->is_save == false) : true);
    PW_ASSERT((args->num_extensions ? (args->extension_names != NULL) : true));
    PW_ASSERT((args->num_extensions ? (args->extension_types != NULL) : true));

    ZeroMemory(&pw->ChooseFile, sizeof(pw->ChooseFile));

    pw->ChooseFile.callback_data = args->callback_data;
    pw->ChooseFile.callback      = args->callback;

    pw->ChooseFile.IsSave      = args->is_save;
    pw->ChooseFile.IsFolder    = args->is_folder;
    pw->ChooseFile.Mutliselect = args->multiselect;

    // The goal in this function is to serialise the users data passed in "args" into a format that will be used by a
    // IFileDialog on another thread.
    // https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nn-shobjidl_core-ifiledialog
    // The purpose of opening the file dialog on another thread is to avoid blocking on the main thread.

    if (args->num_extensions)
    {
        BOOL HasMultipleExtensions = args->num_extensions > 1;

        pw->ChooseFile.NumTypes = args->num_extensions;
        if (HasMultipleExtensions)
            pw->ChooseFile.NumTypes++;

        size_t size               = sizeof(*pw->ChooseFile.pFileTypes) * pw->ChooseFile.NumTypes;
        pw->ChooseFile.pFileTypes = (COMDLG_FILTERSPEC*)PW_MALLOC(size);
        ZeroMemory(pw->ChooseFile.pFileTypes, size);

        int TotalExtensionStringLength = 0;
        for (int i = 0; i < args->num_extensions; i++)
        {
            const char* ext8  = args->extension_types[i];
            const char* name8 = args->extension_names[i];

            COMDLG_FILTERSPEC* pFilterSpec = &pw->ChooseFile.pFileTypes[i];
            if (HasMultipleExtensions)
                pFilterSpec++; // idx+1

            // Support both ".extension" & "extension"
            while (*ext8 == '.')
                ext8++;

            // https://learn.microsoft.com/en-us/windows/win32/api/stringapiset/nf-stringapiset-multibytetowidechar
            num = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name8, -1, NULL, 0);
            PW_ASSERT(num != 0);
            if (num == 0)
                goto error;

            LPWSTR name16        = PW_MALLOC((sizeof(WCHAR) * (num + 1)));
            pFilterSpec->pszName = name16;
            num                  = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name8, -1, name16, num);
            name16[num]          = 0;

            num = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, ext8, -1, NULL, 0);
            PW_ASSERT(num != 0);
            if (num == 0)
                goto error;

            LPWSTR ext16         = PW_MALLOC((sizeof(WCHAR) * (num + 3)));
            pFilterSpec->pszSpec = ext16;
            ext16[0]             = L'*';
            ext16[1]             = L'.';
            num                  = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, ext8, -1, ext16 + 2, num);
            ext16[num + 2]       = 0;

            TotalExtensionStringLength += num + 2;
        }

        if (HasMultipleExtensions)
        {
            COMDLG_FILTERSPEC* pFilterSpec = &pw->ChooseFile.pFileTypes[0];

            // Build a string like this "Supported files (*.jpg;*.jpeg;*.bmp;*.png)"
            // including all the extensions in the array

            SIZE_T NumBytesName = sizeof(L"Supported files") + 2;
            LPWSTR Name         = PW_MALLOC(NumBytesName);
            memcpy(Name, L"Supported files", NumBytesName - 2);
            Name[(NumBytesName / 2) - 1] = '\0';

            int StringCapacity  = TotalExtensionStringLength;
            StringCapacity     += args->num_extensions; // for the ";" seperators
            StringCapacity     += 64;                   // for good luck
            SIZE_T NumBytesExt  = (sizeof(WCHAR) * (StringCapacity + 1));
            LPWSTR It           = PW_MALLOC(NumBytesExt);
            memset(It, 0, NumBytesExt);

            pFilterSpec->pszName = Name;
            pFilterSpec->pszSpec = It;

            for (int i = 1; i < pw->ChooseFile.NumTypes; i++)
            {
                COMDLG_FILTERSPEC* pNextFilter = &pw->ChooseFile.pFileTypes[i];
                LPCWSTR            NextExt     = pNextFilter->pszSpec;

                while (*NextExt != 0)
                {
                    *It = *NextExt;
                    It++;
                    NextExt++;
                }
                *It = L';';
                It++;
            }
            It--;
            *It = L'\0';
        }
    }

    if (args->folder)
    {
        num = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, args->folder, -1, NULL, 0);
        PW_ASSERT(num >= 3); // Prevents unix directories starting with "/". Windows directories look like this "C:\"
        if (num < 3)
            goto error;

        pw->ChooseFile.pFolder = PW_MALLOC(((num + 1) * sizeof(WCHAR)));
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, args->folder, -1, pw->ChooseFile.pFolder, num);
        pw->ChooseFile.pFolder[num] = 0;

        // Oh dear, you should probably make sure this folder exists!
        PW_ASSERT(PathFileExistsW(pw->ChooseFile.pFolder));
    }

    if (args->filename)
    {
        num = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, args->filename, -1, NULL, 0);
        PW_ASSERT(num != 0);
        if (num == 0)
            goto error;

        pw->ChooseFile.pName = PW_MALLOC(((num + 1) * sizeof(WCHAR)));
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, args->filename, -1, pw->ChooseFile.pName, num);
        pw->ChooseFile.pName[num] = 0;
    }

    if (args->title)
    {
        num = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, args->title, -1, NULL, 0);
        PW_ASSERT(num != 0);
        if (num == 0)
            goto error;

        pw->ChooseFile.pTitle = PW_MALLOC(((num + 1) * sizeof(WCHAR)));
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, args->title, -1, pw->ChooseFile.pTitle, num);
        pw->ChooseFile.pTitle[num] = 0;
    }

    pw->ChooseFile.hThread = CreateThread(0, 0, PWChooseFileThread, pw, 0, NULL);
    return true;

error:
    PWFreeChooseFile(pw);
    return false;
}
