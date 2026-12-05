/* Released into the public domain by Tré Dudman - 2026
 * For licensing and more info see https://github.com/Tremus/CPLUG */

// Emscripten. The page's main thread runs the GUI. Audio runs in an AudioWorklet that shares the wasm module and its
// memory with the main thread, so it needs -pthread -sAUDIO_WORKLET -sWASM_WORKERS and a cross-origin isolated page.
// MIDI comes from every Web MIDI input, through a ring buffer read by the audio thread

#include <cplug.h>
#include <emscripten/emscripten.h>
#include <emscripten/webaudio.h>
#include <stdio.h>
#include <string.h>

#ifndef CPLUG_WEB_MIDI_RINGBUFFER_SIZE
#define CPLUG_WEB_MIDI_RINGBUFFER_SIZE 1024
#endif
#ifndef CPLUG_WEB_AUDIO_STACK_SIZE
#define CPLUG_WEB_AUDIO_STACK_SIZE (256 * 1024)
#endif

static struct
{
    void* plugin;
    void* gui;

    EMSCRIPTEN_WEBAUDIO_T           context;
    EMSCRIPTEN_AUDIO_WORKLET_NODE_T node;
    uint32_t                        sampleRate;
    uint32_t                        blockSize;

    // Single producer (main thread, Web MIDI callbacks), single consumer (audio thread). One slot stays empty, so
    // readPos == writePos means empty. Each message is up to 3 bytes packed into the low 24 bits, status byte first
    struct
    {
        cplug_atomic_i32 writePos;
        cplug_atomic_i32 readPos;
        uint32_t         buffer[CPLUG_WEB_MIDI_RINGBUFFER_SIZE];
    } midi;
} g_app;

// The audio thread's stack. The worklet thread can't allocate one itself
static _Alignas(16) uint8_t g_audioStack[CPLUG_WEB_AUDIO_STACK_SIZE];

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

/*
███╗   ███╗██╗██████╗ ██╗
████╗ ████║██║██╔══██╗██║
██╔████╔██║██║██║  ██║██║
██║╚██╔╝██║██║██║  ██║██║
██║ ╚═╝ ██║██║██████╔╝██║
╚═╝     ╚═╝╚═╝╚═════╝ ╚═╝
*/

// Main thread, from Web MIDI. Dropped when the audio thread has fallen behind (eg. the context is still suspended)
EMSCRIPTEN_KEEPALIVE void cplugweb_on_midi(int status, int data1, int data2)
{
    int writePos = cplug_atomic_load_i32(&g_app.midi.writePos);
    int readPos  = cplug_atomic_load_i32(&g_app.midi.readPos);
    int nextPos  = writePos + 1;
    if (nextPos == CPLUG_WEB_MIDI_RINGBUFFER_SIZE)
        nextPos = 0;
    if (nextPos == readPos)
        return;
    g_app.midi.buffer[writePos] = (uint32_t)(status & 0xff) | (uint32_t)(data1 & 0xff) << 8 |
                                  (uint32_t)(data2 & 0xff) << 16;
    cplug_atomic_exchange_i32(&g_app.midi.writePos, nextPos);
}

// clang-format off
// One input at a time, hotplugged like the Windows standalone:
// - The connected input is dropped when it's unplugged
// - The hotplug device (the first input ever connected, remembered across visits in localStorage) is reconnected
//   whenever it's present, even if another input is connected
// - Otherwise the first input is connected
// Inputs are matched by manufacturer and name, because IDs aren't stable across sessions or browsers.
// SysEx isn't requested, so messages longer than 3 bytes never arrive. Browsers without Web MIDI (Safari) get no MIDI
EM_JS(void, cplugweb_start_midi, (void), {
    if (!navigator.requestMIDIAccess)
    {
        console.warn("Web MIDI isn't available in this browser");
        return;
    }
    const STORAGE_KEY = "cplug.midiHotplugDevice";
    const keyOf       = (input) => input.manufacturer + "\n" + input.name;

    let hotplugKey = null;
    try
    {
        hotplugKey = localStorage.getItem(STORAGE_KEY);
    }
    catch (e)
    {
    }
    let connected = null;

    const onMessage = (e) => {
        const d = e.data;
        // Realtime messages (clock, active sensing) are dropped. Plugins don't use them, and clock floods the ring
        if (d.length == 0 || d[0] >= 0xf8)
            return;
        _cplugweb_on_midi(d[0], d.length > 1 ? d[1] : 0, d.length > 2 ? d[2] : 0);
    };
    const disconnect = () => {
        if (!connected)
            return;
        connected.onmidimessage = null;
        // Releases the port so other apps can use it
        connected.close();
        connected = null;
    };
    const connect = (input) => {
        disconnect();
        connected               = input;
        connected.onmidimessage = onMessage; // Opens the port
        console.log("MIDI input connected: " + input.name);
        if (hotplugKey == null)
        {
            hotplugKey = keyOf(input);
            try
            {
                localStorage.setItem(STORAGE_KEY, hotplugKey);
            }
            catch (e)
            {
            }
        }
    };

    navigator.requestMIDIAccess({sysex : false}).then(
        (access) => {
            const rescan = () => {
                const inputs = [];
                for (const input of access.inputs.values())
                    if (input.state == "connected")
                        inputs.push(input);

                if (connected && !inputs.includes(connected))
                {
                    console.log("Connected MIDI input was removed: " + connected.name);
                    connected.onmidimessage = null;
                    connected               = null;
                }

                if (hotplugKey != null && !(connected && keyOf(connected) == hotplugKey))
                {
                    const match = inputs.find((input) => keyOf(input) == hotplugKey);
                    if (match)
                        connect(match);
                }

                if (!connected && inputs.length)
                    connect(inputs[0]);
            };
            rescan();
            // Fires for every port change, including the open/close this code makes, so rescan must be idempotent
            access.onstatechange = (e) => {
                if (e.port.type == "input")
                    rescan();
            };
        },
        (err) => console.warn("Web MIDI access was refused:", err));
});

// Browsers start an AudioContext suspended until the user interacts with the page. Every pointer down or key press
// tries to resume it, which is a no-op once it's running. The first one also asks for MIDI, so the permission prompt
// follows something the user did instead of appearing on page load. Capture phase, so the canvas can't stop it first
EM_JS(void, cplugweb_add_resume_listeners, (void), {
    const resume = () => _cplugweb_resume_audio();
    window.addEventListener("pointerdown", resume, true);
    window.addEventListener("keydown", resume, true);
});
// clang-format on

EMSCRIPTEN_KEEPALIVE void cplugweb_resume_audio()
{
    static bool midiStarted = false;
    if (!midiStarted)
    {
        midiStarted = true;
        cplugweb_start_midi();
    }

    if (g_app.context == 0)
        return;
    AUDIO_CONTEXT_STATE state = emscripten_audio_context_state(g_app.context);
    if (state != AUDIO_CONTEXT_STATE_RUNNING)
        emscripten_resume_audio_context_sync(g_app.context);
}

/*
 █████╗ ██╗   ██╗██████╗ ██╗ ██████╗
██╔══██╗██║   ██║██╔══██╗██║██╔═══██╗
███████║██║   ██║██║  ██║██║██║   ██║
██╔══██║██║   ██║██║  ██║██║██║   ██║
██║  ██║╚██████╔╝██████╔╝██║╚██████╔╝
╚═╝  ╚═╝ ╚═════╝ ╚═════╝ ╚═╝ ╚═════╝
*/

typedef struct WebProcessContext
{
    CplugProcessContext cplugContext;
    float*              output[2];
} WebProcessContext;

static bool WebProcessContext_enqueueEvent(CplugProcessContext* ctx, const CplugEvent* e, uint32_t frameIdx)
{
    return true;
}
// All MIDI that arrived since the last block is sent at frame 0. Web MIDI timestamps are on the main thread's clock,
// and a block is only 128 frames (~3 ms), so placing them inside the block wouldn't be worth it
static bool WebProcessContext_dequeueEvent(CplugProcessContext* ctx, CplugEvent* event, uint32_t frameIdx)
{
    if (frameIdx >= ctx->numFrames)
        return false;

    int readPos  = cplug_atomic_load_i32(&g_app.midi.readPos);
    int writePos = cplug_atomic_load_i32(&g_app.midi.writePos);
    if (readPos != writePos)
    {
        uint32_t midi = g_app.midi.buffer[readPos];
        int      next = readPos + 1;
        if (next == CPLUG_WEB_MIDI_RINGBUFFER_SIZE)
            next = 0;
        cplug_atomic_exchange_i32(&g_app.midi.readPos, next);

        event->midi.type       = CPLUG_EVENT_MIDI;
        event->midi.frame      = frameIdx;
        event->midi.bytesAsInt = midi & 0xffffff;
        return true;
    }

    event->processAudio.type     = CPLUG_EVENT_PROCESS_AUDIO;
    event->processAudio.endFrame = ctx->numFrames;
    return true;
}
static void* WebProcessContext_getAudioInput(const CplugProcessContext* ctx, uint32_t busIdx) { return NULL; }
static void* WebProcessContext_getAudioOutput(const CplugProcessContext* ctx, uint32_t busIdx)
{
    const WebProcessContext* webCtx = (const WebProcessContext*)ctx;
    return busIdx == 0 ? (void*)webCtx->output : NULL;
}

// Audio worklet thread. Output is planar: channel c starts at data + c * samplesPerChannel
static bool cplugweb_process(
    int                     numInputs,
    const AudioSampleFrame* inputs,
    int                     numOutputs,
    AudioSampleFrame*       outputs,
    int                     numParams,
    const AudioParamFrame*  params,
    void*                   userData)
{
    CPLUG_LOG_ASSERT_RETURN(numOutputs == 1 && outputs[0].numberOfChannels == 2, true);
    const uint32_t numFrames = (uint32_t)outputs[0].samplesPerChannel;
    // The block size is fixed by the context, but don't trust it with the plugin's buffers
    if (numFrames > g_app.blockSize)
    {
        memset(outputs[0].data, 0, sizeof(float) * 2 * numFrames);
        return true;
    }

    WebProcessContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.cplugContext.numFrames       = numFrames;
    ctx.cplugContext.numInputBusses  = 0;
    ctx.cplugContext.numOutputBusses = 1;
    ctx.cplugContext.audioSampleType = CPLUG_AUDIO_SAMPLE_FLOAT32;
    ctx.cplugContext.enqueueEvent    = WebProcessContext_enqueueEvent;
    ctx.cplugContext.dequeueEvent    = WebProcessContext_dequeueEvent;
    ctx.cplugContext.getAudioInput   = WebProcessContext_getAudioInput;
    ctx.cplugContext.getAudioOutput  = WebProcessContext_getAudioOutput;
    ctx.output[0]                    = outputs[0].data;
    ctx.output[1]                    = outputs[0].data + numFrames;

    cplug_process(g_app.plugin, &ctx.cplugContext);
    // Keep the node alive
    return true;
}

// Main thread. The last step of starting audio
static void cplugweb_processor_created(EMSCRIPTEN_WEBAUDIO_T context, bool success, void* userData)
{
    if (!success)
    {
        fprintf(stderr, "Failed creating the AudioWorklet processor. Audio is off\n");
        return;
    }
    int                                     outputChannelCounts[1] = {2};
    EmscriptenAudioWorkletNodeCreateOptions options;
    memset(&options, 0, sizeof(options));
    options.numberOfInputs      = 0;
    options.numberOfOutputs     = 1;
    options.outputChannelCounts = outputChannelCounts;

    g_app.node = emscripten_create_wasm_audio_worklet_node(context, "cplug", &options, cplugweb_process, NULL);
    emscripten_audio_node_connect(g_app.node, context, 0, 0);
}

static void cplugweb_worklet_started(EMSCRIPTEN_WEBAUDIO_T context, bool success, void* userData)
{
    if (!success)
    {
        fprintf(stderr, "Failed starting the AudioWorklet thread. Is the page cross-origin isolated? Audio is off\n");
        return;
    }
    WebAudioWorkletProcessorCreateOptions options;
    memset(&options, 0, sizeof(options));
    options.name = "cplug";
    emscripten_create_wasm_audio_worklet_processor_async(context, &options, cplugweb_processor_created, NULL);
}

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
    if (g_app.plugin == NULL)
        return 1;

    // Audio. The sample rate is the browser's choice (usually the output device's). "interactive" asks for the lowest
    // latency. The plugin is configured before the worklet exists, so nothing races with process()
    {
        EmscriptenWebAudioCreateAttributes attrs;
        memset(&attrs, 0, sizeof(attrs));
        attrs.latencyHint    = "interactive";
        attrs.renderSizeHint = AUDIO_CONTEXT_RENDER_SIZE_DEFAULT;

        g_app.context = emscripten_create_audio_context(&attrs);
        if (g_app.context == 0)
        {
            fprintf(stderr, "Failed creating an AudioContext. Audio is off\n");
        }
        else
        {
            int sampleRate   = emscripten_audio_context_sample_rate(g_app.context);
            int blockSize    = emscripten_audio_context_quantum_size(g_app.context);
            g_app.sampleRate = (uint32_t)sampleRate;
            g_app.blockSize  = (uint32_t)blockSize;
            cplug_setSampleRateAndBlockSize(g_app.plugin, g_app.sampleRate, g_app.blockSize);

            emscripten_start_wasm_audio_worklet_thread_async(
                g_app.context,
                g_audioStack,
                sizeof(g_audioStack),
                cplugweb_worklet_started,
                NULL);
        }
    }
    // Also when there's no audio, because the first gesture starts MIDI too
    cplugweb_add_resume_listeners();

    // Returns at once. The window requests a WebGPU device, and creates the GUI when the device arrives
    g_app.gui = cplug_createGUI(&host, g_app.plugin);

    // Returning from main keeps the runtime alive (EXIT_RUNTIME is off), so the plugin lives as long as the page
    return 0;
}
