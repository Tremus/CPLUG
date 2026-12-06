#include <cplug.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#define my_assert(cond) (cond) ? (void)0 : __debugbreak()
#else
#define my_assert(cond) (cond) ? (void)0 : __builtin_debugtrap()
#endif

#if (defined(_WIN32) || defined(__linux__)) && (defined(__x86_64__) || defined(_M_X64))
// https://softwareengineering.stackexchange.com/a/337251
#include <immintrin.h>
#define DISABLE_DENORMALS                                                                                              \
    unsigned int oldMXCSR = _mm_getcsr();       /*read the old MXCSR setting  */                                       \
    unsigned int newMXCSR = oldMXCSR |= 0x8040; /* set DAZ and FZ bits        */                                       \
    _mm_setcsr(newMXCSR);                       /* write the new MXCSR setting to the MXCSR */
#define RESTORE_DENORMALS _mm_setcsr(oldMXCSR);
#elif defined(__EMSCRIPTEN__)
// wasm has no flush-to-zero mode. Avoid denormals in the DSP instead (eg. a tiny DC offset in feedback paths)
#define DISABLE_DENORMALS
#define RESTORE_DENORMALS
#else
#include <fenv.h>
#if defined(__x86_64__)
#define DISABLE_DENORMS_ENV &_FE_DFL_DISABLE_SSE_DENORMS_ENV
#elif defined(__arm64__)
#define DISABLE_DENORMS_ENV &_FE_DFL_DISABLE_DENORMS_ENV
#endif // x84, ARM64

#define DISABLE_DENORMALS                                                                                              \
    fenv_t _fenv;                                                                                                      \
    fegetenv(&_fenv);                                                                                                  \
    fesetenv(DISABLE_DENORMS_ENV);
#define RESTORE_DENORMALS fesetenv(&_fenv);
#endif

#define ARRLEN(a)              (sizeof(a) / sizeof((a)[0]))
#define CPLUG_EVENT_QUEUE_MASK (CPLUG_EVENT_QUEUE_SIZE - 1)

static const uint32_t PARAM_IDS[] = {
    'pf32',
    'pi32',
    'bool',
    'utf8',
};
enum
{
    NUM_PARAMS = ARRLEN(PARAM_IDS)
};

// returns 'CPLUG_NUM_PARAMS' on failure
uint32_t get_param_index(void* ptr, uint32_t paramId)
{
    uint32_t i = 0;
    for (; i < ARRLEN(PARAM_IDS); i++)
        if (paramId == PARAM_IDS[i])
            break;
    return i;
}

typedef struct ParamInfo
{
    float min;
    float max;
    float defaultValue;
    int   flags;
} ParamInfo;

typedef struct MyPlugin
{
    CplugHostContext* hostContext;

    ParamInfo paramInfo[NUM_PARAMS];

    float    sampleRate;
    uint32_t maxBufferSize;

    float paramValuesAudio[NUM_PARAMS];

    struct OscVoice
    {
        uint64_t phase_acc; // 0-1 phase is 0-UINT64_MAX, so it wraps for free
        int      midi_note; // -1 == not playing, 0-127 playing
        float    velocity;  // 0-1
    } voices[128];
    float pitchBend; // Semitones, -2 to +2

    // GUI zone
    void* gui;
    float paramValuesMain[NUM_PARAMS];

    // Single reader writer queue. Pretty sure atomics aren't required, but here anyway
    cplug_atomic_i32 mainToAudioHead;
    cplug_atomic_i32 mainToAudioTail;
    CplugEvent       mainToAudioQueue[CPLUG_EVENT_QUEUE_SIZE];

    cplug_atomic_i32 audioToMainHead;
    cplug_atomic_i32 audioToMainTail;
    CplugEvent       audioToMainQueue[CPLUG_EVENT_QUEUE_SIZE];
} MyPlugin;

void sendParamEventFromMain(MyPlugin* plugin, uint32_t type, uint32_t paramIdx, double value);

void cplug_libraryLoad() {};
void cplug_libraryUnload() {};

void* cplug_createPlugin(CplugHostContext* ctx)
{
    CPLUG_LOG_ASSERT(ctx != NULL);
    MyPlugin* plugin    = (MyPlugin*)calloc(1, sizeof(MyPlugin));
    plugin->hostContext = ctx;

    uint32_t idx;
    // Init params
    // 'pf32'
    idx                                 = get_param_index(plugin, 'pf32');
    plugin->paramInfo[idx].flags        = CPLUG_FLAG_PARAMETER_IS_AUTOMATABLE;
    plugin->paramInfo[idx].max          = 100.0f;
    plugin->paramInfo[idx].defaultValue = 50.0f;

    // 'pi32'
    idx                                 = get_param_index(plugin, 'pi32');
    plugin->paramValuesAudio[idx]       = 2.0f;
    plugin->paramInfo[idx].flags        = CPLUG_FLAG_PARAMETER_IS_AUTOMATABLE | CPLUG_FLAG_PARAMETER_IS_INTEGER;
    plugin->paramInfo[idx].min          = 2.0f;
    plugin->paramInfo[idx].max          = 5.0f;
    plugin->paramInfo[idx].defaultValue = 2.0f;

    // 'bool'
    idx                           = get_param_index(plugin, 'bool');
    plugin->paramValuesAudio[idx] = 0.0f;
    plugin->paramInfo[idx].flags  = CPLUG_FLAG_PARAMETER_IS_BOOL;
    plugin->paramInfo[idx].max    = 1.0f;

    // 'utf8'
    idx                                 = get_param_index(plugin, 'utf8');
    plugin->paramValuesAudio[idx]       = 0.0f;
    plugin->paramInfo[idx].flags        = CPLUG_FLAG_PARAMETER_IS_AUTOMATABLE;
    plugin->paramInfo[idx].min          = 0.0f;
    plugin->paramInfo[idx].max          = 1.0f;
    plugin->paramInfo[idx].defaultValue = 0.0f;

    for (int i = 0; i < ARRLEN(plugin->voices); i++)
        plugin->voices[i].midi_note = -1;

    return plugin;
}
void cplug_destroyPlugin(void* ptr)
{
    CPLUG_LOG_ASSERT(ptr != NULL);
    // Free any allocated resources in your plugin here
    free(ptr);
}

/* --------------------------------------------------------------------------------------------------------
 * Busses */

uint32_t cplug_getNumInputBusses(void* ptr) { return 1; }
uint32_t cplug_getNumOutputBusses(void* ptr) { return 1; }
uint32_t cplug_getInputBusChannelCount(void* ptr, uint32_t idx) { return 2; }
uint32_t cplug_getOutputBusChannelCount(void* ptr, uint32_t idx) { return 2; }

void cplug_getInputBusName(void* ptr, uint32_t idx, char* buf, size_t buflen) { snprintf(buf, buflen, "Stereo Input"); }

void cplug_getOutputBusName(void* ptr, uint32_t idx, char* buf, size_t buflen)
{
    snprintf(buf, buflen, "Stereo Output");
}

/* --------------------------------------------------------------------------------------------------------
 * Parameters */

uint32_t cplug_getNumParameters(void* ptr) { return ARRLEN(PARAM_IDS); }
uint32_t cplug_getParameterID(void* ptr, uint32_t paramIndex) { return PARAM_IDS[paramIndex]; }

void cplug_getParameterName(void* ptr, uint32_t paramId, char* buf, size_t buflen)
{
    static const char* param_names[] = {
        "Parameter Float",
        "Parameter Int",
        "Parameter Bool",
        // https://utf8everywhere.org/
        // UTF8    = 1 byte per character
        // Приве́т  = 2 bytes
        // नमस्ते     = 3 bytes
        // שלום = 3 בייטים
        // 🐨       = 4 bytes
        "UTF8 Приве́т नमस्ते שָׁלוֹם 🐨"};
    static_assert(ARRLEN(param_names) == ARRLEN(PARAM_IDS), "Invalid length");

    uint32_t index = get_param_index(ptr, paramId);
    snprintf(buf, buflen, "%s", param_names[index]);
}

double cplug_getParameterValue(void* ptr, uint32_t paramId)
{
    const MyPlugin* plugin = (MyPlugin*)ptr;
    uint32_t        index  = get_param_index(ptr, paramId);

    double val = plugin->paramValuesAudio[index];
    if (plugin->paramInfo[index].flags & CPLUG_FLAG_PARAMETER_IS_INTEGER)
        val = round(val);
    return val;
}

double cplug_getDefaultParameterValue(void* ptr, uint32_t paramId)
{
    MyPlugin* plugin = (MyPlugin*)ptr;
    uint32_t  index  = get_param_index(ptr, paramId);
    return plugin->paramInfo[index].defaultValue;
}

void cplug_setParameterValue(void* ptr, uint32_t paramId, double value)
{
    MyPlugin* plugin = (MyPlugin*)ptr;
    uint32_t  index  = get_param_index(ptr, paramId);

    ParamInfo* info = &plugin->paramInfo[index];
    if (value < info->min)
        value = info->min;
    if (value > info->max)
        value = info->max;
    plugin->paramValuesAudio[index] = (float)value;

    // Send incoming param update to GUI
    if (plugin->gui)
    {
        int queueWritePos = cplug_atomic_load_i32(&plugin->audioToMainHead) & CPLUG_EVENT_QUEUE_MASK;

        plugin->audioToMainQueue[queueWritePos].parameter.type  = CPLUG_EVENT_PARAM_CHANGE_UPDATE;
        plugin->audioToMainQueue[queueWritePos].parameter.id    = paramId;
        plugin->audioToMainQueue[queueWritePos].parameter.value = value;

        cplug_atomic_fetch_add_i32(&plugin->audioToMainHead, 1);
        cplug_atomic_fetch_and_i32(&plugin->audioToMainHead, CPLUG_EVENT_QUEUE_MASK);
    }
}

double cplug_denormaliseParameterValue(void* ptr, uint32_t paramId, double normalised)
{
    const MyPlugin* plugin = (MyPlugin*)ptr;
    uint32_t        index  = get_param_index(ptr, paramId);

    const ParamInfo* info = &plugin->paramInfo[index];

    double denormalised = normalised * (info->max - info->min) + info->min;

    if (denormalised < info->min)
        denormalised = info->min;
    if (denormalised > info->max)
        denormalised = info->max;
    return denormalised;
}

double cplug_normaliseParameterValue(void* ptr, uint32_t paramId, double denormalised)
{
    const MyPlugin* plugin = (MyPlugin*)ptr;
    uint32_t        index  = get_param_index(ptr, paramId);

    const ParamInfo* info = &plugin->paramInfo[index];

    // If this fails, your param range is likely not initialised, causing a division by zero and producing infinity
    double normalised = (denormalised - info->min) / (info->max - info->min);
    my_assert(normalised == normalised);

    if (normalised < 0.0f)
        normalised = 0.0f;
    if (normalised > 1.0f)
        normalised = 1.0f;
    return normalised;
}

double cplug_parameterStringToValue(void* ptr, uint32_t paramId, const char* str)
{
    double          value;
    const MyPlugin* plugin = (MyPlugin*)ptr;
    uint32_t        index  = get_param_index(ptr, paramId);

    const unsigned flags = plugin->paramInfo[index].flags;

    if (flags & CPLUG_FLAG_PARAMETER_IS_INTEGER)
        value = (double)atoi(str);
    else
        value = atof(str);

    return value;
}

void cplug_parameterValueToString(void* ptr, uint32_t paramId, char* buf, size_t bufsize, double value)
{
    const MyPlugin* plugin = (MyPlugin*)ptr;

    uint32_t index = get_param_index(ptr, paramId);

    const uint32_t flags = plugin->paramInfo[index].flags;

    if (flags & CPLUG_FLAG_PARAMETER_IS_BOOL)
        value = value >= 0.5 ? 1 : 0;

    if (paramId == 'utf8')
        snprintf(buf, bufsize, "%.2f Приве́т नमस्ते שָׁלוֹם 🐨", value);
    else if (flags & (CPLUG_FLAG_PARAMETER_IS_INTEGER | CPLUG_FLAG_PARAMETER_IS_BOOL))
        snprintf(buf, bufsize, "%d", (int)value);
    else
        snprintf(buf, bufsize, "%.2f", value);
}

void cplug_getParameterRange(void* ptr, uint32_t paramId, double* min, double* max)
{
    const MyPlugin* plugin = (MyPlugin*)ptr;
    uint32_t        index  = get_param_index(ptr, paramId);

    *min = plugin->paramInfo[index].min;
    *max = plugin->paramInfo[index].max;
}

uint32_t cplug_getParameterFlags(void* ptr, uint32_t paramId)
{
    const MyPlugin* plugin = (MyPlugin*)ptr;
    uint32_t        index  = get_param_index(ptr, paramId);
    return plugin->paramInfo[index].flags;
}

/* --------------------------------------------------------------------------------------------------------
 * Audio/MIDI Processing */

uint32_t cplug_getLatencyInSamples(void* ptr) { return 0; }
uint32_t cplug_getTailInSamples(void* ptr) { return 0; }

void cplug_setSampleRateAndBlockSize(void* ptr, double sampleRate, uint32_t maxBlockSize)
{
    CPLUG_LOG_ASSERT(ptr != NULL);
    MyPlugin* plugin      = (MyPlugin*)ptr;
    plugin->sampleRate    = (float)sampleRate;
    plugin->maxBufferSize = maxBlockSize;
}

static void handleMidi(MyPlugin* plugin, const CplugEvent* event)
{
    static const uint8_t MIDI_NOTE_OFF         = 0x80;
    static const uint8_t MIDI_NOTE_ON          = 0x90;
    static const uint8_t MIDI_NOTE_PITCH_WHEEL = 0xe0;

    uint8_t status = event->midi.status & 0xf0;
    int     note   = event->midi.data1;
    // A note on with 0 velocity is a note off
    if (status == MIDI_NOTE_ON && event->midi.data2 == 0)
        status = MIDI_NOTE_OFF;

    if (status == MIDI_NOTE_ON)
    {
        // Retrigger the voice already playing this note, else take the first free one.
        // There's a voice per MIDI note, so one is always found
        int slot = -1;
        for (int i = 0; i < ARRLEN(plugin->voices); i++)
        {
            if (plugin->voices[i].midi_note == note)
            {
                slot = i;
                break;
            }
            if (slot == -1 && plugin->voices[i].midi_note == -1)
                slot = i;
        }
        my_assert(slot != -1);

        struct OscVoice* voice = &plugin->voices[slot];
        if (voice->midi_note == -1)
            voice->phase_acc = 0;
        voice->midi_note = note;
        voice->velocity  = (float)event->midi.data2 / 127.0f;
    }
    if (status == MIDI_NOTE_OFF)
    {
        for (int i = 0; i < ARRLEN(plugin->voices); i++)
            if (plugin->voices[i].midi_note == note)
                plugin->voices[i].midi_note = -1;
    }
    if ((event->midi.status & 0xf0) == MIDI_NOTE_PITCH_WHEEL)
    {
        int pb            = (int)event->midi.data1 | ((int)event->midi.data2 << 7);
        plugin->pitchBend = (float)(pb - 8192) / 8192.0f * 2.0f;
    }
}

void cplug_process(void* ptr, CplugProcessContext* ctx)
{
    DISABLE_DENORMALS

    CPLUG_LOG_ASSERT(ptr != NULL);
    CPLUG_LOG_ASSERT(ctx != NULL);

    MyPlugin* plugin = (MyPlugin*)ptr;

    // Audio thread has chance to respond to incoming GUI events before being sent to the host
    int head = cplug_atomic_load_i32(&plugin->mainToAudioHead) & CPLUG_EVENT_QUEUE_MASK;
    int tail = cplug_atomic_load_i32(&plugin->mainToAudioTail);

    while (tail != head)
    {
        CplugEvent* event = &plugin->mainToAudioQueue[tail];

        if (event->type == CPLUG_EVENT_PARAM_CHANGE_UPDATE)
        {
            uint32_t idx                  = get_param_index(ptr, event->parameter.id);
            plugin->paramValuesAudio[idx] = (float)event->parameter.value;
        }

        // Notes from the GUI are played here, not sent to the host as MIDI out
        if (event->type == CPLUG_EVENT_MIDI)
            handleMidi(plugin, event);
        else
            ctx->enqueueEvent(ctx, event, 0);

        tail++;
        tail &= CPLUG_EVENT_QUEUE_MASK;
    }
    cplug_atomic_exchange_i32(&plugin->mainToAudioTail, tail);

    // "Sample accurate" process loop
    CplugEvent event;
    uint32_t   frame = 0;
    while (ctx->dequeueEvent(ctx, &event, frame))
    {
        switch (event.type)
        {
        case CPLUG_EVENT_UNHANDLED_EVENT:
            break;
        case CPLUG_EVENT_PARAM_CHANGE_UPDATE:
        {
            cplug_setParameterValue(plugin, event.parameter.id, event.parameter.value);
            break;
        }
        case CPLUG_EVENT_MIDI:
            handleMidi(plugin, &event);
            break;
        case CPLUG_EVENT_PROCESS_AUDIO:
        {
            // If your plugin does not require sample accurate processing, use this line below to break the loop
            // frame = event.processAudio.endFrame;

            void* output = ctx->getAudioOutput(ctx, 0);
            CPLUG_LOG_ASSERT(output != NULL)

            const uint32_t endFrame = event.processAudio.endFrame;

            // Silence, then each playing voice is summed on top
            if (ctx->audioSampleType == CPLUG_AUDIO_SAMPLE_FLOAT64)
            {
                double** output64 = (double**)output;
                CPLUG_LOG_ASSERT(output64[0] != NULL);
                CPLUG_LOG_ASSERT(output64[1] != NULL);
                memset(&output64[0][frame], 0, sizeof(double) * (endFrame - frame));
                memset(&output64[1][frame], 0, sizeof(double) * (endFrame - frame));
            }
            else
            {
                float** output32 = (float**)output;
                CPLUG_LOG_ASSERT(output32[0] != NULL);
                CPLUG_LOG_ASSERT(output32[1] != NULL);
                memset(&output32[0][frame], 0, sizeof(float) * (endFrame - frame));
                memset(&output32[1][frame], 0, sizeof(float) * (endFrame - frame));
            }

            for (int v = 0; v < ARRLEN(plugin->voices); v++)
            {
                struct OscVoice* voice = &plugin->voices[v];
                if (voice->midi_note == -1)
                    continue;

                float Hz = 440.0f * exp2f(((float)voice->midi_note + plugin->pitchBend - 69.0f) * 0.0833333f);
                // Phase increment as a fraction of 2^64
                uint64_t inc   = (uint64_t)((double)Hz / plugin->sampleRate * 18446744073709551616.0);
                float    dB    = -60.0f + voice->velocity * 54; // -6dB max
                float    vol   = powf(10.0f, dB / 20.0f);
                uint64_t phase = voice->phase_acc;

                for (uint32_t f = frame; f < endFrame; f++)
                {
                    static const float mypi = 3.141592653589793f;

                    // The top 24 bits are all the precision a float has
                    float phase01 = (float)(phase >> 40) * (1.0f / 16777216.0f);
                    float sample  = vol * sinf(2 * mypi * phase01);

                    // Write the oscillator sample in the precision selected by the host
                    if (ctx->audioSampleType == CPLUG_AUDIO_SAMPLE_FLOAT64)
                    {
                        double** output64 = (double**)output;
                        for (int ch = 0; ch < 2; ch++)
                            output64[ch][f] += sample;
                    }
                    else
                    {
                        float** output32 = (float**)output;
                        for (int ch = 0; ch < 2; ch++)
                            output32[ch][f] += sample;
                    }

                    phase += inc;
                }

                voice->phase_acc = phase;
            }
            frame = endFrame;
            break;
        }
        default:
            break;
        }
    }
    RESTORE_DENORMALS
}

/* --------------------------------------------------------------------------------------------------------
 * State */

// In these methods we will use a very basic binary preset format: a flat array of param values
struct ParamState
{
    uint32_t paramId;
    float    value;
};

void cplug_saveState(void* userPlugin, const void* stateCtx, cplug_writeProc writeProc)
{
    MyPlugin* plugin = (MyPlugin*)userPlugin;

    struct ParamState state[NUM_PARAMS];
    for (int i = 0; i < NUM_PARAMS; i++)
    {
        state[i].paramId = PARAM_IDS[i];
        state[i].value   = plugin->paramValuesAudio[i];
    }
    writeProc(stateCtx, state, sizeof(state));
}

void cplug_loadState(void* userPlugin, const void* stateCtx, cplug_readProc readProc)
{
    MyPlugin* plugin = (MyPlugin*)userPlugin;

    struct ParamState state[NUM_PARAMS * 2];

    // If your plugin has added/removed parameters, requesting for more data then you actually expect may be a good idea
    int64_t bytesRead = readProc(stateCtx, state, sizeof(state));

    for (int i = 0; i < bytesRead / sizeof(state[0]); i++)
    {
        uint32_t paramIdx = get_param_index(userPlugin, state[i].paramId);
        if (paramIdx < NUM_PARAMS)
        {
            plugin->paramValuesAudio[paramIdx] = state[i].value;
            plugin->paramValuesMain[paramIdx]  = state[i].value;
            sendParamEventFromMain(plugin, CPLUG_EVENT_PARAM_CHANGE_UPDATE, state[i].paramId, state[i].value);
        }
    }
}

void sendParamEventFromMain(MyPlugin* plugin, uint32_t type, uint32_t paramId, double value)
{
    int         mainToAudioHead = cplug_atomic_load_i32(&plugin->mainToAudioHead) & CPLUG_EVENT_QUEUE_MASK;
    CplugEvent* paramEvent      = &plugin->mainToAudioQueue[mainToAudioHead];
    paramEvent->parameter.type  = type;
    paramEvent->parameter.id    = paramId;
    paramEvent->parameter.value = value;

    cplug_atomic_fetch_add_i32(&plugin->mainToAudioHead, 1);
    cplug_atomic_fetch_and_i32(&plugin->mainToAudioHead, CPLUG_EVENT_QUEUE_MASK);
}

void sendMidiEventFromMain(MyPlugin* plugin, uint8_t status, uint8_t data1, uint8_t data2)
{
    int         mainToAudioHead = cplug_atomic_load_i32(&plugin->mainToAudioHead) & CPLUG_EVENT_QUEUE_MASK;
    CplugEvent* midiEvent       = &plugin->mainToAudioQueue[mainToAudioHead];
    midiEvent->midi.type        = CPLUG_EVENT_MIDI;
    midiEvent->midi.frame       = 0;
    midiEvent->midi.bytesAsInt  = 0;
    midiEvent->midi.status      = status;
    midiEvent->midi.data1       = data1;
    midiEvent->midi.data2       = data2;

    cplug_atomic_fetch_add_i32(&plugin->mainToAudioHead, 1);
    cplug_atomic_fetch_and_i32(&plugin->mainToAudioHead, CPLUG_EVENT_QUEUE_MASK);
}

#define GUI_DEFAULT_WIDTH  640
#define GUI_DEFAULT_HEIGHT 360
#define GUI_RATIO_X        16
#define GUI_RATIO_Y        9

#ifdef __linux__
#include <xcb/xcb.h>
#endif

typedef struct MyGUI
{
    MyPlugin* plugin;
    void*     window; // HWND / NSView
#ifdef _WIN32
    char uniqueClassName[64];
#endif
#ifdef __linux__
    // Each GUI has its own connection, pumped by the host's event loop through registerFd
    xcb_connection_t* xcbConnection;
    xcb_window_t      xcbWindow;
    xcb_window_t      xcbParent; // 0 while unparented. The fd and timer are registered while parented
    xcb_gcontext_t    xcbGC;
    uint32_t          timerId;
    bool              resizing;     // Dragging the resize corner
    uint8_t           keysDown[32]; // Bit per keycode. Auto-repeats are presses of keys already down
#endif
#ifdef __EMSCRIPTEN__
    long rafId;      // The pending requestAnimationFrame, cancelled when the GUI is destroyed
    bool needRedraw; // Set by mouse drags, cleared once the frame is drawn
#endif

    uint32_t* img;
    uint32_t  width;  // img size, in physical pixels
    uint32_t  height;
    // Physical pixels per logical pixel. drawGUI and the mouse handlers work in physical pixels, and scale the GUI's
    // layout by this. Only the web build changes it from 1, to the browser's device pixel ratio
    float scale;

    bool     mouseDragging;
    uint32_t dragParamId;
    int      dragStartX;
    int      dragStartY;
    double   dragStartParamNormalised;
    double   dragCurrentParamNormalised;
} MyGUI;

void drawRect(MyGUI* gui, uint32_t left, uint32_t right, uint32_t top, uint32_t bottom, uint32_t border, uint32_t fill)
{
    CPLUG_LOG_ASSERT(gui->img != NULL);
    for (uint32_t i = top; i < bottom; i++)
    {
        for (uint32_t j = left; j < right; j++)
        {
            gui->img[i * gui->width + j] = (i == top || i == bottom - 1 || j == left || j == right - 1) ? border : fill;
        }
    }
}

static void drawGUI(MyGUI* gui)
{
    my_assert(gui->width > 0);
    my_assert(gui->height > 0);
    const uint32_t bg_col = 0xC0C0C0;
    // const uint32_t bg_col    = 0xCF00C0;
    const uint32_t param_col = 0x0C0C0C;
    // The parameter's box, 10 to 40 logical pixels on both axes
    const uint32_t lo = (uint32_t)(10 * gui->scale);
    const uint32_t hi = (uint32_t)(40 * gui->scale);
    drawRect(gui, 0, gui->width, 0, gui->height, bg_col, bg_col);
    drawRect(gui, lo, hi, lo, hi, param_col, bg_col);

    double v = gui->plugin->paramValuesMain[get_param_index(gui->plugin, 'pf32')];
    v        = cplug_normaliseParameterValue(gui->plugin, 'pf32', v);

    drawRect(gui, lo, hi, lo + (uint32_t)((hi - lo) * (1.0 - v)), hi, param_col, param_col);
}

static void handleMouseDown(MyGUI* gui, int x, int y)
{
    const int lo = (int)(10 * gui->scale);
    const int hi = (int)(40 * gui->scale);
    if (x >= lo && x < hi && y >= lo && y < hi)
    {
        gui->mouseDragging = true;
        gui->dragParamId   = 'pf32';
        gui->dragStartX    = x;
        gui->dragStartY    = y;

        double v                        = gui->plugin->paramValuesMain[get_param_index(gui->plugin, 'pf32')];
        gui->dragStartParamNormalised   = cplug_normaliseParameterValue(gui->plugin, 'pf32', v);
        gui->dragCurrentParamNormalised = gui->dragStartParamNormalised;

        sendParamEventFromMain(gui->plugin, CPLUG_EVENT_PARAM_CHANGE_BEGIN, gui->dragParamId, 0);
    }
}

static void handleMouseUp(MyGUI* gui)
{
    if (gui->mouseDragging)
    {
        gui->mouseDragging = false;
        sendParamEventFromMain(gui->plugin, CPLUG_EVENT_PARAM_CHANGE_END, gui->dragParamId, 0);
    }
}

static void handleMouseMove(MyGUI* gui, int x, int y)
{
    if (gui->mouseDragging)
    {
        // 100 logical pixels covers the whole range
        double nextValNormalised = gui->dragStartParamNormalised + (gui->dragStartY - y) * 0.01 / gui->scale;
        if (nextValNormalised < 0)
            nextValNormalised = 0;
        if (nextValNormalised > 1)
            nextValNormalised = 1;
        gui->dragCurrentParamNormalised = nextValNormalised;

        double nextValDenormalised = cplug_denormaliseParameterValue(gui->plugin, gui->dragParamId, nextValNormalised);
        uint32_t paramIdx          = get_param_index(gui->plugin, gui->dragParamId);
        gui->plugin->paramValuesMain[paramIdx] = (float)nextValDenormalised;
        sendParamEventFromMain(gui->plugin, CPLUG_EVENT_PARAM_CHANGE_UPDATE, gui->dragParamId, nextValDenormalised);
    }
}

bool tickGUI(MyGUI* gui)
{
    bool needRedraw = false;

    MyPlugin* plugin = gui->plugin;
    int       head   = cplug_atomic_load_i32(&plugin->audioToMainHead) & CPLUG_EVENT_QUEUE_MASK;
    int       tail   = cplug_atomic_load_i32(&plugin->audioToMainTail);

    needRedraw = tail != head;

    while (tail != head)
    {
        CplugEvent* event = &plugin->audioToMainQueue[tail];

        switch (event->type)
        {
        case CPLUG_EVENT_PARAM_CHANGE_UPDATE:
        {
            uint32_t idx                 = get_param_index(gui->plugin, event->parameter.id);
            plugin->paramValuesMain[idx] = (float)event->parameter.value;
            break;
        }
        default:
            break;
        }

        tail++;
        tail &= CPLUG_EVENT_QUEUE_MASK;
    }
    cplug_atomic_exchange_i32(&plugin->audioToMainTail, tail);

    return needRedraw;
}

#ifdef _WIN32
#include <windows.h>
#include <windowsx.h>

#define MY_TIMER_ID 1

LRESULT CALLBACK MyWinProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    // fprintf(stderr, "msg: %u wParam: %llu lParam: %lld\n", uMsg, wParam, lParam);

    // NOTE: Might be NULL during initialisation
    MyGUI* gui = (MyGUI*)GetWindowLongPtrA(hwnd, 0);

    switch (uMsg)
    {
    case WM_PAINT:
    {
        drawGUI(gui);
        PAINTSTRUCT paint;
        HDC         dc = BeginPaint(hwnd, &paint);

        // https://learn.microsoft.com/en-us/windows/win32/api/wingdi/ns-wingdi-bitmapinfoheader
        // By default, Windows reads bitmaps scan lines bottom up. According to the docs, changing the sign (binary) of
        // the height will cause the bitmap to be read to down.
        BITMAPINFO info = {{sizeof(BITMAPINFOHEADER), (LONG)gui->width, -((LONG)gui->height), 1, 32, BI_RGB}};

        StretchDIBits(
            dc,
            0,
            0,
            gui->width,
            gui->height,
            0,
            0,
            gui->width,
            gui->height,
            gui->img,
            &info,
            DIB_RGB_COLORS,
            SRCCOPY);
        EndPaint(hwnd, &paint);
        break;
    }
    case WM_MOUSEMOVE:
        handleMouseMove(gui, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (gui->mouseDragging)
            RedrawWindow(hwnd, 0, 0, RDW_INVALIDATE);
        break;
    case WM_LBUTTONDOWN:
        SetCapture(hwnd);
        handleMouseDown(gui, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        break;
    case WM_LBUTTONUP:
        ReleaseCapture();
        handleMouseUp(gui);
        break;
    case WM_TIMER:
        if (tickGUI(gui))
            RedrawWindow(hwnd, 0, 0, RDW_INVALIDATE);
        break;
    default:
        break;
    }

    return DefWindowProcA(hwnd, uMsg, wParam, lParam);
}

void* cplug_createGUI(CplugHostContext* ctx, void* userPlugin)
{
    // Ignore the host context in this native example window
    (void)ctx;
    MyPlugin* plugin = (MyPlugin*)userPlugin;
    MyGUI*    gui    = (MyGUI*)malloc(sizeof(MyGUI));
    memset(gui, 0, sizeof(*gui));

    gui->plugin = plugin;
    plugin->gui = gui;

    gui->width  = GUI_DEFAULT_WIDTH;
    gui->height = GUI_DEFAULT_HEIGHT;
    gui->scale  = 1;
    gui->img    = (uint32_t*)realloc(gui->img, gui->width * gui->height * sizeof(*gui->img));

    LARGE_INTEGER timenow;
    QueryPerformanceCounter(&timenow);
    sprintf_s(gui->uniqueClassName, sizeof(gui->uniqueClassName), "%s-%llx", CPLUG_PLUGIN_NAME, timenow.QuadPart);

    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_OWNDC;
    wc.lpfnWndProc   = MyWinProc;
    wc.lpszClassName = gui->uniqueClassName;
    wc.cbWndExtra    = 32; // leave space for our pointer we set
    ATOM result      = RegisterClassExA(&wc);
    my_assert(result != 0);

    gui->window = CreateWindowExA(
        0L,
        gui->uniqueClassName,
        CPLUG_PLUGIN_NAME,
        WS_CHILD | WS_CLIPSIBLINGS,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        GUI_DEFAULT_WIDTH,
        GUI_DEFAULT_HEIGHT,
        GetDesktopWindow(),
        NULL,
        NULL,
        NULL);
    my_assert(gui->window != NULL);

    SetWindowLongPtrA((HWND)gui->window, 0, (LONG_PTR)gui);

    return gui;
}

void cplug_destroyGUI(void* userGUI)
{
    MyGUI* gui       = (MyGUI*)userGUI;
    gui->plugin->gui = NULL;

    if (gui->img)
        free(gui->img);

    DestroyWindow((HWND)gui->window);
    UnregisterClassA(gui->uniqueClassName, NULL);
    free(gui);
}

void cplug_setParent(void* userGUI, void* newParent)
{
    MyGUI* gui = (MyGUI*)userGUI;

    HWND oldParent = GetParent((HWND)gui->window);
    if (oldParent)
    {
        KillTimer((HWND)gui->window, MY_TIMER_ID);
        SetParent((HWND)gui->window, NULL);
    }

    if (newParent)
    {
        // https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setparent
        HWND prev = SetParent((HWND)gui->window, (HWND)newParent);
        my_assert(prev != 0);
        memcpy(gui->plugin->paramValuesMain, gui->plugin->paramValuesAudio, sizeof(gui->plugin->paramValuesMain));

        SetTimer((HWND)gui->window, MY_TIMER_ID, 10, NULL);
    }
}

void cplug_setVisible(void* userGUI, bool visible)
{
    MyGUI* gui = (MyGUI*)userGUI;
    ShowWindow((HWND)gui->window, visible ? SW_SHOW : SW_HIDE);
}

void cplug_setScaleFactor(void* userGUI, float scale)
{
    // handle change
}
void cplug_getSize(void* userGUI, uint32_t* width, uint32_t* height)
{
    MyGUI* gui = (MyGUI*)userGUI;
    // GetWindowRect?
    *width  = gui->width;
    *height = gui->height;
}
bool cplug_setSize(void* userGUI, uint32_t width, uint32_t height)
{
    MyGUI* gui  = (MyGUI*)userGUI;
    gui->width  = width;
    gui->height = height;
    gui->img    = (uint32_t*)realloc(gui->img, width * height * sizeof(*gui->img));

    const UINT uFlags = SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOZORDER | SWP_NOMOVE;
    return SetWindowPos((HWND)gui->window, HWND_TOP, 0, 0, width, height, uFlags);
}

#elif defined(__linux__)
#include <stdlib.h>

#define MY_TIMER_PERIOD_MS     10
#define RESIZE_CORNER_SIZE     16
// Size of an xcb_put_image request without its pixels
#define PUT_IMAGE_HEADER_BYTES 24
// X keycodes are evdev codes + 8, which are physical key positions whatever the layout
#define EVDEV_KEYCODE_OFFSET   8
#define KEYBOARD_BASE_NOTE     60

#include <xcb/xcbext.h>

// The computer keyboard as one octave from C: the A-K row are the white keys and W E T Y U the black keys
static const uint8_t NOTE_EVDEV_KEYCODES[] = {
    30, // A  C
    17, // W  C#
    31, // S  D
    18, // E  D#
    32, // D  E
    33, // F  F
    20, // T  F#
    34, // G  G
    21, // Y  G#
    35, // H  A
    22, // U  A#
    36, // J  B
    37, // K  C
};

static xcb_screen_t* getScreen(MyGUI* gui) { return xcb_setup_roots_iterator(xcb_get_setup(gui->xcbConnection)).data; }

// Returns -1 for keys that aren't notes
static int getKeyNote(xcb_keycode_t keycode)
{
    for (int i = 0; i < (int)CPLUG_ARRLEN(NOTE_EVDEV_KEYCODES); i++)
        if (keycode == NOTE_EVDEV_KEYCODES[i] + EVDEV_KEYCODE_OFFSET)
            return KEYBOARD_BASE_NOTE + i;
    return -1;
}

static const char* getFocusDetailName(uint8_t detail)
{
    static const char* NAMES[] = {
        "Ancestor",
        "Virtual",
        "Inferior",
        "Nonlinear",
        "NonlinearVirtual",
        "Pointer",
        "PointerRoot",
        "None",
    };
    return detail < CPLUG_ARRLEN(NAMES) ? NAMES[detail] : "?";
}

// Without detectable auto-repeat, a held key sends release/press pairs. With it, repeats are presses only.
// xcb/xkb.h isn't always installed, so the two XKB requests are sent raw
static bool enableDetectableAutoRepeat(xcb_connection_t* connection)
{
    enum
    {
        XKB_USE_EXTENSION              = 0,
        XKB_PER_CLIENT_FLAGS           = 21,
        XKB_USE_CORE_KBD               = 0x100,
        XKB_PCF_DETECTABLE_AUTO_REPEAT = 1 << 0,
    };
    static xcb_extension_t xkbExtension = {"XKEYBOARD", 0};

    const xcb_query_extension_reply_t* extension = xcb_get_extension_data(connection, &xkbExtension);
    if (extension == NULL || !extension->present)
        return false;

    // The server ignores other XKB requests until this one
    struct
    {
        uint8_t  majorOpcode;
        uint8_t  minorOpcode;
        uint16_t length;
        uint16_t wantedMajor;
        uint16_t wantedMinor;
    } useExtension = {0, 0, 0, 1, 0};

    struct
    {
        uint8_t  majorOpcode;
        uint8_t  minorOpcode;
        uint16_t length;
        uint16_t deviceSpec;
        uint16_t pad;
        uint32_t change;
        uint32_t value;
        uint32_t ctrlsToChange;
        uint32_t autoCtrls;
        uint32_t autoCtrlValues;
    } perClientFlags = {
        0,
        0,
        0,
        XKB_USE_CORE_KBD,
        0,
        XKB_PCF_DETECTABLE_AUTO_REPEAT,
        XKB_PCF_DETECTABLE_AUTO_REPEAT,
        0,
        0,
        0,
    };

    // xcb_send_request fills in the opcodes and length
    struct iovec           part    = {&useExtension, sizeof(useExtension)};
    xcb_protocol_request_t request = {1, &xkbExtension, XKB_USE_EXTENSION, 0};
    xcb_generic_error_t*   error   = NULL;
    unsigned int           seq     = xcb_send_request(connection, XCB_REQUEST_CHECKED, &part, &request);
    uint8_t*               reply   = (uint8_t*)xcb_wait_for_reply(connection, seq, &error);
    // Byte 1 of the reply is whether the server supports the version asked for
    bool supported = reply && reply[1];
    free(reply);
    free(error);
    if (!supported)
        return false;

    part.iov_base  = &perClientFlags;
    part.iov_len   = sizeof(perClientFlags);
    request.opcode = XKB_PER_CLIENT_FLAGS;
    error          = NULL;
    seq            = xcb_send_request(connection, XCB_REQUEST_CHECKED, &part, &request);
    reply          = (uint8_t*)xcb_wait_for_reply(connection, seq, &error);
    // After the 8 byte header and the 'supported' flags come the flags now set
    uint32_t value = 0;
    if (reply)
        memcpy(&value, reply + 12, sizeof(value));
    free(reply);
    free(error);
    return (value & XKB_PCF_DETECTABLE_AUTO_REPEAT) != 0;
}

static bool isKeyDown(MyGUI* gui, xcb_keycode_t keycode) { return gui->keysDown[keycode / 8] & (1 << (keycode % 8)); }

static void handleKeyRelease(MyGUI* gui, xcb_keycode_t keycode)
{
    gui->keysDown[keycode / 8] &= ~(1 << (keycode % 8));
    int note                    = getKeyNote(keycode);
    if (note >= 0)
        sendMidiEventFromMain(gui->plugin, 0x80, note, 0);
}

static void presentGUI(MyGUI* gui)
{
    drawGUI(gui);

    // A request can't be longer than the server's limit, so large images are sent in bands of rows
    const uint32_t rowBytes = gui->width * sizeof(*gui->img);
    const uint32_t maxBytes = xcb_get_maximum_request_length(gui->xcbConnection) * 4 - PUT_IMAGE_HEADER_BYTES;
    const uint32_t maxRows  = maxBytes / rowBytes;
    const uint8_t  depth    = getScreen(gui)->root_depth;
    for (uint32_t y = 0; y < gui->height; y += maxRows)
    {
        uint32_t rows = gui->height - y < maxRows ? gui->height - y : maxRows;
        xcb_put_image(
            gui->xcbConnection,
            XCB_IMAGE_FORMAT_Z_PIXMAP,
            gui->xcbWindow,
            gui->xcbGC,
            gui->width,
            rows,
            0,
            y,
            0,
            depth,
            rows * rowBytes,
            (const uint8_t*)(gui->img + y * gui->width));
    }
    xcb_flush(gui->xcbConnection);
}

static void pumpEvents(MyGUI* gui)
{
    bool                 needRedraw  = false;
    bool                 needResize  = false;
    uint32_t             resizeWidth = 0, resizeHeight = 0;
    xcb_generic_event_t* event;
    while ((event = xcb_poll_for_event(gui->xcbConnection)))
    {
        switch (event->response_type & ~0x80)
        {
        case XCB_EXPOSE:
            needRedraw = true;
            break;
        // The server grabs the pointer between a press and its release, so a drag keeps reporting outside the window
        case XCB_BUTTON_PRESS:
        {
            xcb_button_press_event_t* press = (xcb_button_press_event_t*)event;
            if (press->detail != XCB_BUTTON_INDEX_1)
                break;
            // Keys go to the window under the pointer only while it's inside the focused window, so take focus
            xcb_set_input_focus(gui->xcbConnection, XCB_INPUT_FOCUS_PARENT, gui->xcbWindow, press->time);
            xcb_flush(gui->xcbConnection);
            // Hosts on Linux leave resizing to the plugin, so an invisible corner in the bottom right asks for new
            // sizes
            if (press->event_x >= (int)gui->width - RESIZE_CORNER_SIZE &&
                press->event_y >= (int)gui->height - RESIZE_CORNER_SIZE)
                gui->resizing = true;
            else
                handleMouseDown(gui, press->event_x, press->event_y);
            break;
        }
        case XCB_BUTTON_RELEASE:
        {
            xcb_button_release_event_t* release = (xcb_button_release_event_t*)event;
            if (release->detail == XCB_BUTTON_INDEX_1)
            {
                gui->resizing = false;
                handleMouseUp(gui);
            }
            break;
        }
        case XCB_MOTION_NOTIFY:
        {
            xcb_motion_notify_event_t* motion = (xcb_motion_notify_event_t*)event;
            if (gui->resizing)
            {
                // The window's top left doesn't move, so the pointer's position is the size it wants
                needResize   = true;
                resizeWidth  = motion->event_x > 0 ? motion->event_x : 0;
                resizeHeight = motion->event_y > 0 ? motion->event_y : 0;
                break;
            }
            handleMouseMove(gui, motion->event_x, motion->event_y);
            if (gui->mouseDragging)
                needRedraw = true;
            break;
        }
        case XCB_KEY_PRESS:
        {
            xcb_key_press_event_t* key = (xcb_key_press_event_t*)event;
            if (isKeyDown(gui, key->detail))
            {
                cplug_log("KeyRepeat keycode %u state 0x%x", key->detail, key->state);
                break;
            }
            cplug_log("KeyPress keycode %u state 0x%x", key->detail, key->state);
            gui->keysDown[key->detail / 8] |= 1 << (key->detail % 8);
            int note                        = getKeyNote(key->detail);
            if (note >= 0)
                sendMidiEventFromMain(gui->plugin, 0x90, note, 100);
            break;
        }
        case XCB_KEY_RELEASE:
        {
            xcb_key_release_event_t* key = (xcb_key_release_event_t*)event;
            cplug_log("KeyRelease keycode %u state 0x%x", key->detail, key->state);
            handleKeyRelease(gui, key->detail);
            break;
        }
        case XCB_FOCUS_IN:
        {
            xcb_focus_in_event_t* focus = (xcb_focus_in_event_t*)event;
            cplug_log("FocusIn detail %s mode %u", getFocusDetailName(focus->detail), focus->mode);
            break;
        }
        case XCB_FOCUS_OUT:
        {
            xcb_focus_out_event_t* focus = (xcb_focus_out_event_t*)event;
            cplug_log("FocusOut detail %s mode %u", getFocusDetailName(focus->detail), focus->mode);
            // Releases while unfocused go elsewhere, so let go of everything now instead of leaving notes stuck
            for (int keycode = 0; keycode < (int)CPLUG_ARRLEN(gui->keysDown) * 8; keycode++)
                if (isKeyDown(gui, keycode))
                    handleKeyRelease(gui, keycode);
            break;
        }
        default:
            break;
        }
        free(event);
    }
    // Each request is a round trip through the host, so only the last motion in a batch asks for a size
    if (needResize)
    {
        cplug_checkSize(gui, &resizeWidth, &resizeHeight);
        if (resizeWidth != gui->width || resizeHeight != gui->height)
        {
            CplugHostContext* host = gui->plugin->hostContext;
            host->requestResize(host, resizeWidth, resizeHeight);
        }
    }
    if (needRedraw)
        presentGUI(gui);
}

void* cplug_createGUI(CplugHostContext* ctx, void* userPlugin)
{
    MyPlugin* plugin = (MyPlugin*)userPlugin;
    MyGUI*    gui    = (MyGUI*)malloc(sizeof(MyGUI));
    memset(gui, 0, sizeof(*gui));

    gui->xcbConnection = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(gui->xcbConnection))
    {
        fprintf(stderr, "Failed connecting to the X server\n");
        xcb_disconnect(gui->xcbConnection);
        free(gui);
        return NULL;
    }

    gui->plugin = plugin;
    plugin->gui = gui;

    // Per connection, so it doesn't change the host's own key handling
    if (!enableDetectableAutoRepeat(gui->xcbConnection))
        cplug_log("Detectable auto-repeat unsupported. Held keys will send release/press pairs");

    gui->width  = GUI_DEFAULT_WIDTH;
    gui->height = GUI_DEFAULT_HEIGHT;
    gui->scale  = 1;
    gui->img    = (uint32_t*)realloc(gui->img, gui->width * gui->height * sizeof(*gui->img));

    // Created under the root window and reparented in cplug_setParent, like the Windows example uses the desktop
    // The visual is explicit because the host's window may not use the root's, which means a colormap and border too
    xcb_screen_t*  screen    = getScreen(gui);
    const uint32_t valueMask = XCB_CW_BORDER_PIXEL | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP;
    const uint32_t eventMask = XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE |
                               XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE |
                               XCB_EVENT_MASK_FOCUS_CHANGE;
    const uint32_t valueList[] = {0, eventMask, screen->default_colormap};

    gui->xcbWindow = xcb_generate_id(gui->xcbConnection);
    xcb_create_window(
        gui->xcbConnection,
        screen->root_depth,
        gui->xcbWindow,
        screen->root,
        0,
        0,
        gui->width,
        gui->height,
        0,
        XCB_WINDOW_CLASS_INPUT_OUTPUT,
        screen->root_visual,
        valueMask,
        valueList);

    gui->xcbGC = xcb_generate_id(gui->xcbConnection);
    xcb_create_gc(gui->xcbConnection, gui->xcbGC, gui->xcbWindow, 0, NULL);
    xcb_flush(gui->xcbConnection);

    return gui;
}

void cplug_destroyGUI(void* userGUI)
{
    MyGUI* gui = (MyGUI*)userGUI;
    // Unregister the fd and timer if the host skipped setParent(NULL)
    if (gui->xcbParent)
        cplug_setParent(gui, NULL);
    gui->plugin->gui = NULL;

    if (gui->img)
        free(gui->img);

    xcb_free_gc(gui->xcbConnection, gui->xcbGC);
    xcb_destroy_window(gui->xcbConnection, gui->xcbWindow);
    xcb_disconnect(gui->xcbConnection);
    free(gui);
}

void cplug_setParent(void* userGUI, void* newParent)
{
    MyGUI*            gui  = (MyGUI*)userGUI;
    CplugHostContext* host = gui->plugin->hostContext;

    if (gui->xcbParent)
    {
        host->unregisterTimer(host, gui->timerId);
        host->unregisterFd(host, xcb_get_file_descriptor(gui->xcbConnection));
        // Unmapped first so the window manager doesn't take it as a new top-level window
        xcb_unmap_window(gui->xcbConnection, gui->xcbWindow);
        xcb_reparent_window(gui->xcbConnection, gui->xcbWindow, getScreen(gui)->root, 0, 0);
        gui->xcbParent = 0;
    }

    if (newParent)
    {
        // CLAP & VST3 pass the X11 window ID in the pointer
        gui->xcbParent = (xcb_window_t)(uintptr_t)newParent;
        xcb_reparent_window(gui->xcbConnection, gui->xcbWindow, gui->xcbParent, 0, 0);
        memcpy(gui->plugin->paramValuesMain, gui->plugin->paramValuesAudio, sizeof(gui->plugin->paramValuesMain));

        bool ok = host->registerFd(host, xcb_get_file_descriptor(gui->xcbConnection), CPLUG_FD_READ);
        my_assert(ok);
        ok = host->registerTimer(host, MY_TIMER_PERIOD_MS, &gui->timerId);
        my_assert(ok);
    }
    xcb_flush(gui->xcbConnection);
}

void cplug_setVisible(void* userGUI, bool visible)
{
    MyGUI* gui = (MyGUI*)userGUI;
    if (visible)
        xcb_map_window(gui->xcbConnection, gui->xcbWindow);
    else
        xcb_unmap_window(gui->xcbConnection, gui->xcbWindow);
    xcb_flush(gui->xcbConnection);
}

void cplug_setScaleFactor(void* userGUI, float scale)
{
    // handle change
}
void cplug_getSize(void* userGUI, uint32_t* width, uint32_t* height)
{
    MyGUI* gui = (MyGUI*)userGUI;
    *width     = gui->width;
    *height    = gui->height;
}
bool cplug_setSize(void* userGUI, uint32_t width, uint32_t height)
{
    MyGUI* gui  = (MyGUI*)userGUI;
    gui->width  = width;
    gui->height = height;
    gui->img    = (uint32_t*)realloc(gui->img, width * height * sizeof(*gui->img));

    const uint32_t size[] = {width, height};
    xcb_configure_window(gui->xcbConnection, gui->xcbWindow, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
    // A resize discards the window's contents, so draw now instead of showing garbage until the Expose arrives
    presentGUI(gui);
    return true;
}

void cplug_onTimer(void* userPlugin, uint32_t timerId)
{
    MyGUI* gui = (MyGUI*)((MyPlugin*)userPlugin)->gui;
    if (gui == NULL || timerId != gui->timerId)
        return;
    // Replies read by other calls can leave events in XCB's queue without the fd becoming readable
    pumpEvents(gui);
    if (tickGUI(gui))
        presentGUI(gui);
}

void cplug_onFd(void* userPlugin, int fd, uint32_t flags)
{
    MyGUI* gui = (MyGUI*)((MyPlugin*)userPlugin)->gui;
    if (gui == NULL || fd != xcb_get_file_descriptor(gui->xcbConnection))
        return;
    pumpEvents(gui);
}

#elif defined(__EMSCRIPTEN__)
#include <emscripten.h>
#include <emscripten/html5.h>
#include <stdlib.h>

// The GUI draws into this canvas, which Emscripten's default shell page creates. There's no parent window on the web,
// so the GUI owns the canvas. It fills the width of the canvas's parent element and scales by the device pixel ratio
#define CANVAS_SELECTOR "#canvas"

// clang-format off
// The width the GUI should fill, in CSS pixels
EM_JS(double, example_get_parent_width, (const char* selector), {
    const canvas = document.querySelector(UTF8ToString(selector));
    return canvas.parentElement.clientWidth;
});

// Copies img to the canvas. img is 0x00RRGGBB, which is B, G, R, 0 in memory. ImageData wants R, G, B, A.
// HEAPU8 is read on every call, never kept: memory growth replaces the buffer and detaches any old view
EM_JS(void, example_present, (const char* selector, const uint32_t* img, int width, int height), {
    const canvas = document.querySelector(UTF8ToString(selector));
    const ctx2d  = canvas.getContext("2d");
    if (!canvas.exampleImage || canvas.exampleImage.width != width || canvas.exampleImage.height != height)
        canvas.exampleImage = ctx2d.createImageData(width, height);
    const dst = canvas.exampleImage.data;
    const src = HEAPU8.subarray(img, img + width * height * 4);
    for (let i = 0; i < dst.length; i += 4)
    {
        dst[i]     = src[i + 2];
        dst[i + 1] = src[i + 1];
        dst[i + 2] = src[i];
        dst[i + 3] = 255;
    }
    ctx2d.putImageData(canvas.exampleImage, 0, 0);
});

// Left button only, like the Win32 GUI. Pointer capture keeps a drag going when the mouse leaves the canvas, like
// SetCapture on Windows. type: 0 down, 1 up, 2 move. Positions are in CSS pixels from the canvas's top left
EM_JS(void, example_set_pointer_listeners, (const char* selector, void* gui, int on), {
    const canvas = document.querySelector(UTF8ToString(selector));
    if (canvas.exampleListeners)
    {
        for (const [ name, fn ] of canvas.exampleListeners)
            canvas.removeEventListener(name, fn);
        canvas.exampleListeners = null;
    }
    if (!on)
        return;

    const send = (type, e) => {
        const r = canvas.getBoundingClientRect();
        _example_on_pointer(gui, type, e.clientX - r.left, e.clientY - r.top);
    };
    const listeners = [
        [
            "pointerdown",
            (e) => {
                if (!e.isPrimary || e.button != 0)
                    return;
                canvas.setPointerCapture(e.pointerId);
                // No text selection while dragging
                e.preventDefault();
                send(0, e);
            }
        ],
        [ "pointermove", (e) => { if (e.isPrimary) send(2, e); } ],
        [ "pointerup", (e) => { if (e.isPrimary && e.button == 0) send(1, e); } ],
        // The browser took the pointer, eg. a touch turned into a scroll
        [ "pointercancel", (e) => { if (e.isPrimary) send(1, e); } ],
    ];
    for (const [ name, fn ] of listeners)
        canvas.addEventListener(name, fn);
    canvas.exampleListeners = listeners;
    // Touches drag the parameter instead of scrolling the page
    canvas.style.touchAction = "none";
});
// clang-format on

EMSCRIPTEN_KEEPALIVE void example_on_pointer(MyGUI* gui, int type, double x, double y)
{
    // CSS pixels to physical pixels, which the mouse handlers work in
    int px = (int)(x * gui->scale);
    int py = (int)(y * gui->scale);
    if (type == 0)
    {
        handleMouseDown(gui, px, py);
    }
    else if (type == 1)
    {
        handleMouseUp(gui);
    }
    else
    {
        handleMouseMove(gui, px, py);
        if (gui->mouseDragging)
            gui->needRedraw = true;
    }
}

// Runs before each browser repaint, like the Win32 GUI's timer and WM_PAINT
static EM_BOOL example_frame(double time, void* userData)
{
    MyGUI* gui = (MyGUI*)userData;

    // Size. Follows the parent's width, the 16:9 ratio and the device pixel ratio, which changes with browser zoom
    // and when the window moves to another monitor
    {
        double   parentWidth = example_get_parent_width(CANVAS_SELECTOR);
        double   dpr         = emscripten_get_device_pixel_ratio();
        uint32_t cssWidth    = (uint32_t)parentWidth;
        uint32_t cssHeight   = cssWidth * GUI_RATIO_Y / GUI_RATIO_X;
        cplug_checkSize(gui, &cssWidth, &cssHeight);

        uint32_t width  = (uint32_t)(cssWidth * dpr + 0.5);
        uint32_t height = (uint32_t)(cssHeight * dpr + 0.5);
        if (width != gui->width || height != gui->height || (float)dpr != gui->scale)
        {
            gui->width  = width;
            gui->height = height;
            gui->scale  = (float)dpr;
            gui->img    = (uint32_t*)realloc(gui->img, width * height * sizeof(*gui->img));
            emscripten_set_canvas_element_size(CANVAS_SELECTOR, (int)width, (int)height);
            emscripten_set_element_css_size(CANVAS_SELECTOR, cssWidth, cssHeight);
            gui->needRedraw = true;
        }
    }

    bool paramsChanged = tickGUI(gui);
    if (paramsChanged || gui->needRedraw)
    {
        drawGUI(gui);
        example_present(CANVAS_SELECTOR, gui->img, (int)gui->width, (int)gui->height);
        gui->needRedraw = false;
    }

    gui->rafId = emscripten_request_animation_frame(example_frame, gui);
    return EM_FALSE;
}

void* cplug_createGUI(CplugHostContext* ctx, void* userPlugin)
{
    (void)ctx;
    MyPlugin* plugin = (MyPlugin*)userPlugin;
    MyGUI*    gui    = (MyGUI*)malloc(sizeof(MyGUI));
    memset(gui, 0, sizeof(*gui));

    gui->plugin = plugin;
    plugin->gui = gui;
    // Native GUIs take the audio thread's values when they're parented. There's no parent on the web
    memcpy(plugin->paramValuesMain, plugin->paramValuesAudio, sizeof(plugin->paramValuesMain));

    // The first frame sizes the GUI, allocates img and draws
    gui->scale = 1;
    example_set_pointer_listeners(CANVAS_SELECTOR, gui, 1);
    gui->rafId = emscripten_request_animation_frame(example_frame, gui);
    return gui;
}

void cplug_destroyGUI(void* userGUI)
{
    MyGUI* gui       = (MyGUI*)userGUI;
    gui->plugin->gui = NULL;

    emscripten_cancel_animation_frame(gui->rafId);
    example_set_pointer_listeners(CANVAS_SELECTOR, NULL, 0);
    if (gui->img)
        free(gui->img);
    free(gui);
}

// The GUI owns the canvas, so there's nothing to parent or show
void cplug_setParent(void* userGUI, void* newParent) {}
void cplug_setVisible(void* userGUI, bool visible) {}
// The scale is the browser's device pixel ratio, read every frame
void cplug_setScaleFactor(void* userGUI, float scale) {}

void cplug_getSize(void* userGUI, uint32_t* width, uint32_t* height)
{
    MyGUI* gui = (MyGUI*)userGUI;
    *width     = gui->width;
    *height    = gui->height;
}

// The size follows the page, so requests are refused
bool cplug_setSize(void* userGUI, uint32_t width, uint32_t height) { return false; }

#endif // _WIN32

void cplug_checkSize(void* userGUI, uint32_t* width, uint32_t* height)
{
    if (*width < (GUI_RATIO_X * 10))
        *width = (GUI_RATIO_X * 10);
    if (*height < (GUI_RATIO_Y * 10))
        *height = (GUI_RATIO_Y * 10);

    // This preserves the aspect ratio when resizing from a corner, or expanding horizontally/vertically.
    // Shrinking the window from the edge doesn't work, and I'm currently not sure how to disable resizing from the edge
    // Win/macOS aren't very helpful at letting you know which edge/corner the user is pulling from.
    // Some people wanting to preserve aspect ratio will disable resizing the window and add a widget in the corner
    // The user of this library is left to implement their own strategy
    uint32_t numX = *width / GUI_RATIO_X;
    uint32_t numY = *height / GUI_RATIO_Y;
    uint32_t num  = numX > numY ? numX : numY;
    *width        = num * GUI_RATIO_X;
    *height       = num * GUI_RATIO_Y;
}
