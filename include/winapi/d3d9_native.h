#ifndef WINAPI_D3D9_NATIVE_H_
#define WINAPI_D3D9_NATIVE_H_

// Direct calls into the Direct3D 9 device and the D3DX effects for native game code: the same methods the guest
// reaches through its vtables (d3d9.cpp, d3dx9.cpp), taking the guest COM pointer of the object and host pointers
// for the data. The guest's own calls to these methods run through the same functions.
//
// A capture records the calls in order (method, object, arguments, pointed-to data, result). In replay mode each
// call is compared with the next recorded one instead of running, and returns the recorded result; guest calls
// made through callGuest are replayed the same way, with the CPU state the recorded call returned.
//
// A deferral window (deferBegin) queues the calls one guest thread makes, with their pointed-to data copied, and
// returns the result the call's arguments give at once (Begin stores its pass count at once); the queue runs in order
// on the queue thread, or on the calling thread at the next drain. Every other access of the Direct3D and effect objects drains the queue first
// (drain(): the D3D9 and effect methods the guest calls, the D3DX effect creation, native callers of the device), so
// the calls run in the order they were made and the frame records them at the same place.

#include <x86.h>
#include <winapi/types.h>

#include <cstring>
#include <vector>

namespace win32
{

class WinApplication;

}

namespace win32 { namespace d3d9 { namespace bridge
{

using x86::reg32;

// debug_frame_dump=on (development): true while the frame being recorded is written to the log draw by draw.
bool dumpingFrame();
// Game thread: the frames opened from now on draw the motion blur enhanced (Device::motionBlurQuad) or as the PC
// does.
void setMotionBlurEnhanced(bool on);
// Game thread: the frames opened from now on multisample with 1 (off), 2 or 4 samples (Device::applyMsaa).
void setMsaaSamples(uint32_t samples);
// Game thread: sets the target frame rate cap (30, 60, 90 or 120 fps).
void setFrameRate(uint32_t fps);

// ---- IDirect3DDevice9 ----

HRESULT setTransform(WinApplication* app, x86::CPU& cpu, reg32 device, DWORD state, const float* matrix);
HRESULT setMaterial(WinApplication* app, x86::CPU& cpu, reg32 device, const DWORD* material);
HRESULT setLight(WinApplication* app, x86::CPU& cpu, reg32 device, DWORD index, const DWORD* light);
HRESULT lightEnable(WinApplication* app, x86::CPU& cpu, reg32 device, DWORD index, BOOL enable);
HRESULT setRenderState(WinApplication* app, x86::CPU& cpu, reg32 device, DWORD state, DWORD value);
HRESULT setTextureStageState(WinApplication* app, x86::CPU& cpu, reg32 device, DWORD stage, DWORD type, DWORD value);
HRESULT setSamplerState(WinApplication* app, x86::CPU& cpu, reg32 device, DWORD sampler, DWORD type, DWORD value);
HRESULT setTexture(WinApplication* app, x86::CPU& cpu, reg32 device, DWORD stage, reg32 texture);
HRESULT setVertexDeclaration(WinApplication* app, x86::CPU& cpu, reg32 device, reg32 declaration);
HRESULT setStreamSource(WinApplication* app, x86::CPU& cpu, reg32 device, UINT stream, reg32 buffer, UINT offset,
                        UINT stride);
HRESULT setIndices(WinApplication* app, x86::CPU& cpu, reg32 device, reg32 buffer);
HRESULT drawIndexedPrimitive(WinApplication* app, x86::CPU& cpu, reg32 device, DWORD type, LONG baseVertex,
                             UINT minIndex, UINT vertices, UINT startIndex, UINT count);
// data: the vertices in host memory (a capture records them by value).
HRESULT drawPrimitiveUP(WinApplication* app, x86::CPU& cpu, reg32 device, DWORD type, UINT count, const void* data,
                        UINT stride);
// Not recorded by a capture: SetFVF, BeginScene, EndScene and, unless the capture asks for it
// (Capture::frameVertices), an indexed draw whose vertices (bytes of data) go to frame memory
// (Device::drawIndexedFrameVertices).
HRESULT setViewport(WinApplication* app, x86::CPU& cpu, reg32 device, const DWORD* viewport);
HRESULT setFVF(WinApplication* app, x86::CPU& cpu, reg32 device, DWORD fvf);
HRESULT clear(WinApplication* app, x86::CPU& cpu, reg32 device, DWORD count, const DWORD* rects, DWORD flags,
              DWORD color, float z, DWORD stencil);
HRESULT beginScene(WinApplication* app, x86::CPU& cpu, reg32 device);
HRESULT endScene(WinApplication* app, x86::CPU& cpu, reg32 device);
HRESULT setRenderTarget(WinApplication* app, x86::CPU& cpu, reg32 device, DWORD index, reg32 surface);
HRESULT setDepthStencilSurface(WinApplication* app, x86::CPU& cpu, reg32 device, reg32 surface);
HRESULT drawFrameVertices(WinApplication* app, x86::CPU& cpu, reg32 device, DWORD type, UINT minIndex, UINT vertices,
                          UINT startIndex, UINT count, const void* data, uint32_t bytes);
HRESULT present(WinApplication* app, x86::CPU& cpu, reg32 device, const void* source, const void* dest, reg32 window,
                reg32 dirtyRegion);
// Effect Pass, then DrawIndexedPrimitive; the draw's result. Inside a window one queued record.
HRESULT passDrawIndexed(WinApplication* app, x86::CPU& cpu, reg32 effect, UINT pass, reg32 device, DWORD type,
                        LONG baseVertex, UINT minIndex, UINT vertices, UINT startIndex, UINT count);

class CallGroup;
// The group whose record in the queue is open (CallGroup::queue closes it).
extern CallGroup* g_openGroup;

// Objects that only bindings hold (countBoundOnly). Game thread.
extern uint32_t g_boundOnly;
extern bool g_skipNullHandle;
// With g_boundOnly != 0: false when a call that sets the binding slot slot (null: none) to the object next has to run
// at once: the slot holds an object only bindings hold, or next is one. Game thread.
bool bindingQueuesSlow(const void* slot, reg32 next);
inline bool bindingQueues(const void* slot, reg32 next)
{
    return __builtin_expect(g_boundOnly == 0, 1) || bindingQueuesSlow(slot, next);
}
// The same for SetTexture of the window's device and for effect SetTexture.
bool textureQueuesSlow(DWORD stage, reg32 texture);
bool effectTextureQueuesSlow(reg32 effect, reg32 handle, reg32 texture);

// Device and effect calls in order: inside a window collected and queued as one record (queue(), or when a call has
// to be made at once), returning D3D_OK; else made at once, returning their results. The entries are written into
// a record reserved in the queue; another record, a publish or a drain closes it first.
class CallGroup
{
    static const HRESULT D3D_OK = 0;

public:
    CallGroup(WinApplication* app, x86::CPU& cpu);
    ~CallGroup() { queue(); }

    HRESULT setInt(reg32 effect, reg32 handle, x86::sreg32 value)
    {
        if (uint32_t* e = effectEntry(KindInt, effect, handle, 1))
        {
            e[0] = reg32(value);
            return D3D_OK;
        }
        return effectSetIntAtOnce(effect, handle, value);
    }
    HRESULT setFloat(reg32 effect, reg32 handle, float value)
    {
        if (__builtin_expect(!handle && g_skipNullHandle, 0))
            return HRESULT(0x8876086c);
        if (uint32_t* e = effectEntry(KindFloat, effect, handle, 1))
        {
            memcpy(e, &value, 4);
            return D3D_OK;
        }
        return effectSetFloatAtOnce(effect, handle, value);
    }
    HRESULT setVector(reg32 effect, reg32 handle, const float* vector)
    {
        if (__builtin_expect((!handle || !vector) && g_skipNullHandle, 0))
            return HRESULT(0x8876086c);
        if (uint32_t* e = vector ? effectEntry(KindVector, effect, handle, 4) : nullptr)
        {
            memcpy(e, vector, 16);
            return D3D_OK;
        }
        return effectSetVectorAtOnce(effect, handle, vector);
    }
    HRESULT setVectorArray(reg32 effect, reg32 handle, const float* vectors, UINT count)
    {
        if (uint32_t* e = vectors && count <= 64 ? effectEntry(KindVectorArray, effect, handle, count * 4) : nullptr)
        {
            memcpy(e, vectors, count * 16);
            return D3D_OK;
        }
        return effectSetVectorArrayAtOnce(effect, handle, vectors, count);
    }
    HRESULT setMatrix(reg32 effect, reg32 handle, const float* matrix)
    {
        if (uint32_t* e = matrix ? effectEntry(KindMatrix, effect, handle, 16) : nullptr)
        {
            memcpy(e, matrix, 64);
            return D3D_OK;
        }
        return effectSetMatrixAtOnce(effect, handle, matrix);
    }
    // effectSetMatrixProduct.
    HRESULT setMatrixProduct(reg32 effect, reg32 handle, const float* a, const float* b, const float* c)
    {
        if (uint32_t* e = effectEntry(KindProduct, effect, handle, c ? 49 : 33))
        {
            e[0] = m_fpscr;
            memcpy(e + 1, a, 64);
            memcpy(e + 17, b, 64);
            if (c)
                memcpy(e + 33, c, 64);
            return D3D_OK;
        }
        return effectSetMatrixProductAtOnce(effect, handle, a, b, c);
    }
    HRESULT setEffectTexture(reg32 effect, reg32 handle, reg32 texture)
    {
        if (uint32_t* e = __builtin_expect(g_boundOnly == 0, 1) || effectTextureQueuesSlow(effect, handle, texture)
                          ? effectEntry(KindEffectTexture, effect, handle, 1) : nullptr)
        {
            e[0] = texture;
            return D3D_OK;
        }
        return effectSetTextureAtOnce(effect, handle, texture);
    }
    HRESULT setRenderState(reg32 device, DWORD state, DWORD value)
    {
        if (uint32_t* e = device == m_device ? entry(KindRenderState, device, state, 1) : nullptr)
        {
            e[0] = value;
            return D3D_OK;
        }
        return setRenderStateAtOnce(device, state, value);
    }
    HRESULT setTexture(reg32 device, DWORD stage, reg32 texture)
    {
        if (uint32_t* e = device == m_device && (__builtin_expect(g_boundOnly == 0, 1)
                                                 || textureQueuesSlow(stage, texture))
                          ? entry(KindDeviceTexture, device, stage, 1) : nullptr)
        {
            e[0] = texture;
            return D3D_OK;
        }
        return setTextureAtOnce(device, stage, texture);
    }
    HRESULT setTransform(reg32 device, DWORD state, const float* matrix)
    {
        if (uint32_t* e = device == m_device && matrix ? entry(KindTransform, device, state, 16) : nullptr)
        {
            memcpy(e, matrix, 64);
            return D3D_OK;
        }
        return setTransformAtOnce(device, state, matrix);
    }
    // Queues the collected calls as one record.
    void queue();

    // Entries: kind | data words << 8, the effect or device, the handle, state or stage, the data.
    enum Kind : uint32_t
    {
        KindInt, KindFloat, KindVector, KindVectorArray, KindMatrix, KindProduct, KindEffectTexture, KindRenderState,
        KindDeviceTexture, KindTransform
    };
    enum { ReserveWords = 128 };

private:
    uint32_t* entry(Kind kind, reg32 target, reg32 index, uint32_t words)
    {
        if (__builtin_expect(!m_queued, 0))
            return nullptr;
        if (__builtin_expect(m_size + 3 + words > m_capacity, 0))
            open(3 + words);
        uint32_t* e = m_ring + m_size;
        e[0] = kind | words << 8;
        e[1] = target;
        e[2] = index;
        m_size += 3 + words;
        ++m_count;
        return e + 3;
    }
    // Closes the open record and reserves one of at least words payload words.
    void open(uint32_t words);
    uint32_t* effectEntry(Kind kind, reg32 effect, reg32 handle, uint32_t words)
    {
        return handle < 0x10000 ? entry(kind, effect, handle, words) : nullptr;
    }
    HRESULT effectSetIntAtOnce(reg32 effect, reg32 handle, x86::sreg32 value);
    HRESULT effectSetFloatAtOnce(reg32 effect, reg32 handle, float value);
    HRESULT effectSetVectorAtOnce(reg32 effect, reg32 handle, const float* vector);
    HRESULT effectSetVectorArrayAtOnce(reg32 effect, reg32 handle, const float* vectors, UINT count);
    HRESULT effectSetMatrixAtOnce(reg32 effect, reg32 handle, const float* matrix);
    HRESULT effectSetMatrixProductAtOnce(reg32 effect, reg32 handle, const float* a, const float* b, const float* c);
    HRESULT effectSetTextureAtOnce(reg32 effect, reg32 handle, reg32 texture);
    HRESULT setRenderStateAtOnce(reg32 device, DWORD state, DWORD value);
    HRESULT setTextureAtOnce(reg32 device, DWORD stage, reg32 texture);
    HRESULT setTransformAtOnce(reg32 device, DWORD state, const float* matrix);

    WinApplication* m_app;
    x86::CPU& m_cpu;
    bool m_queued;          // inside a window of this CPU
    reg32 m_device;         // the window's device
    uint32_t m_fpscr;
    uint32_t m_size = 0;
    uint32_t m_count = 0;   // entries
    uint32_t* m_ring = nullptr;     // payload of the reserved record
    uint32_t m_capacity = 0;        // its words
};

// ---- ID3DXEffect ----

HRESULT effectSetInt(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, x86::sreg32 value);
HRESULT effectSetFloat(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, float value);
HRESULT effectSetVector(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, const float* vector);
HRESULT effectSetVectorArray(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, const float* vectors,
                             UINT count);
HRESULT effectSetMatrix(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, const float* matrix);
HRESULT effectSetMatrixArray(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, const float* matrices,
                             UINT count);
// SetMatrix of a * b (* c when c is not null), multiplied as matrixMultiply does. Outside a capture the product is
// recorded unmultiplied and the render thread multiplies it with the caller's FPSCR (the same floats); under a
// capture it is multiplied here and recorded as a SetMatrix.
HRESULT effectSetMatrixProduct(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, const float* a,
                               const float* b, const float* c);
HRESULT effectSetTexture(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, reg32 texture);
HRESULT effectBegin(WinApplication* app, x86::CPU& cpu, reg32 effect, UINT* passes, DWORD flags);
HRESULT effectPass(WinApplication* app, x86::CPU& cpu, reg32 effect, UINT pass);
HRESULT effectEnd(WinApplication* app, x86::CPU& cpu, reg32 effect);

// ---- Guest code ----

// Calls the guest function at address with cpu (esp at the return address slot), as a call instruction of the
// guest does.
void callGuest(WinApplication* app, x86::CPU& cpu, reg32 address);
// Runs run as the function at address (cpu.esp at the return address slot); while a capture records it is recorded
// as a guest call to address with its first args stack arguments and the registers of the call register mask and
// registers (setCallRegisters), and replayed as one.
void callNative(WinApplication* app, x86::CPU& cpu, reg32 address, void (*run)(WinApplication*, x86::CPU&),
                uint32_t args, uint8_t registers);
// The registers guest calls of a capture record (eax 1, ecx 2, edx 4, ebx 8, esp 0x10, ebp 0x20, esi 0x40,
// edi 0x80; default all): translated guest code leaves registers its callee does not read as they were.
void setCallRegisters(uint8_t mask);

// ---- Capture ----

enum Method : uint8_t
{
    MethodSetTransform, MethodSetMaterial, MethodSetLight, MethodLightEnable, MethodSetRenderState,
    MethodSetTexture, MethodSetVertexDeclaration, MethodSetStreamSource, MethodSetIndices,
    MethodDrawIndexedPrimitive, MethodDrawPrimitiveUP, MethodEffectSetInt, MethodEffectSetFloat, MethodEffectSetVector,
    MethodEffectSetVectorArray, MethodEffectSetMatrix, MethodEffectSetMatrixArray, MethodEffectSetTexture,
    MethodEffectBegin, MethodEffectPass, MethodEffectEnd, MethodGuestCall, MethodCount
};

// Name of a method, for logs.
const char* methodName(uint8_t method);

struct Capture
{
    enum Mode
    {
        Record,     // the calls run and are recorded
        Replay      // the calls are compared with the recorded ones and do not run
    };

    struct Call
    {
        uint32_t first;     // index of its words
        uint32_t count;
        uint8_t method;
        HRESULT result;
        uint32_t output;    // Begin: the pass count it stored
        uint32_t cpu;       // MethodGuestCall: index in cpus of the state after the call
    };

    Mode mode = Record;
    // Guest calls (callGuest, callNative, the callouts) are recorded and replayed; when false they run in both
    // modes and are not recorded.
    bool guestCalls = true;
    // Indexed draws from frame memory (drawFrameVertices) are recorded and replayed with their vertices.
    bool frameVertices = false;
    // The native ports run their native code under it (capturing() is false): a compare of native runs.
    bool natives = false;
    std::vector<uint32_t> words;
    std::vector<Call> calls;
    std::vector<x86::CPU> cpus;
    // Replay: the next recorded call, the replayed calls and the first one that differed.
    uint32_t next = 0;
    uint32_t replayed = 0;
    bool differs = false;
    uint32_t differingCall = 0;
    uint8_t expected = MethodCount, got = MethodCount;
    uint32_t differingWord = 0;
    uint32_t expectedWord = 0, gotWord = 0;
    // Replay: the words of the call that differed.
    std::vector<uint32_t> gotWords;
    // Replay: after the first difference, later calls of the same method are still compared and answered from the
    // recording; the differing ones are counted per method (indexed by method number, 256 entries).
    bool continueAfterDifference = false;
    uint32_t differingCalls = 0;
    std::vector<uint32_t> differingByMethod;

    void clear();
};

// Starts recording or replaying the calling thread's calls into capture; end() stops it.
void begin(Capture& capture, Capture::Mode mode);
void end();
// True while a capture runs on the calling thread, except one with Capture::natives: the native ports then take
// their guest paths.
bool capturing();
// True while a capture records or replays the calling thread's calls (not inside a guest call it runs).
bool capturingCalls();

// While the guest run of a shadow compare is recorded, a guest call through one of these addresses is recorded as a
// guest call to target and runs target with the capture paused. index < CalloutCount.
enum { CalloutCount = 16 };
reg32 calloutAddress(uint32_t index);
void setCalloutTarget(uint32_t index, reg32 target);

// Registers the callout methods; called with the Direct3D interfaces (d3d9.cpp).
void init(WinApplication* app);

// ---- Deferred calls ----

enum DeferMode
{
    DeferOff,       // calls run at once
    DeferThread,    // the queue thread runs the queue
    DeferInline     // the next drain runs the queue on the draining thread
};

// Once, before the first window: the mode; frame: the calls of the window's CPU stay queued after the window closes
// (not only those made inside windows); the core (1-3) and priority of the queue thread.
void configureDeferral(DeferMode mode, bool frame, int core, int priority);
// Opens a window for the calls made with cpu on the device (game thread, execution lock held); false when the mode
// is off, a capture runs or the device or CPU differ from the first window's. Windows do not nest. Draws and clears
// are queued only while the device has a frame open.
bool deferBegin(WinApplication* app, x86::CPU& cpu, reg32 device);
// Closes the window; the queued calls keep running.
void deferEnd();

extern bool g_deferPending;
void drainSlow(reg32 site);
// Waits until every queued call has run (runs them with DeferInline); site: the guest method address the wait is
// counted for (0: a native caller). Callers hold the execution lock, or no guest code runs any more.
inline void drain(reg32 site = 0)
{
    if (__builtin_expect(g_deferPending, 0))
        drainSlow(site);
}
// After a method that did not go through the queue: notes the bindings it left.
void afterDirect();

enum { DeferOpCount = 40, DeferSiteCount = 8 };

// Queue statistics since the last call, for perf logs. A queued call returns the result its arguments give (handle,
// index and object kind checks); draws return D3D_OK.
struct DeferStats
{
    uint32_t windows, calls, words, fallbacks;  // fallbacks: calls of a window that ran at once
    uint32_t drains, windowDrains;              // drains that waited; of them, inside a window
    uint64_t waitUs, runUs;                     // drain waits of the caller; queue run time
    uint32_t mismatches, passes;                // queued calls whose result differs from the one returned; Begin pass
                                                // counts that differ
    uint32_t deletes;                           // objects released by queued calls, deleted by a drain
    uint32_t errors[DeferOpCount];              // per operation: queued calls whose result was not D3D_OK
    HRESULT errorCodes[DeferOpCount];           // the last such result
    struct Site { reg32 address; uint32_t count, us; };
    Site sites[DeferSiteCount];                 // drains that waited, by guest method (count 0: unused)
    uint32_t records[DeferOpCount];             // queued records per operation
    uint32_t compactCalls;                      // calls in the records of several calls (effect setters, pass draws)
};
DeferStats takeDeferStats();
// Name of a queue operation (DeferStats::errors index) and of a drain site.
const char* deferOpName(uint32_t op);
const char* drainSiteName(reg32 address);

// ---- Effect parts used by the bridge (d3dx9.cpp) ----

namespace effect
{

HRESULT setInt(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, x86::sreg32 value);
HRESULT setFloat(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, float value);
HRESULT setVector(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, const float* vector);
HRESULT setVectorArray(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, const float* vectors,
                       UINT count);
HRESULT setMatrix(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, const float* matrix);
HRESULT setMatrixArray(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, const float* matrices,
                       UINT count);
HRESULT setTexture(WinApplication* app, x86::CPU& cpu, reg32 effect, reg32 handle, reg32 texture);
// fpscr: the FPSCR the product is multiplied with.
HRESULT setProduct(reg32 effect, reg32 handle, const float* const* matrices, UINT count, uint32_t fpscr);
// The pass count Begin stores.
UINT passCount(reg32 effect);
// Parameter types by handle - ParamHandleBase (ParamHandleCount entries) for an effect's kind; null for an object
// that is not an effect.
enum : uint32_t { ParamHandleBase = 0x1000, ParamHandleCount = 64 };
enum : uint8_t { ParamFloat, ParamInt, ParamTexture, ParamNone = 0xff };
const uint8_t* paramTypes(reg32 effect);
// The binding slot SetTexture of a handle changes; null when the effect or handle has none.
const void* textureSlot(reg32 effect, reg32 handle);
// Appends the effect texture slots that hold one of values (Object::slotValues of the objects only bindings hold).
// Game thread, no queued calls.
void boundOnlySlots(const std::vector<const void*>& values, std::vector<const void*>& slots);
// The result Pass returns for pass, without running it.
HRESULT checkPass(reg32 effect, UINT pass);
HRESULT begin(WinApplication* app, x86::CPU& cpu, reg32 effect, UINT* passes, DWORD flags);
HRESULT pass(WinApplication* app, x86::CPU& cpu, reg32 effect, UINT pass);
HRESULT end(WinApplication* app, x86::CPU& cpu, reg32 effect);

}

// IDirect3DSurface9::GetDesc and IDirect3DTexture9::GetLevelDesc into desc (8 dwords, D3DSURFACE_DESC), called at
// once: descriptor reads, neither deferred nor recorded (as the guest's calls of them). False, with nothing done, for
// an object of another kind.
bool surfaceDesc(WinApplication* app, x86::CPU& cpu, reg32 surface, DWORD* desc, HRESULT& result);
bool textureLevelDesc(WinApplication* app, x86::CPU& cpu, reg32 texture, UINT level, DWORD* desc, HRESULT& result);

// ---- D3DX math on host data, as the D3DX overrides compute it ----

// out = a * b (D3DXMatrixMultiply); out may alias a or b.
void matrixMultiply(const float* a, const float* b, float* out);
// out = v * m (D3DXVec4Transform).
void vec4Transform(const float* v, const float* m, float* out);

}}}

#endif
