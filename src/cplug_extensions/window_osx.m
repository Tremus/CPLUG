/* Released into the public domain by Tré Dudman - 2025
 * For licensing and more info see https://github.com/Tremus/CPLUG */

#import <Cocoa/Cocoa.h>
#include <cplug.h>
#include <cplug_extensions/window.h>

#if !defined(PW_PREFIX)
#warning "You must set a unique PW_PREFIX macro for your plugin and compile to avoid Objective-C class name collisions"

// "Just let me build a plugin"
#define PW_PREFIX PW
#endif // !PW_PREFIX

#if defined(CPLUG_BUILD_AUV2)
#define PW_SUFFIX AUV2
#elif defined(CPLUG_BUILD_CLAP)
#define PW_SUFFIX CLAP
#elif defined(CPLUG_BUILD_VST3)
#define PW_SUFFIX VST3
#elif defined(CPLUG_BUILD_AAX)
#define PW_SUFFIX AAX
#elif defined(CPLUG_BUILD_STANDALONE)
#define PW_SUFFIX STANDALONE
#else
#warning                                                                                                               \
    "You must compile this source file sperately and define either CPLUG_BUILD_AUV2/CPLUG_BUILD_CLAP/CPLUG_BUILD_VST3/CPLUG_BUILD_STANDALONE within each plugin type to avoid Objective-C class name collisions"

// "Just let me build a plugin"
#define PW_SUFFIX FALLBACK
#endif // !CPLUG_BUILD_XXXX

#define _PW_JOIN3(a, b, c)  a##b##c
#define PW_JOIN3(a, b, c)   _PW_JOIN3(a, b, c)
#define PW_MAKE_CLASS(base) PW_JOIN3(PW_PREFIX, base, PW_SUFFIX)

#define PW_CLASS PW_MAKE_CLASS(Window)

// Debug switches (0/1) for testing the Metal vsync thread & tick block. All are off by default
// Once a second, log ticks, frames presented, ticks skipped for a wrong-sized drawable, vsyncs with an empty slot and
// the longest tick block. Uses cplug_log, which compiles away with NDEBUG
#ifndef PW_DEBUG_LOG_FRAME_TIMES
#define PW_DEBUG_LOG_FRAME_TIMES 0
#endif
// Every 2 s, keep the GPU busy for about 50 ms so every drawable ends up in use and frames drop
#ifndef PW_DEBUG_GPU_STALL
#define PW_DEBUG_GPU_STALL 0
#endif
// Sleep 5 ms in the display link callback to widen the teardown race
#ifndef PW_DEBUG_SLOW_VSYNC_CALLBACK
#define PW_DEBUG_SLOW_VSYNC_CALLBACK 0
#endif

#ifdef PW_METAL
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <CoreVideo/CVDisplayLink.h>
#include <pthread.h>
#include <stdatomic.h>
#if PW_DEBUG_SLOW_VSYNC_CALLBACK
#include <unistd.h>
#endif
#endif // PW_METAL

@interface PW_CLASS : NSView <NSWindowDelegate, NSDraggingDestination, NSDraggingSource>
{
@public
    void* gui;
    void* plugin;

    CplugHostContext* hostCtx;

    // The state below used for hacky resize corner detection.
    // Setting a NSWindowDelegate would be ideal, but not always possible, because many hosts set their own, and
    // replacing theirs with ours can create problems.
    NSRect   resizeStartFrame;
    uint32_t pwResizeFlags; // Not to be confused with NSWindow.resizeFlags!
    bool     checkResizeFlag;

    // A quirk of macOS vs Windows mouse exit events:

    // On macOS, if you're dragging something within your window and your mouse leaves the window, your NSView is sent
    // [mouseExited], and will continue to be sent [mouseDragged] which we translate to MOUSE_MOVE. If while dragging,
    // you reenter the window, you will not be sent a [mouseEntered] event, nor will you be sent a second [mouseExited]
    // event if your mouse leaves for a second time during the same drag. If during a drag your mouse exits and reenters
    // the window then drops inside the window, you will be sent [mouseUp] then [mouseEntered].
    // The docs within NSTrackingArea.h roughly explain this.

    // On Windows, if you're dragging something within your window and your mouse leaves the window, you will not
    // receive WM_MOUSELEAVE until your drag stops. When your drag is released outside of the window, first you receive
    // WM_LBUTTONUP, then WM_MOUSELEAVE. If your drag leaves the window and reenters before dropping, you will only
    // receive WM_LBUTTONUP and WM_MOUSEMOVE events, without any LEAVE event (ENTER doesn't exist on Windows).

    // Consistent event propagation is important in cross platform development, which means one of these two platforms
    // must become the leaky abstraction...
    // I consider the behaviour of Windows to be make more sense. MOUSE_EXIT should be sent when the mouse is outside
    // of the window and not currently interacting with anything. When interactions have stopped (ie. there is no mouse
    // button held down), EXIT should be sent only if the mouse is outside the window.
    // These booleans below are unfortunately necessary for the speghetti code to make this library work like Windows.
    // I have been unsuccesful in using NSTrackingAreaOptions to recreate Windows behaviour...
    bool isDragging;
    bool isMouseOver;

    // Logic Pro and Ableton steal [NSView keyDown] events when you use the command key.
    // We use a hack to steal them back using [NSEvent addLocalMonitorForEventsMatchingMask]
    // Currently Reaper still manages to steal these events, as well as the Space key.
    // TODO: Outsmart the Cockos team
    id keyEventMonitor;

    UInt32          numDraggedFiles;
    char**          draggedFiles;
    NSTrackingArea* trackingArea;
#ifdef PW_METAL
    id<MTLDevice> device;
    CAMetalLayer* metalLayer; // Same as self.layer, which only the main thread may read

    // A CVDisplayLink wakes the vsync thread each vsync. The vsync thread acquires a drawable, leaves it in 'slot'
    // and posts a tick to the main thread. The main thread only ticks with a drawable in hand
    CVDisplayLinkRef     displayLink;
    pthread_t            vsyncThread;
    dispatch_semaphore_t vsync;            // Posted by the display link callback
    _Atomic(void*)       slot;             // Retained id<CAMetalDrawable> or NULL. Vsync thread fills, main thread empties
    _Atomic uint64_t     wantedSize;       // Drawable size in pixels, width << 32 | height. Main thread writes
    uint64_t             appliedSize;      // Last size passed to setDrawableSize:. Vsync thread only
    _Atomic int          tickPending;      // A tick block is queued on the main run loop
    _Atomic int          quit;             // Vsync thread exits when set
    _Atomic int          running;          // 0 while hidden, occluded or miniaturised
    _Atomic uint64_t     outputHostTime;   // From the display link, for the 60Hz grid
    uint64_t             nextTickHostTime; // Vsync thread only

    // [Main Thread] Valid during one pw_tick
    id<CAMetalDrawable> tickDrawable;
    BOOL                tickAcquired;

#if PW_DEBUG_LOG_FRAME_TIMES
    _Atomic uint32_t debugEmptySlotVsyncs;    // Vsync thread adds, main thread reads & resets
    uint32_t         debugTicks;              // [Main Thread] the rest
    uint32_t         debugFramesPresented;
    uint32_t         debugWrongSizeSkips;
    uint64_t         debugLongestTickBlock;   // Host time units
    uint64_t         debugLastLogHostTime;
#endif
#else
    CFRunLoopTimerRef timerRef;
#endif
}
@end

#ifdef PW_METAL
// [Display link thread]
// Never wait on anything in here, least of all the main thread. CVDisplayLinkStop on the main thread waits for a
// running callback to return, so if this waits on the main thread, both hang
static CVReturn pw_display_link_cb(
    CVDisplayLinkRef   link,
    const CVTimeStamp* now,
    const CVTimeStamp* outputTime,
    CVOptionFlags      flagsIn,
    CVOptionFlags*     flagsOut,
    void*              ctx)
{
    PW_CLASS* pw = (PW_CLASS*)ctx;
#if PW_DEBUG_SLOW_VSYNC_CALLBACK
    usleep(5000);
#endif
    atomic_store(&pw->outputHostTime, outputTime->hostTime);
    dispatch_semaphore_signal(pw->vsync);
    return kCVReturnSuccess;
}

#if PW_DEBUG_LOG_FRAME_TIMES
// [Main Thread]
// Call on every exit from the tick block after gui is checked
static void pw_debug_end_tick_block(PW_CLASS* pw, uint64_t blockStart)
{
    uint64_t now     = CVGetCurrentHostTime();
    uint64_t elapsed = now - blockStart;
    if (elapsed > pw->debugLongestTickBlock)
        pw->debugLongestTickBlock = elapsed;

    double hostFreq = CVGetHostClockFrequency();
    if (pw->debugLastLogHostTime == 0)
        pw->debugLastLogHostTime = now;
    if ((double)(now - pw->debugLastLogHostTime) >= hostFreq)
    {
        uint32_t emptySlotVsyncs = atomic_exchange(&pw->debugEmptySlotVsyncs, 0);
        double   longestMs       = (double)pw->debugLongestTickBlock * 1000.0 / hostFreq;
        cplug_log(
            "[pw] ticks %u, presented %u, wrong size %u, empty slot vsyncs %u, longest tick block %.3f ms",
            pw->debugTicks,
            pw->debugFramesPresented,
            pw->debugWrongSizeSkips,
            emptySlotVsyncs,
            longestMs);
        (void)emptySlotVsyncs;
        (void)longestMs;

        pw->debugTicks            = 0;
        pw->debugFramesPresented  = 0;
        pw->debugWrongSizeSkips   = 0;
        pw->debugLongestTickBlock = 0;
        pw->debugLastLogHostTime  = now;
    }
}
#endif // PW_DEBUG_LOG_FRAME_TIMES

// [Vsync thread]
// Once this thread starts, only it calls setDrawableSize: & nextDrawable. nextDrawable may wait up to 1 s when the
// window server holds every drawable, which is fine here and never fine on the main thread
static void* pw_vsync_thread(void* arg)
{
    PW_CLASS*     pw    = (PW_CLASS*)arg;
    CAMetalLayer* layer = pw->metalLayer;

    // Ticks follow a fixed 60Hz grid of display times, so 120Hz ProMotion displays still get 60fps
    double   hostFreq = CVGetHostClockFrequency();
    uint64_t period   = (uint64_t)(hostFreq / 60.0);
    // Display times jitter a little. Without some slack, a 60Hz vsync landing just before the grid skips a frame
    uint64_t slack = period / 4;

#if PW_DEBUG_GPU_STALL
    // A compute pass wide enough to fill the GPU, on its own queue so it doesn't wait on the frames
    id<MTLCommandQueue>          stallQueue    = nil;
    id<MTLComputePipelineState>  stallPipeline = nil;
    id<MTLBuffer>                stallOut      = nil;
    id<MTLCommandBuffer>         stallPrev     = nil; // Retained until it completes
    uint32_t                     stallIters    = 1 << 16;
    uint64_t                     stallNextTime = 0;
    @autoreleasepool
    {
        id<MTLDevice> device = pw->device;
        const char*   source = "#include <metal_stdlib>\n"
                               "using namespace metal;\n"
                               "kernel void pw_stall(device uint* out [[buffer(0)]],\n"
                               "                     constant uint& iters [[buffer(1)]],\n"
                               "                     uint id [[thread_position_in_grid]])\n"
                               "{\n"
                               "    uint x = id;\n"
                               "    for (uint i = 0; i < iters; i++)\n"
                               "        x = x * 1664525u + 1013904223u;\n"
                               "    if (x == 0xdeadbeefu)\n"
                               "        out[0] = x;\n"
                               "}\n";
        NSString*      sourceStr = [NSString stringWithUTF8String:source];
        NSError*       error     = nil;
        id<MTLLibrary> library   = [device newLibraryWithSource:sourceStr options:nil error:&error];
        if (library != nil)
        {
            id<MTLFunction> function = [library newFunctionWithName:@"pw_stall"];
            if (function != nil)
            {
                stallPipeline = [device newComputePipelineStateWithFunction:function error:&error];
                [function release];
            }
            [library release];
        }
        if (stallPipeline != nil)
        {
            stallQueue = [device newCommandQueue];
            stallOut   = [device newBufferWithLength:sizeof(uint32_t) options:MTLResourceStorageModePrivate];
        }
        else
        {
            NSString*   description = [error localizedDescription];
            const char* reason      = description != nil ? [description UTF8String] : "unknown";
            cplug_log("[pw] GPU stall shader failed: %s", reason);
            (void)reason;
        }
    }
#endif // PW_DEBUG_GPU_STALL

    while (1)
    {
        dispatch_semaphore_wait(pw->vsync, DISPATCH_TIME_FOREVER);

        int shouldQuit = atomic_load(&pw->quit);
        if (shouldQuit)
            break;
        int isRunning = atomic_load(&pw->running);
        if (! isRunning)
            continue;

        @autoreleasepool
        {
            void* slot = atomic_load(&pw->slot);
            if (slot == NULL)
            {
                uint64_t wanted = atomic_load(&pw->wantedSize);
                if (wanted != pw->appliedSize)
                {
                    CGSize size = {(double)(wanted >> 32), (double)(wanted & 0xffffffff)};
                    [layer setDrawableSize:size];
                    pw->appliedSize = wanted;
                }

                // nil after a timeout, in which case we try again next vsync
                id<CAMetalDrawable> drawable = [layer nextDrawable];
                if (drawable != nil)
                {
                    [drawable retain];
                    slot = (void*)drawable;
                    atomic_store(&pw->slot, slot);
                }
            }
#if PW_DEBUG_LOG_FRAME_TIMES
            if (slot == NULL)
                atomic_fetch_add(&pw->debugEmptySlotVsyncs, 1);
#endif

#if PW_DEBUG_GPU_STALL
            if (stallPrev != nil)
            {
                MTLCommandBufferStatus status = [stallPrev status];
                if (status >= MTLCommandBufferStatusCompleted)
                {
                    // Aim the next stall at 50 ms of GPU time
                    if (@available(macOS 10.15, *))
                    {
                        CFTimeInterval gpuStart = [stallPrev GPUStartTime];
                        CFTimeInterval gpuEnd   = [stallPrev GPUEndTime];
                        double         ms       = (gpuEnd - gpuStart) * 1000.0;
                        if (ms > 0)
                        {
                            double iters = (double)stallIters * 50.0 / ms;
                            iters        = iters < 1024.0 ? 1024.0 : iters;
                            iters        = iters > (double)(1u << 30) ? (double)(1u << 30) : iters;
                            stallIters   = (uint32_t)iters;
                        }
                    }
                    [stallPrev release];
                    stallPrev = nil;
                }
            }
            uint64_t stallNow = atomic_load(&pw->outputHostTime);
            if (stallPipeline != nil && stallPrev == nil && stallNow >= stallNextTime)
            {
                stallNextTime = stallNow + (uint64_t)(hostFreq * 2.0);

                id<MTLCommandBuffer>         cmdBuf  = [stallQueue commandBuffer];
                id<MTLComputeCommandEncoder> encoder = [cmdBuf computeCommandEncoder];
                [encoder setComputePipelineState:stallPipeline];
                [encoder setBuffer:stallOut offset:0 atIndex:0];
                [encoder setBytes:&stallIters length:sizeof(stallIters) atIndex:1];
                // 64 threads per group fits every pipeline's maxTotalThreadsPerThreadgroup
                [encoder dispatchThreadgroups:MTLSizeMake(4096, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [encoder endEncoding];
                [cmdBuf commit];
                stallPrev = [cmdBuf retain];
            }
#endif // PW_DEBUG_GPU_STALL

            int      pending    = atomic_load(&pw->tickPending);
            uint64_t outputTime = atomic_load(&pw->outputHostTime);
            if (slot != NULL && pending == 0 && outputTime + slack >= pw->nextTickHostTime)
            {
                pw->nextTickHostTime += period;
                // Fell more than a period behind, or this is the first tick
                if (pw->nextTickHostTime <= outputTime)
                    pw->nextTickHostTime = outputTime + period;

                atomic_store(&pw->tickPending, 1);

                // Copying the block retains the view, so a block still queued at teardown keeps it alive until it runs.
                // kCFRunLoopCommonModes keeps ticks coming during menu tracking, live resize & other modal loops
                CFRunLoopRef mainLoop = CFRunLoopGetMain();
                CFRunLoopPerformBlock(mainLoop, kCFRunLoopCommonModes, ^{
                  atomic_store(&pw->tickPending, 0);
                  if (pw->gui == NULL)
                      return;
#if PW_DEBUG_LOG_FRAME_TIMES
                  uint64_t debugBlockStart = CVGetCurrentHostTime();
#endif

                  // We only post when the slot is full, but a pw_tick slower than one grid step lets us post again
                  // before the previous block empties it
                  id<CAMetalDrawable> drawable = (id<CAMetalDrawable>)atomic_load(&pw->slot);
                  if (drawable == nil)
                  {
#if PW_DEBUG_LOG_FRAME_TIMES
                      pw_debug_end_tick_block(pw, debugBlockStart);
#endif
                      return;
                  }

                  // The window was resized after this was acquired. Releasing it unpresented gives it back to the
                  // layer, and the vsync thread acquires one at the new size next vsync
                  id<MTLTexture> texture   = drawable.texture;
                  uint64_t       drawnSize = ((uint64_t)texture.width << 32) | (uint64_t)texture.height;
                  uint64_t       wanted    = atomic_load(&pw->wantedSize);
                  if (drawnSize != wanted)
                  {
                      void* expected = (void*)drawable;
                      bool  emptied  = atomic_compare_exchange_strong(&pw->slot, &expected, NULL);
                      if (emptied)
                          [drawable release];
#if PW_DEBUG_LOG_FRAME_TIMES
                      pw->debugWrongSizeSkips++;
                      pw_debug_end_tick_block(pw, debugBlockStart);
#endif
                      return;
                  }

                  pw->tickDrawable = drawable;
                  pw->tickAcquired = NO;
                  pw_tick(pw->gui);
                  pw->tickDrawable = nil;
#if PW_DEBUG_LOG_FRAME_TIMES
                  pw->debugTicks++;
                  if (pw->tickAcquired)
                      pw->debugFramesPresented++;
#endif

                  // The command buffer retained the drawable in presentDrawable:, so it lives until presented.
                  // A tick that didn't acquire leaves it in the slot for the next tick
                  if (pw->tickAcquired)
                  {
                      void* expected = (void*)drawable;
                      bool  emptied  = atomic_compare_exchange_strong(&pw->slot, &expected, NULL);
                      if (emptied)
                          [drawable release];
                  }
#if PW_DEBUG_LOG_FRAME_TIMES
                  pw_debug_end_tick_block(pw, debugBlockStart);
#endif
                });
                CFRunLoopWakeUp(mainLoop);
            }
        }
    }

#if PW_DEBUG_GPU_STALL
    // Releasing a committed command buffer is fine, the queue keeps it until it completes
    if (stallPrev != nil)
        [stallPrev release];
    if (stallOut != nil)
        [stallOut release];
    if (stallPipeline != nil)
        [stallPipeline release];
    if (stallQueue != nil)
        [stallQueue release];
#endif

    // The main thread is waiting to join us, so nothing else touches the slot now
    void* slot = atomic_exchange(&pw->slot, NULL);
    if (slot != NULL)
        [(id)slot release];
    return NULL;
}

// [Main Thread]
// Only the vsync thread may call setDrawableSize:, so we leave the size for it to pick up
static void pw_set_wanted_size(PW_CLASS* pw, double width, double height)
{
    CAMetalLayer* layer        = pw->metalLayer;
    double        screen_scale = (double)pw_get_backing_scale_factor(pw);
    double        layer_scale  = [layer contentsScale];

    // NOTE: Old intel macs and/or older versions of macOS do not always keep the layers contentScale factor in
    // sync with the screens backingScale factor, so we have to...
    // This appears to have been fixed in newer versions of macOS, or since the M1 series
    if (layer_scale != screen_scale)
    {
        [layer setContentsScale:screen_scale];
    }

    uint64_t w = (uint64_t)(width * screen_scale);
    uint64_t h = (uint64_t)(height * screen_scale);
    atomic_store(&pw->wantedSize, (w << 32) | h);
}

// [Main Thread]
// The one place that pauses or resumes the display link & vsync thread. While the window server holds every drawable
// (occluded, miniaturised), nextDrawable would only time out, so we stop asking
static void pw_update_running(PW_CLASS* pw)
{
    if (pw->displayLink == NULL)
        return;

    NSWindow* window    = pw.window;
    BOOL      hasWindow = window != nil;
    BOOL      hidden    = [pw isHiddenOrHasHiddenAncestor];
    BOOL      visible   = hasWindow && (window.occlusionState & NSWindowOcclusionStateVisible) != 0;
    BOOL      minimised = hasWindow && window.isMiniaturized;
    BOOL      shouldRun = hasWindow && ! hidden && visible && ! minimised;

    Boolean linkRunning = CVDisplayLinkIsRunning(pw->displayLink);
    if (shouldRun)
    {
        atomic_store(&pw->running, 1);
        if (! linkRunning)
        {
            CVReturn err = CVDisplayLinkStart(pw->displayLink);
            PW_ASSERT(err == kCVReturnSuccess);
        }
    }
    else
    {
        atomic_store(&pw->running, 0);
        if (linkRunning)
            CVDisplayLinkStop(pw->displayLink);
    }
}

// [Main Thread]
// Points the display link at the display the window is on
static void pw_update_link_display(PW_CLASS* pw)
{
    if (pw->displayLink == NULL)
        return;

    NSScreen* screen       = pw.window.screen;
    NSNumber* screenNumber = [screen.deviceDescription objectForKey:@"NSScreenNumber"];
    if (screenNumber != nil)
    {
        CGDirectDisplayID displayID = (CGDirectDisplayID)[screenNumber unsignedIntValue];
        CVDisplayLinkSetCurrentCGDisplay(pw->displayLink, displayID);
    }
}
#endif // PW_METAL

#ifndef PW_METAL
void pw_timer_cb(CFRunLoopTimerRef timer, void* info)
{
    PW_CLASS* pw = (PW_CLASS*)info;
    pw_tick(pw->gui);
}
#endif

enum
{
    PW_FLAG_RESIZE_UNKNOWN = 0,
    PW_FLAG_RESIZE_LEFT    = 1 << 0,
    PW_FLAG_RESIZE_RIGHT   = 1 << 1,
    PW_FLAG_RESIZE_TOP     = 1 << 2,
    PW_FLAG_RESIZE_BOTTOM  = 1 << 3,
};

#ifdef NDEBUG
#define pwAssertValidResizeFlags(...)
#else
void pwAssertValidResizeFlags(uint32_t flags)
{
    PW_ASSERT(flags <= 10);
    PW_ASSERT(flags != 3);
    PW_ASSERT(flags != 7);
}
#endif

enum PWResizeDirection pwTranslateResizeFlags(uint32_t flags)
{
    pwAssertValidResizeFlags(flags);
    if (flags > 7)
        flags--;
    if (flags > 3)
        flags--;
    PW_ASSERT(flags >= PW_RESIZE_UNKNOWN && flags <= PW_RESIZE_BOTTOMRIGHT);
    return flags;
}

uint64_t pwTranslateModifierFlags(PW_CLASS* pw, NSEvent* event)
{
    uint32_t mods = 0;

    NSEventModifierFlags nsflags = event.modifierFlags;

    if (nsflags & NSEventModifierFlagShift)
        mods |= PW_MOD_KEY_SHIFT;
    if (nsflags & NSEventModifierFlagControl)
        mods |= PW_MOD_KEY_CTRL;
    if (nsflags & NSEventModifierFlagOption)
        mods |= PW_MOD_KEY_OPTION;
    if (nsflags & NSEventModifierFlagCommand)
        mods |= PW_MOD_KEY_CMD;

    // NOTE: a problem with using 'buttonNumber' API is that it will return 0 within mouseEntered/Exit/Moved events.
    // 0 means the left button is pressed. This is likely bad design on Apples part which they rightly fixed in 10.6
    // with NSEvent.pressedMouseButtons, however in typical Apple fashion they don't document any of this.
    // https://developer.apple.com/documentation/appkit/nsevent/1527828-buttonnumber?language=objc
    // NSInteger btnNum = [event buttonNumber];
    // https://developer.apple.com/documentation/appkit/nsevent/1527943-pressedmousebuttons?language=objc
    NSUInteger pressedBtns = NSEvent.pressedMouseButtons;
    if (pressedBtns & 1)
        mods |= PW_MOD_LEFT_BUTTON;
    if (pressedBtns & 2)
        mods |= PW_MOD_RIGHT_BUTTON;
    if (pressedBtns & 4)
        mods |= PW_MOD_MIDDLE_BUTTON;

    return mods;
}

// Cetralise all NULL checks
// The order in which NSView methods are called during init/deinit are highly inconsistent between DAWs, and especially
// with Audio Units, with many calls happening before your window has event attached to a parent, as well as after it
// has been removed.
bool pwSendEvent(const PWEvent* e)
{
    bool consumed = false;
    if (e->gui != NULL)
        consumed = pw_event(e);
    return consumed;
}

bool pwHandleKeyDown(PW_CLASS* pw, NSEvent* event)
{
    bool    eventConsumed = false;
    PWEvent e             = {.gui = pw->gui};
    _Static_assert(offsetof(PWEvent, key.modifiers) == offsetof(PWEvent, text.modifiers), "");
    e.type            = PW_EVENT_KEY_DOWN;
    e.key.modifiers   = pwTranslateModifierFlags(pw, event);
    e.key.virtual_key = [event keyCode];

    if (event.isARepeat)
        e.key.modifiers |= PW_MOD_KEY_REPEAT;

    eventConsumed = pwSendEvent(&e);

    if (pw_check_keyboard_focus(pw))
    {
        e.type           = PW_EVENT_TEXT;
        e.text.codepoint = 0;

        NSString* nsstring = [event characters];

        if ([nsstring length] == 1)
        {
            unichar firstchar = [nsstring characterAtIndex:0];
            // check macos reserved key 0xF700..0xF8FF
            if (firstchar >= NSUpArrowFunctionKey && firstchar <= 0xF8FF)
                return eventConsumed;
        }

        const char* str = [nsstring UTF8String];
        PW_ASSERT(str != NULL);

        strncpy((char*)&e.text.codepoint, str, sizeof(e.text.codepoint));

        if (e.text.modifiers & PW_MOD_KEY_CMD) // not a text event
            return eventConsumed;
        // ASCII DEL (backspace). Not renderable text. Should be handled by virtual key code
        if (e.text.codepoint == 0x7f)
            return eventConsumed;

        if (e.text.codepoint)
            eventConsumed |= pwSendEvent(&e);
    }

    return eventConsumed;
}

bool pwHandleKeyUp(PW_CLASS* pw, NSEvent* event)
{
    bool eventConsumed = false;

    PWEvent e = {
        .gui  = pw->gui,
        .type = PW_EVENT_KEY_UP,
    };
    e.key.virtual_key = [event keyCode];
    e.key.modifiers   = pwTranslateModifierFlags(pw, event);

    eventConsumed = pwSendEvent((&e));
    return eventConsumed;
}

PWEvent pwTranslateMouseEvent(PW_CLASS* pw, NSEvent* event)
{
    NSPoint point = [event locationInWindow];
    point         = [pw convertPoint:point fromView:nil];

    PWEvent e = {
        .gui                            = pw->gui,
        .mouse.x                        = point.x,
        .mouse.y                        = pw.frame.size.height - point.y,
        .mouse.modifiers                = pwTranslateModifierFlags(pw, event),
        .mouse.time_ms                  = (uint32_t)([event timestamp] * 1000),
        .mouse.double_click_interval_ms = (uint32_t)([NSEvent doubleClickInterval] * 1000),
    };

    return e;
}

@implementation PW_CLASS

- (BOOL)acceptsFirstMouse:(NSEvent*)event
{
    return YES;
}

- (BOOL)acceptsFirstResponder
{
    return YES;
}

- (void)viewDidMoveToWindow
{
    NSWindow* window = self.window;

    if (window && gui == NULL)
    {
        NSWindowStyleMask windowStyle = window.styleMask;

        windowStyle |= NSWindowStyleMaskResizable;
        [window setStyleMask:windowStyle];

        if (hostCtx->type == CPLUG_PLUGIN_IS_AUV2)
        {
            // The Audio Unit API has no specification about how a host should ask a plugin about its desired
            // width/height This means we have to resort to 'NSWindowDelegate' trickery to listen for resize changes in
            // the hosts window, and override its behaviour. We do this trickery in the 'windowWillResize' method

            // This trickery however comes into conflict with how other DAWs manage their windows. Steinberg's Cubase
            // and VST3PluginTestHost, Reaper, Logic Pro (Intel & Rosetta), and Ableton 12 (10 doesn't) all register
            // delegates. Setting a delegate here in a VST3 build in Cubase prevents the GUI from showing... Setting a
            // delegate here in Logic running in Rosetta mode will crash the DAW on close.
            if (window.delegate == NULL)
                [window setDelegate:self];
        }

        // Due to the aforementioned delegate problem, here we set up observers as a fallback.
        NSNotificationCenter* center = [NSNotificationCenter defaultCenter];

        [center addObserver:self
                   selector:@selector(parentWindowDidResize)
                       name:NSWindowDidResizeNotification
                     object:nil];
        [center addObserver:self
                   selector:@selector(parentWindowStartResize)
                       name:NSWindowWillStartLiveResizeNotification
                     object:nil];
        [center addObserver:self
                   selector:@selector(parentWindowEndResize)
                       name:NSWindowDidEndLiveResizeNotification
                     object:nil];

        [center addObserver:self
                   selector:@selector(parentWindowLostKeyboardFocus)
                       name:NSWindowDidResignKeyNotification
                     object:nil];

        [window makeFirstResponder:self];

        // Used for consuming key events before some DAWs try and steal them
        // https://developer.apple.com/documentation/appkit/nsevent/addlocalmonitorforevents(matching:handler:)?language=objc
        self->keyEventMonitor =
            [NSEvent addLocalMonitorForEventsMatchingMask:(NSEventMaskKeyDown | NSEventMaskKeyUp)
                                                  handler:^NSEvent* _Nullable(NSEvent* _Nonnull event) {
                                                    // NOTE: key events may still be in the queue after the GUI is
                                                    // destroyed
                                                    if (self->gui == NULL)
                                                        return event;
                                                    bool eventConsumed = false;
                                                    if (event.type == NSEventTypeKeyDown)
                                                        eventConsumed = pwHandleKeyDown(self, event);
                                                    else if (event.type == NSEventTypeKeyUp)
                                                        eventConsumed = pwHandleKeyUp(self, event);
                                                    if (eventConsumed)
                                                        return nil;
                                                    return event;
                                                  }];

        gui = pw_create_gui(plugin, self);
        PW_ASSERT(gui);

#ifdef PW_METAL
        {
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            PW_ASSERT(sem);
            self->vsync = sem;
            atomic_store(&self->slot, NULL);
            atomic_store(&self->tickPending, 0);
            atomic_store(&self->quit, 0);
            // pw_update_running below decides whether to start
            atomic_store(&self->running, 0);
            self->nextTickHostTime = 0;

            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);
            pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
            int threadErr = pthread_create(&self->vsyncThread, &attr, pw_vsync_thread, (void*)self);
            PW_ASSERT(threadErr == 0);
            pthread_attr_destroy(&attr);

            CVReturn linkErr = CVDisplayLinkCreateWithActiveCGDisplays(&self->displayLink);
            PW_ASSERT(linkErr == kCVReturnSuccess);
            CVDisplayLinkSetOutputCallback(self->displayLink, pw_display_link_cb, (void*)self);
        }
#endif // PW_METAL

#ifndef PW_METAL
        CFRunLoopTimerContext context = {};
        context.info                  = self;
        double interval               = 0.016; // 16ms

        timerRef =
            CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + interval, interval, 0, 0, pw_timer_cb, &context);
        PW_ASSERT(timerRef != NULL);
        CFRunLoopAddTimer(CFRunLoopGetCurrent(), timerRef, kCFRunLoopCommonModes);
#endif

        [self setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
    }

#ifdef PW_METAL
    // Runs on every call, so the observers, display and pause state follow the view if it moves straight to another
    // window or out of one. Removing with object:nil drops our registrations on any previous window
    if (self->displayLink)
    {
        NSNotificationCenter* center = [NSNotificationCenter defaultCenter];

        [center removeObserver:self name:NSWindowDidChangeOcclusionStateNotification object:nil];
        [center removeObserver:self name:NSWindowDidMiniaturizeNotification object:nil];
        [center removeObserver:self name:NSWindowDidDeminiaturizeNotification object:nil];
        [center removeObserver:self name:NSWindowDidChangeScreenNotification object:nil];

        if (window)
        {
            [center addObserver:self
                       selector:@selector(parentWindowVisibilityChanged)
                           name:NSWindowDidChangeOcclusionStateNotification
                         object:window];
            [center addObserver:self
                       selector:@selector(parentWindowVisibilityChanged)
                           name:NSWindowDidMiniaturizeNotification
                         object:window];
            [center addObserver:self
                       selector:@selector(parentWindowVisibilityChanged)
                           name:NSWindowDidDeminiaturizeNotification
                         object:window];
            [center addObserver:self
                       selector:@selector(parentWindowDidChangeScreen)
                           name:NSWindowDidChangeScreenNotification
                         object:window];
        }

        pw_update_link_display(self);
        pw_update_running(self);
    }
#endif // PW_METAL

    [super viewDidMoveToWindow];
}

- (void)removeFromSuperview
{
    // Do your deinit here, not in cplug_destroyGUI, which never gets called in Audio Units!
    // Be prepared for [removeFromSuperview] to be called by a host before cplug_destroyGUI()
#ifndef PW_METAL
    if (timerRef)
    {
        CFRunLoopTimerInvalidate(timerRef);
        CFRelease(timerRef);
        timerRef = NULL;
    }
#endif
    NSNotificationCenter* center = [NSNotificationCenter defaultCenter];

    [center removeObserver:self name:NSWindowDidResizeNotification object:nil];
    [center removeObserver:self name:NSWindowWillStartLiveResizeNotification object:nil];
    [center removeObserver:self name:NSWindowDidEndLiveResizeNotification object:nil];
    [center removeObserver:self name:NSWindowDidResignKeyNotification object:nil];
#ifdef PW_METAL
    [center removeObserver:self name:NSWindowDidChangeOcclusionStateNotification object:nil];
    [center removeObserver:self name:NSWindowDidMiniaturizeNotification object:nil];
    [center removeObserver:self name:NSWindowDidDeminiaturizeNotification object:nil];
    [center removeObserver:self name:NSWindowDidChangeScreenNotification object:nil];

    // Teardown blocks the main thread until the vsync thread exits. Usually that takes microseconds, but up to 1 s if
    // the thread is inside nextDrawable. After this only the main thread touches the view's state. A tick block
    // still queued holds its own retain on the view, sees gui == NULL and returns
    atomic_store(&self->running, 0);
    if (self->displayLink)
    {
        // Assumed to wait for a callback already in progress, so nothing touches the view from the link after this
        CVDisplayLinkStop(self->displayLink);
        CVDisplayLinkRelease(self->displayLink);
        self->displayLink = NULL;
    }
    if (self->vsync)
    {
        // The thread releases any drawable left in the slot on its way out
        atomic_store(&self->quit, 1);
        dispatch_semaphore_signal(self->vsync);
        int joinErr = pthread_join(self->vsyncThread, NULL);
        PW_ASSERT(joinErr == 0);

        dispatch_release(self->vsync);
        self->vsync = NULL;
    }
#endif // PW_METAL

    if (self->keyEventMonitor)
    {
        [NSEvent removeMonitor:keyEventMonitor];
        self->keyEventMonitor = nil;
    }
    if (self->trackingArea)
    {
        [self->trackingArea release];
        self->trackingArea = nil;
    }

    if (self->gui)
    {
        pw_destroy_gui(self->gui);
        self->gui = NULL;
    }

    [super removeFromSuperview];
}

#ifdef PW_METAL
// AppKit calls this when wantsLayer is set, and retains what it returns
- (CALayer*)makeBackingLayer { return [CAMetalLayer layer]; }

// Occlusion, miniaturise & deminiaturise
- (void)parentWindowVisibilityChanged { pw_update_running(self); }

- (void)parentWindowDidChangeScreen { pw_update_link_display(self); }

// Called when this view or an ancestor is hidden or shown, including by the host
- (void)viewDidHide
{
    [super viewDidHide];
    pw_update_running(self);
}

- (void)viewDidUnhide
{
    [super viewDidUnhide];
    pw_update_running(self);
}

- (void)viewDidChangeBackingProperties
{
    [super viewDidChangeBackingProperties];
    NSSize size = self.bounds.size;
    pw_set_wanted_size(self, size.width, size.height);
}

// The device lives as long as the view, so a host can remove and re-add the view without losing it
- (void)dealloc
{
    if (device)
    {
        [device release];
        device = nil;
    }
    [super dealloc];
}
#endif

- (void)setFrameSize:(NSSize)newSize
{
    // handle host resize
    PW_ASSERT(newSize.width > 0);
    PW_ASSERT(newSize.height > 0);
    PW_ASSERT(plugin != NULL);

    const PWEvent event = {
        .gui    = gui,
        .type   = PW_EVENT_RESIZE_UPDATE,
        .resize = {
            .width  = newSize.width,
            .height = newSize.height,
        }};
    pwSendEvent(&event);

    checkResizeFlag = false;
    [super setFrameSize:newSize];
}

- (NSSize)windowWillResize:(NSWindow*)sender toSize:(NSSize)frameSize
{
    // Current size
    NSSize windowSize = [sender frame].size;
    NSSize viewSize   = [self frame].size;

    NSSize diff = {windowSize.width - viewSize.width, windowSize.height - viewSize.height};

    NSSize   nextViewSize = {frameSize.width - diff.width, frameSize.height - diff.height};
    uint32_t width        = nextViewSize.width;
    uint32_t height       = nextViewSize.height;
    PW_ASSERT(width > 0);
    PW_ASSERT(height > 0);
    cplug_checkSize(self, &width, &height);
    nextViewSize.width  = width + diff.width;
    nextViewSize.height = height + diff.height;

    return nextViewSize;
}

- (void)parentWindowDidResize
{
    if (checkResizeFlag == false)
    {
        uint32_t currentWidth, currentHeight, nextWidth, nextHeight;
        currentWidth = nextWidth = self.frame.size.width;
        currentHeight = nextHeight = self.frame.size.height;

        cplug_checkSize(self, &nextWidth, &nextHeight);

        if (currentWidth != nextWidth || currentHeight != nextHeight)
            cplug_setSize(self, nextWidth, nextHeight);
    }
}

- (void)parentWindowStartResize
{
    if (self.window)
    {
        NSRect rect            = self.window.frame;
        self->resizeStartFrame = rect;
        self->pwResizeFlags    = PW_FLAG_RESIZE_UNKNOWN;
        const PWEvent event    = {.type = PW_EVENT_RESIZE_BEGIN, .gui = self->gui};
        pwSendEvent(&event);
    }
}

- (void)parentWindowEndResize
{
    self->pwResizeFlags = PW_FLAG_RESIZE_UNKNOWN;
    const PWEvent event = {.type = PW_EVENT_RESIZE_END, .gui = self->gui};
    pwSendEvent(&event);
}

- (void)parentWindowLostKeyboardFocus
{
    // In Fender Studio Pro 8 this can get fired before your NSView is even attached to an NSWindow
    PWEvent event = {
        .gui  = gui,
        .type = PW_EVENT_KEY_FOCUS_LOST,
    };
    pwSendEvent(&event);
}

- (void)updateTrackingAreas
{
    [super updateTrackingAreas];

    if (trackingArea != nil)
    {
        [self removeTrackingArea:trackingArea];
        [trackingArea release];
    }

    NSTrackingAreaOptions options =
        (NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved | NSTrackingActiveAlways | NSTrackingInVisibleRect);
    trackingArea = [[NSTrackingArea alloc] initWithRect:[self bounds] options:options owner:self userInfo:nil];
    [self addTrackingArea:trackingArea];
}

- (void)mouseEntered:(NSEvent*)event;
{
    if (!isMouseOver)
    {
        PWEvent e = pwTranslateMouseEvent(self, event);
        e.type    = PW_EVENT_MOUSE_ENTER;
        pwSendEvent(&e);
    }
}
- (void)mouseExited:(NSEvent*)event;
{
    if (!isDragging)
    {
        isMouseOver = false;

        PWEvent e = pwTranslateMouseEvent(self, event);
        e.type    = PW_EVENT_MOUSE_EXIT;
        pwSendEvent(&e);
    }
}
- (void)mouseMoved:(NSEvent*)event
{
    PWEvent e = pwTranslateMouseEvent(self, event);
    e.type    = PW_EVENT_MOUSE_MOVE;
    pwSendEvent(&e);
}
- (void)mouseDragged:(NSEvent*)event
{
    isDragging = true;
    PWEvent e  = pwTranslateMouseEvent(self, event);
    e.type     = PW_EVENT_MOUSE_MOVE;
    pwSendEvent(&e);
}
- (void)rightMouseDragged:(NSEvent*)event
{
    PWEvent e = pwTranslateMouseEvent(self, event);
    e.type    = PW_EVENT_MOUSE_MOVE;
    pwSendEvent(&e);
}
- (void)otherMouseDragged:(NSEvent*)event
{
    PWEvent e = pwTranslateMouseEvent(self, event);
    e.type    = PW_EVENT_MOUSE_MOVE;
    pwSendEvent(&e);
}

- (void)mouseDown:(NSEvent*)event
{
    PWEvent e = pwTranslateMouseEvent(self, event);
    e.type    = PW_EVENT_MOUSE_LEFT_DOWN;
    pwSendEvent(&e);
}
- (void)rightMouseDown:(NSEvent*)event
{
    PWEvent e = pwTranslateMouseEvent(self, event);
    e.type    = PW_EVENT_MOUSE_RIGHT_DOWN;
    pwSendEvent(&e);
}
- (void)otherMouseDown:(NSEvent*)event
{
    PWEvent e = pwTranslateMouseEvent(self, event);
    e.type    = PW_EVENT_MOUSE_MIDDLE_DOWN;
    pwSendEvent(&e);
}
- (void)mouseUp:(NSEvent*)event
{
    PWEvent e          = pwTranslateMouseEvent(self, event);
    e.type             = PW_EVENT_MOUSE_LEFT_UP;
    e.mouse.modifiers &= ~PW_MOD_LEFT_BUTTON;
    pwSendEvent(&e);

    BOOL isLeftButtonDown = e.mouse.modifiers & PW_MOD_LEFT_BUTTON;
    if (isDragging && !isLeftButtonDown)
    {
        isDragging = false;

        CGSize size = [self bounds].size;
        isMouseOver = e.mouse.x >= 0 && e.mouse.y >= 0 && e.mouse.x < size.width && e.mouse.y < size.height;
        if (!isMouseOver)
        {
            e.type = PW_EVENT_MOUSE_EXIT;
            pwSendEvent(&e);
        }
    }
}
- (void)rightMouseUp:(NSEvent*)event
{
    PWEvent e          = pwTranslateMouseEvent(self, event);
    e.type             = PW_EVENT_MOUSE_RIGHT_UP;
    e.mouse.modifiers &= ~PW_MOD_RIGHT_BUTTON;
    pwSendEvent(&e);
}
- (void)otherMouseUp:(NSEvent*)event
{
    PWEvent e          = pwTranslateMouseEvent(self, event);
    e.type             = PW_EVENT_MOUSE_MIDDLE_UP;
    e.mouse.modifiers &= ~PW_MOD_MIDDLE_BUTTON;
    pwSendEvent(&e);
}

- (void)scrollWheel:(NSEvent*)event
{
    PWEvent e = pwTranslateMouseEvent(self, event);

    if (event.isDirectionInvertedFromDevice)
        e.mouse.modifiers |= PW_MOD_INVERTED_SCROLL;

    if (event.hasPreciseScrollingDeltas)
    {
        NSEventPhase phase = [event phase];
        e.type             = PW_EVENT_MOUSE_TOUCHPAD_MOVE;
        if (phase & NSEventPhaseBegan)
            e.type = PW_EVENT_MOUSE_TOUCHPAD_BEGIN;
        else if (phase & (NSEventPhaseEnded | NSEventPhaseCancelled))
            e.type = PW_EVENT_MOUSE_TOUCHPAD_END;
        e.mouse.x = [event scrollingDeltaX];
        e.mouse.y = [event scrollingDeltaY];
    }
    else
    {
        e.type = PW_EVENT_MOUSE_SCROLL_WHEEL;

        CGEventRef cgevent = [event CGEvent];
        PW_ASSERT(cgevent != NULL);

        e.mouse.x = CGEventGetIntegerValueField(cgevent, kCGScrollWheelEventDeltaAxis2) * 120;
        e.mouse.y = CGEventGetIntegerValueField(cgevent, kCGScrollWheelEventDeltaAxis1) * 120;
    }
    pwSendEvent(&e);
}

- (void)magnifyWithEvent:(NSEvent*)event
{
    PWEvent e = pwTranslateMouseEvent(self, event);

    NSEventPhase phase = [event phase];
    e.type             = PW_EVENT_MOUSE_MAGNIFY_UPDATE;
    if (phase & NSEventPhaseBegan)
        e.type = PW_EVENT_MOUSE_MAGNIFY_BEGIN;
    else if (phase & (NSEventPhaseEnded | NSEventPhaseCancelled))
        e.type = PW_EVENT_MOUSE_MAGNIFY_END;
    e.mouse.magnification = [event magnification];

    pwSendEvent(&e);
}

// DRAGGING

- (BOOL)wantsPeriodicDraggingUpdates
{
    return YES;
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender
{
    PW_ASSERT(numDraggedFiles == 0);
    PW_ASSERT(draggedFiles == NULL);
    NSPasteboard* pasteboard = [sender draggingPasteboard];
    NSArray*      files      = [pasteboard propertyListForType:NSFilenamesPboardType];

    if (files)
    {
        NSUInteger numFiles = [files count];
        if (numFiles)
        {
            const size_t arrSize   = sizeof(char*) * numFiles;
            const size_t stride    = 1024;
            const size_t allocSize = arrSize + numFiles * stride;

            char** pathArr = PW_MALLOC(allocSize);
            char*  path    = (char*)(pathArr + numFiles);
            memset(pathArr, 0, allocSize);

            for (NSUInteger i = 0; i < numFiles; i++)
            {
                NSString* obj = [files objectAtIndex:i];
                if (!obj)
                    break;

                const char* str = [obj UTF8String];
                strncpy(path, str, stride - 1);

                pathArr[i] = path;
                numDraggedFiles++;
                path += stride;
            }

            draggedFiles = pathArr;
        }
    }

    if (draggedFiles)
    {
        NSPoint point = [sender draggingLocation];

        const PWEvent event = {
            .gui  = gui,
            .type = PW_EVENT_FILE_ENTER,
            .file =
                {
                    .x         = point.x,
                    .y         = [self frame].size.height - point.y,
                    .num_paths = numDraggedFiles,
                    .paths     = (const char* const*)draggedFiles,
                },
        };

        bool interested = pwSendEvent(&event);
        return interested ? NSDragOperationGeneric : NSDragOperationNone;
    }

    return NSDragOperationNone;
}

// https://developer.apple.com/documentation/appkit/nsdraggingdestination/1415998-draggingupdated
- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)sender
{
    if (!numDraggedFiles)
        return NSDragOperationNone;

    PW_ASSERT(draggedFiles);

    NSPoint       point = [sender draggingLocation];
    const PWEvent event = {
        .gui  = gui,
        .type = PW_EVENT_FILE_MOVE,
        .file =
            {
                .x         = point.x,
                .y         = [self frame].size.height - point.y,
                .num_paths = numDraggedFiles,
                .paths     = (const char* const*)draggedFiles,
            },
    };

    bool interested = pwSendEvent(&event);
    return interested ? NSDragOperationGeneric : NSDragOperationNone;
}

- (void)draggingExited:(nullable id<NSDraggingInfo>)sender
{
    PW_ASSERT(numDraggedFiles);
    PW_ASSERT(draggedFiles);

    pwSendEvent(&(PWEvent){.gui = gui, .type = PW_EVENT_FILE_EXIT});

    if (draggedFiles)
    {
        PW_FREE(draggedFiles);
        numDraggedFiles = 0;
        draggedFiles    = NULL;
    }
}

// https://developer.apple.com/documentation/appkit/nsdraggingdestination/1415970-performdragoperation
- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender
{
    PW_ASSERT(numDraggedFiles);
    PW_ASSERT(draggedFiles);

    NSPoint point = [sender draggingLocation];

    const PWEvent event = {
        .gui  = gui,
        .type = PW_EVENT_FILE_DROP,
        .file =
            {
                .x         = point.x,
                .y         = [self frame].size.height - point.y,
                .num_paths = numDraggedFiles,
                .paths     = (const char* const*)draggedFiles,
            },
    };

    bool ok = pwSendEvent(&event);
    if (draggedFiles)
    {
        PW_FREE(draggedFiles);
        numDraggedFiles = 0;
        draggedFiles    = NULL;
    }
    return ok;
}

- (NSDragOperation)draggingSession:(NSDraggingSession*)session
    sourceOperationMaskForDraggingContext:(NSDraggingContext)context
{
    return NSDragOperationCopy;
}

@end // PW_CLASS

void pw_set_clipboard_text(void* gui, const char* text)
{
    NSArray* types = [NSArray arrayWithObjects:NSStringPboardType, nil];

    NSPasteboard* pasteboard = [NSPasteboard generalPasteboard];
    [pasteboard declareTypes:types owner:nil];
    [pasteboard setString:[NSString stringWithUTF8String:text] forType:NSStringPboardType];
}

bool pw_get_clipboard_text(void* gui, char** ptext, size_t* len)
{
    NSPasteboard* pasteboard = [NSPasteboard generalPasteboard];
    NSString*     nsstring   = [pasteboard stringForType:NSPasteboardTypeString];
    if (nsstring == NULL)
        return false;

    const char* utf8 = [nsstring UTF8String];

    *len   = strlen(utf8);
    *ptext = PW_MALLOC(*len + 1);
    memcpy(*ptext, utf8, *len);
    (*ptext)[*len] = 0;
    return true;
}

void pw_free_clipboard_text(char* ptr)
{
    PW_ASSERT(ptr != NULL);
    PW_FREE(ptr);
}

void pw_set_mouse_cursor(void* gui, enum PWCursorType type)
{
    NSCursor* cursor = NULL;

    switch (type)
    {
    case PW_CURSOR_ARROW:
        cursor = NSCursor.arrowCursor;
        break;
    case PW_CURSOR_IBEAM:
        cursor = NSCursor.IBeamCursor;
        break;
    case PW_CURSOR_NO:
        cursor = NSCursor.operationNotAllowedCursor;
        break;
    case PW_CURSOR_CROSS:
        cursor = NSCursor.crosshairCursor;
        break;

    case PW_CURSOR_ARROW_DRAG:
        cursor = NSCursor.dragCopyCursor;
        break;
    case PW_CURSOR_HAND_POINT:
        cursor = NSCursor.pointingHandCursor;
        break;
    case PW_CURSOR_HAND_DRAGGABLE:
        cursor = NSCursor.openHandCursor;
        break;
    case PW_CURSOR_HAND_DRAGGING:
        cursor = NSCursor.closedHandCursor;
        break;

    // https://stackoverflow.com/a/46635398
    // https://stackoverflow.com/a/27294770
    // Appears to be available from at least 10.10 (Yosemite)
    case PW_CURSOR_RESIZE_WE:
        cursor = [NSCursor performSelector:@selector(_windowResizeEastWestCursor)];
        break;
    case PW_CURSOR_RESIZE_NS:
        cursor = [NSCursor performSelector:@selector(_windowResizeNorthSouthCursor)];
        break;
    case PW_CURSOR_RESIZE_NESW:
        cursor = [NSCursor performSelector:@selector(_windowResizeNorthEastSouthWestCursor)];
        break;
    case PW_CURSOR_RESIZE_NWSE:
        cursor = [NSCursor performSelector:@selector(_windowResizeNorthWestSouthEastCursor)];
        break;
    default:
        cursor = [NSCursor arrowCursor];
        break;
    }
    [cursor set];
}

// From my current understanding of Cocoa, keyboard focus is something you can set on one window at a time
// You can't tell macOS "remove keyboard focus from my window". It's set only.
// NSWindows use what they call a "responder chain", where the first responder gets all new events. All child NSViews
// are responders in NSWindows chain.
// When we want to remove keyboard focus, the best we can do is ask for a lower priority in the chain.
// https://developer.apple.com/documentation/appkit/nswindow/firstresponder?language=objc
void pw_get_keyboard_focus(void* _pw)
{
    PW_CLASS* pw = (PW_CLASS*)_pw;
    if (pw.window && pw.window.keyWindow == false)
        [pw.window makeKeyWindow];

    BOOL ok = [pw.window makeFirstResponder:pw];
}

bool pw_check_keyboard_focus(const void* _pw)
{
    PW_CLASS* pw       = (PW_CLASS*)_pw;
    bool      hasFocus = false;
    // https://developer.apple.com/documentation/appkit/nswindow/iskeywindow?language=objc
    if (pw.window)
        hasFocus = pw.window.keyWindow;
    return hasFocus;
}

void pw_release_keyboard_focus(void* _pw)
{
    PW_CLASS* pw = (PW_CLASS*)_pw;

    if (pw.window)
        [pw.window resignFirstResponder];
}

void pw_beep() { NSBeep(); }

void* cplug_createGUI(CplugHostContext* hostCtx, void* userPlugin)
{
    _Static_assert(offsetof(struct PWGetInfo, init_size) > offsetof(struct PWGetInfo, type), "");
    struct PWGetInfo info;
    info.type             = PW_INFO_INIT_SIZE;
    info.init_size.plugin = userPlugin;
    info.init_size.width  = 0;
    info.init_size.height = 0;
    pw_get_info(&info);
    // Did you forget to initialise the size of your GUI?
    PW_ASSERT(info.init_size.width > 0);
    PW_ASSERT(info.init_size.height > 0);

    NSRect frame;
    frame.origin.x    = 0;
    frame.origin.y    = 0;
    frame.size.width  = info.init_size.width;
    frame.size.height = info.init_size.height;

    PW_CLASS* pw = [[PW_CLASS alloc] initWithFrame:frame];

    pw->gui              = NULL;
    pw->plugin           = userPlugin;
    pw->hostCtx          = hostCtx;
    pw->resizeStartFrame = (NSRect){{0, 0}, {0, 0}};
    pw->pwResizeFlags    = 0;
    pw->checkResizeFlag  = false;
    pw->isDragging       = false;
    pw->isMouseOver      = false;
    pw->numDraggedFiles  = 0;
    pw->draggedFiles     = NULL;
    pw->trackingArea     = NULL;

    // https://developer.apple.com/library/archive/documentation/Cocoa/Conceptual/DragandDrop/DragandDrop.html
    [pw registerForDraggedTypes:[NSArray arrayWithObjects:NSFilenamesPboardType, nil]];

#ifdef PW_METAL
    // Creates the layer with makeBackingLayer
    pw.wantsLayer = YES;
#endif
    pw.layerContentsRedrawPolicy = NSViewLayerContentsRedrawDuringViewResize;
    // Setting layerContentsPlacement helps prevent gross looking stretching when resizing a window
    // https://thume.ca/2019/06/19/glitchless-metal-window-resizing/
    pw.layerContentsPlacement = NSViewLayerContentsPlacementTopLeft;
    pw.layer.opaque           = YES;

#ifdef PW_METAL
    {
        // https://developer.apple.com/documentation/metal/mtlcreatesystemdefaultdevice()?language=objc
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        PW_ASSERT(device);
        pw->device = device;

        CAMetalLayer* layer = (CAMetalLayer*)pw.layer;
        BOOL          isMetalLayer = [layer isKindOfClass:[CAMetalLayer class]];
        PW_ASSERT(isMetalLayer);
        layer.device          = device;
        layer.pixelFormat     = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = YES;
        if (@available(macOS 10.13.2, *))
            layer.maximumDrawableCount = 3;
        if (@available(macOS 10.13, *))
        {
            layer.displaySyncEnabled = YES;
            // A nil drawable after 1 s leaves the slot empty for that vsync instead of waiting forever
            layer.allowsNextDrawableTimeout = YES;
        }

        // There's no window yet, so this is usually 1. cplug_setSize corrects it once the view has a screen
        // Set here because the vsync thread doesn't exist yet. Once it does, only it calls setDrawableSize:
        float    scale        = pw_get_backing_scale_factor(pw);
        uint64_t w            = (uint64_t)(info.init_size.width * scale);
        uint64_t h            = (uint64_t)(info.init_size.height * scale);
        CGSize   drawableSize = {(double)w, (double)h};
        layer.drawableSize    = drawableSize;
        pw->metalLayer        = layer;
        pw->appliedSize       = (w << 32) | h;
        atomic_store(&pw->wantedSize, pw->appliedSize);
    }
    setenv("MTL_HUD_ENABLED", "1", 1);
#else
    pw->timerRef = NULL;
#endif

    return (void*)pw;
}

// NOTE: VST3 & CLAP only. When building with AUv2, do deinit in removeFromSuperview.
void cplug_destroyGUI(void* userGUI)
{
    PW_CLASS* pw = (PW_CLASS*)userGUI;
    if (pw.superview)
        [pw removeFromSuperview];
    [pw release];
}

void cplug_setParent(void* userGUI, void* view)
{
    PW_CLASS* pw = (PW_CLASS*)userGUI;
    if (pw.superview)
        [pw removeFromSuperview];
    if (view)
        [(NSView*)view addSubview:pw];
}

void cplug_setVisible(void* userGUI, bool visible)
{
    PW_CLASS* pw = (PW_CLASS*)userGUI;
    [pw setHidden:(visible ? NO : YES)];
#ifdef PW_METAL
    pw_update_running(pw);
#endif
}

void cplug_getSize(void* userGUI, uint32_t* width, uint32_t* height)
{
    PW_CLASS* pw = (PW_CLASS*)userGUI;
    *width       = (uint32_t)pw.frame.size.width;
    *height      = (uint32_t)pw.frame.size.height;
}

void cplug_checkSize(void* userGUI, uint32_t* width, uint32_t* height)
{
    PW_CLASS* pw = (PW_CLASS*)userGUI;

    // Reaper may try resizing your VST3 window before attaching your window to the parent, which is where we create the
    // GUI and register necessary delegates & observers
    if (pw->gui == NULL)
    {
        return;
    }

    if (pw.window.inLiveResize)
    {
        NSRect rect = pw.window.frame;
        if (rect.origin.x != pw->resizeStartFrame.origin.x)
            pw->pwResizeFlags |= PW_FLAG_RESIZE_LEFT;
        // You may blindly assume X:0,Y:0 to be the top right of your screen, but Apple is here to keep you on your toes
        // One of the bizarre quirks of Cocoa is they consider the origin point of X:0,Y:0 to the bottom left.
        if (rect.origin.y == pw->resizeStartFrame.origin.y && rect.size.height != pw->resizeStartFrame.size.height)
            pw->pwResizeFlags |= PW_FLAG_RESIZE_TOP;
        if (rect.origin.x == pw->resizeStartFrame.origin.x && rect.size.width != pw->resizeStartFrame.size.width)
            pw->pwResizeFlags |= PW_FLAG_RESIZE_RIGHT;
        if (rect.origin.y != pw->resizeStartFrame.origin.y)
            pw->pwResizeFlags |= PW_FLAG_RESIZE_BOTTOM;
    }

    pwAssertValidResizeFlags(pw->pwResizeFlags);
    pw->checkResizeFlag = true;

    PWGetInfo info = {
        .type                     = PW_INFO_CONSTRAIN_SIZE,
        .constrain_size.gui       = pw->gui,
        .constrain_size.width     = *width,
        .constrain_size.height    = *height,
        .constrain_size.direction = PW_RESIZE_UNKNOWN,
    };
    if (pw.window.inLiveResize)
    {
        info.constrain_size.direction = pwTranslateResizeFlags(pw->pwResizeFlags);
    }
    if (info.constrain_size.gui)
    {
        pw_get_info(&info);
    }
    *width  = info.constrain_size.width;
    *height = info.constrain_size.height;
}

bool cplug_setSize(void* userGUI, uint32_t width, uint32_t height)
{
    PW_CLASS* pw = (PW_CLASS*)userGUI;

    NSSize size;
    size.width  = width;
    size.height = height;
    [pw setFrameSize:size];

#ifdef PW_METAL
    pw_set_wanted_size(pw, width, height);
#endif

    return true;
}

void cplug_setScaleFactor(void* userGUI, float scale)
{
    // ignore. handle in 'viewDidChangeBackingProperties'
}

void pw_get_screen_size(uint32_t* width, uint32_t* height)
{
    NSRect rect = [[NSScreen mainScreen] frame];
    *width      = rect.size.width;
    *height     = rect.size.height;
}

float pw_get_content_scale_factor(void* _pw) { return 1; }

float pw_get_backing_scale_factor(void* _pw)
{
    PW_CLASS* pw = (PW_CLASS*)_pw;
    PW_ASSERT(pw);
    float scale = 1;
    if (pw.window)
    {
        NSScreen* screen = [pw.window screen];
        if (screen)
            scale = screen.backingScaleFactor;
    }
    return scale;
}

// It's the same ptr!
void* pw_get_native_window(void* _pw) { return _pw; }

#ifdef PW_METAL
void pw_acquire_backbuffer(void* _pw)
{
    PW_CLASS* pw     = (PW_CLASS*)_pw;
    pw->tickAcquired = YES;
}
#else
void pw_acquire_backbuffer(void* _pw) {}
#endif

#ifdef PW_METAL
void* pw_get_metal_device(void* _pw)
{
    PW_CLASS*     pw     = (PW_CLASS*)_pw;
    id<MTLDevice> device = pw->device;
    PW_ASSERT(device);
    return device;
}

void* pw_get_metal_drawable(void* _pw)
{
    PW_CLASS*           pw       = (PW_CLASS*)_pw;
    id<CAMetalDrawable> drawable = pw->tickDrawable;
    PW_ASSERT(drawable);
    return drawable;
}
#endif

void pw_drag_files(void* _pw, const char* const* paths, uint32_t num_paths)
{
    // https://developer.apple.com/documentation/appkit/nsview/begindraggingsession(with:event:source:)?language=objc
    // https://developer.apple.com/documentation/appkit/nsdraggingitem?language=objc
    // https://developer.apple.com/documentation/appkit/nsdraggingitem/setdraggingframe(_:contents:)?language=objc

    PW_CLASS* pw = _pw;

    NSAutoreleasePool* pool = [[NSAutoreleasePool alloc] init];

    NSEvent* event = [[pw window] currentEvent];
    // Remember to read the instructions for pw_drag_files!
    PW_ASSERT(event.type == NSEventTypeLeftMouseDown);

    NSMutableArray<NSDraggingItem*>* items = [[NSMutableArray alloc] init];
    for (uint32_t i = 0; i < num_paths; i++)
    {
        NSString*       path = [NSString stringWithUTF8String:paths[i]];
        NSURL*          url  = [NSURL fileURLWithPath:path];
        NSImage*        img  = [[NSWorkspace sharedWorkspace] iconForFile:path];
        NSDraggingItem* item = [[NSDraggingItem alloc] initWithPasteboardWriter:url];

        NSRect frame;
        frame.origin = [event locationInWindow];
        frame.size   = img.size;

        frame.origin.x -= frame.size.width * 0.5f;
        frame.origin.y -= frame.size.height * 0.5f;

        [item setDraggingFrame:frame contents:img];
        [items addObject:item];
    }

    [pw beginDraggingSessionWithItems:items event:event source:pw];
    [pool release];
}

#define PW_SAVEPANELDELEGATE PW_MAKE_CLASS(SavePanelDelegate)

@interface PW_SAVEPANELDELEGATE : NSObject <NSComboBoxDelegate>
{
@public
    NSSavePanel* savePanel;
    NSComboBox*  comboBox;
    const char** extensions;
    uint32_t     numExtensions;
}
@end

@implementation PW_SAVEPANELDELEGATE

- (PW_SAVEPANELDELEGATE*)init
{
    savePanel     = NULL;
    comboBox      = NULL;
    extensions    = NULL;
    numExtensions = 0;

    return [super init];
}

- (void)comboBoxSelectionDidChange:(NSNotification*)notification
{
    if (savePanel && comboBox && extensions && numExtensions)
    {
        int idx = [comboBox indexOfSelectedItem];
        if (idx < numExtensions)
        {
            const char* ext = extensions[idx];

            NSMutableArray<NSString*>* ext_arr = [[NSMutableArray<NSString*> alloc] init];
            NSString*                  ext_str = [NSString stringWithUTF8String:ext];
            [ext_arr addObject:ext_str];
            [savePanel setAllowedFileTypes:ext_arr];

            [ext_arr release];
            [ext_str release];
        }
    }
}

@end

// Thank you Andrew Belt!
// https://github.com/AndrewBelt/osdialog/blob/master/osdialog_mac.m
bool pw_choose_file(const PWChooseFileArgs* args)
{
    // Test valid combinations of arguments
    PW_ASSERT(args->pw);
    PW_ASSERT(args->callback);
    PW_ASSERT((args->is_folder ? (args->is_save == false) : true));
    PW_ASSERT((args->is_folder ? (args->num_extensions == 0) : true));
    PW_ASSERT(args->multiselect ? (args->is_save == false) : true);
    PW_ASSERT((args->num_extensions ? (args->extension_names != NULL) : true));
    PW_ASSERT((args->num_extensions ? (args->extension_types != NULL) : true));

    NSAutoreleasePool* pool = [[NSAutoreleasePool alloc] init];

    NSWindow* keyWindow = [[NSApplication sharedApplication] keyWindow];

    NSSavePanel*          panel    = NULL;
    PW_SAVEPANELDELEGATE* delegate = NULL;

    if (args->is_save)
    {
        panel = [NSSavePanel savePanel];
        [panel setCanSelectHiddenExtension:YES];
        [panel setCanCreateDirectories:YES];
    }
    else
    {
        NSOpenPanel* opanel = [NSOpenPanel openPanel];

        [opanel setCanCreateDirectories:YES];
        [opanel setCanChooseDirectories:args->is_folder];
        [opanel setCanChooseFiles:!args->is_folder];
        [opanel setAllowsMultipleSelection:args->multiselect];

        panel = opanel;
    }
    [panel setLevel:CGShieldingWindowLevel()];

    if (args->folder)
    {
        NSString* dir_str = [NSString stringWithUTF8String:args->folder];
        NSURL*    dir_url = [NSURL fileURLWithPath:dir_str];
        [panel setDirectoryURL:dir_url]; // owned by panel
    }

    if (args->filename)
    {
        NSString* name_str = [NSString stringWithUTF8String:args->filename];
        [panel setNameFieldStringValue:name_str];
    }

    if (args->is_save)
    {
        // https://developer.apple.com/forums/thread/672292
        // https://qiita.com/hanamiju/items/d10524e8650ae171fa2e
        // https://stackoverflow.com/questions/71269976/how-to-create-a-custom-nsview-for-nssavepanel-in-cocoa-macos-objective-c

        double       width         = 300;
        NSView*      accessoryView = [[NSView alloc] initWithFrame:CGRectMake(0, 0, width, 40)];
        NSComboBox*  combo         = [[NSComboBox alloc] initWithFrame:CGRectMake(width - 80, 10, 80, 20)];
        NSTextField* label         = [[NSTextField alloc] init];

        delegate = [[PW_SAVEPANELDELEGATE alloc] init];

        delegate->savePanel     = panel;
        delegate->comboBox      = combo;
        delegate->extensions    = args->extension_types;
        delegate->numExtensions = args->num_extensions;

        [combo setDelegate:delegate];
        combo.editable = NO;

        for (int i = 0; i < args->num_extensions; i++)
        {
            const char* name = args->extension_names[i];
            [combo addItemWithObjectValue:[NSString stringWithUTF8String:name]];
        }
        [combo selectItemAtIndex:0];

        [label setStringValue:@"File type"];
        label.bordered  = NO;
        label.editable  = NO;
        label.textColor = NSColor.secondaryLabelColor;
        label.font      = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
        label.alignment = NSTextAlignmentRight;

        combo.translatesAutoresizingMaskIntoConstraints = NO;
        label.translatesAutoresizingMaskIntoConstraints = NO;

        [accessoryView addSubview:combo];
        [accessoryView addSubview:label];
        [panel setAccessoryView:accessoryView];

        [NSLayoutConstraint activateConstraints:@[
            [label.bottomAnchor constraintEqualToAnchor:accessoryView.bottomAnchor constant:-12],
            [label.widthAnchor constraintEqualToConstant:64.0],
            [label.leadingAnchor constraintEqualToAnchor:accessoryView.leadingAnchor constant:0.0],

            [combo.topAnchor constraintEqualToAnchor:accessoryView.topAnchor constant:8.0],
            [combo.leadingAnchor constraintEqualToAnchor:label.trailingAnchor constant:8.0],
            [combo.bottomAnchor constraintEqualToAnchor:accessoryView.bottomAnchor constant:-8.0],
            [combo.trailingAnchor constraintEqualToAnchor:accessoryView.trailingAnchor constant:-20.0],
        ]];
    }
    else if (args->num_extensions) // !args->is_save. NSOpenPanel
    {
        NSMutableArray<NSString*>* array = [[NSMutableArray<NSString*> alloc] init];

        for (int i = 0; i < args->num_extensions; i++)
        {
            const char* str = args->extension_types[i];
            NSString*   obj = [NSString stringWithUTF8String:str];
            [array addObject:obj];
        }
        [panel setAllowedFileTypes:array];
    }

    NSModalResponse response = [panel runModal];

    char**     paths    = NULL;
    NSUInteger numPaths = 0;

    if (response == NSModalResponseOK)
    {
        if (args->multiselect)
        {
            NSOpenPanel* opanel = (NSOpenPanel*)panel;

            NSArray<NSURL*>* urls    = [opanel URLs];
            NSUInteger       numURLs = [urls count];

            const size_t arrSize   = (sizeof(char*) * numURLs);
            const size_t stride    = 1024;
            const size_t allocSize = arrSize + stride * numURLs;

            paths = PW_MALLOC(allocSize);
            memset(paths, 0, allocSize);
            char* path = (char*)(paths + numURLs);

            for (NSUInteger i = 0; i < numURLs; i++)
            {
                NSURL* url_obj = [urls objectAtIndex:i];
                if (!url_obj)
                    break;
                NSString* str_obj = [url_obj path];
                if (!str_obj)
                    break;

                const char* str = [str_obj UTF8String];
                strncpy(path, str, stride - 1);
                paths[i] = path;
                numPaths++;
                path += stride;
            }
        }
        else
        {
            NSURL*    url_obj = [panel URL];
            NSString* str_obj = [url_obj path];

            const char* str = [str_obj UTF8String];
            size_t      len = strlen(str);

            numPaths = 1;
            paths    = PW_MALLOC((sizeof(char**) + len + 1));
            paths[0] = (char*)(paths + 1);
            memcpy(paths[0], str, len);
            paths[0][len] = 0;
        }
    }

    [keyWindow makeKeyAndOrderFront:nil];

    [pool release];

    if (args->callback)
        args->callback(args->callback_data, (const char* const*)paths, numPaths);

    if (paths)
    {
        PW_FREE(paths);
    }

    return true;
}

// AUv2 only
#ifdef CPLUG_AUV2_VIEW_CLASS
#include <AudioToolbox/AUCocoaUIView.h>
#include <AudioToolbox/AudioUnit.h>

@interface CPLUG_AUV2_VIEW_CLASS : NSObject <AUCocoaUIBase>
- (NSView*)uiViewForAudioUnit:(AudioUnit)audioUnit withSize:(NSSize)preferredSize;
- (unsigned)interfaceVersion;
@end

static bool AUv2HostContext_requestResize(CplugHostContext* ctx, uint32_t width, uint32_t height)
{
    cplug_log("AUv2HostContext_requestResize => %p %u %u", ctx, width, height);
    const int offset = CPLUG_AUV2_OFFSET_NSVIEW - CPLUG_AUV2_OFFSET_WRAPPER_CONTEXT;
    NSView*   view   = *((NSView**)(((char*)ctx) + offset));

    if (view.window)
    {
        NSRect parentFrame = view.window.frame;
        NSRect childFrame  = view.frame;

        double nextWidth  = width;
        double nextHeight = height;

        double xDiff             = nextWidth - childFrame.size.width;
        double yDiff             = nextHeight - childFrame.size.height;
        parentFrame.size.width  += xDiff;
        parentFrame.size.height += yDiff;
        // NOTE: origin on macOS is bottom left, similar to Bitmaps (.bmp), glyphs of TrueType fonts, and OpenGL
        parentFrame.origin.y -= yDiff;

        [view.window setFrame:parentFrame display:TRUE];

        return true;
    }

    return false;
}

@implementation CPLUG_AUV2_VIEW_CLASS

// NOTE: the 'AudioUnit' passed in this function is not the same thing CPLUG allocates in GetAUv2PluginFactory
- (NSView*)uiViewForAudioUnit:(AudioUnit)inUnit withSize:(NSSize)size
{
    cplug_log("uiViewForAudioUnit => %p %f %f", inUnit, size.width, size.height);

    // Hack to get the AUv2Plugin wrapper struct
    struct AUv2Plugin* auv2     = NULL;
    UInt32             dataSize = sizeof(size_t);
    AudioUnitGetProperty(inUnit, kAudioUnitProperty_AUV2Wrapper, kAudioUnitScope_Global, 0, &auv2, &dataSize);
    CPLUG_LOG_ASSERT_RETURN(auv2 != NULL, NULL);

    // Create GUI
    CplugHostContext* ctx        = (CplugHostContext*)(((char*)auv2) + CPLUG_AUV2_OFFSET_WRAPPER_CONTEXT);
    void**            userPlugin = (void**)(((char*)auv2) + CPLUG_AUV2_OFFSET_PLUGIN);
    CPLUG_LOG_ASSERT_RETURN(*userPlugin != NULL, NULL);
    void*   userPluginPtr = *userPlugin;
    NSView* view          = (NSView*)cplug_createGUI(ctx, userPluginPtr);
    CPLUG_LOG_ASSERT_RETURN(view != NULL, NULL);

    // Set up vtable
    NSView** pView     = (NSView**)(((char*)auv2) + CPLUG_AUV2_OFFSET_NSVIEW);
    *pView             = view;
    ctx->requestResize = AUv2HostContext_requestResize;

    return view;
}

- (unsigned)interfaceVersion
{
    return 0;
}

@end
#endif // CPLUG_AUV2_VIEW_CLASS
